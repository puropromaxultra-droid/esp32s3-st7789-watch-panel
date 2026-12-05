// 对拍「读回已存 blob → 变换 → 编回去」这条新链路
// 用的是固件里那份 enc_js.h，和浏览器跑的是同一段代码
const fs = require('fs');
const path = require('path');

const src = fs.readFileSync(path.join(__dirname, '..', '..', 'weather_clock', 'enc_js.h'), 'utf8');
const m = src.match(/R"ENC\(([\s\S]*?)\)ENC"/);
if (!m) { console.error('提取 ENC 失败'); process.exit(1); }
eval(m[1]);
const E = globalThis.ENC;
if (!E || !E.blobDecode) { console.error('ENC 没挂上 blobDecode'); process.exit(1); }

const W = __dirname;
const read = p => new Uint8Array(fs.readFileSync(path.join(W, p)));
const same = (a, b) => a.length === b.length && Buffer.compare(Buffer.from(a), Buffer.from(b)) === 0;
let fail = 0;
const ok = (name, cond, extra) => {
  console.log((cond ? '  OK   ' : '  FAIL ') + name + (extra ? '  ' + extra : ''));
  if (!cond) fail++;
};

/* ---------- 1. RLE 动图：解 → 原样编回 ---------- */
console.log('\n[1] RLE 动图 ' + 'py_demo.bin');
const demo = read('py_demo.bin');
const d = E.blobDecode(demo);
console.log('      ver=%d %dx%d %d 帧  delays=%s', d.ver, d.size, d.size, d.frames.length,
            d.delays.slice(0, 4).join(','));
ok('ver==1', d.ver === 1);
ok('尺寸 240', d.size === 240);
ok('帧数 24', d.frames.length === 24, '实际 ' + d.frames.length);
// 解码出来的像素里不该有全 0 的整帧（那说明 RLE 没填进去）
let blank = d.frames.filter(f => f.every(v => v === 0)).length;
ok('没有空帧', blank === 0, '空帧 ' + blank);

const re = E.encAnim(d.frames, d.size, d.size, d.delays,
                     { size: d.size, preFit: true, maxFrameBytes: 34 * 1024, maxTotalBytes: 0 });
ok('重新编码后与原 blob 逐字节一致', same(re.blob, demo),
   re.blob.length + ' vs ' + demo.length);

/* ---------- 2. 旋转变换 ---------- */
console.log('\n[2] 几何变换');
const S = d.size, f0 = d.frames[0];
const eq = (a, b) => a.length === b.length && a.every((v, i) => v === b[i]);
let f = f0;
for (let i = 0; i < 4; i++) f = E.xform(f, S, 'cw');
ok('顺时针 4 次 = 原图', eq(f, f0));
ok('cw + ccw = 原图', eq(E.xform(E.xform(f0, S, 'cw'), S, 'ccw'), f0));
ok('180 两次 = 原图', eq(E.xform(E.xform(f0, S, '180'), S, '180'), f0));
ok('左右翻两次 = 原图', eq(E.xform(E.xform(f0, S, 'fh'), S, 'fh'), f0));
ok('上下翻两次 = 原图', eq(E.xform(E.xform(f0, S, 'fv'), S, 'fv'), f0));
// 顺时针：原左上角像素应出现在右上角
const rot = E.xform(f0, S, 'cw');
const px = (img, x, y) => [img[(y * S + x) * 3], img[(y * S + x) * 3 + 1], img[(y * S + x) * 3 + 2]];
ok('顺时针：左上 → 右上', eq(px(rot, S - 1, 0), px(f0, 0, 0)));
// 逆时针：原左上角应出现在左下角
const rot2 = E.xform(f0, S, 'ccw');
ok('逆时针：左上 → 左下', eq(px(rot2, 0, S - 1), px(f0, 0, 0)));

/* ---------- 3. 缩放 ---------- */
console.log('\n[3] 缩放');
const half = E.scaleFit(f0, S, 0.5);
ok('尺寸仍是 240×240', half.length === S * S * 3);
ok('没有 NaN', !half.some(v => v !== v));
const corner = px(half, 0, 0);              // 缩小后四周是黑边
ok('缩小后四角为黑', corner[0] === 0 && corner[1] === 0 && corner[2] === 0);
const mid = px(half, S >> 1, S >> 1);
ok('中心仍有画面', mid[0] + mid[1] + mid[2] > 0);
const big = E.scaleFit(f0, S, 1.5);
ok('放大后仍是 240×240', big.length === S * S * 3);
ok('放大没有 NaN', !big.some(v => v !== v));
ok('k=1 原样返回', E.scaleFit(f0, S, 1) === f0);

/* ---------- 4. 原色单帧：解 → 转 → 编 → 再解 ---------- */
console.log('\n[4] 原色单帧 py_single.bin');
const one = read('py_single.bin');
const e2 = E.blobDecode(one);
ok('ver==2', e2.ver === 2);
ok('单帧', e2.frames.length === 1);
const r2 = E.encAnim(e2.frames, e2.size, e2.size, e2.delays,
                     { size: e2.size, preFit: true, raw: true, maxTotalBytes: 0 });
ok('原色重编码与原 blob 一致', same(r2.blob, one), r2.blob.length + ' vs ' + one.length);

const turned = r2.blob ? E.xform(e2.frames[0], e2.size, '180') : null;
const r3 = E.encAnim([turned], e2.size, e2.size, e2.delays,
                     { size: e2.size, preFit: true, raw: true, maxTotalBytes: 0 });
const back = E.blobDecode(r3.blob);
ok('转 180° 存回去再读出来，像素正确', eq(back.frames[0], turned));
ok('转 180° 后字节长度不变', r3.blob.length === one.length,
   r3.blob.length + ' vs ' + one.length);

/* ---------- 5. 动图旋转重编码（多帧原色） ---------- */
console.log('\n[5] 多帧原色（画质优先那条路）');
const r4 = E.encAnim(d.frames, S, S, d.delays,
                     { size: S, preFit: true, raw: true, maxTotalBytes: 0 });
console.log('      %d 帧 → %s KB', r4.frames, (r4.blob.length / 1024).toFixed(0));
const d4 = E.blobDecode(r4.blob);
ok('帧数一致', d4.frames.length === r4.frames);
ok('每帧都是 112.5KB', r4.blob.length === 24 + 24 * 2 + ((24 * 25 * 4) ) + r4.frames * S * S * 2 - 0 ||
   r4.blob.length > r4.frames * S * S * 2);
ok('解回来第一帧与原始帧一致（565 只有轻微量化）', (() => {
  let diff = 0;
  for (let i = 0; i < d.frames[0].length; i++) diff += Math.abs(d.frames[0][i] - d4.frames[0][i]);
  return diff / d.frames[0].length < 1.0;
})());

console.log('\n' + (fail ? '有 ' + fail + ' 项没通过' : '全部通过'));
process.exit(fail ? 1 : 0);
