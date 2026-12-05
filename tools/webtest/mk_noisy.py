#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""mk_noisy.py —— 造一个"照片级"GIF（每帧上万种颜色），
用来逼 JS 端走「自适应调色板 → 均匀降位」那条降色路。

不加这个就会以为 RLE 永远够用 —— 实际手机传的照片动图必走降色分支。
"""
import os
import random

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
W = H = 240
N = 6

random.seed(7)
frames = []
for i in range(N):
    im = Image.new("RGB", (W, H))
    px = im.load()
    for y in range(H):
        for x in range(W):
            r = (x * 255 // W + i * 12 + random.randint(0, 22)) & 255
            g = (y * 255 // H + random.randint(0, 22)) & 255
            b = ((x + y) * 128 // W + i * 9 + random.randint(0, 22)) & 255
            px[x, y] = (r, g, b)
    frames.append(im)

out = os.path.join(HERE, "noisy.gif")
frames[0].save(out, save_all=True, append_images=frames[1:], duration=80, loop=0)
print("OK", out, os.path.getsize(out), "bytes,", N, "frames")
