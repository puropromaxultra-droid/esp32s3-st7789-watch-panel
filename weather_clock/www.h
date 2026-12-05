// ============================================================
// www.h —— 手机端播放页（编译进 flash，不占 RAM）
//
// 两个页签：
//   音乐：选歌 → 浏览器 decodeAudioData 解码 → OfflineAudioContext 重采样到 31250Hz
//         单声道 → Int16 → 按 32KB 分块 POST /pcm → 板子写 U5 环形缓冲。
//   ★ 背压靠 TCP 窗口：板子缓冲满时 /pcm 不返回，fetch 就挂住，发送自然降速。
//
//   相册：选图 / GIF → /enc.js（enc_js.h 里的那套纯 JS 转码）→ GIFB blob
//         → /upslot /upbegin /updata /upend /upadd → U5 内容区 + 索引
//         → 回到 GIF 页长按 A / B 就能看到。全程不需要电脑、不需要 USB 线。
//
// ★ 相册这条路上板子只当 U 盘：解码、缩放、量化、RLE 全是手机干的。
// ============================================================
#pragma once
#include <Arduino.h>

static const char WS_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="zh-CN"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0b0e12">
<title>CLOCK · MUSIC</title>
<style>
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
body{margin:0;padding:18px;background:#0b0e12;color:#e8eef5;
 font:16px/1.55 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;
 display:flex;min-height:100vh;align-items:center;justify-content:center}
#app{width:100%;max-width:430px}
h1{font-size:13px;letter-spacing:.3em;color:#5ad1e6;margin:0 0 14px;font-weight:700}
.tabs{display:flex;gap:8px;margin-bottom:12px}
.tabs button{flex:1;padding:10px 0;border:0;border-radius:12px;background:#131920;color:#77899c;
 font-size:14px;font-weight:650;font-family:inherit;cursor:pointer}
.tabs button.on{background:#1b2530;color:#5ad1e6}
.card{background:#131920;border:1px solid #1e2731;border-radius:20px;padding:20px}
.ttl{font-size:18px;font-weight:650;margin:0 0 3px;word-break:break-all;line-height:1.35}
.sub{color:#77899c;font-size:12px;margin:0 0 16px;word-break:break-all}
.pg{height:6px;background:#1b232d;border-radius:3px;overflow:hidden}
.pg>i{display:block;height:100%;width:0;background:linear-gradient(90deg,#2f8feb,#5ad1e6);
 border-radius:3px;transition:width .25s}
.meta{display:flex;justify-content:space-between;font-size:11px;color:#65788b;margin-top:7px;
 font-variant-numeric:tabular-nums}
label.file{display:block;padding:15px;margin-top:16px;border:1.5px dashed #2a3644;
 border-radius:14px;text-align:center;color:#8b9dae;cursor:pointer;font-size:14px}
label.file:active{background:#161d25}
input[type=file]{display:none}
.row{display:flex;gap:9px;margin-top:14px}
button{flex:1;padding:13px 0;border:0;border-radius:13px;background:#1f6feb;color:#fff;
 font-size:15px;font-weight:650;font-family:inherit;cursor:pointer;transition:opacity .15s}
button:active{opacity:.7}
button:disabled{opacity:.35}
button.gh{background:#1a222c;color:#bccbd8}
.vol{display:flex;align-items:center;gap:12px;margin-top:16px;font-size:12px;color:#65788b}
.vol input{flex:1;accent-color:#5ad1e6}
#log,#alog{font-size:12px;color:#7d8f9f;margin-top:14px;min-height:17px}
#log.err,#alog.err{color:#ff7a6b}
.item{display:flex;align-items:center;gap:10px;padding:9px 0;border-top:1px solid #1a222c;font-size:13px}
.item:first-child{border-top:0}
.item .ii{flex:1;min-width:0;color:#c6d3df;word-break:break-all}
.item .ii b{color:#5ad1e6;font-weight:700}
.item .nm{color:#65788b;font-size:11px;margin-left:6px}
.item .del{flex:0 0 auto;padding:6px 9px;border-radius:9px;background:#2a1c1c;color:#ff8a7a;
 font-size:12px;font-weight:600}
.empty{color:#65788b;font-size:13px;padding:12px 0}
#afree{color:#65788b;font-size:11px;margin:0 0 6px;font-variant-numeric:tabular-nums}
.bar2{height:4px;background:#1b232d;border-radius:2px;overflow:hidden;margin:0 0 10px}
.bar2>i{display:block;height:100%;width:0;background:linear-gradient(90deg,#2f8feb,#5ad1e6)}
.item .mv{flex:0 0 auto;padding:6px 9px;border-radius:9px;background:#16242c;color:#5ad1e6;
 font-size:12px;font-weight:600}
.ed{border-top:1px solid #1a222c;padding:13px 0 3px;margin-top:2px}
.ed canvas{display:block;width:100%;max-width:236px;margin:0 auto 11px;border-radius:12px;
 background:#000;image-rendering:pixelated}
.erow{display:flex;gap:7px;margin-bottom:7px}
.erow button{flex:1;padding:10px 0;border-radius:11px;background:#1a222c;color:#c6d3df;font-size:13px}
.erow button.ok{background:#1f6feb;color:#fff}
.edinfo{font-size:11px;color:#65788b;text-align:center;margin:0 0 9px;font-variant-numeric:tabular-nums}
.chk{display:flex;align-items:center;gap:8px;margin-top:12px;font-size:12px;color:#8b9dae}
.chk input{width:16px;height:16px;accent-color:#5ad1e6;flex:0 0 auto}
.chk span{flex:1;line-height:1.4}
</style></head><body>
<div id="app">
<h1>CLOCK</h1>
<div class="tabs">
  <button id="tMusic" class="on">音乐</button>
  <button id="tAlbum">相册</button>
</div>

<div id="pgMusic">
<div class="card">
  <p class="ttl" id="ttl">还没有选歌</p>
  <p class="sub" id="sub">支持 mp3 / m4a / flac / wav / ogg</p>
  <div class="pg"><i id="bar"></i></div>
  <div class="meta"><span id="t1">00:00</span><span id="t2">--:--</span></div>
  <label class="file" for="f" id="lb">点这里选一首歌</label>
  <input type="file" id="f" accept="audio/*">
  <div class="row">
    <button id="bPlay">播放</button>
    <button id="bPause" class="gh">暂停</button>
    <button id="bStop" class="gh">停止</button>
  </div>
  <div class="vol"><span>音量</span><input type="range" id="vol" min="0" max="100" value="55"><span id="vnum">55</span></div>
  <div id="log">就绪 · v5 · 31.25kHz</div>
</div>
</div>

<div id="pgAlbum" hidden>
<div class="card">
  <p class="ttl">屏幕里放什么</p>
  <p class="sub">选照片或 GIF，手机上转好直接推进时钟。点列表里的「调整」能改顺序、转方向、缩放、删。</p>
  <div class="pg"><i id="abar"></i></div>
  <label class="file" for="af" id="alb">点这里选图 / 动图（可多选）</label>
  <input type="file" id="af" accept="image/*" multiple>
  <label class="chk"><input type="checkbox" id="rawq"><span>画质优先：颜色一个都不压（每帧 112KB，动图的帧数会被砍）</span></label>
  <div id="alog">等待选择</div>
  <div style="margin-top:18px">
    <p id="afree">—</p>
    <div class="bar2"><i id="afb"></i></div>
    <div id="alist"></div>
  </div>
</div>
</div>
</div>
<script>
var $=function(s){return document.querySelector(s)};
var VER=9;   // 9: 首页/enc.js 走 gzip（12K/9K），推流时不再把发送通道打死
function tick(){return new Promise(function(r){setTimeout(r,30)})}

/* ★ 转码脚本（20KB）改成用到才加载。
   原来它是跟首页一起拉的，冷启动要连发 28KB(首页) + 20KB(enc.js) 两笔大响应，
   而手机那头往往还在推流 —— 两笔大 TX 和推流撞车正是「网站打不开」的现场。
   现在首页只有 28KB，进相册动手时才拉 enc.js。 */
var _encP=null;
function ENCload(){
  if(!_encP){
    _encP=new Promise(function(res,rej){
      var s=document.createElement('script');
      s.src='/enc.js';
      s.onload=function(){res(1)};
      s.onerror=function(){rej(new Error('enc.js 加载失败'))};
      document.head.appendChild(s);
    });
  }
  return _encP;
}

/* ★ 页面被切到后台（息屏 / 切 App / 开了新标签页）就先停推 6 秒。
   原因：另一页要打开时，这边还在往板子灌 64KB，板子的 lwIP 会整条卡死
   （send 永远 EAGAIN，连 FIN 都发不出去）—— 表现就是「网页打不开了」。
   6 秒足够另一页把首页拉完；音乐不会断，环形区里存着 4MB ≈ 65 秒。 */
var hideT=0;
document.addEventListener('visibilitychange',function(){
  if(document.hidden) hideT=Date.now()+6000;
});

/* ==================== 页签 ==================== */
function tab(which){
  var m=which==='music';
  $('#pgMusic').hidden=!m; $('#pgAlbum').hidden=m;
  $('#tMusic').className=m?'on':''; $('#tAlbum').className=m?'':'on';
  if(!m) loadAlbum();
}
$('#tMusic').onclick=function(){tab('music')};
$('#tAlbum').onclick=function(){tab('album')};

/* ==================== 音乐 ==================== */
var SR=31250, pcm=null, fname='', off=0, running=false, paused=false, total=0;

/* ★ 保活：循环播一段 0.05 秒的静音 <audio>，让浏览器把页面当成「正在放媒体」。
   不这么做的话手机一息屏 / 切到别的 App，页面 JS 就被节流成 1 秒 1 拍，
   推流速度直接掉到播放速度以下，然后就是「推送中断」。
   这段 base64 是 8kHz / 8bit / 单声道静音 WAV（44 字节头 + 400 字节 0x80），
   音量故意留 1（不是 muted）—— muted 的媒体浏览器不当数，起不到保活作用。 */
var KEEP_SRC='data:audio/wav;base64,UklGRrQBAABXQVZFZm10IBAAAAABAAEAQB8AAEAfAAABAAgAZGF0YZABAACAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICA';
var keepAudio=null;
function keepAlive(on){
  try{
    if(on){
      if(!keepAudio){ keepAudio=new Audio(KEEP_SRC); keepAudio.loop=true; keepAudio.volume=1; }
      var p=keepAudio.play(); if(p&&p.catch) p.catch(function(){});
    } else if(keepAudio){ keepAudio.pause(); }
  }catch(e){}
}

function fmt(sec){
  sec=Math.max(0,Math.floor(sec));
  return ('0'+Math.floor(sec/60)).slice(-2)+':'+('0'+(sec%60)).slice(-2);
}
function log(m,err){var e=$('#log');e.textContent=m;e.className=err?'err':'';}

$('#f').addEventListener('change', async function(e){
  var f=e.target.files[0]; if(!f) return;
  fname=f.name; $('#lb').textContent=f.name; $('#ttl').textContent=f.name;
  pcm=null; off=0; total=0; setBtns();
  try{
    log('读取文件…');
    var ab=await f.arrayBuffer();
    log('解码中…');
    var AC=window.AudioContext||window.webkitAudioContext;
    var ac=new AC();
    var abuf=await ac.decodeAudioData(ab);
    ac.close();
    var n=Math.max(1,Math.round(abuf.duration*SR));
    log('重采样到 '+(SR/1000)+'kHz（'+abuf.duration.toFixed(1)+' 秒）…');
    var oc=new OfflineAudioContext(1,n,SR);
    var src=oc.createBufferSource();
    src.buffer=abuf; src.connect(oc.destination); src.start();
    var out=await oc.startRendering();
    var ch=out.getChannelData(0);
    // ★ 有些手机会悄悄把 OfflineAudioContext 的采样率钳到 44.1k/48k（不报错）。
    //   那样推上去的就不是 SR 点的音频 ⇒ 板上按 31250 放会变慢、变调。
    //   这里当场校验，钳住了就自己用线性插值重采一遍。
    if (Math.abs(out.sampleRate-SR)>1){
      log('浏览器钳到 '+out.sampleRate+'Hz，本地重采样…');
      var ratio=out.sampleRate/SR, m=Math.max(1,Math.floor(ch.length/ratio));
      var r=new Float32Array(m);
      for(var k=0;k<m;k++){
        var x=k*ratio, i0=Math.floor(x), f=x-i0;
        var a=ch[i0]||0, b=ch[i0+1]!==undefined?ch[i0+1]:a;
        r[k]=a+(b-a)*f;
      }
      ch=r;
    }
    pcm=new Int16Array(ch.length);
    for(var i=0;i<ch.length;i++){
      var v=ch[i]; v=v<-1?-1:(v>1?1:v);
      pcm[i]=v<0?v*32768:v*32767;
    }
    total=pcm.byteLength;
    $('#t2').textContent=fmt(ch.length/SR);
    $('#sub').textContent=(total/1048576).toFixed(1)+' MB · '+(SR/1000)+'kHz 单声道 · v'+VER;
    log('就绪，点「播放」推给时钟');
    setBtns();
  }catch(err){
    log('失败：'+(err&&err.message||err),1);
  }
});

function setBtns(){
  $('#bPlay').disabled = !pcm || running;
  $('#bPause').disabled = !running;
  $('#bStop').disabled = !running;
}

async function push(){
  running=true; paused=false; setBtns();
  keepAlive(true);                        // 开始推流：先让页面进「媒体播放」状态
  $('#log').textContent='连接时钟…';
  try{
    await fetch('/start?len='+total+'&name='+encodeURIComponent(fname));
  }catch(e){ log('连不上时钟',1); running=false; setBtns(); return; }

  $('#log').textContent='推流中…';
  // 64KB 一块 = 2.1 秒音频。★ 为什么从 32KB 加上来：手机每个 POST 都是新 TCP 连接，
  // 建连 + 慢启动 + AP 的 DTIM 等待是固定开销，摊到 32KB 上要吃掉三成带宽。
  // 实测同一块板子 32KB→128KB/s、64KB→156KB/s，连接数还少一半，掉线概率跟着降。
  var CH=65536, slow=0, zero=0;
  while(off<total && running){
    if(paused){ await new Promise(r=>setTimeout(r,150)); continue; }
    if(Date.now()<hideT){ await new Promise(r=>setTimeout(r,300)); continue; }   // ★ 页面在后台：先让一让
    var end=Math.min(off+CH,total);
    var body=new Uint8Array(pcm.buffer,pcm.byteOffset+off,end-off);
    var t0=Date.now();
    // 网络抖一下不该整首歌停掉：同一块最多重试 3 次。off 没推进，重发的是同一段，
    // 板子顶多多收一点（听感上是重复零点几秒），比中断强得多。
    var ok=false, why='', wrote=-1;
    for(var k=0;k<3 && running;k++){
      try{
        var r=await fetch('/pcm',{method:'POST',body:body});
        if(!r.ok) throw new Error('HTTP '+r.status);   // 404 往往就是协议错乱，能救回来
        var txt=await r.text();
        if(txt.indexOf('OK')!==0) throw new Error(txt||'bad resp');
        var p=txt.split(' ');
        if(p.length>1){ var wv=parseInt(p[1],10); if(!isNaN(wv)&&wv>=0) wrote=wv; }
        ok=true; break;
      }catch(e){
        why=(e&&e.message||e)+'';
        await new Promise(function(r2){setTimeout(r2,250+k*450)});
      }
    }
    if(!ok){ log('推送中断（'+why+'）· 同一块重试 3 次仍失败',1); break; }
    if(!running) break;
    var dt=Date.now()-t0;
    // ★ 板子回的是「实际写进去多少字节」：它中途被暂停 / 卡住时只丢掉没写成的尾巴，
    //   这里照数推进，不会整块 2 秒凭空消失。老固件回纯 OK（没数字）→ 按整块算。
    if(wrote===0){
      if(++zero>=10){ log('时钟一直没收下数据（可能已停止播放）',1); break; }
      $('#log').textContent='缓冲满，等播放跟上…';
      await new Promise(function(r3){setTimeout(r3,300)});
      continue;                                  // 不推进 off，下一圈重发这一块
    }
    zero=0;
    if(dt>900){ slow=1; $('#log').textContent='缓冲中…'; }
    else if(slow){ slow=0; $('#log').textContent='推流中…'; }
    off=(wrote>=0 && wrote<end-off)?(off+wrote):end;
    $('#bar').style.width=(off/total*100)+'%';
    $('#t1').textContent=fmt(off/SR);
    // ★ 这里原来 await 一个 setTimeout(0)。页面一切到后台（切 App / 息屏），
    //   浏览器会把定时器节流到 1 秒一次 → 每块白等 1 秒 → 直接慢于播放速度。
    //   改用微任务让出，不受定时器节流影响。
    await Promise.resolve();
  }
  if(off>=total){
    try{ await fetch('/eos'); }catch(e){}
    log('发送完毕，时钟还在放最后几十秒');
  }
  keepAlive(false);
  running=false; setBtns();
}

$('#bPlay').onclick=function(){ if(pcm&&!running) push(); };
$('#bPause').onclick=async function(){
  paused=!paused;
  $('#bPause').textContent=paused?'继续':'暂停';
  $('#log').textContent=paused?'已暂停（时钟缓冲放完就停）':'继续推流';
  try{ await fetch('/ctl?c='+(paused?'pause':'resume')); }catch(e){}
};
$('#bStop').onclick=async function(){
  running=false; off=0; paused=false; $('#bPause').textContent='暂停';
  keepAlive(false);
  $('#bar').style.width='0'; $('#t1').textContent='00:00';
  try{ await fetch('/ctl?c=stop'); }catch(e){}
  log('已停止'); setBtns();
};
$('#vol').oninput=function(){
  var v=this.value; $('#vnum').textContent=v;
  fetch('/ctl?c=vol&v='+v).catch(function(){});
};

/* ==================== 相册 ==================== */
// ★ 内容区上限和固件 ALB_DATA_MAX 一致（0x7FF000）。改那边记得改这里。
//   2~6MB 是音乐的环形缓冲，内容区要绕开它 —— 算「总容量」时也得减掉。
var ALB_DATA_MIN=0x10000, ALB_RING_MIN=0x200000, ALB_RING_MAX=0x600000,
    ALB_MAX_BYTES=0x7FF000;
var ALB_TOTAL=(ALB_RING_MIN-ALB_DATA_MIN)+(ALB_MAX_BYTES-ALB_RING_MAX);
var upBusy=false, albCap=0, albEnd=0, albItems=[], albFree=0;
function alog(m,err){var e=$('#alog');e.textContent=m;e.className=err?'err':'';}

function loadAlbum(){
  closeEd();
  fetch('/album').then(function(r){return r.json()}).then(function(j){
    albCap=j.cap||0; albEnd=j.end||0; albItems=j.items||[]; albFree=j.free||0;
    var box=$('#alist'); box.innerHTML='';
    if(!j.ok) box.innerHTML='<div class="empty">外挂 flash 没应答</div>';
    else if(!j.n) box.innerHTML='<div class="empty">板子里还没有内容</div>';
    for(var i=0;i<albItems.length;i++){
      (function(it){
        var d=document.createElement('div'); d.className='item';
        var ii=document.createElement('div'); ii.className='ii';
        ii.innerHTML='<b>#'+(it.i+1)+'</b> '+(it.k?'动图':'图片')+' · '+it.f+' 帧 · '+
                     (it.b/1048576).toFixed(2)+'MB'+(it.nm?'<span class="nm">'+it.nm+'</span>':'');
        var mv=document.createElement('button'); mv.className='mv'; mv.textContent='调整';
        mv.onclick=function(){ openEd(it.i,d); };
        var b=document.createElement('button'); b.className='del'; b.textContent='删';
        b.onclick=function(){ delItem(it.i); };
        d.appendChild(ii); d.appendChild(mv); d.appendChild(b); box.appendChild(d);
      })(albItems[i]);
    }
    var used=Math.max(0,ALB_TOTAL-albFree);
    $('#afree').textContent='剩 '+(albFree/1048576).toFixed(2)+'MB / 共 '+
      (ALB_TOTAL/1048576).toFixed(2)+'MB · 已用 '+(used/1048576).toFixed(2)+'MB · '+
      j.n+' 条（上限 '+j.max+'）· 板载 RAM '+Math.round((j.heap||0)/1024)+'KB';
    $('#afb').style.width=(ALB_TOTAL?Math.min(100,used/ALB_TOTAL*100):0)+'%';
  }).catch(function(e){ alog('读列表失败：'+e.message,1); });
}

function delItem(i){
  if(!confirm('删掉第 '+(i+1)+' 条？')) return;
  fetch('/del?i='+i).then(function(r){return r.text()}).then(function(t){
    if(t.charAt(0)!=='O'){ alog('删除失败：'+t,1); return; }
    alog('已删除'); loadAlbum();
  });
}

/* ---------- 单条调整：顺序 / 转方向 / 缩放 ----------
   原来只有 PC 上的 album.py 能 mv、网页只能删。这里补上：
   板子里存的是转码后的 blob，原图早就没了 —— 所以先把 blob 读回来
   还原成像素（ENC.blobDecode），改完再编回去，覆盖同一条。 */
var ed=null;

function closeEd(){
  if(!ed) return;
  if(ed.host && ed.host.parentNode) ed.host.parentNode.removeChild(ed.host);
  ed=null;
}
function hex(n){ return (n>>>0).toString(16).toUpperCase(); }

async function openEd(i, itemEl){
  if(upBusy) return;
  if(ed && ed.i===i){ closeEd(); return; }
  closeEd();
  try{ await ENCload(); }catch(e){ alog('转码脚本加载失败，检查 WiFi',1); return; }
  var box=document.createElement('div'); box.className='ed';
  box.innerHTML=
    '<canvas id="ecv" width="240" height="240"></canvas>'+
    '<div class="edinfo" id="ei">读取中…</div>'+
    '<div class="erow"><button data-x="up">↑ 上移</button><button data-x="dn">↓ 下移</button></div>'+
    '<div class="erow"><button data-x="ccw">⟲ 左转</button><button data-x="cw">⟳ 右转</button>'+
      '<button data-x="180">转 180°</button></div>'+
    '<div class="erow"><button data-x="fh">⇋ 左右翻</button><button data-x="fv">⇵ 上下翻</button></div>'+
    '<div class="erow"><button data-x="zo">－ 缩小</button><button data-x="rst">还原</button>'+
      '<button data-x="zi">＋ 放大</button></div>'+
    '<div class="erow"><button class="ok" data-x="save">保存</button>'+
      '<button data-x="cancel">取消</button></div>';
  itemEl.parentNode.insertBefore(box, itemEl.nextSibling);
  if(box.scrollIntoView) box.scrollIntoView({block:'nearest'});
  ed={ i:i, host:box };
  box.addEventListener('click', function(ev){
    var n=ev.target;
    while(n && n!==box && n.tagName!=='BUTTON') n=n.parentNode;
    if(!n || n===box) return;
    var x=n.getAttribute('data-x');
    if(x) edAct(x);
  });
  try{
    var r=await fetch('/alget?i='+i);
    if(!r.ok) throw new Error('HTTP '+r.status);
    var d=ENC.blobDecode(new Uint8Array(await r.arrayBuffer()));
    if(!ed || ed.i!==i) return;        // 等数据的功夫用户已经切走了
    ed.S=d.size; ed.orig=d.frames; ed.delays=d.delays; ed.ver=d.ver;
    ed.rot=0; ed.fh=false; ed.fv=false; ed.k=1;
    ed.room=(albItems[i] && albItems[i].r) || 0;
    ed.frames=d.frames;
    paintEd();
  }catch(err){
    var e2=box.querySelector('#ei');
    if(e2) e2.textContent='读不回来：'+(err&&err.message||err);
  }
}

async function edAct(x){
  if(!ed || !ed.orig) return;
  if(x==='cancel'){ closeEd(); return; }
  if(x==='save'){ saveEd(); return; }
  if(x==='up' || x==='dn'){ moveItem(ed.i, x==='up' ? -1 : 1); return; }
  if(x==='rst'){ ed.rot=0; ed.fh=false; ed.fv=false; ed.k=1; }
  else if(x==='cw')  ed.rot=(ed.rot+1)&3;
  else if(x==='ccw') ed.rot=(ed.rot+3)&3;
  else if(x==='180') ed.rot=(ed.rot+2)&3;
  else if(x==='fh')  ed.fh=!ed.fh;
  else if(x==='fv')  ed.fv=!ed.fv;
  else if(x==='zi' || x==='zo'){
    var nk=ed.k*(x==='zi'?1.25:0.8);
    nk=Math.min(3,Math.max(0.4,Math.round(nk*100)/100));
    if(Math.abs(nk-ed.k)<0.001) return;
    ed.k=nk;
  }
  var e2=$('#ei'); if(e2) e2.textContent='处理中…';
  await tick();
  rebuild(); paintEd();
}

// ★ 每次变换都从「原图 + 累积的变换参数」重算，不在上次结果上叠 ——
//   否则反复缩放会一次次丢精度（240 屏只有 565，掉一次就回不来）。
function rebuild(){
  var S=ed.S, rot=((ed.rot%4)+4)%4, out=[];
  for(var i=0;i<ed.orig.length;i++){
    var f=ed.orig[i];
    if(ed.fh) f=ENC.xform(f,S,'fh');
    if(ed.fv) f=ENC.xform(f,S,'fv');
    for(var q=0;q<rot;q++) f=ENC.xform(f,S,'cw');
    if(Math.abs(ed.k-1)>0.001) f=ENC.scaleFit(f,S,ed.k);
    out.push(f);
  }
  ed.frames=out;
}

function paintEd(){
  var cv=$('#ecv'); if(!cv || !ed || !ed.frames) return;
  var S=ed.S;
  if(cv.width!==S){ cv.width=S; cv.height=S; }
  var cx=cv.getContext('2d');
  var img=cx.createImageData(S,S), f=ed.frames[0], d=img.data;
  for(var j=0,k=0;j<S*S;j++,k+=3){
    d[j*4]=f[k]; d[j*4+1]=f[k+1]; d[j*4+2]=f[k+2]; d[j*4+3]=255;
  }
  cx.putImageData(img,0,0);
  var m=[S+'×'+S, ed.frames.length+' 帧', '缩放 '+Math.round(ed.k*100)+'%'];
  if(ed.rot || ed.fh || ed.fv) m.push('已旋转/翻转');
  if(ed.frames.length>1) m.push('预览第 1 帧');
  var e2=$('#ei'); if(e2) e2.textContent=m.join(' · ');
}

function moveItem(i,d){
  fetch('/almv?i='+i+'&d='+d).then(function(r){return r.text()}).then(function(t){
    if(t.charAt(0)!=='O'){ alog('调顺序失败：'+t,1); return; }
    alog('顺序已更新（GIF 页长按切换就是新顺序）'); loadAlbum();
  }).catch(function(e){ alog('调顺序失败：'+e.message,1); });
}

async function saveEd(){
  if(!ed || !ed.orig || upBusy) return;
  var e=ed, S=e.S, it=albItems[e.i];
  if(!it){ alog('这条已经不在列表里了',1); return; }
  upBusy=true;
  var btns=e.host.querySelectorAll('button');
  for(var q=0;q<btns.length;q++) btns[q].disabled=true;
  try{
    alog('重新编码…'); await tick();
    var lim=albCap>4096 ? Math.min(34*1024, albCap-1024) : 34*1024;
    // 不预设总预算：先看「原样存」要多大，再决定放哪（避免无谓抽帧）
    var isRaw=(e.ver>=2);
    var res=ENC.encAnim(e.frames, S, S, e.delays,
                        {size:S, preFit:true, raw:isRaw, maxFrameBytes:lim, maxTotalBytes:0});
    var blob=res.blob, note=res.note;

    // 原色动图可能一旋转就几 MB：装不下就自动换压缩格式（颜色会有损，总比存不进去强）
    if(blob.length>e.room && blob.length>albFree && isRaw){
      alog('原色装不下，改用压缩格式…'); await tick();
      res=ENC.encAnim(e.frames, S, S, e.delays,
                      {size:S, preFit:true, raw:false, maxFrameBytes:lim, maxTotalBytes:albFree});
      blob=res.blob; note=res.note+'（空间不足，已压缩）';
    }
    if(blob.length>e.room && blob.length>albFree)
      throw new Error('空间不够：这条要 '+(blob.length/1048576).toFixed(2)+
                      'MB，只剩 '+(albFree/1048576).toFixed(2)+'MB。先删几条再试');

    var addr;
    if(blob.length<=e.room){
      addr=hex(it.o);
      alog('原地覆盖 '+(blob.length/1024).toFixed(0)+'KB…');
    }else{
      var rr=await fetch('/upslot?len='+blob.length+'&repl=1'), tt=await rr.text();
      if(tt.indexOf('OK')!==0) throw new Error(tt);
      addr=tt.split(' ')[1];
      alog('写到新位置 '+(blob.length/1048576).toFixed(2)+'MB…');
    }
    await writeBlob(addr, blob);

    var r3=await fetch('/alrepl?i='+e.i+'&addr='+addr), t3=await r3.text();
    if(t3.charAt(0)!=='O') throw new Error('记索引失败 '+t3);

    upBusy=false;
    alog('✓ 已保存 · '+note);
    loadAlbum();
  }catch(err){
    upBusy=false;
    for(var q2=0;q2<btns.length;q2++) btns[q2].disabled=false;
    alog('保存失败：'+(err&&err.message||err),1);
  }
}

// 图片 → ImageBitmap（Safari 老版本没有 createImageBitmap，退回 <img>）
function imgBitmap(f){
  if(window.createImageBitmap){
    return createImageBitmap(f).catch(function(){ return imgFallback(f); });
  }
  return imgFallback(f);
}
function imgFallback(f){
  return new Promise(function(res,rej){
    var img=new Image(), u=URL.createObjectURL(f);
    img.onload=function(){ URL.revokeObjectURL(u); res(img); };
    img.onerror=function(){ URL.revokeObjectURL(u); rej(new Error('这个格式浏览器解不了（iPhone 的 HEIC 请先转成 JPG）')); };
    img.src=u;
  });
}

// 一个文件 → GIFB blob
async function encFile(f){
  await ENCload();                    // ★ 转码脚本按需拉（首次选图会多等 0.2 秒）
  var isGif=/gif$/i.test(f.type||'') || /\.gif$/i.test(f.name);
  if(isGif){
    alog('解码 GIF…'); await tick();
    var u=new Uint8Array(await f.arrayBuffer());
    var d=ENC.gifDecode(u);
    alog('转码 '+d.frames.length+' 帧…'); await tick();
    // 单帧上限取「板子帧缓冲」和 34KB 里的小者：缓冲是按全专辑最大帧预留的，
    // 超了那条能传进去但播不了（要拔插 USB 复位才重新分配）。
    var lim=albCap>4096?Math.min(34*1024,albCap-1024):34*1024;
    var room=ALB_MAX_BYTES-Math.min(ALB_MAX_BYTES,albEnd)-65536;
    if(room<131072) throw new Error('内容区放不下了：先删几条再传');
    var a=ENC.encAnim(d.frames,d.w,d.h,d.delays,
                      {size:240,maxFrameBytes:lim,maxTotalBytes:room,
                       raw:$('#rawq').checked});
    return {blob:a.blob, note:a.note};
  }
  alog('解码图片…'); await tick();
  var bmp=await imgBitmap(f);
  // 先让浏览器缩到 960（快），再用面积平均缩到 240（质量）
  var S=960, cv=document.createElement('canvas');
  cv.width=S; cv.height=S;
  var cx=cv.getContext('2d');
  var s=Math.min(bmp.width,bmp.height);
  cx.drawImage(bmp,(bmp.width-s)/2,(bmp.height-s)/2,s,s,0,0,S,S);
  var id=cx.getImageData(0,0,S,S);
  alog('转码…'); await tick();
  var r=ENC.encStatic(id.data,S,S,{size:240,fit:'cover'});
  return {blob:r.blob, note:r.note};
}

function shortName(fn){
  var b=(fn||'').replace(/\.[^.]+$/,'').replace(/[^\x21-\x7e]/g,'');
  return (b||'img').slice(0,8);
}

// 把一段 blob 写到指定地址（只写数据，不记索引）：擦 → 32KB 块写 → CRC 校验
async function writeBlob(addr, blob){
  var r=await fetch('/upbegin?addr='+addr+'&len='+blob.length), t=await r.text();
  if(t!=='OK') throw new Error('擦除失败 '+t);
  var CH=32768;
  for(var o=0;o<blob.length;o+=CH){
    var end=Math.min(o+CH,blob.length);
    var part=blob.subarray(o,end);
    r=await fetch('/updata?addr='+addr+'&off='+o,{method:'POST',body:part});
    t=await r.text();
    if(t.indexOf('OK')!==0) throw new Error('写入失败 '+t);
    var pg=end/blob.length;
    $('#abar').style.width=(pg*100)+'%';
    alog('写入 '+Math.round(pg*100)+'%…');
  }
  var crc=ENC.crc32(blob).toString(16).toUpperCase();
  while(crc.length<8) crc='0'+crc;
  r=await fetch('/upend?addr='+addr+'&len='+blob.length+'&crc='+crc); t=await r.text();
  if(t!=='OK') throw new Error('校验失败 '+t);
}

// 走完 /upslot → writeBlob → /upadd
async function put(blob,name){
  var r=await fetch('/upslot?len='+blob.length), t=await r.text();
  if(t.indexOf('OK')!==0) throw new Error(t);
  var p=t.split(' '), addr=p[1], cap=parseInt(p[3]||'0',10);

  // 单帧最大字节（RLE 条目 = 偏移表里最大的一段）—— 超过板子帧缓冲就得复位才能播
  var frames=blob[10]|(blob[11]<<8), ver=blob[4]|(blob[5]<<8), maxf=0;
  if(ver<2 && frames>1){
    var oa=(24+frames*2+3)&~3, rd=function(o){return (blob[o]|(blob[o+1]<<8)|(blob[o+2]<<16)|(blob[o+3]<<24))>>>0;};
    for(var i=0;i<frames;i++){ var s2=rd(oa+(i+1)*4)-rd(oa+i*4); if(s2>maxf) maxf=s2; }
  }

  alog('擦除 '+((blob.length/1048576).toFixed(2))+'MB…');
  await writeBlob(addr, blob);

  r=await fetch('/upadd?addr='+addr+'&name='+encodeURIComponent(name)); t=await r.text();
  if(t.indexOf('OK')!==0) throw new Error('记索引失败 '+t);

  if(cap && maxf>cap){
    return '单帧 '+Math.round(maxf/1024)+'KB 比帧缓冲 '+Math.round(cap/1024)+
           'KB 大：拔插一次 USB 复位后才能播';
  }
  return '';
}

$('#af').onchange=async function(e){
  var fs=e.target.files;
  if(!fs||!fs.length||upBusy) return;
  upBusy=true; $('#alb').textContent='正在上传，别退出…';
  var warn='';
  try{
    for(var i=0;i<fs.length;i++){
      var f=fs[i];
      alog('('+(i+1)+'/'+fs.length+') '+f.name); await tick();
      var en=await encFile(f);
      var w=await put(en.blob, shortName(f.name));
      if(w) warn=w;
      $('#abar').style.width='100%';
      alog('✓ '+(i+1)+'/'+fs.length+'  '+en.note);
      await tick();
    }
    alog(warn||('全部完成。回时钟的 GIF 页，长按 A / B 切换。'), warn?1:0);
    loadAlbum();
  }catch(err){
    alog('失败：'+(err&&err.message||err),1);
  }
  upBusy=false; $('#alb').textContent='点这里选图 / 动图（可多选）'; e.target.value='';
};

setBtns();
</script></body></html>)HTML";
