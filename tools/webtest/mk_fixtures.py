#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""mk_fixtures.py —— 造两张测试用 GIF

  single.gif   240x240 单帧（验证 ver2 原色 blob 是否与 Python 逐字节一致）
  wide.gif     400x300 单帧（验证 cover 缩放：JS 面积平均 vs PIL LANCZOS）
"""
import os

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(os.path.dirname(HERE), "demo.gif")

# 1) 单帧 240x240：直接取 demo.gif 的第一帧
im = Image.open(SRC)
im.seek(0)
im.convert("RGB").save(os.path.join(HERE, "single.gif"), optimize=False)

# 2) 400x300：把第一帧拉宽 + 加渐变，模拟"手机照片缩到 240"的路径
base = im.convert("RGB").resize((300, 300), Image.LANCZOS)
wide = Image.new("RGB", (400, 300))
wide.paste(base, (50, 0))
d = ImageDraw.Draw(wide)
for x in range(400):
    d.line([(x, 0), (x, 299)], fill=(x * 255 // 399, 90, 255 - x * 255 // 399))
wide = Image.blend(wide, base.resize((400, 300), Image.LANCZOS), 0.45)
wide.save(os.path.join(HERE, "wide.gif"), optimize=False)
print("OK single.gif / wide.gif")
