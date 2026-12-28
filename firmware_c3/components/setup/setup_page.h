#pragma once

// The first-time setup page, carried over byte-for-byte from the ESP8266
// build (firmware/src/main.cpp, SETUP_PAGE). Kept identical on purpose:
// it is the one screen a new owner sees, it is already tuned for phones,
// and its JavaScript defines the /scan, /connect and /connectstatus
// contract that setup.cpp implements. Edit it there and here together, or
// not at all.

static const char SETUP_PAGE[] = R"PORTAL(<!doctype html><html><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Clockwise - Set up WiFi</title><style>
:root{--bg:#0a0b0f;--sf:#14151d;--sf2:#191b24;--ln:#262835;--ln2:#333648;
--tx:#f3f4fa;--mut:#9a9eb4;--ft:#6d7085;--ac:#22d3ee;--acd:#0891b2;--ai:#04121a;--gd:#34d399}
*{box-sizing:border-box}html,body{margin:0}
body{background:radial-gradient(120% 80% at 50% -10%,#12202b 0,transparent 55%),var(--bg);
color:var(--tx);font-family:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;
min-height:100vh;display:flex;justify-content:center;padding:26px 16px 40px;-webkit-font-smoothing:antialiased}
.wrap{width:100%;max-width:412px}
.brand{display:flex;flex-direction:column;align-items:center;text-align:center;gap:13px;margin-bottom:24px}
.em{position:relative;width:72px;height:72px;border-radius:50%;background:radial-gradient(circle,#0e1620,#0a0d13 70%);
border:1px solid var(--ln2);box-shadow:0 14px 40px -12px rgba(34,211,238,.35)}
.em::before{content:"";position:absolute;inset:0;border-radius:50%;
background:conic-gradient(from 0deg,transparent 0,rgba(34,211,238,.55) 60deg,transparent 62deg);
animation:sw 3.4s linear infinite;-webkit-mask:radial-gradient(circle,transparent 30%,#000 31%);
mask:radial-gradient(circle,transparent 30%,#000 31%)}
.em .d{position:absolute;inset:0;margin:auto;width:8px;height:8px;border-radius:50%;
background:var(--ac);box-shadow:0 0 12px 2px rgba(34,211,238,.7)}
@keyframes sw{to{transform:rotate(360deg)}}
@media(prefers-reduced-motion:reduce){.em::before{animation:none}}
h1{font-size:21px;font-weight:600;margin:0}.sub{font-size:13px;color:var(--mut);margin:0;max-width:30ch}
.card{background:linear-gradient(180deg,var(--sf),#0d0f16);border:1px solid var(--ln);border-radius:14px;padding:6px;overflow:hidden}
.ch{display:flex;align-items:center;justify-content:space-between;padding:12px 12px 8px}
.ch .lb{font-size:11px;font-weight:600;letter-spacing:.09em;text-transform:uppercase;color:var(--ft)}
.rs{display:flex;align-items:center;gap:6px;background:none;border:0;color:var(--ac);font:inherit;
font-size:12.5px;font-weight:600;cursor:pointer;padding:4px 6px;border-radius:8px}
.rs svg{width:14px;height:14px}.rs.sp svg{animation:rot .9s linear infinite}
@keyframes rot{to{transform:rotate(360deg)}}
.list{display:flex;flex-direction:column;gap:2px;padding:2px}
.net{display:flex;align-items:center;gap:12px;width:100%;background:none;border:0;border-radius:10px;
padding:13px 12px;color:var(--tx);font:inherit;text-align:left;cursor:pointer}
.net:hover{background:var(--sf2)}
.net[aria-selected=true]{background:rgba(34,211,238,.10);box-shadow:inset 0 0 0 1px rgba(34,211,238,.35)}
.net .nm{flex:1;font-size:15.5px;font-weight:500;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.net .mt{display:flex;align-items:center;gap:9px;color:var(--ft)}
.lk{width:13px;height:13px;opacity:.85}
.bars{display:flex;align-items:flex-end;gap:2px;height:15px}
.bars i{width:3px;border-radius:1px;background:var(--ln2)}
.bars i:nth-child(1){height:5px}.bars i:nth-child(2){height:8px}.bars i:nth-child(3){height:11px}.bars i:nth-child(4){height:15px}
.bars.s1 i:nth-child(-n+1),.bars.s2 i:nth-child(-n+2),.bars.s3 i:nth-child(-n+3),.bars.s4 i:nth-child(-n+4){background:var(--ac)}
.ck{width:18px;height:18px;color:var(--ac);flex:0 0 auto}
.sk{display:flex;align-items:center;gap:12px;padding:13px 12px}
.sk .b{height:13px;border-radius:6px;flex:1;background:linear-gradient(90deg,var(--sf2) 25%,#20222e 37%,var(--sf2) 63%);
background-size:400% 100%;animation:shm 1.3s ease infinite}
@keyframes shm{0%{background-position:100% 0}100%{background-position:-100% 0}}
.pan{max-height:0;opacity:0;overflow:hidden;transition:max-height .32s,opacity .28s}
.pan.op{max-height:360px;opacity:1}
.fld{padding:6px 12px 12px}.fld label{display:block;font-size:12px;color:var(--mut);margin:0 0 7px 2px;font-weight:500}
.ip{position:relative;display:flex;align-items:center}
input{width:100%;background:#101119;color:var(--tx);border:1px solid var(--ln2);border-radius:11px;
padding:13px 44px 13px 13px;font-size:16px;font-family:inherit}
input::placeholder{color:var(--ft)}
input:focus{outline:none;border-color:var(--ac);box-shadow:0 0 0 3px rgba(34,211,238,.14)}
.eye{position:absolute;right:6px;background:none;border:0;color:var(--mut);cursor:pointer;padding:8px;border-radius:8px;display:flex}
.eye svg{width:19px;height:19px}
.pb{border-top:1px solid var(--ln);margin-top:2px;padding-top:4px}
.opt{font-size:11px;font-weight:600;letter-spacing:.05em;text-transform:uppercase;color:var(--ft);
border:1px solid var(--ln2);border-radius:6px;padding:1px 6px;margin-left:6px}
.hint{font-size:12px;color:var(--ft);line-height:1.5;margin:8px 2px 0}
#pf.hide{display:none}
.err{color:#fb7185;font-size:13px;text-align:center;padding:8px 12px 0;display:none}
.go{width:100%;margin-top:16px;border:0;border-radius:13px;cursor:pointer;
background:linear-gradient(180deg,var(--ac),var(--acd));color:var(--ai);font:inherit;font-size:16px;font-weight:700;
padding:15px;display:flex;align-items:center;justify-content:center;gap:9px;box-shadow:0 10px 30px -10px rgba(34,211,238,.6)}
.go:disabled{background:var(--sf2);color:var(--ft);box-shadow:none;cursor:not-allowed}
.go .sp{width:18px;height:18px;border:2.5px solid rgba(4,18,26,.35);border-top-color:var(--ai);border-radius:50%;animation:rot .7s linear infinite}
.ft{text-align:center;color:var(--ft);font-size:12px;margin-top:20px;line-height:1.6}.ft b{color:var(--mut)}
.done{position:fixed;inset:0;background:rgba(8,9,13,.9);display:none;flex-direction:column;
align-items:center;justify-content:center;gap:16px;padding:24px;text-align:center}
.done.show{display:flex}
.rg{width:82px;height:82px;border-radius:50%;border:2px solid rgba(52,211,153,.4);display:flex;
align-items:center;justify-content:center;box-shadow:0 0 40px -6px rgba(52,211,153,.5)}
.rg svg{width:38px;height:38px;color:var(--gd)}.done h2{margin:0;font-size:20px}.done p{margin:0;color:var(--mut);font-size:14px;max-width:28ch}
</style></head><body><div class="wrap">
<div class="brand"><div class="em"><span class="d"></span></div>
<div><h1>Clockwise</h1><p class="sub">Choose your WiFi network to bring the clock online. Everything else is set up in the app.</p></div></div>
<div class="card"><div class="ch"><span class="lb" id="ll">Scanning...</span>
<button class="rs" id="rs" aria-label="Scan again"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M21 12a9 9 0 1 1-2.64-6.36"/><path d="M21 3v6h-6"/></svg>Rescan</button></div>
<div class="list" id="ls"></div>
<div class="pan" id="pp"><div class="fld" id="pf"><label id="pl" for="pw">Password</label>
<div class="ip"><input id="pw" type="password" placeholder="Network password" autocomplete="off">
<button class="eye" id="ey" type="button" aria-label="Show password"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M2 12s3.5-7 10-7 10 7 10 7-3.5 7-10 7-10-7-10-7Z"/><circle cx="12" cy="12" r="3"/></svg></button></div></div>
<div class="pb"><div class="fld"><label for="pin">App PIN <span class="opt">optional</span></label>
<input id="pin" type="text" inputmode="numeric" placeholder="e.g. 4827" autocomplete="off">
<p class="hint">Set a PIN and the app will need it to connect - this is the only place it can be set. Leave blank on a home network.</p></div></div></div></div>
<p class="err" id="er">Couldn't connect. Check the password and try again.</p>
<button class="go" id="go" disabled><span id="gt">Select a network</span></button>
<p class="ft">Connected to <b>Clockwise</b><br>Brightness, timezone and the rest live in the app.</p></div>
<div class="done" id="dn"><div class="rg"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"><path d="M20 6 9 17l-5-5"/></svg></div>
<h2 id="dh">You're all set</h2><p>The clock is joining your network. It'll show up in the app in a moment.</p><p id="dloc" class="hint"></p></div>
<script>
var ls=d('ls'),ll=d('ll'),pp=d('pp'),pf=d('pf'),pw=d('pw'),pl=d('pl'),pin=d('pin'),go=d('go'),gt=d('gt'),rs=d('rs'),er=d('er'),sel=null;
function d(i){return document.getElementById(i)}
function lk(){return '<svg class="lk" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect x="3" y="11" width="18" height="11" rx="2"/><path d="M7 11V7a5 5 0 0 1 10 0v4"/></svg>'}
function bars(n){return '<span class="bars s'+n+'"><i></i><i></i><i></i><i></i></span>'}
function skel(){ls.innerHTML='';for(var i=0;i<4;i++)ls.insertAdjacentHTML('beforeend','<div class="sk"><span class="bars"><i></i><i></i><i></i><i></i></span><span class="b" style="max-width:'+[70,52,60,44][i]+'%"></span></div>')}
function esc(s){return s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;')}
function scan(){rs.classList.add('sp');ll.textContent='Scanning...';pp.classList.remove('op');go.disabled=true;gt.textContent='Select a network';er.style.display='none';skel();sp(0)}
/* The clock scans in the background and answers {"scanning":true} until it has
   results, so this asks again rather than holding one request open. */
function sp(n){if(n>25){rs.classList.remove('sp');ll.textContent='Scan failed - tap rescan';return}
fetch('/scan').then(function(r){return r.json()}).then(function(j){
if(j&&j.scanning){setTimeout(function(){sp(n+1)},700);return}
render(j)}).catch(function(){setTimeout(function(){sp(n+1)},700)})}
function render(nets){rs.classList.remove('sp');ls.innerHTML='';
if(!nets.length){ll.textContent='No networks found';return}
ll.textContent='Networks nearby';
nets.forEach(function(n){var b=document.createElement('button');b.className='net';b.setAttribute('aria-selected','false');
b.innerHTML='<span class="nm">'+esc(n.s)+'</span><span class="mt">'+(n.l?lk():'')+bars(n.b)+'</span>';
b.onclick=function(){pick(n,b)};ls.appendChild(b)})}
function pick(n,el){sel=n;er.style.display='none';
[].forEach.call(ls.children,function(c){if(c.setAttribute)c.setAttribute('aria-selected','false');var k=c.querySelector('.ck');if(k)k.remove()});
el.setAttribute('aria-selected','true');
el.querySelector('.mt').insertAdjacentHTML('afterbegin','<svg class="ck" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"><path d="M20 6 9 17l-5-5"/></svg>');
pp.classList.add('op');
if(n.l){pf.classList.remove('hide');pw.value='';pl.textContent='Password for "'+n.s+'"';setTimeout(function(){pw.focus()},260)}
else pf.classList.add('hide');
go.disabled=false;gt.textContent='Connect'}
d('ey').onclick=function(){pw.type=pw.type=='password'?'text':'password'};
rs.onclick=scan;
function tz(){try{function o(x){return -x.getTimezoneOffset()}
function fm(m){var s=m<0?'-':'',a=Math.abs(m),h=a/60|0,n=a%60;return s+h+(n?':'+('0'+n).slice(-2):'')}
function ab(x,m){var p=new Intl.DateTimeFormat('en',{timeZoneName:'short'}).formatToParts(x).find(function(z){return z.type=='timeZoneName'});
var v=p?p.value:'';if(/^[A-Za-z]{3,}$/.test(v))return v;var s=m<0?'-':'+',a=Math.abs(m),h=('0'+(a/60|0)).slice(-2),n=a%60;return '<'+s+h+(n?('0'+n).slice(-2):'')+'>'}
var y=new Date().getFullYear(),ar=[],i;for(i=0;i<12;i++)ar.push(o(new Date(y,i,15,12)));
var st=Math.min.apply(null,ar),ds=Math.max.apply(null,ar),sM=ar.indexOf(st),dM=ar.indexOf(ds);
var base=ab(new Date(y,sM,15,12),st)+fm(-st);if(st==ds)return base;
var a=null,b=null,pv=o(new Date(y,0,1,12));
for(var e=new Date(y,0,2,12);e.getFullYear()==y;e.setDate(e.getDate()+1)){var c=o(e);if(c!=st&&pv==st)a=new Date(e);if(c==st&&pv!=st)b=new Date(e);pv=c}
if(!a||!b)return base;function pd(t){var w=t.getDay(),lz=new Date(t.getFullYear(),t.getMonth()+1,0).getDate(),k=t.getDate()+7>lz?5:((t.getDate()-1)/7|0)+1;return 'M'+(t.getMonth()+1)+'.'+k+'.'+w}
return base+ab(new Date(y,dM,15,12),ds)+fm(-ds)+','+pd(a)+','+pd(b)}catch(e){return ''}}
function fail(){er.style.display='block';go.disabled=false;go.innerHTML='<span id="gt">Try again</span>'}
function done(j){d('dh').textContent='Connected to '+sel.s;
d('dloc').textContent=j.geo?('Approximate location set ('+(j.city||'nearby')+') -- refine it in the app for accuracy.'):'Location not found automatically -- set it in the app (Settings > Device > Location).';
d('dn').classList.add('show')}
/* The clock answers /connect straight away and then reports progress on
   /connectstatus, so the page can count up instead of sitting on one request
   for the whole join. A poll that fails is ignored, not treated as failure --
   the clock is switching networks underneath us and a dropped request is
   expected; only the clock's own "fail", or running out of tries, gives up. */
function poll(n){if(n>25){fail();return}
go.innerHTML='<span class="sp"></span> Connecting'+new Array((n%3)+2).join('.');
fetch('/connectstatus').then(function(r){return r.json()}).then(function(j){
if(j.state=='ok'){done(j);return}
if(j.state=='fail'){fail();return}
setTimeout(function(){poll(n+1)},800)})
.catch(function(){setTimeout(function(){poll(n+1)},800)})}
go.onclick=function(){if(!sel)return;go.disabled=true;er.style.display='none';go.innerHTML='<span class="sp"></span> Connecting...';
var body='ssid='+encodeURIComponent(sel.s)+'&pass='+encodeURIComponent(pw.value)+'&pin='+encodeURIComponent(pin.value)+'&tz='+encodeURIComponent(tz());
fetch('/connect',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})
.then(function(){setTimeout(function(){poll(0)},800)}).catch(fail)};
/* Sent once, on load -- independent of picking a network or hitting Connect.
   The phone already knows the real time; the clock doesn't need WiFi
   joined to be told it. This is what lets the setup spinner show the
   real, correct time instead of scrambled placeholder digits well before
   any join attempt finishes. Best-effort: failures here are silent and
   never block the WiFi flow below.

   Location is deliberately NOT requested here via navigator.geolocation --
   tried and reverted. Sun-mode timing only needs city-level accuracy (a
   few tens of km of error shifts sunrise/sunset by at most a minute or
   two), which the existing server-side IP-geolocation fallback already
   gives; a GPS permission prompt during first-time setup is unwarranted
   complexity for that little precision gain, and the phone typically has
   no real internet route while joined to the clock's temporary setup AP,
   so a network-assisted GPS fix would likely just time out anyway. The
   app's own location setting is the accurate, deliberate path for anyone
   who wants precision -- same as the ESP8266 build. */
function sendClientTime(){try{
var n=new Date();
var body='yr='+n.getFullYear()+'&mo='+(n.getMonth()+1)+'&dd='+n.getDate()+
  '&h='+n.getHours()+'&mi='+n.getMinutes()+'&se='+n.getSeconds()+'&dow='+n.getDay()+
  '&tz='+encodeURIComponent(tz());
fetch('/clienttime',{method:'POST',
  headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body}).catch(function(){})
}catch(e){}}
skel();scan();sendClientTime();
</script></body></html>)PORTAL";
