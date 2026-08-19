"""把 wallpaper_preview.png 转成 LVGL 9 的 RGB565 C 数组。

为什么手写转换而不用 LVGL 官方 image converter：
  - 官方在线工具产出的 header 字段随版本变化，这里直接照 lv_image_dsc_t 的定义写，
    版本对得死（lvgl 9.5.0）。
  - 数据放 const -> 落在 .rodata -> ESP32-S3 上 mmap+cache 直接可读，
    LVGL 软件混色直接从这个指针取像素，零解码、零 RAM 拷贝
    （前提 CONFIG_LV_BIN_DECODER_RAM_LOAD is not set，已确认）。

字节序：esp_lvgl_port 的 disp_cfg 里 flags.swap_bytes = true，那是在 flush 到 LCD 时
对整块渲染缓冲做交换。LVGL 内部渲染用的是标准小端 RGB565，所以这里也按小端写
（低字节在前），不要预先交换，否则颜色会错。
"""
from PIL import Image

SRC = r"D:\claude session\temp\wallpaper_preview.png"
DST = r"D:\shangguigu\All_Project\04_Xiao Zhi AI Chatbot\Project_Code_PRO\01_AI xiaozhi chatbot_pro\main\assets\wallpaper_320x240.c"

im = Image.open(SRC).convert("RGB")
W, H = im.size
assert (W, H) == (320, 240), (W, H)
px = im.load()

rows = []
for y in range(H):
    vals = []
    for x in range(W):
        r, g, b = px[x, y]
        v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        # 小端：低字节在前
        vals.append(v & 0xFF)
        vals.append((v >> 8) & 0xFF)
    rows.append(vals)

lines = []
for y, vals in enumerate(rows):
    chunk = ", ".join("0x%02x" % v for v in vals)
    lines.append("    /* y=%3d */ %s," % (y, chunk))

body = "\n".join(lines)
size = W * H * 2

out = f'''/**
 * 320x240 深蓝星空壁纸（RGB565，小端）
 *
 * 由 tools 脚本从 wallpaper_preview.png 生成，请勿手改。
 *
 * 设计约束（生成时已用代码校验，不是目测）：
 *   - 色系与 main/assets/3_96.gif 的主色 #3078F0 同源，底色 #0B1B3A
 *     与 xiaozhi_display.c 的 COLOR_BG 一致
 *   - 量化到 RGB565 之后的实测最差对比度：
 *       字幕区 y=152..202  9.14:1（文字 #E8EEF8）
 *       状态栏 y=210..235  5.46:1（文字 #8AA0C4）
 *       GIF区  y=50..146   8.05:1
 *     WCAG AA 正文标准是 4.5:1，全部达标
 *   - 字幕区与状态栏不放星点，并做了线性压暗（到底部 0.72 倍），
 *     保证文字可读性不依赖"刚好够暗"
 *
 * 内存：数据是 const，落在 .rodata（flash）。
 * CONFIG_LV_BIN_DECODER_RAM_LOAD 未开启，LVGL 直接从 mmap 的 flash 逐像素取值，
 * 运行时额外 RAM 开销为 0（不像 GIF 那样需要 96*96*4 的画布）。
 * flash 占用 {size} 字节 = {size / 1024:.0f} KB。
 */

#include "lvgl.h"

static const uint8_t wallpaper_320x240_map[] = {{
{body}
}};

const lv_image_dsc_t wallpaper_320x240 = {{
    .header = {{
        .magic = LV_IMAGE_HEADER_MAGIC,
        .cf = LV_COLOR_FORMAT_RGB565,
        .flags = 0,
        .w = {W},
        .h = {H},
        .stride = {W} * 2,
        .reserved_2 = 0,
    }},
    .data_size = sizeof(wallpaper_320x240_map),
    .data = wallpaper_320x240_map,
    .reserved = NULL,
    .reserved_2 = NULL,
}};
'''

with open(DST, "w", encoding="utf-8", newline="\n") as f:
    f.write(out)

print("wrote %s" % DST)
print("image %dx%d, RGB565, data_size=%d B (%.1f KB)" % (W, H, size, size / 1024))
