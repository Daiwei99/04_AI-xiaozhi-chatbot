#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Optional visual layer. It owns its widgets and never changes the core UI state machine. */
void xiaozhi_lvgl_pro_init(void);

void xiaozhi_lvgl_pro_on_wake(void);
void xiaozhi_lvgl_pro_on_audio_pcm(const int16_t *samples, size_t byte_len);

void xiaozhi_lvgl_pro_set_volume(int volume, bool muted);
void xiaozhi_lvgl_pro_set_connection(bool connected, bool handshake_done, bool error);
void xiaozhi_lvgl_pro_set_emotion(const char *emotion);
void xiaozhi_lvgl_pro_toast(const char *text);

void xiaozhi_lvgl_pro_music_active(bool active);
void xiaozhi_lvgl_pro_set_song(const char *title);
void xiaozhi_lvgl_pro_set_music_progress(uint32_t played_bytes, uint32_t total_bytes);

/* 🌈 把 UTF-8 文本逐字染成彩虹，产出 LVGL recolor 内联语法 "#RRGGBB 字#"。
 *
 * 🔴 用之前目标 label 必须满足两条，否则出乱码：
 *      1. lv_label_set_recolor(label, true)
 *      2. long mode **不能是 LV_LABEL_LONG_MODE_DOTS**
 *         （DOTS 按字节偏移塞 "..."，会切断颜色标记）
 *
 * dst_size 建议给源串长度的 10 倍（每个 ASCII 字最坏膨胀到 10 字节）。
 * 装不下时按整字截断，不会写出半个标记。
 * hue_offset 平移整条彩虹的起始色相，用 xiaozhi_lvgl_pro_rainbow_phase() 取当前值。
 */
void xiaozhi_lvgl_pro_rainbow_text(const char *src, char *dst, size_t dst_size, uint16_t hue_offset);

/* 当前色相（主循环每 120ms 推进）。用来让不同时刻染的文本错开颜色。 */
uint16_t xiaozhi_lvgl_pro_rainbow_phase(void);

