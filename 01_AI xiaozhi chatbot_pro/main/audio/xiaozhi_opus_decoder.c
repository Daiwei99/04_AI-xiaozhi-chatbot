#include "audio/xiaozhi_opus_decoder.h"
#include "esp_opus_dec.h"
#include "common/common_types.h"
#include "esp_heap_caps.h"
#include "audio/xiaozhi_hard_codec.h"
#include "audio/xiaozhi_music.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

esp_audio_dec_handle_t decoder_handle;

void xiaozhi_opus_decoder_task(void *arg);
void xiaozhi_opus_decoder_init(void)
{
    esp_opus_dec_cfg_t cfg = {
        .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,
        .channel = ESP_AUDIO_MONO,
        .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_60_MS,
        .self_delimited = false,
    };

    esp_opus_dec_open(&cfg, sizeof(cfg), &decoder_handle);

    xTaskCreatePinnedToCoreWithCaps(xiaozhi_opus_decoder_task, "xiaozhi_opus_decoder_task", 16 * 1024, NULL, 5, NULL, 0, MALLOC_CAP_SPIRAM);
}

void xiaozhi_opus_decoder_task(void *arg)
{
    // 1. 这是一个输出PCM数据结构体
    // 我们给他分配8k内存 其实如果是60ms音频 16k采样率 一个帧只会输出1920字节。
    // 不过看服务器文档好像会返回24k采样率音频 所以我们干脆搞个贼大的 就是8k
    esp_audio_dec_out_frame_t output_pcm_frame = {0};
    output_pcm_frame.buffer = heap_caps_malloc(8 * 1024, MALLOC_CAP_SPIRAM);
    output_pcm_frame.len = 8 * 1024;

    // 2. 这个是解码器的输入帧(opus格式) 里面的buffer和len我们不赋值 待会儿从ringbuffer里拿
    esp_audio_dec_in_raw_t input_opus_frame = {0};

    // 3. 下面这个东西是解码函数必须要传的参数 我们也不知道是干啥的 反正就是得传 先传再说
    esp_audio_dec_info_t dec_info = {0};
    xiaozhi_handle.decoder_busy = false;
    xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_PLAYBACK_IDLE);

    while (1)
    {
        // 4. 拿一个临时变量存一下要解码的数据长度
        size_t to_decode_data_len = 0;
        // 5.从环形缓冲区里拿到要解析的数据的长度和起始位置的指针。
        void *to_decode_data_pointer = xRingbufferReceive(xiaozhi_handle.decoder_in_ring_h,
                                                          &to_decode_data_len,
                                                          portMAX_DELAY);
        if (to_decode_data_pointer == NULL || to_decode_data_len == 0)
        {
            continue;
        }
        xiaozhi_handle.decoder_busy = true;
        // 6. 把要解码的数据长度和数据指针挂到 input_frame里去
        input_opus_frame.buffer = to_decode_data_pointer;
        input_opus_frame.len = to_decode_data_len;

        // 7. 判断是否还有数据要进行解码
        while (input_opus_frame.len > 0)
        {
            // 8. 这个函数调一次只会解码一个帧，它会在input_opus_frame的buffer里取出一个帧
            // 并且更新input_opus_frame中的consumed变量，相当于告诉我们它解码的这个帧有多长
            input_opus_frame.consumed = 0;
            output_pcm_frame.decoded_size = 0;
            esp_audio_err_t ret = esp_opus_dec_decode(decoder_handle,
                                                     &input_opus_frame,
                                                     &output_pcm_frame,
                                                     &dec_info);

            if (ret != ESP_AUDIO_ERR_OK || input_opus_frame.consumed == 0)
            {
                ESP_LOGW("xiaozhi_opus_decoder",
                         "Opus decode failed: ret=%d, remain=%lu, consumed=%lu",
                         ret,
                         (unsigned long)input_opus_frame.len,
                         (unsigned long)input_opus_frame.consumed);
                break;
            }

            // 9.解码后的数据是PCM格式的 可以直接扔给es8311播放
            if (output_pcm_frame.decoded_size > 0)
            {
                // 🔴 兜底：音乐在放的时候不能往 ES8311 写 TTS。
                //    正常路径下不会走到这里 —— 唤醒词已经在 wake_cb 里把音乐停了，
                //    等服务器回 TTS 时音乐早退干净了。但服务器是可以在任意时刻
                //    推 TTS 的（比如上一轮的尾包、超时重发），真撞上时两个任务
                //    同时调 esp_codec_dev_write，两路 PCM 按块交错 = 一片噪音。
                //    这里选择丢掉 TTS 而不是丢音乐：音乐是用户刚刚主动点的。
                if (xiaozhi_music_is_playing())
                {
                    ESP_LOGW("xiaozhi_opus_decoder",
                             "音乐播放中，丢弃 %u 字节 TTS PCM",
                             (unsigned)output_pcm_frame.decoded_size);
                }
                else
                {
                    xiaozhi_hard_codec_play(output_pcm_frame.buffer, output_pcm_frame.decoded_size);
                }
            }
            // 10. 把缓冲区指针向后移，长度往小减。这样就可以取出下一个帧了
            input_opus_frame.buffer += input_opus_frame.consumed;
            input_opus_frame.len -= input_opus_frame.consumed;
        }
        // 11. 记得释放ringbuffer 否则websocket没法继续往里面塞数据。
        vRingbufferReturnItem(xiaozhi_handle.decoder_in_ring_h, to_decode_data_pointer);
        xiaozhi_handle.decoder_busy = false;

        // WebSocket 内的帧有序：收到 tts stop 后不会再有本轮二进制音频。
        // 此时队列为空且当前帧已经阻塞播放完成，才能认为扬声器真正说完。
        UBaseType_t items_waiting = 0;
        vRingbufferGetInfo(xiaozhi_handle.decoder_in_ring_h,
                           NULL, NULL, NULL, NULL, &items_waiting);
        if (xiaozhi_handle.tts_stream_stopped && items_waiting == 0)
        {
            xEventGroupSetBits(xiaozhi_handle.event_group_h, XIAOZHI_EVENT_PLAYBACK_IDLE);
        }
    }
}
