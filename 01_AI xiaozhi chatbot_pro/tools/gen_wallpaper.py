"""生成 320x240 深蓝星空壁纸，供 ESP32-S3 小智项目当背景。

设计约束（都是从工程实测数据来的，不是随手定的）：
  1. 主色系必须和 3_96.gif 的亮蓝 #3078F0 同源，底色沿用 xiaozhi_display.c 的 #0B1B3A。
  2. 文字区域必须足够暗：主文字是 #E8EEF8（浅色），压在背景上要有 >=4.5:1 的对比度。
     版面（xiaozhi_display.c 里算过的）：
       y=4..39    顶部胶囊（有不透明底板，壁纸不露出 -> 不用管）
       y=50..146  GIF 区（居中 96x96）-> 这里可以亮一些做光晕，衬托机器人
       y=152..202 字幕区  <-- 必须暗
       y=210..235 状态栏  <-- 必须暗
  3. 星点要稀疏。ST7789 是 16bit 色，细碎高频噪点在 RGB565 下会出现色带和闪烁。
"""
import math
import random

from PIL import Image, ImageDraw, ImageFilter

W, H = 320, 240

# 与 xiaozhi_display.c 的宏保持一致
BG = (0x0B, 0x1B, 0x3A)
ACCENT = (0x30, 0x78, 0xF0)

# 固定种子：保证可复现，改参数时能对比差异
random.seed(20260816)

img = Image.new("RGB", (W, H), BG)
px = img.load()

# ── 1. 径向渐变：中心偏上（GIF 所在位置）最亮，向四角衰减 ──────────
# 中心放在 GIF 的中心 (160, 98)，让机器人像是站在光里
cx, cy = 160, 98
max_d = math.hypot(max(cx, W - cx), max(cy, H - cy))
for y in range(H):
    for x in range(W):
        d = math.hypot(x - cx, y - cy) / max_d
        # 1-d^1.4 让中心亮区收得紧一些，不至于整屏发灰
        k = max(0.0, 1.0 - d ** 1.4)
        # 中心最多比底色亮这么多（控制在很克制的范围，避免压不住文字）
        r = BG[0] + int(0x14 * k)
        g = BG[1] + int(0x2A * k)
        b = BG[2] + int(0x4E * k)
        px[x, y] = (r, g, b)

# ── 2. GIF 背后的一圈光晕 ────────────────────────────────────
glow = Image.new("L", (W, H), 0)
gd = ImageDraw.Draw(glow)
# 半径比 GIF 的 96 稍大，形成外扩的光
gd.ellipse([cx - 62, cy - 62, cx + 62, cy + 62], fill=150)
glow = glow.filter(ImageFilter.GaussianBlur(20))
img = Image.composite(Image.new("RGB", (W, H), ACCENT), img, glow.point(lambda v: int(v * 0.62)))

# ── 3. 星点：稀疏 + 只落在暗区，避免干扰文字 ──────────────────
d = ImageDraw.Draw(img)


def text_zone(y):
    """字幕区和状态栏：这两段不放星点，也不做提亮。"""
    return 150 <= y <= 238


stars = 0
attempts = 0
while stars < 130 and attempts < 8000:
    attempts += 1
    x = random.randint(0, W - 1)
    y = random.randint(0, H - 1)
    if text_zone(y):
        continue
    # 离中心太近的不放，免得和光晕、机器人抢注意力
    if math.hypot(x - cx, y - cy) < 92:
        continue
    br = random.choice([110, 140, 175, 205, 240])
    # 星点颜色偏冷白，带一点蓝，融进整体色调
    c = (br, int(br * 1.05), min(255, int(br * 1.35)))
    if random.random() < 0.30:
        # 少量稍大的星，制造层次；十字形比方块更像星
        d.point((x, y), fill=c)
        dim = tuple(int(v * 0.5) for v in c)
        d.point((x - 1, y), fill=dim)
        d.point((x + 1, y), fill=dim)
        d.point((x, y - 1), fill=dim)
        d.point((x, y + 1), fill=dim)
    else:
        d.point((x, y), fill=c)
    stars += 1

# ── 4. 底部压暗：确保字幕区和状态栏一定够暗 ────────────────────
# 这一步是"保证可读性"的兜底，不依赖前面渐变刚好够暗
for y in range(148, H):
    # 从 148 开始线性压暗，到底部压到 0.72
    t = (y - 148) / (H - 1 - 148)
    f = 1.0 - 0.28 * t
    for x in range(W):
        r, g, b = px[x, y]
        px[x, y] = (int(r * f), int(g * f), int(b * f))

img.save(r"D:\claude session\temp\wallpaper_preview.png")

# ── 5. 量化到 RGB565 后再验一次对比度（这才是屏上真实的颜色）─────
def to565(c):
    r, g, b = c
    v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
    # 还原成 8bit 看真实显示值
    r5 = (v >> 11) & 0x1F
    g6 = (v >> 5) & 0x3F
    b5 = v & 0x1F
    return (r5 * 255 // 31, g6 * 255 // 63, b5 * 255 // 31), v


def lum(c):
    def f(u):
        u /= 255.0
        return u / 12.92 if u <= 0.03928 else ((u + 0.055) / 1.055) ** 2.4
    r, g, b = c
    return 0.2126 * f(r) + 0.7152 * f(g) + 0.0722 * f(b)


def contrast(fg, bg):
    l1, l2 = lum(fg), lum(bg)
    if l1 < l2:
        l1, l2 = l2, l1
    return (l1 + 0.05) / (l2 + 0.05)


TEXT = (0xE8, 0xEE, 0xF8)      # 主文字
TEXT_DIM = (0x8A, 0xA0, 0xC4)  # 状态栏文字

zones = {
    "字幕区 y=152..202": (152, 202, TEXT),
    "状态栏 y=210..235": (210, 235, TEXT_DIM),
    "GIF区 y=50..146": (50, 146, TEXT),
}
print("量化到 RGB565 之后的实际对比度：")
for name, (y0, y1, fg) in zones.items():
    worst = 99.0
    worst_at = None
    for y in range(y0, y1 + 1):
        for x in range(16, W - 16):
            c565, _ = to565(px[x, y])
            r = contrast(fg, c565)
            if r < worst:
                worst = r
                worst_at = (x, y, c565)
    flag = "OK" if worst >= 4.5 else ("勉强" if worst >= 3.0 else "不合格")
    print("  %-20s 最差 %.2f:1  %s   最差点 %s" % (name, worst, flag, worst_at))
print()
print("说明：4.5:1 是 WCAG AA 正文标准；顶部胶囊有不透明底板，不参与统计。")
