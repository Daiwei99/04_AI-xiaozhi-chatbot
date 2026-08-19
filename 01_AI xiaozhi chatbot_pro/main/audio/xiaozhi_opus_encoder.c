#include "xiaozhi_opus_encoder.h"
#include "esp_opus_enc.h"
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "freertos/ringbuf.h"
#include "common/common_types.h"
#include <string.h>

#define TAG "xiaozhi_opus_encoder"

uint8_t *pcm_data_buffer;
uint8_t *opus_data_buffer;
int pcm_input_size = 0;
int opus_output_size = 0;
esp_audio_enc_handle_t encoder = NULL;

void xiaozhi_opus_encoder_task(void *arg);

static bool encode_and_queue_frame(esp_audio_enc_in_frame_t *in_frame,
                                   esp_audio_enc_out_frame_t *out_frame)
{
    out_frame->encoded_bytes = 0;
    esp_audio_err_t ret = esp_opus_enc_process(encoder, in_frame, out_frame);
    if (ret != ESP_AUDIO_ERR_OK || out_frame->encoded_bytes == 0)
    {
        ESP_LOGE(TAG, "Opus encode failed: ret=%d, encoded_bytes=%lu",
                 ret, (unsigned long)out_frame->encoded_bytes);
        return false;
    }

    if (xRingbufferSend(xiaozhi_handle.encoder_out_ring_h,
                        out_frame->buffer,
                        out_frame->encoded_bytes,
                        portMAX_DELAY) != pdTRUE)
    {
        ESP_LOGE(TAG, "Opus 输出环形缓冲区写入失败");
        return false;
    }
    return true;
}

void xiaozhi_opus_encoder_init(void)
{

    esp_opus_enc_config_t opus_cfg = {
        .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,
        .channel = ESP_AUDIO_MONO,
        .bits_per_sample = ESP_AUDIO_BIT16,
        .bitrate = 32000,
        .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS,
        .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,
        .complexity = 5,
        .enable_fec = false,
        .enable_dtx = false,
        .enable_vbr = false,
    };

    esp_opus_enc_open(&opus_cfg, sizeof(esp_opus_enc_config_t), &encoder);

    esp_opus_enc_get_frame_size(encoder, &pcm_input_size, &opus_output_size);
    ESP_LOGI(TAG, "pcm_input_size:%d, opus_output_size:%d", pcm_input_size, opus_output_size);
    // 创建encoder的两个小缓冲区
    pcm_data_buffer = heap_caps_malloc(pcm_input_size, MALLOC_CAP_SPIRAM);
    opus_data_buffer = heap_caps_malloc(opus_output_size, MALLOC_CAP_SPIRAM);

    xTaskCreatePinnedToCoreWithCaps(xiaozhi_opus_encoder_task, "xiaozhi_opus_encoder_task", 32 * 1024, NULL, 5, NULL, 1, MALLOC_CAP_SPIRAM);
}

// 不停地从环形缓冲区拉数据来进行编码
void xiaozhi_opus_encoder_task(void *arg)
{
    esp_audio_enc_in_frame_t in_frame = {
        .buffer = pcm_data_buffer,
        .len = pcm_input_size, // 1920字节
    };

    esp_audio_enc_out_frame_t out_frame = {
        .buffer = opus_data_buffer,
        .len = opus_output_size,
    };
    size_t filled_size = 0;
    while (1)
    {
        size_t this_time_read_size = 0;
        void *data_pointer = xRingbufferReceiveUpTo(
            xiaozhi_handle.sr2encoder_ringbuffer_handle,
            &this_time_read_size,
            pdMS_TO_TICKS(20),
            pcm_input_size - filled_size);

        if (data_pointer != NULL && this_time_read_size > 0)
        {
            memcpy(in_frame.buffer + filled_size, data_pointer, this_time_read_size);
            vRingbufferReturnItem(xiaozhi_handle.sr2encoder_ringbuffer_handle, data_pointer);
            filled_size += this_time_read_size;
        }

        if (filled_size == (size_t)pcm_input_size)
        {
            encode_and_queue_frame(&in_frame, &out_frame);
            filled_size = 0;
            continue;
        }

        EventBits_t bits = xEventGroupGetBits(xiaozhi_handle.event_group_h);
        if (data_pointer == NULL && (bits & XIAOZHI_EVENT_ENCODER_INPUT_DONE))
        {
            // Opus 每次必须输入完整 60ms。尾部不足一帧时补零，不能把短语音尾巴
            // 留到下一轮，否则第二轮开头会与上一轮残留 PCM 拼成错误的一帧。
            if (filled_size > 0)
            {
                memset(in_frame.buffer + filled_size, 0, pcm_input_size - filled_size);
                encode_and_queue_frame(&in_frame, &out_frame);
                filled_size = 0;
            }

            xEventGroupClearBits(xiaozhi_handle.event_group_h,
                                 XIAOZHI_EVENT_ENCODER_INPUT_DONE);
            xEventGroupSetBits(xiaozhi_handle.event_group_h,
                               XIAOZHI_EVENT_ENCODER_DRAINED);
        }
    }
}
