/*
 * ESP32 Power & Schedule Controller
 * ==================================
 * Hosts a WiFi access point with a web-based control panel
 * for simple ON/OFF power control and timed ON/OFF cycling
 * via a 5V relay module (or MOSFET) on pin D5.
 *
 * Hardware (Arduino Nano ESP32, default Arduino pin numbering):
 *   - Relay Signal (S) -> D5 (GPIO 8)
 *   - Relay VCC (V/+)  -> VBUS (5V)
 *   - Relay GND (G)    -> GND
 *
 * WiFi AP: "ESP32-PulseCtrl" / password: "electrolysis"
 * Web UI:  http://192.168.4.1
 */

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <math.h>

// ─── Configuration ───────────────────────────────────────
#define RELAY_PIN       D5        // Physical pin D5 on Nano ESP32 (GPIO 8)
#define LED_PIN         LED_BUILTIN

const char* AP_SSID = "ESP32-PulseCtrl";
const char* AP_PASS = "electrolysis";   // min 8 chars
String staSsid = "";
String staPass = "";
bool   mdnsStarted = false;

// ─── State & Config ──────────────────────────────────────
struct PowerConfig {
  float    onMinutes;      // ON duration in minutes (0.05 - 1440)
  float    offMinutes;     // OFF duration in minutes (0.05 - 1440)
  uint32_t repeatLimit;    // 0 = repeat forever, N = stop after N cycles
  uint16_t autoStopMin;    // 0 = disabled, N = overall safety shutoff in minutes
  bool     invertOutput;   // false = Active-HIGH, true = Active-LOW (common 5V relay)
};

PowerConfig cfg = {
  .onMinutes    = 5.0f,
  .offMinutes   = 5.0f,
  .repeatLimit  = 0,
  .autoStopMin  = 0,
  .invertOutput = false
};

bool          manualOn       = false;
bool          schedRunning   = false;
bool          schedPaused    = false;
bool          inOffPhase     = false;
bool          relayActive    = false;
uint32_t      cyclesDone     = 0;
unsigned long sessionStartMs = 0;
unsigned long phaseStartMs   = 0;
unsigned long pausedRemMs    = 0;
unsigned long pausedRunMs    = 0;

WebServer server(80);
Preferences prefs;

// ─── Cloud MQTT (for GitHub Pages / public web UI) ──────
#define MQTT_HOST   "broker.emqx.io"
#define MQTT_PORT   1883
#define MQTT_PREFIX "pulse-ctrl-7e3a9b21"

WiFiClient   wifiNetClient;
PubSubClient mqtt(wifiNetClient);
unsigned long lastMqttTryMs = 0;
unsigned long lastMqttPubMs = 0;

// ─── Helpers ─────────────────────────────────────────────
void clampConfig() {
  if (!isfinite(cfg.onMinutes) || cfg.onMinutes < 0.05f) cfg.onMinutes = 0.05f;
  if (cfg.onMinutes > 1440.0f) cfg.onMinutes = 1440.0f;

  if (!isfinite(cfg.offMinutes) || cfg.offMinutes < 0.05f) cfg.offMinutes = 0.05f;
  if (cfg.offMinutes > 1440.0f) cfg.offMinutes = 1440.0f;

  if (cfg.repeatLimit > 100000UL) cfg.repeatLimit = 100000UL;
  if (cfg.autoStopMin > 1440) cfg.autoStopMin = 1440;
}

unsigned long getOnDurationMs() {
  unsigned long ms = (unsigned long)llround((double)cfg.onMinutes * 60000.0);
  return ms < 1000UL ? 1000UL : ms;
}

unsigned long getOffDurationMs() {
  unsigned long ms = (unsigned long)llround((double)cfg.offMinutes * 60000.0);
  return ms < 1000UL ? 1000UL : ms;
}

void setRelayPin(bool on) {
  relayActive = on;
  digitalWrite(RELAY_PIN, (on ^ cfg.invertOutput) ? HIGH : LOW);
  digitalWrite(LED_PIN, on ? HIGH : LOW);
}

void stopAll() {
  manualOn     = false;
  schedRunning = false;
  schedPaused  = false;
  inOffPhase   = false;
  pausedRemMs  = 0;
  pausedRunMs  = 0;
  setRelayPin(false);
}

void startSchedule() {
  clampConfig();
  manualOn       = false;
  schedRunning   = true;
  schedPaused    = false;
  inOffPhase     = false;
  cyclesDone     = 0;
  pausedRemMs    = 0;
  pausedRunMs    = 0;
  sessionStartMs = millis();
  phaseStartMs   = sessionStartMs;
  setRelayPin(true);
}

void togglePauseSchedule() {
  if (!schedRunning) return;
  unsigned long now = millis();
  unsigned long durMs = inOffPhase ? getOffDurationMs() : getOnDurationMs();
  if (!schedPaused) {
    unsigned long elapsed = now - phaseStartMs;
    pausedRemMs = (elapsed < durMs) ? (durMs - elapsed) : 0;
    pausedRunMs = now - sessionStartMs;
    schedPaused = true;
    setRelayPin(false);
  } else {
    unsigned long elapsed = (pausedRemMs <= durMs) ? (durMs - pausedRemMs) : 0;
    phaseStartMs   = now - elapsed;
    sessionStartMs = now - pausedRunMs;
    schedPaused    = false;
    setRelayPin(!inOffPhase);
  }
}

// ─── Preferences (NVS) Save / Load ───────────────────────
void saveConfig() {
  prefs.begin("powerctrl", false);
  prefs.putFloat("onMin", cfg.onMinutes);
  prefs.putFloat("offMin", cfg.offMinutes);
  prefs.putUInt("limit", cfg.repeatLimit);
  prefs.putUShort("autoMin", cfg.autoStopMin);
  prefs.putBool("invert", cfg.invertOutput);
  prefs.putBool("init", true);
  prefs.end();
}

void loadConfig() {
  prefs.begin("powerctrl", true);
  if (prefs.getBool("init", false)) {
    cfg.onMinutes    = prefs.getFloat("onMin", 5.0f);
    cfg.offMinutes   = prefs.getFloat("offMin", 5.0f);
    cfg.repeatLimit  = prefs.getUInt("limit", 0);
    cfg.autoStopMin  = prefs.getUShort("autoMin", 0);
    cfg.invertOutput = prefs.getBool("invert", false);
    Serial.println("Config loaded from NVS.");
  }
  prefs.end();

  // Also preserve any saved Wi-Fi credentials from previous namespace if not yet in powerctrl
  prefs.begin("powerctrl", true);
  staSsid = prefs.getString("staSsid", "");
  staPass = prefs.getString("staPass", "");
  prefs.end();
  if (staSsid.length() == 0) {
    prefs.begin("pulsectrl", true);
    staSsid = prefs.getString("staSsid", "");
    staPass = prefs.getString("staPass", "");
    prefs.end();
  }
  clampConfig();
}

// ─── Web UI HTML ─────────────────────────────────────────
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Power Controller</title>
<style>
  *{box-sizing:border-box;margin:0;padding:0}
  body{font-family:'Segoe UI',system-ui,sans-serif;background:#0f1117;color:#e0e0e0;min-height:100vh;display:flex;justify-content:center;padding:18px}
  .container{max-width:460px;width:100%}
  h1{text-align:center;font-size:1.4em;margin-bottom:4px;color:#60a5fa}
  .sub{text-align:center;font-size:0.8em;color:#7c8598;margin-bottom:18px}
  .card{background:#1a1d27;border:1px solid #2a2d3a;border-radius:12px;padding:18px;margin-bottom:14px}
  .card h2{font-size:0.95em;color:#94a3b8;margin-bottom:14px;border-bottom:1px solid #2a2d3a;padding-bottom:8px;display:flex;justify-content:space-between;align-items:center}
  .badge{font-size:0.75em;background:#0f1117;color:#60a5fa;padding:2px 8px;border-radius:999px;border:1px solid #2a2d3a;font-family:monospace}
  .row{display:flex;align-items:center;justify-content:space-between;margin-bottom:12px;gap:10px}
  .row:last-child{margin-bottom:0}
  label{font-size:0.9em;color:#cbd5e1}
  input[type=number]{width:110px;padding:8px 10px;border:1px solid #3a3d4a;border-radius:8px;background:#0f1117;color:#e0e0e0;font-size:0.95em;text-align:right;font-family:monospace}
  input[type=number]:focus,.txt-in:focus{outline:none;border-color:#60a5fa}
  .txt-in{width:165px;padding:8px 10px;border:1px solid #3a3d4a;border-radius:8px;background:#0f1117;color:#e0e0e0;font-size:0.9em}
  .btn-group{display:flex;gap:10px;margin-top:12px}
  button{flex:1;padding:13px;border:none;border-radius:10px;font-size:1em;font-weight:600;cursor:pointer;transition:all 0.15s}
  button:disabled{background:#252836 !important;color:#64748b !important;cursor:not-allowed;opacity:0.65}
  .btn-on{background:#22c55e;color:#000}
  .btn-on:hover:not(:disabled){background:#16a34a}
  .btn-off{background:#ef4444;color:#fff}
  .btn-off:hover:not(:disabled){background:#dc2626}
  .btn-sched{background:#3b82f6;color:#fff}
  .btn-sched:hover:not(:disabled){background:#2563eb}
  .btn-sched.running{background:#ef4444;color:#fff}
  .btn-sched.running:hover:not(:disabled){background:#dc2626}
  .btn-pause{background:#f59e0b;color:#000;flex:0.75}
  .btn-pause:hover:not(:disabled){background:#d97706}
  .btn-pause.paused{background:#22c55e;color:#000}
  .btn-pause.paused:hover:not(:disabled){background:#16a34a}
  .btn-save{background:#334155;color:#e2e8f0;flex:0.55}
  .btn-save:hover:not(:disabled){background:#475569}
  .btn-sm{padding:9px 12px;font-size:0.88em;border-radius:8px}
  .stats{display:grid;grid-template-columns:1fr 1fr;gap:10px}
  .stat{background:#0f1117;border-radius:8px;padding:12px;text-align:center}
  .stat .num{font-size:1.25em;font-weight:700;color:#60a5fa;font-family:monospace}
  .stat .lbl{font-size:0.74em;color:#7c8598;margin-top:4px}
  .timing{font-family:monospace;font-size:0.83em;color:#94a3b8;text-align:center;margin-top:10px;padding:9px;background:#0f1117;border-radius:8px}
  .toast{text-align:center;font-size:0.85em;color:#22c55e;min-height:20px;margin-top:8px}
</style>
</head>
<body>
<div class="container">
  <h1>&#9889; Power Controller</h1>
  <p class="sub">Nano ESP32 Relay Control &bull; Output Pin <strong>D5</strong></p>

  <div class="card">
    <h2>Status <span class="badge" id="modeBadge">Idle</span></h2>
    <div class="stats">
      <div class="stat"><div class="num" id="relayState">OFF</div><div class="lbl">Power Output</div></div>
      <div class="stat"><div class="num" id="phaseRem">-</div><div class="lbl">Next Switch</div></div>
      <div class="stat"><div class="num" id="cycleCount">-</div><div class="lbl">Cycles Done</div></div>
      <div class="stat"><div class="num" id="uptime">-</div><div class="lbl">Run Time</div></div>
    </div>
  </div>

  <div class="card">
    <h2>1. Manual Power (ON / OFF)</h2>
    <div class="btn-group" style="margin-top:0">
      <button class="btn-on" id="manOnBtn" onclick="setManual(1)">&#9889; Turn ON</button>
      <button class="btn-off" id="manOffBtn" onclick="setManual(0)" disabled>&#9209; Turn OFF</button>
    </div>
  </div>

  <div class="card">
    <h2>2. Timed Schedule (Minutes)</h2>
    <div class="row">
      <label for="onMin">ON duration (min)</label>
      <input type="number" id="onMin" value="5" min="0.05" max="1440" step="any">
    </div>
    <div class="row">
      <label for="offMin">OFF duration (min)</label>
      <input type="number" id="offMin" value="5" min="0.05" max="1440" step="any">
    </div>
    <div class="row">
      <label for="repeatLimit">Total cycles (0 = &infin;)</label>
      <input type="number" id="repeatLimit" value="0" min="0" max="100000">
    </div>
    <div class="row">
      <label for="autoStopMin">Auto-stop timer (min, 0 = off)</label>
      <input type="number" id="autoStopMin" value="0" min="0" max="1440">
    </div>
    <div class="timing" id="schedSummary">ON 5 min &rarr; OFF 5 min &rarr; Repeat</div>
    <div class="btn-group">
      <button class="btn-sched" id="schedBtn" onclick="toggleSchedule()">&#9654; Start</button>
      <button class="btn-pause" id="pauseBtn" onclick="togglePause()" disabled>&#9208; Pause</button>
      <button class="btn-save" onclick="saveSettings()">&#128190; Save</button>
    </div>
  </div>

  <div class="toast" id="toast"></div>

  <div class="card" style="margin-top:6px">
    <h2>Wi-Fi Network <span class="badge" id="wifiBadge">AP Only</span></h2>
    <div class="timing" id="wifiInfo" style="margin-top:0;margin-bottom:12px">Hotspot: ESP32-PulseCtrl (192.168.4.1)</div>
    <div class="row">
      <label for="staSsid">Home Wi-Fi Name (2.4 GHz)</label>
      <input type="text" class="txt-in" id="staSsid" placeholder="SSID">
    </div>
    <div class="row">
      <label for="staPass">Password</label>
      <input type="password" class="txt-in" id="staPass" placeholder="Password">
    </div>
    <div class="btn-group" style="margin-top:10px">
      <button class="btn-sched btn-sm" onclick="saveWifi()">Connect &amp; Save</button>
      <button class="btn-save btn-sm" style="flex:0.5" onclick="clearWifi()">Clear</button>
    </div>
  </div>
</div>

<script>
const onMinEl      = document.getElementById('onMin');
const offMinEl     = document.getElementById('offMin');
const repeatEl     = document.getElementById('repeatLimit');
const autoStopEl   = document.getElementById('autoStopMin');
const schedSummary = document.getElementById('schedSummary');
const toastEl      = document.getElementById('toast');

let schedRunning = false;
let initialized  = false;
let debounceT    = null;

function clamp(v, lo, hi) { return Math.min(hi, Math.max(lo, v)); }

function fmtSec(s) {
  const sec = Math.max(0, Math.floor(s));
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  const r = sec % 60;
  if (h > 0) return h + 'h ' + m + 'm ' + r + 's';
  if (m > 0) return m + 'm ' + r + 's';
  return r + 's';
}

function showToast(msg, isErr) {
  toastEl.textContent = msg;
  toastEl.style.color = isErr ? '#ef4444' : '#22c55e';
  clearTimeout(showToast._t);
  showToast._t = setTimeout(() => { toastEl.textContent = ''; }, 2400);
}

function getFormValues() {
  let onM = parseFloat(onMinEl.value);
  if (!Number.isFinite(onM)) onM = 5;
  onM = clamp(onM, 0.05, 1440);

  let offM = parseFloat(offMinEl.value);
  if (!Number.isFinite(offM)) offM = 5;
  offM = clamp(offM, 0.05, 1440);

  let rep = parseInt(repeatEl.value, 10);
  if (!Number.isFinite(rep)) rep = 0;
  rep = clamp(rep, 0, 100000);

  let am = parseInt(autoStopEl.value, 10);
  if (!Number.isFinite(am)) am = 0;
  am = clamp(am, 0, 1440);

  return { onM, offM, rep, am };
}

function updatePreview() {
  const v = getFormValues();
  const repTxt = v.rep > 0 ? (v.rep + ' cycle' + (v.rep > 1 ? 's' : '')) : 'Repeat forever';
  schedSummary.textContent = 'ON ' + v.onM + ' min \u2192 OFF ' + v.offM + ' min (' + repTxt + ')';
}

function buildSetUrl() {
  const v = getFormValues();
  return '/set?on=' + v.onM + '&off=' + v.offM + '&limit=' + v.rep + '&automin=' + v.am;
}

function scheduleApply() {
  updatePreview();
  clearTimeout(debounceT);
  debounceT = setTimeout(() => {
    fetch(buildSetUrl()).then(r => r.json()).then(applyStatusData).catch(() => {});
  }, 200);
}

[onMinEl, offMinEl, repeatEl, autoStopEl].forEach(el => {
  el.addEventListener('change', scheduleApply);
  el.addEventListener('input', scheduleApply);
});

function setManual(on) {
  clearTimeout(debounceT);
  fetch(buildSetUrl())
    .then(() => fetch('/manual?on=' + on))
    .then(r => r.json())
    .then(applyStatusData)
    .catch(() => showToast('Command failed', true));
}

function toggleSchedule() {
  clearTimeout(debounceT);
  if (schedRunning) {
    fetch('/stop').then(r => r.json()).then(applyStatusData)
      .catch(() => showToast('Stop failed', true));
  } else {
    fetch(buildSetUrl())
      .then(() => fetch('/start'))
      .then(r => r.json())
      .then(applyStatusData)
      .catch(() => showToast('Start failed', true));
  }
}

function togglePause() {
  clearTimeout(debounceT);
  fetch('/pause').then(r => r.json()).then(applyStatusData)
    .catch(() => showToast('Pause failed', true));
}

function saveSettings() {
  clearTimeout(debounceT);
  fetch(buildSetUrl())
    .then(() => fetch('/save'))
    .then(r => r.json())
    .then(() => showToast('Settings saved to flash'))
    .catch(() => showToast('Save failed', true));
}

function saveWifi() {
  const s = document.getElementById('staSsid').value.trim();
  const p = document.getElementById('staPass').value;
  if (!s) { showToast('Enter a Wi-Fi name', true); return; }
  fetch('/wifi?ssid=' + encodeURIComponent(s) + '&pass=' + encodeURIComponent(p))
    .then(r => r.json())
    .then(() => showToast('Connecting to ' + s + '...'))
    .catch(() => showToast('Wi-Fi save failed', true));
}

function clearWifi() {
  fetch('/wifi?clear=1')
    .then(r => r.json())
    .then(() => {
      document.getElementById('staSsid').value = '';
      document.getElementById('staPass').value = '';
      showToast('Home Wi-Fi cleared');
    })
    .catch(() => showToast('Clear failed', true));
}

function applyStatusData(d) {
  if (!d || typeof d.relayOn === 'undefined') return;
  schedRunning = !!d.schedRunning;

  if (!initialized) {
    initialized = true;
    onMinEl.value    = d.onMin;
    offMinEl.value   = d.offMin;
    repeatEl.value   = d.limit;
    autoStopEl.value = d.autoStopMin;
    if (d.staSsid) document.getElementById('staSsid').value = d.staSsid;
    updatePreview();
  }

  const rs = document.getElementById('relayState');
  if (d.relayOn) {
    rs.textContent = 'ON';
    rs.style.color = '#22c55e';
  } else {
    rs.textContent = 'OFF';
    rs.style.color = '#ef4444';
  }

  const badge = document.getElementById('modeBadge');
  if (d.manualOn) {
    badge.textContent = 'Manual ON';
    badge.style.color = '#22c55e';
  } else if (d.schedRunning && d.schedPaused) {
    badge.textContent = 'Schedule: PAUSED';
    badge.style.color = '#f59e0b';
  } else if (d.schedRunning) {
    badge.textContent = d.inOffPhase ? 'Schedule: OFF Pause' : 'Schedule: ON';
    badge.style.color = d.inOffPhase ? '#f59e0b' : '#22c55e';
  } else {
    badge.textContent = 'Idle';
    badge.style.color = '#60a5fa';
  }

  document.getElementById('phaseRem').textContent =
    d.schedRunning ? (fmtSec(d.phaseRemSec) + (d.schedPaused ? ' (Paused)' : '')) : '-';

  document.getElementById('cycleCount').textContent =
    d.schedRunning ? (d.limit > 0 ? (d.cycles + ' / ' + d.limit) : String(d.cycles)) : '-';

  if (d.manualOn || d.schedRunning) {
    let up = fmtSec(d.runtimeSec);
    if (d.autoStopMin > 0) up += ' / ' + d.autoStopMin + 'm';
    document.getElementById('uptime').textContent = up;
  } else {
    document.getElementById('uptime').textContent = '-';
  }

  document.getElementById('manOnBtn').disabled  = !!d.manualOn;
  document.getElementById('manOffBtn').disabled = (!d.relayOn && !d.schedRunning);

  const sBtn = document.getElementById('schedBtn');
  sBtn.textContent = schedRunning ? '\u23F9 Stop' : '\u25B6 Start';
  sBtn.className = 'btn-sched' + (schedRunning ? ' running' : '');

  const pBtn = document.getElementById('pauseBtn');
  pBtn.disabled = !schedRunning;
  pBtn.textContent = d.schedPaused ? '\u25B6 Resume' : '\u23F8 Pause';
  pBtn.className = 'btn-pause' + (d.schedPaused ? ' paused' : '');

  const wBadge = document.getElementById('wifiBadge');
  const wInfo  = document.getElementById('wifiInfo');
  if (d.staConnected && d.staIp) {
    wBadge.textContent = d.mqttConnected ? 'Cloud + AP' : 'Wi-Fi + AP';
    wInfo.textContent = 'Home: http://' + d.staIp + ' | Cloud: ' + (d.mqttConnected ? 'Online' : 'Connecting...') + ' | AP: 192.168.4.1';
  } else if (d.staSsid) {
    wBadge.textContent = 'AP (Connecting)';
    wInfo.textContent = 'Connecting to "' + d.staSsid + '"... | AP: 192.168.4.1';
  } else {
    wBadge.textContent = 'AP Only';
    wInfo.textContent = 'Hotspot: ESP32-PulseCtrl (http://192.168.4.1)';
  }
}

function pollStatus() {
  fetch('/status').then(r => r.json()).then(applyStatusData).catch(() => {});
}

updatePreview();
pollStatus();
setInterval(pollStatus, 500);
</script>
</body>
</html>
)rawliteral";

// ─── JSON Status Builder ─────────────────────────────────
String buildStatusJson() {
  unsigned long now = millis();
  float runtime = 0.0f;
  if (schedRunning && schedPaused) {
    runtime = pausedRunMs / 1000.0f;
  } else if (manualOn || schedRunning) {
    runtime = (now - sessionStartMs) / 1000.0f;
  }

  float phaseRemSec = 0.0f;
  if (schedRunning) {
    if (schedPaused) {
      phaseRemSec = pausedRemMs / 1000.0f;
    } else {
      unsigned long durMs = inOffPhase ? getOffDurationMs() : getOnDurationMs();
      unsigned long elapsed = now - phaseStartMs;
      phaseRemSec = (elapsed < durMs) ? (durMs - elapsed) / 1000.0f : 0.0f;
    }
  }

  bool staConn = (WiFi.status() == WL_CONNECTED);
  String safeSsid = staSsid;
  safeSsid.replace("\\", "\\\\");
  safeSsid.replace("\"", "\\\"");

  String json = "{";
  json += "\"relayOn\":" + String(relayActive ? "true" : "false");
  json += ",\"manualOn\":" + String(manualOn ? "true" : "false");
  json += ",\"schedRunning\":" + String(schedRunning ? "true" : "false");
  json += ",\"schedPaused\":" + String(schedPaused ? "true" : "false");
  json += ",\"inOffPhase\":" + String(inOffPhase ? "true" : "false");
  json += ",\"onMin\":" + String(cfg.onMinutes, 2);
  json += ",\"offMin\":" + String(cfg.offMinutes, 2);
  json += ",\"limit\":" + String(cfg.repeatLimit);
  json += ",\"autoStopMin\":" + String(cfg.autoStopMin);
  json += ",\"invert\":" + String(cfg.invertOutput ? "true" : "false");
  json += ",\"cycles\":" + String(cyclesDone);
  json += ",\"phaseRemSec\":" + String(phaseRemSec, 1);
  json += ",\"runtimeSec\":" + String(runtime, 1);
  json += ",\"staConnected\":" + String(staConn ? "true" : "false");
  json += ",\"mqttConnected\":" + String(mqtt.connected() ? "true" : "false");
  json += ",\"staSsid\":\"" + safeSsid + "\"";
  json += ",\"staIp\":\"" + (staConn ? WiFi.localIP().toString() : String("")) + "\"";
  json += "}";
  return json;
}

// ─── API Handlers ────────────────────────────────────────
void handleRoot() {
  server.send(200, "text/html", INDEX_HTML);
}

void handleSet() {
  if (server.hasArg("on"))      cfg.onMinutes    = server.arg("on").toFloat();
  if (server.hasArg("off"))     cfg.offMinutes   = server.arg("off").toFloat();
  if (server.hasArg("limit"))   cfg.repeatLimit  = (uint32_t)server.arg("limit").toInt();
  if (server.hasArg("automin")) cfg.autoStopMin  = (uint16_t)server.arg("automin").toInt();
  if (server.hasArg("invert"))  cfg.invertOutput = (server.arg("invert").toInt() != 0);

  clampConfig();
  // Re-apply pin polarity immediately if invertOutput changed
  setRelayPin(relayActive);

  Serial.printf("SET on=%.2fmin off=%.2fmin limit=%lu auto=%umin invert=%d\n",
    cfg.onMinutes, cfg.offMinutes, (unsigned long)cfg.repeatLimit,
    cfg.autoStopMin, cfg.invertOutput ? 1 : 0);

  server.send(200, "application/json", buildStatusJson());
}

void handleManual() {
  bool turnOn = server.hasArg("on") ? (server.arg("on").toInt() != 0) : !manualOn;
  stopAll();
  if (turnOn) {
    manualOn = true;
    sessionStartMs = millis();
    setRelayPin(true);
    Serial.println(">>> MANUAL POWER ON");
  } else {
    Serial.println(">>> MANUAL POWER OFF");
  }
  server.send(200, "application/json", buildStatusJson());
}

void handleStart() {
  startSchedule();
  Serial.printf(">>> SCHEDULE STARTED (ON %.2fm / OFF %.2fm)\n", cfg.onMinutes, cfg.offMinutes);
  server.send(200, "application/json", buildStatusJson());
}

void handleStop() {
  stopAll();
  Serial.println(">>> STOPPED");
  server.send(200, "application/json", buildStatusJson());
}

void handlePause() {
  togglePauseSchedule();
  Serial.println(schedPaused ? ">>> SCHEDULE PAUSED" : ">>> SCHEDULE RESUMED");
  server.send(200, "application/json", buildStatusJson());
}

void handleSave() {
  saveConfig();
  Serial.println("Settings saved to NVS.");
  server.send(200, "application/json", "{\"saved\":true}");
}

void handleStatus() {
  server.send(200, "application/json", buildStatusJson());
}

void handleWifi() {
  bool doClear = server.hasArg("clear") && server.arg("clear").toInt() == 1;
  if (doClear) {
    staSsid = "";
    staPass = "";
  } else if (server.hasArg("ssid")) {
    staSsid = server.arg("ssid");
    staPass = server.arg("pass") ? server.arg("pass") : "";
  }

  prefs.begin("powerctrl", false);
  prefs.putString("staSsid", staSsid);
  prefs.putString("staPass", staPass);
  prefs.end();

  server.send(200, "application/json", "{\"ok\":true}");

  if (doClear || staSsid.length() == 0) {
    mqtt.disconnect();
    WiFi.disconnect(false, true);
    WiFi.mode(WIFI_AP);
    mdnsStarted = false;
    Serial.println("Cleared home Wi-Fi credentials; AP only.");
  } else {
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(staSsid.c_str(), staPass.c_str());
    mdnsStarted = false;
    Serial.printf("Connecting to home Wi-Fi: %s\n", staSsid.c_str());
  }
}

// ─── MQTT Handlers ───────────────────────────────────────
void publishMqttStatus() {
  if (mqtt.connected()) {
    String js = buildStatusJson();
    mqtt.publish(MQTT_PREFIX "/status", js.c_str(), true);
  }
}

void applyMqttKv(const String& kv) {
  int eq = kv.indexOf('=');
  if (eq <= 0) return;
  String k = kv.substring(0, eq);
  String v = kv.substring(eq + 1);
  if (k == "on")           cfg.onMinutes    = v.toFloat();
  else if (k == "off")     cfg.offMinutes   = v.toFloat();
  else if (k == "limit")   cfg.repeatLimit  = (uint32_t)v.toInt();
  else if (k == "automin") cfg.autoStopMin  = (uint16_t)v.toInt();
  else if (k == "invert")  cfg.invertOutput = (v.toInt() != 0);
}

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  (void)topic;
  String cmd;
  cmd.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) cmd += (char)payload[i];
  cmd.trim();

  if (cmd == "MANUAL:1") {
    stopAll();
    manualOn = true;
    sessionStartMs = millis();
    setRelayPin(true);
    Serial.println(">>> MQTT MANUAL ON");
  } else if (cmd == "MANUAL:0") {
    stopAll();
    Serial.println(">>> MQTT MANUAL OFF");
  } else if (cmd == "START") {
    startSchedule();
    Serial.println(">>> MQTT SCHEDULE START");
  } else if (cmd == "STOP") {
    stopAll();
    Serial.println(">>> MQTT STOP");
  } else if (cmd == "PAUSE") {
    togglePauseSchedule();
    Serial.println(schedPaused ? ">>> MQTT PAUSED" : ">>> MQTT RESUMED");
  } else if (cmd == "SAVE") {
    saveConfig();
    Serial.println(">>> MQTT SAVED");
  } else if (cmd.startsWith("WIFI:")) {
    String q = cmd.substring(5);
    if (q == "CLEAR") {
      staSsid = "";
      staPass = "";
      prefs.begin("powerctrl", false);
      prefs.putString("staSsid", staSsid);
      prefs.putString("staPass", staPass);
      prefs.end();
      publishMqttStatus();
      mqtt.disconnect();
      WiFi.disconnect(false, true);
      WiFi.mode(WIFI_AP);
      mdnsStarted = false;
      Serial.println(">>> MQTT WIFI CLEARED");
      return;
    }
    int sep = q.indexOf('\n');
    if (sep > 0) {
      staSsid = q.substring(0, sep);
      staPass = q.substring(sep + 1);
      prefs.begin("powerctrl", false);
      prefs.putString("staSsid", staSsid);
      prefs.putString("staPass", staPass);
      prefs.end();
      WiFi.mode(WIFI_AP_STA);
      WiFi.begin(staSsid.c_str(), staPass.c_str());
      mdnsStarted = false;
      Serial.printf(">>> MQTT WIFI SET: %s\n", staSsid.c_str());
    }
  } else if (cmd.startsWith("SET:")) {
    String q = cmd.substring(4);
    int start = 0;
    while (start < (int)q.length()) {
      int amp = q.indexOf('&', start);
      if (amp < 0) amp = q.length();
      applyMqttKv(q.substring(start, amp));
      start = amp + 1;
    }
    clampConfig();
    setRelayPin(relayActive);
  }
  publishMqttStatus();
}

void ensureMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) {
    mqtt.loop();
    if (millis() - lastMqttPubMs >= 1000) {
      lastMqttPubMs = millis();
      publishMqttStatus();
    }
    return;
  }
  unsigned long now = millis();
  if (now - lastMqttTryMs < 5000) return;
  lastMqttTryMs = now;

  String cid = "esp32-pwr-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  if (mqtt.connect(cid.c_str())) {
    mqtt.subscribe(MQTT_PREFIX "/cmd");
    publishMqttStatus();
    Serial.println(">>> MQTT CONNECTED (broker.emqx.io)");
  }
}

// ─── Setup ───────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== ESP32 Power & Schedule Controller ===");

  pinMode(RELAY_PIN, OUTPUT);
  pinMode(LED_PIN, OUTPUT);
  loadConfig();
  setRelayPin(false);

  if (staSsid.length() > 0) {
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(staSsid.c_str(), staPass.c_str());
    Serial.printf("Connecting to Wi-Fi: %s", staSsid.c_str());
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 5000) {
      delay(250);
      Serial.print(".");
    }
    Serial.println();
    WiFi.softAP(AP_SSID, AP_PASS);
    if (WiFi.status() == WL_CONNECTED) {
      Serial.print("Home Wi-Fi IP: ");
      Serial.println(WiFi.localIP());
      if (MDNS.begin("pulsectrl")) {
        mdnsStarted = true;
        Serial.println("mDNS ready: http://pulsectrl.local");
      }
    } else {
      Serial.println("Home Wi-Fi still connecting in background; AP active.");
    }
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASS);
  }
  Serial.print("AP started: ");
  Serial.println(AP_SSID);
  Serial.print("AP IP: ");
  Serial.println(WiFi.softAPIP());

  server.on("/",       handleRoot);
  server.on("/set",    handleSet);
  server.on("/manual", handleManual);
  server.on("/start",  handleStart);
  server.on("/pause",  handlePause);
  server.on("/stop",   handleStop);
  server.on("/save",   handleSave);
  server.on("/status", handleStatus);
  server.on("/wifi",   handleWifi);
  server.begin();

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(512);

  Serial.println("Web server started on http://192.168.4.1");
  Serial.printf("Relay output: physical pin D5 | ON=%.2fm OFF=%.2fm\n", cfg.onMinutes, cfg.offMinutes);
  Serial.println("Ready!\n");
}

// ─── Loop ────────────────────────────────────────────────
void loop() {
  server.handleClient();
  ensureMqtt();

  if (staSsid.length() > 0 && WiFi.status() == WL_CONNECTED && !mdnsStarted) {
    if (MDNS.begin("pulsectrl")) {
      mdnsStarted = true;
      Serial.print("Home Wi-Fi connected! IP: ");
      Serial.println(WiFi.localIP());
      Serial.println("mDNS ready: http://pulsectrl.local");
    }
  }

  unsigned long now = millis();

  if (schedRunning && !schedPaused) {
    if (!inOffPhase) {
      if (now - phaseStartMs >= getOnDurationMs()) {
        cyclesDone++;
        setRelayPin(false);
        if (cfg.repeatLimit > 0 && cyclesDone >= cfg.repeatLimit) {
          schedRunning = false;
          Serial.println(">>> SCHEDULE COMPLETE");
        } else {
          inOffPhase = true;
          phaseStartMs = now;
          Serial.printf(">>> CYCLE %lu ON DONE -> OFF PAUSE (%.2fm)\n",
                        (unsigned long)cyclesDone, cfg.offMinutes);
        }
      }
    } else {
      if (now - phaseStartMs >= getOffDurationMs()) {
        inOffPhase = false;
        phaseStartMs = now;
        setRelayPin(true);
        Serial.printf(">>> OFF PAUSE DONE -> ON (%.2fm)\n", cfg.onMinutes);
      }
    }
  }

  if ((manualOn || (schedRunning && !schedPaused)) && cfg.autoStopMin > 0) {
    unsigned long limitMs = (unsigned long)cfg.autoStopMin * 60000UL;
    if (now - sessionStartMs >= limitMs) {
      stopAll();
      Serial.println(">>> AUTO-STOP TIMER EXPIRED");
    }
  }
}
