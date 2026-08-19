#include <stdio.h>
#include <stdint.h>
#include "internet/xiaozhi_wifi.h"
#include "esp_log.h"
#include "button/xiaozhi_button.h"
#include "display/xiaozhi_display.h"
#include "internet/xiaozhi_active.h"
#include "common/common_types.h"
#include "esp_system.h"
#include "audio/xiaozhi_sr.h"
#include "audio/xiaozhi_opus_encoder.h"
#include "audio/xiaozhi_opus_decoder.h"
#include "internet/xiaozhi_ws.h"
#include "audio/xiaozhi_hard_codec.h"
#include "audio/xiaozhi_music.h"
#include "display/xiaozhi_lvgl_pro.h"
#define TAG "main"
xiaozhi_handle_t xiaozhi_handle;

// 🔴 这个回调是在 SR 的 fetch 任务里被调用的（xiaozhi_sr.c:90），所以里面绝对不能做耗时的事。
//    原来它直接在这里连 websocket + 等服务器回 hello（最长 5 秒），这段时间 afe_handle->fetch()
//    不被调用 -> 串口刷 "AFE: Ringbuffer of AFE(FEED) is full" -> 唤醒后的语音全丢 -> 没法对话。
//    现在只置一个事件位就立刻返回，真正的握手交给 wake_handle_task。
void wake_cb(void)
{
    ESP_LOGI(TAG, "收到唤醒事件，准备连接服务器");
    xiaozhi_lvgl_pro_on_wake();
    // 🔑 正在放音乐时，唤醒词就是"停下来听我说"。
    //    这里只置一个 volatile 标志，不阻塞（本函数在 SR fetch 任务里），
    //    音乐的播放任务最多一个 chunk(32ms) 之后就退出，让开扬声器。
    if (xiaozhi_music_is_playing())
    {
        ESP_LOGI(TAG, "音乐播放中被唤醒，停止播放");
        xiaozhi_music_stop();
    }
    xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_WAKE);
}

// 专门处理"被唤醒"的任务：所有会阻塞的联网动作都在这里做，跟 SR 的 feed/fetch 完全解耦
void wake_handle_task(void *arg)
{
    while (1)
    {
        // 等被唤醒 / 等小智说完，等到后自动清除对应位
        EventBits_t ev = xEventGroupWaitBits(xiaozhi_handle.event_group_h,
                                                 XIAOZHI_EVENT_WAKE |
                                                 XIAOZHI_EVENT_TTS_STOP |
                                                 XIAOZHI_EVENT_WS_RECONNECTED |
                                                 XIAOZHI_EVENT_LISTEN_START |
                                                 XIAOZHI_EVENT_MUSIC_REQ,
                                             pdTRUE, pdFALSE, portMAX_DELAY);
        ESP_LOGI(TAG, "处理语音控制事件: 0x%lx", (unsigned long)ev);

        // 🎵 语音点歌。放在最前面单独处理并 continue —— 点歌和"唤醒/说完话"那套
        //    状态机没关系，混在一起判反而容易互相干扰。
        if (ev & XIAOZHI_EVENT_MUSIC_REQ)
        {
            // 🔑 先让小智闭嘴：它对"播放周杰伦的歌"照常会回一句 TTS，
            //    而音乐正在占着 ES8311，那句 TTS 会被解码器丢掉（纯浪费流量和时间），
            //    更糟的是 tts stop 之后的"重新武装监听"会和音乐播放搅在一起。
            //    abort 让服务器直接停掉这一轮 TTS，工程里本来就有这个报文。
            if (xiaozhi_ws_is_connected() && xiaozhi_handle.ws_handshake_done)
            {
                xiaozhi_ws_send_abort();
            }
            // 这一轮对话到此结束，状态收回空闲。音乐期间 vad_changed_cb 是整条
            // 屏蔽的，所以不会被喇叭声推着乱跑；音乐停了之后才重新响应人声。
            xiaozhi_handle.current_state = XIAOZHI_STATUS_IDLE;
            xiaozhi_handle.listen_started = false;
            xiaozhi_handle.tts_stream_stopped = true;
            xEventGroupSetBits(xiaozhi_handle.event_group_h,
                               XIAOZHI_EVENT_PLAYBACK_IDLE);

            if (!xiaozhi_music_play_pending())
            {
                ESP_LOGW(TAG, "语音点歌启动失败（已经在放？）");
            }
            continue;
        }

        // 收到 tts stop 时，服务器只是停止继续发送音频，扬声器可能还有缓存未播放。
        if (!(ev & XIAOZHI_EVENT_WAKE) &&
            !(ev & XIAOZHI_EVENT_WS_RECONNECTED) &&
            (ev & XIAOZHI_EVENT_TTS_STOP))
        {
            if (xiaozhi_ws_is_connected() && xiaozhi_handle.ws_handshake_done)
            {
                ESP_LOGI(TAG, "TTS 数据发送结束，等待扬声器播放完成");
                EventBits_t playback_bits = xEventGroupWaitBits(
                    xiaozhi_handle.event_group_h,
                    XIAOZHI_EVENT_PLAYBACK_IDLE,
                    pdFALSE,
                    pdFALSE,
                    pdMS_TO_TICKS(10000));

                if (!(playback_bits & XIAOZHI_EVENT_PLAYBACK_IDLE))
                {
                    ESP_LOGW(TAG, "等待扬声器播放完成超时，强制恢复待机");
                }

                // 给 I2S DMA 和 AFE 一点时间消化最后的扬声器尾音。
                vTaskDelay(pdMS_TO_TICKS(200));
                if (xiaozhi_handle.current_vad_state == VAD_SILENCE)
                {
                    xiaozhi_handle.current_state = XIAOZHI_STATUS_IDLE;
                    ESP_LOGI(TAG, "扬声器播放完成，等待用户说话");
                }
                else
                {
                    xiaozhi_handle.current_state = XIAOZHI_STATUS_WAITING_FOR_SILENCE;
                    ESP_LOGI(TAG, "等待扬声器尾音进入静默");
                }
            }
            continue;
        }

        if (ev & XIAOZHI_EVENT_WS_RECONNECTED)
        {
            ESP_LOGI(TAG, "WebSocket 已重连，重新执行小智协议握手");
        }

        if (!(ev & XIAOZHI_EVENT_WAKE) &&
            !(ev & XIAOZHI_EVENT_WS_RECONNECTED) &&
            (ev & XIAOZHI_EVENT_LISTEN_START))
        {
            if (xiaozhi_handle.current_state == XIAOZHI_STATUS_LISTENING &&
                xiaozhi_ws_is_connected() &&
                xiaozhi_handle.ws_handshake_done)
            {
                ESP_LOGI(TAG, "检测到用户说话，开始监听");
                xiaozhi_handle.listen_started = xiaozhi_ws_send_start_listen();
            }
            continue;
        }

        // 小智正在说话时被唤醒 = 打断它，这一支不需要重新握手
        if (xiaozhi_handle.current_state == XIAOZHI_STATUS_SPEAKING && xiaozhi_ws_is_connected())
        {
            xiaozhi_ws_send_abort();
            xiaozhi_ws_send_detect();
            xiaozhi_handle.current_state = XIAOZHI_STATUS_LISTENING;
            xiaozhi_handle.listen_started = xiaozhi_ws_send_start_listen();
            continue;
        }

        // 🔴 这里绝对不能再用 current_state == IDLE 当门槛：
        //    wake_cb 现在是立刻返回的，SR 的 fetch 任务紧接着就会因为 VAD 翻成 SPEECH
        //    把 current_state 改成 LISTENING，然后本任务才被调度到。
        //    用 IDLE 判断的话整个握手会被静默跳过 —— 现象就是日志里连
        //    WEBSOCKET_EVENT_BEGIN 都没有，只有 "Websocket client is not connected" 刷屏。
        bool connected = xiaozhi_ws_open_channel();
        if (!connected)
        {
            continue;
        }

        if (!xiaozhi_handle.ws_handshake_done)
        {
            xiaozhi_ws_send_hello();
            // 等到服务器回hello
            EventBits_t bits = xEventGroupWaitBits(xiaozhi_handle.event_group_h,
                                                   XIAOZHI_EVENT_RECEIVE_HELLO,
                                                   pdTRUE,
                                                   pdFALSE,
                                                   pdMS_TO_TICKS(5000));
            if (!(bits & XIAOZHI_EVENT_RECEIVE_HELLO))
            {
                xiaozhi_display_text("服务器没礼貌呢?");
                continue;
            }
            xiaozhi_handle.ws_handshake_done = true;
            xiaozhi_lvgl_pro_set_connection(true, true, false);
        }
        xiaozhi_handle.ws_resume_after_reconnect = false;
        xiaozhi_handle.wake_flag = true;
        // 🔴 iot 上报必须等服务器回了 hello 之后再发：握手没完成前通道还没就绪，
        //    原来在 send_hello 之后立刻发这两条，服务器会当作未握手的报文丢掉
        xiaozhi_ws_send_iot_desc();
        xiaozhi_ws_send_iot_state();
        // 最后才把唤醒词报给服务器，服务器由此开启这一轮对话
        xiaozhi_ws_send_detect();

        // 🔴 握手是异步做的，这期间 VAD 早就翻成 SPEECH、vad_changed_cb 也已经发过一次
        //    start_listen 了，但那时通道还没通，那条被丢掉了。而 VAD 不会再翻转，
        //    所以必须在这里补发一次，否则服务器收不到 listen.start，你说的话它一概不收。
        //    先置 LISTENING 再发：vad_changed_cb 里判断的是 IDLE，这样不会重复发。
        xiaozhi_handle.current_state = XIAOZHI_STATUS_LISTENING;
        xiaozhi_handle.listen_started = xiaozhi_ws_send_start_listen();
    }
}

void ws_textframe_process(const char *data, int data_len)
{
    cJSON *root = cJSON_ParseWithLength(data, data_len);
    if (root == NULL)
    {
        ESP_LOGW("main", "woc 服务器不讲json");
        return;
    }
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (type == NULL)
    {
        ESP_LOGW("main", "woc 缺少type");
        // 🔴 这里原来直接 return，root 没删 -> 每来一条没有type的报文就漏一块内存
        cJSON_Delete(root);
        return;
    }
    // 处理服务器发过来的hello json
    if (strcmp(type->valuestring, "hello") == 0)
    {
        xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_RECEIVE_HELLO);
    }
    // 处理服务器发来的句子字幕
    if (strcmp(type->valuestring, "tts") == 0)
    {
        cJSON *tts_state = cJSON_GetObjectItem(root, "state");
        // 🔴 原来没判空：tts 报文里没有 state 时 tts_state 为 NULL，
        //    下面 strcmp(tts_state->valuestring,...) 直接解引用空指针 -> 崩在 ws 事件回调里，
        //    整条对话链当场断掉
        if (tts_state == NULL || !cJSON_IsString(tts_state))
        {
            ESP_LOGW("main", "tts 报文缺少 state 字段");
            cJSON_Delete(root);
            return;
        }
        if (strcmp(tts_state->valuestring, "sentence_start") == 0)
        {
            // 说明这是一个句子的开始 然后text里面一定有字幕可以显示
            cJSON *text = cJSON_GetObjectItem(root, "text");
            // 在屏幕上显示字幕
            if (text != NULL && cJSON_IsString(text))
            {
                xiaozhi_display_text(text->valuestring);
            }
        }
        // 判断是不是 tts start
        if (strcmp(tts_state->valuestring, "start") == 0)
        {
            xiaozhi_handle.current_state = XIAOZHI_STATUS_SPEAKING;
            xiaozhi_handle.listen_started = false;
            xiaozhi_handle.tts_stream_stopped = false;
            xEventGroupClearBits(xiaozhi_handle.event_group_h,
                                 XIAOZHI_EVENT_PLAYBACK_IDLE);
        }

        // 判断是不是 tts stop
        if (strcmp(tts_state->valuestring, "stop") == 0)
        {
            xiaozhi_handle.tts_stream_stopped = true;

            // 如果最后一帧已经播放完，解码任务此时处于阻塞等待，需在这里补置 idle。
            UBaseType_t items_waiting = 0;
            vRingbufferGetInfo(xiaozhi_handle.decoder_in_ring_h,
                               NULL, NULL, NULL, NULL, &items_waiting);
            if (!xiaozhi_handle.decoder_busy && items_waiting == 0)
            {
                xEventGroupSetBits(xiaozhi_handle.event_group_h,
                                   XIAOZHI_EVENT_PLAYBACK_IDLE);
            }
            xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_TTS_STOP);
        }
    }
    // 🔑 处理服务器发来的语音识别结果（我说的话）。
    //    这条报文原来完全没有被处理 —— 服务器早就把识别文本发回来了，
    //    但屏上从来不显示，识别错了也无从得知。现在显示在右侧气泡里。
    if (strcmp(type->valuestring, "stt") == 0)
    {
        cJSON *stt_text = cJSON_GetObjectItem(root, "text");
        if (stt_text != NULL && cJSON_IsString(stt_text))
        {
            ESP_LOGI(TAG, "识别到我说的话: %s", stt_text->valuestring);

            // 🎵 语音点歌。服务器已经把我说的话识别成文本发回来了，直接在本地认意图。
            //    ⚠️ 停止判断必须排在点歌判断之前 —— 「停止播放」里含有「播放」，
            //       顺序反了会被当成"播放"+空查询串。
            //    ⚠️ 这里只做字符串处理 + 置事件位，不启动播放：本函数跑在 websocket
            //       自己的事件回调里，建任务/申请 96KB 缓冲这类事必须挪出去
            //       （同 8/15 那条"绝不在 ws 回调里调发送"的教训）。
            char song[96];
            bool is_music_cmd = false;
            if (xiaozhi_music_match_stop(stt_text->valuestring))
            {
                if (xiaozhi_music_is_playing())
                {
                    ESP_LOGI(TAG, "语音要求停止播放");
                    xiaozhi_music_stop();
                }
            }
            else if (xiaozhi_music_match_request(stt_text->valuestring, song, sizeof(song)))
            {
                ESP_LOGI(TAG, "语音点歌: 「%s」", song);
                xiaozhi_music_set_pending(song);
                xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_MUSIC_REQ);
                is_music_cmd = true;
            }

            // 🔴 点歌那句话本身**不上屏**。
            //    歌词在 y=155、stt 气泡在 y=152，两者共用同一条带。点歌的流程是
            //    "先显示我说的话 -> 再启动音乐 -> 歌词出现"，所以那句"播放一首
            //    周杰伦的晴天"会正好被歌词压住 = 用户看到的重叠。
            //    display 层的状态任务里也藏了一次（那是兜底），但它 100ms 才轮询
            //    一次，先显示再藏会**闪一下**。在源头不显示才干净。
            //    📌 只挡点歌那一句；「停止播放」和普通对话照常显示。
            if (!is_music_cmd)
            {
                xiaozhi_display_stt(stt_text->valuestring);
            }
        }
    }

    if (strcmp(type->valuestring, "iot") == 0)
    {
        cJSON *cmdsItem = cJSON_GetObjectItem(root, "commands");
        cJSON *cmdItem = cJSON_GetArrayItem(cmdsItem, 0);
        cJSON *parametersItem = cJSON_GetObjectItem(cmdItem, "parameters");

        cJSON *methodItem = cJSON_GetObjectItem(cmdItem, "method");
        // 同上：commands/method 任何一层缺失都不能往下走
        if (methodItem == NULL || !cJSON_IsString(methodItem) || parametersItem == NULL)
        {
            ESP_LOGW("main", "iot 报文结构不完整");
            cJSON_Delete(root);
            return;
        }
        char *method = methodItem->valuestring;

        if (strcmp(method, "SetVolume") == 0)
        {
            int volumne = cJSON_GetObjectItem(parametersItem, "volume")->valueint;

            xiaozhi_hard_codec_set_volume(volumne);
        }
        else if (strcmp(method, "SetMute") == 0)
        {
            cJSON *muteItem = cJSON_GetObjectItem(parametersItem, "mute");
            bool is_mute = false;
            if (cJSON_IsBool(muteItem))
            {
                is_mute = cJSON_IsTrue(muteItem);
            }
            xiaozhi_hard_codec_set_mute(is_mute);
        }
    }

    // 必须删除json 否则随着多次对话 会产生大量的野内存和碎片
    cJSON_Delete(root);
}

void ws_binaryframe_process(const char *data, int data_len)
{
    if (data == NULL || data_len <= 0)
    {
        return;
    }

    xEventGroupClearBits(xiaozhi_handle.event_group_h,
                         XIAOZHI_EVENT_PLAYBACK_IDLE);
    if (xRingbufferSend(xiaozhi_handle.decoder_in_ring_h,
                        (void *)data,
                        data_len,
                        pdMS_TO_TICKS(100)) != pdTRUE)
    {
        ESP_LOGW(TAG, "解码输入环形缓冲区已满，丢弃音频帧: %d bytes", data_len);
    }
}

// 发送音频任务
void ws_send_audio_task(void *arg)
{
    while (1)
    {
        size_t data_size = 0;

        // 握手阶段或 listen.start 尚未发成功时先保留 Opus 数据，不能提前出队丢弃。
        if (xiaozhi_handle.current_state == XIAOZHI_STATUS_LISTENING &&
            !xiaozhi_handle.listen_started)
        {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        void *data = xRingbufferReceive(xiaozhi_handle.encoder_out_ring_h,
                                        &data_size,
                                        pdMS_TO_TICKS(20));
        if (data != NULL)
        {
            if ((xiaozhi_handle.current_state == XIAOZHI_STATUS_LISTENING ||
                xiaozhi_handle.current_state == XIAOZHI_STATUS_STOPPING) &&
                xiaozhi_handle.ws_handshake_done &&
                xiaozhi_handle.listen_started &&
                data_size > 0)
            {
                xiaozhi_ws_send_binary(data, data_size);
            }

            vRingbufferReturnItem(xiaozhi_handle.encoder_out_ring_h, data);
        }

        // stop 必须排在最后一帧 Opus 后面。编码器先置 DRAINED，发送任务再确认
        // encoder_out 已经取空，最后由同一个 WebSocket 发送任务发 stop，保证线上顺序。
        EventBits_t bits = xEventGroupGetBits(xiaozhi_handle.event_group_h);
        if (data == NULL &&
            xiaozhi_handle.current_state == XIAOZHI_STATUS_STOPPING &&
            (bits & XIAOZHI_EVENT_ENCODER_DRAINED))
        {
            if (xiaozhi_handle.ws_handshake_done && xiaozhi_ws_is_connected())
            {
                ESP_LOGI(TAG, "本轮音频发送完成，停止监听");
                xiaozhi_ws_send_stop_listen();
            }
            xiaozhi_handle.listen_started = false;
            xEventGroupClearBits(xiaozhi_handle.event_group_h,
                                 XIAOZHI_EVENT_ENCODER_DRAINED);
            xiaozhi_handle.current_state = XIAOZHI_STATUS_IDLE;
        }
    }
}

// 人声检测回调
// 一定不能让扬声器回来的人声触发这个函数里的逻辑
// 之所以成这个样子 是因为缺少回声消除的硬件措施。所以只能手动加代码
void vad_changed_cb(void)
{
    // 🔴 放音乐时必须整条屏蔽掉这里的状态机推进。
    //    音乐从喇叭出去会被麦克风收回来（aec_init=false，没有回声消除），
    //    AFE 把它判成人声 -> 下面会把 current_state 推成 LISTENING ->
    //    xiaozhi_sr.c 的采集门打开 -> 音乐被当成"用户说的话"编码上传 ->
    //    服务器对着音乐做识别并回一段 TTS -> TTS 的 PCM 和音乐的 PCM
    //    同时往 ES8311 写，两路交错成噪音。
    //    想跟小智说话就先喊唤醒词（wake_cb 里会把音乐停掉），或者按键停止。
    if (xiaozhi_music_is_playing())
    {
        return;
    }

    ESP_LOGI(TAG, "VAD 状态切换: %s",
             xiaozhi_handle.current_vad_state == VAD_SPEECH ? "人声" : "静默");

    if (xiaozhi_handle.current_vad_state == VAD_SPEECH)
    {
        // 只有真正空闲后检测到人声，才开始一轮用户输入。
        if (xiaozhi_handle.current_state == XIAOZHI_STATUS_IDLE)
        {
            xEventGroupClearBits(xiaozhi_handle.event_group_h,
                                 XIAOZHI_EVENT_ENCODER_INPUT_DONE |
                                     XIAOZHI_EVENT_ENCODER_DRAINED);
            xiaozhi_handle.current_state = XIAOZHI_STATUS_LISTENING;
            xiaozhi_handle.listen_started = false;
            if (xiaozhi_handle.ws_handshake_done)
            {
                xEventGroupSetBits(xiaozhi_handle.event_group_h,
                                   XIAOZHI_EVENT_LISTEN_START);
            }
        }
    }
    else if (xiaozhi_handle.current_vad_state == VAD_SILENCE)
    {
        if (xiaozhi_handle.current_state == XIAOZHI_STATUS_WAITING_FOR_SILENCE)
        {
            xiaozhi_handle.current_state = XIAOZHI_STATUS_IDLE;
            ESP_LOGI(TAG, "扬声器尾音已静默，等待用户说话");
        }
        else if (xiaozhi_handle.current_state == XIAOZHI_STATUS_LISTENING)
        {
            ESP_LOGI(TAG, "用户说话结束，等待音频编码和发送完成");
            xiaozhi_handle.current_state = XIAOZHI_STATUS_STOPPING;
            xEventGroupSetBits(xiaozhi_handle.event_group_h,
                               XIAOZHI_EVENT_ENCODER_INPUT_DONE);
        }
    }
}

void button_cb(void *button_handle, void *user_data)
{
    uint8_t event = (uint8_t)(uintptr_t)user_data;
    if (event == 1)
    {
        // 前面的按键被单击了
        ESP_LOGI("button", "front button single click");
        if (xiaozhi_handle.active_flag == false)
        {
            // 在没被激活的状态下 这个按键的功能是重启整个设备
            esp_restart();
        }
    }

    if (event == 2)
    {
        // 后面的按键被单击了 -> 播放/停止在线音乐
        ESP_LOGI("button", "back button single click");
        if (xiaozhi_music_is_playing())
        {
            xiaozhi_music_stop();
            xiaozhi_display_tip("已停止播放");
        }
        else
        {
            // 🔴 音乐和 TTS 抢同一个 ES8311，不能同时放。
            //    只在真正空闲时才允许插音乐：
            //    SPEAKING = 小智在说话；LISTENING/STOPPING = 正在收/发用户语音，
            //    这时候放音乐会让喇叭声混进上传的音频里。
            if (xiaozhi_handle.current_state != XIAOZHI_STATUS_IDLE)
            {
                ESP_LOGW("button", "小智正在对话中(state=%d)，先不放音乐",
                         (int)xiaozhi_handle.current_state);
                xiaozhi_display_tip("对话中 稍后再放");
                return;
            }
            xiaozhi_display_tip("正在加载音乐");
            // 歌名先写死，验证链路。之后可以接语音识别结果或做本地歌单
            xiaozhi_music_play("卡农");
        }
    }

    if (event == 3)
    {
        // 后面的按键被长按了
        ESP_LOGI("button", "back button long press start");
        xiaozhi_wifi_reset();
    }
}

void xiaozhi_create_all_ringbuffers(void)
{
    xiaozhi_handle.sr2encoder_ringbuffer_handle = xRingbufferCreateWithCaps(32 * 1024, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    xiaozhi_handle.encoder_out_ring_h = xRingbufferCreateWithCaps(32 * 1024, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);
    xiaozhi_handle.decoder_in_ring_h = xRingbufferCreateWithCaps(32 * 1024, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);

    if (xiaozhi_handle.sr2encoder_ringbuffer_handle == NULL ||
        xiaozhi_handle.encoder_out_ring_h == NULL ||
        xiaozhi_handle.decoder_in_ring_h == NULL)
    {
        ESP_LOGE(TAG, "音频环形缓冲区创建失败");
        abort();
    }
}

void encoder_decoder_test_task(void *arg)
{
    // 从编码器的输出缓冲区 读取数据 发给 解码器的输入缓冲区
    ESP_LOGI("main", "啊啊啊");
    while (1)
    {
        size_t data_size = 0;
        void *data = xRingbufferReceive(xiaozhi_handle.encoder_out_ring_h, &data_size, portMAX_DELAY);
        // ESP_LOGI("main", "123321");
        // xRingbufferSend(xiaozhi_handle.decoder_in_ring_h, data, data_size, portMAX_DELAY);
        vRingbufferReturnItem(xiaozhi_handle.encoder_out_ring_h, data);
    }
}

void app_main(void)
{
    // 🔴 必须是第一件事：把功放使能脚拉低。
    //    PA-EN(GPIO7) 硬件上被 R13 10k 上拉到 VBAT，上电即使能；
    //    而 codec 驱动关它的时机在 app_main 末尾的 xiaozhi_sr_init() 里，
    //    中间还夹着会阻塞到联网成功的 xiaozhi_wifi_init()。
    //    不在这里提前关掉，开机就会有一声刺耳的 pop。
    xiaozhi_hard_codec_pa_mute_early();

    xiaozhi_create_all_ringbuffers();

    // 0. 创建一个用以管理小智业务的事件标志组
    xiaozhi_handle.event_group_h = xEventGroupCreate();
    xiaozhi_handle.tts_stream_stopped = true;
    xiaozhi_handle.decoder_busy = false;
    xiaozhi_handle.listen_started = false;
    xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_PLAYBACK_IDLE);
    xiaozhi_handle.wake_callback = wake_cb;
    xiaozhi_handle.ws_textframe_process = ws_textframe_process;
    xiaozhi_handle.ws_binaryframe_process = ws_binaryframe_process;
    xiaozhi_handle.vad_changed_callback = vad_changed_cb;
    // 1. 各种初始化
    // 1.1 先初始化lvgl
    xiaozhi_display_init();
    xiaozhi_lvgl_pro_init();
    // 1.2 按键必须排在 wifi 前面初始化！
    //     xiaozhi_wifi_init() 结尾有 xEventGroupWaitBits(..., portMAX_DELAY)，会一直阻塞到连上wifi。
    //     按键要是排在它后面：连不上wifi -> 按键根本没被创建 -> 长按sw3清配网永远触发不了，
    //     就成了"清了配网连不上、连不上又没按键去清"的死结。
    xiaozhi_button_init();
    xiaozhi_button_front_register_cb(BUTTON_SINGLE_CLICK, button_cb, (void *)1);
    xiaozhi_button_back_register_cb(BUTTON_SINGLE_CLICK, button_cb, (void *)2);
    xiaozhi_button_back_register_cb(BUTTON_LONG_PRESS_START, button_cb, (void *)3);
    // 1.3 再初始化wifi（没配过网的话会在这里显示二维码，并阻塞等待配网+联网成功）
    xiaozhi_wifi_init();
    // 1.4 配网成功就删除二维码
    xiaozhi_display_delete_qrcode();

    // xiaozhi_display_test();
    // 2. 去拿了激活信息
    xiaozhi_active_request();
    // 2.1 xiaozhi的句柄里现在有激活信息
    if (xiaozhi_handle.active_flag == false)
    {
        char *temp_buffer = (char *)calloc(60, 1);
        sprintf(temp_buffer, "请到官网控制台激活设备\n 激活码: %s", xiaozhi_handle.active_code);
        xiaozhi_display_text(temp_buffer);
        free(temp_buffer);
        xiaozhi_display_tip("激活后单击sw2按键");
    }

    // 刚开机时为空闲状态。先准备网络、编解码和发送任务，最后启动 SR，
    // 避免刚检测到唤醒词时下游任务或 WebSocket 句柄尚未就绪。
    xiaozhi_handle.current_state = XIAOZHI_STATUS_IDLE;
    xiaozhi_display_log_heap("激活完成");
    xiaozhi_ws_init();
    xiaozhi_opus_encoder_init();
    xiaozhi_opus_decoder_init();
    xiaozhi_display_log_heap("opus编解码就绪");
    // 🔴 这个回环测试任务绝对不能和 ws_send_audio_task 同时开！
    //    两个任务都在 xRingbufferReceive(encoder_out_ring_h)，会互相抢同一份opus数据，
    //    被它抢到的帧直接 vRingbufferReturnItem 丢掉、发不到服务器 ->
    //    现象就是"唤醒成功了，但小智听不见你说话、没法继续对话"。
    //    只有在做本地自发自收回环测试时才放开它，那时要把 ws_send_audio_task 注释掉。
    // xTaskCreatePinnedToCoreWithCaps(encoder_decoder_test_task, "encoder_decoder_test_task", 32 * 1024, NULL, 16, NULL, 1, MALLOC_CAP_SPIRAM);
    // 创建发送音频的任务
    xTaskCreatePinnedToCoreWithCaps(ws_send_audio_task, "ws_send_audio_task", 4096, NULL, 16, NULL, 1, MALLOC_CAP_SPIRAM);
    // 处理"被唤醒"的任务：把联网握手从 SR 的 fetch 任务里挪出来，避免 AFE FEED 缓冲溢出
    xTaskCreatePinnedToCoreWithCaps(wake_handle_task, "wake_handle_task", 8 * 1024, NULL, 5, NULL, 0, MALLOC_CAP_SPIRAM);
    // 顶部提示栏跟随状态显示"正在聆听中 / 正在讲话中"。
    // 只有已激活时才启动：没激活时提示栏要一直显示"激活后单击sw2按键"，不能被覆盖
    if (xiaozhi_handle.active_flag)
    {
        xiaozhi_display_status_start();
    }
    xiaozhi_sr_init();
    // 🔑 SR（AFE + WakeNet）是内部 RAM 的大户，这条快照是判断"唤醒时还剩多少内部 RAM
    //    给 TLS"的关键。mbedtls 一条连接要 IN 16384 + OUT 4096 ≈ 20KB 的内部 RAM
    //    （CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y），largest 小于这个数就会
    //    报 mbedtls_ssl_setup returned -0x7F00
    xiaozhi_display_log_heap("SR就绪(唤醒前基线)");
}
