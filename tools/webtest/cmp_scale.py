#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""cmp_scale.py —— 比较 JS 面积平均缩放 与 PIL LANCZOS 的差距

用法: python cmp_scale.py <src.gif|png> <js.rgb> [mode]
      输出平均/中位/最大逐通道误差（0~255）
"""
import sys

from PIL import Image, ImageOps

src, rgbp = sys.argv[1], sys.argv[2]
mode = sys.argv[3] if len(sys.argv) > 3 else "cover"

im = Image.open(src)
im.seek(0)
im = im.convert("RGBA")
bg = Image.new("RGBA", im.size, (0, 0, 0, 255))
bg.alpha_composite(im)
im = bg.convert("RGB")
if mode == "cover":
    ref = ImageOps.fit(im, (240, 240), Image.LANCZOS)
else:
    o = ImageOps.contain(im, (240, 240), Image.LANCZOS)
    ref = Image.new("RGB", (240, 240), (0, 0, 0))
    ref.paste(o, ((240 - o.width) // 2, (240 - o.height) // 2))

js = open(rgbp, "rb").read()
if len(js) != 240 * 240 * 3:
    sys.exit("RGB 长度不对: %d" % len(js))
rp = ref.tobytes()

diffs = []
worst = 0
for i in range(0, len(js), 3):
    d = max(abs(js[i] - rp[i]), abs(js[i + 1] - rp[i + 1]), abs(js[i + 2] - rp[i + 2]))
    diffs.append(d)
    if d > worst:
        worst = d
diffs.sort()
n = len(diffs)
print("像素数 %d" % n)
print("平均通道误差 %.2f/255   中位 %d   P95 %d   最大 %d"
      % (sum(diffs) / float(n), diffs[n // 2], diffs[int(n * 0.95)], worst))
