#include "audio/xiaozhi_music.h"

#include "audio/xiaozhi_hard_codec.h"
#include "common/common_types.h"
#include "display/xiaozhi_display.h"
#include "display/xiaozhi_lvgl_pro.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define TAG "xiaozhi_music"

// 中转服务地址。服务端把任意 MP3 转成 16kHz 单声道裸 PCM 再吐给我们，
// 所以这里收到什么就能直接丢给 ES8311，不需要解码、不需要重采样。
//
// 🔴 为什么必须服务端转码：网易云给的是 48000Hz/320kbps/立体声 MP3（实测），
//    而本工程的 ES8311 是全双工共享 BCLK/WS（i2s_new_channel 同时给 tx/rx，
//    i2s_std.c 会自动 share_bck_ws(true)），改播放采样率会连带把录音采样率也改掉，
//    而 AFE/WakeNet 只吃 16kHz —— 一放音乐唤醒词就失效。
//
// ⚠️ 下面这个宏现在只是**兜底** —— 正常情况下靠 music_discover_server()
//    在局域网里问出来，所以换网络（家里路由器 <-> 手机热点）、路由器重新分配
//    IP，都不用改这里重烧。自发现失败时才退回这个写死的值。
#ifndef XIAOZHI_MUSIC_SERVER
#define XIAOZHI_MUSIC_SERVER "http://192.168.31.59:8000"
#endif

// ── 自发现 ──────────────────────────────────────────────
//
// 往局域网广播一个小包，电脑上的中转服务回一句自己的地址。
//
// 🔑 为什么用裸 UDP 而不是 mDNS：
//    ① mDNS 要加 espressif/mdns 组件 = 动 idf_component.yml，而本工程
//       8/15 因为动了一行版本号就触发整个依赖树重新求解，esp_lvgl_port
//       被顶到 2.9.0 引发 IWDT 死锁，旧 dependencies.lock 还被覆盖回不去。
//       裸 UDP 只用已有的 lwIP socket，一个新依赖都不加。
//    ② 电脑侧要广告自定义名字得装 zeroconf；Windows 自带的响应器只认本机
//       主机名，而那台机器主机名是中文，对外要变成 punycode，没法当配置用。
#define MUSIC_DISCOVER_PORT 8001
#define MUSIC_DISCOVER_MAGIC "XIAOZHI_MUSIC?"
#define MUSIC_DISCOVER_REPLY "XIAOZHI_MUSIC="
// 每次等多久、试几次。3×400ms = 最坏 1.2 秒，只在第一次放歌时付这个代价
#define MUSIC_DISCOVER_TIMEOUT_US 400000
#define MUSIC_DISCOVER_TRIES 3

// 每次从 HTTP 读多少
#define MUSIC_READ_CHUNK 2048
// 每次丢给 codec 多少。1024 B = 32ms 音频，停止请求最多晚这么久生效
#define MUSIC_WRITE_CHUNK 1024

// 🔑 下载任务和播放任务之间的缓冲，这是"不断音"的关键。
//    16kHz 单声道 16bit = 32000 B/s，所以 96KB ≈ 3 秒。
//    为什么必须有：esp_codec_dev_write 是按实时速率阻塞的，单任务"读一块-播一块"
//    时谁也不去收 TCP，抗抖动能力只有 DMA(90ms) + lwIP socket 缓冲(~180ms)，
//    WiFi 稍微一顿就断音。参考项目 Maggotxy/xiaozhi-esp32-music 同样是
//    下载线程 + 播放线程 + 大缓冲（它是 32KB 起播 / 256KB 上限）。
#define MUSIC_RING_BYTES (96 * 1024)
// 攒够这么多才出声，抵抗起播阶段的抖动。24KB ≈ 0.75 秒
#define MUSIC_PREBUFFER (24 * 1024)

// 服务端半死（连接还在但一直不给数据）时，别无限等下去
#define MUSIC_STALL_LIMIT 300 // ×20ms = 6 秒

// ── 歌词 ────────────────────────────────────────────────
//
// 服务端 /lyric 已经把脏活干完了（滤掉作词作曲那些元信息行、按毫秒排好序、
// 按 UTF-8 字符边界截断），设备侧只需要按时间往前推。
//
// 🔴 为什么歌词不由设备去抓：妖狐的歌词接口是 HTTPS，ESP32 上每条 TLS 连接
//    约要 20KB 内部 RAM，而下载任务的内部栈只有 6KB（见本文件底部注释）。
//    TLS 交给电脑上的 python 做，设备这边全程明文 HTTP。
#define MUSIC_LYRIC_MAX 120  // 最多存多少句，和服务端的 LYRIC_MAX_LINES 对应
#define MUSIC_LYRIC_TEXT 80  // 单句最多多少字节，比服务端的 78 多留一个终止符

// 🔴 播放位置必须减掉这个才是"耳朵听到的位置"。
//    played 是在 esp_codec_dev_write **返回之后**才累加的，而那个函数只保证
//    数据进了 I2S 的 DMA 环，不代表已经从喇叭出来了。
//    环深 = dma_desc_num(6) × dma_frame_num(240) × 2 字节 = 2880 B = 90ms
//    （见 xiaozhi_hard_codec.c 里 I2S 的配置）。不减的话歌词整体早 90ms。
#define MUSIC_DMA_LEAD 2880

// 16kHz / 单声道 / 16bit  ->  32 字节 = 1 毫秒。服务端用的是同一个换算。
#define MUSIC_BYTES_PER_MS 32

typedef struct
{
    uint32_t ms;                    // 这句该在第几毫秒出现
    char text[MUSIC_LYRIC_TEXT];
} music_lyric_t;

static RingbufHandle_t s_music_ring = NULL;
static volatile bool s_stop_req = false;
static volatile bool s_down_running = false;
static volatile bool s_play_running = false;
static char s_song[96];
// 语音点歌时先把歌名暂存在这里（ws 事件回调里只做拷贝），再由业务任务取走
static char s_pending[96];

// 歌词数组和环形缓冲一样"只分配一次，永不释放"，理由见 xiaozhi_music_play()：
// 释放它就要回答"哪个任务负责释放"，而显示任务随时可能正在读它。
// 120 × 84 = 10,080 字节 PSRAM，代价可以接受。
static music_lyric_t *s_lyrics = NULL;
static volatile int s_lyric_count = 0;
// 当前该显示第几句。-1 = 还没到第一句（前奏期间屏上不显示歌词）
static volatile int s_lyric_idx = -1;
static volatile uint32_t s_music_total = 0;

// 🔑 播放中 = 两个任务里还有任何一个活着。
//    这样就没有"谁来负责把 s_playing 置回 false"的归属问题，
//    也不会出现一个任务已退出、另一个还在写 codec 却报"没在播"的窗口。
bool xiaozhi_music_is_playing(void)
{
    return s_down_running || s_play_running;
}

void xiaozhi_music_stop(void)
{
    if (xiaozhi_music_is_playing())
    {
        ESP_LOGI(TAG, "请求停止播放");
        s_stop_req = true;
    }
}

// URL 里的歌名必须做 percent-encoding，否则中文和空格会让请求行非法。
// 只保留 RFC3986 的 unreserved 字符，其余一律 %XX。
static void url_encode(const char *in, char *out, size_t out_size)
{
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p != '\0'; p++)
    {
        unsigned char c = *p;
        bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') ||
                          c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved)
        {
            if (o + 2 > out_size)
            {
                break;
            }
            out[o++] = (char)c;
        }
        else
        {
            if (o + 4 > out_size)
            {
                break;
            }
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0x0F];
        }
    }
    out[o] = '\0';
}

// 📌 这里原来有个 url_decode()，是给 /play 的 X-Song-Title 响应头解码用的。
//    那条路已经证明走不通（esp_http_client_get_header 查的是请求头），
//    曲目名改由 /lyric 的 body 直接下发明文，所以这个函数一并删掉了。

static size_t music_ring_waiting(void)
{
    UBaseType_t waiting = 0;
    if (s_music_ring == NULL)
    {
        return 0;
    }
    // BYTEBUF 类型下这个出参就是字节数（ringbuf.h:500 原文
    // "number of items (bytes for byte buffer) waiting to be retrieved"）
    vRingbufferGetInfo(s_music_ring, NULL, NULL, NULL, NULL, &waiting);
    return (size_t)waiting;
}

// 起播前把上一首可能残留的数据倒干净，否则会先放出上一首的尾巴
static void music_ring_drain(void)
{
    if (s_music_ring == NULL)
    {
        return;
    }
    while (1)
    {
        size_t got = 0;
        void *p = xRingbufferReceiveUpTo(s_music_ring, &got, 0, MUSIC_READ_CHUNK);
        if (p == NULL)
        {
            break;
        }
        vRingbufferReturnItem(s_music_ring, p);
    }
}

// 自发现拿到的中转服务地址。空 = 还没发现过，用写死的宏兜底。
// 只在下载任务里写，其它地方只读，所以不需要锁。
static char s_server[80];

static const char *music_server_base(void)
{
    return s_server[0] != '\0' ? s_server : XIAOZHI_MUSIC_SERVER;
}

// 往局域网广播一声，问中转服务在哪。成功则把地址存进 s_server。
//
// 🔑 只在下载任务里调 —— 那个任务的栈在**内部 RAM**，而 socket 属于网络栈，
//    不能放 PSRAM 栈（CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY 的 Kconfig
//    帮助写明"只能用于栈从不在 cache 关闭时被访问的任务"）。
static bool music_discover_server(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0)
    {
        ESP_LOGW(TAG, "自发现: 建 socket 失败(errno=%d)", errno);
        return false;
    }

    int on = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    struct timeval tv = {
        .tv_sec = 0,
        .tv_usec = MUSIC_DISCOVER_TIMEOUT_US,
    };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(MUSIC_DISCOVER_PORT);
    to.sin_addr.s_addr = htonl(INADDR_BROADCAST); // 255.255.255.255

    const size_t prefix_len = strlen(MUSIC_DISCOVER_REPLY);
    bool found = false;

    for (int i = 0; i < MUSIC_DISCOVER_TRIES && !found; i++)
    {
        int sent = sendto(sock, MUSIC_DISCOVER_MAGIC, strlen(MUSIC_DISCOVER_MAGIC), 0,
                          (struct sockaddr *)&to, sizeof(to));
        if (sent < 0)
        {
            ESP_LOGW(TAG, "自发现: 广播失败(errno=%d)", errno);
            break; // 发不出去，再试也是白试
        }

        char buf[96];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf) - 1, 0,
                         (struct sockaddr *)&from, &from_len);
        if (n <= 0)
        {
            continue; // 超时，再喊一次
        }
        buf[n] = '\0';

        // 只认带前缀的回包 —— 局域网里 8001 端口上可能有别的东西在说话
        if (strncmp(buf, MUSIC_DISCOVER_REPLY, prefix_len) != 0)
        {
            continue;
        }
        const char *url = buf + prefix_len;
        if (strncmp(url, "http://", 7) != 0)
        {
            ESP_LOGW(TAG, "自发现: 回包不是 http 地址，忽略: %s", url);
            continue;
        }
        strncpy(s_server, url, sizeof(s_server) - 1);
        s_server[sizeof(s_server) - 1] = '\0';
        found = true;
    }

    close(sock);
    return found;
}

// ── 歌词：向服务端要一次，解析进 s_lyrics ────────────────
//
// 服务端 /lyric 返回的是纯文本，每行一条，制表符分隔：
//     TITLE<TAB>演员 (Cover 薛之谦) - Fashion坚
//     L<TAB>21644<TAB>简单点
//     L<TAB>25823<TAB>说话的方式简单点
//
// 🔑 曲目名也从这里拿，不用 /play 的 X-Song-Title 响应头 ——
//    esp_http_client_get_header() 查的是**请求头**（IDF v5.3.4
//    esp_http_client.c:359 = http_header_get(client->request->headers, ...)，
//    官方注释第一句就写着 "Get http request header"），响应头压根没存下来，
//    那条路走不通。原来那段取 X-Song-Title 的代码从来没执行过，曲目名一直没显示。
//
// 失败不影响放歌：拿不到就是没歌词，照常出声。
static void music_fetch_lyrics(void)
{
    s_lyric_count = 0;
    s_lyric_idx = -1;

    if (s_lyrics == NULL)
    {
        s_lyrics = heap_caps_malloc(sizeof(music_lyric_t) * MUSIC_LYRIC_MAX,
                                    MALLOC_CAP_SPIRAM);
        if (s_lyrics == NULL)
        {
            ESP_LOGW(TAG, "歌词缓冲申请失败(%u 字节)，本次不显示歌词",
                     (unsigned)(sizeof(music_lyric_t) * MUSIC_LYRIC_MAX));
            return;
        }
    }

    char encoded[192];
    url_encode(s_song, encoded, sizeof(encoded));

    char url[320];
    snprintf(url, sizeof(url), "%s/lyric?song=%s", music_server_base(), encoded);

    // 🔴 必须是独立的 client，不能复用 /play 那个 —— 那个在 fetch_headers 之后
    //    正处在流式收 PCM 的状态，对它 set_url/open 会把音频流直接废掉。
    //
    // 🔴🔴 2026-08-19：超时 5000 -> 15000。原来的注释写「超时给短的：歌词是附加
    //    功能，绝不能拖慢音乐起播」—— 这个想法对，但 5 秒这个值实测太小，
    //    直接导致「**能放歌但一句歌词都看不到**」：
    //      妖狐的歌词接口 /api/music/lrc 单次实测 **8250ms**，
    //      加上服务端还得先 pick_playable 选版（约 1.3s，选版缓存已命中时），
    //      /lyric 端到端实测 9.0~19.7s。而 /play 的超时是 15000ms，
    //      所以音乐照放、歌词每次都在 5 秒时被掐掉，
    //      设备端只留下一句 "歌词请求连不上，跳过歌词"，
    //      服务端日志里却明明白白写着 "-> 50 句"，两头对不上，极难查。
    //
    // 🔑 为什么拖慢起播的顾虑不成立：本函数在 music_download_task 里、
    //    在开始收 PCM **之前**串行调用一次，而设备侧有 96KB 环形缓冲 +
    //    预缓冲 24576 字节才出声 —— 慢的是"按下到出声"的那一次，不是播放本身。
    //    真要彻底不阻塞得把歌词挪到独立任务（方案 C），本次没做。
    //
    // 📌 配套改动：服务端 music_server.py 加了歌词缓存（按 (source, song_id) 存
    //    解析后的歌词行），第二次起 _lrc_fetch 那 8.2 秒直接省掉，
    //    /lyric 回到约 1.5s。所以 15000 只是"第一次也能等到"的保险，
    //    常态下根本用不到这么久。
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .buffer_size = 1024,
        .method = HTTP_METHOD_GET,
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL)
    {
        ESP_LOGW(TAG, "歌词请求创建失败");
        return;
    }

    if (esp_http_client_open(cli, 0) != ESP_OK)
    {
        ESP_LOGW(TAG, "歌词请求连不上，跳过歌词");
        esp_http_client_cleanup(cli);
        return;
    }
    esp_http_client_fetch_headers(cli);
    if (esp_http_client_get_status_code(cli) != 200)
    {
        ESP_LOGW(TAG, "歌词接口返回 %d，跳过歌词",
                 esp_http_client_get_status_code(cli));
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return;
    }

    // 整个响应最大约 120 × 90 ≈ 11KB，一次读进 PSRAM 再按行切，
    // 比"边读边拼行"简单得多，也不用处理跨读缓冲的半行。
    const size_t cap = 16 * 1024;
    char *body = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (body == NULL)
    {
        ESP_LOGW(TAG, "歌词读缓冲申请失败");
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return;
    }

    size_t len = 0;
    while (len < cap - 1)
    {
        int n = esp_http_client_read(cli, body + len, (int)(cap - 1 - len));
        if (n <= 0)
        {
            break; // 0 = 读完，负数 = 出错，两种都是停下
        }
        len += (size_t)n;
    }
    body[len] = '\0';
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);

    // 按行切。服务端用 '\n'，这里对 '\r' 也做兼容（万一以后换了实现）
    int count = 0;
    char *save = body;
    while (save != NULL && *save != '\0' && count < MUSIC_LYRIC_MAX)
    {
        char *line = save;
        char *nl = strchr(save, '\n');
        if (nl != NULL)
        {
            *nl = '\0';
            save = nl + 1;
        }
        else
        {
            save = NULL;
        }
        size_t ll = strlen(line);
        if (ll > 0 && line[ll - 1] == '\r')
        {
            line[ll - 1] = '\0';
        }

        if (strncmp(line, "TITLE\t", 6) == 0)
        {
            const char *title = line + 6;
            if (*title != '\0')
            {
                ESP_LOGI(TAG, "曲目: %s", title);
                // 服务端可能因为版权换了别的版本，显示它**实际选中**的那一版
                xiaozhi_display_text((char *)title);
                xiaozhi_lvgl_pro_set_song(title);
            }
            continue;
        }

        if (strncmp(line, "L\t", 2) == 0)
        {
            char *p = line + 2;
            char *tab = strchr(p, '\t');
            if (tab == NULL)
            {
                continue; // 没有第二个制表符，格式不对，跳过这行
            }
            *tab = '\0';
            const char *text = tab + 1;
            if (*text == '\0')
            {
                continue;
            }
            s_lyrics[count].ms = (uint32_t)strtoul(p, NULL, 10);
            strncpy(s_lyrics[count].text, text, MUSIC_LYRIC_TEXT - 1);
            s_lyrics[count].text[MUSIC_LYRIC_TEXT - 1] = '\0';
            count++;
        }
    }

    heap_caps_free(body);
    // 先写 count，再让播放任务去读 —— 数组内容此时已经填好了
    s_lyric_count = count;
    ESP_LOGI(TAG, "歌词 %d 句", count);
}

// 当前该显示的歌词。返回 PSRAM 里的常驻字符串，不用调用方释放。
const char *xiaozhi_music_lyric_line(void)
{
    int idx = s_lyric_idx;
    if (s_lyrics == NULL || idx < 0 || idx >= s_lyric_count)
    {
        return NULL;
    }
    return s_lyrics[idx].text;
}

// ── 下载任务：HTTP -> 环形缓冲 ──────────────────────────
static void music_download_task(void *arg)
{
    // 第一次放歌时先问一下中转服务在哪。发现结果缓存在 s_server 里，
    // 之后每首歌直接复用，只有连不上时才会被清掉重新发现（见下面 open 失败那支）。
    if (s_server[0] == '\0')
    {
        if (music_discover_server())
        {
            ESP_LOGI(TAG, "自发现: 中转服务在 %s", s_server);
        }
        else
        {
            ESP_LOGW(TAG, "自发现: 没人应答，退回写死的地址 %s", XIAOZHI_MUSIC_SERVER);
        }
    }

    char encoded[192];
    url_encode(s_song, encoded, sizeof(encoded));

    char url[320];
    snprintf(url, sizeof(url), "%s/play?song=%s", music_server_base(), encoded);
    ESP_LOGI(TAG, "开始播放: %s", s_song);
    ESP_LOGI(TAG, "请求: %s", url);

    // 🔑 先要歌词，再开 PCM 流。顺序不能反 ——
    //    服务端是"先起 ffmpeg、先读到第一块 PCM 才回 200"的，PCM 流一旦开起来，
    //    我们在这边多花几百毫秒去做另一次 HTTP 往返，ffmpeg 的管道和 TCP 窗口
    //    会先被填满，首声延迟被直接推长，还会吃掉预缓冲的抖动余量。
    //    而且 /lyric 会把服务端的选版结果写进它的缓存，紧接着的 /play 直接命中，
    //    反而更快（实测首字节 1.72s -> 0.59s）。
    music_fetch_lyrics();

    esp_http_client_config_t cfg = {
        .url = url,
        // 服务端要先查妖狐（可能要试多个搜索结果）再起 ffmpeg，
        // 而且它是拿到第一块真实 PCM 才回 200 的，所以首字节可能要等几秒
        .timeout_ms = 15000,
        .buffer_size = MUSIC_READ_CHUNK,
        .method = HTTP_METHOD_GET,
        .disable_auto_redirect = false,
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL)
    {
        ESP_LOGE(TAG, "HTTP 客户端创建失败");
        goto done;
    }

    esp_err_t err = esp_http_client_open(cli, 0);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "连接中转服务失败: %s（服务端跑了吗？IP 对吗？）",
                 esp_err_to_name(err));
        // 🔑 把自发现的结果作废：换了网络之后缓存的地址就是错的，
        //    下一首歌会重新广播去问。这样用户换 WiFi 不用重烧固件。
        s_server[0] = '\0';
        xiaozhi_display_tip("连不上音乐服务");
        esp_http_client_cleanup(cli);
        goto done;
    }

    // 必须调，否则后面 read 拿不到 body（chunked 编码要先解析响应头）
    int64_t clen = esp_http_client_fetch_headers(cli);
    int status = esp_http_client_get_status_code(cli);
    s_music_total = clen > 0 ? (uint32_t)clen : 0;
    xiaozhi_lvgl_pro_set_music_progress(0, s_music_total);
    ESP_LOGI(TAG, "HTTP %d, content_length=%lld（chunked 时为 -1，正常）",
             status, (long long)clen);

    // 🔴 服务端只有在 ffmpeg 真吐出第一块 PCM 之后才回 200；
    //    解析不到/版权受限/转码失败时它回 502 并在 body 里写明原因。
    if (status != 200)
    {
        char reason[160] = {0};
        int got = esp_http_client_read(cli, reason, sizeof(reason) - 1);
        if (got > 0)
        {
            reason[got] = '\0';
            ESP_LOGE(TAG, "服务端返回 %d: %s", status, reason);
        }
        else
        {
            ESP_LOGE(TAG, "服务端返回 %d，放弃播放", status);
        }
        xiaozhi_display_tip("这首歌放不了");
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        goto done;
    }

    // 曲目名已经在 music_fetch_lyrics() 里上过屏了。
    // 这里原来有一段读 X-Song-Title 响应头的代码，**已删除** ——
    // esp_http_client_get_header() 查的是请求头不是响应头，那段从来没执行过。

    uint8_t *buf = heap_caps_malloc(MUSIC_READ_CHUNK, MALLOC_CAP_SPIRAM);
    if (buf == NULL)
    {
        ESP_LOGE(TAG, "PCM 读缓冲申请失败");
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        goto done;
    }

    size_t total = 0;
    int stall = 0;

    while (!s_stop_req)
    {
        int n = esp_http_client_read(cli, (char *)buf, MUSIC_READ_CHUNK);
        if (n < 0)
        {
            ESP_LOGW(TAG, "读取出错，结束下载");
            break;
        }
        if (n == 0)
        {
            // chunked 流正常结束
            if (esp_http_client_is_complete_data_received(cli))
            {
                ESP_LOGI(TAG, "整首已下载完（%u 字节）", (unsigned)total);
                break;
            }
            // 服务端还在转码，稍等再读。但不能无限等：
            // 连接还在、数据却一直不来（服务端卡死/ffmpeg 挂了）时要主动退出
            if (++stall > MUSIC_STALL_LIMIT)
            {
                ESP_LOGW(TAG, "服务端 %d ms 没给数据，放弃", MUSIC_STALL_LIMIT * 20);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        stall = 0;
        total += (size_t)n;

        // 🔑 缓冲满了要等，绝对不能丢 —— 音乐是连续流，丢一块就是一声爆音。
        //    等的时候必须响应停止请求，否则按了停止还要等缓冲被播空。
        while (xRingbufferSend(s_music_ring, buf, (size_t)n, pdMS_TO_TICKS(200)) != pdTRUE)
        {
            if (s_stop_req)
            {
                break;
            }
        }
    }

    heap_caps_free(buf);
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);

done:
    s_down_running = false;
    vTaskDelete(NULL);
}

// ── 播放任务：环形缓冲 -> ES8311 ────────────────────────
static void music_play_task(void *arg)
{
    // 1) 预缓冲。攒够 MUSIC_PREBUFFER 再出声；
    //    但如果下载任务已经结束（很短的歌、或者一上来就连不上），就别等了。
    while (!s_stop_req && s_down_running && music_ring_waiting() < MUSIC_PREBUFFER)
    {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    size_t prebuffered = music_ring_waiting();
    if (prebuffered == 0)
    {
        // 下载压根没成功（错误原因下载任务已经打过日志+上过屏），直接收尾，
        // 别打"预缓冲 0 字节，开始出声"那种自相矛盾的日志
        ESP_LOGW(TAG, "没有拿到任何音频数据，放弃播放");
        s_stop_req = true;
        s_play_running = false;
        xiaozhi_lvgl_pro_music_active(false);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "预缓冲 %u 字节(%.2f 秒)，开始出声",
             (unsigned)prebuffered, (float)prebuffered / 32000.0f);

    size_t played = 0;

    // 2) 播放。esp_codec_dev_write 按 16kHz 实时速率阻塞，
    //    整条链的节奏由它卡住，不需要我们自己做节流。
    while (!s_stop_req)
    {
        size_t got = 0;
        void *p = xRingbufferReceiveUpTo(s_music_ring, &got, pdMS_TO_TICKS(100),
                                        MUSIC_WRITE_CHUNK);
        if (p == NULL)
        {
            // 取不到数据：下载还在跑就是网络暂时没跟上，继续等；
            // 下载已结束说明真的播完了。
            if (!s_down_running)
            {
                break;
            }
            continue;
        }
        xiaozhi_hard_codec_play((uint8_t *)p, (uint32_t)got);
        played += got;
        xiaozhi_lvgl_pro_set_music_progress((uint32_t)played, s_music_total);

        // 歌词推进。🔴 这里**绝对不能碰 LVGL** ——
        // 本任务的栈在 PSRAM 且是实时音频的 sink，而 lvgl_port_lock(0) 是
        // portMAX_DELAY 无界等待（esp_lvgl_port.c），在这儿等锁会让 DMA 饿死断音。
        // 所以只更新一个索引，真正上屏交给 display 的状态任务去拉。
        if (s_lyric_count > 0)
        {
            uint32_t pos_ms = (played > MUSIC_DMA_LEAD)
                                  ? (uint32_t)((played - MUSIC_DMA_LEAD) / MUSIC_BYTES_PER_MS)
                                  : 0;
            int idx = s_lyric_idx;
            // played 单调递增，所以这个 while 均摊是 O(1)
            while (idx + 1 < s_lyric_count && s_lyrics[idx + 1].ms <= pos_ms)
            {
                idx++;
            }
            if (idx != s_lyric_idx)
            {
                s_lyric_idx = idx;
            }
        }

        vRingbufferReturnItem(s_music_ring, p);
    }

    ESP_LOGI(TAG, "播放结束，共 %u 字节 = %.1f 秒",
             (unsigned)played, (float)played / 32000.0f);

    // 被停止 vs 自然播完，屏上给不同反馈（按停止时按键回调已经提示过了，这里只管播完）
    if (!s_stop_req)
    {
        xiaozhi_display_tip("播放完毕");
    }

    // 3) 收尾：让下载任务也退出（正常播完时它早就退了；
    //    被 stop 打断时它可能还阻塞在 read/Send 里，置位让它自己走）
    s_stop_req = true;
    s_play_running = false;
    xiaozhi_lvgl_pro_music_active(false);
    vTaskDelete(NULL);
}

// ── 语音点歌：意图识别 ──────────────────────────────────
//
// 全部按 UTF-8 字节匹配。中文一个字 3 字节，strstr/memcmp 对 UTF-8 是安全的
// （UTF-8 的续字节最高位恒为 10，不会和首字节混淆，所以不会出现"半个字"误匹配）。

// 点歌触发词。命中后取它**后面**的内容当查询串。
// ⚠️ 排列顺序有讲究：长的、更具体的必须排在短的前面 ——
//    "我想听" 必须在 "想听" 之前，否则 strstr 先命中 "想听"，
//    查询串会多带一个"我"字。
static const char *const k_play_triggers[] = {
    "播放", "帮我放", "帮我播", "放一首", "放首", "来一首", "来首",
    "我想听", "我要听", "想听听", "想听", "要听", "听一下", "点歌", "唱一首",
};

// 停止触发词
static const char *const k_stop_triggers[] = {
    "停止播放", "停止音乐", "别放了", "别唱了", "不要放了", "不想听了",
    "关掉音乐", "关闭音乐", "停下来", "停下", "停止",
};

// 查询串前面的废话
static const char *const k_head_noise[] = {"一首", "一下", "首", "个", "的", " "};

// 查询串后面的废话。"的歌" 要在 "歌" 之前，否则 "周杰伦的歌" 会剩下 "周杰伦的"
static const char *const k_tail_noise[] = {
    "的歌曲", "的歌", "这首歌", "首歌", "歌曲", "音乐",
    "吧", "呀", "啊", "呗", "了", "呢", "。", "，", "！", "、", " ",
};

static bool starts_with(const char *s, const char *pre)
{
    size_t n = strlen(pre);
    return strncmp(s, pre, n) == 0;
}

static bool ends_with(const char *s, const char *suf)
{
    size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && memcmp(s + ls - lf, suf, lf) == 0;
}

bool xiaozhi_music_match_stop(const char *sentence)
{
    if (sentence == NULL)
    {
        return false;
    }
    for (size_t i = 0; i < sizeof(k_stop_triggers) / sizeof(k_stop_triggers[0]); i++)
    {
        if (strstr(sentence, k_stop_triggers[i]) != NULL)
        {
            return true;
        }
    }
    return false;
}

bool xiaozhi_music_match_request(const char *sentence, char *out, size_t out_size)
{
    if (sentence == NULL || out == NULL || out_size == 0)
    {
        return false;
    }
    out[0] = '\0';

    const char *rest = NULL;
    for (size_t i = 0; i < sizeof(k_play_triggers) / sizeof(k_play_triggers[0]); i++)
    {
        const char *hit = strstr(sentence, k_play_triggers[i]);
        if (hit != NULL)
        {
            rest = hit + strlen(k_play_triggers[i]);
            break;
        }
    }
    if (rest == NULL)
    {
        return false;
    }

    // 掐掉前面的废话（可能连着好几个，比如"播放一首的"）
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (size_t i = 0; i < sizeof(k_head_noise) / sizeof(k_head_noise[0]); i++)
        {
            if (starts_with(rest, k_head_noise[i]))
            {
                rest += strlen(k_head_noise[i]);
                changed = true;
            }
        }
    }

    strncpy(out, rest, out_size - 1);
    out[out_size - 1] = '\0';

    // 掐掉后面的废话
    changed = true;
    while (changed)
    {
        changed = false;
        for (size_t i = 0; i < sizeof(k_tail_noise) / sizeof(k_tail_noise[0]); i++)
        {
            if (ends_with(out, k_tail_noise[i]))
            {
                out[strlen(out) - strlen(k_tail_noise[i])] = '\0';
                changed = true;
            }
        }
    }

    // 清理完什么都不剩（"播放歌曲"这种没指定歌名的）-> 不猜，让上层提示用户
    // 一个汉字 3 字节，所以有效查询至少要 3 字节
    if (strlen(out) < 3)
    {
        out[0] = '\0';
        return false;
    }
    return true;
}

void xiaozhi_music_set_pending(const char *song_name)
{
    if (song_name == NULL)
    {
        s_pending[0] = '\0';
        return;
    }
    strncpy(s_pending, song_name, sizeof(s_pending) - 1);
    s_pending[sizeof(s_pending) - 1] = '\0';
}

bool xiaozhi_music_play_pending(void)
{
    if (s_pending[0] == '\0')
    {
        return false;
    }
    return xiaozhi_music_play(s_pending);
}

bool xiaozhi_music_play(const char *song_name)
{
    if (song_name == NULL || song_name[0] == '\0')
    {
        return false;
    }
    if (xiaozhi_music_is_playing())
    {
        ESP_LOGW(TAG, "已经在播放，先停掉再放新的");
        return false;
    }

    // 🔑 环形缓冲只创建一次，之后一直留着。
    //    不在每首歌结束时删除，是为了避开"两个任务谁负责删"的竞态 ——
    //    删早了另一个任务还在读就是野指针。96KB 在 PSRAM 里，代价可以接受
    //    （本工程另外三个环形缓冲也都在 PSRAM，各 32KB）。
    if (s_music_ring == NULL)
    {
        s_music_ring = xRingbufferCreateWithCaps(MUSIC_RING_BYTES, RINGBUF_TYPE_BYTEBUF,
                                                MALLOC_CAP_SPIRAM);
        if (s_music_ring == NULL)
        {
            ESP_LOGE(TAG, "音乐环形缓冲创建失败(%d 字节)", MUSIC_RING_BYTES);
            return false;
        }
    }
    else
    {
        // 上一首被中途停掉时缓冲里还剩数据，不倒掉会先放出上一首的尾巴
        music_ring_drain();
    }

    strncpy(s_song, song_name, sizeof(s_song) - 1);
    s_song[sizeof(s_song) - 1] = '\0';

    s_stop_req = false;
    // 歌词状态在**开始**时重置，而不是在结束时清理。
    // 理由和上面 music_ring_drain() 完全一样：结束路径有 5 条（正常播完 /
    // 被 stop / HTTP 出错 / 读流出错 / 服务端假死），其中"预缓冲为 0 直接
    // return"那条还绕过了播放任务的收尾段。在开始时重置，不管上一首怎么死的，
    // 新一首的状态一定是干净的 —— 否则会先闪一下上一首的词。
    s_lyric_count = 0;
    s_lyric_idx = -1;
    s_music_total = 0;
    xiaozhi_lvgl_pro_set_song(song_name);
    // 两个标志都要在建任务之前置起来：
    // 否则 is_playing() 在任务真正跑起来之前会返回 false，可能被重复启动
    s_down_running = true;
    s_play_running = true;
    xiaozhi_lvgl_pro_music_active(true);

    // 下载任务的栈走内部内存：里面跑 esp_http_client，而
    // CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY 的 Kconfig 帮助明确写着
    // "只能用于栈从不在 cache 关闭时被访问的任务"，网络栈不满足这个条件。
    BaseType_t ok_down = xTaskCreatePinnedToCore(music_download_task, "music_down",
                                                 6144, NULL, 5, NULL, 0);
    if (ok_down != pdPASS)
    {
        ESP_LOGE(TAG, "下载任务创建失败");
        s_down_running = false;
        s_play_running = false;
        xiaozhi_lvgl_pro_music_active(false);
        return false;
    }

    // 播放任务不碰网络，栈可以放 PSRAM，省内部 RAM
    // （内部 RAM 要留给 mbedtls：一条 TLS 连接约 20KB，见 xiaozhi_display_log_heap 的注释）
    BaseType_t ok_play = xTaskCreatePinnedToCoreWithCaps(music_play_task, "music_play",
                                                         4096, NULL, 6, NULL, 1,
                                                         MALLOC_CAP_SPIRAM);
    if (ok_play != pdPASS)
    {
        ESP_LOGE(TAG, "播放任务创建失败");
        // 下载任务已经跑起来了，让它自己退出，别在这里删它
        s_stop_req = true;
        s_play_running = false;
        xiaozhi_lvgl_pro_music_active(false);
        return false;
    }
    return true;
}
