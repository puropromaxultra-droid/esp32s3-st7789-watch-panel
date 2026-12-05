// 从 www.h 抽出页面内联 <script> 做语法检查（node --check 用）
const fs = require('fs');
const path = require('path');

const f = path.join(__dirname, '..', '..', 'weather_clock', 'www.h');
const s = fs.readFileSync(f, 'utf8');
const m = s.match(/R"HTML\(([\s\S]*?)\)HTML"/);
if (!m) { console.error('提取 HTML 失败'); process.exit(1); }
const html = m[1];
// 取最后一个 <script>（第一个是 src="/enc.js"）
const all = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
if (!all.length) { console.error('没有内联 script'); process.exit(1); }
const js = all[all.length - 1][1];
const out = path.join(__dirname, 'www_inline.js');
fs.writeFileSync(out, js);
console.log('抽出 %d 字节 -> %s（共 %d 段 script）', js.length, out, all.length);
