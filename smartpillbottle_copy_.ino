/*
  IoT Enabled Smart Pill Bottle
  ESP32 WROOM + HX711 + load cell

  What it does
  - Hosts a live dashboard on your Wi-Fi (open the IP shown in Serial Monitor)
  - Learns the weight of ONE pill, then the weight of the FULL bottle
  - Counts pills left and logs every dose (date + time, via NTP)
  - At 10% of the original pill weight it logs a LOW STOCK alert and
    sends an auto-order request to a webhook (IFTTT / Make / Zapier etc.)
  - Everything is saved in flash, so it survives power cuts

  Libraries: "HX711" by Bogdan Necula (bogde). The rest ship with the ESP32 core.
*/

#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <time.h>
#include "HX711.h"

// ---------- USER SETTINGS ----------
const char* WIFI_SSID = "CMRIT CAMPUS WIFI";
const char* WIFI_PASS = "password";

// Auto-order webhook. Leave "" to skip the HTTP call (dashboard still shows the order).
// Example (IFTTT): https://maker.ifttt.com/trigger/pill_low/with/key/YOUR_KEY
const char* ORDER_WEBHOOK_URL = "";

#define DT_PIN      16      // use the pin order that worked for you (swap if needed)
#define SCK_PIN     4
#define BUZZER_PIN  25      // optional active buzzer, remove if unused

float CAL_FACTOR = 420.0;           // <-- put the factor you found in Test 3
const float LOW_STOCK_FRACTION = 0.10;   // 10% of original pill weight
// -----------------------------------

HX711 scale;
WebServer server(80);
Preferences prefs;

// ---------- log ----------
enum { L_TAKEN = 1, L_REFILL = 2, L_LOW = 3, L_ORDER = 4 };
struct LogEntry {
  uint32_t ts;      // unix time, 0 if clock not synced yet
  int16_t  pills;   // pills involved
  uint8_t  type;
  float    weight;  // grams of pills in bottle after the event
};
const int MAX_LOG = 60;
LogEntry logs[MAX_LOG];
int logCount = 0;

// ---------- state ----------
bool  haveZero = false, havePill = false, haveFull = false;
float pillW = 0;          // grams per pill
float fullNet = 0;        // grams of pills when bottle was full
bool  lowAlerted = false, orderPlaced = false;
uint32_t orderTs = 0;

float liveWeight = 0;
bool  lifted = false;
float candidate = 0, lastStable = 0;
bool  haveStable = false;
int   stableCount = 0;
const int STABLE_N = 8;   // ~2 s of steady readings

bool timeValid() { return time(nullptr) > 1700000000; }

void beep(int n) {
  for (int i = 0; i < n; i++) {
    digitalWrite(BUZZER_PIN, HIGH); delay(120);
    digitalWrite(BUZZER_PIN, LOW);  delay(120);
  }
}

// ---------- storage ----------
void saveLog() {
  prefs.putUShort("logN", logCount);
  prefs.putBytes("log", logs, sizeof(LogEntry) * logCount);
}

void addLog(uint8_t type, int pills, float weight) {
  if (logCount == MAX_LOG) {
    memmove(&logs[0], &logs[1], sizeof(LogEntry) * (MAX_LOG - 1));
    logCount--;
  }
  logs[logCount++] = { timeValid() ? (uint32_t)time(nullptr) : 0, (int16_t)pills, type, weight };
  saveLog();
}

void saveState() {
  prefs.putBool("zero", haveZero);
  prefs.putBool("pill", havePill);
  prefs.putBool("full", haveFull);
  prefs.putFloat("pillW", pillW);
  prefs.putFloat("fullNet", fullNet);
  prefs.putBool("low", lowAlerted);
  prefs.putBool("ord", orderPlaced);
  prefs.putUInt("ordTs", orderTs);
}

void loadState() {
  haveZero = prefs.getBool("zero", false);
  havePill = prefs.getBool("pill", false);
  haveFull = prefs.getBool("full", false);
  pillW = prefs.getFloat("pillW", 0);
  fullNet = prefs.getFloat("fullNet", 0);
  lowAlerted = prefs.getBool("low", false);
  orderPlaced = prefs.getBool("ord", false);
  orderTs = prefs.getUInt("ordTs", 0);
  logCount = min((int)prefs.getUShort("logN", 0), MAX_LOG);
  if (logCount > 0) prefs.getBytes("log", logs, sizeof(LogEntry) * logCount);
  if (haveZero) scale.set_offset(prefs.getLong("off", 0));
}

int stateStep() {            // 0 zero, 1 pill, 2 full, 3 monitoring
  if (!haveZero) return 0;
  if (!havePill) return 1;
  if (!haveFull) return 2;
  return 3;
}

int pillsFor(float grams) {
  if (pillW <= 0 || grams <= 0) return 0;
  return (int)roundf(grams / pillW);
}

// ---------- auto order ----------
void placeOrder(int pillsLeft, float grams) {
  orderPlaced = true;
  orderTs = timeValid() ? (uint32_t)time(nullptr) : 0;
  addLog(L_ORDER, pillsLeft, grams);
  saveState();
  beep(3);

  if (strlen(ORDER_WEBHOOK_URL) > 0 && WiFi.status() == WL_CONNECTED) {
    WiFiClientSecure client;
    client.setInsecure();                 // fine for a student demo
    HTTPClient http;
    if (http.begin(client, ORDER_WEBHOOK_URL)) {
      http.addHeader("Content-Type", "application/json");
      String body = "{\"value1\":\"Smart Pill Bottle low stock\",\"value2\":\"" +
                    String(pillsLeft) + " pills left\",\"value3\":\"" + String(grams, 2) + " g\"}";
      int code = http.POST(body);
      Serial.printf("Order webhook -> HTTP %d\n", code);
      http.end();
    }
  }
}

// ---------- weight logic ----------
void checkLow(float net) {
  float threshold = LOW_STOCK_FRACTION * fullNet;
  if (!lowAlerted && net <= threshold) {
    lowAlerted = true;
    addLog(L_LOW, pillsFor(net), net);
    placeOrder(pillsFor(net), net);
  } else if (lowAlerted && net > threshold * 1.5f) {   // bottle refilled
    lowAlerted = false;
    orderPlaced = false;
    saveState();
  }
}

void processWeight(float w) {
  if (stateStep() != 3) return;

  // Bottle lifted off the platform: weight drops far below the empty-bottle zero
  if (w < -3.0f) {
    lifted = true;
    stableCount = 0;
    return;
  }
  if (lifted) { lifted = false; stableCount = 0; candidate = w; return; }

  float tol = max(0.25f, pillW * 0.25f);
  if (stableCount == 0 || fabsf(w - candidate) > tol) {
    candidate = w;
    stableCount = 1;
    return;
  }
  stableCount++;
  if (stableCount != STABLE_N) return;

  if (!haveStable) { lastStable = candidate; haveStable = true; return; }

  float diff = lastStable - candidate;
  if (diff >= 0.6f * pillW) {
    int n = max(1, (int)roundf(diff / pillW));
    lastStable = candidate;
    addLog(L_TAKEN, n, candidate);
    Serial.printf("Dose taken: %d pill(s), %.2f g left\n", n, candidate);
    checkLow(candidate);
  } else if (-diff >= 0.6f * pillW) {
    int n = max(1, (int)roundf(-diff / pillW));
    lastStable = candidate;
    addLog(L_REFILL, n, candidate);
    Serial.printf("Refill: %d pill(s)\n", n);
    checkLow(candidate);
  }
}

// ---------- web API ----------
void sendJson(const String& s) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", s);
}
void reply(bool ok, const String& msg) {
  sendJson(String("{\"ok\":") + (ok ? "true" : "false") + ",\"msg\":\"" + msg + "\"}");
}

void handleStatus() {
  int step = stateStep();
  float net = max(liveWeight, 0.0f);
  int pills = (step == 3) ? pillsFor(net) : 0;
  int total = (step == 3) ? pillsFor(fullNet) : 0;
  float pct = (step == 3 && fullNet > 0) ? constrain(net / fullNet * 100.0f, 0.0f, 100.0f) : 0;

  String j = "{";
  j += "\"step\":" + String(step);
  j += ",\"weight\":" + String(liveWeight, 2);
  j += ",\"pillW\":" + String(pillW, 3);
  j += ",\"fullNet\":" + String(fullNet, 2);
  j += ",\"pills\":" + String(pills);
  j += ",\"total\":" + String(total);
  j += ",\"pct\":" + String(pct, 1);
  j += ",\"lowPct\":" + String(LOW_STOCK_FRACTION * 100, 0);
  j += ",\"low\":" + String(lowAlerted ? "true" : "false");
  j += ",\"ordered\":" + String(orderPlaced ? "true" : "false");
  j += ",\"orderTs\":" + String(orderTs);
  j += ",\"lifted\":" + String(lifted ? "true" : "false");
  j += ",\"rssi\":" + String(WiFi.RSSI());
  j += ",\"ip\":\"" + WiFi.localIP().toString() + "\"";
  j += ",\"now\":" + String(timeValid() ? (uint32_t)time(nullptr) : 0);
  j += "}";
  sendJson(j);
}

void handleLog() {
  String j = "[";
  for (int i = logCount - 1; i >= 0; i--) {           // newest first
    j += "{\"ts\":" + String(logs[i].ts) + ",\"n\":" + String(logs[i].pills) +
         ",\"t\":" + String(logs[i].type) + ",\"w\":" + String(logs[i].weight, 2) + "}";
    if (i > 0) j += ",";
  }
  j += "]";
  sendJson(j);
}

void handleZero() {
  scale.set_scale(CAL_FACTOR);
  scale.tare(15);
  prefs.putLong("off", scale.get_offset());
  haveZero = true; havePill = false; haveFull = false;
  haveStable = false; lowAlerted = false; orderPlaced = false;
  saveState();
  reply(true, "Empty bottle saved as zero.");
}

void handlePill() {
  if (!haveZero) return reply(false, "Do step 1 first.");
  float w = scale.get_units(15);
  if (w < 0.05f) return reply(false, "No pill detected. Put exactly one pill on the empty bottle.");
  pillW = w; havePill = true; haveFull = false;
  saveState();
  reply(true, "One pill weighs " + String(w, 3) + " g.");
}

void handlePillManual() {
  if (!haveZero) return reply(false, "Do step 1 first.");
  float g = server.arg("g").toFloat();
  if (g <= 0.001f) return reply(false, "Enter a pill weight in grams, e.g. 0.35");
  pillW = g; havePill = true; haveFull = false;
  saveState();
  reply(true, "Pill weight set to " + String(g, 3) + " g.");
}

void handleFull() {
  if (!havePill) return reply(false, "Do step 2 first.");
  float w = scale.get_units(15);
  if (w < pillW * 2) return reply(false, "Bottle looks nearly empty. Fill it with pills first.");
  fullNet = w; haveFull = true; haveStable = false;
  lowAlerted = false; orderPlaced = false;
  addLog(L_REFILL, pillsFor(w), w);
  saveState();
  reply(true, "Full bottle saved: about " + String(pillsFor(w)) + " pills.");
}

void handleTestOrder() { placeOrder(pillsFor(max(liveWeight, 0.0f)), max(liveWeight, 0.0f)); reply(true, "Test order sent."); }

void handleClearLog() { logCount = 0; saveLog(); reply(true, "Log cleared."); }

void handleReset() {
  haveZero = havePill = haveFull = false;
  pillW = fullNet = 0; lowAlerted = orderPlaced = false; haveStable = false;
  logCount = 0; saveLog(); saveState();
  reply(true, "Setup reset.");
}

// ---------- web page ----------
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Smart Pill Bottle</title>
<link rel="preconnect" href="https://fonts.googleapis.com">
<link rel="preconnect" href="https://fonts.gstatic.com" crossorigin>
<link href="https://fonts.googleapis.com/css2?family=Fraunces:opsz,wght@9..144,400;9..144,600&family=Figtree:wght@400;500;600&display=swap" rel="stylesheet">
<style>
:root{
  --bg:#EDF2F0; --card:#FFFFFF; --ink:#12302D; --muted:#5D7571; --line:#D8E3E0;
  --teal:#1E7A6C; --teal-soft:#DCEFEA; --amber:#C98A1B; --amber-soft:#F7ECD4;
  --red:#C2433A; --red-soft:#F7DEDB; --fill:#1E7A6C;
  --serif:'Fraunces',Georgia,'Times New Roman',serif;
  --sans:'Figtree','Segoe UI',system-ui,-apple-system,sans-serif;
}
*{box-sizing:border-box;margin:0}
body{background:var(--bg);color:var(--ink);font-family:var(--sans);line-height:1.5;padding:20px 16px 48px}
.wrap{max-width:1040px;margin:0 auto}
header{display:flex;justify-content:space-between;align-items:center;gap:12px;margin-bottom:22px}
h1{font-family:var(--serif);font-weight:600;font-size:1.6rem;letter-spacing:-.01em}
h2{font-family:var(--serif);font-weight:600;font-size:1.25rem;margin-bottom:4px}
.sub{color:var(--muted);font-size:.9rem}
.net{display:flex;align-items:center;gap:8px;font-size:.85rem;color:var(--muted);background:var(--card);border:1px solid var(--line);padding:6px 12px;border-radius:999px}
.dot{width:8px;height:8px;border-radius:50%;background:var(--teal)}
.dot.off{background:var(--red)}
.card{background:var(--card);border:1px solid var(--line);border-radius:18px;padding:22px}
.grid{display:grid;gap:16px;grid-template-columns:1fr}
@media(min-width:820px){.grid{grid-template-columns:380px 1fr}}
.hero{display:flex;flex-direction:column;align-items:center;text-align:center}
.bottle{width:190px;height:auto;margin:6px 0 10px}
.count{font-family:var(--serif);font-size:3.4rem;font-weight:600;line-height:1}
.count small{font-size:1.1rem;font-weight:400;color:var(--muted)}
.hero p{color:var(--muted);margin-top:6px;font-size:.95rem}
.stats{display:grid;grid-template-columns:1fr 1fr;gap:12px}
.stat{background:var(--bg);border-radius:12px;padding:14px}
.stat b{display:block;font-family:var(--serif);font-size:1.5rem;font-weight:600}
.stat span{color:var(--muted);font-size:.85rem}
.alert{display:none;border-radius:12px;padding:14px 16px;margin-bottom:16px;font-weight:500}
.alert.show{display:block}
.alert.low{background:var(--amber-soft);color:#7A5410}
.alert.ord{background:var(--red-soft);color:#8A2A23}
.alert.info{background:var(--teal-soft);color:#14574D}
.stack{display:flex;flex-direction:column;gap:16px}
.steps{display:grid;gap:10px;margin-top:14px}
.step{display:flex;gap:14px;align-items:center;padding:12px 14px;border:1px solid var(--line);border-radius:12px}
.step.now{border-color:var(--teal);background:var(--teal-soft)}
.step.done{opacity:.65}
.mark{flex:none;width:28px;height:28px;border-radius:50%;border:2px solid var(--line);display:grid;place-items:center;font-size:.8rem;font-weight:600}
.step.now .mark{border-color:var(--teal);color:var(--teal)}
.step.done .mark{background:var(--teal);border-color:var(--teal);color:#fff}
.step div.t{flex:1;min-width:0}
.step div.t b{display:block;font-size:.95rem}
.step div.t span{color:var(--muted);font-size:.83rem}
button{font:inherit;font-weight:600;font-size:.85rem;border:0;border-radius:10px;padding:9px 14px;cursor:pointer;background:var(--teal);color:#fff}
button:hover{filter:brightness(1.08)}
button:focus-visible,input:focus-visible{outline:3px solid #7CC4B8;outline-offset:2px}
button.ghost{background:transparent;color:var(--ink);border:1px solid var(--line)}
button.danger{background:transparent;color:var(--red);border:1px solid var(--red-soft)}
.manual{display:flex;gap:8px;margin-top:10px}
input{font:inherit;border:1px solid var(--line);border-radius:10px;padding:8px 10px;width:130px}
.logs table{width:100%;border-collapse:collapse;margin-top:10px}
.logs th{text-align:left;font-weight:500;color:var(--muted);font-size:.82rem;padding:8px 6px;border-bottom:1px solid var(--line)}
.logs td{padding:12px 6px;border-bottom:1px solid var(--line);font-size:.93rem}
.badge{display:inline-block;padding:3px 10px;border-radius:999px;font-size:.8rem;font-weight:600}
.b1{background:var(--teal-soft);color:#14574D}
.b2{background:#E3E9F7;color:#2A417F}
.b3{background:var(--amber-soft);color:#7A5410}
.b4{background:var(--red-soft);color:#8A2A23}
.empty{color:var(--muted);padding:26px 0;text-align:center}
.tools{display:flex;gap:8px;flex-wrap:wrap;margin-top:16px}
.head{display:flex;justify-content:space-between;align-items:flex-start;gap:10px}
#toast{position:fixed;left:50%;bottom:22px;transform:translateX(-50%) translateY(20px);background:var(--ink);color:#fff;padding:11px 18px;border-radius:12px;font-size:.9rem;opacity:0;pointer-events:none;transition:.25s;max-width:90vw}
#toast.show{opacity:1;transform:translateX(-50%)}
.wave{animation:slosh 5s ease-in-out infinite}
@keyframes slosh{0%,100%{transform:translateX(-4px)}50%{transform:translateX(4px)}}
@media(prefers-reduced-motion:reduce){.wave{animation:none}}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div>
      <h1>Smart Pill Bottle</h1>
      <div class="sub" id="clock">Connecting…</div>
    </div>
    <div class="net"><span class="dot" id="dot"></span><span id="netTxt">Offline</span></div>
  </header>

  <div class="alert info" id="aLift">Bottle is lifted off the base. Readings resume when it is back in place.</div>
  <div class="alert low" id="aLow"></div>
  <div class="alert ord" id="aOrd"></div>

  <div class="grid">
    <section class="card hero">
      <svg class="bottle" viewBox="0 0 120 200" aria-label="Pill level">
        <defs>
          <clipPath id="clip"><rect x="20" y="50" width="80" height="140" rx="16"/></clipPath>
        </defs>
        <rect x="20" y="50" width="80" height="140" rx="16" fill="#E6EEEC"/>
        <g clip-path="url(#clip)">
          <rect id="level" class="wave" x="10" y="190" width="110" height="140" style="fill:var(--fill);transition:y .8s ease,fill .4s"/>
        </g>
        <rect x="20" y="50" width="80" height="140" rx="16" fill="none" stroke="#12302D" stroke-width="3"/>
        <rect x="14" y="16" width="92" height="30" rx="8" fill="#12302D"/>
        <rect x="30" y="86" width="60" height="50" rx="6" fill="#fff" opacity=".9"/>
        <rect x="38" y="96" width="44" height="5" rx="2.5" fill="#12302D" opacity=".75"/>
        <rect x="38" y="108" width="30" height="4" rx="2" fill="#12302D" opacity=".35"/>
        <rect x="38" y="118" width="36" height="4" rx="2" fill="#12302D" opacity=".35"/>
      </svg>
      <div class="count"><span id="pills">–</span> <small id="of"></small></div>
      <p id="heroTxt">Waiting for setup</p>
    </section>

    <div class="stack">
      <section class="card">
        <div class="stats">
          <div class="stat"><b id="sW">–</b><span>Weight on base</span></div>
          <div class="stat"><b id="sP">–</b><span>Weight of one pill</span></div>
          <div class="stat"><b id="sF">–</b><span>Weight when full</span></div>
          <div class="stat"><b id="sT">–</b><span>Reorder level</span></div>
        </div>
      </section>

      <section class="card" id="setup">
        <div class="head">
          <div><h2>Set up your bottle</h2><div class="sub" id="setupSub">Three quick steps. Keep the bottle still while it measures.</div></div>
        </div>
        <div class="steps">
          <div class="step" id="st0"><div class="mark">1</div><div class="t"><b>Empty bottle</b><span>Place the empty bottle on the base, then press Measure.</span></div><button onclick="act('zero')">Measure</button></div>
          <div class="step" id="st1"><div class="mark">2</div><div class="t"><b>One pill</b><span>Drop one pill into the empty bottle, then press Measure.</span></div><button onclick="act('pill')">Measure</button></div>
          <div class="step" id="st2"><div class="mark">3</div><div class="t"><b>Full bottle</b><span>Fill the bottle with pills, then press Measure.</span></div><button onclick="act('full')">Measure</button></div>
        </div>
        <div class="manual">
          <input id="manualG" type="number" step="0.001" min="0" placeholder="Pill weight (g)">
          <button class="ghost" onclick="manual()">Enter pill weight by hand</button>
        </div>
      </section>
    </div>
  </div>

  <section class="card logs" style="margin-top:16px">
    <div class="head">
      <div><h2>Dose log</h2><div class="sub">Every time pills leave the bottle, with date and time.</div></div>
    </div>
    <div id="logBox"></div>
    <div class="tools">
      <button class="ghost" onclick="act('testorder')">Send a test order</button>
      <button class="danger" onclick="if(confirm('Clear the whole log?'))act('clearlog')">Clear log</button>
      <button class="danger" onclick="if(confirm('Reset setup and log?'))act('reset')">Reset everything</button>
    </div>
  </section>
</div>
<div id="toast"></div>

<script>
const $=id=>document.getElementById(id);
const TYPES={1:['Dose taken','b1'],2:['Bottle filled','b2'],3:['Low stock','b3'],4:['Order placed','b4']};
let toastT;
function toast(m){const t=$('toast');t.textContent=m;t.classList.add('show');clearTimeout(toastT);toastT=setTimeout(()=>t.classList.remove('show'),3200)}
function fmtDate(ts){return ts?new Date(ts*1000).toLocaleDateString(undefined,{day:'numeric',month:'short',year:'numeric'}):'–'}
function fmtTime(ts){return ts?new Date(ts*1000).toLocaleTimeString(undefined,{hour:'numeric',minute:'2-digit',second:'2-digit'}):'Clock not synced'}

async function act(path){
  try{const r=await fetch('/api/'+path,{method:'POST'});const j=await r.json();toast(j.msg);poll();logs()}
  catch(e){toast('Could not reach the bottle. Check Wi-Fi.')}
}
async function manual(){
  const g=$('manualG').value;
  try{const r=await fetch('/api/pillweight?g='+encodeURIComponent(g),{method:'POST'});const j=await r.json();toast(j.msg);poll()}
  catch(e){toast('Could not reach the bottle. Check Wi-Fi.')}
}

async function poll(){
  try{
    const s=await (await fetch('/api/status')).json();
    $('dot').className='dot';$('netTxt').textContent=s.ip+'  ·  '+s.rssi+' dBm';
    $('clock').textContent=s.now?new Date(s.now*1000).toLocaleString(undefined,{weekday:'long',day:'numeric',month:'long',hour:'numeric',minute:'2-digit'}):'Waiting for network time…';

    $('sW').textContent=s.weight.toFixed(2)+' g';
    $('sP').textContent=s.pillW>0?s.pillW.toFixed(3)+' g':'–';
    $('sF').textContent=s.fullNet>0?s.fullNet.toFixed(2)+' g':'–';
    $('sT').textContent=s.fullNet>0?(s.fullNet*s.lowPct/100).toFixed(2)+' g':'–';

    for(let i=0;i<3;i++){const e=$('st'+i);e.className='step'+(s.step>i?' done':'')+(s.step===i?' now':'')}
    $('setupSub').textContent=s.step===3?'Setup complete. You only need this again with a new bottle or pill.':'Three quick steps. Keep the bottle still while it measures.';

    if(s.step===3){
      $('pills').textContent=s.pills;$('of').textContent='of '+s.total+' pills';
      $('heroTxt').textContent=s.pct.toFixed(0)+'% of the original supply left';
      const y=190-140*(s.pct/100);$('level').setAttribute('y',y);
      $('level').style.fill=s.pct<=s.lowPct?'var(--red)':s.pct<=30?'var(--amber)':'var(--teal)';
    }else{
      $('pills').textContent='–';$('of').textContent='';
      $('heroTxt').textContent='Finish setup to start counting pills';
      $('level').setAttribute('y',190);
    }

    $('aLift').classList.toggle('show',s.lifted);
    $('aLow').classList.toggle('show',s.low);
    if(s.low)$('aLow').textContent='Low stock: only '+s.pills+' pills left, below the '+s.lowPct+'% reorder level.';
    $('aOrd').classList.toggle('show',s.ordered);
    if(s.ordered)$('aOrd').textContent='Refill ordered'+(s.orderTs?' on '+fmtDate(s.orderTs)+' at '+fmtTime(s.orderTs):'')+'. Fill the bottle when it arrives to clear this notice.';
  }catch(e){
    $('dot').className='dot off';$('netTxt').textContent='Bottle offline';
  }
}

async function logs(){
  try{
    const l=await (await fetch('/api/log')).json();
    if(!l.length){$('logBox').innerHTML='<div class="empty">No doses yet. Take a pill out and it will appear here.</div>';return}
    let h='<table><tr><th>Date</th><th>Time</th><th>Event</th><th>Pills</th><th>Left in bottle</th></tr>';
    for(const e of l){
      const t=TYPES[e.t]||['Event','b1'];
      const sign=e.t===1?'−'+e.n:e.t===2?'+'+e.n:e.n;
      h+=`<tr><td>${fmtDate(e.ts)}</td><td>${fmtTime(e.ts)}</td><td><span class="badge ${t[1]}">${t[0]}</span></td><td>${sign}</td><td>${e.w.toFixed(2)} g</td></tr>`;
    }
    $('logBox').innerHTML=h+'</table>';
  }catch(e){}
}
poll();logs();setInterval(poll,1500);setInterval(logs,4000);
</script>
</body>
</html>
)rawliteral";

// ---------- setup / loop ----------
void setup() {
  Serial.begin(115200);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  scale.begin(DT_PIN, SCK_PIN);
  scale.set_scale(CAL_FACTOR);

  prefs.begin("pillbottle", false);
  loadState();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting to Wi-Fi");
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) { delay(400); Serial.print("."); }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\nOpen this in your browser: http://");
    Serial.println(WiFi.localIP());
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");   // browser shows your local time zone
  } else {
    Serial.println("\nWi-Fi failed. Check name and password, then reset the board.");
  }

  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", INDEX_HTML); });
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/log", HTTP_GET, handleLog);
  server.on("/api/zero", HTTP_POST, handleZero);
  server.on("/api/pill", HTTP_POST, handlePill);
  server.on("/api/pillweight", HTTP_POST, handlePillManual);
  server.on("/api/full", HTTP_POST, handleFull);
  server.on("/api/testorder", HTTP_POST, handleTestOrder);
  server.on("/api/clearlog", HTTP_POST, handleClearLog);
  server.on("/api/reset", HTTP_POST, handleReset);
  server.begin();
}

void loop() {
  server.handleClient();

  // reconnect if Wi-Fi drops
  static uint32_t lastWifi = 0;
  if (WiFi.status() != WL_CONNECTED && millis() - lastWifi > 15000) {
    lastWifi = millis();
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }

  static uint32_t lastRead = 0;
  if (millis() - lastRead >= 250 && scale.is_ready()) {
    lastRead = millis();
    liveWeight = scale.get_units(2);
    processWeight(liveWeight);
  }
}
