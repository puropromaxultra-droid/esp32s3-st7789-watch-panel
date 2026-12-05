// 调试：打印 GIF 块结构
const fs = require('fs');
const b = new Uint8Array(fs.readFileSync(process.argv[2]));
console.log('size', b.length, 'sig', String.fromCharCode(b[0], b[1], b[2], b[3], b[4], b[5]));
let p = 6;
const sw = b[p] | (b[p + 1] << 8); p += 2;
const sh = b[p] | (b[p + 1] << 8); p += 2;
const pk = b[p++], bgi = b[p++], asp = b[p++];
console.log('screen', sw, sh, 'packed', pk.toString(16), 'bgi', bgi, 'aspect', asp);
if (pk & 0x80) { const n = 1 << ((pk & 7) + 1); console.log('GCT', n, 'colors'); p += n * 3; }
let guard = 0;
while (p < b.length && guard++ < 40) {
  const start = p;
  const blk = b[p++];
  if (blk === 0x21) {
    const lab = b[p++];
    let total = 0;
    for (;;) { const n = b[p++]; if (!n) break; total += n; p += n; }
    console.log('EXT label', lab.toString(16), 'at', start, 'bytes', total);
  } else if (blk === 0x2C) {
    const fx = b[p] | (b[p + 1] << 8), fy = b[p + 2] | (b[p + 3] << 8);
    const fw = b[p + 4] | (b[p + 5] << 8), fh = b[p + 6] | (b[p + 7] << 8);
    p += 8;
    const ip = b[p++];
    let lctN = 0;
    if (ip & 0x80) { lctN = 1 << ((ip & 7) + 1); p += lctN * 3; }
    const mc = b[p++];
    let total = 0;
    for (;;) { const n = b[p++]; if (!n) break; total += n; p += n; }
    console.log('IMG', fw, 'x', fh, '@', fx, fy, 'lct', lctN, 'minCode', mc, 'data', total, 'at', start);
  } else if (blk === 0x3B) { console.log('TRAILER at', start); break; }
  else { console.log('UNKNOWN', blk.toString(16), 'at', start); break; }
}
