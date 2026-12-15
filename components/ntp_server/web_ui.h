// Self-contained admin page (no external requests: the device may be on a network with no Internet).
// All dynamic text is inserted with textContent, never innerHTML, because SSIDs are attacker-controlled.
#pragma once

namespace esphome::ntp_server {

static const char INDEX_HTML[] = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<link rel="icon" href="data:,">
<title>NTP server</title>
<style>
:root{--bg:#f6f7f9;--fg:#1c2128;--mut:#667085;--card:#fff;--bd:#d9dde3;--ok:#157f3b;--warn:#b25e09;--bad:#b42318;--acc:#1f5fbf}
@media(prefers-color-scheme:dark){:root{--bg:#14171c;--fg:#e6e9ee;--mut:#98a2b3;--card:#1d2128;--bd:#323944;--ok:#4cc275;--warn:#e6a23c;--bad:#f1766b;--acc:#6ea8fe}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 system-ui,sans-serif}
header{display:flex;gap:12px;align-items:center;flex-wrap:wrap;padding:14px 18px;border-bottom:1px solid var(--bd);background:var(--card)}
h1{font-size:18px;margin:0}h2{font-size:14px;margin:0 0 8px;color:var(--mut);text-transform:uppercase;letter-spacing:.04em}
main{max-width:1000px;margin:0 auto;padding:16px;display:grid;gap:14px}
.grid{display:grid;gap:14px;grid-template-columns:repeat(auto-fit,minmax(260px,1fr))}
.card{background:var(--card);border:1px solid var(--bd);border-radius:10px;padding:14px;overflow-x:auto}
.pill{padding:2px 10px;border-radius:99px;font-size:13px;font-weight:600;border:1px solid currentColor}
.ok{color:var(--ok)}.warn{color:var(--warn)}.bad{color:var(--bad)}
dl{display:grid;grid-template-columns:max-content 1fr;gap:4px 14px;margin:0}dt{color:var(--mut)}dd{margin:0;word-break:break-word}
table{border-collapse:collapse;width:100%;font-size:14px}th,td{text-align:left;padding:5px 8px;border-bottom:1px solid var(--bd);white-space:nowrap}
th{color:var(--mut);font-weight:600}td.n,th.n{text-align:right;font-variant-numeric:tabular-nums}
.empty{color:var(--mut);padding:6px 0}
label{display:block;margin:8px 0 3px;color:var(--mut)}
input[type=text],input[type=password]{width:100%;max-width:340px;padding:7px 9px;border:1px solid var(--bd);border-radius:6px;background:var(--bg);color:var(--fg);font:inherit}
button{padding:7px 14px;border:1px solid var(--acc);border-radius:6px;background:var(--acc);color:#fff;font:inherit;cursor:pointer}
button.sec{background:transparent;color:var(--acc)}button:disabled{opacity:.5;cursor:not-allowed}
.row{display:flex;gap:10px;align-items:center;flex-wrap:wrap;margin-top:10px}
.note{color:var(--mut);font-size:13px;margin:6px 0 0}#msg{margin-top:10px;font-weight:600}
</style></head><body>
<header><h1 id="name">NTP server</h1><span id="state" class="pill warn">loading</span><span id="stamp" class="note"></span></header>
<main>
<section class="grid">
 <div class="card"><h2>Clock</h2><dl>
  <dt>Device time</dt><dd id="dtime">-</dd>
  <dt>vs this browser</dt><dd id="skew">-</dd>
  <dt>Last upstream sync</dt><dd id="sync">-</dd>
  <dt>Advertised stratum</dt><dd id="stratum">-</dd>
  <dt>Stops serving after</dt><dd id="hold">-</dd>
  <dt>Uptime</dt><dd id="up">-</dd></dl></div>
 <div class="card"><h2>Requests since boot</h2><dl>
  <dt>Received</dt><dd id="t_req">-</dd>
  <dt>Answered</dt><dd id="t_rep">-</dd>
  <dt>Dropped: clock not synced</dt><dd id="t_uns">-</dd>
  <dt>Dropped: rate limit</dt><dd id="t_rl">-</dd>
  <dt>Dropped: invalid packet</dt><dd id="t_inv">-</dd></dl></div>
 <div class="card"><h2>Network</h2><dl>
  <dt>Wi-Fi network</dt><dd id="ssid">-</dd>
  <dt>IP address</dt><dd id="ip">-</dd>
  <dt>Signal</dt><dd id="rssi">-</dd>
  <dt>Status</dt><dd id="wstate">-</dd></dl></div>
</section>
<section class="card"><h2>Clients seen</h2><div id="clients"></div></section>
<section class="card"><h2>Recent requests (newest first)</h2><div id="log"></div>
 <div class="row"><button class="sec" id="clear" type="button">Clear log and counters</button></div></section>
<section class="card"><h2>Change Wi-Fi network</h2>
 <p class="note">The device will leave its current network and join the one below. The log and counters are kept in memory only and reset on reboot.</p>
 <form id="wf" autocomplete="off">
  <label for="w_ssid">Network name (SSID)</label><input id="w_ssid" type="text" maxlength="32" required>
  <label for="w_psk">Password (leave empty for an open network)</label><input id="w_psk" type="password" maxlength="63">
  <div class="row"><label style="margin:0"><input id="w_ok" type="checkbox"> I understand this page may stop being reachable if the new network blocks access to it</label></div>
  <div class="row"><button id="w_go" type="submit" disabled>Switch network</button>
  <button id="w_restore" class="sec" type="button" hidden>Restore setup network</button></div>
 </form>
 <p class="note">If the new network cannot be joined within two minutes, the previous one is restored automatically. If the device cannot join any network it starts its own fallback access point. Holding the BOOT button for 5 seconds restores the setup network.</p>
 <div id="msg" role="status"></div></section>
</main>
<script>
"use strict";
const $=id=>document.getElementById(id);
const HDR={"X-Requested-With":"ntp-ui"};
let dev=null;
function t(el,v){$(el).textContent=v}
function dur(s){s=Math.max(0,Math.round(s));const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);
 if(d)return d+"d "+h+"h";if(h)return h+"h "+m+"m";if(m)return m+"m "+(s%60)+"s";return s+"s"}
function when(unix,now){return unix>1.6e9?dur(now-unix)+" ago":"clock not set"}
function utc(u){return u>1.6e9?new Date(u*1000).toISOString().replace("T"," ").slice(0,19)+" UTC":"not set"}
function table(el,cols,rows,cls){const box=$(el);box.textContent="";
 if(!rows.length){const p=document.createElement("div");p.className="empty";p.textContent="Nothing yet.";box.appendChild(p);return}
 const tb=document.createElement("table"),hr=tb.createTHead().insertRow();
 cols.forEach((c,i)=>{const th=document.createElement("th");th.textContent=c;if(cls&&cls[i])th.className=cls[i];hr.appendChild(th)});
 const body=tb.createTBody();
 rows.forEach(r=>{const tr=body.insertRow();r.forEach((v,i)=>{const td=tr.insertCell();td.textContent=v;if(cls&&cls[i])td.className=cls[i]})});
 box.appendChild(tb)}
function render(d){dev=d;
 t("name",d.name);document.title=d.name+" - NTP server";
 const s=$("state");
 if(d.serving){s.textContent="serving time";s.className="pill ok"}
 else if(d.synced){s.textContent="holdover expired";s.className="pill bad"}
 else{s.textContent="waiting for upstream sync";s.className="pill warn"}
 t("dtime",utc(d.unix));
 const skew=d.unix>1.6e9?Math.round(Date.now()/1000-d.unix):null;
 t("skew",skew===null?"-":(Math.abs(skew)<=2?"in step":(skew>0?"browser is "+dur(skew)+" ahead":"browser is "+dur(-skew)+" behind")));
 t("sync",d.synced?dur(d.last_sync_age_s)+" ago":"never since boot");
 t("stratum",d.stratum);t("hold",dur(d.holdover_s)+" after last sync");t("up",dur(d.uptime_s));
 t("t_req",d.totals.requests);t("t_rep",d.totals.replied);t("t_uns",d.totals.unsynced);t("t_rl",d.totals.rate_limited);t("t_inv",d.totals.invalid);
 const w=d.wifi;t("ssid",w.ssid||"-");t("ip",w.ip||"-");t("rssi",w.connected?w.rssi+" dBm":"-");
 t("wstate",w.rollback_pending?"switching network (auto-restore armed)":(w.ap_active?"fallback access point active":(w.connected?"connected":"not connected")));
 $("w_restore").hidden=!w.setup_ssid;if(w.setup_ssid)$("w_restore").textContent='Restore setup network "'+w.setup_ssid+'"';
 table("clients",["Client","Answered","Dropped","Total","First seen","Last seen","NTP v"],
  d.clients.map(c=>[c.ip,c.rep,c.drop,c.req,when(c.first,d.unix),when(c.last,d.unix),c.ver]),[0,"n","n","n"]);
 table("log",["When","Client","NTP v","Result"],d.log.map(e=>[e.t>1.6e9?utc(e.t).slice(11,19)+" ("+dur(d.unix-e.t)+" ago)":"up "+dur(e.up),e.ip,e.ver||"-",e.r]));
 t("stamp","updated "+new Date().toLocaleTimeString())}
async function refresh(){
 try{const r=await fetch("/ntp/api/status",{cache:"no-store",credentials:"same-origin"});if(!r.ok)throw new Error(r.status);render(await r.json())}
 catch(e){const s=$("state");s.textContent="no connection";s.className="pill bad"}}
async function post(url,body,ok){const m=$("msg");m.className="";m.textContent="Sending...";
 try{const r=await fetch(url,{method:"POST",headers:Object.assign({"Content-Type":"application/x-www-form-urlencoded"},HDR),body:body,credentials:"same-origin"});
  const x=await r.text();m.textContent=x;m.className=r.ok?"ok":"bad";if(r.ok&&ok)ok()}
 catch(e){m.textContent="The device did not answer - if it is switching network that is expected.";m.className="warn"}}
$("w_ok").addEventListener("change",()=>{$("w_go").disabled=!$("w_ok").checked});
$("wf").addEventListener("submit",ev=>{ev.preventDefault();
 post("/ntp/api/wifi",new URLSearchParams({ssid:$("w_ssid").value,psk:$("w_psk").value}).toString(),()=>{$("w_psk").value="";$("w_ok").checked=false;$("w_go").disabled=true})});
$("w_restore").addEventListener("click",()=>post("/ntp/api/wifi-restore",""));
$("clear").addEventListener("click",async()=>{await post("/ntp/api/clear","");refresh()});
refresh();setInterval(refresh,5000);
</script></body></html>)HTML";

}  // namespace esphome::ntp_server
