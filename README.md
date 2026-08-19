# AI 小智 ChatBot 项目总结

> ESP32-S3 语音对话机器人。用小智通信协议（JSON + Opus over WebSocket）和云端大模型交互，
> 带 BLE 配网、LCD 表情显示、离线唤醒词、在线音乐播放。
>
> 按**技术模块**组织，不按学习日期。原始按天笔记见备份目录 `bak-summary-*/`。

## 目录

| # | 模块 | 一句话 |
|---|---|---|
| [0](#0-全景) | 全景 | 一句话在设备里走过的完整路径 |
| [1](#1-硬件平台与工程配置) | 硬件平台 | ESP32-S3 与 STM32 的本质差异 |
| [2](#2-联网与-ble-配网) | 联网配网 | NVS + 五个事件源 + 两次蓝牙内存释放 |
| [3](#3-设备激活http-客户端) | 设备激活 | 换取 websocket_url / token / 激活码 |
| [4](#4-显示层lcd--lvgl) | 显示层 | SPI 屏 → LVGL → 二维码/表情/文字 |
| [5](#5-音频链路项目核心) | **音频链路** | **项目核心**：采集→AFE→编码→网络→解码→播放 |
| [6](#6-状态机与打断) | 状态机 | 三态 + VAD 驱动 + abort 打断 |
| [7](#7-在线音乐播放实战扩展) | **在线音乐** | 一个硬件约束逼出的整套架构 |
| [8](#8-移植与打包) | 移植打包 | 把功能压到「只需实现 1 个函数」 |
| [9](#9-硬件底层知识选读) | 底层知识 | 寄存器/MOS 管/复位/降噪（选读） |
| [10](#10-已知问题与待办) | 已知问题 | 未修的坑 + 被推翻的旧结论 |

---

## 0. 全景

一句「你好小智，今天天气怎么样」在设备里的完整路径：

```
麦克风 → ES8311(ADC) → I2S 采集 16kHz/16bit/单声道 PCM
   ↓
AFE 前端（喂 feed / 拉 fetch 双任务）
   ├─ WakeNet 唤醒词检测 → 唤醒回调
   └─ VAD 人声/静默判定 → 驱动状态机
   ↓  [环形缓冲 pcm2enc]
Opus 编码器（凑满 1920 字节 = 60ms 才编一帧）
   ↓  [环形缓冲 enc2ws]
WebSocket (wss) ⇄ 小智服务器（大模型）
   ↓  [环形缓冲 ws2dec]
Opus 解码器 → PCM
   ↓
ES8311(DAC) → 功放 → 扬声器
   ↓（并行）
LCD + LVGL 显示 emoji / 识别文字 / 大模型回复
```

**分层结构**（要移植到别的板子，只改最底下一层）：

| 层 | 职责 |
|---|---|
| 主控逻辑 | 状态切换：空闲 / 说话 / 倾听 / 激活 / 升级 |
| IoT 控制 | 让大模型能控制设备（开关扬声器、调音量） |
| 音频输入输出 | 唤醒识别、采集、播放。依赖 Opus + esp-sr |
| UI 显示 | LCD 显示大模型响应和 emoji。依赖 LVGL |
| BSP 驱动 | **换开发板只需适配这一层** |

---

## 1. 硬件平台与工程配置

### 1.1 ESP32-S3 与 STM32 的差异

主控 **ESP32-S3FN8**。和之前项目用的 STM32 对比：

| | STM32F103C8T6 | STM32F407ZGT6 | **ESP32-S3** |
|---|---|---|---|
| 核心 | 单核 | 单核 | **Xtensa LX7 双核** |
| 主频 | 72 MHz | 168 MHz | **240 MHz** |
| Flash | 64 KB | 1 MB | **8 MB（外挂）** |
| RAM | 20 KB | 192 KB | **512 KB SRAM + 8 MB PSRAM** |
| ROM | — | — | 384 KB（启动 + 内核调用） |

外设：45 个 GPIO、2 个 SPI（接 Flash/PSRAM）+ 2 个通用 SPI、LCD 接口、DVP 摄像头接口、
3×UART、2×I2C、2×I2S、RMT、4 个 54 位通用定时器 + 1 个 52 位系统定时器 + 3 个看门狗。

🔑 **两个最影响写代码的差异**：

1. **GPIO 可任意复用** —— STM32 引脚功能是定死的，改要动 AFIO；ESP32 的 GPIO 矩阵可以把任何外设映射到（几乎）任何脚。
2. **有 PSRAM** —— 8 MB 外部 RAM 让「96 KB 音频环形缓冲」这种奢侈做法成为可能，但**PSRAM 不能给 DMA 用**，这条后面反复咬人。

### 1.2 工程配置

`menuconfig` 里必须改的：CPU 主频 **240 MHz**、开启 **PSRAM**、SPI 模式设 **DIO**（四线半双工）、
PSRAM 时钟 **80 MHz**。

📌 **SPI 为什么用四线半双工而不是全双工**：SPI 本身是串行全双工，但屏和 Flash 都是
**单向大流量**（只往外写像素/只往里读代码），四线半双工把 4 根线全用于同一方向，
带宽直接 ×4。全双工在这个场景是浪费。

### 1.3 句柄是什么

句柄本质是**指向资源的间接引用标识符**（常见形式是「指向指针的指针」）。
C 语言没有对象，所以用结构体承载不同类型的成员，再把结构体地址包装成句柄交出去 ——
调用方只拿着这个不透明的东西，不关心内部布局，实现就能自由改。

ESP-IDF 全套 API 都是这个风格：`esp_lcd_panel_handle_t`、`esp_codec_dev_handle_t`、
`esp_http_client_handle_t`……

### 1.4 ADC 按键：事件与回调

![](./images1/4.png)

**为什么不用一个 GPIO 配一个按键**：那样 5 个键要 5 个 GPIO 加 5 个 EXTI 中断。
**ADC 按键**只用一个 GPIO —— 每个按键串不同阻值的电阻，按下时形成不同分压，
读 ADC 电压值就能判断是**哪个**键被按下。

🔑 **事件 + 回调这个模式**（后面 WiFi、WebSocket、SR 全是这一套）：

- **轮询**：CPU 一直问「按了吗？按了吗？」—— 极大浪费性能，而且你不知道何时会按
- **回调**：你留下电话号码「如果 SW2 按下，打这个号码找我」，然后组件**自己起一个后台任务**
  盯 ADC，真发生了才回调你

---

## 2. 联网与 BLE 配网

### 2.1 两种角色

| 模式 | 含义 |
|---|---|
| **Station** | ESP 去连别人的路由器/热点 —— 它是「上网的人」。**本项目用这个** |
| **AP** | ESP 自己当热点，让手机来连它，弹出配网页面 |

ESP32-S3 的 WiFi 只支持 **2.4G**。

### 2.2 NVS：凭据存哪

WiFi 账号密码要存在 Flash 的 **NVS** 分区（ESP32-S3 默认 24 KB，可自定义分区表）。

```c
esp_err_t ret = nvs_flash_init();
if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());   // 没空闲页 / 版本不对 → 先擦
    ret = nvs_flash_init();
}
ESP_ERROR_CHECK(ret);
```

### 2.3 联网初始化顺序

![](./images1/6.png)

```
nvs_flash_init()                      NVS
xEventGroupCreate()                   事件标志组，管理联网事件
esp_netif_init()                      底层创建并初始化 LwIP 核心任务
esp_event_loop_create_default()       事件轮询任务
esp_netif_create_default_wifi_sta()   带 TCP/IP 栈的默认网络接口，绑 station
esp_wifi_init(&cfg)                   WIFI_INIT_CONFIG_DEFAULT()
  ├─ 注册 WIFI_EVENT 回调 → 里面调 esp_wifi_connect()
  └─ 注册 IP_EVENT 回调   → 拿到 IP，打印，置位事件标志
esp_wifi_set_mode(WIFI_MODE_STA) / esp_wifi_start()
```

### 2.4 配网方式选择

| 方式 | 做法 | 取舍 |
|---|---|---|
| **BLE 配网** | 长按键开蓝牙 → 手机 APP 连接 → 输 WiFi 密码 → 蓝牙传给 ESP → 连网成功后断蓝牙 | **本项目选这个**（主流）|
| WiFi(SoftAP) 配网 | NVS 空 → 自己开 AP → 手机连上 → 浏览器弹页面（页面存在 Flash 里，由 ESP 发给手机）→ 提交 | 页面要占 Flash |

蓝牙有两种：经典蓝牙（BR/EDR，2.x）和低功耗蓝牙（BLE，5.x）。
🔑 **ESP32-S3 只有 BLE，没有经典蓝牙** —— 所以只能用 BLE 配网，也因此后面「蓝牙音箱 A2DP」
那条路是走不通的（A2DP 属经典蓝牙）。

⚠️ 开蓝牙后会撞到 **Flash 的 factory 分区不够**，要改分区表加大。

### 2.5 五个事件源

配网要注册的回调比想象的多：

| 事件源 | 监听什么 |
|---|---|
| `WIFI_EVENT` | STA 启动/断开 → 触发重连（本项目重试 5 次） |
| `IP_EVENT` | 拿到 IP → 置位 `WIFI_CONNECTED_BIT` |
| `WIFI_PROV_EVENT` | **配网流程进度**：START / CRED_RECV / CRED_FAIL / CRED_SUCCESS / END |
| `PROTOCOMM_TRANSPORT_BLE_EVENT` | BLE **物理连接**状态变化 |
| `PROTOCOMM_SECURITY_SESSION_EVENT` | **安全会话**建立结果（密钥不对/pop 错都在这里报） |

### 2.6 配网关键配置

```c
wifi_prov_mgr_config_t config = {
    .scheme = wifi_prov_scheme_ble,                                    // 用 BLE
    .scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM,
};                          // ↑ 「配网结束后蓝牙资源怎么处理」
```

设备名 = `PROV_` + **MAC 后 3 字节**（`PROV_A1B2C3`）。安全等级 `WIFI_PROV_SECURITY_1`
+ pop 口令（`"abcd1234"`）+ 自定义 128 位 UUID。

然后把 `{ver, name, pop, transport}` 拼成 JSON，用 `esp_qrcode_generate()`
**渲染成 ASCII 二维码打到串口**（后来改成显示在 LCD 上），手机 APP 扫码即可。

### 2.7 完整配网流程

```
开机
 ├─ nvs_flash_init / netif / event_loop / create_default_wifi_sta / wifi_init
 ├─ 注册 5 个事件源
 ├─ wifi_prov_mgr_init(scheme_ble + FREE_BTDM)
 │    └─ WIFI_PROV_INIT → esp_bt_mem_release(CLASSIC_BT)   ← 第一次释放内存
 └─ wifi_prov_mgr_is_provisioned()   ← 只看 NVS 里 SSID 空不空
      │
      ├─ 空（首次）
      │   ├─ get_device_service_name() → "PROV_A1B2C3"
      │   ├─ wifi_prov_mgr_start_provisioning(SECURITY_1, pop, ...) → 蓝牙广播
      │   ├─ wifi_prov_print_qr() 输出二维码
      │   ├─【等手机】扫码 → 连接 → 输 pop → Curve25519 + AES 建密文通道
      │   ├─ 手机送 SSID/密码 → WIFI_PROV_CRED_RECV
      │   ├─ 管理器内部 set_config()（自动落 NVS）+ esp_wifi_connect()
      │   ├─ 成功 CRED_SUCCESS ／ 失败 CRED_FAIL ← 🔴 失败要自己处理
      │   └─ 自动停服务 PROV_END → PROV_DEINIT
      │        └─ esp_bt_mem_release(BTDM)  ← 第二次释放，拿回几十 KB
      │
      └─ 非空（之后每次）→ wifi_prov_mgr_deinit() → set_mode(STA) + wifi_start()
                            凭据直接读 NVS，**不开蓝牙**
 ├─ IP_EVENT_STA_GOT_IP 回调 → xEventGroupSetBits(WIFI_CONNECTED_BIT)
 └─ app_main 从 xEventGroupWaitBits 醒来
```

🔑 **蓝牙内存分两次释放**是这段最容易忽略的收益 —— 配网只在首次开机用一次，
之后那几十 KB 全还给应用。

🔑 **换地方要能重新配网**：绑一个按键调 `esp_wifi_restore()` 清 NVS 凭据 + `esp_restart()`。

---

## 3. 设备激活（HTTP 客户端）

### 3.1 URL 的四段

`协议 :// 域名 : 端口 / 路由路径`

| 段 | 说明 |
|---|---|
| 协议 | `http/https/mqtt/mqtts/ws/wss`。**带 s = 要验 SSL 证书** |
| 域名 | IP 的映射，要 DNS 解析 |
| 端口 | http:80，https:443 |
| 路径 | 决定「问服务器要什么数据」 |

**请求头 / 响应头** = 对数据的补充说明（前者客户端给服务器，后者反之）；**请求体** = 数据本身。

### 3.2 换取三样东西

扫码配网完成后，要向小智服务器 POST 一次，换回 **`websocket_url`**、**`token`**、**激活码**。

```c
esp_http_client_config_t config = {
    .host = "api.tenclass.net",
    .path = "/xiaozhi/ota/",
    .transport_type = HTTP_TRANSPORT_OVER_SSL,   // https
    .crt_bundle_attach = esp_crt_bundle_attach,  // 用证书 bundle，不用单独塞 cert_pem
    .event_handler = _http_event_handler,
    .method = HTTP_METHOD_POST,
};
```

| 部分 | 内容 |
|---|---|
| 请求头 | `Content-Type`、`User-Agent`、WiFi 模块 **MAC 地址**、**UUID**（要自己写 UUID v4 生成函数） |
| 请求体 | 设备类型、名字、IP 等 |
| 响应 | cJSON，解析出 `websocket_url` / `token` / `code` |

📌 **MAC + UUID 是设备身份** —— 服务器靠这个认设备，所以后面 WebSocket 握手时还要再带一遍。

📌 `_http_event_handler` 里按 `HTTP_EVENT_ON_DATA` 把分片数据攒到缓冲区，
**收完（`ON_FINISH`）才解析** —— HTTP 响应体不保证一次到齐。

---

## 4. 显示层（LCD + LVGL）

### 4.1 屏：ST7789 走 SPI

用的是**串口屏**（SPI 协议，逐位传输），分辨率 320×240，RGB565（16 位/像素）。

```c
#define LCD_HOST                    SPI2_HOST
#define EXAMPLE_LCD_PIXEL_CLOCK_HZ  (20 * 1000 * 1000)   // 20 MHz
#define PARALLEL_LINES              16    // 一次传 16 行，减少事务开销
// 引脚：DATA0=48(MOSI) PCLK=47 CS=21 DC=45 RST=16 背光=40
```

初始化顺序（照官方例程）：

```
背光 GPIO 配置 → spi_bus_initialize(SPI_DMA_CH_AUTO)
→ esp_lcd_new_panel_io_spi()      面板 IO 句柄（DC/CS/时钟/位宽/队列深度）
→ esp_lcd_new_panel_st7789()      面板句柄（RST 脚/RGB 顺序/16bpp）
→ 先关背光 → panel_reset → panel_init → disp_on_off(true)
→ swap_xy(true) + mirror(true,false)   横屏 + 镜像
→ 再开背光
```

🔑 **背光要「先关、初始化完再开」** —— 否则初始化期间屏上是随机噪点。

📌 `max_transfer_sz = PARALLEL_LINES * H_RES * 2 + 8`，这个 8 是 SPI 事务头留的余量。

📌 自测显示一张图：`esp_jpeg_decode()` 解 JPEG 到 RGB565 缓冲，
再 `esp_lcd_panel_draw_bitmap()` 每 16 行送一次。`.swap_color_bytes = 1` 是因为
ST7789 要大端而 ESP32 是小端。

### 4.2 LVGL 移植

```c
const lvgl_port_cfg_t lvgl_cfg = {
    .task_priority = 4, .task_stack = 4096,
    .task_affinity = -1,        // 不绑核
    .task_max_sleep_ms = 500,
    .timer_period_ms = 5,       // LVGL tick 周期
};
```

```c
const lvgl_port_display_cfg_t disp_cfg = {
    .buffer_size = LCD_H_RES * 16 * 2,   // 16 行的双缓冲
    .double_buffer = true,
    .color_format = LV_COLOR_FORMAT_RGB565,
    .rotation = { .swap_xy = true, .mirror_x = true, .mirror_y = false },
    .flags = { .buff_dma = true, .swap_bytes = true },
};
```

🔴 **一切 LVGL 操作必须夹在锁里**：

```c
lvgl_port_lock(0);
/* ... 创建/修改任何 lv_obj ... */
lvgl_port_unlock();
```

LVGL 本身**不是线程安全**的。跨任务改控件不上锁 → 渲染线程正在遍历对象链表时被并发修改
→ 随机 HardFault 或画面残留。这条在后面音乐/歌词模块又一次成为关键（见 7.5）。

### 4.3 界面元素

| 元素 | API | 用途 |
|---|---|---|
| 二维码 | `lv_qrcode_create` + `set_size/dark/light/data/quiet_zone` | 配网扫码 |
| 标题 | `xiaozhi_lvgl_set_title` | 顶部状态提示 |
| 文本 | `xiaozhi_lvgl_set_text` | 识别结果 / 大模型回复 |
| emoji | `xiaozhi_lvgl_set_emoji` | 大模型情绪（llm 表情），机器人更生动 |

界面推进的顺序：**配网提示 → （未激活）显示激活码 → （已激活）欢迎界面 + emoji**。
🔑 在激活完成前先给一个初始化界面，别让用户对着黑屏。

📌 二维码用完要 `lv_obj_del()` 删掉并把指针置 NULL —— 不删会一直压在后续界面上。

### 4.4 七彩文字（recolor 逐字染色）

LVGL 的 `lv_label_set_recolor(label, true)` 允许在文本里嵌 `#RRGGBB 文字#` 标记。
把一句话**逐字**换色相，就得到彩虹字：

```
输入： "正在播放音乐"
输出： "#FF0000 正##FF7F00 在##FFFF00 播##00FF00 放##0000FF 音##8B00FF 乐#"
```

🔴 **两个实测出来的坑**：

1. **必须按 UTF-8 整字切分** —— 中文 3 字节，按字节切会切出乱码
2. **缓冲区要留足** —— 每个汉字 3 字节膨胀成 `#RRGGBB ` + 3 + `#` = 11 字节，
   约 **3.7 倍**。源串 80 字节要给 320 字节缓冲

📌 屏上 8 处文字全部改成了七彩：标题、文本、歌词、曲目名等。

---

## 5. 音频链路（项目核心）

![](./images1/20.png)

### 5.1 两种音频格式

| | PCM | Opus |
|---|---|---|
| 是什么 | **未压缩**的原始采样点 | 压缩编码 |
| 本项目参数 | 16 kHz / 16 bit / 单声道 | 帧长 60 ms |
| 码率 | 16000×2×1 = **32000 B/s** | 约 2000~6000 B/s |
| 用在哪 | 芯片内部（ES8311 ↔ AFE ↔ 编解码器） | **网络传输** |

**采样深度** = 把模拟信号量化成数字时的级别数。16 bit = 65536 级。

🔑 **为什么网络上必须用 Opus**：PCM 32000 B/s 对 WiFi 不算大，但对**云端来回**和
弱网环境是不可接受的；Opus 省 5~15 倍。设备两端各做一次编解码，是标准做法。

### 5.2 ES8311 初始化四步

ES8311 是**带 ADC + DAC 的音频编解码芯片**：I2C 控制配置，I2S 传音频数据。

```
① 初始化 I2C（时钟源/端口/SCL/SDA/时钟周期数/内置上拉，拉高释放总线）
   初始化 I2S（RX 和 TX 两个句柄）
② 实现控制接口、数据接口、GPIO 接口（用 IDF 默认提供的实现）
   —— I2C 从设备地址 + I2C 总线句柄 + GPIO 引脚
③ 实现 audio_codec_if_t：配 ADC + DAC 双模式、GPIO 使能脚、开启 clk 时钟校准
④ esp_codec_dev_new() 拿到 esp_codec_dev_handle_t
```

之后两个函数就是全部对外接口：

```c
xiaozhi_audio_play(uint8_t *data, size_t size);     // → esp_codec_dev_write
xiaozhi_audio_record(uint8_t *data, size_t size);   // → esp_codec_dev_read
```

🔴🔴 **全双工共享时钟 —— 这是整个项目最关键的硬件约束**：
ES8311 的录音和播放**共用同一组 BCLK / WS 时钟**。所以**改播放采样率会连带改录音采样率**。
而 WakeNet 唤醒词模型只吃 16 kHz —— 一改就挂。这条约束直接决定了第 7 章整个音乐架构。

### 5.3 声学前端与 SR

**硬件前端**：麦克风（采集起点）→ 音频编解码器 ADC（模拟转数字）→ 放大器（含可编程增益 PGA）
→ 参考电压和偏置电路（保证信号落在合适电压范围）。

**数字前端（AFE）**：

| 部件 | 全称 | 干什么 |
|---|---|---|
| HPF | 高通滤波器 | 去直流偏移和低频噪声 |
| AGC | 自动增益控制 | 动态调幅度，避免失真或过弱 |
| NS | 噪声抑制 | 初步降环境噪声 |
| AEC | 回声消除 | 消掉自己扬声器的声音 |
| BSS | 波束成形 | 多麦阵列时增强特定方向 |
| **VAD** | 语音活动检测 | **判人声/静默 —— 驱动状态机** |
| **WakeNet** | 唤醒词模型 | **检测「你好小智」** |

典型应用：语音识别、语音通话（VoIP）、声音事件检测（唤醒词）。

**AFE 配置**（本项目的取舍）：

| 配置 | 值 | 为什么 |
|---|---|---|
| 唤醒词模型 | 从 Flash 的 `model` 分区加载 | 约 300 KB |
| 声道 | 单声道 | 只有一个麦 |
| VAD 严格程度 | 等级越高越严 | 影响误唤醒率 |
| **回声消除 AEC** | 🔴 **禁用** | 换取更高唤醒灵敏度。**代价见 7.3** |
| 人声增强 | 禁用 | 同上 |
| 噪声消除 | 禁用 | 同上 |
| 内存 | **多分配到外部 PSRAM** | 省内部 RAM |

### 5.4 喂 / 拉双任务

🔑 **为什么必须一个喂、一个拉 —— 这是本章重点**：
**AFE 是一条流水线，喂进去 1 帧 ≠ 立刻出 1 个结果。** 内部要攒够窗口、跑滤波、跑模型，
延迟不固定。所以只能拆成两个任务，各跑各的节奏：

| 任务 | 做什么 |
|---|---|
| **feed_Task** | 先问 AFE 要 `feed_chunksize` 和通道数 → 按这个大小分配缓冲 → 从 ES8311 `record` 读一块 → `afe_feed()` 喂进去 |
| **fetch_Task** | 死循环 `afe_fetch()` 拉结果 → 取出处理后的 PCM → 读 VAD 状态 → 读唤醒结果 |

`fetch_Task` 检测到唤醒词后：置**唤醒标志位** → 初始化当前和上一次的 VAD 状态
（为了后面能判断「正在说话」还是「静默」）→ 调唤醒回调。

🔴 **`is_wakeup` 置 true 后从来没被置回 false** —— 唤醒过一次之后，采集门就只由 VAD 把关。
这是个已知的设计粗糙点，在音乐功能里成了必须处理的问题（见 7.3）。

### 5.5 环形缓冲与编解码

![](./images1/21.png)

**环形缓冲区（Ring Buffer）** = 圆形队列，一个任务在头部放、另一个在尾部拿。
支持任意大小的数据项，比固定队列省内存。

🔴 **和普通队列的关键差异**：取走数据后**不会自动释放**，必须显式
`vRingbufferReturnItem()` 告诉它「这块我用完了，可以覆盖」。忘了就是内存泄漏。

三条环形缓冲：

```
AFE(fetch) --pcm2enc--> 编码任务 --enc2ws--> WebSocket 发送任务
                                  ws2dec  <-- WebSocket 接收
                        解码任务 --------> ES8311 播放
```

**编码器配置**：16 kHz / 单声道 / 16 bit / 帧长 60 ms / 音频编码类型 / 设置复杂度。

🔴🔴 **1920 vs 1024 这个错配是编码任务里最绕的一段**：

```
Opus 编码器一帧要 1920 字节  （16000 Hz × 2 B × 0.06 s = 1920）
环形缓冲一次只给 1024 字节
```

所以必须**循环凑**：

```c
uint8_t *p = input_buf;  size_t got = 0;
while (got < 1920) {
    void *d = xRingbufferReceive(pcm2enc, &sz, portMAX_DELAY);
    memcpy(p + got, d, sz);
    got += sz;
    vRingbufferReturnItem(pcm2enc, d);   // 🔴 每次拿完立刻还，不能等凑够再还
}
opus_encode(...);                        // 凑够 1920 才编一帧
xRingbufferSend(enc2ws, opus_buf, opus_len);
```

**解码器**是镜像的：配采样率 / 单声道 / 帧长 60 ms → 从 `ws2dec` 循环取 Opus →
解成 PCM → 交给 ES8311 播放 → **同样要 `ReturnItem`**。

📌 输入输出端反过来了：编码是 `PCM → Opus`，解码是 `Opus → PCM`。

---

## 6. 状态机与打断

### 6.1 三个状态

![](./images1/22.png)

| 状态 | 含义 |
|---|---|
| `IDLE` | 空闲。**激活之后、唤醒之前就是这个状态** |
| `LISTENING` | 在听用户说话（此时才往服务器发音频） |
| `SPEAKING` | 小智在说话。**此时不能被用户的话打断** |

### 6.2 用 VAD 状态变化驱动

判断条件不是「有没有声音」这么简单：

| 转换 | 条件 |
|---|---|
| **开始监听** | 检测到人声 **&&** 不是话筒的回声 |
| **停止监听** | 无人声 **&&** 确认小智没在讲话 |

🔑 **为什么「停止监听」要加后面那个条件**：网络卡顿时中间会有短暂静默，说话断句也会静默 ——
只看「无人声」会把一句话切成两半。

🔑 **用 VAD 状态的「变化」而不是「当前值」** 来触发状态切换 —— 边沿触发，避免每帧都改状态。

### 6.3 abort 打断

**检测到唤醒词 && 小智正在说话** → 向服务器发 `{"type":"abort"}`，让服务器停掉这一轮 TTS。

🔴 没有 abort 会怎样：用户想插话，但服务器还在源源不断发 TTS 音频，
新旧两轮的声音会交错着从扬声器出来。

### 6.4 发送任务

```c
void send_audio_task(void *arg) {
    while (1) {
        void *data = xRingbufferReceive(enc2ws_ringbuf, &size, portMAX_DELAY);
        if (handle.ai_state == XIAOZHI_AI_STATE_LISTENING)   // 🔑 只在监听态才发
            xiaozhi_ws_sendBinary(data, size);
        vRingbufferReturnItem(enc2ws_ringbuf, data);         // 无论发没发都要还
    }
}
xTaskCreatePinnedToCoreWithCaps(send_audio_task, "send_audio_task",
                                16 * 1024, NULL, 5, NULL, 0, MALLOC_CAP_SPIRAM);
```

🔑 **`xTaskCreatePinnedToCoreWithCaps` + `MALLOC_CAP_SPIRAM`** = 任务栈开在 PSRAM 里。
16 KB 的栈放内部 RAM 太奢侈。⚠️ 但用了 `WithCaps` 创建的任务，**删除时必须用
`vTaskDeleteWithCaps`**，用普通 `vTaskDelete` 会泄漏栈内存（这条后来真的咬了一次，见第 10 章）。

### 6.5 WebSocket 连接

```c
esp_websocket_client_config_t cfg = {
    .uri = websocket_url,                          // 从激活接口拿到的，wss 加密
    .crt_bundle_attach = esp_crt_bundle_attach,    // 验证书
    .reconnect_timeout_ms = ..., .network_timeout_ms = ...,
};
```

请求头带 **token + 协议版本号 + MAC + UUID**（和激活时同一套身份）。

事件回调里：
- `CONNECTED` → **置位事件标志组**，让阻塞等待的地方醒来
- `DATA` → 判断是**文本帧**（JSON：`hello`/`stt`/`llm`/`tts`）还是**二进制帧**（Opus 音频）

唤醒后发一条 `hello` 握手，然后阻塞等 `WS_CONNECTED_BIT`。

📌 服务器发的文本帧类型是关键分发点：`stt` = 识别到的用户语句、`llm` = 大模型情绪/表情、
`tts` = 语音合成的 start/stop 标记。**语音点歌功能就是挂在 `stt` 分支上的**（见 7.3）。

---

## 7. 在线音乐播放（实战扩展）

> 这一章是课程之外自己加的功能。主线只有一句话：
> **一个硬件约束，逼出了整个软件架构。**

### 7.1 撞墙：一放音乐，唤醒词就失效

最直觉的方案是：设备直接下载 MP3 → 本地解码 → 按 44.1/48 kHz 播出来。

🔴 **走不通**。因为 5.2 那条：ES8311 录音和播放**共享 BCLK/WS**。
把播放率改成 48 kHz，录音率也变成 48 kHz，而 WakeNet 只吃 16 kHz → **唤醒词直接失效**。

### 7.2 绕开：设备降级成「傻瓜 PCM 水槽」

最终架构：**电脑上跑一个中转服务**（`music_server.py`），
它负责搜歌、拿直链、用 **ffmpeg 转码成 16 kHz / 单声道 / s16le 裸 PCM**，
设备只做一件事 —— **收到什么就直接丢给功放**。

```
设备 --HTTP GET /play?song=歌名--> 中转服务(PC)
                                    ├─ 调音乐 API 搜歌 → 拿到直链
                                    ├─ ffmpeg 转码 16k/单声道/PCM
                                    └─ 流式返回裸 PCM
设备 <---------- 裸 PCM ------------┘
  └→ 环形缓冲 → xiaozhi_audio_play() → ES8311 → 喇叭
```

🔴 **「设备侧要装 MP3 解码器」这个说法是错的 —— 解码器本来就有**（实证）：

```
CONFIG_AUDIO_DECODER_MP3_SUPPORT=y                    ← sdkconfig 里已启用
libesp_audio_codec.a 有 esp_mp3_dec_open/_decode      ← nm 验到符号
esp-dsp 带 dsps_resampler.h                           ← 重采样器也在
```

而且**共享时钟这个论据只否掉了一条路，没否掉另一条**：

| 路线 | 共享时钟拦得住吗 |
|---|---|
| A. 让 I2S 按 48 kHz 播原始 MP3 | 🔴 **拦得住**（改播放率连带改录音率） |
| B. 设备解 MP3 + 重采样到 16k 再播 | ✅ **拦不住**（输出仍 16k，I2S 不用改） |

**选服务端转码的真实理由是内存，不是时钟**：

1. 🔴 **HTTPS** —— 音乐接口和 CDN 都是 https，一条 TLS 要 **20 KB 内部 RAM**
   （因为 `MBEDTLS_INTERNAL_MEM_ALLOC=y`，**PSRAM 顶不上**），
   而设备已经有一条 TLS 在跟小智说话了
2. CPU 开销（未实测，不敢给数字）
3. 搜歌逻辑（试多个序号 / 判空 / 跟 302 / 限速）要用 C 重写一遍，不值得

### 7.3 设备侧三个非显然设计

**① 96 KB 环形缓冲 + 预缓冲 24576 字节才出声**

PCM 是 32000 B/s，96 KB 只能顶 **3 秒**。预缓冲 24576 字节（0.77 秒）才开始播，
是为了给 WiFi 抖动留缓冲 —— 不预缓冲会一顿一顿。

**② 歌词是「拉」不是「推」**

设备主动 `GET /lyric?song=xxx` 拿一次，把「毫秒时间戳 + 文本」存进数组，
播放时按**已播字节数**换算出当前应该显示第几句。

🔑 **时间基准来自已播字节数，不是系统时钟** —— 因为网络卡顿时字节会停，但时钟不会停。
用字节数算，歌词永远跟着声音走。

📌 UI 侧每 100 ms 轮询一次 `xiaozhi_music_lyric_line()`，**指针变了才刷新 label**
（避免无谓重绘）。人对字幕不同步的容忍度约 ±150 ms，100 ms 粒度够用。

**③ DMA 前导补偿 2880 字节**

`xiaozhi_audio_play()` 写进 I2S 后，数据还要在 DMA 环里排队才真正出声。
DMA 环深 = `6 × 240 × 2 = 2880` 字节 = 90 ms。所以算歌词位置时要**减掉这个前导**，
否则歌词整体早 90 ms。

🔴 **`MUSIC_DMA_LEAD = 2880` 和 I2S 配置里的 `6 × 240 × 2` 分散在两个文件里，
靠人肉保持一致，编译器完全不知道它们有关系** —— 改一个忘另一个，结果是歌词整体偏 90 ms
且**零编译错误**。正确做法是提成宏 + `_Static_assert` 锁住。

📌 顺带一条实测纠正：I2S 配置里的 `dma_desc_num = 6` 和 `dma_frame_num = 240`
**是冗余代码**，因为 `I2S_CHANNEL_DEFAULT_CONFIG` 宏的默认值就是 6 和 240
（`esp_driver_i2s/include/driver/i2s_common.h`）。真正生效的只有 `auto_clear = true`
（默认是 false）。

🔴 **显式写默认值的隐患**：IDF 哪天把默认改成 `8×256`，这两行会**静默把它按回 6×240**，
不报错不告警。而 `auto_clear = true` 是必须的 —— false 会循环播上一块残留，
表现为尖锐嗡鸣，比静音断口更难听。

**④ 三个防冲突钩子**

因为 AEC 是关掉的（见 5.3），音乐从喇叭出去会被麦克风收回来，形成正反馈：

```
音乐出喇叭 → 麦克风收回（无回声消除）→ VAD 判为人声 → 采集门开
→ 音乐被当成"用户说的话"上传 → 服务器对着音乐回 TTS
→ TTS 和音乐同时写 ES8311 → 噪音
```

所以必须挂三个钩子：

| 钩子 | 位置 | 作用 |
|---|---|---|
| **采集门** | `xiaozhi_sr.c` 那个 `if` 里加 `&& !music_is_playing()` | 🔴 **断开上面那个正反馈** |
| **唤醒停播** | 唤醒回调**最前面** | 喊唤醒词就停音乐让开扬声器 |
| **语音点歌** | `stt` 分支：`set_pending` + 置事件位，**不直接启动播放** | 见下 |

🔴 **采集门必须拦在真正的那个 `if`，拦 VAD 回调等于没拦** —— `vad_state_change_callback`
看着像好位置，但它**只打日志**，真正的采集门 `if (is_wakeup && vad == SPEECH)`
压根不看它的返回值。

🔑 **点歌为什么要绕事件位**：`process_text_frame` 跑在 WebSocket 事件回调里，
而 `xiaozhi_music_play()` 要建 2 个任务 + 申请 96 KB —— **必须挪出回调上下文**。
所以新建一个 `music_request_task` 等这个事件位。

### 7.4 和音乐源搏斗：五个坑

用的是第三方聚合 API（妖狐）。这些坑**全部是实测出来的**，不是推测：

| # | 坑 | 判据 / 对策 |
|---|---|---|
| 1 | **`code:200` 陷阱** | 版权受限的歌照样返回 `code:200 "请求成功"`，但 `data.musicurl` 是**空的**。→ **用 `musicurl` 非空当可播性判据**，不看 code |
| 2 | **缓存比签名活得久** | API 缓存里的直链，签名可能已过期。→ 网易云用 `outer` 链接**现签**；QQ 先用 `musicurl` 探测，403 才去现签 |
| 3 | **一首歌要试多个序号 `n`** | `n=1` 常常正好是不可播的那版。夜曲：n=1 ✗、n=2 ✓、n=3 ✓ → **自动从 n=1 试到 n=8** |
| 4 | 🔴 **有频率限制** | 无间隔连发到 n=6/7 就 `code:502 "请求频率超过限制…屏蔽IP 5分钟"`。→ **全局串行限速 0.5 秒**。被封 5 分钟的代价远大于慢半秒 |
| 5 | **「搜不到」和「无版权」是两回事** | 搜不到（`code:400`）时换 n 是徒劳的（实测同一句错误重复 8 次）→ 立刻跳出省 7 次等待。无版权则要继续试 |

**两个必须有的缓存**：

| 缓存 | key | 作用 |
|---|---|---|
| **选版缓存** | 歌名 → `(source, n, song_id, label)` | 🔴 `/lyric` 和 `/play` 是**两次独立请求**，各自都要选版。不缓存的话很可能选中**不同的 n** → **歌词是 A 版、声音是 B 版**。⚠️ **绝不缓存 CDN 直链**（签名只活 1~2 小时） |
| **歌词缓存** | `(source, song_id)` → 解析后的歌词行 | 见 7.5。按版本 id 做 key 而不是歌名，因为同一版本的歌词是**不变量**，缓存永不失效 |

📌 **用 Range 探 512 字节判断直链真假** —— 打的是 CDN 不是 API，**不吃 API 额度**，
可以放心探。签名坏了腾讯 CDN 立刻 403，网易云则 302 到 404 的 HTML 页，两种都能一眼分辨。

📌 **只需改 3 个函数就能换掉整个音乐源**：拼搜索 URL、解析响应、拉歌词。
其余（限速、探流、逐源逐 n 编排、歌词清洗、ffmpeg 命令、HTTP 层、UDP 自发现）**与音源无关**。

### 7.5 「能放歌但看不到歌词」——一次完整的定位过程

这个 bug 很值得记，因为**两头的日志互相矛盾**：服务端明明写着 `-> 50 句`，设备上一句都没有。

**排查路径**：

```
① 先怀疑没有歌词 label      → 读代码，label 完整存在（创建/显示/隐藏/100ms 轮询都有）
② 再怀疑服务端拿不到歌词    → 真跑一遍 /lyric，返回 1413 字节 / 50 句 ✅
③ 那就是"送不到"           → 量延迟
```

**实测数据**：

| 项 | 耗时 |
|---|---|
| 音乐 API 歌词接口单次 | 🔴 **8250 ms** |
| `/lyric` 端到端（选版 + 歌词） | **9.0 ~ 19.7 秒** |
| 设备侧 `/lyric` 超时 | 🔴 **5000 ms** |
| 设备侧 `/play` 超时 | 15000 ms |

🔑 **根因一句话**：`/play` 给了 15 秒所以音乐能放，`/lyric` 只给 5 秒所以歌词每次都被掐掉。
设备上只留下一句 `歌词请求连不上，跳过歌词`。

**修法（两处配合）**：

| 层 | 改动 | 效果 |
|---|---|---|
| 服务端 | 加歌词缓存，key = `(source, song_id)` | 第一次 1.3 s，第二次起 **0.5 s** |
| 设备侧 | `/lyric` 超时 5000 → 15000 | 第一次也能等到 |

🔑 **原注释写「超时给短的，歌词是附加功能，绝不能拖慢音乐起播」—— 想法对，但值定错了。**
实际上这个函数在开始收 PCM **之前**串行跑一次，而设备有 96 KB 缓冲 + 预缓冲才出声 ——
慢的是「按下到出声」那一次，不是播放本身。

🔴 **空结果不能缓存** —— 拿不到歌词多半是临时原因（额度用完/接口抖动），
缓存空值会把一次偶发失败变成**永久没歌词**。

### 7.6 UDP 自发现：换网络不用重烧固件

原来中转服务的 IP 是写死在固件里的，换个网络（家里 → 热点）就要重新编译烧录。

**方案**：设备开机广播一个 UDP 包 → 中转服务收到就回自己的地址 → 设备缓存下来。

🔑 **为什么不用 mDNS**：mDNS 要多一个组件、多占内存，而且在某些路由器/热点上被过滤。
UDP 广播足够简单，一个 `sendto` + `recvfrom` 就完事。

⚠️ **已知坑**：Windows 防火墙如果把 WLAN 判成 **Public** 网络，会**静默掐掉**这个广播 ——
不报错，就是发现不了。

### 7.7 其他可选路线（调研结论）

| 路线 | 结论 |
|---|---|
| **服务端转 Opus 而不是裸 PCM** | ⭐ **最推荐**。设备**已有** Opus 解码器，带宽 32000 → 约 2000~6000 B/s（**省 5~15 倍**），96 KB 缓冲能顶的时间从 3 秒变几十秒。只改 ffmpeg 命令一处。代价：设备侧要加 Opus 帧解析，不能再「收到什么直接丢功放」。🔴 未实现 |
| **中转服务搬离 PC** | ⭐ **最实用**（回答「离了电脑就不能用？」）。树莓派/软路由/VPS，架构一字不改。🔴 VPS 会让 UDP 自发现失效（跨网段广播不过去），得写死公网 IP |
| 设备侧解码 | 可行但难受，见 7.2 |
| MCP 让大模型点歌 | 长期方向，要改协议层（本项目用的是旧 IoT 协议） |
| SD 卡本地歌 | 🔴 内置 Flash 塞不下（`factory 6M` + `model 300K`，8 MB 已用尽）→ 必须外挂 SD |
| **蓝牙 A2DP** | 🔴🔴 **硬否**。ESP32-S3 只有 BLE，没有经典蓝牙，而 A2DP 是经典蓝牙协议 → 换芯片才行 |

---

## 8. 移植与打包

把音乐功能打成可移植包，核心目标：**把移植成本压到 1 个函数**。

**做法**：清点 `xiaozhi_music.c` 的全部对外依赖，只有 6 个函数：

| 函数 | 处理方式 |
|---|---|
| `xiaozhi_hard_codec_play` | 🔴 **唯一必需**。故意**不给** weak 实现 |
| `display_text` / `display_tip` | weak 空实现（打日志） |
| 3 个 `lvgl_pro_*`（动图/歌名/进度条） | weak 空实现 |

🔑 **为什么唯一必需的那个故意不给 weak 实现**：给了只会让人以为「编译过了怎么没声」。
让它在**链接期**干脆报 `undefined reference`，逼人去读契约。

🔑 **weak 的好处**：对方在自己的 `.c` 里写同名非 weak 函数，链接器自动优先用他的 ——
**不用改 CMakeLists、不用 `#ifdef`、不用删 stubs 文件**。

📌 那个进度条的 weak 实现**故意不打日志** —— 每 32 ms 一次会刷爆串口。

### 8.1 验证 shim 完备性的手法（值得复用）

光「我觉得头文件齐了」不算。做法：

```
从 build/compile_commands.json 取该文件的真实编译命令
→ 把原工程 main/ 下全部 -I 剔掉，只留 shim 目录
→ 跑 gcc -fsyntax-only
```

🔑 **不剔的话它会去原工程找到真头文件，测试等于没做。**

📌 这个验证**当场抓到一个真 bug**：stubs 用了 `NULL` 但没 `#include <stddef.h>`。
说明它不是走形式。

📌 两个抽命令时的引号规则：

| 形态 | 处理 |
|---|---|
| `-I"D:/带 空格/路径"` | shell 分组用 → **整个剥掉** |
| `-DIDF_VER=\"…\"` | 宏值的一部分 → 🔑 **`\"` 要解成 `"`**（参数表不过 shell，不解转义 GCC 会报 `missing terminating " character`） |

### 8.2 分发前的凭据清理

| 处理 | 内容 |
|---|---|
| 🔴 抹掉 API KEY | `os.environ.get("KEY", "真key")` → 默认值改 `""`。**原来那个默认值会把凭据直接送出去** |
| 🔴 加启动守卫 | 缺 key / 缺 ffmpeg 时**直接报错退出**，并给出取法 |
| 兜底 IP | 家里路由器 IP → 占位符 |

🔑 **为什么要加启动守卫**：不加的话，缺 key 的表现是「每首歌都搜不到」——
极易误判成「这个音乐源不能用了」，白查半天。**两道门的报错第一行完全不同，看第一行就能判。**

🔑 **给自己用可以改 `.py`；要发给别人就改启动脚本（bat）** —— 改 .py 会把 key
和私人路径焊进文件，正是打包时抹掉它的原因。

⚠️ **改 `.py` 填 Windows 路径时的语法坑**：
`"D:\BaiduNetdiskDownload\..."` 里 **`\b`（退格）和 `\f`（换页）是真实转义符**，路径会坏掉。
必须用 `r"..."` 或 `\\` 或正斜杠。

### 8.3 实际移植到第三方工程的结果

移植进另一份小智工程时，「只需实现 1 个函数」退化成了 **3 行转发**：

| 移植包要的 | 目标工程现成的 |
|---|---|
| `xiaozhi_hard_codec_play(uint8_t*, uint32_t)` | `xiaozhi_audio_play(uint8_t*, size_t)` |

两边都是一句 `esp_codec_dev_write`，**天然满足「必须以实时速率阻塞」这个契约**。
🔑 **这是抽象边界划对了的证据** —— 如果边界划错，就会需要大段适配代码。

---

## 9. 硬件底层知识（选读）

> 这部分和小智项目本身关系不大，是课程里补的数字电路/模拟电路基础。

### 9.1 寄存器的本质：一路推到门电路

**寄存器 ← D 触发器 ← D 锁存器 ← SR 锁存器**

**① SR 锁存器**

![](./images1/7.png)

两个与非门（或两个或非门）**交叉耦合**。输入 S（置 1）和 R（复位 0），输出 Q 和 Q'，
正常情况下两个输出相反。

🔴 **缺陷**：S=R=1 是非法组合（不定态），只能靠使用者自己躲；而且**随时可写，控制不了何时写**。

**② D 锁存器**

![](./images1/9.png)

在 SR 基础上改两件事：

1. **在 S 和 R 之间插一个反相器**，绑成互补的一路信号 → 这就是 **D（Data）**。
   🔑 **S=R=1 在物理上被消灭了**
2. **加一扇 EN 使能门** → 只有 EN=1 时 D 才能穿进后级的 SR 环

于是：**EN=0 时保持，EN=1 时 Q=D**（EN 开着的时候 D 变 Q 就跟着变）。

**③ D 触发器**

两个与非门 + 一个反相器，在 SR 基础上构成。
🔑 **关键差异是「边沿触发」而不是「电平使能」** —— 只在时钟的某个边沿采样：
上升沿 `0→1` 或下降沿 `1→0`。

**④ 寄存器**

一个 D 触发器只存 **1 bit**。多个并联 → 寄存器。32 位寄存器 = 32 个 D 触发器。

### 9.2 MOS 管

**MOSFET** = Metal-Oxide-Semiconductor Field-Effect Transistor，
金属-氧化物-半导体场效应晶体管。

![](./images1/11.png)

| | NMOS | PMOS |
|---|---|---|
| 源漏区域 | **N+** | **P+** |
| 衬底 | P 型 | N 型（或 N 阱） |
| 栅极电压 | **为正时**吸引电子 | **降低时**吸引空穴 |
| 导电沟道 | 电子沟道 | P 型沟道 |
| **导通条件** | **G 高于 S**（V_GS > 阈值） | **G 低于 S**（V_GS < -阈值） |

**高端 / 低端开关**（这是实际选型时真正要判断的事）：

```
低端开关（NMOS）              高端开关（PMOS）
    负载                          VCC
     |                             |
    VCC                            S
     |                    控制 ─── G   PMOS
     D                             D
控制 ─ G   NMOS                    |
     S                            负载
     |                             |
    GND                           GND
```

| | NMOS 低端 | PMOS 高端 |
|---|---|---|
| 负载接法 | 负载在上，MOS 在下接地 | MOS 在上接电源，负载在下 |
| 栅极高电平时 | V_GS = 高电平 − 0V → **很容易获得足够大的 V_GS，导通可靠** | — |
| 栅极拉到地时 | — | V_S=3.3V, V_G=0V → **V_GS = −3.3V，导通**，给负载供电 |

🔑 **一句话记**：源极接地的用 NMOS（低端），源极接电源的用 PMOS（高端）。
因为 MOS 的导通判据是 **V_GS**（栅源之间的压差），而不是栅极的绝对电压。

### 9.3 上电复位 POR / 掉电复位 PDR

![](./images1/14.png) ![](./images1/16.png)

**复位不是清 Flash 程序**，而是**让芯片进入确定的初始状态**。
目的：**电源不稳时禁止 CPU 运行，电源稳定后让 CPU 从确定位置重新开始**。

| | POR（上电复位） | PDR（掉电复位） |
|---|---|---|
| 场景 | 刚接通电源，VDD 从 0V **逐渐上升**到 3.3V | 断电/被大负载拉低，VDD **逐渐下降** |
| 动作 | 低于阈值时一直按住复位，**越过释放阈值才放行** | 跌破触发阈值就立刻复位 |
| 防的是什么 | 电压爬升途中那段**危险电压区**（逻辑行为不可预测） | 电压跌落途中同一段危险区 |

🔑 **为什么必须有这两个**：VDD 不会瞬间变化。在「够点亮 CPU 但不够让它正确工作」的
中间电压区，CPU 会执行错误指令、写坏 Flash/RAM。POR/PDR 就是把这段区间彻底屏蔽掉。

### 9.4 通信降噪

![](./images1/19.png)

串口 / I2C / SPI 传数据时会受外部环境干扰。

**通用措施**（优先级从高到低）：

1. **缩短信号线并提供良好回流路径** —— 信号线旁边尽量有**连续地平面**；
   避免走线靠近电感、电机、继电器、晶振
2. **降低 GPIO 输出速度**（压摆率）
3. **增加串联电阻做阻尼**

**按接口分**：

| 接口 | 优先（硬件）措施 | 软件措施 |
|---|---|---|
| 串口 | 缩短走线、加串阻 | 降波特率、**用 16 倍采样** |
| I2C | **选合适的上拉电阻**、减少挂载设备和线长 | 降 I2C 速率 |
| SPI | 给 **SCK 加源端串联电阻** | 降 SPI 时钟 |

🔑 **I2C 的上拉电阻是最常调的一个** —— 太大则上升沿慢（波形变圆，高速下识别错），
太小则功耗高、低电平拉不下去。

---

## 10. 已知问题与待办

### 10.1 未修的问题

| 级别 | 问题 | 说明 |
|---|---|---|
| 🔴 | **`WithCaps` 任务泄漏** | 放多首歌后唤醒连不上小智，**根因是这个，不是 WiFi**。用 `WithCaps` 创建的任务必须用 `vTaskDeleteWithCaps` 删 |
| 🔴 | **`music_play_task` 优先级太低** | prio 6 压在 prio 8 的 `fetch_task`（AFE + WakeNet）底下。后者连续占核 > 90 ms 会把播放任务饿死吐零 → **放音乐时「偶发咔哒」≠ DMA 修复失效，是这条**。改法：提到 prio 9+ 或挪到另一个核 |
| 🔴 | **`is_wakeup` 永不置回 false** | 唤醒过一次后采集门只由 VAD 把关（见 5.4） |
| 🟡 | **2880 靠人肉同步** | 应提成宏 + `_Static_assert`（见 7.3） |
| 🟡 | **歌词同步性未校准** | `MUSIC_DMA_LEAD` 目前是推算值，没有实际对拍 |
| 🟡 | **演示曲目失效** | 「海阔天空」现在在网易云侧搜不到了 → 建议换「菊花台」或「卡农」 |
| 🟡 | 防火墙 | WLAN 判成 Public 会静默掐掉 UDP 自发现 |

### 10.2 被实证推翻的旧结论

> 这几条曾经被当依据用过，都是靠查 IDF 源码 / `nm` 符号 / `sdkconfig` 实测推翻的。
> **单独列出来，避免以后再复用。**

| 曾经的说法 | 实测结论 |
|---|---|
| 「`dma_desc_num=6` / `dma_frame_num=240` 是刻意用默认值立牌子」 | 🔴 **是冗余代码**。宏 `I2S_CHANNEL_DEFAULT_CONFIG` 默认就是 6 和 240，只有 `auto_clear=true` 是真改动 |
| 「设备侧要装 MP3 解码器」 | 🔴 **本来就有**。`CONFIG_AUDIO_DECODER_MP3_SUPPORT=y`，`nm` 验到 `esp_mp3_dec_decode` 符号，重采样器也在 |
| 「共享时钟否掉了设备侧解码这条路」 | 🔴 **只否掉「按 48 kHz 播原始 MP3」**。「解码 + 重采样到 16 k 再播」不受影响。选服务端转码的真实理由是 **HTTPS 的 20 KB 内部 RAM** |
| 「歌词是附加功能，超时给短的」 | 🔴 **值定错了**。5 秒不够（歌词接口本身要 8.2 秒），导致「能放歌但看不到歌词」 |
| 「空 `size=` 参数会让 API 报 400」 | 📌 **不会**。API 自己给的模板就带着空 `size=`，原来那个 400 是别的原因 |

🔑 **共同点**：这几条错误都是**从「看起来合理」推出来的，没有实测**。
特别是第一条，是被「这两个不是默认值吗」一句反问逼出来的。

### 10.3 结论速查表

| 想知道 | 答案在 |
|---|---|
| 为什么音乐要在电脑上转码 | [7.2](#72-绕开设备降级成傻瓜-pcm-水槽)（是 HTTPS 内存，不是时钟） |
| 为什么歌词不显示 | [7.5](#75-能放歌但看不到歌词一次完整的定位过程)（5 秒超时 vs 8.2 秒接口） |
| 为什么放音乐时唤醒词会失灵 | [5.2](#52-es8311-初始化四步) + [7.3](#73-设备侧三个非显然设计)（共享时钟 + AEC 关闭的正反馈） |
| 为什么编码要凑 1920 字节 | [5.5](#55-环形缓冲与编解码)（1920 = 60 ms @16 kHz，环形缓冲一次只给 1024） |
| 为什么要两个任务喂/拉 AFE | [5.4](#54-喂--拉双任务)（流水线，喂 1 帧 ≠ 出 1 结果） |
| 换开发板要改哪 | BSP 驱动层（[0](#0-全景) 的分层表） |
| 换音乐源要改哪 | [7.4](#74-和音乐源搏斗五个坑) 末尾（只 3 个函数） |
| 蓝牙音箱能做吗 | [7.7](#77-其他可选路线调研结论)（🔴 不能，S3 无经典蓝牙） |

---

**文档说明**：本版按技术模块重组，Day 01~09 的课程内容压缩合并，
新增第 7、8 章（在线音乐、移植打包）和第 10 章（已知问题、被推翻的结论）。
原始按天笔记完整保留在 `bak-summary-*/` 里；`AI xiaozhi chatbot summary.md` 是未改动的原稿。






















