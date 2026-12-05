// ============================================================
// enc_js.h —— 手机端转码核心（纯 JS，零依赖，Node 里也能跑）
//
// 为什么要它：原来加内容必须「PC + USB 线 + 拖到 转换GIF.bat」，
//   而板子明明已经连着 WiFi。这条路把 PC 端 gif2bin.py 干的活全搬到浏览器：
//   GIF/照片 → 解码 → 缩放到 240x240 → RGB565 → RLE → GIFB blob → POST 给板子。
//   板子只负责擦 + 写 + 记索引，一个字节都不用解码。
//
// ★ 全部手写，不碰 ImageDecoder / OffscreenCanvas：
//   iOS Safari 对 ImageDecoder 的支持一直在变，而 <canvas> 只用来把照片
//   缩到中间尺寸（getImageData 拿像素），GIF 解码是纯 JS 的 LZW。
//   → 所以 iPhone / 安卓 / 桌面浏览器行为一致。
//
// ★ 输出格式必须与 tools/gif2bin.py 逐字节同构（见该文件顶部说明），
//   否则固件 gif_store.h 读不出来。tools/webtest/test_enc.js 会拿真 GIF
//   和 Python 版对拍。
//
// 提供（挂在 window.ENC / globalThis.ENC）：
//   ENC.crc32(u8)
//   ENC.gifDecode(u8)              -> {w,h,frames:[Uint8Array RGBA], delays:[ms]}
//   ENC.fitRGBA(rgba,w,h,size,mode)-> Uint8Array RGB (size*size*3)
//   ENC.encStatic(rgba,w,h,opt)    -> {blob, note}
//   ENC.encAnim(frames,w,h,delays,opt) -> {blob, note, frames, delays}
// ============================================================
#pragma once
#include <Arduino.h>

static const char ENC_JS[] PROGMEM = R"ENC(
(function(g){
'use strict';

/* ================= CRC32（zlib 同款） ================= */
var CT = null;
function ctab(){
  if (CT) return CT;
  CT = new Uint32Array(256);
  for (var n = 0; n < 256; n++){
    var c = n;
    for (var k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
    CT[n] = c >>> 0;
  }
  return CT;
}
function crc32(u8){
  var t = ctab(), c = 0xFFFFFFFF;
  for (var i = 0; i < u8.length; i++) c = t[(c ^ u8[i]) & 255] ^ (c >>> 8);
  return (c ^ 0xFFFFFFFF) >>> 0;
}

/* ================= GIF 解码 ================= */
// 返回每帧「已经合成好的整屏 RGBA」。disposal 2/3 都按规范处理，
// 这样和 PC 端 PIL 的结果一致（PIL 也是逐帧合成）。
function gifDecode(b){
  if (b.length < 14 || b[0] !== 71 || b[1] !== 73 || b[2] !== 70) throw new Error('不是 GIF 文件');
  var p = 6;
  var sw = b[p] | (b[p + 1] << 8); p += 2;
  var sh = b[p] | (b[p + 1] << 8); p += 2;
  var pk = b[p++];
  var bgi = b[p++];
  p++;                                  // pixel aspect
  var gct = null, gctN = 0;
  if (pk & 0x80){
    gctN = 1 << ((pk & 7) + 1);
    gct = b.subarray(p, p + gctN * 3);
    p += gctN * 3;
  }
  // 画布：先用背景色铺满（浏览器就是这么显示的；PIL 也一样）
  var cv = new Uint8Array(sw * sh * 4);
  if (gct && bgi < gctN){
    var br = gct[bgi * 3], bg = gct[bgi * 3 + 1], bb = gct[bgi * 3 + 2];
    for (var i = 0; i < cv.length; i += 4){ cv[i] = br; cv[i + 1] = bg; cv[i + 2] = bb; cv[i + 3] = 255; }
  }

  var frames = [], delays = [];
  var trans = -1, delay = 0, disp = 0, loopGuard = 0;

  function subBlocks(){
    var out = [], tot = 0;
    for (;;){
      if (p >= b.length) break;
      var n = b[p++];
      if (!n) break;
      out.push(b.subarray(p, p + n));
      tot += n; p += n;
    }
    if (!out.length) return new Uint8Array(0);
    if (out.length === 1) return out[0];
    var r = new Uint8Array(tot), o = 0;
    for (var i = 0; i < out.length; i++){ r.set(out[i], o); o += out[i].length; }
    return r;
  }

  while (p < b.length && loopGuard++ < 20000){
    var blk = b[p++];
    if (blk === 0x3B) break;                       // trailer
    if (blk === 0x21){                             // extension
      var lab = b[p++];
      if (lab === 0xF9){
        var sz = b[p];
        var f = b[p + 1];
        disp = (f >> 2) & 7;
        trans = (f & 1) ? b[p + 4] : -1;
        delay = b[p + 2] | (b[p + 3] << 8);
        p += 1 + sz + 1;                           // 长度字节 + 数据 + 终止符
      } else {
        subBlocks();
      }
      continue;
    }
    if (blk !== 0x2C){ break; }                    // 坏块，收工

    var fx = b[p] | (b[p + 1] << 8); p += 2;
    var fy = b[p] | (b[p + 1] << 8); p += 2;
    var fw = b[p] | (b[p + 1] << 8); p += 2;
    var fh = b[p] | (b[p + 1] << 8); p += 2;
    var ip = b[p++];
    var ilace = !!(ip & 0x40);
    var lct = gct, lctN = gctN;
    if (ip & 0x80){
      lctN = 1 << ((ip & 7) + 1);
      lct = b.subarray(p, p + lctN * 3);
      p += lctN * 3;
    }
    var minCode = b[p++];
    var src = subBlocks();
    if (!lct || !fw || !fh) continue;

    var npix = fw * fh;
    var idx = lzw(src, minCode, npix);

    // disposal 3 要先把「画这帧之前」的状态存下来
    var save = (disp === 3) ? cv.slice() : null;

    var rowOrder = null;
    if (ilace){
      rowOrder = new Int32Array(fh);
      var k = 0, y;
      for (y = 0; y < fh; y += 8) rowOrder[k++] = y;
      for (y = 4; y < fh; y += 8) rowOrder[k++] = y;
      for (y = 2; y < fh; y += 4) rowOrder[k++] = y;
      for (y = 1; y < fh; y += 2) rowOrder[k++] = y;
    }

    for (var yy = 0; yy < fh; yy++){
      var dy = fy + (rowOrder ? rowOrder[yy] : yy);
      if (dy < 0 || dy >= sh) continue;
      var srow = yy * fw, drow = dy * sw;
      for (var xx = 0; xx < fw; xx++){
        var dx = fx + xx;
        if (dx < 0 || dx >= sw) continue;
        var ci = idx[srow + xx];
        if (ci === trans) continue;
        var cs = ci * 3, o = (drow + dx) * 4;
        cv[o] = lct[cs]; cv[o + 1] = lct[cs + 1]; cv[o + 2] = lct[cs + 2]; cv[o + 3] = 255;
      }
    }

    frames.push(cv.slice());
    // GIF 的 0/1/2 厘秒基本等于没写延时（浏览器按 100ms 兜底）
    delays.push(delay >= 2 ? delay * 10 : 100);

    // 帧显示完之后才轮到 disposal
    if (disp === 2){
      for (var y2 = fy; y2 < fy + fh && y2 < sh; y2++){
        for (var x2 = fx; x2 < fx + fw && x2 < sw; x2++){
          var o2 = (y2 * sw + x2) * 4;
          if (gct && bgi < gctN){ cv[o2] = gct[bgi * 3]; cv[o2 + 1] = gct[bgi * 3 + 1]; cv[o2 + 2] = gct[bgi * 3 + 2]; }
          else { cv[o2] = cv[o2 + 1] = cv[o2 + 2] = 0; }
          cv[o2 + 3] = 255;
        }
      }
    } else if (disp === 3 && save){
      cv.set(save);
    }
    disp = 0; trans = -1;
  }

  if (!frames.length) throw new Error('GIF 里没有帧');
  return { w: sw, h: sh, frames: frames, delays: delays };
}

function lzw(src, minCode, count){
  var clear = 1 << minCode, eoi = clear + 1;
  var prefix = new Int32Array(4096), suffix = new Uint8Array(4096);
  var stack = new Uint8Array(4097);
  for (var i = 0; i < clear; i++){ prefix[i] = -1; suffix[i] = i; }
  var out = new Uint8Array(count);
  var oi = 0, sp = 0, bits = 0, buf = 0;
  var codeSize = minCode + 1, next = eoi + 1, old = -1, fc = 0;
  while (oi < count){
    while (bits < codeSize){
      if (sp >= src.length) return out;
      buf |= src[sp++] << bits;
      bits += 8;
    }
    var code = buf & ((1 << codeSize) - 1);
    buf >>>= codeSize; bits -= codeSize;
    if (code === clear){ codeSize = minCode + 1; next = eoi + 1; old = -1; continue; }
    if (code === eoi) break;
    if (old < 0){
      if (code >= clear) break;
      out[oi++] = code; old = code; fc = code;
      continue;
    }
    var inCode = code, top = 0;
    if (code >= next){ stack[top++] = fc; code = old; }
    while (code >= clear && top < 4096){ stack[top++] = suffix[code]; code = prefix[code]; }
    fc = suffix[code];
    stack[top++] = fc;
    while (top > 0 && oi < count) out[oi++] = stack[--top];
    if (next < 4096){
      prefix[next] = old; suffix[next] = fc; next++;
      if (next === (1 << codeSize) && codeSize < 12) codeSize++;
    }
    old = inCode;
  }
  return out;
}

/* ================= 缩放（面积平均） ================= */
// 不用 canvas：缩小倍数大时 drawImage 是双线性，会出锯齿；
// 面积平均对缩小的质量更接近 PIL 的 LANCZOS，肉眼看不出差别。
function areaAvg(src, sw, sh, u0, v0, rw, rh, dst, dws, dx0, dy0, dw, dh){
  for (var ty = 0; ty < dh; ty++){
    var a0 = v0 + ty * rh / dh, a1 = v0 + (ty + 1) * rh / dh;
    var y0 = Math.floor(a0), y1 = Math.ceil(a1);
    if (y1 > sh) y1 = sh;
    for (var tx = 0; tx < dw; tx++){
      var b0 = u0 + tx * rw / dw, b1 = u0 + (tx + 1) * rw / dw;
      var x0 = Math.floor(b0), x1 = Math.ceil(b1);
      if (x1 > sw) x1 = sw;
      var r = 0, gg = 0, bb = 0, ws = 0;
      for (var y = y0; y < y1; y++){
        var wy = (a1 < y + 1 ? a1 : y + 1) - (a0 > y ? a0 : y);
        if (wy <= 0) continue;
        for (var x = x0; x < x1; x++){
          var wx = (b1 < x + 1 ? b1 : x + 1) - (b0 > x ? b0 : x);
          if (wx <= 0) continue;
          var w = wx * wy, o = (y * sw + x) * 4;
          r += src[o] * w; gg += src[o + 1] * w; bb += src[o + 2] * w; ws += w;
        }
      }
      var d = ((dy0 + ty) * dws + (dx0 + tx)) * 3;
      if (ws > 0){ dst[d] = (r / ws) | 0; dst[d + 1] = (gg / ws) | 0; dst[d + 2] = (bb / ws) | 0; }
    }
  }
}

function fitRGBA(src, w, h, size, mode){
  var out = new Uint8Array(size * size * 3);
  if (mode === 'contain'){
    var sc = Math.min(size / w, size / h);
    var dw = Math.max(1, Math.round(w * sc)), dh = Math.max(1, Math.round(h * sc));
    areaAvg(src, w, h, 0, 0, w, h, out, size, (size - dw) >> 1, (size - dh) >> 1, dw, dh);
  } else {
    var s = Math.min(w, h);
    areaAvg(src, w, h, (w - s) >> 1, (h - s) >> 1, s, s, out, size, 0, 0, size, size);
  }
  return out;
}

/* ================= RGB565 / RLE ================= */
function to565(rgb, n){
  var o = new Uint16Array(n);
  for (var i = 0, j = 0; i < n; i++, j += 3)
    o[i] = ((rgb[j] & 0xF8) << 8) | ((rgb[j + 1] & 0xFC) << 3) | ((rgb[j + 2] & 0xF8) >> 3);
  return o;
}

// 量化掩码表（与 gif2bin.py 的 QMASK 完全一致）
var QM = { '565': [0xF8, 0xFC, 0xF8], '555': [0xF8, 0xF8, 0xF8], '444': [0xF0, 0xF0, 0xF0],
           '333': [0xE0, 0xE0, 0xE0], '332': [0xE0, 0xE0, 0xC0], '222': [0xC0, 0xC0, 0xC0] };
var QO = ['565', '555', '444', '333', '332', '222'];

function quant565(px, n, q){
  var m = QM[q], mr = m[0], mg = m[1], mb = m[2];
  var o = new Uint16Array(n);
  for (var i = 0; i < n; i++){
    var v = px[i];
    var r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    // 565 -> 8bit -> 掩码 -> 565，和 Python 走的是同一条路
    o[i] = ((((r << 3) | (r >> 2)) & mr) << 8) | ((((g << 2) | (g >> 4)) & mg) << 3) | ((((b << 3) | (b >> 2)) & mb) >> 3);
  }
  return o;
}

// 自适应调色板（median cut，在 565 桶上做）。返回 Uint16Array(65536) 查表。
// ★ 为什么不用「均匀降位」了事：位深网格会把天空那种渐变拽到固定色，直接偏紫/偏绿。
function medianCut(px, n, want){
  var hist = new Uint32Array(65536);
  for (var i = 0; i < n; i++) hist[px[i]]++;
  var vals = [], cnts = [];
  for (var v = 0; v < 65536; v++) if (hist[v]) { vals.push(v); cnts.push(hist[v]); }
  if (vals.length <= want) return null;                 // 本来就够干净

  var boxes = [{ lo: 0, hi: vals.length - 1, n: n }];
  function chan(v, c){ return c === 0 ? (v >> 11) & 31 : (c === 1 ? (v >> 5) & 63 : v & 31); }

  while (boxes.length < want){
    // 挑「像素最多且还能切」的盒子
    var bi = -1, bn = 0;
    for (var k = 0; k < boxes.length; k++){
      var bb = boxes[k];
      if (bb.n <= 0 || bb.hi <= bb.lo) continue;
      if (bb.n > bn){ bn = bb.n; bi = k; }
    }
    if (bi < 0) break;
    var box = boxes[bi];

    // 找跨度最大的通道
    var r0 = 31, r1 = 0, g0 = 63, g1 = 0, b0 = 31, b1 = 0;
    for (var j = box.lo; j <= box.hi; j++){
      var w = vals[j];
      var rr = (w >> 11) & 31, gg = (w >> 5) & 63, bbb = w & 31;
      if (rr < r0) r0 = rr; if (rr > r1) r1 = rr;
      if (gg < g0) g0 = gg; if (gg > g1) g1 = gg;
      if (bbb < b0) b0 = bbb; if (bbb > b1) b1 = bbb;
    }
    var c = 0, sp = r1 - r0;
    if (g1 - g0 > sp){ c = 1; sp = g1 - g0; }
    if (b1 - b0 > sp){ c = 2; sp = b1 - b0; }
    if (sp <= 0) { box.n = 0; continue; }                // 这个盒子已经是一种色，别再切

    // 按该通道排序（桶值里三段是连续位，按位段排 = 按通道排）
    var part = [];
    for (var m = box.lo; m <= box.hi; m++) part.push(vals[m]);
    part.sort(function(a, b){ return chan(a, c) - chan(b, c); });
    // 中位切
    var half = box.n / 2, acc = 0, cut = -1;
    for (var t = 0; t < part.length; t++){
      acc += hist[part[t]];
      if (acc >= half && t < part.length - 1){ cut = t; break; }
    }
    if (cut < 0) { box.n = 0; continue; }
    for (var z = box.lo, q = 0; z <= box.hi; z++, q++) vals[z] = part[q];

    var mid = box.lo + cut;
    var left = { lo: box.lo, hi: mid, n: 0 }, right = { lo: mid + 1, hi: box.hi, n: 0 };
    for (var y = left.lo; y <= left.hi; y++) left.n += hist[vals[y]];
    for (var y2 = right.lo; y2 <= right.hi; y2++) right.n += hist[vals[y2]];
    boxes[bi] = left;
    boxes.push(right);
  }

  // 每个盒子取加权平均色，生成 65536 查表
  var lut = new Uint16Array(65536);
  for (var q2 = 0; q2 < boxes.length; q2++){
    var bx = boxes[q2];
    if (bx.hi < bx.lo) continue;
    var sr = 0, sg = 0, sb = 0, sn = 0;
    for (var e = bx.lo; e <= bx.hi; e++){
      var vv = vals[e], cc = hist[vv];
      sr += ((vv >> 11) & 31) * cc; sg += ((vv >> 5) & 63) * cc; sb += (vv & 31) * cc; sn += cc;
    }
    if (!sn) continue;
    var ar = Math.round(sr / sn), ag = Math.round(sg / sn), ab = Math.round(sb / sn);
    var col = (ar << 11) | (ag << 5) | ab;
    for (var f = bx.lo; f <= bx.hi; f++) lut[vals[f]] = col;
  }
  return lut;
}

function rleRuns(px, n){
  var cnt = new Uint16Array(n), col = new Uint16Array(n), m = 0;
  var cur = -1, c = 0;
  for (var i = 0; i < n; i++){
    var v = px[i];
    if (v === cur && c < 65535){ c++; }
    else { if (cur >= 0){ cnt[m] = c; col[m] = cur; m++; } cur = v; c = 1; }
  }
  if (cur >= 0){ cnt[m] = c; col[m] = cur; m++; }
  return { n: m, cnt: cnt, col: col };
}

// 一帧能塞进固件帧缓冲（约 34KB）的最高质量编码
function pickEncode(rgbs, size, lim){
  var np = size * size;
  var p565 = rgbs.map(function(r){ return to565(r, np); });
  var r565 = p565.map(function(p){ return rleRuns(p, np); });
  if (!lim || Math.max.apply(null, r565.map(function(r){ return r.n * 4; })) <= lim)
    return { px: p565, runs: r565, mode: '565' };

  // 最差那一帧决定色数
  var worst = 0, wmax = 0;
  for (var i = 0; i < r565.length; i++) if (r565[i].n * 4 > wmax){ wmax = r565[i].n * 4; worst = i; }

  var lo = 2, hi = 256, best = 0, blut = null;
  while (lo <= hi){
    var mid = (lo + hi) >> 1;
    var lut = medianCut(p565[worst], np, mid);
    var sz;
    if (lut){
      var tmp = new Uint16Array(np);
      for (var k = 0; k < np; k++) tmp[k] = lut[p565[worst][k]];
      sz = rleRuns(tmp, np).n * 4;
    } else sz = wmax;
    if (sz <= lim){ best = mid; blut = lut; lo = mid + 1; }
    else hi = mid - 1;
  }
  if (best >= 2 && blut){
    var rr = [], ok = true;
    for (var a = 0; a < rgbs.length; a++){
      var lut2 = (a === worst) ? blut : medianCut(p565[a], np, best);
      var tmp2 = new Uint16Array(np);
      for (var b2 = 0; b2 < np; b2++) tmp2[b2] = lut2 ? lut2[p565[a][b2]] : p565[a][b2];
      var r2 = rleRuns(tmp2, np);
      if (r2.n * 4 > lim) ok = false;
      rr.push(r2);
    }
    if (ok) return { px: null, runs: rr, mode: '调色板 ' + best + ' 色' };
  }

  for (var qi = 1; qi < QO.length; qi++){
    var q = QO[qi], out = [];
    var over = false;
    for (var f = 0; f < rgbs.length; f++){
      var rr2 = rleRuns(quant565(p565[f], np, q), np);
      if (rr2.n * 4 > lim) over = true;
      out.push(rr2);
    }
    if (!over) return { px: null, runs: out, mode: '均匀降位 ' + q };
  }
  return { px: null, runs: rgbs.map(function(_, i){ return rleRuns(quant565(p565[i], np, QO[QO.length - 1]), np); }),
           mode: '均匀降位 222（仍超限）' };
}

/* ================= blob 打包 ================= */
function put16(a, o, v){ a[o] = v & 255; a[o + 1] = (v >> 8) & 255; }
function put32(a, o, v){ a[o] = v & 255; a[o + 1] = (v >> 8) & 255; a[o + 2] = (v >> 16) & 255; a[o + 3] = (v >>> 24) & 255; }

function buildBlob(ver, size, delays, runs, data){
  var n = delays.length;
  var dly = new Uint8Array(n * 2);
  for (var i = 0; i < n; i++) put16(dly, i * 2, Math.min(65535, Math.max(0, delays[i] | 0)));
  var offAddr = (24 + dly.length + 3) & ~3;
  var offs = new Uint8Array((n + 1) * 4);
  var acc = 0;
  for (var j = 0; j <= n; j++){ put32(offs, j * 4, acc); if (j < n) acc += runs[j]; }
  var dataOff = offAddr + offs.length;
  var head = new Uint8Array(24);
  head[0] = 71; head[1] = 73; head[2] = 70; head[3] = 66;   // GIFB
  put16(head, 4, ver); put16(head, 6, size); put16(head, 8, size); put16(head, 10, n);
  put32(head, 12, data.length); put32(head, 16, crc32(data)); put32(head, 20, dataOff);

  var out = new Uint8Array(dataOff + data.length);
  out.set(head, 0);
  out.set(dly, 24);
  out.set(offs, offAddr);
  out.set(data, dataOff);
  return out;
}

function runsToData(runs){
  var tot = 0, i;
  for (i = 0; i < runs.length; i++) tot += runs[i].n * 4;
  var d = new Uint8Array(tot), o = 0;
  for (i = 0; i < runs.length; i++){
    var r = runs[i];
    for (var k = 0; k < r.n; k++){
      put16(d, o, r.cnt[k]); put16(d, o + 2, r.col[k]); o += 4;
    }
  }
  return d;
}

/* ================= 读回已存的 blob ================= */
// 为什么要「反向」解码：手机上改方向/缩放时，原图早就没了 —— 板子里
// 只剩转码后的 blob。所以先把它读回来还原成 RGB，改完再编回去。
// 565 → 888 用的是 to565 的严格逆运算（(r5<<3)|(r5>>2)），
// 所以「解出来 → 原样编回去」颜色一个位都不差。
function rd16(b, o){ return b[o] | (b[o + 1] << 8); }
function rd32(b, o){ return (b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0; }

function blobDecode(b){
  if (b.length < 24 || b[0] !== 71 || b[1] !== 73 || b[2] !== 70 || b[3] !== 66)
    throw new Error('板子里这段不是 GIFB 数据');
  var ver = rd16(b, 4), w = rd16(b, 6), h = rd16(b, 8), n = rd16(b, 10);
  var dataOff = rd32(b, 20);
  if (!n || !w || !h) throw new Error('blob 头异常');
  var dly = new Array(n), i;
  for (i = 0; i < n; i++) dly[i] = rd16(b, 24 + i * 2);
  var oa = (24 + n * 2 + 3) & ~3;
  var offs = new Array(n + 1);
  for (i = 0; i <= n; i++) offs[i] = rd32(b, oa + i * 4);

  var np = w * h, frames = [];
  for (i = 0; i < n; i++){
    var rgb = new Uint8Array(np * 3);
    if (ver >= 2){
      var base = dataOff + i * np * 2;
      for (var j = 0; j < np; j++){
        var v = (b[base + j * 2] << 8) | b[base + j * 2 + 1];
        var r5 = (v >> 11) & 31, g6 = (v >> 5) & 63, b5 = v & 31;
        rgb[j * 3]     = (r5 << 3) | (r5 >> 2);
        rgb[j * 3 + 1] = (g6 << 2) | (g6 >> 4);
        rgb[j * 3 + 2] = (b5 << 3) | (b5 >> 2);
      }
    } else {
      var p = dataOff + offs[i], e = dataOff + offs[i + 1], k = 0;
      while (p + 3 < e && k < np){
        var cnt = b[p] | (b[p + 1] << 8), col = b[p + 2] | (b[p + 3] << 8);
        p += 4;
        var r5b = (col >> 11) & 31, g6b = (col >> 5) & 63, b5b = col & 31;
        var rr = (r5b << 3) | (r5b >> 2), gg = (g6b << 2) | (g6b >> 4), bb = (b5b << 3) | (b5b >> 2);
        for (var c = 0; c < cnt && k < np; c++, k++){
          rgb[k * 3] = rr; rgb[k * 3 + 1] = gg; rgb[k * 3 + 2] = bb;
        }
      }
    }
    frames.push(rgb);
  }
  return { ver: ver, size: w, frames: frames, delays: dly };
}

/* ================= 几何变换（都在 S×S 的 RGB 上做） ================= */
// cw = 顺时针 90°，ccw = 逆时针 90°，180，fh/fv = 左右/上下镜像
function xform(rgb, S, mode){
  if (!mode || mode === 'id') return rgb;
  var o = new Uint8Array(S * S * 3), x, y, si, di;
  for (y = 0; y < S; y++){
    for (x = 0; x < S; x++){
      if (mode === 'cw')       si = (S - 1 - x) * S + y;
      else if (mode === 'ccw') si = x * S + (S - 1 - y);
      else if (mode === '180') si = (S - 1 - y) * S + (S - 1 - x);
      else if (mode === 'fh')  si = y * S + (S - 1 - x);
      else if (mode === 'fv')  si = (S - 1 - y) * S + x;
      else                     si = y * S + x;
      di = (y * S + x) * 3; si *= 3;
      o[di] = rgb[si]; o[di + 1] = rgb[si + 1]; o[di + 2] = rgb[si + 2];
    }
  }
  return o;
}

// RGB 面积平均（缩小用它；放大时退化成最近邻，够看）
function areaAvgRGB(src, sw, sh, dw, dh, dst){
  for (var ty = 0; ty < dh; ty++){
    var a0 = ty * sh / dh, a1 = (ty + 1) * sh / dh;
    var y0 = Math.floor(a0), y1 = Math.ceil(a1);
    if (y1 > sh) y1 = sh;
    for (var tx = 0; tx < dw; tx++){
      var b0 = tx * sw / dw, b1 = (tx + 1) * sw / dw;
      var x0 = Math.floor(b0), x1 = Math.ceil(b1);
      if (x1 > sw) x1 = sw;
      var r = 0, g = 0, b = 0, ws = 0;
      for (var y = y0; y < y1; y++){
        var wy = (a1 < y + 1 ? a1 : y + 1) - (a0 > y ? a0 : y);
        if (wy <= 0) continue;
        for (var x = x0; x < x1; x++){
          var wx = (b1 < x + 1 ? b1 : x + 1) - (b0 > x ? b0 : x);
          if (wx <= 0) continue;
          var w = wx * wy, o = (y * sw + x) * 3;
          r += src[o] * w; g += src[o + 1] * w; b += src[o + 2] * w; ws += w;
        }
      }
      var d = (ty * dw + tx) * 3;
      if (ws > 0){ dst[d] = (r / ws) | 0; dst[d + 1] = (g / ws) | 0; dst[d + 2] = (b / ws) | 0; }
    }
  }
}

// 按比例 k 缩放（k>1 放大），结果居中贴回 S×S 黑底：放大就裁边，缩小就补黑边。
// 屏是方的，保持等比才不会变形。
function scaleFit(rgb, S, k){
  if (Math.abs(k - 1) < 0.001) return rgb;
  var d = Math.max(2, Math.round(S * k));
  if (d > S * 4) d = S * 4;
  var tmp = new Uint8Array(d * d * 3);
  areaAvgRGB(rgb, S, S, d, d, tmp);
  var out = new Uint8Array(S * S * 3);
  var ox = (S - d) >> 1, oy = (S - d) >> 1;
  for (var y = 0; y < d; y++){
    var dy = oy + y;
    if (dy < 0 || dy >= S) continue;
    for (var x = 0; x < d; x++){
      var dx = ox + x;
      if (dx < 0 || dx >= S) continue;
      var so = (y * d + x) * 3, dof = (dy * S + dx) * 3;
      out[dof] = tmp[so]; out[dof + 1] = tmp[so + 1]; out[dof + 2] = tmp[so + 2];
    }
  }
  return out;
}

/* ================= 对外 ================= */
// 多帧原色（blob ver2 的多帧用法）：每帧整帧 RGB565 高字节在前，
// 固件 u5readRaw 直接读进 fb 推屏 —— 不解码、不量化，颜色一个像素都不丢。
// 代价 112.5KB/帧：放几帧完全看 U5 内容区还剩多少，超了就均匀砍帧、延时按比例放大。
function packRawAnim(rgbs, size, delays, maxN){
  var n = rgbs.length, keep = [], dly = [], k;
  if (maxN > 0 && n > maxN){
    var step = n / maxN;
    for (k = 0; k < maxN; k++){
      var t = Math.min(n - 1, Math.round(k * step));
      keep.push(t);
      dly.push(Math.round((delays[t] || 100) * step));
    }
  } else {
    for (k = 0; k < n; k++){ keep.push(k); dly.push(delays[k] || 100); }
  }
  var np = size * size, per = np * 2;
  var data = new Uint8Array(per * keep.length);
  var sizes = [];
  for (var f = 0; f < keep.length; f++){
    var px = to565(rgbs[keep[f]], np), o = f * per;
    for (var j = 0; j < np; j++){ data[o + j * 2] = px[j] >> 8; data[o + j * 2 + 1] = px[j] & 255; }
    sizes.push(per);
  }
  return { blob: buildBlob(2, size, dly, sizes, data), frames: keep.length, delays: dly };
}

function encStatic(rgba, w, h, opt){
  opt = opt || {};
  var size = opt.size || 240;
  var rgb = fitRGBA(rgba, w, h, size, opt.fit || 'cover');
  var px = to565(rgb, size * size);
  // ver2：整帧原色，一个像素都不量化。115200 字节直接进 fb。
  var raw = new Uint8Array(px.length * 2);
  for (var i = 0; i < px.length; i++){ raw[i * 2] = px[i] >> 8; raw[i * 2 + 1] = px[i] & 255; }
  var blob = buildBlob(2, size, [65535], [raw.length], raw);
  return { blob: blob, note: '原色 ' + (raw.length / 1024).toFixed(0) + 'KB' };
}

function encAnim(frames, w, h, delays, opt){
  opt = opt || {};
  var size = opt.size || 240;
  var lim = opt.maxFrameBytes || 34 * 1024;
  var maxFrames = opt.maxFrames || 60;
  var maxTotal = opt.maxTotalBytes || 0;

  var rgbs = [], dly = [], i;
  // preFit = 传进来的帧已经是 size×size 的 RGB（改方向/缩放后重编码走这条，
  // 不能再过一遍 fitRGBA —— 那会把已经裁好的画面又裁一次）
  for (i = 0; i < frames.length; i++)
    rgbs.push(opt.preFit ? frames[i] : fitRGBA(frames[i], w, h, size, opt.fit || 'cover'));
  for (i = 0; i < delays.length; i++) dly.push(delays[i] || 100);

  // 帧太多先均匀抽，抽掉的延时并给保留的那帧（按 step 放大，总时长不变）
  if (rgbs.length > maxFrames){
    var step = rgbs.length / maxFrames, nr = [], nd = [];
    for (var k = 0; k < maxFrames; k++){
      var t = Math.min(rgbs.length - 1, Math.round(k * step));
      nr.push(rgbs[t]);
      nd.push(Math.round((dly[t] || 100) * step));
    }
    rgbs = nr; dly = nd;
  }

  var enc = pickEncode(rgbs, size, lim);
  var note = enc.mode;

  // ---- 画质优先：原色，颜色零损失 ----
  if (opt.raw){
    var per = size * size * 2;
    var room0 = opt.maxTotalBytes || 0;
    var maxN = room0 ? Math.max(2, Math.floor((room0 - 64) / per)) : rgbs.length;
    var ra = packRawAnim(rgbs, size, dly, maxN);
    return { blob: ra.blob, note: '原色 ' + ra.frames + ' 帧 ' + (per / 1024).toFixed(0) + 'KB/帧',
             frames: ra.frames, delays: ra.delays };
  }

  // 总预算：超了均匀抽帧、延时按比例放大（和 album.py/gif2bin.py 一个套路）
  var budget = maxTotal || 0;
  for (var pass = 0; pass < 6; pass++){
    var data = runsToData(enc.runs);
    var blob = buildBlob(1, size, dly, enc.runs.map(function(r){ return r.n * 4; }), data);
    if (!budget || blob.length <= budget || enc.runs.length <= 1)
      return { blob: blob, note: note + '（' + enc.runs.length + ' 帧）', frames: enc.runs.length, delays: dly };
    var keepN = Math.max(1, Math.floor(enc.runs.length * budget / blob.length * 0.96));
    var step2 = enc.runs.length / keepN, rr = [], dd = [];
    for (var q = 0; q < keepN; q++){
      var idx = Math.min(enc.runs.length - 1, Math.round(q * step2));
      rr.push(enc.runs[idx]); dd.push(Math.round(dly[idx] * step2));
    }
    enc.runs = rr; dly = dd;
    note += ' 抽帧→' + keepN;
  }
  var d2 = runsToData(enc.runs);
  return { blob: buildBlob(1, size, dly, enc.runs.map(function(r){ return r.n * 4; }), d2),
           note: note, frames: enc.runs.length, delays: dly };
}

g.ENC = { crc32: crc32, gifDecode: gifDecode, fitRGBA: fitRGBA,
          encStatic: encStatic, encAnim: encAnim, to565: to565, rleRuns: rleRuns,
          blobDecode: blobDecode, xform: xform, scaleFit: scaleFit };

})(typeof window !== 'undefined' ? window : globalThis);
)ENC";
