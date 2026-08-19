#include "display/xiaozhi_lvgl_pro.h"

#include "common/common_types.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "lvgl.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define TAG "xiaozhi_lvgl_pro"

#define PRO_BG 0x0B1B3A
#define PRO_PANEL 0x12335E
#define PRO_ACCENT 0x3078F0
#define PRO_TEXT 0xE8EEF8
#define PRO_DIM 0x8AA0C4
#define PRO_OK 0x2BD9C0
#define PRO_WARN 0xFFC53D
#define PRO_ERROR 0xFF4D4F
#define PRO_MUTED 0x6B7890
#define RAINBOW_COLOR_COUNT 7
#define RAINBOW_HUE_STEPS 1536

extern const lv_font_t font_puhui_20_4;

static lv_obj_t *s_layer;
static lv_obj_t *s_volume_panel;
static lv_obj_t *s_volume_label;
static lv_obj_t *s_volume_bar;
static lv_obj_t *s_toast_panel;
static lv_obj_t *s_toast_label;
static lv_obj_t *s_clock_label;
static lv_obj_t *s_connection_dot;
static lv_obj_t *s_audio_ring;
static lv_obj_t *s_idle_ring;
static lv_obj_t *s_wake_ripple;
static lv_obj_t *s_song_label;
static lv_obj_t *s_progress_bar;

static lv_anim_t s_idle_anim;
static lv_anim_t s_ripple_size_anim;
static lv_anim_t s_ripple_opa_anim;
static lv_anim_t s_color_anim;
static lv_anim_t s_scan_anim;
static bool s_scan_anim_running;
static int32_t s_color_value = PRO_ACCENT;
static lv_grad_dsc_t s_rainbow_grad;
static uint16_t s_rainbow_hue;

static portMUX_TYPE s_pro_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_initialized;
static volatile bool s_wake_pending;
static volatile uint8_t s_audio_level;
static volatile int s_volume_pending;
static volatile bool s_muted_pending;
static volatile bool s_volume_dirty;
static volatile bool s_connection_dirty;
static volatile bool s_connected_pending;
static volatile bool s_handshake_pending;
static volatile bool s_connection_error_pending;
static volatile bool s_emotion_dirty;
static volatile uint32_t s_emotion_pending = PRO_ACCENT;
static volatile bool s_toast_dirty;
static char s_toast_pending[96];
static volatile bool s_music_dirty;
static volatile bool s_music_pending;
static volatile bool s_song_dirty;
static char s_song_pending[96];
static volatile bool s_progress_dirty;
static volatile uint32_t s_played_pending;
static volatile uint32_t s_total_pending;
static TickType_t s_toast_until;
static bool s_music_active;
static xiaozhi_status_enum s_last_state = (xiaozhi_status_enum)(-1);

static uint32_t emotion_color(const char *emotion)
{
    if (emotion == NULL) {
        return PRO_ACCENT;
    }
    if (strcmp(emotion, "happy") == 0) return 0xFFC53D;
    if (strcmp(emotion, "laughing") == 0) return 0xFFD666;
    if (strcmp(emotion, "funny") == 0) return 0xFFA940;
    if (strcmp(emotion, "loving") == 0) return 0xFF7875;
    if (strcmp(emotion, "confident") == 0) return 0x36CFC9;
    if (strcmp(emotion, "relaxed") == 0) return 0x95DE64;
    if (strcmp(emotion, "sleepy") == 0) return 0x7C86C4;
    if (strcmp(emotion, "thinking") == 0) return 0x9254DE;
    if (strcmp(emotion, "confused") == 0) return 0xB37FEB;
    if (strcmp(emotion, "surprised") == 0) return 0x69C0FF;
    if (strcmp(emotion, "shocked") == 0) return 0xFF7A45;
    if (strcmp(emotion, "angry") == 0) return PRO_ERROR;
    if (strcmp(emotion, "crying") == 0) return 0x4A90D9;
    if (strcmp(emotion, "sad") == 0) return 0x5B8FF9;
    return PRO_ACCENT;
}

static void set_common_color(uint32_t color)
{
    lv_color_t c = lv_color_hex(color);
    if (s_audio_ring != NULL) {
        lv_obj_set_style_arc_color(s_audio_ring, c, LV_PART_INDICATOR);
    }
    if (s_idle_ring != NULL) {
        lv_obj_set_style_arc_color(s_idle_ring, c, LV_PART_INDICATOR);
    }
    if (s_wake_ripple != NULL) {
        lv_obj_set_style_border_color(s_wake_ripple, c, LV_PART_MAIN);
    }
}

static void init_rainbow_gradient(void)
{
    static const uint32_t color_codes[RAINBOW_COLOR_COUNT] = {
        0xFF4D4F, // red
        0xFF9C3D, // orange
        0xFADB14, // yellow
        0x52C41A, // green
        0x13C2C2, // cyan
        0x1677FF, // blue
        0x9254DE  // violet
    };
    lv_color_t colors[RAINBOW_COLOR_COUNT];

    for (int i = 0; i < RAINBOW_COLOR_COUNT; i++) {
        colors[i] = lv_color_hex(color_codes[i]);
    }
    lv_grad_init_stops(&s_rainbow_grad, colors, NULL, NULL, RAINBOW_COLOR_COUNT);
    lv_grad_horizontal_init(&s_rainbow_grad);
}

static uint32_t rainbow_wheel_color(uint16_t hue)
{
    uint16_t segment = (hue / 256U) % 6U;
    uint8_t position = (uint8_t)(hue % 256U);
    uint8_t down = (uint8_t)(255U - position);
    uint8_t red;
    uint8_t green;
    uint8_t blue;

    switch (segment) {
    case 0: red = 255; green = position; blue = 0; break;
    case 1: red = down; green = 255; blue = 0; break;
    case 2: red = 0; green = 255; blue = position; break;
    case 3: red = 0; green = down; blue = 255; break;
    case 4: red = position; green = 0; blue = 255; break;
    default: red = 255; green = 0; blue = down; break;
    }

    return ((uint32_t)red << 16) | ((uint32_t)green << 8) | blue;
}

// 🌈 把一段 UTF-8 文本逐字染成彩虹，输出 LVGL 的 recolor 内联语法。
//
// 语法是 "#RRGGBB 文字#"，⚠️ 颜色参数后面那个**空格是必须的分隔符**，
// LVGL 解析到空格才提交颜色（lv_draw_label.c:431-472），且这个空格不会被画出来。
//
// 🔑 为什么滚动宽度不会被标记撑坏：测宽的三条路径
//    （lv_text.c:449 / lv_label.c:490 / lv_label.c:596）都会调 lv_text_is_cmd()
//    跳过命令字符，所以 SCROLL_CIRCULAR 的滚动距离按**可见字形**算，不含标记。
//
// 🔴 两个硬前提，漏一个就出乱码：
//    1. 调用方必须先 lv_label_set_recolor(obj, true)，否则标记原样显示在屏上
//    2. 目标 label **不能是 LV_LABEL_LONG_MODE_DOTS**。DOTS 靠字节偏移
//       dot_begin 塞 "..."（lv_label.c:1368-1388），它不认识 recolor 语法，
//       会把截断点落进颜色标记中间 → 屏上出现半截 "#FF9C"。
//
// hue_offset 让整条彩虹的起始色相整体平移 —— 换歌/换句时给个新值，
// 效果是彩虹"往前流了一点"，而不是每次都红橙黄死板重复。
void xiaozhi_lvgl_pro_rainbow_text(const char *src, char *dst, size_t dst_size, uint16_t hue_offset)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t out = 0;
    size_t i = 0;
    uint16_t hue = hue_offset;

    if (dst == NULL || dst_size == 0) {
        return;
    }
    dst[0] = '\0';
    if (src == NULL) {
        return;
    }

    while (src[i] != '\0') {
        // UTF-8 定长解析：0xxxxxxx=1 字节，110=2，1110=3（中文在这一档），11110=4
        unsigned char lead = (unsigned char)src[i];
        size_t char_len = 1;
        if ((lead & 0x80U) == 0x00U) char_len = 1;
        else if ((lead & 0xE0U) == 0xC0U) char_len = 2;
        else if ((lead & 0xF0U) == 0xE0U) char_len = 3;
        else if ((lead & 0xF8U) == 0xF0U) char_len = 4;
        // 非法前导字节按 1 字节吞掉，宁可显示乱码也不能死循环

        // 空格原样输出：LVGL 会把颜色参数后的第一个空格当分隔符吃掉，
        // 给空格套标记等于白占 9 字节。制表符同理。
        if (char_len == 1 && (lead == ' ' || lead == '\t')) {
            if (out + 2 > dst_size) break;
            dst[out++] = (char)lead;
            i += 1;
            continue;
        }

        // 截断保护：一个字占 "#RRGGBB "(8) + 字身 + "#"(1)，再留 '\0'。
        // 装不下就**整字**放弃 —— 绝不能写出半个标记，那会变成屏上的乱码。
        if (out + 8 + char_len + 1 + 1 > dst_size) {
            break;
        }

        uint32_t rgb = rainbow_wheel_color(hue);
        // 手写十六进制而不用 snprintf：这函数在 lvgl 锁里跑，snprintf 又慢又吃栈
        dst[out++] = '#';
        dst[out++] = HEX[(rgb >> 20) & 0xFU];
        dst[out++] = HEX[(rgb >> 16) & 0xFU];
        dst[out++] = HEX[(rgb >> 12) & 0xFU];
        dst[out++] = HEX[(rgb >> 8) & 0xFU];
        dst[out++] = HEX[(rgb >> 4) & 0xFU];
        dst[out++] = HEX[rgb & 0xFU];
        dst[out++] = ' ';
        for (size_t k = 0; k < char_len && src[i + k] != '\0'; k++) {
            dst[out++] = src[i + k];
        }
        dst[out++] = '#';

        i += char_len;
        // 每字推进 1/12 圈：相邻字拉得开，又不会跳得刺眼
        hue = (uint16_t)((hue + RAINBOW_HUE_STEPS / 12U) % RAINBOW_HUE_STEPS);
    }

    dst[out] = '\0';
}

// 给外部取一个"每次都往前走一点"的色相，用来做整体流动感。
// 主循环每 120ms 会推进 s_rainbow_hue，所以不同时刻调用拿到的相位不同。
uint16_t xiaozhi_lvgl_pro_rainbow_phase(void)
{
    return s_rainbow_hue;
}

static void color_anim_cb(void *var, int32_t value)
{
    (void)var;
    s_color_value = value;
    set_common_color((uint32_t)value & 0xFFFFFFU);
}

static void idle_opa_cb(void *var, int32_t value)
{
    lv_obj_set_style_arc_opa((lv_obj_t *)var, (lv_opa_t)value, LV_PART_INDICATOR);
}

static void ripple_size_cb(void *var, int32_t value)
{
    lv_obj_t *obj = (lv_obj_t *)var;
    lv_obj_set_size(obj, value, value);
    lv_obj_set_style_radius(obj, value / 2, LV_PART_MAIN);
    lv_obj_align(obj, LV_ALIGN_TOP_MID, 0, 98 - value / 2);
}

static void ripple_opa_cb(void *var, int32_t value)
{
    lv_obj_set_style_border_opa((lv_obj_t *)var, (lv_opa_t)value, LV_PART_MAIN);
}

static void ripple_done_cb(lv_anim_t *anim)
{
    (void)anim;
    if (s_wake_ripple != NULL) {
        lv_obj_add_flag(s_wake_ripple, LV_OBJ_FLAG_HIDDEN);
    }
}

static void scan_cb(void *var, int32_t value)
{
    lv_bar_set_value((lv_obj_t *)var, value, LV_ANIM_OFF);
}

static void show_wake_ripple(void)
{
    if (s_wake_ripple == NULL) {
        return;
    }
    lv_anim_delete(s_wake_ripple, ripple_size_cb);
    lv_anim_delete(s_wake_ripple, ripple_opa_cb);
    lv_obj_remove_flag(s_wake_ripple, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(s_wake_ripple, 96, 96);
    lv_obj_set_style_border_opa(s_wake_ripple, LV_OPA_80, LV_PART_MAIN);

    lv_anim_init(&s_ripple_size_anim);
    lv_anim_set_var(&s_ripple_size_anim, s_wake_ripple);
    lv_anim_set_values(&s_ripple_size_anim, 96, 156);
    lv_anim_set_duration(&s_ripple_size_anim, 720);
    lv_anim_set_exec_cb(&s_ripple_size_anim, ripple_size_cb);
    lv_anim_start(&s_ripple_size_anim);

    lv_anim_init(&s_ripple_opa_anim);
    lv_anim_set_var(&s_ripple_opa_anim, s_wake_ripple);
    lv_anim_set_values(&s_ripple_opa_anim, LV_OPA_80, 0);
    lv_anim_set_duration(&s_ripple_opa_anim, 720);
    lv_anim_set_exec_cb(&s_ripple_opa_anim, ripple_opa_cb);
    lv_anim_set_completed_cb(&s_ripple_opa_anim, ripple_done_cb);
    lv_anim_start(&s_ripple_opa_anim);
}

static void set_idle_mode(bool idle)
{
    if (s_idle_ring == NULL) {
        return;
    }
    lv_anim_delete(s_idle_ring, idle_opa_cb);
    if (!idle) {
        lv_obj_add_flag(s_idle_ring, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_remove_flag(s_idle_ring, LV_OBJ_FLAG_HIDDEN);
    lv_anim_init(&s_idle_anim);
    lv_anim_set_var(&s_idle_anim, s_idle_ring);
    lv_anim_set_values(&s_idle_anim, LV_OPA_20, LV_OPA_60);
    lv_anim_set_duration(&s_idle_anim, 1300);
    lv_anim_set_reverse_duration(&s_idle_anim, 1300);
    lv_anim_set_repeat_count(&s_idle_anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&s_idle_anim, idle_opa_cb);
    lv_anim_start(&s_idle_anim);
}

static void update_clock(void)
{
    // 🌈 时钟也染彩虹。这里每秒才走一次，且色相跟着 s_rainbow_hue 走，
    //    所以时钟会**真的在流动变色**（不像歌名只在换歌时定一次相位）。
    // 📌 时钟是纯 ASCII（"21:06" 5 字符）-> 最坏 5×10=50 字节，64 够用。
    char plain[8];
    static char colored[64];
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    if (local.tm_year >= 124) {
        lv_snprintf(plain, sizeof(plain), "%02d:%02d", local.tm_hour, local.tm_min);
    } else {
        lv_strcpy(plain, "--:--");
    }
    xiaozhi_lvgl_pro_rainbow_text(plain, colored, sizeof(colored), s_rainbow_hue);
    lv_label_set_text(s_clock_label, colored);
}

static void apply_connection(bool connected, bool handshake, bool error)
{
    uint32_t color = error ? PRO_ERROR : (handshake ? PRO_OK : (connected ? PRO_WARN : PRO_MUTED));
    lv_obj_set_style_bg_color(s_connection_dot, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_connection_dot, connected || error ? LV_OPA_COVER : LV_OPA_50, LV_PART_MAIN);
}

static void apply_pending(void)
{
    bool wake;
    bool volume_dirty;
    int volume;
    bool muted;
    bool connection_dirty;
    bool connected;
    bool handshake;
    bool error;
    bool emotion_dirty;
    uint32_t emotion;
    bool toast_dirty;
    char toast[sizeof(s_toast_pending)];
    bool music_dirty;
    bool music;
    bool song_dirty;
    char song[sizeof(s_song_pending)];
    bool progress_dirty;
    uint32_t played;
    uint32_t total;
    // 🌈 染色后的歌名。带标记后每个字要 9~11 字节，96 字节的源串最坏情况
    // （32 个 ASCII 字符 ×10）要 320 字节 -> 给 384。
    // 🔴 必须 static：这个函数跑在 lvgl_pro 任务里，那任务栈只有 4096
    //    （xiaozhi_lvgl_pro_init 尾部），384 字节放栈上是往紧张的地方添压力。
    //    static 走 .bss，且本函数只被单一任务调用，没有重入问题。
    static char rainbow_song[384];
    static char rainbow_toast[384];

    portENTER_CRITICAL(&s_pro_mux);
    wake = s_wake_pending;
    s_wake_pending = false;
    volume_dirty = s_volume_dirty;
    volume = s_volume_pending;
    muted = s_muted_pending;
    s_volume_dirty = false;
    connection_dirty = s_connection_dirty;
    connected = s_connected_pending;
    handshake = s_handshake_pending;
    error = s_connection_error_pending;
    s_connection_dirty = false;
    emotion_dirty = s_emotion_dirty;
    emotion = s_emotion_pending;
    s_emotion_dirty = false;
    toast_dirty = s_toast_dirty;
    memcpy(toast, s_toast_pending, sizeof(toast));
    s_toast_dirty = false;
    music_dirty = s_music_dirty;
    music = s_music_pending;
    s_music_dirty = false;
    song_dirty = s_song_dirty;
    memcpy(song, s_song_pending, sizeof(song));
    s_song_dirty = false;
    progress_dirty = s_progress_dirty;
    played = s_played_pending;
    total = s_total_pending;
    s_progress_dirty = false;
    portEXIT_CRITICAL(&s_pro_mux);

    if (wake) {
        lv_obj_move_foreground(s_layer);
        show_wake_ripple();
    }
    if (volume_dirty) {
        lv_obj_move_foreground(s_layer);
        if (volume < 0) volume = 0;
        if (volume > 100) volume = 100;
        // 🌈 音量也染色。
        // 📌 LV_SYMBOL_* 是 UTF-8 编码的私用区字符（3 字节，0xEFxxxx），
        //    我的 UTF-8 解析器按 1110xxxx 判成 3 字节 -> 会被当成一个"字"整体染色，
        //    喇叭图标和数字各自一个颜色，不会被拆坏。
        char plain[24];
        static char colored[192];
        lv_snprintf(plain, sizeof(plain), "%s %d",
                    muted ? LV_SYMBOL_MUTE : LV_SYMBOL_VOLUME_MID, volume);
        xiaozhi_lvgl_pro_rainbow_text(plain, colored, sizeof(colored), s_rainbow_hue);
        lv_label_set_text(s_volume_label, colored);
        lv_bar_set_value(s_volume_bar, volume, LV_ANIM_ON);
        lv_obj_remove_flag(s_volume_panel, LV_OBJ_FLAG_HIDDEN);
        s_toast_until = xTaskGetTickCount() + pdMS_TO_TICKS(1600);
    }
    if (connection_dirty) {
        apply_connection(connected, handshake, error);
    }
    if (emotion_dirty) {
        lv_anim_delete(&s_color_value, color_anim_cb);
        lv_anim_init(&s_color_anim);
        lv_anim_set_var(&s_color_anim, &s_color_value);
        lv_anim_set_values(&s_color_anim, s_color_value, (int32_t)emotion);
        lv_anim_set_duration(&s_color_anim, 280);
        lv_anim_set_exec_cb(&s_color_anim, color_anim_cb);
        lv_anim_start(&s_color_anim);
    }
    if (toast_dirty) {
        lv_obj_move_foreground(s_layer);
        // 🌈 toast 也染色（用户要求"屏上文字都改"）。
        // 🔴 但这里显示的是"连不上音乐服务""这首歌放不了"这类**报错**。
        //    彩虹会让报错看起来像装饰，且彩虹的蓝紫段（0x1677FF/0x9254DE）压在
        //    PRO_PANEL(0x12335E) 深蓝面板底上对比度很差 -> 所以这一处的取舍是：
        //    **染，但把色相强行钉在暖色区**（红->黄，色相 0..512），
        //    既是彩虹也保住"警告感"和对比度。要全彩就把 & 0x1FF 去掉。
        rainbow_toast[0] = '\0';
        xiaozhi_lvgl_pro_rainbow_text(toast, rainbow_toast, sizeof(rainbow_toast),
                                      (uint16_t)(s_rainbow_hue & 0x1FFU));
        lv_label_set_text(s_toast_label, rainbow_toast);
        lv_obj_remove_flag(s_toast_panel, LV_OBJ_FLAG_HIDDEN);
        s_toast_until = xTaskGetTickCount() + pdMS_TO_TICKS(1800);
    }
    if (music_dirty) {
        lv_obj_move_foreground(s_layer);
        s_music_active = music;
        if (music) {
            lv_obj_remove_flag(s_song_label, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_progress_bar, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_song_label, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_progress_bar, LV_OBJ_FLAG_HIDDEN);
            lv_anim_delete(s_progress_bar, scan_cb);
            s_scan_anim_running = false;
        }
    }
    if (song_dirty) {
        // 🌈 逐字染彩虹。用当前色相做起点 -> 每首歌的配色都往前挪一点，
        //    不会每次都是一样的红橙黄。
        // 🔴 只在换歌时染一次（不进 50ms 主循环）：重染要 lv_label_set_text()，
        //    那会 realloc 文本并**重启滚动动画**，放在主循环里会让歌名永远滚不动。
        rainbow_song[0] = '\0';
        xiaozhi_lvgl_pro_rainbow_text(song, rainbow_song, sizeof(rainbow_song), s_rainbow_hue);
        lv_label_set_text(s_song_label, rainbow_song);
        if (song[0] != '\0' && s_music_active) {
            lv_obj_remove_flag(s_song_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (progress_dirty) {
        if (total > 0) {
            uint32_t value = played >= total ? 1000 : (played * 1000U) / total;
            lv_bar_set_value(s_progress_bar, (int32_t)value, LV_ANIM_OFF);
            lv_anim_delete(s_progress_bar, scan_cb);
            s_scan_anim_running = false;
        } else if (s_music_active && !s_scan_anim_running) {
            lv_anim_init(&s_scan_anim);
            lv_anim_set_var(&s_scan_anim, s_progress_bar);
            lv_anim_set_values(&s_scan_anim, 0, 1000);
            lv_anim_set_duration(&s_scan_anim, 1200);
            lv_anim_set_repeat_count(&s_scan_anim, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_exec_cb(&s_scan_anim, scan_cb);
            lv_anim_start(&s_scan_anim);
            s_scan_anim_running = true;
        }
    }
}

static void xiaozhi_lvgl_pro_task(void *arg)
{
    (void)arg;
    TickType_t last_clock = 0;
    TickType_t last_rainbow = 0;
    uint8_t shown_level = 0;
    while (true) {
        lvgl_port_lock(0);
        apply_pending();

        xiaozhi_status_enum state = xiaozhi_handle.current_state;
        if (state != s_last_state) {
            set_idle_mode(state == XIAOZHI_STATUS_IDLE);
            if (s_audio_ring != NULL) {
                bool show = state == XIAOZHI_STATUS_LISTENING || state == XIAOZHI_STATUS_STOPPING;
                if (show) lv_obj_remove_flag(s_audio_ring, LV_OBJ_FLAG_HIDDEN);
                else lv_obj_add_flag(s_audio_ring, LV_OBJ_FLAG_HIDDEN);
            }
            s_last_state = state;
        }

        uint8_t target = s_audio_level;
        if (shown_level < target) shown_level++;
        if (shown_level > target) shown_level--;
        if (s_audio_ring != NULL && !lv_obj_has_flag(s_audio_ring, LV_OBJ_FLAG_HIDDEN)) {
            lv_arc_set_value(s_audio_ring, 12 + ((int32_t)shown_level * 168) / 100);
        }

        TickType_t now_tick = xTaskGetTickCount();
        if ((TickType_t)(now_tick - last_rainbow) >= pdMS_TO_TICKS(120)) {
            set_common_color(rainbow_wheel_color(s_rainbow_hue));
            s_rainbow_hue = (uint16_t)((s_rainbow_hue + 8U) % RAINBOW_HUE_STEPS);
            last_rainbow = now_tick;
        }
        if ((TickType_t)(now_tick - last_clock) >= pdMS_TO_TICKS(1000)) {
            update_clock();
            last_clock = now_tick;
        }
        if (s_volume_panel != NULL && s_toast_until != 0 && (int32_t)(now_tick - s_toast_until) >= 0) {
            lv_obj_add_flag(s_volume_panel, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_toast_panel, LV_OBJ_FLAG_HIDDEN);
            s_toast_until = 0;
        }
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void style_panel(lv_obj_t *obj)
{
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(obj, lv_color_hex(PRO_PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(obj, LV_OPA_90, LV_PART_MAIN);
    lv_obj_set_style_border_width(obj, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(obj, lv_color_hex(PRO_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_border_opa(obj, LV_OPA_40, LV_PART_MAIN);
    lv_obj_set_style_radius(obj, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(obj, 3, LV_PART_MAIN);
}

void xiaozhi_lvgl_pro_init(void)
{
    if (s_initialized) {
        return;
    }

    lvgl_port_lock(0);
    lv_obj_t *screen = lv_screen_active();
    s_layer = lv_obj_create(screen);
    lv_obj_remove_flag(s_layer, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_layer, 320, 240);
    lv_obj_set_pos(s_layer, 0, 0);
    lv_obj_set_style_bg_opa(s_layer, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_layer, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_layer, 0, LV_PART_MAIN);

    init_rainbow_gradient();

    s_volume_panel = lv_obj_create(s_layer);
    style_panel(s_volume_panel);
    lv_obj_set_size(s_volume_panel, 78, 28);
    lv_obj_align(s_volume_panel, LV_ALIGN_TOP_RIGHT, -5, 70);
    s_volume_label = lv_label_create(s_volume_panel);
    lv_obj_set_width(s_volume_label, 48);
    lv_obj_align(s_volume_label, LV_ALIGN_LEFT_MID, 2, 0);
    lv_label_set_recolor(s_volume_label, true);  // 🌈
    lv_obj_set_style_text_color(s_volume_label, lv_color_hex(PRO_TEXT), LV_PART_MAIN);

    s_volume_bar = lv_bar_create(s_volume_panel);
    lv_obj_set_size(s_volume_bar, 18, 5);
    lv_obj_align(s_volume_bar, LV_ALIGN_RIGHT_MID, -3, 0);
    lv_bar_set_range(s_volume_bar, 0, 100);
    lv_obj_set_style_bg_color(s_volume_bar, lv_color_hex(PRO_MUTED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_volume_bar, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_volume_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad(s_volume_bar, &s_rainbow_grad, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_volume_bar, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(s_volume_bar, 3, LV_PART_INDICATOR);
    lv_obj_add_flag(s_volume_panel, LV_OBJ_FLAG_HIDDEN);

    s_toast_panel = lv_obj_create(s_layer);
    style_panel(s_toast_panel);
    lv_obj_set_size(s_toast_panel, 260, 27);
    lv_obj_align(s_toast_panel, LV_ALIGN_TOP_MID, 0, 39);
    s_toast_label = lv_label_create(s_toast_panel);
    lv_obj_set_width(s_toast_label, 248);
    lv_obj_set_height(s_toast_label, 23);
    lv_obj_center(s_toast_label);
    // 🔴 从 DOTS 改成 SCROLL_CIRCULAR：DOTS 和 recolor 不能共存 ——
    //    DOTS 按**字节偏移** dot_begin 塞 "..."（lv_label.c:1368-1388），
    //    不认识 "#RRGGBB " 标记，截断点会落进标记中间 -> 屏上出现半截 "#FF9C"。
    //    代价：超过 248px（12 字）的长报错会循环滚动而不是显示省略号。
    //    实测现有 toast 文案（"连不上音乐服务" 7 字 / "这首歌放不了" 6 字 /
    //    "播放完毕" 4 字）全都短于 12 字，压根不会触发滚动，所以代价是零。
    lv_label_set_long_mode(s_toast_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_recolor(s_toast_label, true);
    lv_obj_set_style_text_align(s_toast_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_toast_label, lv_color_hex(PRO_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_toast_label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_add_flag(s_toast_panel, LV_OBJ_FLAG_HIDDEN);


    s_clock_label = lv_label_create(s_layer);
    lv_obj_set_width(s_clock_label, 52);
    lv_obj_align(s_clock_label, LV_ALIGN_TOP_LEFT, 8, 5);
    // 🌈 时钟染色。long mode 保持默认（WRAP）—— 没设过 DOTS，所以和 recolor 无冲突。
    lv_label_set_recolor(s_clock_label, true);
    lv_obj_set_style_text_font(s_clock_label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_clock_label, lv_color_hex(PRO_TEXT), LV_PART_MAIN);
    lv_label_set_text(s_clock_label, "--:--");


    s_connection_dot = lv_obj_create(s_layer);
    lv_obj_set_size(s_connection_dot, 8, 8);
    lv_obj_align(s_connection_dot, LV_ALIGN_TOP_RIGHT, -6, 33);
    lv_obj_remove_flag(s_connection_dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(s_connection_dot, 4, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_connection_dot, 0, LV_PART_MAIN);
    apply_connection(false, false, false);

    s_audio_ring = lv_arc_create(s_layer);
    lv_obj_set_size(s_audio_ring, 124, 124);
    lv_obj_align(s_audio_ring, LV_ALIGN_TOP_MID, 0, 30);
    lv_obj_remove_flag(s_audio_ring, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_arc_set_rotation(s_audio_ring, 270);
    lv_arc_set_bg_angles(s_audio_ring, 0, 360);
    lv_arc_set_range(s_audio_ring, 0, 180);
    lv_arc_set_value(s_audio_ring, 12);
    lv_obj_set_style_arc_width(s_audio_ring, 2, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_audio_ring, lv_color_hex(PRO_PANEL), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_audio_ring, LV_OPA_30, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_audio_ring, 2, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_audio_ring, lv_color_hex(PRO_ACCENT), LV_PART_INDICATOR);
    lv_obj_remove_style(s_audio_ring, NULL, LV_PART_KNOB);
    lv_obj_add_flag(s_audio_ring, LV_OBJ_FLAG_HIDDEN);

    s_idle_ring = lv_arc_create(s_layer);
    lv_obj_set_size(s_idle_ring, 106, 106);
    lv_obj_align(s_idle_ring, LV_ALIGN_TOP_MID, 0, 39);
    lv_obj_remove_flag(s_idle_ring, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_arc_set_rotation(s_idle_ring, 270);
    lv_arc_set_bg_angles(s_idle_ring, 0, 360);
    lv_arc_set_range(s_idle_ring, 0, 360);
    lv_arc_set_value(s_idle_ring, 360);
    lv_obj_set_style_arc_width(s_idle_ring, 1, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_idle_ring, LV_OPA_0, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_idle_ring, 1, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_idle_ring, lv_color_hex(PRO_ACCENT), LV_PART_INDICATOR);
    lv_obj_remove_style(s_idle_ring, NULL, LV_PART_KNOB);
    lv_obj_add_flag(s_idle_ring, LV_OBJ_FLAG_HIDDEN);

    s_wake_ripple = lv_obj_create(s_layer);
    lv_obj_set_size(s_wake_ripple, 96, 96);
    lv_obj_align(s_wake_ripple, LV_ALIGN_TOP_MID, 0, 50);
    lv_obj_remove_flag(s_wake_ripple, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(s_wake_ripple, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_wake_ripple, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_wake_ripple, lv_color_hex(PRO_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_border_opa(s_wake_ripple, LV_OPA_0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_wake_ripple, 48, LV_PART_MAIN);
    lv_obj_add_flag(s_wake_ripple, LV_OBJ_FLAG_HIDDEN);

    s_song_label = lv_label_create(s_layer);
    lv_obj_set_width(s_song_label, 88);
    lv_obj_set_height(s_song_label, 20);
    lv_obj_align(s_song_label, LV_ALIGN_TOP_RIGHT, -5, 108);
    lv_label_set_long_mode(s_song_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    // 🌈 开内联着色：歌名走 xiaozhi_lvgl_pro_rainbow_text() 逐字染色。
    //    ✅ 和 SCROLL_CIRCULAR 兼容 —— 测宽会跳过颜色标记（见该函数注释）
    lv_label_set_recolor(s_song_label, true);
    lv_obj_set_style_text_align(s_song_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_song_label, lv_color_hex(PRO_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_song_label, &font_puhui_20_4, LV_PART_MAIN);
    lv_label_set_text(s_song_label, "");
    lv_obj_add_flag(s_song_label, LV_OBJ_FLAG_HIDDEN);


    s_progress_bar = lv_bar_create(s_layer);
    lv_obj_set_size(s_progress_bar, 190, 3);
    lv_obj_align(s_progress_bar, LV_ALIGN_BOTTOM_MID, 0, -4);
    lv_bar_set_range(s_progress_bar, 0, 1000);
    lv_obj_set_style_bg_color(s_progress_bar, lv_color_hex(PRO_MUTED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_progress_bar, LV_OPA_40, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_progress_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad(s_progress_bar, &s_rainbow_grad, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_progress_bar, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(s_progress_bar, 2, LV_PART_INDICATOR);
    lv_obj_add_flag(s_progress_bar, LV_OBJ_FLAG_HIDDEN);

    s_initialized = true;
    lvgl_port_unlock();

    BaseType_t task_result = xTaskCreatePinnedToCore(xiaozhi_lvgl_pro_task, "lvgl_pro", 4096,
                                                     NULL, 2, NULL, 0);
    if (task_result != pdPASS) {
        ESP_LOGE(TAG, "LVGL enhancement task creation failed");
    }
}

void xiaozhi_lvgl_pro_on_wake(void)
{
    portENTER_CRITICAL(&s_pro_mux);
    s_wake_pending = true;
    portEXIT_CRITICAL(&s_pro_mux);
}

static uint32_t integer_sqrt_u64(uint64_t value)
{
    uint64_t result = 0;
    uint64_t bit = 1ULL << 62;
    while (bit > value) bit >>= 2;
    while (bit != 0) {
        if (value >= result + bit) {
            value -= result + bit;
            result = (result >> 1) + bit;
        } else {
            result >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)result;
}

void xiaozhi_lvgl_pro_on_audio_pcm(const int16_t *samples, size_t byte_len)
{
    if (samples == NULL || byte_len < sizeof(int16_t)) {
        return;
    }
    size_t count = byte_len / sizeof(int16_t);
    uint64_t sum = 0;
    for (size_t i = 0; i < count; i++) {
        int32_t value = samples[i];
        sum += (uint64_t)(value * value);
    }
    uint64_t mean = sum / count;
    uint32_t rms = integer_sqrt_u64(mean);
    uint32_t level = (rms * 100U) / 12000U;
    if (level > 100U) level = 100U;
    s_audio_level = (uint8_t)level;
}

void xiaozhi_lvgl_pro_set_volume(int volume, bool muted)
{
    portENTER_CRITICAL(&s_pro_mux);
    s_volume_pending = volume;
    s_muted_pending = muted;
    s_volume_dirty = true;
    portEXIT_CRITICAL(&s_pro_mux);
}

void xiaozhi_lvgl_pro_set_connection(bool connected, bool handshake_done, bool error)
{
    portENTER_CRITICAL(&s_pro_mux);
    s_connected_pending = connected;
    s_handshake_pending = handshake_done;
    s_connection_error_pending = error;
    s_connection_dirty = true;
    portEXIT_CRITICAL(&s_pro_mux);
}

void xiaozhi_lvgl_pro_set_emotion(const char *emotion)
{
    portENTER_CRITICAL(&s_pro_mux);
    s_emotion_pending = emotion_color(emotion);
    s_emotion_dirty = true;
    portEXIT_CRITICAL(&s_pro_mux);
}

void xiaozhi_lvgl_pro_toast(const char *text)
{
    if (text == NULL) return;
    portENTER_CRITICAL(&s_pro_mux);
    strncpy(s_toast_pending, text, sizeof(s_toast_pending) - 1);
    s_toast_pending[sizeof(s_toast_pending) - 1] = '\0';
    s_toast_dirty = true;
    portEXIT_CRITICAL(&s_pro_mux);
}

void xiaozhi_lvgl_pro_music_active(bool active)
{
    portENTER_CRITICAL(&s_pro_mux);
    s_music_pending = active;
    s_music_dirty = true;
    portEXIT_CRITICAL(&s_pro_mux);
}

void xiaozhi_lvgl_pro_set_song(const char *title)
{
    if (title == NULL) return;
    portENTER_CRITICAL(&s_pro_mux);
    strncpy(s_song_pending, title, sizeof(s_song_pending) - 1);
    s_song_pending[sizeof(s_song_pending) - 1] = '\0';
    s_song_dirty = true;
    portEXIT_CRITICAL(&s_pro_mux);
}

void xiaozhi_lvgl_pro_set_music_progress(uint32_t played_bytes, uint32_t total_bytes)
{
    portENTER_CRITICAL(&s_pro_mux);
    s_played_pending = played_bytes;
    s_total_pending = total_bytes;
    s_progress_dirty = true;
    portEXIT_CRITICAL(&s_pro_mux);
}
