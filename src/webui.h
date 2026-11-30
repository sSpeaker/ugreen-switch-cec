#pragma once
// Single-page web UI served at "/". Talks to the REST API and to /ws for live events.
static const char WEBUI_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>UGREEN Switch</title>
<style>
:root{--bg:#12151b;--card:#1b2029;--fg:#e6e9ef;--mut:#9aa3b2;--line:#2b3240;--acc:#60a5fa;--ok:#4ade80;--bad:#f87171;--warn:#fbbf24;--chip:#25304a;color-scheme:dark}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
header{display:flex;align-items:center;gap:12px;padding:14px 16px;background:var(--card);border-bottom:1px solid var(--line);position:sticky;top:0;z-index:2}
header h1{font-size:17px;margin:0;flex:1}.dot{width:9px;height:9px;border-radius:50%;display:inline-block;background:var(--mut)}
.on{background:var(--ok)}.off{background:var(--bad)}
nav{display:flex;gap:4px;padding:8px 16px;background:var(--card);border-bottom:1px solid var(--line);overflow-x:auto}
nav button{border:0;background:none;color:var(--mut);padding:8px 12px;border-radius:8px;font:inherit;cursor:pointer;white-space:nowrap}
nav button.sel{background:var(--chip);color:var(--fg);font-weight:600}
main{max-width:1000px;margin:0 auto;padding:16px}.tab{display:none}.tab.sel{display:block}
.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:16px;margin-bottom:16px}
.card h2{font-size:15px;margin:0 0 12px}
.inputs{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:12px}
.in{border:2px solid var(--line);border-radius:12px;padding:16px;cursor:pointer;background:var(--card);text-align:left;font:inherit;color:inherit}
.in.cur{border-color:var(--acc);box-shadow:0 0 0 3px color-mix(in srgb,var(--acc) 20%,transparent)}
.in .n{font-size:13px;color:var(--mut)}.in .name{font-size:18px;font-weight:600;margin:4px 0}
.kv{display:grid;grid-template-columns:max-content 1fr;gap:6px 16px}.kv dt{color:var(--mut)}.kv dd{margin:0}
label{display:block;margin:10px 0 4px;color:var(--mut);font-size:13px}
input[type=text],input[type=number],input[type=password],select{width:100%;padding:8px 10px;border:1px solid var(--line);border-radius:8px;background:var(--bg);color:var(--fg);font:inherit}
.row{display:flex;gap:8px;align-items:center;flex-wrap:wrap}.row>*{flex:0 0 auto}.grow{flex:1 1 200px!important}
.btn{padding:8px 14px;border-radius:8px;border:1px solid var(--line);background:var(--card);color:var(--fg);font:inherit;cursor:pointer}
.btn.pri{background:var(--acc);border-color:var(--acc);color:#fff}.btn.dan{color:var(--bad)}
.log{height:55vh;overflow:auto;border:1px solid var(--line);border-radius:8px;font:12px/1.5 ui-monospace,SFMono-Regular,Menlo,monospace}
.log table{border-collapse:collapse;width:100%}.log td{padding:2px 8px;border-bottom:1px solid var(--line);white-space:nowrap}
.log tr.tx td{color:var(--acc)}.log tr.ev td{color:var(--warn)}.mut{color:var(--mut)}
.chk{display:flex;gap:6px;align-items:center;color:var(--fg);margin:0}
.msg{margin-top:8px;font-size:13px;color:var(--mut)}progress{width:100%}
</style></head><body>
<header><span id="tvdot" class="dot"></span><h1>UGREEN Switch</h1><span id="hdr" class="mut"></span></header>
<nav><button data-t="home" class="sel">Inputs</button><button data-t="cec">CEC</button><button data-t="cfg">Settings</button><button data-t="sys">System</button></nav>
<main>
<section id="home" class="tab sel">
 <div class="card"><h2>Input</h2><div class="inputs" id="inputs"></div><div class="msg" id="pend"></div></div>
 <div class="card"><h2>Status</h2><dl class="kv" id="state"></dl></div>
 <div class="card"><h2>CEC devices</h2><div class="log" style="height:auto;max-height:40vh"><table id="devs"></table></div></div>
</section>
<section id="cec" class="tab">
 <div class="card"><h2>Send a frame</h2>
  <div class="row"><input id="frame" type="text" class="grow" placeholder="F4:36 (initiator/destination, then opcode and operands)"><button class="btn pri" onclick="sendFrame()">Send</button></div>
  <div class="msg">Initiator F = the switch (unregistered). Examples: <code>F4:8F</code> PS5 power status, <code>0F:85</code> who is active, <code>F4:36</code> PS5 standby.</div></div>
 <div class="card"><h2>Live log (CEC and IR)</h2>
  <div class="row" style="margin-bottom:8px">
   <label class="chk"><input type="checkbox" class="ft" value="rx" checked> CEC RX</label>
   <label class="chk"><input type="checkbox" class="ft" value="tx" checked> CEC TX</label>
   <label class="chk"><input type="checkbox" class="ft" value="ir" checked> IR</label>
   <label class="chk"><input type="checkbox" class="ft" value="zb32"> ZB32</label>
   <label class="chk"><input type="checkbox" class="ft" value="sys" checked> System</label></div>
  <div class="row" style="margin-bottom:8px">
   <label class="chk"><input type="checkbox" id="fPoll" checked> hide polls and IR repeats</label>
   <label class="chk"><input type="checkbox" id="fVend" checked> hide VendorCommand</label>
   <input id="fText" type="text" class="grow" placeholder="filter text (name, opcode, hex)" oninput="rerender()">
   <label class="chk"><input type="checkbox" id="fPause"> pause</label><button class="btn" onclick="logAll=[];rerender()">Clear</button></div>
  <div class="log"><table id="logT"></table></div></div>
</section>
<section id="cfg" class="tab">
 <div class="card"><h2>Automation</h2>
  <label class="chk"><input type="checkbox" id="cAuto"> Switch inputs from CEC (Active Source, selection on the TV)</label>
  <label>Put to standby when the switch leaves their input</label><div id="cSleepBox" class="row"></div>
  <input id="cSleep" type="text" placeholder="comma separated names, e.g. PlayStation 5">
  <label>Delay before Standby, s</label><input id="cDelay" type="number" min="0" max="3600">
  <div class="row" style="margin-top:12px"><button class="btn pri" onclick="saveCfg()">Save</button><span class="msg" id="cMsg"></span></div></div>
 <div class="card"><h2>Switch</h2>
  <label>Input at power-up</label><select id="oBoot"><option value="0">last used</option><option value="1">input 1</option><option value="2">input 2</option><option value="3">input 3</option></select>
  <label class="chk" style="margin-top:12px"><input type="checkbox" id="oLeds"> Port LEDs on</label>
  <label class="chk"><input type="checkbox" id="oIr"> React to the switch's own remote</label>
  <label class="chk"><input type="checkbox" id="oRoute"> Answer the TV when "External device" is selected (and wake the device there)</label>
  <label class="chk"><input type="checkbox" id="oSig"> Switch to an input when a new source signal appears there</label>
  <div class="row" style="margin-top:12px"><button class="btn pri" onclick="saveOpts()">Save</button><span class="msg" id="oMsg"></span></div></div>
 <div class="card"><h2>IR actions</h2>
  <div class="msg">Any button on any remote the switch's IR receiver sees can run an action. Press <b>Learn</b>, then the button.</div>
  <div class="log" style="height:auto;max-height:40vh;margin:8px 0"><table id="irT"></table></div>
  <div class="row"><button class="btn" id="irLearn" onclick="irLearn()">Learn</button><span class="msg" id="irCode">or type the code below</span></div>
  <div class="row"><div class="grow"><label>Protocol</label><input id="irProto" type="text" list="irProtos" placeholder="NEC, SAMSUNG, SAMSUNG36, SONY, RC5, RC6…"></div>
   <div class="grow"><label>Code (hex value, as shown in the log)</label><input id="irVal" type="text" placeholder="e.g. CF001EE1"></div></div>
  <datalist id="irProtos"><option>NEC</option><option>NEC_LIKE</option><option>SAMSUNG</option><option>SAMSUNG36</option><option>SONY</option><option>RC5</option><option>RC5X</option><option>RC6</option><option>PANASONIC</option><option>JVC</option><option>SHARP</option><option>LG</option><option>DENON</option><option>SANYO</option><option>MITSUBISHI</option><option>PIONEER</option><option>AIWA_RC_T501</option></datalist>
  <label>Name</label><input id="irName" type="text" placeholder="e.g. Soundbar Info">
  <div class="row"><div class="grow"><label>Action</label><select id="irAct" onchange="irHint()">
   <option value="input">Select input</option><option value="next">Next input</option><option value="cec">Send CEC frame</option>
   <option value="hook">Home Assistant only (webhook event)</option><option value="zb">ZB32 command</option></select></div>
   <div class="grow"><label>Argument</label><input id="irArg" type="text"></div></div>
  <label class="chk" style="margin-top:8px"><input type="checkbox" id="irRep"> also on held-key repeats (volume and the like)</label>
  <div class="row" style="margin-top:12px"><button class="btn pri" onclick="irAdd()">Add</button><span class="msg" id="irMsg"></span></div></div>
 <div class="card"><h2>Home Assistant</h2>
  <div class="msg">Events are pushed to a Home Assistant webhook (no token needed). In HA: an automation with a <b>Webhook</b> trigger; use its URL here. Every event is JSON with an <code>event</code> field: <code>input</code>, <code>active_source</code>, <code>tv</code>, <code>ir_action</code>, <code>ir</code>, <code>test</code>.</div>
  <label>Webhook URL</label><input id="haUrl" type="text" placeholder="http://homeassistant.local:8123/api/webhook/ugreen_switch">
  <label class="chk" style="margin-top:8px"><input type="checkbox" id="haEv"> Send switch events (input, active source, TV power, IR actions)</label>
  <label class="chk"><input type="checkbox" id="haIr"> Send every IR code (for automations on any remote button)</label>
  <div class="row" style="margin-top:12px"><button class="btn pri" onclick="saveHa()">Save</button><button class="btn" onclick="post('/api/ha',{test:1})">Send test event</button><span class="msg" id="haMsg"></span></div></div>
 <div class="card"><h2>Input labels</h2>
  <div class="msg">Shown instead of the CEC device name. Leave empty to use the name the device reports.</div>
  <label>Input 1</label><input id="l1" type="text"><label>Input 2</label><input id="l2" type="text"><label>Input 3</label><input id="l3" type="text">
  <div class="row" style="margin-top:12px"><button class="btn pri" onclick="saveLabels()">Save</button><span class="msg" id="lMsg"></span></div></div>
 <div class="card"><h2>Switch CEC address</h2>
  <div class="row"><input id="cBase" type="text" class="grow" placeholder="3.1.0.0"><button class="btn" onclick="setBase()">Set</button><button class="btn" onclick="post('/api/config',{base:'clear'})">Relearn</button></div>
  <div class="msg">Learned from the devices behind the switch. Input N = switch address + (4−N) in the next digit.</div></div>
</section>
<section id="sys" class="tab">
 <div class="card"><h2>ESP firmware</h2><div class="row"><input type="file" id="fEsp" accept=".bin" class="grow"><button class="btn pri" onclick="upload('fEsp','/api/update/esp','pEsp')">Update</button></div><progress id="pEsp" value="0" max="100"></progress></div>
 <div class="card"><h2>ZB32 firmware</h2><div class="row"><input type="file" id="fZb32" accept=".bin" class="grow"><button class="btn pri" onclick="upload('fZb32','/api/update/zb32','pZb')">Flash</button><button class="btn" onclick="post('/api/zb32/reset')">Restart ZB32</button></div>
  <progress id="pZb" value="0" max="100"></progress><div class="msg">Writes only the changed sectors over SWD and verifies them. The stock firmware can be restored from its 64 KB dump.</div></div>
 <div class="card"><h2>Device</h2>
  <label>Network name (host name and setup access point prefix; restarts the ESP)</label>
  <div class="row"><input id="dName" type="text" class="grow"><button class="btn" onclick="saveName()">Save</button></div></div>
 <div class="card"><h2>Password</h2>
  <div class="msg" id="pState"></div>
  <label>New password for user <code>admin</code> (empty = no password)</label><input id="pNew" type="password">
  <label>Repeat</label><input id="pNew2" type="password">
  <div class="row" style="margin-top:12px"><button class="btn pri" onclick="savePass()">Set password</button></div>
  <div class="msg">Forgotten? Over USB: <code>webpass</code> clears it.</div></div>
 <div class="card"><h2>Wi-Fi</h2>
  <label>Network</label><input id="wSsid" type="text"><label>Password</label><input id="wPass" type="password">
  <div class="row" style="margin-top:12px"><button class="btn pri" onclick="saveWifi()">Save and restart</button></div></div>
 <div class="card"><h2>System</h2><dl class="kv" id="sysinfo"></dl><div class="row" style="margin-top:12px"><button class="btn dan" onclick="if(confirm('Restart the ESP?'))post('/api/reboot')">Restart ESP</button></div></div>
</section>
</main>
<script>
const $=id=>document.getElementById(id);let S=null,devs=[];
function showTab(t){const b=document.querySelector('nav button[data-t="'+t+'"]');if(!b)return;document.querySelectorAll('nav button,.tab').forEach(e=>e.classList.remove('sel'));b.classList.add('sel');$(t).classList.add('sel')}
document.querySelectorAll('nav button').forEach(b=>b.onclick=()=>{showTab(b.dataset.t);history.replaceState(null,'','#'+b.dataset.t)});
showTab(location.hash.slice(1)||'home');window.onhashchange=()=>showTab(location.hash.slice(1)||'home');
function lsGet(k){try{return localStorage.getItem(k)}catch(e){return null}}function lsSet(k,v){try{localStorage.setItem(k,v)}catch(e){}}
function esc(s){return String(s??'').replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]))}
async function post(u,d){const r=await fetch(u,{method:'POST',body:new URLSearchParams(d||{})});setTimeout(refresh,400);return r.json().catch(()=>({}))}
function laName(la){if(la==15)return'all';if(la==0)return'TV';const d=devs.find(x=>x.la==la);return d&&d.name?d.name:'#'+la}
function up(s){if(s<120)return s+' s';if(s<7200)return Math.round(s/60)+' min';return Math.round(s/3600)+' h'}
async function refresh(){
 try{S=await (await fetch('/api/status')).json();devs=await (await fetch('/api/devices')).json()}catch(e){$('hdr').textContent='no connection';return}
 $('tvdot').className='dot '+(S.tv=='on'?'on':S.tv=='standby'?'off':'');
 $('hdr').textContent='TV: '+({on:'on',standby:'standby',unknown:'?'}[S.tv]||S.tv);
 $('inputs').innerHTML=S.inputs.map(i=>`<button class="in ${S.input==i.n?'cur':''}" onclick="post('/api/input',{n:${i.n}})"><div class="n">Input ${i.n} <span class="dot ${i.signal?'on':''}" title="signal"></span></div><div class="name">${esc(i.name||'—')}</div><div class="n">${i.active?'active source':''}</div></button>`).join('');
 $('pend').textContent=S.pending?'switching…':'';
 $('state').innerHTML=[['Active source',S.active?esc(S.active.name||('#'+S.active.la))+' ('+S.active.path+')':'—'],['Auto switching',S.config.auto?'on':'off'],['Standby list',esc(S.config.sleep)||'—'],['ZB32',S.zb32.online?'online, '+esc(S.zb32.version):'no response']].map(r=>`<dt>${r[0]}</dt><dd>${r[1]}</dd>`).join('');
 $('devs').innerHTML='<tr class="mut"><td>addr</td><td>path</td><td>name</td><td>input</td><td>power</td><td>last seen</td></tr>'+devs.map(d=>`<tr><td>${d.la}</td><td>${d.path}</td><td>${esc(d.name)}${d.active?' ●':''}</td><td>${d.input||''}</td><td>${['on','standby','waking','to standby'][d.power]||''}</td><td>${d.seen>=0?up(d.seen)+' ago':''}</td></tr>`).join('');
 if(!document.activeElement||!['cSleep','cDelay','cBase','l1','l2','l3','dName','pNew','pNew2','haUrl','irName','irArg','irProto','irVal'].includes(document.activeElement.id)){
  $('oBoot').value=S.config.boot;$('oLeds').checked=S.config.leds;$('oIr').checked=S.config.ir;$('oRoute').checked=S.config.route;$('oSig').checked=S.config.autosig;
  [1,2,3].forEach(n=>$('l'+n).value=S.inputs[n-1].label);$('dName').value=S.device.name;
  $('haUrl').value=S.ha.url;$('haEv').checked=S.ha.events;$('haIr').checked=S.ha.irall;
  $('cAuto').checked=S.config.auto;$('cSleep').value=S.config.sleep;$('cDelay').value=S.config.delay;$('cBase').value=S.config.base=='unknown'?'':S.config.base;
  const sl=S.config.sleep.split(',').map(x=>x.trim()).filter(Boolean),names=[...new Set(sl.concat(devs.filter(d=>d.name&&d.la!=0&&d.la!=5&&d.la!=15).map(d=>d.name)).concat(S.inputs.map(i=>i.device).filter(Boolean)))];
  $('cSleepBox').innerHTML=names.map(n=>`<label class="chk"><input type="checkbox" ${sl.includes(n)?'checked':''} onchange="toggleSleep('${esc(n)}',this.checked)"> ${esc(n)}</label>`).join('');}
 $('pState').textContent=S.device.password?'A password is set.':'No password: anyone on the network can use this page.';
 $('sysinfo').innerHTML=[['ESP',S.esp.version+' ('+S.esp.build+')'],['ZB32',S.zb32.version||'?'],['Wi-Fi',S.esp.ap?'setup access point':esc(S.esp.ssid)+', '+S.esp.rssi+' dBm'],['IP',S.esp.ip],['Uptime',up(S.esp.uptime)],['Free heap',Math.round(S.esp.heap/1024)+' KB']].map(r=>`<dt>${r[0]}</dt><dd>${r[1]}</dd>`).join('');
}
async function saveOpts(){await post('/api/config',{boot:$('oBoot').value,leds:$('oLeds').checked?1:0,ir:$('oIr').checked?1:0,route:$('oRoute').checked?1:0,autosig:$('oSig').checked?1:0});$('oMsg').textContent='saved'}
async function saveLabels(){await post('/api/settings',{l1:$('l1').value,l2:$('l2').value,l3:$('l3').value});$('lMsg').textContent='saved'}
async function saveName(){if(confirm('Rename and restart the ESP? The page moves to the new name.'))await post('/api/settings',{name:$('dName').value})}
async function savePass(){if($('pNew').value!=$('pNew2').value)return alert('Passwords differ');await post('/api/settings',{password:$('pNew').value});alert($('pNew').value?'Password set. The browser will ask for it (user admin).':'Password removed.');$('pNew').value=$('pNew2').value=''}
let irRules=[],learning=false,learned=null;
const irActName={input:'input',next:'next input',cec:'CEC',hook:'HA',zb:'ZB32'};
async function irLoad(){irRules=await (await fetch('/api/ir/actions')).json();irDraw()}
function irDraw(){$('irT').innerHTML='<tr class="mut"><td>name</td><td>code</td><td>action</td><td>repeat</td><td></td></tr>'+irRules.map((r,i)=>`<tr><td>${esc(r.name)}</td><td>${esc(r.proto)} ${esc(r.value)}</td><td>${irActName[r.action]||r.action} ${esc(r.arg)}</td><td>${r.repeat?'yes':''}</td><td><a href="#cfg" onclick="irDel(${i});return false">delete</a></td></tr>`).join('')}
function irHint(){$('irArg').placeholder={input:'1, 2 or 3',next:'',cec:'e.g. 5F:44:41 (hex)',hook:'event name for HA',zb:'e.g. set leds 0'}[$('irAct').value]}
function irLearn(){learning=true;$('irLearn').textContent='Waiting…';$('irCode').textContent='press a button on the remote'}
async function irSave(){const t=irRules.map(r=>[r.name,r.proto,r.value,r.action,r.arg,r.repeat?'1':'0'].map(x=>String(x).replace(/[\t\n]/g,' ')).join('\t')).join('\n');await post('/api/ir/actions',{rules:t});irLoad()}
function irAdd(){const pr=$('irProto').value.trim().toUpperCase(),v=$('irVal').value.trim().toUpperCase().replace(/^0X/,'');
 if(!pr||!/^[0-9A-F]+$/.test(v))return alert('Learn a code, or enter a protocol and a hex code');if(!$('irName').value)return alert('Give it a name');
 irRules.push({name:$('irName').value,proto:pr,value:v.replace(/^0+(?=.)/,''),action:$('irAct').value,arg:$('irArg').value,repeat:$('irRep').checked});irSave();$('irMsg').textContent='added';$('irName').value=$('irArg').value=$('irProto').value=$('irVal').value=''}
function irDel(i){if(confirm('Delete "'+irRules[i].name+'"?')){irRules.splice(i,1);irSave()}}
async function saveHa(){await post('/api/ha',{url:$('haUrl').value,events:$('haEv').checked?1:0,irall:$('haIr').checked?1:0});$('haMsg').textContent='saved'}
function toggleSleep(n,on){let l=$('cSleep').value.split(',').map(s=>s.trim()).filter(Boolean).filter(x=>x!=n);if(on)l.push(n);$('cSleep').value=l.join(',')}
async function saveCfg(){await post('/api/config',{auto:$('cAuto').checked?1:0,delay:$('cDelay').value,sleep:$('cSleep').value});$('cMsg').textContent='saved'}
function setBase(){if($('cBase').value)post('/api/config',{base:$('cBase').value})}
async function sendFrame(){const f=$('frame').value.trim();if(f)await post('/api/cec/send',{frame:f})}
function upload(fid,url,pid){const f=$(fid).files[0];if(!f)return;const x=new XMLHttpRequest(),fd=new FormData();fd.append('file',f);
 x.upload.onprogress=e=>$(pid).value=e.loaded*100/e.total;x.onload=()=>{alert(x.status==200?'Uploaded. Flashing progress is in the live log.':'Error: '+x.responseText);refresh()};x.open('POST',url);x.send(fd)}
function saveWifi(){if($('wSsid').value&&confirm('Save Wi-Fi and restart the ESP?'))post('/api/wifi',{ssid:$('wSsid').value,pass:$('wPass').value})}
let logAll=[];
function kind(m){return m.type=='cec'?(m.tx?'tx':'rx'):m.type=='ir'?'ir':m.type=='zb32'?'zb32':'sys'}
function cells(m){const t=new Date(m.at).toLocaleTimeString();
 if(m.type=='cec')return[t,m.tx?'CEC TX':'CEC RX',esc(laName(m.from))+' → '+esc(laName(m.to)),m.op,esc(m.info),m.ack,m.hex];
 if(m.type=='ir')return[t,'IR','',esc(m.proto),m.repeat?'repeat':'addr '+m.addr+' cmd '+m.cmd,m.bits+' bits',m.raw?esc(m.raw):'0x'+m.value];
 return[t,m.type,'','',esc(m.text),'','']}
function shown(m){const k=kind(m);if(!document.querySelector('.ft[value="'+k+'"]').checked)return false;
 if($('fPoll').checked&&((m.type=='cec'&&m.op=='poll')||(m.type=='ir'&&m.repeat)))return false;
 if($('fVend').checked&&m.op=='VendorCommand')return false;
 const q=$('fText').value.trim().toLowerCase();if(q&&!cells(m).join(' ').toLowerCase().includes(q))return false;return true}
function row(m){const tr=document.createElement('tr');tr.className=m.type=='cec'?(m.tx?'tx':''):'ev';tr.innerHTML=cells(m).map(c=>`<td>${c}</td>`).join('');return tr}
function rerender(){const T=$('logT');T.innerHTML='';logAll.filter(shown).slice(-500).forEach(m=>T.appendChild(row(m)));const box=T.parentElement;box.scrollTop=box.scrollHeight}
function addLog(m){if(m.type=='hello')return;m.at=m.at||Date.now();logAll.push(m);if(logAll.length>2000)logAll.splice(0,logAll.length-2000);
 if($('fPause').checked||!shown(m))return;const T=$('logT'),box=T.parentElement,atEnd=box.scrollTop+box.clientHeight>=box.scrollHeight-20;
 T.appendChild(row(m));while(T.rows.length>500)T.deleteRow(0);if(atEnd)box.scrollTop=box.scrollHeight}
document.querySelectorAll('.ft,#fPoll,#fVend').forEach(e=>{const k='f_'+(e.id||e.value),v=lsGet(k);if(v!==null)e.checked=v=='1';e.onchange=()=>{lsSet(k,e.checked?'1':'0');rerender()}});
function connect(){const w=new WebSocket('ws://'+location.host+'/ws');w.onmessage=e=>{try{const m=JSON.parse(e.data);addLog(m);
 if(m.type=='ir'&&learning&&!m.repeat&&m.proto!='UNKNOWN'){learning=false;$('irLearn').textContent='Learn';$('irCode').textContent='learned';$('irProto').value=m.proto;$('irVal').value=m.value}if(m.type=='zb32'||(m.type=='cec'&&['ActiveSource','SetStreamPath','RoutingChange','SetOSDName','ReportPowerStatus','Standby','InactiveSource'].includes(m.op)))setTimeout(refresh,300)}catch(_){}};w.onclose=()=>setTimeout(connect,2000)}
fetch('/api/cec/log?n=150').then(r=>r.json()).then(l=>{const now=Date.now(),up=S?S.esp.uptime*1000:0;l.forEach(m=>{if(up)m.at=now-(up-m.t);addLog(m)})}).catch(()=>{});
refresh();setInterval(refresh,5000);connect();irLoad();irHint();
</script></body></html>)HTML";
