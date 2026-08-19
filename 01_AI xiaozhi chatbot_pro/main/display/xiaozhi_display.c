#include "display/xiaozhi_display.h"
#include "esp_lvgl_port.h"
#include "display/xiaozhi_lcd.h"
#include "lv_demos.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
// lv_draw_buf_handlers_t 的字段定义在 lv_draw_buf_private.h 里（公开头里只是不完整类型），
// lvgl_private.h 是 LVGL 官方汇总内部头的入口，lvgl 组件的 INCLUDE_DIRS 已经包含它所在目录
#include "lvgl_private.h"
// #include "font_puhui.h"
#include "common_types.h"
// 放音乐时要换动图 + 显示歌词，两件事都要问音乐模块的状态。
// 🔑 方向是"显示层主动来拉"而不是"音乐模块推过去"：推的话只能在
//    music_play_task 里做，而那个任务栈在 PSRAM 又是实时音频的 sink，
//    在里面取 LVGL 锁（无界等待）会让 DMA 饿死断音。本文件的状态任务
//    本来就 100ms 轮询一次，顺手拉一下代价最小。
#include "audio/xiaozhi_music.h"
// 🌈 彩虹文字着色器（xiaozhi_lvgl_pro_rainbow_text）住在 lvgl_pro 里，
//    本文件的 4 个 label 也要染色，所以引它的头。
#include "display/xiaozhi_lvgl_pro.h"

// 表情动图：main/CMakeLists.txt 的 EMBED_FILES 把 main/assets/*.gif 直接嵌进固件，
// 符号名由文件名推导（3_96.gif -> _binary_3_96_gif_start/_end），换文件必须同步改这里
//   idle_gif  = 3_96.gif  静默时的机器人（96x96, 20帧, 58% 像素透明）
//   busy_gif  = 1_96.gif  聆听/讲话时的动图（96x96, 38帧, 不透明满幅）
// ⚠️ 两张都必须是 96x96：lv_gif.c:552-556 是按 GIF 自身画布尺寸去 lv_draw_buf_create 的，
//    lv_obj_set_size 只改显示框、不会缩小解码缓冲。尺寸一致时切换不会引起 PSRAM 波动。
extern const uint8_t idle_gif_start[] asm("_binary_3_96_gif_start");
extern const uint8_t idle_gif_end[] asm("_binary_3_96_gif_end");
extern const uint8_t busy_gif_start[] asm("_binary_1_96_gif_start");
extern const uint8_t busy_gif_end[] asm("_binary_1_96_gif_end");

#define TAG "xiaozhi_display"

#define LCD_H_RES 320
#define LCD_V_RES 240

#define LCD_DRAW_BUFF_HEIGHT 10

// ── 深色科技风配色 ──────────────────────────────────────────
// 取色依据：3_96.gif 实测主色是亮蓝 #3078F0 / #3060F0 / #3048D8（合计约 35% 的
// 不透明像素）+ 白色头盔 #F0F0F0。所以底色走同色系的深蓝，让白头盔和亮蓝笑脸
// 形成最大明度反差、"浮"在背景上，而不是压在原来的冷灰 #D4D6DC 上发闷。
#define COLOR_BG        0x0B1B3A // 主底色：深海军蓝
#define COLOR_PANEL     0x12335E // 次层：比底色亮一档，用来分层（替代渐变，见下）
#define COLOR_ACCENT    0x3078F0 // 强调色：直接取自 GIF 主色
#define COLOR_TEXT      0xE8EEF8 // 主文字：偏蓝的白，别用纯白（纯白在深底上过刺）
#define COLOR_TEXT_DIM  0x8AA0C4 // 次要文字：底部状态栏用
#define COLOR_DIVIDER   0x1E3A66 // 分割线
#define COLOR_DIVIDER_TEXT 0x5B7099 // 未连接时的底部状态文字（比已连接更暗一档）
#define COLOR_SPEAK     0x2BD9C0 // 小智讲话时的青绿色（与"在听"的蓝拉开区分）

// 🔴 为什么不用 lv_grad（真渐变）：
//    lv_draw_sw_grad.c:95-111 里 LV_GRAD_DIR_VER 的 size = h，全屏 240 高要
//    ALIGN(sizeof(calc)) + 240*sizeof(lv_color_t) + 240*sizeof(lv_opa_t) ≈ 1KB+，
//    而且是 lv_malloc —— 从 CONFIG_LV_MEM_SIZE_KILOBYTES=64 那个池子里拿，
//    那个池现在已经被 lv_gif_t 实例（内嵌 GIFIMAGE 24140 B）占掉一大半。
//    它还是"每次绘制时"临时申请，申请失败就直接画不出来。
//    所以这里用"两层纯色 + 一条强调线"来造层次，视觉上有深浅，零动态分配。

// 动图显示尺寸。必须和 assets/3_96.gif 的画布尺寸一致：
// lv_gif.c:552-556 是按 GIF 自己的画布宽高去 lv_draw_buf_create 的，这里只是布局用的框
#define EMOJI_GIF_SIZE 96

static lv_display_t *lvgl_disp = NULL;

lv_obj_t *qr;
lv_obj_t *text_label;
lv_obj_t *tip_label;
static lv_obj_t *top_panel = NULL;    // 顶部提示栏的胶囊底板
static lv_obj_t *wallpaper = NULL;    // 背景壁纸（最底层）
static lv_obj_t *stt_bubble = NULL;   // "我说的话"气泡（右对齐）
static lv_obj_t *stt_label = NULL;
static lv_obj_t *tts_bubble = NULL;   // "小智说的话"气泡（左对齐），text_label 在它里面
static lv_obj_t *lyric_label = NULL;  // 放音乐时的歌词（和 stt_bubble 共用同一条带，见 init）
static lv_obj_t *active_gif = NULL;
static lv_image_dsc_t active_gif_dsc = {0};

// 当前挂的是哪张动图。切换只在真正变化时做 —— lv_gif_set_src 内部会
// gif_previous_close()（释放 draw_buf）+ gif_initialize()（重新分配 36KB PSRAM），
// 每帧都调会疯狂 malloc/free
typedef enum
{
    XIAOZHI_GIF_NONE = 0,
    XIAOZHI_GIF_IDLE, // 静默：3_96.gif 原机器人
    XIAOZHI_GIF_BUSY, // 聆听/讲话：1_96.gif
} xiaozhi_gif_kind_t;
static xiaozhi_gif_kind_t current_gif_kind = XIAOZHI_GIF_NONE;

// ── 美化用的动效对象 ──────────────────────────────────────────
#define WAVE_BAR_COUNT 7                       // 顶部迷你波形的条数
#define WIFI_BAR_COUNT 4                       // WiFi 信号格数
static lv_obj_t *status_ring = NULL;           // GIF 外围的状态光环
static lv_obj_t *conn_spinner = NULL;          // 连接中的旋转指示
static lv_obj_t *wave_cont = NULL;             // 波形容器
static lv_obj_t *wave_bars[WAVE_BAR_COUNT];    // 波形的每一根条
static lv_obj_t *wifi_cont = NULL;             // WiFi 信号容器
static lv_obj_t *wifi_bars[WIFI_BAR_COUNT];    // WiFi 每一格
static lv_anim_t ring_anim;                    // 光环旋转/脉动动画
static bool ring_anim_running = false;

// 当前情绪色。状态切换时要拿它当"基色"，否则每次状态变化都会把情绪色冲掉
static uint32_t current_emotion_color = COLOR_ACCENT;

// 壁纸位图，定义在 main/assets/wallpaper_320x240.c（已在 main/CMakeLists.txt 显式登记）
extern const lv_image_dsc_t wallpaper_320x240;

extern const lv_font_t font_puhui_20_4;
// 🔴 不要为了"小一号字"去引用 font_puhui_16_4：
//    实测那样会把第二套完整字库（6649 字形）整个拉进 bin，bin 从 4.31MB 涨到 4.96MB
//    （+843KB），app 分区余量从 31% 掉到 18%。底部状态栏改用同一套 20_4 字体，
//    靠颜色压暗 + 放在底部来弱化层级，视觉效果一样，零额外 flash。

// 🔴 为什么必须把图像缓冲挪到 PSRAM：
//    lv_gif.c:556 用 lv_draw_buf_create() 按 GIF 画布尺寸申请一整块 ARGB8888，
//    而 lv_draw_buf.c:252 走的是 default_handlers -> buf_malloc -> lv_malloc，
//    也就是 CONFIG_LV_MEM_SIZE_KILOBYTES=64 那个 TLSF 池（在内部 .bss 里）。
//    这块 GIF 光画布就 96*96*4 = 36.9KB，再加 lv_gif_t 实例里内嵌的
//    GIFIMAGE（sizeof = 24140 B）共约 61KB，加上 LVGL 自己的主题/标签开销必然超 64KB
//    -> lv_draw_buf_create 返回 NULL -> lv_gif.c:558 打 "Couldn't allocate memory"
//    -> 动图静默加载失败。
//    池子又扩不了：LV_ATTRIBUTE_LARGE_RAM_ARRAY 在 Kconfig 里没有对应选项
//    （lv_conf_internal.h:1762-1766 走空定义），池子固定在内部 RAM，而内部 RAM 本来就紧。
//    所以改用 LVGL 9 的公开接口替换图像缓冲的分配器，让它去 PSRAM 拿内存。
//    二维码的画布（lv_qrcode.c:66）也走同一条路，一并受益。
static void *xiaozhi_draw_buf_malloc(size_t size_bytes, lv_color_format_t color_format)
{
    LV_UNUSED(color_format);
    // 和 lv_draw_buf.c:553-560 的默认实现保持一致：多要 LV_DRAW_BUF_ALIGN-1 个字节，
    // 好让后面的 buf_align_cb 有空间把指针对齐
    size_bytes += LV_DRAW_BUF_ALIGN - 1;

    // 🔴 只能从 PSRAM 拿，拿不到就直接失败，绝对不要退回内部 RAM。
    //    原因：CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y（sdkconfig:2033）强制 mbedtls 只能
    //    从内部 RAM 分配，而它一条 TLS 连接就要 IN_CONTENT_LEN 16384 + OUT 4096 ≈ 20KB。
    //    这里要是偷了内部 RAM，表现就是 mbedtls_ssl_setup returned -0x7F00
    //    (MBEDTLS_ERR_SSL_ALLOC_FAILED) -> websocket 连不上 -> 唤醒后没有任何回复。
    //    图像缓冲只是画面，宁可动图不显示，也不能挤掉联网。
    void *buf = heap_caps_malloc(size_bytes, MALLOC_CAP_SPIRAM);
    if (buf == NULL)
    {
        ESP_LOGE(TAG, "PSRAM 图像缓冲申请失败: %u 字节, PSRAM 剩余 %u",
                 (unsigned)size_bytes,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
    return buf;
}

static void xiaozhi_draw_buf_free(void *buf)
{
    heap_caps_free(buf);
}

// 内存快照。排查 mbedtls_ssl_setup -0x7F00 这类"内部 RAM 耗尽"必须看这三个数：
// internal = 还能给 mbedtls/WiFi/DMA 用的内部 RAM；largest 是最大连续块
//（TLS 要一整块 ~16KB，碎片化时 free 够大但 largest 不够也会失败）
void xiaozhi_display_log_heap(const char *stage)
{
    ESP_LOGW(TAG, "[heap][%s] internal free=%u largest=%u | psram free=%u largest=%u",
             stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

// ── 动画回调 ────────────────────────────────────────────────
// lv_anim 的 exec_cb 签名是 void(void *var, int32_t value)，
// 而 lv_obj_set_style_opa 需要第三个 selector 参数，所以必须包一层
static void xiaozhi_anim_opa_cb(void *var, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, LV_PART_MAIN);
}

// 光环旋转：把 0..360 的动画值写进 arc 的 rotation，形成一段光弧绕圈跑
static void xiaozhi_anim_ring_rotate_cb(void *var, int32_t v)
{
    lv_arc_set_rotation((lv_obj_t *)var, (int32_t)v);
}

// 光环脉动：讲话时不转，改成整圈的透明度呼吸
static void xiaozhi_anim_ring_pulse_cb(void *var, int32_t v)
{
    lv_obj_set_style_arc_opa((lv_obj_t *)var, (lv_opa_t)v, LV_PART_INDICATOR);
}

// 波形条高度动画
static void xiaozhi_anim_bar_h_cb(void *var, int32_t v)
{
    lv_obj_set_height((lv_obj_t *)var, v);
}


// 🌈 给 tip_label 上七彩。**本函数不取 LVGL 锁**，调用方必须已经持锁。
//
// 🔑 为什么抽成"不取锁"版本：tip_label 有两类写入方 ——
//    ① xiaozhi_display_tip()（外部调用，自己取锁）
//    ② 状态机那个 switch（本文件 ~950 行）和 display_init()，它们**已经在锁里**，
//       原来直接写 lv_label_set_text(tip_label, "字面量") 绕过了 ①。
//    锁是 xSemaphoreTakeRecursive（esp_lvgl_port.c:147），同任务重入其实安全，
//    但嵌套取锁会让人误判成死锁风险。抽出来两边共用同一条染色逻辑，
//    语义也更清楚：谁持锁谁负责。
//
// 🔴 定义必须放在 xiaozhi_display_init() 之前 —— init 里的初始文案要用它，
//    而这文件没有前置声明区。
static void tip_set_rainbow_locked(const char *tip)
{
    // 缓冲 256 字节 ≈ 23 个汉字。现有文案最长是"正在播放音乐"6 字，绰绰有余；
    // 真超了 xiaozhi_lvgl_pro_rainbow_text 会按整字截断，不越界也不出乱码。
    static char colored[256];
    xiaozhi_lvgl_pro_rainbow_text(tip, colored, sizeof(colored),
                                  xiaozhi_lvgl_pro_rainbow_phase());
    lv_label_set_text(tip_label, colored);
}

void xiaozhi_display_init(void)
{
    // 1. 屏幕是横屏 320x240：xiaozhi_lcd.c 里已经做了 swap_xy(true)+mirror(true,false)，
    //    所以这里 hres/vres 要按横屏的真实值给（hres=320, vres=240），不能再颠倒一次
    // 2. rgb相关的配置都不能开
    // 3. swap_bytes 不开颜色会翻转 所以需要开启。

    xiaozhi_lcd_init();

    /* Initialize LVGL */
    const lvgl_port_cfg_t lvgl_cfg = {
        .task_priority = 4,       /* LVGL task priority */
        .task_stack = 6144,       /* LVGL task stack size */
        .task_affinity = -1,      /* LVGL task pinned to core (-1 is no affinity) */
        .task_max_sleep_ms = 500, /* Maximum sleep in LVGL task */
        .timer_period_ms = 5      /* LVGL timer tick period in ms */
    };
    lvgl_port_init(&lvgl_cfg);

    // 必须排在 lvgl_port_init（内部会 lv_init）之后：default_handlers 是在 lv_init
    // 里被初始化成默认实现的，早改会被覆盖掉。改完之后所有 lv_draw_buf_create()
    // 申请的图像缓冲（GIF 画布、二维码画布）都从 PSRAM 拿，不再挤那 64KB 的 LVGL 池
    lv_draw_buf_handlers_t *draw_buf_handlers = lv_draw_buf_get_handlers();
    draw_buf_handlers->buf_malloc_cb = xiaozhi_draw_buf_malloc;
    draw_buf_handlers->buf_free_cb = xiaozhi_draw_buf_free;

    uint32_t buff_size = LCD_H_RES * LCD_DRAW_BUFF_HEIGHT;

    /* Add LCD screen */
    ESP_LOGD(TAG, "Add LCD screen");
    const lvgl_port_display_cfg_t disp_cfg = {
        // SPI 屏必须把 io_handle 一起传进来（esp_lvgl_port_disp.c:120 的 assert 要求）
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = buff_size,
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565,
        // 这三项要和 xiaozhi_lcd.c:92/97 里对面板做的 swap_xy/mirror 保持一致：
        // lvgl_port_disp_rotation_update() 会照这三个值重新调一次 swap_xy/mirror，
        // 填 false 会把面板刚设好的横屏又改回竖屏
        .rotation = {
            .swap_xy = true,
            .mirror_x = true,
            .mirror_y = false,
        },
        .flags = {
            .buff_dma = true,
            .swap_bytes = true,

        }};
    // ST7789 是 SPI 屏，要用 lvgl_port_add_disp（I2C/SPI/I8080 专用）。
    // 原来的 lvgl_port_add_disp_rgb 是给并行 RGB 屏用的，它会把 SPI panel 句柄
    // 当成 RGB panel 去注册 vsync 回调，在 esp_lvgl_port 2.9.0 上会死锁（IWDT 超时）
    lvgl_disp = lvgl_port_add_disp(&disp_cfg);

    // ── 版面预算（320x240，font_puhui_20_4 的 line_height = 25）──────────
    //   y=2..36    顶部胶囊：[spinner] 提示文字 [迷你波形]   高 34，flex 横排
    //   y=36..148  状态光环 112（与 GIF 同心，中心 y=92）
    //   y=44..140  GIF 96
    //   y=152..184 我说的话（右对齐气泡）
    //   y=188..220 小智说的话（左对齐气泡）
    //   y=224..238 WiFi 信号格（右下角）
    //
    // 🔴 上一版有个实际重叠 bug：wave_cont 放在 TOP_MID y=178（到 204），
    //    而 text_label 对齐到 GIF 下方后是 158..208 —— 讲话时两者叠在一起。
    //    这一版把波形挪进顶部胶囊里，底部完整让给两个气泡。
    lvgl_port_lock(0);
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(COLOR_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    // 屏幕本身不该滚动：内容超出时会撑出滚动条
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    // 0.0 背景壁纸：必须第一个创建，这样它天然在最底层，
    //     后面创建的胶囊/GIF/气泡/二维码都盖在它上面。
    //     数据是 const 落在 .rodata(flash)，CONFIG_LV_BIN_DECODER_RAM_LOAD 未开，
    //     LVGL 直接从 mmap 的 flash 取像素 -> 运行时 RAM 开销 0。
    wallpaper = lv_image_create(screen);
    lv_image_set_src(wallpaper, &wallpaper_320x240);
    lv_obj_set_pos(wallpaper, 0, 0);
    // 图片对象不该接收任何交互，也不该参与滚动计算
    lv_obj_remove_flag(wallpaper, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    // 1.0 顶部提示栏：圆角胶囊，宽度按内容自适应。
    //     内部改成 flex 横排，好把 spinner 和迷你波形并进来
    top_panel = lv_obj_create(screen);
    lv_obj_remove_flag(top_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(top_panel, LV_SIZE_CONTENT, 34);
    lv_obj_align(top_panel, LV_ALIGN_TOP_MID, 0, 2);
    lv_obj_set_style_bg_color(top_panel, lv_color_hex(COLOR_PANEL), LV_PART_MAIN);
    // 90% 不透明：既让壁纸的星点在边缘微微透出来更融合，
    // 又保证文字底下始终有实底，不会出现"字压在星点上"的可读性问题
    lv_obj_set_style_bg_opa(top_panel, LV_OPA_90, LV_PART_MAIN);
    // radius 给一个大于半高的值，LVGL 会自动收敛成完整胶囊形
    lv_obj_set_style_radius(top_panel, 17, LV_PART_MAIN);
    lv_obj_set_style_border_width(top_panel, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(top_panel, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_border_opa(top_panel, LV_OPA_40, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(top_panel, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(top_panel, 2, LV_PART_MAIN);
    lv_obj_set_flex_flow(top_panel, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_panel, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top_panel, 8, LV_PART_MAIN);

    // 1.1 连接中的 spinner：放在胶囊最左，连上就隐藏（flex 会自动收拢间距）
    conn_spinner = lv_spinner_create(top_panel);
    lv_obj_set_size(conn_spinner, 16, 16);
    lv_obj_remove_flag(conn_spinner, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_spinner_set_anim_params(conn_spinner, 1000, 200);
    lv_obj_set_style_arc_width(conn_spinner, 2, LV_PART_MAIN);
    lv_obj_set_style_arc_color(conn_spinner, lv_color_hex(COLOR_DIVIDER), LV_PART_MAIN);
    lv_obj_set_style_arc_width(conn_spinner, 2, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(conn_spinner, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_remove_style(conn_spinner, NULL, LV_PART_KNOB);

    // 1.2 提示文字
    tip_label = lv_label_create(top_panel);
    // 🌈 提示栏染彩虹。long mode 是默认（WRAP），没设 DOTS -> 和 recolor 无冲突。
    // 🔴 set_recolor 必须在 set_text 之前 —— 否则第一句"欢迎光临"会带着标记
    //    以纯文本画出来（屏上直接看到 "#FF4D4F 欢#..."），要等下一次状态切换才正常。
    lv_label_set_recolor(tip_label, true);
    tip_set_rainbow_locked("欢迎光临");
    lv_obj_set_style_text_color(tip_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);


    lv_obj_set_style_text_font(tip_label, &font_puhui_20_4, LV_PART_MAIN);

    // 1.3 迷你波形：并在提示文字右边，只在小智讲话时出现
    wave_cont = lv_obj_create(top_panel);
    lv_obj_remove_flag(wave_cont, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(wave_cont, WAVE_BAR_COUNT * 7, 18);
    lv_obj_set_style_bg_opa(wave_cont, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(wave_cont, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(wave_cont, 0, LV_PART_MAIN);
    // flex 横排 + 底对齐，条从底部往上长
    lv_obj_set_flex_flow(wave_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wave_cont, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(wave_cont, 3, LV_PART_MAIN);
    for (int i = 0; i < WAVE_BAR_COUNT; i++)
    {
        wave_bars[i] = lv_obj_create(wave_cont);
        lv_obj_remove_flag(wave_bars[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(wave_bars[i], 3, 4);
        lv_obj_set_style_bg_color(wave_bars[i], lv_color_hex(COLOR_SPEAK), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(wave_bars[i], LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(wave_bars[i], 0, LV_PART_MAIN);
        lv_obj_set_style_radius(wave_bars[i], 1, LV_PART_MAIN);
        lv_obj_set_style_pad_all(wave_bars[i], 0, LV_PART_MAIN);
    }
    lv_obj_add_flag(wave_cont, LV_OBJ_FLAG_HIDDEN);

    // 2.0 状态光环。在 GIF 之前创建 -> 层级更低 -> 机器人压在光环上面。
    //     112 比 GIF 的 96 大一圈；与 GIF 同心（GIF y=44 高 96 -> 中心 92 -> 环 y=92-56=36）
    //     ⚠️ lv_arc 默认可点击并会响应拖拽改值，必须去掉 CLICKABLE，
    //        否则将来加触摸屏时手指一划就把它的值改了
    status_ring = lv_arc_create(screen);
    lv_obj_set_size(status_ring, 112, 112);
    lv_obj_align(status_ring, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_remove_flag(status_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_arc_set_rotation(status_ring, 270);
    lv_arc_set_bg_angles(status_ring, 0, 360);
    lv_arc_set_range(status_ring, 0, 360);
    lv_arc_set_value(status_ring, 90); // 默认露出 1/4 圈，旋转时像一段光弧
    // 背景轨道：很淡的一圈，作为"底"
    lv_obj_set_style_arc_width(status_ring, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_color(status_ring, lv_color_hex(COLOR_DIVIDER), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(status_ring, LV_OPA_50, LV_PART_MAIN);
    // 指示弧：跟着状态/情绪换色
    lv_obj_set_style_arc_width(status_ring, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(status_ring, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    // 去掉旋钮，否则会画一个圆点
    lv_obj_remove_style(status_ring, NULL, LV_PART_KNOB);
    lv_obj_add_flag(status_ring, LV_OBJ_FLAG_HIDDEN); // 待机默认不显示

    // 3.0 表情区域用 GIF（xiaozhi_display_show_active_gif 里懒创建，
    //     必须等二维码删掉之后再建，否则两块画布会同时占着 PSRAM）

    // 4.0 对话气泡（方案 A）。
    //     🔑 stt 报文（服务器把你说的话识别成文字发回来）原来在 main.c 里
    //        完全没有被处理 —— 你说了什么从来没显示过，识别错了也不知道。
    //        这里补上，做成"我说的"右对齐、"小智说的"左对齐，像聊天界面。
    stt_bubble = lv_obj_create(screen);
    lv_obj_remove_flag(stt_bubble, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(stt_bubble, LV_SIZE_CONTENT, 32);
    lv_obj_set_style_max_width(stt_bubble, 232, LV_PART_MAIN);
    lv_obj_align(stt_bubble, LV_ALIGN_TOP_RIGHT, -10, 152);
    lv_obj_set_style_bg_color(stt_bubble, lv_color_hex(COLOR_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(stt_bubble, LV_OPA_90, LV_PART_MAIN);
    lv_obj_set_style_radius(stt_bubble, 14, LV_PART_MAIN);
    lv_obj_set_style_border_width(stt_bubble, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(stt_bubble, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(stt_bubble, 2, LV_PART_MAIN);

    stt_label = lv_label_create(stt_bubble);
    lv_obj_set_width(stt_label, 208);
    lv_obj_set_height(stt_label, 25);
    // 🔴 从 DOTS 改成 SCROLL_CIRCULAR：DOTS 与 recolor 不能共存 ——
    //    DOTS 按**字节偏移** dot_begin 塞 "..."（lv_label.c:1368-1388），不认识
    //    "#RRGGBB " 标记，截断点会落进标记中间 -> 屏上冒出半截 "#FF9C"。
    //    ⚠️ 代价：超过 208px（10 个汉字）的长句会**循环横滚**而不再显示省略号。
    //       这是为了染色付的确定代价 —— 你说的话经常超过 10 字，所以会常看到滚动。
    //       不想滚就把这行改回 LV_LABEL_LONG_MODE_DOTS 并删掉下面那句 set_recolor。
    lv_label_set_long_mode(stt_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_recolor(stt_label, true);  // 🌈
    lv_label_set_text(stt_label, "");

    lv_obj_center(stt_label);
    lv_obj_set_style_text_color(stt_label, lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);
    lv_obj_set_style_text_align(stt_label, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_obj_set_style_text_font(stt_label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_add_flag(stt_bubble, LV_OBJ_FLAG_HIDDEN); // 没说话前不占画面

    // 3.6 歌词（放音乐时才显示）。
    //     ⚠️ 它和 stt_bubble **共用 y=152..184 这条带**。
    //     🔴 老注释曾写"两者永不同时可见 —— 放音乐期间没有语音识别"，
    //        **这个假设是错的，已实测推翻**：点歌本身就是一次语音识别。
    //        "播放一首周杰伦的晴天" 先让 stt 气泡显示出来，紧接着歌词出现在
    //        y=155，而气泡在 y=152 从没人关掉 -> 歌词和上一句话叠在一起。
    //     ✅ 现在靠两处保证互斥：
    //        ① 进入音乐态时显式 add_flag(stt_bubble, HIDDEN)（状态任务里）
    //        ② xiaozhi_display_stt() 里挡掉音乐期间到达的 stt
    //        两处都要在，缺一个都会重叠（原因见各自注释）。
    //     直接挂在 screen 上、不套气泡：歌词是整宽居中的字幕感，套个气泡反而挤。
    //     壁纸生成时已经对这块做过对比度校验（见 assets/wallpaper_320x240.c 头注释
    //     的"字幕区 y=152..202 9.14:1"），所以直接用 COLOR_TEXT 就够亮。
    lyric_label = lv_label_create(screen);
    lv_obj_set_width(lyric_label, 300); // 300px = 15 个 20px 汉字，这条带上能给的最大宽度
    lv_obj_set_height(lyric_label, 25); // = font_puhui_20_4 的 line_height
    lv_obj_align(lyric_label, LV_ALIGN_TOP_MID, 0, 155);
    // 🔑 超过 15 个字的长句用 LVGL 自带的循环横滚，零额外任务/定时器。
    //    另外两个 label 用的是 DOTS（截断加省略号），歌词截断了就没意义，所以不一样。
    lv_label_set_long_mode(lyric_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    // 🌈 歌词逐字染彩虹（见 xiaozhi_lvgl_pro_rainbow_text）。
    //    ✅ 和 SCROLL_CIRCULAR 兼容：测宽路径会跳过颜色标记，滚动距离仍按可见字形算。
    lv_label_set_recolor(lyric_label, true);
    lv_label_set_text(lyric_label, "");

    lv_obj_set_style_text_color(lyric_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_align(lyric_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    // 🔴 只能用 font_puhui_20_4。为了"歌词小一号字"去引 font_puhui_16_4 会把
    //    第二套完整字库（6649 字形）整个拉进 bin，实测 +843KB，见本文件开头的警告。
    lv_obj_set_style_text_font(lyric_label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_add_flag(lyric_label, LV_OBJ_FLAG_HIDDEN);

    // 4.1 小智说的话（左对齐气泡）。text_label 沿用原来的名字，
    //     xiaozhi_display_text() 的调用点一个都不用改
    tts_bubble = lv_obj_create(screen);
    lv_obj_remove_flag(tts_bubble, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(tts_bubble, LV_SIZE_CONTENT, 32);
    lv_obj_set_style_max_width(tts_bubble, 260, LV_PART_MAIN);
    lv_obj_align(tts_bubble, LV_ALIGN_TOP_LEFT, 10, 188);
    lv_obj_set_style_bg_color(tts_bubble, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    // 小智那侧用强调色底 + 稍低不透明度，和"我说的"那侧一眼分得开
    lv_obj_set_style_bg_opa(tts_bubble, LV_OPA_80, LV_PART_MAIN);
    lv_obj_set_style_radius(tts_bubble, 14, LV_PART_MAIN);
    lv_obj_set_style_border_width(tts_bubble, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(tts_bubble, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(tts_bubble, 2, LV_PART_MAIN);

    text_label = lv_label_create(tts_bubble);
    lv_obj_set_width(text_label, 236);
    lv_obj_set_height(text_label, 25);
    // 🔴 同 stt_label：DOTS 与 recolor 不能共存，改成循环横滚。
    //    ⚠️ 代价：超过 236px（11 个汉字）的长句会滚动而非省略号。小智的回答
    //       基本都超过 11 字，所以这个气泡会**一直在滚**。
    // ⚠️ 另一处取舍：气泡底色是 COLOR_ACCENT(0x3078F0) 亮蓝，彩虹里的蓝紫段
    //    （0x1677FF/0x9254DE）压上去几乎看不见。壁纸注释里那句"字幕区
    //    对比度 9.14:1"是按纯白 #E8EEF8 算的，染色后对这个气泡不再成立。
    lv_label_set_long_mode(text_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_recolor(text_label, true);  // 🌈
    // 🌈 初始文案也染色，否则开机第一屏是纯白、和别处不一致。
    //    这里不能调 xiaozhi_display_text()（它会自己取锁 + 跑淡入动画），
    //    直接染一次上屏即可。
    {
        static char colored_init[256];
        xiaozhi_lvgl_pro_rainbow_text("AI 小智 ChatBot", colored_init, sizeof(colored_init),
                                      xiaozhi_lvgl_pro_rainbow_phase());
        lv_label_set_text(text_label, colored_init);
    }


    lv_obj_center(text_label);
    lv_obj_set_style_text_color(text_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_align(text_label, LV_TEXT_ALIGN_LEFT, LV_PART_MAIN);
    lv_obj_set_style_text_font(text_label, &font_puhui_20_4, LV_PART_MAIN);

    // 5.0 WiFi 信号格（方案 D）：右下角 4 个小方块，格数按 rssi 算。
    //     🔴 刻意用矩形画而不是图标字体 —— 引一套 font_awesome 会让 bin 涨几百 KB
    //        （上一轮引 font_puhui_16_4 就实测涨了 843KB）
    wifi_cont = lv_obj_create(screen);
    lv_obj_remove_flag(wifi_cont, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(wifi_cont, WIFI_BAR_COUNT * 7, 14);
    lv_obj_align(wifi_cont, LV_ALIGN_BOTTOM_RIGHT, -10, -4);
    lv_obj_set_style_bg_opa(wifi_cont, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(wifi_cont, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(wifi_cont, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(wifi_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wifi_cont, LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(wifi_cont, 2, LV_PART_MAIN);
    for (int i = 0; i < WIFI_BAR_COUNT; i++)
    {
        wifi_bars[i] = lv_obj_create(wifi_cont);
        lv_obj_remove_flag(wifi_bars[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        // 阶梯状：越右越高
        lv_obj_set_size(wifi_bars[i], 3, 4 + i * 3);
        lv_obj_set_style_bg_color(wifi_bars[i], lv_color_hex(COLOR_TEXT_DIM), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(wifi_bars[i], LV_OPA_30, LV_PART_MAIN);
        lv_obj_set_style_border_width(wifi_bars[i], 0, LV_PART_MAIN);
        lv_obj_set_style_radius(wifi_bars[i], 1, LV_PART_MAIN);
        lv_obj_set_style_pad_all(wifi_bars[i], 0, LV_PART_MAIN);
    }

    // 6.0 HUD 边框（方案 F）：四条 1px 细线贴边，纯装饰，给画面一个"框"
    for (int i = 0; i < 4; i++)
    {
        lv_obj_t *edge = lv_obj_create(screen);
        lv_obj_remove_flag(edge, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(edge, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(edge, LV_OPA_30, LV_PART_MAIN);
        lv_obj_set_style_border_width(edge, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(edge, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(edge, 0, LV_PART_MAIN);
        switch (i)
        {
        case 0: // 上
            lv_obj_set_size(edge, LCD_H_RES, 1);
            lv_obj_align(edge, LV_ALIGN_TOP_MID, 0, 0);
            break;
        case 1: // 下
            lv_obj_set_size(edge, LCD_H_RES, 1);
            lv_obj_align(edge, LV_ALIGN_BOTTOM_MID, 0, 0);
            break;
        case 2: // 左
            lv_obj_set_size(edge, 1, LCD_V_RES);
            lv_obj_align(edge, LV_ALIGN_LEFT_MID, 0, 0);
            break;
        default: // 右
            lv_obj_set_size(edge, 1, LCD_V_RES);
            lv_obj_align(edge, LV_ALIGN_RIGHT_MID, 0, 0);
            break;
        }
    }
    // 6.1 四个角标：短的 L 形直角，HUD 味道主要来自这个
    for (int i = 0; i < 8; i++)
    {
        lv_obj_t *c = lv_obj_create(screen);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(c, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(c, LV_OPA_70, LV_PART_MAIN);
        lv_obj_set_style_border_width(c, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(c, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(c, 0, LV_PART_MAIN);
        bool horizontal = (i % 2) == 0;
        lv_obj_set_size(c, horizontal ? 14 : 2, horizontal ? 2 : 14);
        // i/2: 0=左上 1=右上 2=左下 3=右下
        lv_align_t al[4] = {LV_ALIGN_TOP_LEFT, LV_ALIGN_TOP_RIGHT,
                            LV_ALIGN_BOTTOM_LEFT, LV_ALIGN_BOTTOM_RIGHT};
        int32_t sx = (i / 2 == 0 || i / 2 == 2) ? 3 : -3;
        int32_t sy = (i / 2 == 0 || i / 2 == 1) ? 3 : -3;
        lv_obj_align(c, al[i / 2], sx, sy);
    }

    // 8.0 开机淡入：壁纸和各元素从透明渐显。
    //     只对整屏做一次，避免每个对象各自动画导致多次全屏重绘
    lv_obj_set_style_opa(screen, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_anim_t fade;
    lv_anim_init(&fade);
    lv_anim_set_var(&fade, screen);
    lv_anim_set_values(&fade, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&fade, 600);
    lv_anim_set_exec_cb(&fade, xiaozhi_anim_opa_cb);
    lv_anim_start(&fade);

    lvgl_port_unlock();
}

void xiaozhi_display_tip(char *tip)
{
    lvgl_port_lock(0);
    tip_set_rainbow_locked(tip);
    lvgl_port_unlock();
}

// 底部状态栏文字。和提示栏分开，这样"我在做什么"（上）和"网络怎么样"（下）不互相覆盖
// 显示"我说的话"（方案 A）。数据来自服务器的 stt 报文 —— 原来 main.c 完全没处理它，
// 所以你说了什么从来没显示过。空字符串时把气泡整个藏起来，不占画面。
void xiaozhi_display_stt(const char *text)
{
    if (stt_bubble == NULL || stt_label == NULL)
    {
        return;
    }
    lvgl_port_lock(0);
    if (text == NULL || text[0] == '\0')
    {
        lv_obj_add_flag(stt_bubble, LV_OBJ_FLAG_HIDDEN);
    }
    else if (xiaozhi_music_is_playing())
    {
        // 🔴 放音乐期间来的 stt **一律不显示**：气泡在 y=152、歌词在 y=155，
        //    两者共用同一条带，同时显示就是重叠。放音乐时用户要看的是歌词，
        //    不是自己刚说的那句话 —— 所以歌词优先。
        //
        // 🔑 为什么状态任务里藏一次还不够：那个任务 100ms 轮询一次，而 stt 报文
        //    由 websocket 回调直接推过来。如果 stt 落在"音乐已经在放"之后
        //    （说了句话没触发点歌、或服务器迟发 stt），气泡会重新冒出来压住歌词，
        //    而且**没有任何人会再去关它** —— 那个 if (music_now != last_music)
        //    只在音乐态**翻转**的那一刻执行一次。
        //
        // 📌 文字一并清空：音乐停了之后气泡保持隐藏（下面那个 switch 不碰
        //    stt_bubble），要等下一句真的 stt 才重新显示。清掉可以确保那时
        //    绝不会闪一下音乐期间的旧话。
        lv_label_set_text(stt_label, "");
        lv_obj_add_flag(stt_bubble, LV_OBJ_FLAG_HIDDEN);
    }
    else
    {
        // 🌈 逐字染彩虹。stt 报文是"你说的话"，长度不定 —— 缓冲按 512 给。
        //    源串来自服务器 stt 报文，超长部分由 rainbow_text 按整字截断。
        static char colored[512];
        xiaozhi_lvgl_pro_rainbow_text(text, colored, sizeof(colored),
                                      xiaozhi_lvgl_pro_rainbow_phase());
        lv_label_set_text(stt_label, colored);
        lv_obj_remove_flag(stt_bubble, LV_OBJ_FLAG_HIDDEN);

        // 和小智那侧一样做淡入，两边节奏一致
        lv_anim_delete(stt_bubble, xiaozhi_anim_opa_cb);
        lv_obj_set_style_opa(stt_bubble, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, stt_bubble);
        lv_anim_set_exec_cb(&a, xiaozhi_anim_opa_cb);
        lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_duration(&a, 250);
        lv_anim_start(&a);
    }
    lvgl_port_unlock();
}

// WiFi 信号格（方案 D）。rssi 分档：>=-55 满格，>=-65 三格，>=-75 两格，>=-85 一格。
// 亮起的格子用主文字色不透明，未亮的压到 30%，一眼能数出几格。
static void xiaozhi_display_update_wifi(void)
{
    if (wifi_cont == NULL)
    {
        return;
    }

    wifi_ap_record_t ap;
    int level = 0;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
    {
        int rssi = ap.rssi;
        if (rssi >= -55)
        {
            level = 4;
        }
        else if (rssi >= -65)
        {
            level = 3;
        }
        else if (rssi >= -75)
        {
            level = 2;
        }
        else
        {
            level = 1;
        }
    }

    for (int i = 0; i < WIFI_BAR_COUNT; i++)
    {
        if (wifi_bars[i] == NULL)
        {
            continue;
        }
        bool on = (i < level);
        lv_obj_set_style_bg_color(wifi_bars[i],
                                  lv_color_hex(on ? COLOR_TEXT : COLOR_TEXT_DIM),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_opa(wifi_bars[i], on ? LV_OPA_COVER : LV_OPA_30, LV_PART_MAIN);
    }
}

// 顶部胶囊的边框颜色跟着状态变，让状态在余光里也能看出来（不用去读字）
static void xiaozhi_display_set_accent(uint32_t color, lv_opa_t opa)
{
    if (top_panel == NULL)
    {
        return;
    }
    lv_obj_set_style_border_color(top_panel, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_border_opa(top_panel, opa, LV_PART_MAIN);
    // 小智那侧的气泡底色也跟着情绪走，画面统一
    if (tts_bubble != NULL)
    {
        lv_obj_set_style_bg_color(tts_bubble, lv_color_hex(color), LV_PART_MAIN);
    }
}

// ── 按状态切换动图 ───────────────────────────────────────────
// 静默用原来的机器人，聆听/讲话换成 1_96.gif。
// 🔴 必须做"只在变化时切"的判断：lv_gif_set_src 内部是
//    gif_previous_close()（GIF_close + lv_draw_buf_destroy）+ gif_initialize()
//    （GIF_openRAM + lv_draw_buf_create 重新要 36KB PSRAM），
//    状态任务每 100ms 跑一次，不判断就会每 100ms 重分配一次画布 -> PSRAM 碎片化 + 卡顿。
static void xiaozhi_gif_set_kind(xiaozhi_gif_kind_t kind)
{
    if (active_gif == NULL || kind == current_gif_kind || kind == XIAOZHI_GIF_NONE)
    {
        return;
    }

    const uint8_t *start;
    const uint8_t *end;
    if (kind == XIAOZHI_GIF_BUSY)
    {
        start = busy_gif_start;
        end = busy_gif_end;
    }
    else
    {
        start = idle_gif_start;
        end = idle_gif_end;
    }

    active_gif_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    active_gif_dsc.header.cf = LV_COLOR_FORMAT_RAW;
    active_gif_dsc.header.w = 0;
    active_gif_dsc.header.h = 0;
    active_gif_dsc.header.stride = 0;
    active_gif_dsc.data = start;
    active_gif_dsc.data_size = (uint32_t)(end - start);

    lv_gif_set_src(active_gif, &active_gif_dsc);
    if (!lv_gif_is_loaded(active_gif))
    {
        ESP_LOGE(TAG, "切换动图失败(kind=%d)，PSRAM 可能不足", (int)kind);
        // 失败时退回静默那张，至少画面不空
        if (kind != XIAOZHI_GIF_IDLE)
        {
            active_gif_dsc.data = idle_gif_start;
            active_gif_dsc.data_size = (uint32_t)(idle_gif_end - idle_gif_start);
            lv_gif_set_src(active_gif, &active_gif_dsc);
            current_gif_kind = XIAOZHI_GIF_IDLE;
        }
        return;
    }

    // set_src 之后 loop_count 会被重置成 GIF 文件自带的值，这里统一钉成 0 = 无限循环
    // （lv_gif.c:691-706：>0 递减、<0 播完就停、==0 两支都不进 -> timer 永不暂停）
    lv_gif_set_loop_count(active_gif, 0);
    lv_obj_set_size(active_gif, EMOJI_GIF_SIZE, EMOJI_GIF_SIZE);
    current_gif_kind = kind;
    ESP_LOGI(TAG, "动图已切换: %s (%lu 字节, %ld 帧)",
             kind == XIAOZHI_GIF_BUSY ? "busy/1_96" : "idle/3_96",
             (unsigned long)active_gif_dsc.data_size,
             (long)lv_gif_get_frame_count(active_gif));
}

// ── 状态光环 ─────────────────────────────────────────────────
// 三种形态：聆听=蓝弧绕圈转 / 讲话=整圈青绿呼吸 / 待机=隐藏
// 每次切换前必须先 lv_anim_delete 掉旧动画，否则两个动画会同时写同一个属性
static void xiaozhi_ring_stop(void)
{
    if (status_ring == NULL)
    {
        return;
    }
    if (ring_anim_running)
    {
        lv_anim_delete(status_ring, xiaozhi_anim_ring_rotate_cb);
        lv_anim_delete(status_ring, xiaozhi_anim_ring_pulse_cb);
        ring_anim_running = false;
    }
}

static void xiaozhi_ring_set_mode(xiaozhi_status_enum st)
{
    if (status_ring == NULL)
    {
        return;
    }

    xiaozhi_ring_stop();

    if (st == XIAOZHI_STATUS_LISTENING || st == XIAOZHI_STATUS_STOPPING)
    {
        lv_obj_remove_flag(status_ring, LV_OBJ_FLAG_HIDDEN);
        // 用当前情绪色当基色（方案 B）：情绪没来过时它就是 COLOR_ACCENT
        lv_obj_set_style_arc_color(status_ring, lv_color_hex(current_emotion_color), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(status_ring, LV_OPA_COVER, LV_PART_INDICATOR);
        lv_arc_set_value(status_ring, 90); // 露出 1/4 圈
        lv_anim_init(&ring_anim);
        lv_anim_set_var(&ring_anim, status_ring);
        lv_anim_set_exec_cb(&ring_anim, xiaozhi_anim_ring_rotate_cb);
        lv_anim_set_values(&ring_anim, 0, 360);
        lv_anim_set_duration(&ring_anim, 1600);
        lv_anim_set_repeat_count(&ring_anim, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&ring_anim);
        ring_anim_running = true;
    }
    else if (st == XIAOZHI_STATUS_SPEAKING)
    {
        lv_obj_remove_flag(status_ring, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_arc_color(status_ring, lv_color_hex(current_emotion_color), LV_PART_INDICATOR);
        lv_arc_set_rotation(status_ring, 270);
        lv_arc_set_value(status_ring, 360); // 整圈
        lv_anim_init(&ring_anim);
        lv_anim_set_var(&ring_anim, status_ring);
        lv_anim_set_exec_cb(&ring_anim, xiaozhi_anim_ring_pulse_cb);
        lv_anim_set_values(&ring_anim, LV_OPA_30, LV_OPA_COVER);
        lv_anim_set_duration(&ring_anim, 700);
        lv_anim_set_reverse_duration(&ring_anim, 700); // 来回呼吸
        lv_anim_set_repeat_count(&ring_anim, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&ring_anim);
        ring_anim_running = true;
    }
    else
    {
        // 待机：藏起来，画面安静
        lv_obj_add_flag(status_ring, LV_OBJ_FLAG_HIDDEN);
    }
}

// ── 底部音量波形 ─────────────────────────────────────────────
// ⚠️ 这是"表现讲话中"的动画，不是真实音频幅度。
//    要做真幅度得从 xiaozhi_opus_decoder 解出的 PCM 算 RMS 再喂过来，改动大得多。
//    每根条错开相位 + 用不同周期，看起来才不像整齐的方阵。
static void xiaozhi_wave_set_active(bool on)
{
    if (wave_cont == NULL)
    {
        return;
    }

    if (on)
    {
        lv_obj_remove_flag(wave_cont, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < WAVE_BAR_COUNT; i++)
        {
            lv_anim_delete(wave_bars[i], xiaozhi_anim_bar_h_cb);
            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, wave_bars[i]);
            lv_anim_set_exec_cb(&a, xiaozhi_anim_bar_h_cb);
            // 中间的条最高，两侧递减，像个包络
            int mid = WAVE_BAR_COUNT / 2;
            int peak = 24 - 4 * (i > mid ? i - mid : mid - i);
            if (peak < 8)
            {
                peak = 8;
            }
            lv_anim_set_values(&a, 4, peak);
            // 周期各不相同（280~400ms），避免所有条同步跳动
            uint32_t dur = 280 + (uint32_t)i * 20;
            lv_anim_set_duration(&a, dur);
            lv_anim_set_reverse_duration(&a, dur);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            // 错开起跳时刻
            lv_anim_set_delay(&a, (uint32_t)i * 55);
            lv_anim_start(&a);
        }
    }
    else
    {
        for (int i = 0; i < WAVE_BAR_COUNT; i++)
        {
            lv_anim_delete(wave_bars[i], xiaozhi_anim_bar_h_cb);
        }
        lv_obj_add_flag(wave_cont, LV_OBJ_FLAG_HIDDEN);
    }
}

// 顶部提示栏跟随小智状态刷新。
// 🔴 为什么要单独起一个任务、而不是在状态变化的地方直接调 xiaozhi_display_tip：
//    状态是在两个绝对不能碰 LVGL 的上下文里被改的 ——
//    ① tts start/stop 在 websocket 组件自己的任务里（ws 事件回调是持 client->lock 同步跑的），
//       在里面调 lvgl_port_lock(0) 是无界等待，会把 ws 的收包线程押在屏幕刷新上；
//    ② VAD 翻转在 AFE 的 fetch 任务里，卡住它就会刷 "Ringbuffer of AFE(FEED) is full"。
//    所以这里改成低优先级任务轮询，只在状态真的变了才去拿 LVGL 锁。
static void xiaozhi_display_status_task(void *arg)
{
    xiaozhi_status_enum last = (xiaozhi_status_enum)(-1);
    bool last_conn = false;
    bool first_round = true;
    int wifi_tick = 0;
    // 放音乐是个"伪状态"，优先级高于 current_state（见下面的说明）
    bool last_music = false;
    const char *last_lyric = NULL;

    while (1)
    {
        xiaozhi_status_enum now = xiaozhi_handle.current_state;
        bool music_now = xiaozhi_music_is_playing();

        // ── 放音乐：当成优先级最高的伪状态 ──────────────────
        //
        // 🔑 为什么必须单独处理，而不是加进下面那个 switch：
        //    放音乐期间 current_state 恒为 IDLE（语音点歌路径在 main.c 里显式按回
        //    IDLE，按键路径也要求必须是 IDLE 才允许放），所以下面 `now != last`
        //    整块根本不会执行 —— 光靠 current_state 永远认不出"在放音乐"。
        //
        // 🔴 而且"音乐播完"这件事同样不改变 current_state，没有任何人会把动图切回去，
        //    所以退出音乐态时必须自己触发一次还原。
        if (music_now != last_music)
        {
            lvgl_port_lock(0);
            if (music_now)
            {
                tip_set_rainbow_locked("正在播放音乐");
                xiaozhi_display_set_accent(current_emotion_color, LV_OPA_COVER);
                xiaozhi_ring_set_mode(XIAOZHI_STATUS_SPEAKING); // 整圈呼吸
                xiaozhi_wave_set_active(true);
                xiaozhi_gif_set_kind(XIAOZHI_GIF_BUSY);
                // 🔴 必须把 stt_bubble 藏掉，否则会和歌词**叠在一起**。
                //    原来这里没藏，是因为老注释以为"放音乐期间没有语音识别，
                //    stt_bubble 一直是隐藏的" —— 那个假设是错的：
                //    **点歌本身就是一次语音识别**。"播放一首周杰伦的晴天" 会先
                //    走 xiaozhi_display_stt() 把气泡显示出来，紧接着音乐启动、
                //    歌词出现在 y=155，而气泡在 y=152 且从没人负责关掉它。
                //    两者正好压在同一条带上 -> 用户看到的"歌词重叠上一句说的话"。
                if (stt_bubble != NULL)
                {
                    lv_obj_add_flag(stt_bubble, LV_OBJ_FLAG_HIDDEN);
                }
                if (lyric_label != NULL)
                {
                    lv_label_set_text(lyric_label, "");
                    lv_obj_remove_flag(lyric_label, LV_OBJ_FLAG_HIDDEN);
                }
            }
            else
            {
                if (lyric_label != NULL)
                {
                    lv_obj_add_flag(lyric_label, LV_OBJ_FLAG_HIDDEN);
                }
                // 🔑 不在这里复制一份"按状态还原"的逻辑 —— 把 last 打成非法值，
                //    下一轮 `now != last` 自然成立，下面那个 switch 会把
                //    tip/动图/光环/波形全部按真实状态还原。只有一份还原逻辑。
                last = (xiaozhi_status_enum)(-1);
            }
            lvgl_port_unlock();
            last_music = music_now;
            last_lyric = NULL;
        }

        // 歌词跟着播放位置走。指针变了才刷，避免每 100ms 无谓重绘
        //（和下面连接状态、WiFi 格的做法一致）。
        // 100ms 的粒度对歌词够用 —— 人对字幕不同步的容忍度约 ±150ms，
        // 而真正的时间基准来自播放任务算出的已播字节数，不是这里的轮询。
        if (music_now)
        {
            const char *line = xiaozhi_music_lyric_line();
            if (line != last_lyric && lyric_label != NULL)
            {
                // 🌈 逐字染彩虹。每句用当前色相做起点 -> 换句时整条彩虹往前流一点。
                // 📌 缓冲 320 字节：源串是 MUSIC_LYRIC_TEXT(80) 字节，
                //    最坏情况（80 个 ASCII 字符）需 80×10=800 —— 但那不可能发生，
                //    80 字节的歌词最多 26 个汉字（3 字节/字）-> 26×11=286。
                //    真超了 rainbow_text 会按整字截断，不会越界也不会出乱码。
                static char colored[320];
                xiaozhi_lvgl_pro_rainbow_text(line != NULL ? line : "", colored, sizeof(colored),
                                              xiaozhi_lvgl_pro_rainbow_phase());
                lvgl_port_lock(0);
                lv_label_set_text(lyric_label, colored);
                lvgl_port_unlock();
                last_lyric = line;
            }

        }

        // 放音乐时不让对话状态的变化冲掉音乐界面
        if (now != last && !music_now)
        {
            lvgl_port_lock(0);
            switch (now)
            {
            case XIAOZHI_STATUS_LISTENING:
            case XIAOZHI_STATUS_STOPPING:
                // STOPPING = 用户已说完、还在编码上传，对用户来说仍然是"在听"
                tip_set_rainbow_locked("正在聆听中");
                // 蓝色 = 在听（与 GIF 主色同色系）
                xiaozhi_display_set_accent(current_emotion_color, LV_OPA_COVER);
                xiaozhi_ring_set_mode(now);
                xiaozhi_wave_set_active(false);
                xiaozhi_gif_set_kind(XIAOZHI_GIF_BUSY);
                break;
            case XIAOZHI_STATUS_SPEAKING:
                tip_set_rainbow_locked("正在讲话中");
                // 青绿 = 在说，和"在听"的蓝拉开区分，深底上都够亮
                xiaozhi_display_set_accent(current_emotion_color, LV_OPA_COVER);
                xiaozhi_ring_set_mode(now);
                xiaozhi_wave_set_active(true);
                xiaozhi_gif_set_kind(XIAOZHI_GIF_BUSY);
                break;
            case XIAOZHI_STATUS_IDLE:
            case XIAOZHI_STATUS_WAITING_FOR_SILENCE:
                tip_set_rainbow_locked("Ai 小智 Chat Bot");
                // 待机时把强调色压暗，画面安静下来
                // 待机：回到默认蓝并压暗，情绪色只在对话期间有效
                current_emotion_color = COLOR_ACCENT;
                xiaozhi_display_set_accent(COLOR_ACCENT, LV_OPA_40);
                xiaozhi_ring_set_mode(now);
                xiaozhi_wave_set_active(false);
                xiaozhi_gif_set_kind(XIAOZHI_GIF_IDLE);
                break;
            default:
                break;
            }
            lvgl_port_unlock();
            last = now;
        }

        // 连接状态：只在变化时才刷，避免每 100ms 无谓重绘。
        // 文字提示已经交给顶部胶囊，这里只管 spinner 的显隐
        bool conn_now = xiaozhi_handle.ws_handshake_done;
        if (conn_now != last_conn || first_round)
        {
            lvgl_port_lock(0);
            // 未连接时转 spinner，连上就藏起来。
            // spinner 自带内部动画，隐藏时 LVGL 不会重绘它，不再占带宽
            if (conn_spinner != NULL)
            {
                if (conn_now)
                {
                    lv_obj_add_flag(conn_spinner, LV_OBJ_FLAG_HIDDEN);
                }
                else
                {
                    lv_obj_remove_flag(conn_spinner, LV_OBJ_FLAG_HIDDEN);
                }
            }
            lvgl_port_unlock();
            last_conn = conn_now;
            first_round = false;
        }

        // WiFi 信号格：2 秒刷一次就够，rssi 本身变化很慢，
        // 而且 esp_wifi_sta_get_ap_info 每次都要进 WiFi 任务查询，别每 100ms 调
        if (++wifi_tick >= 20)
        {
            wifi_tick = 0;
            lvgl_port_lock(0);
            xiaozhi_display_update_wifi();
            lvgl_port_unlock();
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void xiaozhi_display_status_start(void)
{
    // 栈用内部内存（不走 PSRAM）：这个任务会拿 LVGL 锁并触发绘制
    xTaskCreatePinnedToCore(xiaozhi_display_status_task, "display_status",
                            3072, NULL, 3, NULL, 0);
}
void xiaozhi_display_text(char *text)
{
    // 🌈 逐字染彩虹。这条通道既显示小智的回答，也被音乐模块用来显示曲目名
    //    （xiaozhi_music.c:407 那句 xiaozhi_display_text(title)）。
    static char colored[512];
    xiaozhi_lvgl_pro_rainbow_text(text, colored, sizeof(colored),
                                  xiaozhi_lvgl_pro_rainbow_phase());
    lvgl_port_lock(0);
    lv_label_set_text(text_label, colored);

    // 字幕换句时淡入，避免文字"瞬变"显得突兀。
    // 只动 text_label 自己的 opa，脏区就是这一块，带宽代价可忽略
    lv_anim_delete(text_label, xiaozhi_anim_opa_cb);
    lv_obj_set_style_opa(text_label, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, text_label);
    lv_anim_set_exec_cb(&a, xiaozhi_anim_opa_cb);
    lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&a, 250);
    lv_anim_start(&a);
    lvgl_port_unlock();
}

// ── 方案 B：情绪驱动配色 ──────────────────────────────────────
// 服务器每句话都会发 {"type":"llm","emotion":"happy"} 之类（21 种，见协议）。
// 表情本身已经统一用 GIF，但这条语义信息不该浪费 —— 让它驱动光环和胶囊边框的颜色，
// 每句话画面都有变化，而且是真实语义驱动，不是随机装饰。
// 零 flash / 零 RAM 开销：只是改几个 style 值。
typedef struct
{
    const char *name;
    uint32_t color;
} xiaozhi_emotion_color_t;

// 配色思路：暖色=正向情绪、冷色=负向/沉静、紫=思考、橙红=激动。
// 全部挑的是在 #0B1B3A 深底上亮度足够的色（避免出现"看不见的环"）。
static const xiaozhi_emotion_color_t emotion_colors[] = {
    {"happy", 0xFFC53D},      // 暖金
    {"laughing", 0xFFD666},   // 更亮的金
    {"funny", 0xFFA940},      // 橙
    {"loving", 0xFF7875},     // 粉红
    {"kissy", 0xFF9C9C},      // 浅粉
    {"delicious", 0xFFB37A},  // 蜜橙
    {"confident", 0x36CFC9},  // 青
    {"cool", 0x40A9FF},       // 亮蓝
    {"relaxed", 0x95DE64},    // 草绿
    {"neutral", 0x3078F0},    // 默认蓝（与 GIF 主色一致）
    {"sleepy", 0x7C86C4},     // 灰紫
    {"thinking", 0x9254DE},   // 紫
    {"confused", 0xB37FEB},   // 浅紫
    {"winking", 0x5CDBD3},    // 青绿
    {"surprised", 0x69C0FF},  // 冰蓝
    {"shocked", 0xFF7A45},    // 橙红
    {"angry", 0xFF4D4F},      // 红
    {"crying", 0x4A90D9},     // 忧蓝
    {"sad", 0x5B8FF9},        // 靛蓝
    {"embarrassed", 0xFF85C0} // 桃
};
#define EMOTION_COLOR_COUNT (sizeof(emotion_colors) / sizeof(emotion_colors[0]))


// 表情已经统一换成 GIF 动图，服务器发来的 emotion 不再改变图案，
// 而是驱动配色（方案 B）。函数名保留，不改 main.c / xiaozhi_ws.c 的调用点。
void xiaozhi_display_emoji(char *emoji_name)
{
    uint32_t color = COLOR_ACCENT;

    if (emoji_name != NULL)
    {
        for (size_t i = 0; i < EMOTION_COLOR_COUNT; i++)
        {
            if (strcmp(emotion_colors[i].name, emoji_name) == 0)
            {
                color = emotion_colors[i].color;
                break;
            }
        }
    }

    current_emotion_color = color;
    ESP_LOGI(TAG, "情绪 %s -> 配色 #%06lX",
             emoji_name == NULL ? "(null)" : emoji_name, (unsigned long)color);

    lvgl_port_lock(0);
    // 胶囊边框和强调线立刻跟上
    xiaozhi_display_set_accent(color, LV_OPA_COVER);
    // 光环如果正在显示，也换成情绪色（保持它当前的动画形态不变）
    if (status_ring != NULL && !lv_obj_has_flag(status_ring, LV_OBJ_FLAG_HIDDEN))
    {
        lv_obj_set_style_arc_color(status_ring, lv_color_hex(color), LV_PART_INDICATOR);
    }
    // 波形条也跟着情绪走，画面统一
    for (int i = 0; i < WAVE_BAR_COUNT; i++)
    {
        if (wave_bars[i] != NULL)
        {
            lv_obj_set_style_bg_color(wave_bars[i], lv_color_hex(color), LV_PART_MAIN);
        }
    }
    if (active_gif != NULL)
    {
        lv_obj_remove_flag(active_gif, LV_OBJ_FLAG_HIDDEN);
        lv_gif_resume(active_gif);
    }
    lvgl_port_unlock();
}

bool xiaozhi_display_show_active_gif(void)
{
    bool loaded = false;

    lvgl_port_lock(0);

    if (active_gif == NULL)
    {
        // 用 EMBED_FILES 嵌进来的原始 GIF 字节流喂给 lv_gif：
        // cf 必须是 LV_COLOR_FORMAT_RAW，让 lv_image_src_get_type 认成 VARIABLE，
        // 由 lv_gif.c:541 的 GIF_openRAM 自己去解析画布尺寸，所以 w/h/stride 填 0 就行
        active_gif_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        active_gif_dsc.header.cf = LV_COLOR_FORMAT_RAW;
        active_gif_dsc.header.w = 0;
        active_gif_dsc.header.h = 0;
        active_gif_dsc.header.stride = 0;
        active_gif_dsc.data = idle_gif_start;
        active_gif_dsc.data_size = (uint32_t)(idle_gif_end - idle_gif_start);
        current_gif_kind = XIAOZHI_GIF_IDLE;

        active_gif = lv_gif_create(lv_screen_active());
        if (active_gif == NULL)
        {
            ESP_LOGE(TAG, "创建 GIF 部件失败");
            lvgl_port_unlock();
            return false;
        }

        // 这份动图有 58% 的像素是全透明的（实测），所以必须用带 alpha 的格式，
        // 否则透明区会被填成黑色，在浅灰底上是一块黑方块。
        // 画布内存已经由 xiaozhi_draw_buf_malloc 改到 PSRAM，不占 LVGL 那 64KB 池
        lv_gif_set_color_format(active_gif, LV_COLOR_FORMAT_ARGB8888);
        lv_gif_set_src(active_gif, &active_gif_dsc);
        lv_obj_set_size(active_gif, EMOJI_GIF_SIZE, EMOJI_GIF_SIZE);
        // 版面：顶部胶囊到 y=39、强调线到 y=44，动图从 y=50 开始，到 y=146
        lv_obj_align(active_gif, LV_ALIGN_TOP_MID, 0, 50);
    }

    loaded = lv_gif_is_loaded(active_gif);
    if (loaded)
    {
        lv_obj_remove_flag(active_gif, LV_OBJ_FLAG_HIDDEN);
        lv_gif_restart(active_gif);
        // 🔑 顺序不能反：lv_gif_restart() 内部会把 loop_count 置成 -1
        //    （lv_gif.c:136 "match the behavior of the old library"），
        //    而 lv_gif.c:702-705 里 loop_count < 0 是"播完一轮就 pause"；
        //    只有 loop_count == 0 两个分支都不进、timer 永不暂停 = 无限循环。
        //    所以必须在 restart 之后再置 0。
        lv_gif_set_loop_count(active_gif, 0);
        lv_obj_move_foreground(active_gif);
        // 光环是在 init 里先建的，但 GIF 是懒创建的（这里），所以 GIF 天然在上层。
        // 机器人压在光环上面是想要的效果：光环只从它四周露出来。
        // 但壁纸必须永远在最底：move_background 保证它不会被后建的对象顺序影响
        if (wallpaper != NULL)
        {
            lv_obj_move_background(wallpaper);
        }
        // 气泡位置是固定的（y=152/188），不再跟着 GIF 走
        ESP_LOGI(TAG, "动图加载成功: %lu 字节, %ld 帧",
                 (unsigned long)active_gif_dsc.data_size,
                 (long)lv_gif_get_frame_count(active_gif));
    }
    else
    {
        // 加载失败一般就是画布内存申请不到（看串口有没有 "Couldn't allocate memory for the gif"）
        ESP_LOGE(TAG, "动图加载失败，请检查 PSRAM 余量");
        lv_obj_delete(active_gif);
        active_gif = NULL;
    }

    lvgl_port_unlock();
    return loaded;
}

// void xiaozhi_display_test(void)
// {
//     lvgl_port_lock(0);
//     lv_obj_t *screen = lv_screen_active();

//     lv_obj_set_style_bg_color(screen, lv_color_hex(0x003a57), LV_PART_MAIN);

//     lv_obj_t *text_label = lv_label_create(screen);
//     lv_label_set_text(text_label, "Hello World!");
//     lv_obj_set_style_bg_color(text_label, lv_color_hex(0xFBC778), LV_PART_MAIN);
//     lv_obj_set_style_text_color(screen, lv_color_hex(0xffffff), LV_PART_MAIN);
//     lv_obj_set_style_bg_opa(text_label, LV_OPA_COVER, LV_PART_MAIN);
//     lv_obj_align(text_label, LV_ALIGN_CENTER, 0, 0);

//     lvgl_port_unlock();
// }

void xiaozhi_display_show_qrcode(char *data, uint32_t data_len)
{
    lvgl_port_lock(0);

    lv_color_t bg_color = lv_color_white();
    lv_color_t fg_color = lv_color_black();

    qr = lv_qrcode_create(lv_screen_active());
    lv_qrcode_set_size(qr, 200);
    lv_qrcode_set_dark_color(qr, fg_color);
    lv_qrcode_set_light_color(qr, bg_color);

    /*Set data*/

    lv_qrcode_update(qr, data, data_len);
    lv_obj_center(qr);

    // 🔑 深色背景下二维码必须保证"静默区"：码眼四周要有一圈纯白，
    //    否则深蓝底直接贴着黑色码块，很多手机扫不出来。
    //    纯黑/纯白也是对比度最高的组合，比原来的浅蓝配深蓝更容易识别。
    lv_obj_set_style_border_color(qr, bg_color, 0);
    lv_obj_set_style_border_width(qr, 10, 0);
    lv_obj_set_style_bg_color(qr, bg_color, 0);
    lv_obj_set_style_bg_opa(qr, LV_OPA_COVER, 0);

    lvgl_port_unlock();
}

void xiaozhi_display_delete_qrcode(void)
{
    if (qr == NULL)
    {
        return;
    }
    lvgl_port_lock(0);
    lv_obj_del(qr);
    qr = NULL;
    lvgl_port_unlock();
}
