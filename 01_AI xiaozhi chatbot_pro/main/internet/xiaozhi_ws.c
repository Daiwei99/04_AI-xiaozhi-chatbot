#include "internet/xiaozhi_ws.h"

#include "esp_websocket_client.h"
#include "common/common_types.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "display/xiaozhi_display.h"
#include "display/xiaozhi_lvgl_pro.h"
#define TAG "xiaozhi_ws"

char *hello_json_str =
#include "pre_data/xiaozhi_hello.txt"
    ;
char *detect_json_str =
#include "pre_data/xiaozhi_detect.txt"
    ;

char *start_listen_json_str =
#include "pre_data/xiaozhi_start_listen.txt"
    ;

char *stop_listen_json_str =
#include "pre_data/xiaozhi_stop_listen.txt"
    ;

char *abort_json_str =
#include "pre_data/xiaozhi_abort.txt"
    ;

char *iot_desc_json_str =
#include "pre_data/xiaozhi_iot_desc.txt"
    ;

char *iot_state_json_str =
#include "pre_data/xiaozhi_iot_state.txt"
    ;

esp_websocket_client_handle_t ws_client;
static void websocket_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    switch (event_id)
    {
    case WEBSOCKET_EVENT_BEGIN:
        ESP_LOGI(TAG, "WEBSOCKET_EVENT_BEGIN");
        break;
    case WEBSOCKET_EVENT_CONNECTED:
        // 给标志位置位
        xiaozhi_handle.ws_handshake_done = false;
        xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_WS_CONNECTED);
        xiaozhi_lvgl_pro_set_connection(true, false, false);
        if (xiaozhi_handle.ws_resume_after_reconnect)
        {
            xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_WS_RECONNECTED);
        }
        ESP_LOGI(TAG, "WEBSOCKET_EVENT_CONNECTED");
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "WEBSOCKET_EVENT_DISCONNECTED");
        // 🔴 断开后必须把状态复位：组件会自动重连，但重连出来的连接是"没握过手"的裸通道，
        //    服务器不认。复位成 IDLE + wake_flag=false，下次唤醒才会重新走一遍
        //    hello/iot/detect 握手，否则连着也白连。
        xiaozhi_handle.ws_resume_after_reconnect =
            xiaozhi_handle.ws_resume_after_reconnect ||
            xiaozhi_handle.wake_flag ||
            xiaozhi_handle.ws_handshake_done;
        xiaozhi_handle.current_state = XIAOZHI_STATUS_IDLE;
        xiaozhi_handle.wake_flag = false;
        xiaozhi_handle.ws_handshake_done = false;
        xiaozhi_handle.listen_started = false;
        xiaozhi_lvgl_pro_set_connection(false, false, false);
        xEventGroupClearBits(xiaozhi_handle.event_group_h,
                             XIAOZHI_EVENT_WS_CONNECTED | XIAOZHI_EVENT_RECEIVE_HELLO);
        break;
    case WEBSOCKET_EVENT_DATA:
        ESP_LOGI(TAG, "WEBSOCKET_EVENT_DATA");
        ESP_LOGI(TAG, "Received opcode=%d", data->op_code);
        // 文本帧(这里面有服务器返回的字幕、表情等信息)
        if (data->op_code == 0x01)
        {
            ESP_LOGI(TAG, "Received text: %.*s", data->data_len, data->data_ptr);
            // 处理文本数据
            xiaozhi_handle.ws_textframe_process(data->data_ptr, data->data_len);
        }
        // 二进制帧(这里面有服务器的音频数据)
        if (data->op_code == 0x02)
        {
            ESP_LOGI(TAG, "Received binary frame");
            xiaozhi_handle.ws_binaryframe_process(data->data_ptr, data->data_len);
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGI(TAG, "WEBSOCKET_EVENT_ERROR");
        xiaozhi_handle.ws_resume_after_reconnect =
            xiaozhi_handle.ws_resume_after_reconnect ||
            xiaozhi_handle.wake_flag ||
            xiaozhi_handle.ws_handshake_done;
        xiaozhi_handle.current_state = XIAOZHI_STATUS_IDLE;
        xiaozhi_handle.wake_flag = false;
        xiaozhi_handle.ws_handshake_done = false;
        xiaozhi_handle.listen_started = false;
        xiaozhi_lvgl_pro_set_connection(false, false, true);
        xEventGroupClearBits(xiaozhi_handle.event_group_h,
                             XIAOZHI_EVENT_WS_CONNECTED | XIAOZHI_EVENT_RECEIVE_HELLO);
        break;
    case WEBSOCKET_EVENT_FINISH:
        ESP_LOGI(TAG, "WEBSOCKET_EVENT_FINISH");
        xiaozhi_handle.ws_resume_after_reconnect =
            xiaozhi_handle.ws_resume_after_reconnect ||
            xiaozhi_handle.wake_flag ||
            xiaozhi_handle.ws_handshake_done;
        xiaozhi_handle.current_state = XIAOZHI_STATUS_IDLE;
        xiaozhi_handle.wake_flag = false;
        xiaozhi_handle.ws_handshake_done = false;
        xiaozhi_handle.listen_started = false;
        xiaozhi_lvgl_pro_set_connection(false, false, false);
        xEventGroupClearBits(xiaozhi_handle.event_group_h,
                             XIAOZHI_EVENT_WS_CONNECTED | XIAOZHI_EVENT_RECEIVE_HELLO);
        break;
    }
}
void xiaozhi_ws_init(void)
{
    esp_websocket_client_config_t websocket_cfg = {};
    websocket_cfg.uri = xiaozhi_handle.websocket_url;
    // 1. 跟wss相关
    websocket_cfg.transport = WEBSOCKET_TRANSPORT_OVER_SSL;
    websocket_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    websocket_cfg.reconnect_timeout_ms = 1000;
    // 🔴 原来这里是 1000（1秒）。它是 esp_transport_read() 的读超时（esp_websocket_client.c:1085），
    //    读不满一帧就返回 -1 -> 被当成致命错误 -> 断开重连，整轮对话直接断。
    //    表现就是：收到几个 binary frame 之后
    //      esp_tls_conn_read error, errno=11 (EAGAIN，只是"暂时没数据")
    //      Requested to read 2, actually read 0 bytes -> Error read data -> WEBSOCKET_EVENT_ERROR
    //    组件默认值是 10 秒（WEBSOCKET_NETWORK_TIMEOUT_MS），流式音频下必须给够。
    websocket_cfg.network_timeout_ms = 20000;
    websocket_cfg.ping_interval_sec = 20;
    websocket_cfg.pingpong_timeout_sec = 30;
    websocket_cfg.keep_alive_enable = true;
    websocket_cfg.keep_alive_idle = 30;
    websocket_cfg.keep_alive_interval = 10;
    websocket_cfg.keep_alive_count = 3;

    // 完成配置后直接初始化
    ws_client = esp_websocket_client_init(&websocket_cfg);

    // 根据websocket_token的实际长度分配刚好够用的堆空间 然后在这个空间中生成目标字符串
    uint32_t auth_header_str_len = strlen("Bearer ") + strlen(xiaozhi_handle.websocket_token);
    char *auth_header_str = heap_caps_malloc(auth_header_str_len + 1, MALLOC_CAP_SPIRAM);
    auth_header_str[auth_header_str_len] = '\0';
    sprintf(auth_header_str, "Bearer %s", xiaozhi_handle.websocket_token);

    esp_websocket_client_append_header(ws_client, "Authorization", auth_header_str);
    esp_websocket_client_append_header(ws_client, "Protocol-Version", "1");
    esp_websocket_client_append_header(ws_client, "Device-Id", xiaozhi_handle.mac_str);
    esp_websocket_client_append_header(ws_client, "Client-Id", xiaozhi_handle.uuid);

    // 注册事件回调
    esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY, websocket_event_handler, (void *)ws_client);
}
bool xiaozhi_ws_open_channel(void)
{
    // 如果已经连接上了 就直接返回true
    if (esp_websocket_client_is_connected(ws_client))
    {
        return true;
    }
    else
    {
        // 如果没有连上就尝试调用start进行连接
        xEventGroupClearBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_WS_CONNECTED);
        // TLS 握手要一整块 ~20KB 的内部 RAM（CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y），
        // 这条打在 start 之前，用来对照 mbedtls_ssl_setup -0x7F00 时到底还剩多少
        xiaozhi_display_log_heap("ws连接前");
        esp_websocket_client_start(ws_client);
        // 等待一个事件标志位
        EventBits_t bits = xEventGroupWaitBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_WS_CONNECTED, pdTRUE, pdFALSE, 5000 / portTICK_PERIOD_MS);
        if (!(bits & XIAOZHI_EVENT_WS_CONNECTED))
        {
            // 超时了 没有在5秒内等到 WS_CONNECTED
            xiaozhi_display_text("正在尝试重新连接网络.....");
            xiaozhi_lvgl_pro_toast("WebSocket connection failed");
            return false;
        }
        // 如果能走到这一步 说明5秒内连到了websocket服务器
        return true;
    }
}

bool xiaozhi_ws_is_connected(void)
{
    return esp_websocket_client_is_connected(ws_client);
}

static bool xiaozhi_ws_send_txt(const char *data)
{
    // 通道没通就直接丢，别往下调 —— 否则 websocket_client 会疯狂打
    // "Websocket client is not connected"
    if (!esp_websocket_client_is_connected(ws_client))
    {
        ESP_LOGW(TAG, "通道未就绪，丢弃报文: %s", data);
        return false;
    }
    // 文本报文频率很低（握手/listen/iot），全部打出来。
    // 之前排障最大的盲区就是"只能看到收、看不到发"，不知道 start_listen 到底有没有发出去
    ESP_LOGI(TAG, "Send text: %s", data);
    // 🔴 最后一个参数是 TickType_t（esp_websocket_client.h:317），不是毫秒。
    //    CONFIG_FREERTOS_HZ=100 时直接写 2000 等于 20 秒 —— 这两个发送函数是被
    //    SR 的 fetch 任务（vad_changed_cb -> start/stop_listen）调用的，一旦真的等上
    //    就会把 fetch 卡死 20 秒，AFE FEED 缓冲必溢出
    int expected = strlen(data);
    int sent = esp_websocket_client_send_text(ws_client, data, expected,
                                              pdMS_TO_TICKS(2000));
    if (sent != expected)
    {
        ESP_LOGW(TAG, "文本报文发送不完整: expected=%d, sent=%d", expected, sent);
        return false;
    }
    return true;
}

void xiaozhi_ws_send_binary(const char *data, size_t len)
{
    // 音频帧 60ms 一个，这里不能打日志，否则一样刷屏
    if (!esp_websocket_client_is_connected(ws_client))
    {
        return;
    }
    int sent = esp_websocket_client_send_bin(ws_client, data, len, pdMS_TO_TICKS(5000));
    if (sent != (int)len)
    {
        ESP_LOGW(TAG, "音频帧发送不完整: expected=%u, sent=%d",
                 (unsigned int)len, sent);
    }
}

void xiaozhi_ws_send_hello(void)
{
    xiaozhi_ws_send_txt(hello_json_str);
}

void xiaozhi_ws_send_detect(void)
{
    xiaozhi_ws_send_txt(detect_json_str);
}

bool xiaozhi_ws_send_start_listen(void)
{
    return xiaozhi_ws_send_txt(start_listen_json_str);
}

void xiaozhi_ws_send_stop_listen(void)
{
    xiaozhi_ws_send_txt(stop_listen_json_str);
}

void xiaozhi_ws_send_abort(void)
{
    xiaozhi_ws_send_txt(abort_json_str);
}

void xiaozhi_ws_send_iot_desc(void)
{
    xiaozhi_ws_send_txt(iot_desc_json_str);
}

void xiaozhi_ws_send_iot_state(void)
{
    xiaozhi_ws_send_txt(iot_state_json_str);
}
