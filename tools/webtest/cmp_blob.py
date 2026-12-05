#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""cmp_blob.py —— 逐字节比较两个 GIFB blob（JS 端 vs Python 端）

用法: python cmp_blob.py a.bin b.bin
"""
import struct
import sys


def head(b):
    if len(b) < 24 or b[:4] != b"GIFB":
        return "不是 GIFB (len=%d magic=%r)" % (len(b), b[:4])
    ver, w, h, n, db, crc, do = struct.unpack_from("<HHHHIII", b, 4)
    return "ver=%d %dx%d 帧=%d data=%d crc=%08X dataOff=%d len=%d" % (
        ver, w, h, n, db, crc, do, len(b))


a = open(sys.argv[1], "rb").read()
b = open(sys.argv[2], "rb").read()
print("A", head(a))
print("B", head(b))
if len(a) != len(b):
    print("长度不同: %d vs %d" % (len(a), len(b)))
n = min(len(a), len(b))
bad = 0
first = -1
for i in range(n):
    if a[i] != b[i]:
        bad += 1
        if first < 0:
            first = i
print("不同字节 %d / %d" % (bad, n))
if first >= 0:
    lo = max(0, first - 8)
    print("首个差异 @%d: A=%s  B=%s" % (first, a[lo:first + 8].hex(), b[lo:first + 8].hex()))
else:
    print("完全一致 ✓")
