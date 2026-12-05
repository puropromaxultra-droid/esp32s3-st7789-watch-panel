// ============================================================
// test_enc.js —— 拿固件里那份 enc_js.h 的 JS 直接跑，输出 blob 给
//                tools/webtest/cmp_blob.py 和 Python 版对拍
//
// 用法： node test_enc.js <in.gif> <out.bin>
// ============================================================
const fs = require('fs');
const path = require('path');

const HDR = path.join(__dirname, '..', '..', 'weather_clock', 'enc_js.h');
const src = fs.readFileSync(HDR, 'utf8');
const m = src.match(/R"ENC\(([\s\S]*?)\)ENC"/);
if (!m) { console.error('从 enc_js.h 提取 JS 失败'); process.exit(1); }
eval(m[1]);                                   // 定义 globalThis.ENC
const ENC = globalThis.ENC;
if (!ENC) { console.error('ENC 未定义'); process.exit(1); }

const inp = process.argv[2], outp = process.argv[3];
if (!inp) { console.error('用法: node test_enc.js <in.gif> [out.bin]'); process.exit(1); }

const gif = new Uint8Array(fs.readFileSync(inp));
const t0 = Date.now();
const d = ENC.gifDecode(gif);
const t1 = Date.now();
console.log('解码 %s: %dx%d  %d 帧  %dms', path.basename(inp), d.w, d.h, d.frames.length, t1 - t0);
console.log('延时前 8:', d.delays.slice(0, 8).join(','));

const r = ENC.encAnim(d.frames, d.w, d.h, d.delays, { size: 240, maxFrameBytes: 34 * 1024 });
const t2 = Date.now();
const frames = (r.blob[10] | (r.blob[11] << 8));
const dataBytes = (r.blob[12] | (r.blob[13] << 8) | (r.blob[14] << 16) | (r.blob[15] << 24)) >>> 0;
const dataOff = (r.blob[20] | (r.blob[21] << 8) | (r.blob[22] << 16) | (r.blob[23] << 24)) >>> 0;
const crc = (r.blob[16] | (r.blob[17] << 8) | (r.blob[18] << 16) | (r.blob[19] << 24)) >>> 0;
console.log('编码 %s  帧 %d  data %d  dataOff %d  crc %s  文件 %d B  %dms',
            r.note, frames, dataBytes, dataOff, crc.toString(16).toUpperCase().padStart(8, '0'),
            r.blob.length, t2 - t1);

if (outp) { fs.writeFileSync(outp, Buffer.from(r.blob)); console.log('写入', outp); }
