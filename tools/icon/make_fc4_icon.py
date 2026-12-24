"""Draws the FC4 port's homebrew icon (256x256): an original flat picture in the style of the FC3 port's icon (dark
sky, layered flat shapes, one small motif): snowy Himalayan peaks at dusk under a string of prayer flags. No text,
logos or game assets. Rendered at 4x and downsampled for smooth edges.
  python tools/icon/make_fc4_icon.py OUT.jpg [OUT.png]"""
import sys
from PIL import Image, ImageDraw

S = 4
W = 256 * S
img = Image.new('RGB', (W, W))
d = ImageDraw.Draw(img)


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


# Dusk sky: deep indigo at the top, warm orange at the horizon.
top, mid, low = (22, 24, 52), (86, 52, 88), (236, 132, 72)
for y in range(W):
    t = y / (W * 0.62)
    c = lerp(top, mid, t / 0.6) if t < 0.6 else lerp(mid, low, min(1.0, (t - 0.6) / 0.4))
    d.line([(0, y), (W, y)], fill=c)

# A low sun behind the ridge.
d.ellipse([W * 0.56, W * 0.47, W * 0.76, W * 0.67], fill=(250, 196, 120))


def p(pts):
    return [(x * S, y * S) for x, y in pts]


# Far range: pale blue-violet with snow caps.
far = [(0, 170), (28, 138), (52, 152), (84, 110), (110, 140), (138, 104), (170, 146), (198, 122), (230, 150), (256, 132), (256, 256), (0, 256)]
d.polygon(p(far), fill=(108, 102, 146))
for peak, w, h in [((84, 110), 14, 14), ((138, 104), 16, 16), ((198, 122), 11, 10), ((28, 138), 9, 8)]:
    x, y = peak
    d.polygon(p([(x, y), (x - w, y + h), (x - w * 0.35, y + h * 0.7), (x, y + h * 1.05), (x + w * 0.4, y + h * 0.75), (x + w, y + h)]), fill=(236, 236, 246))

# Near ridge: dark slate, one big snowy peak.
near = [(0, 196), (40, 176), (70, 188), (112, 150), (150, 182), (184, 168), (220, 190), (256, 178), (256, 256), (0, 256)]
d.polygon(p(near), fill=(44, 48, 72))
d.polygon(p([(112, 150), (98, 164), (106, 161), (112, 168), (119, 162), (128, 165)]), fill=(214, 218, 232))

# Foreground slope.
d.polygon(p([(0, 226), (70, 212), (150, 224), (256, 210), (256, 256), (0, 256)]), fill=(24, 26, 40))

# Prayer flags on a sagging string, from a pole on the left down to the right.
d.line(p([(30, 66), (30, 232)]), fill=(30, 30, 40), width=3 * S)
pts = []
for i in range(41):
    t = i / 40
    x = 30 + t * 226
    y = 70 + t * 34 + 22 * (4 * t * (1 - t))
    pts.append((x, y))
d.line(p(pts), fill=(40, 36, 46), width=S)
colors = [(52, 112, 196), (238, 238, 232), (200, 52, 48), (60, 150, 84), (232, 186, 52)]
for k in range(10):
    t = (k + 0.6) / 10.5
    x = 30 + t * 226
    y = 70 + t * 34 + 22 * (4 * t * (1 - t))
    c = colors[k % 5]
    d.polygon(p([(x - 7, y), (x + 7, y + 1), (x + 6, y + 15), (x - 6, y + 14)]), fill=c)

out = img.resize((256, 256), Image.LANCZOS)
out.save(sys.argv[1], quality=92)
if len(sys.argv) > 2:
    out.save(sys.argv[2])
