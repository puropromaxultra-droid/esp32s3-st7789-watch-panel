"""把网页资源 gzip 成 C 头文件。

为什么需要它
------------
这块板子「推流 + 拿大响应」会死：实测任何 ≥20KB 的连续响应，只要快速连发几次，
板子的发送通道就再也发不出东西（errno=11/EAGAIN、heap 掉到 10K、accept 也进不来）。
只改发送策略没用，**体积是根本变量** —— 首页 29KB 压到 7KB 以后就和 /status 一样轻。

浏览器天然支持 Content-Encoding: gzip，所以这里只做「构建时压缩」，运行时零成本。

输入：www.h 里的 R"HTML(...)HTML"、enc_js.h 里的 R"ENC(...)ENC"
输出：www_gz.h（两个字节数组 + 长度）
"""
import gzip
import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC_DIR = os.path.join(ROOT, "weather_clock")


def extract(path, tag):
    raw = open(path, "rb").read().decode("utf-8")
    pat = 'R"%s(' % tag
    i = raw.find(pat)
    if i < 0:
        raise SystemExit("找不到 %s 起始标记：%s" % (pat, path))
    i += len(pat)
    end = raw.find(')%s"' % tag, i)
    if end < 0:
        raise SystemExit("找不到 %s 结束标记：%s" % (tag, path))
    return raw[i:end].encode("utf-8")


def gz(data):
    # mtime=0：同样内容永远得到同样字节，方便对比 / 缓存
    buf = io.BytesIO()
    with gzip.GzipFile(fileobj=buf, mode="wb", compresslevel=9, mtime=0) as f:
        f.write(data)
    return buf.getvalue()


def arr(name, data, per=16):
    out = ["static const uint8_t %s[] PROGMEM = {" % name]
    for i in range(0, len(data), per):
        out.append("  " + ",".join("0x%02X" % b for b in data[i:i + per]) + ",")
    out.append("};")
    return "\n".join(out)


def main():
    html = extract(os.path.join(SRC_DIR, "www.h"), "HTML")
    js = extract(os.path.join(SRC_DIR, "enc_js.h"), "ENC")
    hg, jg = gz(html), gz(js)

    lines = [
        "// 自动生成，别手改。生成器：tools/mk_gz.py（_compile.py 每次编译前会跑）",
        "#pragma once",
        "#include <Arduino.h>",
        "",
        arr("WS_HTML_GZ", hg),
        "static const uint32_t WS_HTML_GZ_LEN = %d;   // 原 %d B，压掉 %.0f%%"
        % (len(hg), len(html), 100.0 * (1 - len(hg) / len(html))),
        "static const uint32_t WS_HTML_RAW_LEN = %d;" % len(html),
        "",
        arr("ENC_JS_GZ", jg),
        "static const uint32_t ENC_JS_GZ_LEN = %d;    // 原 %d B，压掉 %.0f%%"
        % (len(jg), len(js), 100.0 * (1 - len(jg) / len(js))),
        "static const uint32_t ENC_JS_RAW_LEN = %d;" % len(js),
        "",
    ]
    dst = os.path.join(SRC_DIR, "www_gz.h")
    open(dst, "w", encoding="utf-8", newline="\n").write("\n".join(lines))
    print("www.h    %6d B -> %5d B (%.0f%%)" % (len(html), len(hg), 100.0 * len(hg) / len(html)))
    print("enc_js.h %6d B -> %5d B (%.0f%%)" % (len(js), len(jg), 100.0 * len(jg) / len(js)))
    print("->", dst)


if __name__ == "__main__":
    main()
