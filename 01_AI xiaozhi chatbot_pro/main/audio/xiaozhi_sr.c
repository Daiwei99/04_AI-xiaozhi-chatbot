#include "xiaozhi_sr.h"

#include "esp_afe_sr_models.h"
#include "esp_afe_sr_iface.h"
#include "audio/xiaozhi_hard_codec.h"
#include "esp_log.h"
#include "common/common_types.h"
#include "display/xiaozhi_lvgl_pro.h"

#define TAG "xiaozhi_sr"

static const esp_afe_sr_iface_t *afe_handle = NULL;
esp_afe_sr_data_t *afe_data = NULL;

void xiaozhi_sr_init(void)
{
    // 0. 初始化ES8311

    xiaozhi_hard_codec_init();

    // 1. 初始化模型
    srmodel_list_t *models = esp_srmodel_init("model");
    // 2. 初始化配置
    afe_config_t *afe_config = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);

    // 关闭一些硬件上本来就不支持的功能 免得出现反效果
    afe_config->aec_init = false;
    afe_config->se_init = false;
    afe_config->ns_init = false;

    afe_config->vad_min_noise_ms = 500;  // The minimum duration of noise or silence in ms.
    afe_config->vad_min_speech_ms = 128; // The minimum duration of speech in ms.
    afe_config->vad_mode = VAD_MODE_2;   // The larger the mode, the higher the speech trigger probability.

    // 与项目文档保持一致，95 模式过于严格时会导致唤醒词无法命中。
    afe_config->wakenet_mode = DET_MODE_90;
    // 更多的内存分配到外部的sram里去
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    // 3. 获取afe（音频前端的句柄）
    afe_handle = esp_afe_handle_from_config(afe_config);
    if (afe_handle == NULL)
    {
        ESP_LOGE(TAG, "AFE 接口初始化失败");
        afe_config_free(afe_config);
        return;
    }
    // 4. 创建实例
    afe_data = afe_handle->create_from_config(afe_config);
    afe_config_free(afe_config);

    if (afe_data == NULL)
    {
        ESP_LOGE(TAG, "AFE 初始化失败");
        return;
    }

    // 启动喂数据和取数据的任务
    BaseType_t feed_created = xTaskCreatePinnedToCoreWithCaps(
        xiaozhi_sr_feed_task, "feed_task", 8 * 1024, NULL, 15, NULL, 0, MALLOC_CAP_SPIRAM);
    BaseType_t fetch_created = xTaskCreatePinnedToCoreWithCaps(
        xiaozhi_sr_fetch_task, "fetch_task", 8 * 1024, NULL, 8, NULL, 1, MALLOC_CAP_SPIRAM);

    if (feed_created != pdPASS || fetch_created != pdPASS)
    {
        ESP_LOGE(TAG, "SR 任务创建失败: feed=%ld, fetch=%ld",
                 (long)feed_created, (long)fetch_created);
        return;
    }
    ESP_LOGI(TAG, "SR feed/fetch 任务已启动");
}

void xiaozhi_sr_feed_task(void *arg)
{
    // 喂数据 不停地喂
    // 1. 根据模型地配置信息 得知这个模型一次需要多少采样点的数据来喂
    int feed_chunksize = afe_handle->get_feed_chunksize(afe_data);
    // 2. 这个模型有几张嘴（需要几个通道的数据）
    int feed_channel_num = afe_handle->get_feed_channel_num(afe_data);
    // 3. 从堆里分配一个空间 当作喂数据的缓冲区
    int16_t *feed_buffer = malloc(feed_chunksize * feed_channel_num * sizeof(int16_t));
    if (feed_buffer == NULL)
    {
        ESP_LOGE(TAG, "feed_buffer 分配失败");
        vTaskDelete(NULL);
        return;
    }
    while (1)
    {
        // 4. 从es8311里获取麦克风数据
        xiaozhi_hard_codec_record((uint8_t *)feed_buffer, feed_chunksize * feed_channel_num * sizeof(int16_t));
        // 5. 把数据喂到模型里
        afe_handle->feed(afe_data, feed_buffer);
    }
}

void xiaozhi_sr_fetch_task(void *arg)
{
    while (1)
    {
        // 1. 从模型里获取结果
        afe_fetch_result_t *result = afe_handle->fetch(afe_data);
        if (result == NULL || result->ret_value != ESP_OK)
        {
            ESP_LOGW(TAG, "AFE fetch 失败: ret=%d", result == NULL ? -1 : result->ret_value);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        // 2. result->data这个成员是 处理后的数据
        int16_t *processed_audio = result->data;
        xiaozhi_lvgl_pro_on_audio_pcm(processed_audio, result->data_size);
        // 3. 有没有人声
        vad_state_t vad_state = result->vad_state;
        // 4. 有没有唤醒词
        wakenet_state_t wakeup_state = result->wakeup_state;

        if (wakeup_state == WAKENET_DETECTED)
        {
            ESP_LOGI(TAG, "检测到了唤醒词!");
            xiaozhi_handle.wake_flag = true;
            // 下面这两行 可加可不加 加了更好 主要是为了在唤醒后精准地触发一次 人声状态改变的回调。
            xiaozhi_handle.last_vad_state = VAD_SILENCE;
            xiaozhi_handle.current_vad_state = VAD_SILENCE;
            // 执行回调
            if (xiaozhi_handle.wake_callback != NULL)
            {
                xiaozhi_handle.wake_callback();
            }
        }

        // 我们关注的是关键词唤醒后的 人声状态的改变
        if (xiaozhi_handle.wake_flag == true)
        {
            // 更新当前的状态 而且这个地方 唤醒后才会更新
            xiaozhi_handle.current_vad_state = vad_state;
            if (xiaozhi_handle.current_vad_state != xiaozhi_handle.last_vad_state)
            {

                if (xiaozhi_handle.vad_changed_callback != NULL)
                {
                    xiaozhi_handle.vad_changed_callback();
                }
            }
            // 把当前状态存为上一次状态
            xiaozhi_handle.last_vad_state = xiaozhi_handle.current_vad_state;
        }

        // 只采集当前用户输入。不能仅凭 wake_flag 判断，否则小智播放 TTS 时，
        // 扬声器回灌也会进入编码队列，并在下一轮 LISTENING 时被发给服务器。
        if (xiaozhi_handle.wake_flag == true &&
            xiaozhi_handle.current_state == XIAOZHI_STATUS_LISTENING &&
            vad_state == VAD_SPEECH)
        {
            // if vad cache is exists, please attach the cache to the front of processed_audio to avoid data loss
            if (result->vad_cache_size > 0)
            {
                int16_t *vad_cache = result->vad_cache;
                xRingbufferSend(xiaozhi_handle.sr2encoder_ringbuffer_handle, vad_cache, result->vad_cache_size, portMAX_DELAY);
            }
            xRingbufferSend(xiaozhi_handle.sr2encoder_ringbuffer_handle, processed_audio, result->data_size, portMAX_DELAY);
        }
    }
}
