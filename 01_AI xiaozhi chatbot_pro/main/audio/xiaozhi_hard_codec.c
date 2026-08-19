#include "audio/xiaozhi_hard_codec.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "display/xiaozhi_lvgl_pro.h"
#include <string.h>

#define TAG "xiaozhi_hard_codec"

// 功放使能脚。原理图上 PA-EN 经 R13 10kΩ 上拉到 VBAT，
// 所以上电默认就是"功放已使能"，这正是开机那一声刺耳响的来源。
#define XIAOZHI_PA_EN_GPIO GPIO_NUM_7

i2c_master_bus_handle_t i2c0_bus_handle;

i2s_chan_handle_t i2s_tx_chan_handle;
i2s_chan_handle_t i2s_rx_chan_handle;

esp_codec_dev_handle_t codec_dev_handle;
static bool codec_ready = false;

// 🔴 必须在 app_main 最开头调，越早越好。
//    原因：PA-EN(GPIO7) 被 R13 10kΩ 上拉到 VBAT -> 上电瞬间功放就是使能态。
//    而真正把它拉低的动作在 es8311_codec_new() 里（es8311.c:752 的
//    es8311_pa_power(ES_PA_SETUP | ES_PA_DISABLE)），那个函数由
//    xiaozhi_hard_codec_init() 调用，而后者挂在 xiaozhi_sr_init() 里、
//    是 app_main 的最后一步 —— 前面还有 xiaozhi_wifi_init() 会阻塞到连上 WiFi。
//    也就是说上电到功放被关掉之间可能隔了好几秒，这期间 ES8311 完全没配置、
//    DAC 输出不确定，全被功放放大出来 = 开机那一声刺耳的响。
//    这里先手工把它拉低，之后 codec 驱动接管它，不冲突（同一个 GPIO，方向一致）。
void xiaozhi_hard_codec_pa_mute_early(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << XIAOZHI_PA_EN_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK)
    {
        ESP_LOGW(TAG, "功放使能脚配置失败，开机可能有 pop 声");
        return;
    }
    // pa_reverted 默认 false = 高有效，所以拉低 = 关闭功放
    gpio_set_level(XIAOZHI_PA_EN_GPIO, 0);
    ESP_LOGI(TAG, "功放已提前静音(GPIO%d=0)，等 codec 就绪后由驱动接管",
             (int)XIAOZHI_PA_EN_GPIO);
}

static bool xiaozhi_hard_codec_i2c_init(void)
{
    i2c_master_bus_config_t i2c_bus_config = {0};
    i2c_bus_config.i2c_port = I2C_NUM_0;
    i2c_bus_config.clk_source = I2C_CLK_SRC_DEFAULT;

    i2c_bus_config.scl_io_num = GPIO_NUM_1;
    i2c_bus_config.sda_io_num = GPIO_NUM_0;
    i2c_bus_config.glitch_ignore_cnt = 7;
    i2c_bus_config.flags.enable_internal_pullup = true;
    esp_err_t ret = i2c_new_master_bus(&i2c_bus_config, &i2c0_bus_handle);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "I2C 总线初始化失败: %s", esp_err_to_name(ret));
        return false;
    }
    return true;
}

static bool xiaozhi_hard_codec_i2s_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    // 🔴 这里刻意用 IDF 默认值（dma_desc_num=6, dma_frame_num=240），不要再往小改。
    //    单声道 16bit @16kHz 下 bytes_per_frame = 2，所以：
    //      默认 6×240 帧 = 2880 B = 90 ms 缓冲
    //      之前改成 2×128 帧 =  512 B = 16 ms 缓冲
    //    auto_clear=true 时 DMA 一饿就吐零 -> 每次饥饿插一段静音 -> 咔哒声。
    //    TTS 是流式下发的，网络抖动轻易超过 16ms，所以 16ms 缓冲会持续爆音，
    //    听起来就是"声音很刺耳"。改回 90ms 只多花 (1440-256)×2 = 2368 B ≈ 2.3KB
    //    内部 RAM —— 为省这 2.3KB 换持续爆音不划算。
    //    （当初改小是为了缓解内部 RAM 紧张；那条已经用 CONFIG_MBEDTLS_DYNAMIC_BUFFER 解决）
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 240;
    // 饥饿时输出静音而不是循环播放上一块缓冲（后者会变成刺耳的重复音）
    chan_cfg.auto_clear = true;
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(16, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_3,
            .bclk = GPIO_NUM_2,
            .ws = GPIO_NUM_5,
            .dout = GPIO_NUM_6,
            .din = GPIO_NUM_4},
    };

    // 创建通道
    esp_err_t ret = i2s_new_channel(&chan_cfg, &i2s_tx_chan_handle, &i2s_rx_chan_handle);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "I2S 通道创建失败: %s", esp_err_to_name(ret));
        return false;
    }
    // 初始化通道
    ret = i2s_channel_init_std_mode(i2s_tx_chan_handle, &std_cfg);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "I2S TX 初始化失败: %s", esp_err_to_name(ret));
        return false;
    }
    ret = i2s_channel_init_std_mode(i2s_rx_chan_handle, &std_cfg);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "I2S RX 初始化失败: %s", esp_err_to_name(ret));
        return false;
    }
    // 不要在这里提前 enable。esp_codec_dev_open() 会根据采样参数完成
    // 最终配置并使能 I2S；提前 enable 会导致后续 reconfig 返回 ESP_ERR_INVALID_STATE。
    return true;
}

void xiaozhi_hard_codec_init(void)
{
    if (!xiaozhi_hard_codec_i2c_init() || !xiaozhi_hard_codec_i2s_init())
    {
        ESP_LOGE(TAG, "音频硬件初始化失败，停止创建 codec 设备");
        return;
    }

    // 为编解码器设备实现控制接口，数据接口和 GPIO 接口 (使用默认提供的接口实现)
    audio_codec_i2s_cfg_t i2s_cfg = {
        .rx_handle = i2s_rx_chan_handle,
        .tx_handle = i2s_tx_chan_handle};

    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);

    audio_codec_i2c_cfg_t i2c_cfg = {
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = i2c0_bus_handle};
    const audio_codec_ctrl_if_t *out_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    // 基于控制接口和 ES8311 特有的配置实现 audio_codec_if_t 接口

    es8311_codec_cfg_t es8311_cfg = {
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .ctrl_if = out_ctrl_if,
        .gpio_if = gpio_if,
        .pa_pin = GPIO_NUM_7,
        .use_mclk = true};
    const audio_codec_if_t *out_codec_if = es8311_codec_new(&es8311_cfg);

    esp_codec_dev_cfg_t dev_cfg = {
        .codec_if = out_codec_if,              // es8311_codec_new 获取到的接口实现
        .data_if = data_if,                    // audio_codec_new_i2s_data 获取到的数据接口实现
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT, // 设备同时支持录制和播放
    };
    codec_dev_handle = esp_codec_dev_new(&dev_cfg);
    if (codec_dev_handle == NULL)
    {
        ESP_LOGE(TAG, "ES8311 codec 设备创建失败");
        return;
    }
    // 以下代码展示如何播放音频
    esp_codec_dev_set_out_vol(codec_dev_handle, 90.0);
    esp_codec_dev_set_in_gain(codec_dev_handle, 15.0);

    esp_codec_dev_sample_info_t fs = {
        .sample_rate = 16000,
        .channel = 1,
        .bits_per_sample = 16,
    };
    esp_err_t ret = esp_codec_dev_open(codec_dev_handle, &fs);
    if (ret != ESP_CODEC_DEV_OK)
    {
        ESP_LOGE(TAG, "ES8311 codec 打开失败: %s", esp_err_to_name(ret));
        return;
    }
    codec_ready = true;
}

void xiaozhi_hard_codec_play(uint8_t *data, uint32_t data_size)
{
    if (codec_ready && codec_dev_handle != NULL)
    {
        esp_codec_dev_write(codec_dev_handle, data, data_size);
    }
}

void xiaozhi_hard_codec_record(uint8_t *data, uint32_t data_size)
{
    if (codec_ready && codec_dev_handle != NULL)
    {
        esp_codec_dev_read(codec_dev_handle, data, data_size);
    }
    else if (data != NULL)
    {
        memset(data, 0, data_size);
    }
}

int last_volume = 0;

void xiaozhi_hard_codec_set_volume(int volume)
{
    last_volume = volume;
    if (codec_ready && codec_dev_handle != NULL)
    {
        esp_codec_dev_set_out_vol(codec_dev_handle, volume);
    }
    xiaozhi_lvgl_pro_set_volume(volume, volume == 0);
    xiaozhi_lvgl_pro_toast(volume == 0 ? "Muted" : "Volume updated");
}

void xiaozhi_hard_codec_set_mute(bool mute)
{
    if (codec_ready && codec_dev_handle != NULL)
    {
        esp_codec_dev_set_out_vol(codec_dev_handle, mute == true ? 0 : last_volume);
    }
    xiaozhi_lvgl_pro_set_volume(mute ? 0 : last_volume, mute);
    xiaozhi_lvgl_pro_toast(mute ? "Muted" : "Unmuted");
}
