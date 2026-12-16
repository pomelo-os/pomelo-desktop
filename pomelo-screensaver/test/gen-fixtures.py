#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 產生測試用的圖片（全部程式自己畫，沒有任何外部素材，授權同本專案 GPL-3.0-or-later）：
# 幾張山景（橫、直、超寬）、JPEG／PNG／GIF／WebP 各一，另外有壞掉的圖與空檔案。
import math, os, random, sys
from PIL import Image, ImageDraw, ImageFilter

out = sys.argv[1] if len(sys.argv) > 1 else "fixtures"
os.makedirs(out, exist_ok=True)

def lerp(a, b, t): return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))

def scene(w, h, seed, sky_a, sky_b, sun, ranges, snow=False):
    rnd = random.Random(seed)
    img = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(img)
    for y in range(h):
        d.line([(0, y), (w, y)], fill=lerp(sky_a, sky_b, y / h))
    sx, sy, sr = int(w * sun[0]), int(h * sun[1]), int(min(w, h) * 0.07)
    glow = Image.new("RGB", (w, h), (0, 0, 0))
    gd = ImageDraw.Draw(glow)
    for k in range(8, 0, -1):
        r = sr * (1 + k * 0.8)
        c = int(255 * 0.09 * (9 - k) / 8)
        gd.ellipse([sx - r, sy - r, sx + r, sy + r], fill=(c, int(c * 0.8), int(c * 0.5)))
    glow = glow.filter(ImageFilter.GaussianBlur(sr))
    from PIL import ImageChops
    img = ImageChops.add(img, glow)
    d = ImageDraw.Draw(img)
    d.ellipse([sx - sr, sy - sr, sx + sr, sy + sr], fill=(255, 244, 214))
    for i, (col, base, amp) in enumerate(ranges):
        pts = [(0, h)]
        ph = rnd.random() * 10
        for x in range(0, w + 8, 8):
            yy = h * base - amp * h * (0.6 * math.sin(x / w * 5 + ph) + 0.3 * math.sin(x / w * 13 + ph * 2) + 0.1 * math.sin(x / w * 31 + ph * 3))
            pts.append((x, yy))
        pts.append((w, h))
        d.polygon(pts, fill=col)
    # 一點顆粒，避免 JPEG 壓成一整塊
    px = img.load()
    for _ in range(w * h // 40):
        x, y = rnd.randrange(w), rnd.randrange(h)
        r, g, b = px[x, y]
        n = rnd.randrange(-6, 7)
        px[x, y] = (max(0, min(255, r + n)), max(0, min(255, g + n)), max(0, min(255, b + n)))
    return img

dawn = [((92, 70, 120), 0.62, 0.10), ((60, 50, 100), 0.74, 0.12), ((30, 28, 64), 0.88, 0.10)]
day = [((90, 140, 150), 0.60, 0.12), ((50, 100, 110), 0.74, 0.12), ((24, 60, 70), 0.90, 0.08)]
dusk = [((150, 70, 80), 0.64, 0.10), ((110, 50, 70), 0.78, 0.12), ((50, 28, 50), 0.92, 0.07)]
night = [((30, 40, 80), 0.66, 0.12), ((18, 26, 60), 0.80, 0.10), ((8, 12, 30), 0.92, 0.06)]

scene(1920, 1280, 1, (255, 190, 150), (90, 70, 140), (0.7, 0.45), dawn).save(f"{out}/dawn.jpg", quality=88)
scene(1800, 1200, 2, (150, 210, 235), (225, 240, 230), (0.25, 0.30), day).save(f"{out}/day.png")
scene(1000, 1600, 3, (255, 150, 110), (110, 60, 120), (0.5, 0.40), dusk).save(f"{out}/dusk-portrait.jpg", quality=88)
scene(3000, 1000, 4, (40, 50, 110), (150, 110, 160), (0.8, 0.35), night).save(f"{out}/night-wide.jpg", quality=88)
g = scene(640, 400, 5, (255, 200, 160), (120, 90, 150), (0.4, 0.4), dawn)
g.save(f"{out}/small.gif")
# 交錯的 GIF 與有透明色的 GIF 也各一
scene(480, 300, 6, (200, 230, 255), (255, 240, 220), (0.6, 0.3), day).save(f"{out}/interlaced.gif", interlace=True)
scene(1600, 1000, 7, (255, 170, 120), (80, 60, 130), (0.3, 0.5), dusk).save(f"{out}/dusk.webp", quality=85)
# 壞檔
open(f"{out}/broken.jpg", "wb").write(b"\xff\xd8\xff\xe0\x00\x10JFIF" + os.urandom(300))
open(f"{out}/truncated.png", "wb").write(open(f"{out}/day.png", "rb").read()[:1500])
open(f"{out}/empty.png", "wb").close()
open(f"{out}/not-an-image.jpg", "w").write("hello")
open(f"{out}/huge.png", "wb").write(b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR\x00\x01\x00\x00\x00\x01\x00\x00\x08\x06\x00\x00\x00" + b"\0" * 30)  # 65536×65536 的檔頭
