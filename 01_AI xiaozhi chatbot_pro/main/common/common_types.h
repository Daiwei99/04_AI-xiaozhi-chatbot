#pragma once
#include <stdbool.h>

#include "esp_afe_sr_models.h"
#include "esp_afe_sr_iface.h"
#include "freertos/ringbuf.h"
#include "freertos/event_groups.h"

typedef enum
{
    XIAOZHI_STATUS_IDLE,      // 小智啥也没干 既没说话也没监听
    XIAOZHI_STATUS_LISTENING, // 小智正在听我们说
    XIAOZHI_STATUS_STOPPING,  // 本轮人声结束，等待编码和网络发送完成
    XIAOZHI_STATUS_SPEAKING,  // 小智正在说话
    XIAOZHI_STATUS_WAITING_FOR_SILENCE, // TTS已结束，等待扬声器尾音消失
} xiaozhi_status_enum;

typedef struct
{
    char *websocket_url;
    char *websocket_token;
    bool active_flag;  // 激活标志
    char *active_code; // 用来保存激活码
    char *mac_str;
    char *uuid; // 这个也叫client_id

    // 整个业务中所有的环形缓冲区句柄
    RingbufHandle_t sr2encoder_ringbuffer_handle;
    RingbufHandle_t encoder_out_ring_h;
    RingbufHandle_t decoder_in_ring_h;

    volatile bool wake_flag;
    vad_state_t last_vad_state;
    vad_state_t current_vad_state;

    void (*wake_callback)(void);
    void (*vad_changed_callback)(void);

    void (*ws_textframe_process)(const char *data, int data_len);

    void (*ws_binaryframe_process)(const char *data, int data_len);

    // ws相关的业务逻辑的变量
    EventGroupHandle_t event_group_h;
    volatile bool ws_handshake_done;
    volatile bool ws_resume_after_reconnect;
    volatile bool listen_started;
    volatile bool tts_stream_stopped;
    volatile bool decoder_busy;

    volatile xiaozhi_status_enum current_state;
} xiaozhi_handle_t;

#define XIAOZHI_EVENT_WS_CONNECTED BIT0
#define XIAOZHI_EVENT_RECEIVE_HELLO BIT1
// 被唤醒事件：SR 的 fetch 任务只置这个位就返回，真正的联网握手交给 wake_handle_task 去做，
// 否则 fetch 停转期间 AFE 的 FEED 环形缓冲会溢出（AFE: Ringbuffer of AFE(FEED) is full）
#define XIAOZHI_EVENT_WAKE BIT2
// 小智把一句话说完了（收到 tts stop）。ws 事件回调里只置位，
// 真正的"重新武装监听"由 wake_handle_task 去做 ——
// 绝不能在 websocket 的事件回调里再调发送，那是同一个任务，有死锁风险
#define XIAOZHI_EVENT_TTS_STOP BIT3
// WebSocket 底层自动重连成功后，需要重新执行小智协议握手。
#define XIAOZHI_EVENT_WS_RECONNECTED BIT4
// 服务端发完 TTS 不等于扬声器播完；解码任务确认最后一帧播放完成后置位。
#define XIAOZHI_EVENT_PLAYBACK_IDLE BIT5
// VAD 回调运行在 AFE fetch 任务中，只置位，WebSocket 文本发送由业务任务完成。
#define XIAOZHI_EVENT_LISTEN_START BIT6
// 一句话的 PCM 已全部写入 sr2encoder，编码器需要冲刷最后一个不足 60ms 的尾帧。
#define XIAOZHI_EVENT_ENCODER_INPUT_DONE BIT7
// 编码器已把本句话的全部 Opus 帧写入 encoder_out。
#define XIAOZHI_EVENT_ENCODER_DRAINED BIT8
// 从服务器回传的 stt 文本里认出了"点歌"意图。ws 事件回调里只置位+暂存歌名，
// 真正的启动播放（要建任务、可能要申请 96KB 环形缓冲）交给 wake_handle_task，
// 绝不在 websocket 自己的事件回调里做这些。
#define XIAOZHI_EVENT_MUSIC_REQ BIT9
typedef struct
{
    char *name; // 显示的文本
    char *emoji;
} xiaozhi_emoji_t;

extern xiaozhi_handle_t xiaozhi_handle;
