#pragma once

#include <stdbool.h>
#include <stdint.h>

void xiaozhi_display_test(void);

void xiaozhi_display_init(void);

void xiaozhi_display_show_qrcode(char *data, uint32_t data_len);

void xiaozhi_display_delete_qrcode(void);

void xiaozhi_display_text(char *text);

void xiaozhi_display_emoji(char *emoji_name);

bool xiaozhi_display_show_active_gif(void);

void xiaozhi_display_tip(char *tip);

// 显示"我说的话"（服务器 stt 报文）。传 NULL 或空串则隐藏该气泡。
void xiaozhi_display_stt(const char *text);

// 启动顶部提示栏的状态跟随任务（正在聆听中 / 正在讲话中）。
// 必须在激活流程走完、提示栏不再被激活提示占用之后再调。
void xiaozhi_display_status_start(void);

// 打印内部 RAM / PSRAM 余量。排查 mbedtls_ssl_setup -0x7F00（内部 RAM 耗尽）用。
void xiaozhi_display_log_heap(const char *stage);
