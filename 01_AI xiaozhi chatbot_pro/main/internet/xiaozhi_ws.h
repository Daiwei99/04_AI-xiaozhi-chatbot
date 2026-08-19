#pragma once
#include "stdbool.h"
#include "stddef.h"

void xiaozhi_ws_init(void);

// 通道是否已经连上（发送前的前置判断，避免对未连接的客户端反复调用发送）
bool xiaozhi_ws_is_connected(void);

void xiaozhi_ws_send_hello(void);
bool xiaozhi_ws_open_channel(void);
void xiaozhi_ws_send_detect(void);

void xiaozhi_ws_send_abort(void);

void xiaozhi_ws_send_stop_listen(void);
bool xiaozhi_ws_send_start_listen(void);

void xiaozhi_ws_send_binary(const char *data, size_t len);

void xiaozhi_ws_send_iot_desc(void);
void xiaozhi_ws_send_iot_state(void);
