#include <WiFi.h>
#include <WebServer.h>
#include <PubSubClient.h>   // Library Manager: "PubSubClient" by Nick O'Leary
#include "secrets.h"
#include "game_html.h"   // generated from web/game.html (python3 tools/embed_html.py)

// ====== UART กับ STM32 ======
#define STM_RX_PIN 18
#define STM_TX_PIN 17

WebServer server(80);

String stmLine = "";
String pcLine  = "";

int latestAmp   = 0;
int latestWarn  = 200;
int latestAlert = 400;
int latestState = 0; // 0=QUIET, 1=WARN, 2=ALERT
unsigned long lastStmMs = 0;

// ====== Roar Games & IoT state (from STM32) ======
int roarSeq  = 0;   // increments on every "RES,<peak>,<hold_ms>,<pass>"
int roarPeak = 0;
int roarHold = 0;
int roarPass = 0;
int btnSeq   = 0;   // increments on every "BTN" (KY-040 push in game mode)
bool inGameMode = false;
unsigned long lastGameActivityMs = 0;
#define GAME_LEASE_MS 30000UL  // auto-return to IoT mode if browser closes mid-game
unsigned long noiseEvents = 0;
int prevStmState = 0;
unsigned long lastWifiCheckMs = 0;

// ====== NETPIE 2020 (MQTT) ======
#if !defined(NETPIE_CLIENT_ID) || !defined(NETPIE_TOKEN) || !defined(NETPIE_SECRET)
#error "secrets.h must define NETPIE_CLIENT_ID, NETPIE_TOKEN and NETPIE_SECRET (see secrets.example.h)"
#endif
#define NETPIE_HOST                  "mqtt.netpie.io"
#define NETPIE_PORT                  1883
#define NETPIE_SHADOW_PERIOD_MS      2000UL  // IoT monitoring upload period
#define NETPIE_GAME_SHADOW_PERIOD_MS  350UL  // faster upload while playing Roar Games
#define NETPIE_MIN_GAP_MS             400UL  // fastest upload when state or threshold changes
#define NETPIE_RETRY_MS              5000UL  // wait between MQTT reconnect attempts
// Cloud -> STM32 commands. Accepts all whitelisted commands (SET_TH, GAME, LED, ROAR, ROAR_STOP, PING).
//   NETPIE dashboard:           #["<device name>"].privateMsg("cmd", "SET_TH,800")  -> @private/cmd
//   Web server (REST API) / peer: publish to "@msg/deciboo/cmd"
#define NETPIE_TOPIC_PRIVATE_CMD "@private/cmd"
#define NETPIE_TOPIC_MSG_CMD     "@msg/deciboo/cmd"

WiFiClient netClient;
PubSubClient mqtt(netClient);
unsigned long lastMqttTryMs = 0;
unsigned long lastShadowMs  = 0;
int cloudPeak = 0;    // highest amp since the last shadow upload (so short spikes are not lost)
int sentState = -1;   // last state / alert threshold uploaded (-1 = force next upload)
int sentAlert = -1;
int sentRoarSeq = -1;
int sentBtnSeq  = -1;
bool forceShadowPublish = false;

static const char DASH_HTML[] = R"rawliteral(
<!DOCTYPE html>
<html lang="th">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Deci-Boo! Dashboard</title>
<style>
  body { font-family: system-ui, sans-serif; background:#0f172a; color:#e2e8f0; margin:0; padding:20px; display:flex; justify-content:center; }
  .card { width:100%; max-width:440px; background:#1e293b; border-radius:16px; padding:22px; box-shadow:0 10px 30px rgba(0,0,0,.35); }
  .top { display:flex; justify-content:space-between; align-items:center; margin-bottom:16px; }
  h1 { font-size:20px; margin:0; }
  .pill { font-size:12px; padding:4px 10px; border-radius:999px; background:#334155; }
  .pill.ok { background:#14532d; color:#86efac; }
  .pill.err { background:#7f1d1d; color:#fca5a5; }
  .status { text-align:center; padding:22px; border-radius:12px; font-size:24px; font-weight:700; margin-bottom:18px; transition:.2s; }
  .s0 { background:#14532d; color:#4ade80; border:2px solid #22c55e; }
  .s1 { background:#713f12; color:#fde047; border:2px solid #eab308; }
  .s2 { background:#7f1d1d; color:#fca5a5; border:2px solid #ef4444; animation:blink .5s infinite; }
  @keyframes blink { 50% { opacity:.45; } }
  .row { display:flex; justify-content:space-between; margin:8px 0; font-size:15px; }
  .bar-bg { height:14px; background:#0f172a; border-radius:999px; overflow:hidden; margin:10px 0 18px; }
  .bar { height:100%; width:0%; background:#38bdf8; transition:width .15s; }
  .ctrl { border-top:1px solid #334155; padding-top:16px; }
  input[type=range] { width:100%; margin:10px 0; }
  .btns { display:flex; gap:8px; flex-wrap:wrap; margin-top:8px; }
  button { flex:1; min-width:70px; padding:9px; border:0; border-radius:8px; background:#3b82f6; color:#fff; font-weight:600; cursor:pointer; }
  button.preset { background:#334155; }
  button:hover { opacity:.9; }
</style>
</head>
<body>
<div class="card">
  <div class="top">
    <h1>Deci-Boo!</h1>
    <span id="conn" class="pill err">STM32 Offline</span>
  </div>

  <div id="badge" class="status s0">QUIET (GREEN)</div>

  <div class="row"><span>Sound Amp (ADC)</span><strong id="amp">0</strong></div>
  <div class="bar-bg"><div id="bar" class="bar"></div></div>

  <div class="row"><span>Warn Threshold (Yellow)</span><strong id="warn">200</strong></div>
  <div class="row"><span>Alert Threshold (Red)</span><strong id="alert">400</strong></div>

  <div class="ctrl">
    <div class="row"><span>Set Alert Threshold</span><strong id="sliderVal">400</strong></div>
    <input id="slider" type="range" min="100" max="3000" step="25" value="400">
    <button onclick="sendTh(slider.value)">Apply to STM32</button>
    <div class="btns">
      <button class="preset" onclick="setPreset(400)">400</button>
      <button class="preset" onclick="setPreset(1000)">1000</button>
      <button class="preset" onclick="setPreset(1500)">1500</button>
      <button class="preset" onclick="setPreset(2000)">2000</button>
    </div>
  </div>
</div>

<script>
const slider = document.getElementById('slider');
const sliderVal = document.getElementById('sliderVal');
let lockSliderUntil = 0;

slider.oninput = () => {
  lockSliderUntil = Date.now() + 5000;
  sliderVal.textContent = slider.value;
};

function setPreset(v) {
  slider.value = v;
  sliderVal.textContent = v;
  sendTh(v);
}

async function sendTh(v) {
  lockSliderUntil = Date.now() + 2500;
  await fetch('/api/set?th=' + encodeURIComponent(v));
}

async function poll() {
  try {
    const r = await fetch('/api/status');
    const d = await r.json();
    const conn = document.getElementById('conn');
    conn.textContent = d.online ? 'STM32 Online' : 'Waiting STM32...';
    conn.className = 'pill ' + (d.online ? 'ok' : 'err');

    document.getElementById('amp').textContent = d.amp;
    document.getElementById('warn').textContent = d.warn;
    document.getElementById('alert').textContent = d.alert;
    document.getElementById('bar').style.width = Math.min(100, (d.amp / 4095) * 100) + '%';

    if (Date.now() > lockSliderUntil) {
      slider.value = d.alert;
      sliderVal.textContent = d.alert;
    }

    const b = document.getElementById('badge');
    if (d.state === 0) { b.textContent = 'QUIET (GREEN)'; b.className = 'status s0'; }
    else if (d.state === 1) { b.textContent = 'LOUD (YELLOW)'; b.className = 'status s1'; }
    else { b.textContent = 'ALERT! (RED BLINK)'; b.className = 'status s2'; }
  } catch (e) {}
}
setInterval(poll, 400);
poll();
</script>
</body>
</html>
)rawliteral";

void handleRoot() {
  server.send_P(200, "text/html; charset=utf-8", GAME_HTML);
}

void handleDash() {
  server.send(200, "text/html; charset=utf-8", DASH_HTML);
}

void handleStatus() {
  bool online = (lastStmMs > 0) && ((millis() - lastStmMs) < 3000UL);
  char json[360];
  snprintf(json, sizeof(json),
           "{\"online\":%s,\"cloud\":false,\"source\":\"ESP32-LOCAL\","
           "\"amp\":%d,\"gameAmp\":%d,\"peak\":%d,\"warn\":%d,\"alert\":%d,\"state\":%d,"
           "\"mode\":%d,\"monitorActive\":%s,\"noiseEvents\":%lu,"
           "\"roarSeq\":%d,\"roarPeak\":%d,\"roarHold\":%d,\"roarPass\":%d,\"btnSeq\":%d}",
           online ? "true" : "false", latestAmp, latestAmp, cloudPeak, latestWarn, latestAlert, latestState,
           inGameMode ? 1 : 0, (online && !inGameMode) ? "true" : "false", noiseEvents,
           roarSeq, roarPeak, roarHold, roarPass, btnSeq);
  server.send(200, "application/json", json);
}

void handleSet() {
  if (!server.hasArg("th")) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }
  int th = server.arg("th").toInt();
  if (th < 100) th = 100;
  if (th > 4000) th = 4000;

  Serial1.print("SET_TH,");
  Serial1.print(th);
  Serial1.print('\n');
  Serial.printf("[WEB -> STM32] SET_TH,%d\n", th);

  char resp[64];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"alert\":%d}", th);
  server.send(200, "application/json", resp);
}

// Generic game/IoT command whitelist: only [A-Z0-9,_] are forwarded to STM32.
bool isAllowedCmd(const String &c) {
  if (c.length() == 0 || c.length() > 32) return false;
  for (size_t i = 0; i < c.length(); i++) {
    char ch = c[i];
    if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == ',' || ch == '_')) return false;
  }
  return c.startsWith("SET_TH,") || c.startsWith("GAME,") || c.startsWith("LED,") ||
         c.startsWith("ROAR,") || c == "ROAR_STOP" || c == "PING";
}

bool forwardCmdToStm32(const String &rawCmd, const char *source) {
  String c = rawCmd;
  c.trim();
  if (!isAllowedCmd(c)) return false;

  if (c == "GAME,KEEP") {
    // Ignore stale heartbeats arriving after GAME,0; while in game mode,
    // refresh ESP32's lease AND forward GAME,KEEP to STM32 so STM32's own
    // GAME_LEASE_MS timer is refreshed too.
    if (!inGameMode) return true;
    lastGameActivityMs = millis();
  } else if (c.startsWith("SET_TH,")) {
    int th = c.substring(7).toInt();
    if (th < 100) th = 100;
    if (th > 4000) th = 4000;
    c = "SET_TH," + String(th);
    if (inGameMode) lastGameActivityMs = millis();
  } else if (c == "GAME,1") {
    inGameMode = true;
    lastGameActivityMs = millis();
    cloudPeak = 0;  // do not carry IoT peak into game mode
    forceShadowPublish = true;
  } else if (c == "GAME,0") {
    inGameMode = false;
    cloudPeak = 0;  // start fresh IoT peak after leaving game mode
    forceShadowPublish = true;
  } else if (c.startsWith("ROAR,") || c.startsWith("LED,")) {
    if (c == "LED,OFF" && !inGameMode) return true;
    inGameMode = true;
    lastGameActivityMs = millis();
  }

  Serial1.print(c);
  Serial1.print('\n');
  Serial.printf("[%s -> STM32] %s\n", source, c.c_str());
  return true;
}

void handleCmd() {
  String c = server.hasArg("c") ? server.arg("c") : "";
  if (!forwardCmdToStm32(c, "WEB")) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting WiFi");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - t0) < 15000UL) {
    delay(400);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("WiFi Connected! Open browser: http://");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("WiFi connect timeout (will keep retrying in loop)");
  }
}

// ---------- NETPIE: cloud -> STM32 ----------
void onMqttMessage(char *topic, byte *payload, unsigned int len) {
  char msg[64];
  if (len >= sizeof(msg)) return;
  memcpy(msg, payload, len);
  msg[len] = '\0';
  Serial.printf("[NETPIE] %s: %s\n", topic, msg);

  if (!forwardCmdToStm32(String(msg), "CLOUD")) {
    Serial.println("[NETPIE] ignored (not in allowed command whitelist)");
  }
}

// ---------- NETPIE: STM32 -> cloud (device shadow) ----------
void netpiePublishShadow() {
  if (lastStmMs == 0) return;  // nothing received from STM32 yet
  unsigned long now = millis();
  unsigned long gap = now - lastShadowMs;

  bool urgent = forceShadowPublish || (roarSeq != sentRoarSeq) || (btnSeq != sentBtnSeq);
  bool changed = (latestState != sentState) || (latestAlert != sentAlert);
  unsigned long period = inGameMode ? NETPIE_GAME_SHADOW_PERIOD_MS : NETPIE_SHADOW_PERIOD_MS;

  if (!urgent && gap < period && !(changed && gap >= NETPIE_MIN_GAP_MS)) return;

  bool stmOnline = (now - lastStmMs) < 3000UL;
  char json[360];
  if (inGameMode) {
    // Game mode: omit "amp" and "peak" so game screams NEVER pollute the IoT Feed graph.
    // Live game sound is sent via "gameAmp" instead, and monitor_active is 0.
    snprintf(json, sizeof(json),
             "{\"data\":{\"gameAmp\":%d,\"warn\":%d,\"alert\":%d,\"state\":%d,"
             "\"stm\":%d,\"mode\":1,\"monitor_active\":0,\"noise_events\":%lu,"
             "\"roarSeq\":%d,\"roarPeak\":%d,\"roarHold\":%d,\"roarPass\":%d,"
             "\"btnSeq\":%d,\"uptime\":%lu}}",
             latestAmp, latestWarn, latestAlert, latestState,
             stmOnline ? 1 : 0, noiseEvents,
             roarSeq, roarPeak, roarHold, roarPass,
             btnSeq, now);
  } else {
    // IoT monitoring mode: publish "amp" and "peak" for NETPIE Dashboard & Feed.
    snprintf(json, sizeof(json),
             "{\"data\":{\"amp\":%d,\"peak\":%d,\"gameAmp\":%d,\"warn\":%d,\"alert\":%d,\"state\":%d,"
             "\"stm\":%d,\"mode\":0,\"monitor_active\":%d,\"noise_events\":%lu,"
             "\"roarSeq\":%d,\"roarPeak\":%d,\"roarHold\":%d,\"roarPass\":%d,"
             "\"btnSeq\":%d,\"uptime\":%lu}}",
             latestAmp, cloudPeak, latestAmp, latestWarn, latestAlert, latestState,
             stmOnline ? 1 : 0, stmOnline ? 1 : 0, noiseEvents,
             roarSeq, roarPeak, roarHold, roarPass,
             btnSeq, now);
  }
  if (mqtt.publish("@shadow/data/update", json)) {
    lastShadowMs = now;
    sentState = latestState;
    sentAlert = latestAlert;
    sentRoarSeq = roarSeq;
    sentBtnSeq = btnSeq;
    forceShadowPublish = false;
    if (!inGameMode) cloudPeak = 0;
  }
}

// Call every loop(): keeps the MQTT link alive and reconnects without blocking for long.
void netpieLoop() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (!mqtt.connected()) {
    if (lastMqttTryMs != 0 && (millis() - lastMqttTryMs) < NETPIE_RETRY_MS) return;
    lastMqttTryMs = millis();
    Serial.print("[NETPIE] connecting... ");
    if (!mqtt.connect(NETPIE_CLIENT_ID, NETPIE_TOKEN, NETPIE_SECRET)) {
      Serial.printf("failed, rc=%d (retry in %lu s)\n", mqtt.state(), NETPIE_RETRY_MS / 1000UL);
      return;
    }
    Serial.println("OK");
    mqtt.subscribe(NETPIE_TOPIC_PRIVATE_CMD);
    mqtt.subscribe(NETPIE_TOPIC_MSG_CMD);
    sentState = -1;  // upload a fresh shadow right after (re)connecting
    forceShadowPublish = true;
  }
  mqtt.loop();
  netpiePublishShadow();
}

void setup() {
  Serial.begin(115200);
  Serial1.begin(115200, SERIAL_8N1, STM_RX_PIN, STM_TX_PIN);
  delay(500);

  connectWiFi();

  server.on("/", handleRoot);
  server.on("/api/status", handleStatus);
  server.on("/dash", handleDash);
  server.on("/api/set", handleSet);
  server.on("/api/cmd", handleCmd);
  server.begin();
  Serial.println("WebServer started on port 80");

  mqtt.setServer(NETPIE_HOST, NETPIE_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(1024);
  mqtt.setSocketTimeout(5);  // seconds; limits how long a failed connect can block loop()
}

void loop() {
  while (Serial1.available()) {
    char c = (char)Serial1.read();
    if (c == '\n') {
      stmLine.trim();
      if (stmLine.length() > 0) {
        Serial.print("[STM32] ");
        Serial.println(stmLine);

        if (stmLine.startsWith("STAT,")) {
          int amp, warnTh, alertTh, state;
          if (sscanf(stmLine.c_str(), "STAT,%d,%d,%d,%d", &amp, &warnTh, &alertTh, &state) == 4) {
            latestAmp   = amp;
            latestWarn  = warnTh;
            latestAlert = alertTh;
            latestState = state;
            lastStmMs   = millis();
            if (!inGameMode) {
              if (amp > cloudPeak) cloudPeak = amp;
              if (state == 2 && prevStmState < 2) {
                noiseEvents++;
              }
            }
            prevStmState = state;
          }
        } else if (stmLine.startsWith("RES,")) {
          int peak, hold, pass;
          if (sscanf(stmLine.c_str(), "RES,%d,%d,%d", &peak, &hold, &pass) == 3) {
            roarPeak = peak;
            roarHold = hold;
            roarPass = pass;
            roarSeq++;
          }
        } else if (stmLine == "BTN") {
          btnSeq++;
        }
      }
      stmLine = "";
    } else if (c != '\r') {
      stmLine += c;
    }
  }

  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      pcLine.trim();
      if (pcLine.length() > 0) {
        Serial1.print(pcLine);
        Serial1.print('\n');
      }
      pcLine = "";
    } else if (c != '\r') {
      pcLine += c;
    }
  }

  if (inGameMode && (millis() - lastGameActivityMs) > GAME_LEASE_MS) {
    inGameMode = false;
    cloudPeak = 0;
    forceShadowPublish = true;
    Serial1.print("GAME,0\n");
    Serial.println("[LEASE TIMEOUT -> STM32] GAME,0 (returned to IoT mode)");
  }

  server.handleClient();
  netpieLoop();

  if (millis() - lastWifiCheckMs > 10000UL) {
    lastWifiCheckMs = millis();
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.reconnect();
    }
  }
}
