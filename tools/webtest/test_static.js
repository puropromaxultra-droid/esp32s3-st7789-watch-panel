// ============================================================
// test_static.js —— 验证「静态图 → ver2 原色 blob」这条路径
//   取第一帧（GIF 或单帧 PNG 都行）→ ENC.encStatic → .bin
//   同时 dump 缩放后的 RGB，供 cmp_scale.py 和 PIL 比对缩放质量
//
// 用法： node test_static.js <in.gif|in.png> <out.bin> [out.rgb]
// ============================================================
const fs = require('fs');
const path = require('path');

const src = fs.readFileSync(path.join(__dirname, '..', '..', 'weather_clock', 'enc_js.h'), 'utf8');
const m = src.match(/R"ENC\(([\s\S]*?)\)ENC"/);
if (!m) { console.error('提取 JS 失败'); process.exit(1); }
eval(m[1]);
const ENC = globalThis.ENC;

const inp = process.argv[2], outp = process.argv[3], rgbp = process.argv[4];
const d = ENC.gifDecode(new Uint8Array(fs.readFileSync(inp)));
const r = ENC.encStatic(d.frames[0], d.w, d.h, { size: 240, fit: 'cover' });
console.log('静态 %dx%d -> blob %d B  %s', d.w, d.h, r.blob.length, r.note);
fs.writeFileSync(outp, Buffer.from(r.blob));
if (rgbp) {
  const rgb = ENC.fitRGBA(d.frames[0], d.w, d.h, 240, 'cover');
  fs.writeFileSync(rgbp, Buffer.from(rgb));
  console.log('RGB dump', rgb.length, 'B ->', rgbp);
}
