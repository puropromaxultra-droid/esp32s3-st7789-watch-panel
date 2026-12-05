// 验证「画质优先（ver2 多帧原色）」这条路：头字段、帧数、每帧 115200 字节
const fs = require('fs');
const path = require('path');

const src = fs.readFileSync(path.join(__dirname, '..', '..', 'weather_clock', 'enc_js.h'), 'utf8');
eval(src.match(/R"ENC\(([\s\S]*?)\)ENC"/)[1]);
const ENC = globalThis.ENC;

const inp = process.argv[2], outp = process.argv[3] === '-' ? '' : process.argv[3];
const room = parseInt(process.argv[4] || '2000000', 10);
const d = ENC.gifDecode(new Uint8Array(fs.readFileSync(inp)));
const r = ENC.encAnim(d.frames, d.w, d.h, d.delays,
                      { size: 240, maxTotalBytes: room, raw: true });
const b = r.blob;
const u16 = o => b[o] | (b[o + 1] << 8);
const u32 = o => (b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0;
const frames = u16(10), data = u32(12), off = u32(20);
console.log('%s  ver=%d  %dx%d  帧=%d  data=%d（应 %d）  dataOff=%d  文件=%d B  预算=%d',
            path.basename(inp), u16(4), u16(6), u16(8), frames, data, frames * 240 * 240 * 2,
            off, b.length, room);
const okData = data === frames * 240 * 240 * 2;
const okVer = u16(4) === 2;
// 偏移表自洽 + 每帧都等于整帧长度
const oa = (24 + frames * 2 + 3) & ~3;
let okOff = u32(oa) === 0;
for (let i = 0; i < frames; i++) if (u32(oa + (i + 1) * 4) - u32(oa + i * 4) !== 115200) okOff = false;
if (u32(oa + frames * 4) !== data) okOff = false;
console.log('ver2=%s  data 长度=%s  偏移表=%s  延时前 4: %s',
            okVer, okData, okOff, [0, 1, 2, 3].map(i => u16(24 + i * 2)).join(','));
if (outp && okVer && okData && okOff) { fs.writeFileSync(outp, Buffer.from(b)); console.log('写入', outp); }
else if (outp) { console.log('★ 校验没过，不写文件'); process.exitCode = 1; }
