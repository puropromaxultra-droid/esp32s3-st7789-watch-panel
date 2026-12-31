// ============================================================
// webstream.h —— 手机浏览器点播的 HTTP 服务端
//
// 为什么手写 HTTP 而不是用 WebServer/ESPAsyncWebServer：
//   这块板子空闲堆只有 ~20KB（无 PSRAM），那两个库光对象和 String
//   拼装就要吃掉十几 KB。这里全部用固定 char 缓冲，RAM 占用几十字节。
//
// 路由：
//   GET  /                    播放页（www.h，存在 flash 里）
//   GET  /start?len=&name=    开一次新的播放流（重置环形缓冲 + 预擦）
//   POST /pcm                 推 PCM 块（40kHz 单声道 16bit LE）
//   GET  /eos                 数据发完了
//   GET  /ctl?c=pause|resume|stop|vol&v=N
//   GET  /status              JSON 状态
//
// ★ 背压：/pcm 在环形缓冲满时不返回，TCP 窗口收缩 → 浏览器 fetch 挂住 →
//   发送速度自动等于播放速度。手机端不用限速，也灌不爆 40 秒缓冲。
// ============================================================
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <errno.h>
#include <lwip/sockets.h>
#include "u5flash.h"
#include "gif_store.h"
#include "spk.h"
#include "player.h"
#include "www.h"
#include "enc_js.h"
#include "www_gz.h"    // 上面两个的 gzip 版（tools/mk_gz.py 生成），发网页时用它

static WiFiServer      *wsSrv   = nullptr;
static TaskHandle_t     wsTaskH = nullptr;   // web 任务句柄（'M' 报栈水位用）
static volatile bool    wsUp    = false;
static volatile uint32_t wsBeat = 0;      // ★ 心跳：web 任务每转一圈就更新，主循环用它查死锁
static volatile uint32_t wsReq  = 0;      // 处理过的请求数
static volatile uint32_t wsByte = 0;      // 累计收到的 PCM 字节
static volatile uint32_t wsMaxBlk = 0;    // 单次 /pcm 最大块

// 读一行（不带 \r\n）。返回长度，0 = 空行/超时/断开。
static int wsLine(WiFiClient &c, char *b, int n, uint32_t toMs) {
  int i = 0;
  uint32_t t0 = millis();
  while (i < n - 1) {
    if (c.available()) {
      int ch = c.read();
      if (ch < 0) break;
      if (ch == '\n') break;
      if (ch == '\r') continue;
      b[i++] = (char)ch;
      t0 = millis();
    } else {
      if (!c.connected()) break;
      if (millis() - t0 > toMs) break;
      vTaskDelay(1);
    }
  }
  b[i] = 0;
  return i;
}

// %XX / + 就地解码（浏览器 encodeURIComponent 出来的）
static void wsDecode(char *s) {
  char *o = s;
  while (*s) {
    if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
      char h[3] = { s[1], s[2], 0 };
      *o++ = (char)strtol(h, nullptr, 16);
      s += 3;
    } else if (*s == '+') {
      *o++ = ' ';
      s++;
    } else {
      *o++ = *s++;
    }
  }
  *o = 0;
}

// 从 query 里取 key=value
static bool wsArg(const char *q, const char *k, char *out, int n) {
  char pat[20];
  snprintf(pat, sizeof(pat), "%s=", k);
  const char *p = strstr(q, pat);
  if (!p) return false;
  p += strlen(pat);
  int i = 0;
  while (*p && *p != '&' && i < n - 1) out[i++] = *p++;
  out[i] = 0;
  return true;
}

// ------------------------------------------------------------
// ★★ 现场取证：卡死时没法开串口（一开就复位，现场没了）。
// 所以把最近几十条请求写进 RTC 内存 —— 软件/USB 复位不清这块地方，
// 下次开机由 wsLogInit() 打出来，就能看到「卡在哪一条请求上」。
RTC_NOINIT_ATTR static char     wsLog[1600];
RTC_NOINIT_ATTR static uint16_t wsLogN;
RTC_NOINIT_ATTR static uint32_t wsLogMagic;

static void wsLogAdd(const char *fmt, ...) {
  if (wsLogMagic != 0x5A5A1234) return;          // 还没初始化（正常开机后就有）
  if (wsLogN > sizeof(wsLog) - 96) return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(wsLog + wsLogN, sizeof(wsLog) - wsLogN, fmt, ap);
  va_end(ap);
  if (n > 0) wsLogN = (uint16_t)(wsLogN + n);
}

static void wsLogInit() {
  if (wsLogMagic == 0x5A5A1234 && wsLogN && wsLogN < sizeof(wsLog)) {
    wsLog[wsLogN] = 0;
    Serial.printf("[ws-log] 上次运行的最后 %u 条：%s\n", (unsigned)wsLogN, wsLog);
  }
  wsLogMagic = 0x5A5A1234;
  wsLogN     = 0;
  wsLog[0]   = 0;
}

// 连着几次发不出去 = 协议栈已经废了（正常被客户端取消只会失败一次，随后就成功）
static volatile uint8_t  wsBad     = 0;
static volatile uint32_t wsBadT    = 0;      // 最近一次「发不出去」的时刻，久了自动清账
static volatile uint32_t wsStalls  = 0;      // 累计 stall 次数（只用于日志，不驱动重启）
static volatile uint32_t wsBadReq  = 0;      // 卡住那一刻的请求计数（用它看之后还有没有人进得来）
static volatile uint32_t wsAccOk   = 0;      // accept 成功次数
static volatile uint32_t wsAccNo   = 0;      // accept 返回空次数（判断是不是握手都进不来）
// ★ 最近一次有人来访问的时刻。modem sleep 下每个请求都要等 AP 的 DTIM 窗口
//   才被下发，实测**每个请求固定多付 175~185ms**（158 字节的 favicon 也一样）。
//   网页一打开就是四五个请求，手机上就是 1 秒多的白屏。所以「有人在用」时
//   把 sleep 关掉，静默 120 秒再放开省电。见 weather_clock.ino 的 loop。
static volatile uint32_t wsActT     = 0;

// ------------------------------------------------------------
// ★★ 发字节：绝不能再用 c.write() 发大块
//
// Arduino 的 NetworkClient::write() 内部是「select 1 秒 + 重试 10 次」，
// 也就是说**一次 write 最坏能卡 10 秒**。它的触发条件很日常：
// 手机正往 /pcm 灌 64KB（占满 lwIP 的 pbuf），同时另一条连接要发 28KB 首页
// → send 拿不到 pbuf → 每个 1460 字节的块各卡 10 秒 ×20 块。
// 结果是：首页只发出了响应头，身体永远不来；accept 循环被卡在里面，
// 后面所有连接（包括推流自己）全部连不上 —— 屏上还在走时间，网页却死了。
// 这就是「放着音乐，网站打不开了」的真因。
//
// 改法：自己 send(MSG_DONTWAIT)，有空间才发，没空间就让出 CPU（让 lwIP
// 收数据、发 ACK、回收 pbuf），并且给一个总时限；到点就截断返回，
// 让上层关连接。宁可这一次少发几 KB，也绝不把整个服务卡死。
static size_t wsSend(WiFiClient &c, const uint8_t *p, size_t n, uint32_t stallMs = 2500) {
  int fd = c.fd();
  if (fd < 0 || !n) return 0;
  size_t off = 0;
  uint32_t t0 = millis();
  bool stall = false;
  while (off < n) {
    // ★★ 一次最多塞 4KB，塞完让 1ms。
    //   这不是为了「礼貌」，是硬需求：send 的入参有多大，lwIP 就会往发送队列里
    //   拷多少（每 1460 一个 pbuf，pbuf 池是**静态的 16 个**）。一次要 29KB，
    //   池子当场见底 → tcp_write 返回 ERR_MEM → send 返回 EAGAIN，
    //   而池子要等对端 ACK 才回收 —— 我们又在死等，于是永远 EAGAIN。
    //   实测卡死那一刻 heap=10K、errno=11、soerr=0，就是这个形状。
    size_t chunk = n - off;
    if (chunk > 2048) chunk = 2048;
    int w = (int)::send(fd, p + off, chunk, MSG_DONTWAIT);
    if (w > 0) {
      off += (size_t)w;
      t0 = millis();
      wsBad = 0;
      if (chunk == 2048) vTaskDelay(1);        // 分片之间让出，让 pbuf 回收
      else if ((off & 0x1FFF) < (size_t)w) vTaskDelay(1);
      continue;
    }
    if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;   // 真断了
    if (!c.connected()) break;                                     // 客户端自己关了，不算故障
    if (millis() - t0 > stallMs) {
      stall = true;
      wsBadT  = millis();
      wsBadReq = wsReq;
      wsStalls++;
      int soerr = 0; socklen_t sl = sizeof(soerr);
      ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
      wsLogAdd("!S%u/%u(e%d) ", (unsigned)off, (unsigned)n, errno);
      Serial.printf("[ws] send 卡住 off=%u/%u errno=%d soerr=%d fd=%d heap=%u stream=%d\n",
                    (unsigned)off, (unsigned)n, errno, soerr, fd,
                    (unsigned)(ESP.getFreeHeap() / 1024), (int)mus.stream);
      break;
    }
    wsBeat = millis();
    vTaskDelay(1);                                                // ★ 这一让很关键
  }
  // stall 只作为「可能有麻烦」的线索累计，不再单独驱动重启：
  // 实测客户端慢一点、手机切后台都会 stall，按次重启会变成周期性重启。
  if (stall) { if (wsBad < 200) wsBad++; } else if (off == n) { wsBad = 0; }
  return off;
}

static void wsHead(WiFiClient &c, const char *ct, int len) {
  char h[192];
  int n = snprintf(h, sizeof(h),
                   "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
                   "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n"
                   "Connection: close\r\n\r\n", ct, len);
  wsSend(c, (const uint8_t *)h, (size_t)n);
}

// gzip 版响应头。浏览器看到 Content-Encoding: gzip 会自己解压。
static void wsHeadGz(WiFiClient &c, const char *ct, int len) {
  char h[224];
  int n = snprintf(h, sizeof(h),
                   "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
                   "Content-Encoding: gzip\r\n"
                   "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n"
                   "Connection: close\r\n\r\n", ct, len);
  wsSend(c, (const uint8_t *)h, (size_t)n);
}

static void wsText(WiFiClient &c, const char *s) {
  int n = (int)strlen(s);
  wsHead(c, "text/plain; charset=utf-8", n);
  wsSend(c, (const uint8_t *)s, (size_t)n);
}

// ---------------- /pcm：核心 ----------
static void wsPcm(WiFiClient &c, long clen) {
  static uint8_t buf[1024];
  long got     = 0;      // 从 socket 收到的字节
  long written = 0;      // 真正落进环形区的字节。响应里回给前端，中断后能精确续传
  uint32_t idle = millis();
  uint32_t t0   = millis();
  wsMaxBlk = 0;
  uint32_t sinceYield = 0;
  wsLogAdd("pcm%ld ", clen);
  while (got < clen) {
    int n = c.read(buf, sizeof(buf));
    if (n <= 0) {
      if (!c.connected() || millis() - idle > 6000) break;
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    idle = millis();
    got += n;
    wsByte += (uint32_t)n;
    if ((uint32_t)n > wsMaxBlk) wsMaxBlk = (uint32_t)n;

    bool   giveUp = false;
    size_t o = 0;
    while (o < (size_t)n) {
      size_t w = rnWrite(buf + o, (size_t)n - o);
      if (w) { o += w; written += (long)w; continue; }
      // 缓冲满 / 这块还没擦：擦除由 rnEraseTask 负责（它挑"刚 refill 完"的时机擦），
      // 这里只要等水位推进。★ 千万别在这里自己调 rnEraseOne —— 那条 120ms 的擦除
      // 会占住 u5Mtx，把播放的 readRaw 挡住，正是之前卡顿的根源。
      vTaskDelay(pdMS_TO_TICKS(2));
      // ★ 原来这里只会硬等 12 秒。三个毛病：
      //   ① 暂停时缓冲没人读走，等多久都写不进去，纯浪费；
      //   ② 停止 / 播完之后还在往里写，等于往垃圾区灌数据；
      //   ③ 等满 12 秒退出去时 body 还剩一大截没读，那些字节会被下一条请求
      //      当成请求行去解析 → 整条链路错乱，手机端看到的就是「推送中断」。
      if (!mus.stream)                         { giveUp = true; break; }
      if (mus.paused && millis() - idle > 700) { giveUp = true; break; }
      if (millis() - idle > 6000)              { got = clen; break; }   // 卡死保护
    }
    if (giveUp) break;
    // ★ 每写 8KB 让一次 CPU：本任务优先级 2、高于音频的 DMA 喂数节奏，
    //   不让一下的话一次 32KB 推流会连续占 40~50ms，DMA（30.7ms）就排空了。
    sinceYield += (uint32_t)n;
    if (sinceYield >= 8192) { sinceYield = 0; vTaskDelay(1); }
  }
  // ★★ 没读满就退出（暂停 / 停止 / 卡死 / 断线）：先把剩余 body 读掉丢掉。
  //    不丢的话这些字节会在 socket 里排队，被下一条请求当成请求行解析 →
  //    `POST /pcm HTTP/1.1` 变成 `HTTP/1.1` 之类，一路 404 到浏览器判定断流。
  //    这比直接断更坑：手机端每块都可能撞上，表现就是「老是推送中断」。
  if (got < clen) {
    uint32_t d0 = millis();
    while (got < clen && millis() - d0 < 1500UL && c.connected()) {
      int n = c.read(buf, sizeof(buf));
      if (n <= 0) { vTaskDelay(1); continue; }
      got += n;
    }
  }
  // ★ 响应里带上「真正写进去了多少字节」。前端拿它推进偏移：
  //   中途暂停 / 卡住时只丢掉没写成的尾巴，不会整块 64KB（2 秒）凭空消失。
  {
    char okb[24];
    snprintf(okb, sizeof(okb), "OK %ld", written);
    wsText(c, okb);
  }
  // 每 64 块打一次（≈10 秒一次）：频繁 printf 在 115200 下会偷帧，
  // 而这里又是每 0.2 秒就进来一次。
  static uint16_t cnt = 0;
  if (++cnt >= 64) {
    cnt = 0;
    Serial.printf("[ws] pcm %ld B %lums  avail=%luKB  under=%lu\n",
                  (long)got, (unsigned long)(millis() - t0),
                  (unsigned long)(rnAvail() / 1024), (unsigned long)rnUnder);
  }
}

static void wsStatus(WiFiClient &c) {
  char j[256];
  int n = snprintf(j, sizeof(j),
    "{\"stream\":%d,\"paused\":%d,\"eos\":%d,\"sr\":%lu,"
    "\"avail\":%lu,\"rd\":%lu,\"wr\":%lu,\"total\":%lu,\"vol\":%u,\"under\":%lu}",
    (int)mus.stream, (int)mus.paused, (int)mus.eos,
    (unsigned long)mus.sr,
    (unsigned long)rnAvail(), (unsigned long)mus.rd, (unsigned long)mus.wr,
    (unsigned long)mus.total, (unsigned)spkVol, (unsigned long)rnUnder);
  wsHead(c, "application/json", n);
  wsSend(c, (const uint8_t *)j, (size_t)n);
}

// ============================================================
// 手机网页上传（相册）：GIF / 照片 → 手机端转码 → 这里擦 + 写 + 记索引
//
// 为什么解码放在手机：这块模组没有 PSRAM，内部 512KB 里 40KB 帧缓冲已经
// 把余量吃掉了，塞不下一个 GIF 解码器；而手机 CPU 闲着也是闲着。
// 板子在这条链路上只当一个「WiFi U 盘」，一个像素都不用理解。
//
// 协议（每一步都是一个短请求，好做进度条，也方便单步排错）：
//   GET  /upslot?len=N            → "OK <addr> <剩余字节> <帧缓冲大小>"
//   GET  /upbegin?addr=&len=      → 擦除整段 → "OK"（1MB 约 2.4s）
//   POST /updata?addr=&off=       → 写这一块（body 原始字节）→ "OK <已写到的偏移>"
//   GET  /upend?addr=&len=&crc=   → 校验 CRC + 读回魔数 → "OK" / "EBAD ..."
//   GET  /upadd?addr=&name=       → 把这条记进索引（名字 ASCII ≤8 字）→ "OK <条数> ..."
//   GET  /album                   → 索引 JSON
//   GET  /del?i=N                 → 删一条（只改索引，数据留着等覆盖）
// ============================================================

static uint8_t  upBuf[2048];            // ★ 必须 static：web 任务栈只有 6KB
static uint32_t upAddr = 0, upLen = 0, upCrc = 0;
static bool     upOpen = false;

// 下一条内容放哪：64KB 对齐 + 绕开音乐环形区（2~6MB）。
// ★ 必须和 tools/album.py 的 place() 完全一致，否则手机传的和电脑传的会互相压。
static uint32_t albPlace(uint32_t size) {
  uint32_t a = (albumEnd > ALB_DATA_MIN) ? albumEnd : ALB_DATA_MIN;
  a = (a + 0xFFFFUL) & ~0xFFFFUL;
  if (a < ALB_RING_MAX && a + size > ALB_RING_MIN) a = ALB_RING_MAX;
  return a;
}

// 第 i 条「原地重写」最多能占多少字节：从它自己往上数，到下一条数据（或内容区顶 /
// 音乐环形区下沿）为止。条目都是 64KB 对齐且互不重叠，所以这个值必然是 64KB 的整数倍。
// ★ 手机上改方向/缩放时先问这个：装得下就原地覆盖（不留垃圾），装不下才另找地方。
static uint32_t albRoom(uint8_t i) {
  if (i >= albumN) return 0;
  uint32_t off = album[i].off, lim = ALB_DATA_MAX;
  for (uint8_t k = 0; k < albumN; k++) {
    if (k == i) continue;
    uint32_t o = album[k].off;
    if (o > off && o < lim) lim = o;
  }
  if (off < ALB_RING_MIN && lim > ALB_RING_MIN) lim = ALB_RING_MIN;
  return (lim > off) ? (lim - off) : 0;
}

// 内容区还剩多少可用（累计，已扣掉音乐环形区）
static uint32_t albFreeBytes() {
  uint32_t base = (albumEnd > ALB_DATA_MIN) ? albumEnd : ALB_DATA_MIN;
  if (base < ALB_RING_MIN) return (ALB_RING_MIN - base) + (ALB_DATA_MAX - ALB_RING_MAX);
  return (base < ALB_DATA_MAX) ? (ALB_DATA_MAX - base) : 0;
}

static void wsUpSlot(WiFiClient &c, const char *q) {
  char v[24]; uint32_t len = 0, repl = 0;
  if (wsArg(q, "len", v, sizeof(v))) len = (uint32_t)strtoul(v, nullptr, 10);
  // repl=1：这是「改方向/缩放」要用的地方，条目数不变，别被 ALB_MAX 拦住
  if (wsArg(q, "repl", v, sizeof(v))) repl = (uint32_t)strtoul(v, nullptr, 10);
  if (!u5ok)                       { wsText(c, "ERR noflash"); return; }
  if (!repl && albumN >= ALB_MAX)  { wsText(c, "ERR full");    return; }
  if (!len)                        { wsText(c, "ERR len");     return; }
  uint32_t a = albPlace(len);
  if (a + len > ALB_DATA_MAX) { wsText(c, "ERR space"); return; }
  char o[64];
  snprintf(o, sizeof(o), "OK %08lX %lu %lu",
           (unsigned long)a, (unsigned long)(ALB_DATA_MAX - a - len),
           (unsigned long)gif.bufCap);
  Serial.printf("[up] 分配 @0x%06lX %luKB，内容区还剩 %luKB，帧缓冲 %luB\n",
                (unsigned long)a, (unsigned long)(len / 1024),
                (unsigned long)((ALB_DATA_MAX - a - len) / 1024),
                (unsigned long)gif.bufCap);
  wsText(c, o);
}

// 擦除单独一个请求：1MB 要擦 16 个 64KB 块（约 2.4s），
// 夹在 POST 中间会让手机在那两秒里白发数据、TCP 反复重传。
static void wsUpBegin(WiFiClient &c, const char *q) {
  char v[24];
  uint32_t addr = 0, len = 0;
  if (wsArg(q, "addr", v, sizeof(v))) addr = (uint32_t)strtoul(v, nullptr, 16);
  if (wsArg(q, "len",  v, sizeof(v))) len  = (uint32_t)strtoul(v, nullptr, 10);
  if (!len || !addr || addr + len > ALB_DATA_MAX) { wsText(c, "ERR arg"); return; }
  upAddr = addr; upLen = len; upCrc = 0; upOpen = true;
  uint32_t t0 = millis();
  {
    U5HzGuard hz(U5_HZ_WRITE);
    u5eraseRange(addr, len, false);
  }
  Serial.printf("[up] 擦 @0x%06lX %luKB %lums\n",
                (unsigned long)addr, (unsigned long)(len / 1024),
                (unsigned long)(millis() - t0));
  wsText(c, "OK");
}

static void wsUpData(WiFiClient &c, const char *q, long clen) {
  char v[24];
  uint32_t addr = 0, off = 0;
  if (wsArg(q, "addr", v, sizeof(v))) addr = (uint32_t)strtoul(v, nullptr, 16);
  if (wsArg(q, "off",  v, sizeof(v))) off  = (uint32_t)strtoul(v, nullptr, 10);

  bool bad = (!upOpen || addr != upAddr || clen <= 0 || off + (uint32_t)clen > upLen);
  if (bad) {
    // 状态不对也要把 body 吃掉，否则客户端会看到连接被 RST
    long left = clen;
    while (left > 0) {
      int n = c.read(upBuf, left > (long)sizeof(upBuf) ? (long)sizeof(upBuf) : (int)left);
      if (n <= 0) break;
      left -= n;
    }
    wsText(c, "ERR state");
    return;
  }

  long got = 0;
  uint32_t idle = millis();
  {
    U5HzGuard hz(U5_HZ_WRITE);
    while (got < clen) {
      int n = c.read(upBuf, sizeof(upBuf));
      if (n <= 0) {
        if (!c.connected() || millis() - idle > 8000) break;
        vTaskDelay(pdMS_TO_TICKS(2));
        continue;
      }
      idle = millis();
      u5write(addr + off + (uint32_t)got, upBuf, (size_t)n);
      upCrc = u5crc(upCrc, upBuf, (size_t)n);
      got += n;
      // 每块让一次 CPU：2KB 一次页编程约 4ms，不让的话会把音频喂数和推屏挤掉
      vTaskDelay(1);
    }
  }
  if (got != clen) { wsText(c, "ERR short"); return; }
  char o[40];
  snprintf(o, sizeof(o), "OK %lu", (unsigned long)(off + (uint32_t)clen));
  wsText(c, o);
}

static void wsUpEnd(WiFiClient &c, const char *q) {
  char v[24];
  uint32_t want = 0;
  if (wsArg(q, "crc", v, sizeof(v))) want = (uint32_t)strtoul(v, nullptr, 16);
  if (!upOpen) { wsText(c, "ERR state"); return; }
  upOpen = false;
  if (want && want != upCrc) {
    char o[64];
    snprintf(o, sizeof(o), "EBAD crc %08lX != %08lX",
             (unsigned long)upCrc, (unsigned long)want);
    Serial.printf("[up] CRC 不符：算出来 %08lX，手机说 %08lX\n",
                  (unsigned long)upCrc, (unsigned long)want);
    wsText(c, o);
    return;
  }
  uint8_t h[4];
  u5readRaw(upAddr, h, 4);
  if (h[0] != 'G' || h[1] != 'I' || h[2] != 'F' || h[3] != 'B') {
    wsText(c, "ERR magic");
    return;
  }
  Serial.printf("[up] 写完 @0x%06lX %luKB crc %08lX ✓\n",
                (unsigned long)upAddr, (unsigned long)(upLen / 1024),
                (unsigned long)upCrc);
  wsText(c, "OK");
}

static void wsUpAdd(WiFiClient &c, const char *q) {
  char v[64];
  uint32_t addr = 0;
  if (wsArg(q, "addr", v, sizeof(v))) addr = (uint32_t)strtoul(v, nullptr, 16);
  if (!addr)             { wsText(c, "ERR addr"); return; }
  if (albumN >= ALB_MAX) { wsText(c, "ERR full"); return; }
  AlbumEntry e;
  if (!albFromBlob(addr, e)) { wsText(c, "ERR blob"); return; }

  e.name[0] = 0;
  if (wsArg(q, "name", v, sizeof(v))) {
    wsDecode(v);
    uint8_t k = 0;
    for (uint8_t i = 0; v[i] && k < ALB_NAME; i++)
      if (v[i] > 0x20 && v[i] < 0x7F) e.name[k++] = v[i];
    e.name[k] = 0;
  }
  if (!e.name[0]) snprintf(e.name, sizeof(e.name), "img%u", (unsigned)(albumN + 1));

  album[albumN++] = e;
  albumEnd = albAlign64k(e.off + e.bytes);
  bool ok = albumSave();
  albDirty = true;                      // 交给主循环重载，别在 HTTP 任务里动播放状态

  char o[64];
  snprintf(o, sizeof(o), "%s %u %u %lu", ok ? "OK" : "EIDX", (unsigned)albumN,
           (unsigned)e.frames, (unsigned long)e.bytes);
  Serial.printf("[up] 记入索引 #%u %s %u 帧 %luKB\n", (unsigned)(albumN - 1),
                e.name, (unsigned)e.frames, (unsigned long)(e.bytes / 1024));
  wsText(c, o);
}

static void wsAlbumJson(WiFiClient &c) {
  static char j[1600];
  int n = 0;
  n += snprintf(j + n, sizeof(j) - n,
                "{\"ok\":%d,\"n\":%u,\"end\":%lu,\"cap\":%lu,\"max\":%u,"
                "\"free\":%lu,\"heap\":%u,\"items\":[",
                (int)u5ok, (unsigned)albumN, (unsigned long)albumEnd,
                (unsigned long)gif.bufCap, (unsigned)ALB_MAX,
                (unsigned long)albFreeBytes(), (unsigned)ESP.getFreeHeap());
  for (uint8_t i = 0; i < albumN && n < (int)sizeof(j) - 96; i++) {
    const AlbumEntry &e = album[i];
    char nm[ALB_NAME * 2 + 4]; int m = 0;
    for (uint8_t k = 0; k < ALB_NAME && e.name[k]; k++) {
      if (e.name[k] == '"' || e.name[k] == '\\') nm[m++] = '\\';
      nm[m++] = e.name[k];
    }
    nm[m] = 0;
    n += snprintf(j + n, sizeof(j) - n,
                  "%s{\"i\":%u,\"k\":%u,\"f\":%u,\"b\":%lu,\"o\":%lu,"
                  "\"w\":%u,\"r\":%lu,\"nm\":\"%s\"}",
                  i ? "," : "", (unsigned)i, (unsigned)e.kind, (unsigned)e.frames,
                  (unsigned long)e.bytes, (unsigned long)e.off,
                  (unsigned)e.w, (unsigned long)albRoom(i), nm);
  }
  n += snprintf(j + n, sizeof(j) - n, "]}");
  wsHead(c, "application/json", n);
  wsSend(c, (const uint8_t *)j, (size_t)n);
}

static void wsUpDel(WiFiClient &c, const char *q) {
  char v[16]; int i = -1;
  if (wsArg(q, "i", v, sizeof(v))) i = atoi(v);
  if (i < 0 || i >= (int)albumN) { wsText(c, "ERR idx"); return; }
  for (uint8_t k = (uint8_t)i; k + 1 < albumN; k++) album[k] = album[k + 1];
  albumN--;
  albumEnd = 0;
  for (uint8_t k = 0; k < albumN; k++) {
    uint32_t e2 = albAlign64k(album[k].off + album[k].bytes);
    if (e2 > albumEnd) albumEnd = e2;
  }
  bool ok = albumSave();
  albDirty = true;
  char o[32];
  snprintf(o, sizeof(o), "%s %u", ok ? "OK" : "EIDX", (unsigned)albumN);
  Serial.printf("[up] 删除第 %d 条，剩 %u 条\n", i, (unsigned)albumN);
  wsText(c, o);
}

// 把第 i 条的 blob 原样吐给手机（改方向/缩放要在手机端解码）。
// 115KB 一条，2MB 的 WiFi 链路不到 1 秒；分块读避免一次要一大块连续 RAM。
static void wsAlGet(WiFiClient &c, const char *q) {
  char v[16]; int i = -1;
  if (wsArg(q, "i", v, sizeof(v))) i = atoi(v);
  if (i < 0 || i >= (int)albumN) { wsText(c, "ERR idx"); return; }
  const AlbumEntry &e = album[i];
  if (!e.bytes || e.off + e.bytes > ALB_DATA_MAX) { wsText(c, "ERR size"); return; }
  wsHead(c, "application/octet-stream", (int)e.bytes);
  uint32_t done = 0;
  while (done < e.bytes) {
    uint32_t n = e.bytes - done;
    if (n > sizeof(upBuf)) n = sizeof(upBuf);
    u5readRaw(e.off + done, upBuf, n);
    if (wsSend(c, upBuf, (size_t)n, 6000) != n) break;   // 卡住 6 秒就放弃，别把服务端锁死
    done += n;
    vTaskDelay(1);
  }
}

// 调顺序：只交换索引里的两行，数据一个字节都不动（所以瞬间完成）
static void wsAlMv(WiFiClient &c, const char *q) {
  char v[16]; int i = -1, d = 1;
  if (wsArg(q, "i", v, sizeof(v))) i = atoi(v);
  if (wsArg(q, "d", v, sizeof(v))) d = atoi(v);
  int j = i + (d < 0 ? -1 : 1);
  if (i < 0 || i >= (int)albumN || j < 0 || j >= (int)albumN) { wsText(c, "ERR idx"); return; }
  AlbumEntry t = album[i]; album[i] = album[j]; album[j] = t;
  bool ok = albumSave();
  albDirty = true;
  char o[32];
  snprintf(o, sizeof(o), "%s %u", ok ? "OK" : "EIDX", (unsigned)albumN);
  Serial.printf("[up] 第 %d 条%s → 第 %d 条\n", i + 1, d < 0 ? "上移" : "下移", j + 1);
  wsText(c, o);
}

// 用刚写好的 blob 替换第 i 条（顺序不变，名字沿用）。
// ★ 为什么要有它：改方向/缩放产出的是「同一个内容的另一个版本」，
//   走 /upadd 会多出一条，用户还得自己删旧的。
static void wsAlRepl(WiFiClient &c, const char *q) {
  char v[64]; int i = -1; uint32_t addr = 0;
  if (wsArg(q, "i", v, sizeof(v))) i = atoi(v);
  if (wsArg(q, "addr", v, sizeof(v))) addr = (uint32_t)strtoul(v, nullptr, 16);
  if (i < 0 || i >= (int)albumN) { wsText(c, "ERR idx");  return; }
  if (!addr)                     { wsText(c, "ERR addr"); return; }
  AlbumEntry e;
  if (!albFromBlob(addr, e)) { wsText(c, "ERR blob"); return; }
  memcpy(e.name, album[i].name, sizeof(e.name));     // 名字沿用，别被改成 imgN
  album[i] = e;

  albumEnd = 0;
  for (uint8_t k = 0; k < albumN; k++) {
    uint32_t e2 = albAlign64k(album[k].off + album[k].bytes);
    if (e2 > albumEnd) albumEnd = e2;
  }
  bool ok = albumSave();
  albDirty = true;

  char o[40];
  snprintf(o, sizeof(o), "%s %lu", ok ? "OK" : "EIDX", (unsigned long)(e.bytes / 1024));
  Serial.printf("[up] 替换第 %d 条 @0x%06lX %u 帧 %luKB\n",
                i + 1, (unsigned long)addr, (unsigned)e.frames,
                (unsigned long)(e.bytes / 1024));
  wsText(c, o);
}

// ---------------- 总入口 ----------------
static void wsHandle(WiFiClient &c) {
  char line[200];
  if (wsLine(c, line, sizeof(line), 2500) <= 0) return;

  char method[8] = {0}, path[128] = {0};
  if (sscanf(line, "%7s %127s", method, path) != 2) return;

  long clen = 0;
  int guard = 0;
  while (wsLine(c, line, sizeof(line), 1500) > 0 && guard++ < 40) {
    if (!strncasecmp(line, "Content-Length:", 15)) clen = atol(line + 15);
  }

  char *q = strchr(path, '?');
  if (q) *q++ = 0; else q = path + strlen(path);
  wsReq = wsReq + 1;
  if (strcmp(path, "/probe")) wsLogAdd("%u%s ", (unsigned)wsReq, path);   // 自检不算现场

  // ---- 首页 ----
  // ★ 必须发 gzip 版。明文 29KB 在「边推流边连发几次」时会把发送通道彻底打死
  //   （实测 errno=11、heap 掉到 10K、之后 accept 一条都进不来，只能重启）。
  //   压到 12KB 后就是个普通小响应，跟 /status 一样稳。
  if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
    wsHeadGz(c, "text/html; charset=utf-8", (int)WS_HTML_GZ_LEN);
    wsSend(c, (const uint8_t *)WS_HTML_GZ, WS_HTML_GZ_LEN, 6000);
    return;
  }

  // ---- 开始新流 ----
  if (!strcmp(method, "GET") && !strcmp(path, "/start")) {
    char v[96];
    uint32_t len = 0;
    if (wsArg(q, "len", v, sizeof(v))) len = (uint32_t)strtoul(v, nullptr, 10);
    char name[44] = "TRACK";
    if (wsArg(q, "name", v, sizeof(v))) { wsDecode(v); snprintf(name, sizeof(name), "%s", v); }
    wsByte = 0;
    if (rnStart(name, "", len)) {
      // ★★ 放音乐 = 把 40KB 的 GIF 帧缓冲还给堆。
      //   取证（2026-11-28 23:0x，卡死瞬间的心跳）：
      //     [ws] send 卡住 off=7180/12044 errno=11 soerr=0 heap=5K maxblk=0
      //   推流一起，堆就只剩 5~10K、最大连续块 3K，手机要的 12KB 首页根本发不出去；
      //   发不出去之后板子连新连接都进不来 —— 这就是「放着音乐网页打不开、必须拔电」。
      //   帧缓冲本来只在 GIF 页用，放音乐时把它还掉，堆立刻回到 50K 上下。
      //   代价：这期间 GIF 页不显示（屏会自动切到音乐页），停流后自动拿回来。
      // ★★ 只置标志，真正的 gifFree 由主循环做。
      //   直接在这里 free 会崩：gifTick 跑在 core1，正在用它解帧，
      //   实测 Guru Meditation Core 1 LoadProhibited（backtrace 落在 loop()->gifTick），
      //   也就是「每放一次音乐就重启一次」。详见 gif_store.h 里 gifWantFree 的注释。
      if (gif.buf && ESP.getFreeHeap() < 40000) gifWantFree = true;
      wsText(c, "OK");
    } else {
      wsText(c, "ERR");
    }
    return;
  }

  // ---- 推数据 ----
  if (!strcmp(method, "POST") && !strcmp(path, "/pcm")) {
    wsPcm(c, clen);
    return;
  }

  if (!strcmp(method, "GET") && !strcmp(path, "/eos")) {
    mus.eos = true;
    wsText(c, "OK");
    return;
  }

  // ---- 控制 ----
  if (!strcmp(method, "GET") && !strcmp(path, "/ctl")) {
    char v[24];
    if (wsArg(q, "c", v, sizeof(v))) {
      if (!strcmp(v, "pause"))       mus.paused = true;
      else if (!strcmp(v, "resume")) mus.paused = false;
      else if (!strcmp(v, "stop"))   rnStop();
      else if (!strcmp(v, "vol")) {
        if (wsArg(q, "v", v, sizeof(v))) {
          int x = atoi(v);
          if (x < 0) x = 0;
          if (x > 100) x = 100;
          spkVol = (uint8_t)x;
          spkMute = false;
        }
      }
    }
    wsText(c, "OK");
    return;
  }

  if (!strcmp(method, "GET") && !strcmp(path, "/status")) {
    wsStatus(c);
    return;
  }

  // ---- 手机端转码脚本（enc_js.h，明文 25KB → gzip 9KB） ----
  if (!strcmp(method, "GET") && (!strcmp(path, "/enc.js") || !strcmp(path, "/a.js"))) {
    wsHeadGz(c, "application/javascript; charset=utf-8", (int)ENC_JS_GZ_LEN);
    wsSend(c, (const uint8_t *)ENC_JS_GZ, ENC_JS_GZ_LEN, 6000);
    return;
  }

  // ---- 相册（手机上传） ----
  if (!strcmp(method, "GET")  && !strcmp(path, "/upslot"))  { wsUpSlot(c, q);      return; }
  if (!strcmp(method, "GET")  && !strcmp(path, "/upbegin")) { wsUpBegin(c, q);     return; }
  if (!strcmp(method, "POST") && !strcmp(path, "/updata"))  { wsUpData(c, q, clen); return; }
  if (!strcmp(method, "GET")  && !strcmp(path, "/upend"))   { wsUpEnd(c, q);       return; }
  if (!strcmp(method, "GET")  && !strcmp(path, "/upadd"))   { wsUpAdd(c, q);       return; }
  if (!strcmp(method, "GET")  && !strcmp(path, "/album"))   { wsAlbumJson(c);      return; }
  if (!strcmp(method, "GET")  && !strcmp(path, "/del"))     { wsUpDel(c, q);       return; }
  if (!strcmp(method, "GET")  && !strcmp(path, "/alget"))   { wsAlGet(c, q);       return; }
  if (!strcmp(method, "GET")  && !strcmp(path, "/almv"))    { wsAlMv(c, q);        return; }
  if (!strcmp(method, "GET")  && !strcmp(path, "/alrepl"))  { wsAlRepl(c, q);      return; }

  // ---- 诊断：GET /bigtest?n=4096 返回 n 字节垃圾 ----
  // 用来量「推流时多大的响应会卡死」（这块板子的安全线就在 4~8KB 之间，
  // 手机页面必须挤进这条线以内）。平时不用它，留着下次换页面时复测。
  if (!strcmp(method, "GET") && !strcmp(path, "/bigtest")) {
    char v[24];
    int n = 4096;
    if (wsArg(q, "n", v, sizeof(v))) n = atoi(v);
    if (n < 0) n = 0;
    if (n > (1 << 20)) n = 1 << 20;
    static uint8_t bt[2048];
    memset(bt, 'x', sizeof(bt));
    wsHead(c, "application/octet-stream", n);
    int left = n;
    while (left > 0) {
      int k = left > (int)sizeof(bt) ? (int)sizeof(bt) : left;
      if (wsSend(c, bt, (size_t)k, 3000) != (size_t)k) break;
      left -= k;
    }
    return;
  }

  // ---- 404 ----
  wsText(c, "404");
}

// ★★ 这里原来的「连自己 80 端口自检」已经彻底删掉（2026-11-28 晚）。
//   实测证据：串口日志里出现「完全没有任何请求、只是自检 3 次失败 → 重启」，
//   每 60 秒一次，就是用户看到的现象。ESP32-S3 上 connect 自己会在
//   SYN 排队 / 省电 / 信道忙的时候假失败，用它判生死必然误杀。
//   现在的判据只有两条，都不会因为「客户端慢」而误判：
//     ① wsBeat 超过 45 秒不动 → web 任务自己卡死在某个 handler 里
//     ② wsBad 连续 12 次「等满时限一个字节都发不出去」，且最后一次在 90 秒内
//        → 12 条不同连接全部零进度，这才是协议栈真死了
static void wsTask(void *) {
  for (;;) {
    wsBeat = millis();
    if (!wsSrv || !wsUp) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
    WiFiClient c = wsSrv->accept();
    if (!c) { wsAccNo++; vTaskDelay(pdMS_TO_TICKS(12)); continue; }
    wsAccOk++;
    wsActT = millis();            // ★ 记一笔「刚有人访问」，让 loop 关掉 modem sleep

    c.setTimeout(2);
    c.setNoDelay(true);
    wsHandle(c);
    // ★★ 必须等客户端先关，代价是几条连接的事，收益是整个服务不再死。
    //   我们主动 close 会发 FIN → PCB 停在 FIN_WAIT_1/2 等对端 ACK，这段时间
    //   PCB 不回收（MEMP_NUM_TCP_PCB 只有 16 个）。页面一次连发 4~6 个请求
    //   （首页 + enc.js + album + status）就把池子打光：之后 accept 一条都拿不到，
    //   ping 还通、TCP 全哑 —— 这就是「网站打不开、必须拔电」的真身。
    //   让对端先 FIN（我们已经发了 Connection: close，正常客户端收到就关），
    //   板子走被动关闭，PCB 立即回收。
    {
      uint32_t t = millis();
      while (millis() - t < 150UL && c.connected()) {
        if (c.available()) { uint8_t junk[64]; c.read(junk, sizeof(junk)); continue; }
        vTaskDelay(1);
      }
    }
    c.stop();
  }
}

// 启动 / 重启 HTTP 服务。WiFi 关掉再打开时 wsSrv 还在，只要重新 listen 即可。
static bool wsBegin() {
  if (wsUp) return true;
  if (!wsSrv) {
    wsLogInit();                       // 先把上次卡死前留下的现场打出来
    wsSrv = new WiFiServer(80);
    if (!wsSrv) return false;
  }
  wsSrv->begin();
  wsSrv->setNoDelay(true);
  if (!wsTaskH && xTaskCreatePinnedToCore(wsTask, "web", 6144, nullptr, 2, &wsTaskH, 0) != pdPASS) {
    delete wsSrv;
    wsSrv = nullptr;
    Serial.println("[ws] 任务创建失败");
    return false;
  }
  wsUp = true;
  wsBeat = millis();
  Serial.printf("[ws] 播放页 http://%s/  堆 %uK\n",
                WiFi.localIP().toString().c_str(), (unsigned)(ESP.getFreeHeap() / 1024));
  return true;
}

// 停 HTTP 服务（关 WiFi 时调）：只停监听、不删对象 —— wsTask 可能正在 accept()。
// wsUp=false 后 web 任务原地空转 100ms；看门狗也不再看它。
static void wsStop() {
  if (!wsUp) return;
  wsUp = false;
  if (wsSrv) wsSrv->end();
  wsBad = 0;
  wsStalls = 0;
  Serial.println("[ws] 服务停");
}

static void wsReport() {
  Serial.printf("[ws] up=%d req=%lu pcm=%luKB blk=%lu heap=%uK maxblk=%u\n",
                (int)wsUp, (unsigned long)wsReq, (unsigned long)(wsByte / 1024),
                (unsigned long)wsMaxBlk, (unsigned)(ESP.getFreeHeap() / 1024),
                (unsigned)ESP.getMaxAllocHeap());
}

// ★★ 死锁看门狗（主循环每圈调一次）
//
// 这里踩过两次坑，判据必须能扛住这两个反例：
//   A. 「客户端慢 → 一次 stall」 ≠ 板子坏。手机切后台、放一半关页面都会 stall。
//      按次重启 → 用户看到「隔段时间自己重启」（2026-11-28 实测每 60 秒一次）。
//   B. 「连自己 80 端口」不能当判据。没人访问时也会假失败，同样每 60 秒误杀一次。
//
// 所以只保留两条不会误判的：
//   ① web 任务 45 秒没打卡 —— 它自己卡死在某个 handler 里（正常 12ms 一圈）
//   ② stall 之后 20 秒内 wsReq 一个都没涨，且堆已经很低 —— 真死。
//      卡死实测的形状：send 卡在 EAGAIN（heap 10K）→ 之后每个新连接的 SYN
//      都进不来，所以 wsReq 冻住、accOk 冻住，accept 还在空转。
//      而「客户端慢一次」之后堆还有 20K+，wsReq 也会继续涨，不会误判。
static void wsWatchdog() {
  if (!wsUp) return;
  // ★ 15 秒一次状态心跳。看门狗判错的时候全靠它翻案：
  //   accOk/req 都不涨 = 连握手都进不来；accOk 涨 req 不涨 = 卡在读请求。
  static uint32_t lastDump = 0;
  if (millis() - lastDump > 15000UL) {
    lastDump = millis();
    Serial.printf("[ws] beat=%lums accOk=%lu accNo=%lu req=%lu bad=%u stalls=%lu heap=%uK maxblk=%u\n",
                  (unsigned long)(millis() - wsBeat), (unsigned long)wsAccOk,
                  (unsigned long)wsAccNo, (unsigned long)wsReq, (unsigned)wsBad,
                  (unsigned long)wsStalls, (unsigned)ESP.getFreeHeap() / 1024,
                  (unsigned)ESP.getMaxAllocHeap() / 1024);
  }
  bool beatDead = (wsBeat && millis() - wsBeat > 45000UL);
  // ★ 45 秒不是随便定的：卡死时新连接的 SYN 根本进不来，wsReq 会彻底冻住；
  //   而「用户只是走开了」也会冻住 —— 那种情况重启无害（没人正在用），
  //   千万别为了这点小闪烁把时间缩到 20 秒：放音乐时 heap 一直在 10~22K 之间跳，
  //   短窗口 + 堆条件会让它在真卡死时反而不触发（实测 64 秒都没重启）。
  bool badDead  = (wsBad >= 1 && wsBadReq == wsReq && millis() - wsBadT > 45000UL);
  if (!beatDead && !badDead) {
    if (wsBad && millis() - wsBadT > 180000UL) wsBad = 0;   // 三分钟没复发就清账
    return;
  }
  wsLogAdd("WDT%s bad=%u ", beatDead ? "B" : "S", (unsigned)wsBad);
  Serial.printf("[ws] 卡死（%s bad=%u beat=%lus stalls=%lu heap=%uK），重启\n",
                beatDead ? "beat" : "send", (unsigned)wsBad,
                (unsigned long)((millis() - wsBeat) / 1000),
                (unsigned long)wsStalls, (unsigned)(ESP.getFreeHeap() / 1024));
  Serial.flush();
  delay(50);
  ESP.restart();
}
