"""串口截图：从板子导出帧缓冲，存成 PNG。

用法：
    python tools/screenshot.py            # 截当前画面 → tools/screen.png
    python tools/screenshot.py z          # 让板子重画开机 logo 再截 → tools/bootlogo.png
    python tools/screenshot.py Z COM15    # 指定命令与端口

板子端命令（weather_clock.ino）：
    Z = 导出当前帧缓冲
    z = 先重画开机画面（Windows 98 风格）再导出

协议：先一行 "[fb] 240 240"，随后每行 240 个像素的 4 位 hex（RGB565），最后 "[fb] end"。
"""
import re
import sys, time, io
import serial
import serial.tools.list_ports as lp
from PIL import Image


def pick_port():
    for p in lp.comports():
        if (p.vid or 0) in (0x303A, 0x1A86, 0x10C4, 0x0403):
            return p.device
    raise SystemExit('没找到板子串口（VID 303A/1A86/10C4/0403）')


def main():
    # 用法：screenshot.py [Z|z] [端口] [--pre 预置命令] [--out 文件]
    argv = [a for a in sys.argv[1:]]
    pre, out, wait = '', None, 0.0
    if '--pre' in argv:
        i = argv.index('--pre'); pre = argv[i + 1]; del argv[i:i + 2]
    if '--wait' in argv:
        i = argv.index('--wait'); wait = float(argv[i + 1]); del argv[i:i + 2]
    if '--out' in argv:
        i = argv.index('--out'); out = argv[i + 1]; del argv[i:i + 2]
    cmd = (argv[0] if len(argv) > 0 else 'Z')
    port = argv[1] if len(argv) > 1 else pick_port()
    if out is None:
        out = 'tools/bootlogo.png' if cmd == 'z' else 'tools/screen.png'

    s = serial.Serial()
    s.port = port
    s.baudrate = 115200
    s.timeout = 0.2
    s.dtr = False
    s.rts = False
    s.open()
    time.sleep(0.3)
    s.reset_input_buffer()
    # ★ 先排空：上一次导出可能还在路上（115200 下一帧 dump 要 ~15 秒），
    #   直接发命令会把"上一份的尾巴"当成这一份的头，解析出 'end' 这种鬼东西。
    tq = time.time()
    while time.time() - tq < 4:
        if not s.read(65536):
            break
    s.reset_input_buffer()
    if wait:
        time.sleep(wait)          # 等开机日志走完（开串口可能触发复位）
        s.reset_input_buffer()
    if pre:
        # ★ 在同一个串口会话里先把页面/专辑切到位再 dump —— 分成两次开串口，
        #   板子会被 DTR 复位（实测），截到的就是开机画面。
        s.write(pre.encode())
        time.sleep(2.5)
        s.reset_input_buffer()
    s.write(cmd.encode())

    buf = bytearray()
    t0 = time.time()
    while time.time() - t0 < 40:
        d = s.read(65536)
        if d:
            buf.extend(d)
            if b'[fb] end' in buf:
                break
    s.close()

    txt = bytes(buf).decode('utf-8', 'replace')
    if '[fb]' not in txt:
        raise SystemExit('没收到帧缓冲数据：%r' % txt[-300:])

    # ★ 取**最后一个** "[fb] W H" 段：前面可能是上一次没吃完的尾巴
    ms = list(re.finditer(r'\[fb\]\s+(\d+)\s+(\d+)\s*\n', txt))
    if not ms:
        raise SystemExit('没收到尺寸行：%r' % txt[-200:])
    W, H = int(ms[-1].group(1)), int(ms[-1].group(2))
    lines = txt[ms[-1].end():].splitlines()
    rows = []
    for l in lines:          # lines[0] 已经是第一行像素（尺寸行在上面切掉了）
        l = l.strip()
        # ★ 播放/推流时会有日志插进来，一行可能被拼接成更长；只要前 W*4 个字符都是 hex 就收
        if len(l) >= W * 4 and all(c in '0123456789abcdefABCDEF' for c in l[:W * 4]):
            rows.append(l[:W * 4])
            if len(rows) == H:
                break
    if len(rows) != H:
        raise SystemExit('像素行不足：%d/%d' % (len(rows), H))

    img = Image.new('RGB', (W, H))
    px = img.load()
    for y, row in enumerate(rows):
        for x in range(W):
            v = int(row[x * 4:x * 4 + 4], 16)
            r = (v >> 11) & 0x1F
            g = (v >> 5) & 0x3F
            b = v & 0x1F
            px[x, y] = (r * 255 // 31, g * 255 // 63, b * 255 // 31)

    img.save(out)
    img.resize((W * 2, H * 2), Image.NEAREST).save(out.replace('.png', '_2x.png'))
    print('已保存 %s（%dx%d）' % (out, W, H))


if __name__ == '__main__':
    main()
