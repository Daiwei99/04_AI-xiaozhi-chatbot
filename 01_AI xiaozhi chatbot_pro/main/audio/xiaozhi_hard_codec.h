#pragma once

#include "driver/i2c_master.h"

#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "soc/soc_caps.h"

#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"

void xiaozhi_hard_codec_init(void);

// 上电后尽早把功放使能脚拉低，消除开机 pop。
// PA-EN 被硬件上拉到 VBAT，不主动拉低的话从上电到 codec 初始化完成这段时间
// 功放一直是开的（中间还夹着阻塞式的 WiFi 连接），会放出一声刺耳的响。
void xiaozhi_hard_codec_pa_mute_early(void);

void xiaozhi_hard_codec_play(uint8_t *data, uint32_t data_size);

void xiaozhi_hard_codec_record(uint8_t *data, uint32_t data_size);

void xiaozhi_hard_codec_set_volume(int volume);
void xiaozhi_hard_codec_set_mute(bool mute);