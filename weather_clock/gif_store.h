// ============================================================
// gif_store.h —— 从 U5 读 GIF blob（替代编进固件的 gif_data.h）
//
// blob 格式（全部小端，由 tools/gif2bin.py 生成）：
//   0   u32  magic "GIFB"
//   4   u16  version = 1
//   6   u16  width
//   8   u16  height
//   10  u16  frameCount
//   12  u32  dataBytes          RLE 数据区总字节
//   16  u32  crc32              RLE 数据区 CRC32
//   20  u32  dataOff            数据区在 blob 内的字节偏移
//   24  u16  delayMs[frameCount]
//       u32  frameOff[frameCount+1]   相对 dataOff 的字节偏移
//       ---- dataOff ----
//       RLE: 每段 4 字节 = count(u16) + color565(u16)
//
// ★ version = 2：单帧「原色」blob（静态图片用）。布局同上，只把帧数据换成
//   **整帧 RGB565 大端字节**（240×240×2 = 115200 字节），一个像素不量化。
//   解出来直接就是 fb 的字节序（高字节在前），u5readRaw 读进 fb 就能推屏，
//   连解码都省了 —— 代价是一帧 112.5KB，只有静态图才划算。
//   ★ 为什么必须有它：RLE 单帧要塞进 ~40KB 的内部 RAM 缓冲，240×240 的照片
//     只能被砍到每通道 2 bit（实测那种图全屏只剩 17 种颜色，色差惨不忍睹）。
// 帧数据是逐帧预读到 PSRAM 再解码的：一帧最大约 40KB，40MHz 读只要 10ms，
// 而且不跟 LCD 的 SPI 抢总线（U5 在 HSPI，LCD 在 FSPI）。
// ============================================================

#pragma once
#include <Arduino.h>
#include <esp_heap_caps.h>
#include "u5flash.h"

#define GIFB_MAGIC 0x42464947UL       // 'G'|'I'<<8|'F'<<16|'B'<<24

#define GIF_MAX_FRAMES 256

struct GifStore {
  bool     ok      = false;
  uint16_t w       = 0;
  uint16_t h       = 0;
  uint16_t frames  = 0;
  uint32_t base    = 0;            // 本条 blob 在 U5 的起始地址（专辑里不是 0）
  uint32_t dataOff = 0;
  uint32_t dataBytes = 0;
  uint32_t crc     = 0;
  uint16_t delayMs[GIF_MAX_FRAMES];
  uint32_t off[GIF_MAX_FRAMES + 1];
  bool     raw     = false;        // ver2：单帧原色（整帧直接读进 fb，不走 buf）
  uint8_t *buf     = nullptr;      // 当前帧 RLE（内部 RAM）
  uint32_t bufCap  = 0;
  uint32_t needCap = 0;            // 最大帧需要多少字节（load 时算好，懒分配）
  uint32_t wantCap = 0;            // ★ 全专辑最大帧（setup 预分配用）
};

static GifStore gif;

static inline uint32_t gif_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t gif_rd16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

// ================= 专辑：U5 里存多条内容，可切换 =================
// 内容区 = 0x010000 ~ 0x1FFFFF + 0x600000 ~ 0x7FEFFF（跳过音乐环形区）。
// 索引单独占 **0x7FF000** 的 4KB 扇区（紧贴 8MB 的音频区下沿），**不碰内容区**。
// ★ 地址演进：0xFF000（初版）→ 0x1FF000（2MB 版）→ 0x7FF000（现在）。
//   为什么又搬：前 2MB 装两条大 GIF 就满了（"内容区满了"），而 16MB 的片子
//   2~6MB 被音乐环形缓冲占着、6~8MB 一直空着。搬索引到 0x7FF000 后
//   内容区多出 6~8MB 这两块，静态图片才有地方放 112.5KB 的原色帧。
// ★ 三层回退：0x7FF000 → 0x1FF000 → 0xFF000，老索引永远读得到（add 一次即迁移）。
//
// 索引扇区：  "GIDX" | ver=2 | count | dataEnd | 条目[count] × 24B
// 条目：      off u32 | bytes u32 | frames u16 | w u16 | h u16 | kind u8 | pad u8 | name[8]
//             kind: 0 = 单帧图，1 = 动图（frames > 1）
//
// 每条内容都是一个完整的 GIFB blob（单帧图 = frames=1 的 blob），起始地址 64KB 对齐，
// 这样擦除时不会误伤邻居。
#define ALB_MAX        12
#define ALB_IDX_ADDR      0x7FF000UL   // 索引扇区（音频区 0x800000 下面那 4KB）
#define ALB_IDX_ADDR_V2   0x1FF000UL   // 上一代（2MB 内容区版），只读兼容
#define ALB_IDX_ADDR_OLD  0x0FF000UL   // 最初那代，只读兼容
#define ALB_RING_MIN      0x200000UL   // 音乐环形区 2~6MB：内容区要绕开它
#define ALB_RING_MAX      0x600000UL
#define ALB_DATA_MAX      0x7FF000UL   // 内容区上限（= 索引扇区起点）
#define ALB_MAGIC     0x58444947UL   // 'G','I','D','X'
#define ALB_DATA_MIN  0x010000UL     // 新条目最早从这里开始
#define ALB_NAME      8
#define ALB_ENT       24

struct AlbumEntry {
  uint32_t off   = 0;
  uint32_t bytes = 0;
  uint16_t frames = 0;
  uint16_t w = 0, h = 0;
  uint8_t  kind = 1;
  char     name[ALB_NAME + 1] = {0};
};

static AlbumEntry album[ALB_MAX];
static uint8_t    albumN   = 0;
static uint8_t    albumIdx = 0;
static uint32_t   albumEnd = 0;      // 已用到的末地址（下一条从这里往上追加）

// ★ 手机网页往 U5 里写了一条新内容之后置位，主循环看到就重新扫描索引 + 重载。
//   为什么不直接在 HTTP 任务里重载：gifLoad/gifSelect 会 malloc、会读 U5、
//   还会改 gifFrame 这些主循环正在用的状态 —— 必须回到主循环里做。
static volatile bool albDirty = false;

static inline uint32_t albAlign64k(uint32_t v) { return (v + 0xFFFFUL) & ~0xFFFFUL; }

// 读 off 处的 blob 头，填一条。不是 GIFB 返回 false。
static bool albFromBlob(uint32_t off, AlbumEntry &e) {
  uint8_t h[24];
  u5readRaw(off, h, sizeof(h));
  if (gif_rd32(h) != GIFB_MAGIC) return false;
  e.off    = off;
  e.w      = gif_rd16(h + 6);
  e.h      = gif_rd16(h + 8);
  e.frames = gif_rd16(h + 10);
  e.bytes  = gif_rd32(h + 20) + gif_rd32(h + 12);   // dataOff + dataBytes
  e.kind   = (e.frames > 1) ? 1 : 0;
  return e.frames > 0 && e.w > 0;
}

static void albumScan() {
  albumN = 0; albumIdx = 0; albumEnd = 0;
  if (!u5ok) return;

  uint8_t h[16];
  static const uint32_t kIdx[3] = { ALB_IDX_ADDR, ALB_IDX_ADDR_V2, ALB_IDX_ADDR_OLD };
  uint32_t idxAddr = kIdx[0];
  for (uint8_t k = 0; k < 3; k++) {
    u5readRaw(kIdx[k], h, sizeof(h));
    if (gif_rd32(h) == ALB_MAGIC && gif_rd16(h + 4) == 2) {
      idxAddr = kIdx[k];
      if (k) Serial.printf("[alb] 老索引 @0x%06lX，add 一次即迁移到 0x%06lX\n",
                           (unsigned long)idxAddr, (unsigned long)ALB_IDX_ADDR);
      break;
    }
  }
  if (gif_rd32(h) == ALB_MAGIC && gif_rd16(h + 4) == 2) {
    uint16_t n = gif_rd16(h + 6);
    if (n > ALB_MAX) n = ALB_MAX;
    albumEnd = gif_rd32(h + 8);
    if (n) {
      uint8_t raw[ALB_MAX * ALB_ENT];
      u5readRaw(idxAddr + 16, raw, (size_t)n * ALB_ENT);
      for (uint16_t i = 0; i < n; i++) {
        const uint8_t *p = raw + (size_t)i * ALB_ENT;
        AlbumEntry &e = album[i];
        e.off    = gif_rd32(p);
        e.bytes  = gif_rd32(p + 4);
        e.frames = gif_rd16(p + 8);
        e.w      = gif_rd16(p + 10);
        e.h      = gif_rd16(p + 12);
        e.kind   = p[14];
        memcpy(e.name, p + 16, ALB_NAME);
        e.name[ALB_NAME] = 0;
      }
    }
    albumN = (uint8_t)n;
    if (!albumEnd && n) albumEnd = albAlign64k(album[n - 1].off + album[n - 1].bytes);
    Serial.printf("[alb] 索引 %u 条，已用到 %lu KB\n", (unsigned)n, (unsigned long)(albumEnd / 1024));
    return;
  }

  // —— 老格式：0 地址只有一条 ——
  AlbumEntry e;
  if (albFromBlob(U5_BASE, e)) {
    strncpy(e.name, "legacy", ALB_NAME);
    album[0] = e;
    albumN   = 1;
    albumEnd = albAlign64k(e.off + e.bytes);
    Serial.printf("[alb] 无索引，按老单条处理：%u 帧 %lu KB\n",
                  (unsigned)e.frames, (unsigned long)(e.bytes / 1024));
  } else {
    Serial.println("[alb] U5 里没有内容");
  }
}

// 把 RAM 里的 album[] 写回索引扇区（PC 端整表发过来之后调用）
static bool albumSave() {
  if (!u5ok) return false;
  static uint8_t buf[16 + ALB_MAX * ALB_ENT];
  memset(buf, 0, sizeof(buf));
  buf[0] = 'G'; buf[1] = 'I'; buf[2] = 'D'; buf[3] = 'X';
  buf[4] = 2; buf[5] = 0;
  buf[6] = albumN; buf[7] = 0;
  buf[8]  = (uint8_t)(albumEnd);
  buf[9]  = (uint8_t)(albumEnd >> 8);
  buf[10] = (uint8_t)(albumEnd >> 16);
  buf[11] = (uint8_t)(albumEnd >> 24);
  for (uint8_t i = 0; i < albumN; i++) {
    uint8_t *p = buf + 16 + (size_t)i * ALB_ENT;
    const AlbumEntry &e = album[i];
    memcpy(p,      &e.off,    4);
    memcpy(p + 4,  &e.bytes,  4);
    memcpy(p + 8,  &e.frames, 2);
    memcpy(p + 10, &e.w,      2);
    memcpy(p + 12, &e.h,      2);
    p[14] = e.kind;
    p[15] = 0;
    memcpy(p + 16, e.name, ALB_NAME);
  }
  size_t n = 16 + (size_t)albumN * ALB_ENT;
  {
    U5HzGuard hz(U5_HZ_WRITE);
    U5Lock    lk;
    u5eraseSector(ALB_IDX_ADDR);
    u5write(ALB_IDX_ADDR, buf, n);
  }
  uint8_t chk[16];
  u5readRaw(ALB_IDX_ADDR, chk, 16);
  bool ok = (gif_rd32(chk) == ALB_MAGIC && gif_rd16(chk + 6) == albumN);
  Serial.printf("[alb] 写索引 %s（%u 条，%u 字节）\n", ok ? "OK" : "FAIL",
                (unsigned)albumN, (unsigned)n);
  return ok;
}

// 扫全专辑，返回最大的单帧字节数（只读 24B header + 偏移表，不读数据）。
// ★ 用途：setup 里按"最胖的那条"一次性预留缓冲。原来只按当前 albumIdx 那条分配，
//   所以后加一条帧更大的 GIF 时，运行中 maxblk 只剩 ~32KB → malloc 失败 → 屏上不显示
//   （日志 "[gif] 分配 40804 字节失败"），必须重新上电才可能装得下。
static uint32_t gifMaxFrameAll() {
  static uint32_t offs[GIF_MAX_FRAMES + 1];
  uint32_t need = 0;
  for (uint8_t k = 0; k < albumN; k++) {
    const AlbumEntry &e = album[k];
    if (e.frames == 0 || e.frames > GIF_MAX_FRAMES || !e.bytes) continue;
    uint16_t bver = 1;
    u5readRaw(e.off + 4, (uint8_t *)&bver, 2);   // blob 版本（小端）
    if (bver >= 2) continue;                     // 原色帧：整帧直接进 fb，不占 buff
    uint32_t oaddr = e.off + 24 + (uint32_t)e.frames * 2;
    oaddr = (oaddr + 3) & ~3UL;
    u5readRaw(oaddr, (uint8_t *)offs, ((size_t)e.frames + 1) * 4);
    if (offs[0] != 0) continue;                  // 表不自洽，跳过这条
    for (uint16_t i = 0; i < e.frames; i++) {
      if (offs[i + 1] < offs[i]) continue;
      uint32_t sz = offs[i + 1] - offs[i];
      if (sz > need) need = sz;
    }
  }
  return need;
}

// ★★ 放音乐时要归还 40KB 帧缓冲，但**绝不能在 HTTP 任务里直接 gifFree()**：
//   gifTick() 跑在 core1 的主循环里，正在用它解帧；HTTP 任务在另一核 free 掉
//   就是野指针。实测每次 /start 都崩：
//     Guru Meditation Error: Core 1 panic'ed (LoadProhibited)
//     Backtrace: 0x4200a802 → loop() → gifTick()
//   所以 HTTP 只置这个标志，真正的 free 由主循环做（同一线程，天然无竞态）。
static volatile bool gifWantFree = false;

static void gifFree() {
  if (gif.buf) { heap_caps_free(gif.buf); gif.buf = nullptr; }
  gif.bufCap = 0;
}

// 读 base 处的 blob（header + 表），按最大帧准备缓冲。失败返回 false（gif.ok = false）。
// ★ base 来自专辑条目：每条内容起始 64KB 对齐，互不覆盖。
static bool gifLoadAt(uint32_t base) {
  gif.ok = false;
  gif.frames = 0;

  if (!u5ok) { Serial.println("[gif] U5 不可用，跳过"); return false; }

  uint8_t hdr[24];
  u5readRaw(base, hdr, sizeof(hdr));

  // 80MHz Fast Read 在个别批次的 flash 上会读歪 —— 读不到魔数就自动降到 40MHz 再试一次，
  // 别让它被误判成"U5 里没有 GIF"。
  if (gif_rd32(hdr) != GIFB_MAGIC && u5hz > U5_HZ_WRITE) {
    u5hz = U5_HZ_WRITE;
    u5readRaw(base, hdr, sizeof(hdr));
    Serial.printf("[gif] 80MHz 读不对，已降到 %luMHz\n", (unsigned long)(U5_HZ_WRITE / 1000000));
  }

  uint32_t magic = gif_rd32(hdr);
  if (magic != GIFB_MAGIC) {
    Serial.printf("[gif] U5 里没有 GIF（magic=%08lX），等待上传\n", (unsigned long)magic);
    return false;
  }

  uint16_t ver    = gif_rd16(hdr + 4);
  gif.w           = gif_rd16(hdr + 6);
  gif.h           = gif_rd16(hdr + 8);
  gif.frames      = gif_rd16(hdr + 10);
  gif.dataBytes   = gif_rd32(hdr + 12);
  gif.crc         = gif_rd32(hdr + 16);
  gif.dataOff     = gif_rd32(hdr + 20);
  gif.base        = base;               // ★ gifLoadFrame 读帧要用它（漏了这行会一直读 0 地址）

  if ((ver != 1 && ver != 2) || gif.frames == 0 || gif.frames > GIF_MAX_FRAMES) {
    Serial.printf("[gif] blob 头异常 ver=%u frames=%u\n", ver, gif.frames);
    return false;
  }
  gif.raw = (ver >= 2);
  // ★ ver2 = 原色帧（整帧 RGB565 大端，读进 fb 就能推屏）。
  //   单帧时是"静态照片"，多帧时是"颜色一个都不丢的动图" —— 每帧固定 112.5KB，
  //   所以能放几帧完全看 U5 内容区还剩多少（手机端自己算，超了就砍帧）。
  if (gif.raw && gif.dataBytes != (uint32_t)gif.frames * gif.w * gif.h * 2) {
    Serial.printf("[gif] ver2 长度不对 frames=%u data=%lu（应 %lu）\n",
                  (unsigned)gif.frames, (unsigned long)gif.dataBytes,
                  (unsigned long)((uint32_t)gif.frames * gif.w * gif.h * 2));
    gif.raw = false;
    return false;
  }

  // 延时表
  uint8_t dtmp[GIF_MAX_FRAMES * 2];
  u5readRaw(base + 24, dtmp, (size_t)gif.frames * 2);
  for (uint16_t i = 0; i < gif.frames; i++) gif.delayMs[i] = gif_rd16(dtmp + i * 2);

  // 偏移表
  uint8_t otmp[(GIF_MAX_FRAMES + 1) * 4];
  uint32_t oaddr = base + 24 + (uint32_t)gif.frames * 2;
  // 和 Python 端一致：偏移表紧跟延时表，按 4 字节对齐
  oaddr = (oaddr + 3) & ~3UL;
  u5readRaw(oaddr, otmp, (size_t)(gif.frames + 1) * 4);
  for (uint16_t i = 0; i <= gif.frames; i++) gif.off[i] = gif_rd32(otmp + i * 4);

  if (gif.off[0] != 0 || gif.off[gif.frames] != gif.dataBytes) {
    Serial.printf("[gif] 偏移表不自洽 off[0]=%lu off[n]=%lu data=%lu\n",
                  (unsigned long)gif.off[0], (unsigned long)gif.off[gif.frames],
                  (unsigned long)gif.dataBytes);
    return false;
  }

  // ★ 原色帧（ver2）：整帧 115200 字节直接读进 fb，不申请任何缓冲
  if (gif.raw) {
    // ★ 不动 bufCap：原来那块 40KB 留着，切回 RLE 条目时直接复用，
    //   否则每切一次都要 free+malloc，堆很容易碎掉。
    gif.needCap = 0;
    gif.ok = true;
    Serial.printf("[gif] U5@%luK: 原色单帧 %dx%d  %lu KB（直读 fb，不占缓冲）\n",
                  (unsigned long)(base / 1024), gif.w, gif.h,
                  (unsigned long)(gif.dataBytes / 1024));
    return true;
  }

  // 按最大帧分配
  uint32_t need = 0;
  for (uint16_t i = 0; i < gif.frames; i++) {
    uint32_t sz = gif.off[i + 1] - gif.off[i];
    if (sz > need) need = sz;
  }
  if (need == 0) { Serial.println("[gif] 帧长度为 0"); return false; }

  // ★★ 优先**复用**已经拿到的缓冲：堆一旦被 fb(115KB)、HTTP、音频切碎，
  //   再要 37KB 连续块很容易失败（实测这时候 maxblk 只剩 25KB）。
  //   只有新条目的帧更大时才真去申请 —— 申请前先释放旧的，避免同时占两份。
  // ★ 申请尺寸取 max(need, wantCap)：wantCap 是 setup 里按全专辑最大帧算好的预留值，
  //   这样"某一条帧特别大"不会把整条播放卡死（拿不到预留就退回只保证这一条）。
  // ★★ 2026-11-28 修必现 bug：复用判据原来用 max(need, wantCap)，
  //   结果「手上那块明明够放这一条」也要 free 重申请。
  //   实测：legacy 手上 37872 B，切 HnVideoE（最大帧 40804）时要求 40804，
  //   先把 37872 扔掉、再要 40804 → maxblk 只有 38900 拿不到 → 切换必失败，
  //   而且每切一次都把堆搅碎一层（60K/39K 一路掉到 22K/10K）。
  //   现在：① 只看这一条实际需要的 need；② 先申请新的，成功后才释放旧的，
  //   拿不到就留着旧块原样返回失败 —— 绝不为了凑预留值把自己手里的块弄丢。
  uint32_t want = (need > gif.wantCap) ? need : gif.wantCap;
  if (!gif.buf || gif.bufCap < need) {
    uint32_t got = want;
    uint8_t *nb = (uint8_t *)heap_caps_malloc(want, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!nb && want > need) {
      nb  = (uint8_t *)heap_caps_malloc(need, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      got = need;
    }
    if (nb) {
      if (gif.buf) heap_caps_free(gif.buf);      // ★ 拿到新的才释放旧的
      gif.buf    = nb;
      gif.bufCap = got;
    } else if (!gif.buf) {
      Serial.printf("[gif] 分配 %lu 字节失败（heap %uK maxblk %uK）\n",
                    (unsigned long)need,
                    (unsigned)(ESP.getFreeHeap() / 1024),
                    (unsigned)(ESP.getMaxAllocHeap() / 1024));
      return false;
    } else {
      // 有旧块但不够放这条：继续用会越界，只能拒绝切换 —— 但旧块留在手上，画面不丢
      Serial.printf("[gif] 这条要 %lu B 帧，手上只 %lu B 且申请不到"
                    "（heap %uK maxblk %uK）\n",
                    (unsigned long)need, (unsigned long)gif.bufCap,
                    (unsigned)(ESP.getFreeHeap() / 1024),
                    (unsigned)(ESP.getMaxAllocHeap() / 1024));
      return false;
    }
  }
  gif.needCap = need;
  gif.ok      = true;

  Serial.printf("[gif] U5@%luK: %u 帧 %dx%d  %lu KB  max %.0f KB/frame  buf %lu B\n",
                (unsigned long)(base / 1024),
                gif.frames, gif.w, gif.h,
                (unsigned long)(gif.dataBytes / 1024),
                need / 1024.0, (unsigned long)gif.bufCap);
  return true;
}

// 载入专辑第 i 条。失败就退回原来那条（不留半截状态）。
static bool gifSelect(uint8_t i) {
  if (i >= albumN) return false;
  uint8_t old = albumIdx;
  albumIdx = i;
  if (gifLoadAt(album[i].off)) return true;
  albumIdx = old;
  gifLoadAt(album[old].off);
  return false;
}

// 载入当前选中的那条（.ino 里原来的 gifLoad() 调用点不用改）
// ★ albumN == 0 时返回 false 而不是退回 U5_BASE：清空专辑后要真的显示 "NO GIF DATA"，
//   不能因为 0 地址还残留着旧数据就把它当内容。
static bool gifLoad() {
  if (!albumN) return false;
  return gifLoadAt(album[albumIdx < albumN ? albumIdx : 0].off);
}

// 真正把帧缓冲拿到手。已经在手上就是 true。失败返回 false（GIF 页会画空）。
static bool gifEnsureBuf() {
  if (gif.raw) return true;      // 原色帧不走帧缓冲
  if (gif.buf) return true;
  if (!gif.ok || !gif.needCap) return false;
  // 内部 RAM 优先：双核流水线里 core0 读 RLE、core1 推屏同时进行，
  // RLE 放 PSRAM 会让两边抢总线（这块板子本来也没 PSRAM，纯保险）。
  gif.buf = (uint8_t *)heap_caps_malloc(gif.needCap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!gif.buf) {
    Serial.printf("[gif] 分配 %lu 字节失败（堆不够，GIF 页将空白）\n",
                  (unsigned long)gif.needCap);
    return false;
  }
  gif.bufCap = gif.needCap;
  #if !defined(QUIET_GIF_ALLOC)
  Serial.printf("[gif] 分配帧缓冲 %lu 字节\n", (unsigned long)gif.bufCap);
  #endif
  return true;
}

static uint32_t gifLoadFrame(uint16_t i);   // 前置声明：下面的自检要用

// 一帧 RLE 的指纹（FNV-1a，含长度）：同一份数据两次读出来指纹必须一致。
// 不额外占内存，比 memcmp 更适合查"偶发误码"。
static uint32_t gifFrameSig(uint16_t f) {
  uint32_t len = gifLoadFrame(f);
  uint32_t h = 2166136261UL;
  for (uint32_t i = 0; i < len; i++) { h ^= gif.buf[i]; h *= 16777619UL; }
  return h ^ (len << 24) ^ len;
}

// 双读比对：同一帧从 U5 连读两遍，比较指纹。串口 'x' 触发。
// 80MHz Fast Read 在个别批次 flash / 长走线上可能误码，症状是画面偶发错块（看起来像"割裂"）。
// 有差异 = 读不可靠，把 U5_HZ_READ 降一档（40MHz）；无差异 = 数据没问题，问题在屏或节拍。
static void gifReadTest(uint16_t nFrames) {
  if (!gif.ok) { Serial.println("[u5t] 没有 GIF 数据"); return; }
  uint16_t n = (nFrames < gif.frames) ? nFrames : gif.frames;
  int bad = 0;
  uint32_t t0 = micros();
  for (uint16_t f = 0; f < n; f++) {
    uint32_t a = gifFrameSig(f);
    uint32_t b = gifFrameSig(f);
    if (a != b) { Serial.printf("[u5t] f%u 指纹不同 %08lx / %08lx\n", f, (unsigned long)a, (unsigned long)b); bad++; }
  }
  Serial.printf("[u5t] 双读 %u 帧 %lu ms → 异常 %d 帧%s\n",
                n, (unsigned long)((micros() - t0) / 1000), bad,
                bad ? "  ★ 读不可靠，降频" : "  读干净");
}

// 把第 i 帧的 RLE 读进 gif.buf，返回字节数
static uint32_t gifLoadFrame(uint16_t i) {
  if (!gif.ok || i >= gif.frames || !gif.buf) return 0;
  uint32_t len = gif.off[i + 1] - gif.off[i];
  if (len > gif.bufCap) len = gif.bufCap;
  u5readRaw(gif.base + gif.dataOff + gif.off[i], gif.buf, len);
  return len;
}
