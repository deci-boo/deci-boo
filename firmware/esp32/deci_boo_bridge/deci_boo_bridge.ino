#include <WiFi.h>
#include <WebServer.h>
#include <PubSubClient.h>   // Library Manager: "PubSubClient" by Nick O'Leary
#include "secrets.h"
#include "game_html.h"   // generated from web/game.html (python3 tools/embed_html.py)
#include "game_results.h"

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
int latestMode = -1; // -1=legacy STAT, 0=monitor, 1=game
unsigned long noiseEvents = 0;
unsigned long gameEncoderSteps = 0;
bool hasGameEncoderSteps = false;
unsigned long lastStmMs = 0;
String gameSession;
unsigned long lastGameRequestMs = 0;
constexpr unsigned long GAME_SESSION_MS = 32000UL;

// ====== Roar Games state (from STM32) ======
int roarSeq  = 0;   // increments on every "RES,<peak>,<hold_ms>,<pass>"
int roarPeak = 0;
int roarHold = 0;
int roarPass = 0;
int btnSeq   = 0;   // increments on every "BTN" (KY-040 push in game mode)
unsigned long lastWifiCheckMs = 0;

// ====== NETPIE 2020 (MQTT) ======
#if !defined(NETPIE_CLIENT_ID) || !defined(NETPIE_TOKEN) || !defined(NETPIE_SECRET)
#error "secrets.h must define NETPIE_CLIENT_ID, NETPIE_TOKEN and NETPIE_SECRET (see secrets.example.h)"
#endif
#define NETPIE_HOST              "mqtt.netpie.io"
#define NETPIE_PORT              1883
#define NETPIE_SHADOW_PERIOD_MS  5000UL  // regular upload (free quota: 500k shadow writes / month)
#define NETPIE_MIN_GAP_MS        1000UL  // fastest upload when state or threshold changes
#define NETPIE_RETRY_MS          5000UL  // wait between MQTT reconnect attempts
// Cloud -> STM32 commands. Payload is plain text "SET_TH,<n>" (only this command is accepted).
//   NETPIE dashboard:           #["<device name>"].privateMsg("cmd", "SET_TH,800")  -> @private/cmd
//   Another device in the group: publish to "@msg/deciboo/cmd"
#define NETPIE_TOPIC_PRIVATE_CMD "@private/cmd"
#define NETPIE_TOPIC_MSG_CMD     "@msg/deciboo/cmd"

WiFiClient netClient;
PubSubClient mqtt(netClient);
unsigned long lastMqttTryMs = 0;
unsigned long lastShadowMs  = 0;
int cloudPeak = 0;    // highest amp since the last shadow upload (so short spikes are not lost)
int sentState = -1;   // last state / alert threshold uploaded (-1 = force next upload)
int sentAlert = -1;
int sentMode = -2;
bool sentOnline = false;
unsigned long sentEvents = 0;
bool leaderboardPending = true;
unsigned long lastLeaderboardTryMs = 0;

bool stmOnline() {
  return lastStmMs != 0 && millis() - lastStmMs < 3000UL;
}

bool validMatchId(const String &id) {
  if (id.length() != 32) return false;
  for (size_t i = 0; i < id.length(); ++i) {
    char ch = id[i];
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
  }
  return true;
}

void handleRoot() {
  server.send_P(200, "text/html; charset=utf-8", GAME_HTML);
}

void handleDash() {
  server.sendHeader("Location", "/");
  server.send(302);
}

void handleStatus() {
  bool online = stmOnline();
  char events[12] = "null";
  if (online && latestMode >= 0) snprintf(events, sizeof(events), "%lu", noiseEvents);
  char encoder[12] = "null";
  if (online && hasGameEncoderSteps) snprintf(encoder, sizeof(encoder), "%lu", gameEncoderSteps);
  bool ownsGame = !gameSession.isEmpty() && server.arg("match") == gameSession;
  char json[384];
  snprintf(json, sizeof(json),
           "{\"online\":%s,\"amp\":%d,\"warn\":%d,\"alert\":%d,\"state\":%d,"
           "\"mode\":%s,\"noise_events\":%s,\"game_encoder_steps\":%s,\"ownsGame\":%s,"
           "\"roarSeq\":%d,\"roarPeak\":%d,\"roarHold\":%d,\"roarPass\":%d,\"btnSeq\":%d}",
           online ? "true" : "false", latestAmp, latestWarn, latestAlert, latestState,
           !online || latestMode < 0 ? "null" : latestMode == 1 ? "1" : "0",
           events, encoder, ownsGame ? "true" : "false",
           roarSeq, roarPeak, roarHold, roarPass, btnSeq);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

bool monitorThresholdAvailable() {
  return stmOnline() && latestMode != 1 && gameSession.isEmpty();
}

void handleSet() {
  if (!server.hasArg("th")) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }
  if (!monitorThresholdAvailable()) {
    server.send(stmOnline() ? 409 : 503, "application/json", "{\"ok\":false}");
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

// Generic game command relay: /api/cmd?c=LED,Y  -> "LED,Y\n" to STM32
// Only whitelisted commands made of [A-Z0-9,_] are forwarded.
bool isAllowedCmd(const String &c) {
  if (c.length() == 0 || c.length() > 32) return false;
  for (size_t i = 0; i < c.length(); i++) {
    char ch = c[i];
    if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == ',' || ch == '_')) return false;
  }
  return c.startsWith("SET_TH,") || c == "GAME,0" || c == "GAME,1" ||
         c == "GAME,KEEP" || c.startsWith("LED,") ||
         c.startsWith("ROAR,") || c == "ROAR_STOP" || c == "PING";
}

void handleCmd() {
  String c = server.hasArg("c") ? server.arg("c") : "";
  c.trim();
  if (!isAllowedCmd(c)) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }
  if (!stmOnline() && c != "PING") {
    server.send(503, "application/json", "{\"ok\":false}");
    return;
  }
  if (c.startsWith("SET_TH,")) {
    if (!monitorThresholdAvailable()) {
      server.send(409, "application/json", "{\"ok\":false}");
      return;
    }
  } else if (c != "PING") {
    String match = server.arg("match");
    if ((!match.isEmpty() && !validMatchId(match)) ||
        (!gameSession.isEmpty() && match != gameSession) ||
        (c == "GAME,1" && !match.isEmpty() && gameSession.isEmpty() && latestMode != 0)) {
      server.send(409, "application/json", "{\"ok\":false}");
      return;
    }
    if (c == "GAME,1" && !match.isEmpty()) gameSession = match;
    if (!gameSession.isEmpty()) lastGameRequestMs = millis();
  }
  Serial1.print(c);
  Serial1.print('\n');
  Serial.printf("[WEB -> STM32] %s\n", c.c_str());
  server.send(200, "application/json", "{\"ok\":true}");
}

int matchNumber(const char *key, int maximum) {
  const String text = server.arg(key);
  if (text.isEmpty() || text.length() > 5) return -1;
  int value = 0;
  for (size_t i = 0; i < text.length(); ++i) {
    if (text[i] < '0' || text[i] > '9') return -1;
    value = value * 10 + text[i] - '0';
  }
  return value <= maximum ? value : -1;
}

bool copyMatchName(String name, char *target) {
  name.trim();
  if (name.isEmpty() || name.length() >= PLAYER_NAME_SIZE) return false;
  for (size_t i = 0; i < name.length(); ++i) {
    unsigned char c = name[i];
    if (c < 32 || c == 127) return false;
  }
  name.toCharArray(target, PLAYER_NAME_SIZE);
  return true;
}

void handleMatchResult() {
  RoarMatch match{};
  const String id = server.arg("id");
  const int rounds = matchNumber("rounds", 6);
  const int duration = matchNumber("duration", 4000);
  const int first = matchNumber("score1", 6 * 510);
  const int second = matchNumber("score2", 6 * 510);
  const int ranked = matchNumber("ranked", 1);
  if (!validMatchId(id) || rounds < 1 ||
      (duration != 2000 && duration != 3000 && duration != 4000) ||
      first < 0 || second < 0 || first > rounds * 510 || second > rounds * 510 ||
      ranked < 0 || (ranked && (rounds != 3 || duration != 3000 ||
                                first > 3 * 405 || second > 3 * 405)) ||
      !copyMatchName(server.arg("p1"), match.names[0]) ||
      !copyMatchName(server.arg("p2"), match.names[1]) ||
      strcmp(match.names[0], match.names[1]) == 0) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }
  id.toCharArray(match.id, MATCH_ID_SIZE);
  match.scores[0] = first;
  match.scores[1] = second;
  match.ranked = ranked == 1;

  switch (saveGameResult(match)) {
    case SaveMatchResult::saved:
      leaderboardPending = true;
      lastLeaderboardTryMs = 0;
      server.send(201, "application/json", "{\"ok\":true}");
      break;
    case SaveMatchResult::duplicate:
      server.send(200, "application/json", "{\"ok\":true,\"duplicate\":true}");
      break;
    case SaveMatchResult::conflict:
      server.send(409, "application/json", "{\"ok\":false}");
      break;
    case SaveMatchResult::unavailable:
      server.send(503, "application/json", "{\"ok\":false}");
      break;
  }
}

void handleLeaderboard() {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", gameLeaderboard());
}

void handleRecentMatches() {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", recentGameResults());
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
  char msg[40];
  if (len >= sizeof(msg)) return;
  memcpy(msg, payload, len);
  msg[len] = '\0';
  Serial.printf("[NETPIE] %s: %s\n", topic, msg);

  int th;
  if (sscanf(msg, "SET_TH,%d", &th) != 1) {
    Serial.println("[NETPIE] ignored (only \"SET_TH,<n>\" is allowed)");
    return;
  }
  if (!monitorThresholdAvailable()) return;
  if (th < 100) th = 100;
  if (th > 4000) th = 4000;
  Serial1.print("SET_TH,");
  Serial1.print(th);
  Serial1.print('\n');
  Serial.printf("[CLOUD -> STM32] SET_TH,%d\n", th);
}

// ---------- NETPIE: STM32 -> cloud (device shadow) ----------
void netpiePublishShadow() {
  unsigned long now = millis();
  unsigned long gap = now - lastShadowMs;
  bool online = stmOnline();
  bool monitoring = online && latestMode == 0;
  bool changed = latestMode != sentMode || online != sentOnline ||
                 (monitoring && (latestState != sentState || latestAlert != sentAlert ||
                                 noiseEvents != sentEvents));
  if (gap < NETPIE_MIN_GAP_MS ||
      (!changed && (!monitoring || gap < NETPIE_SHADOW_PERIOD_MS))) return;

  char json[256];
  if (monitoring) {
    snprintf(json, sizeof(json),
             "{\"data\":{\"amp\":%d,\"peak\":%d,\"warn\":%d,\"alert\":%d,\"state\":%d,"
             "\"stm\":1,\"mode\":0,\"monitor_active\":1,\"noise_events\":%lu}}",
             latestAmp, cloudPeak, latestWarn, latestAlert, latestState, noiseEvents);
  } else {
    snprintf(json, sizeof(json),
             "{\"data\":{\"stm\":%d,\"mode\":%d,\"monitor_active\":0,\"noise_events\":%lu},"
             "\"store\":false,\"trigger\":false}",
             online ? 1 : 0, latestMode, noiseEvents);
  }
  if (mqtt.publish("@shadow/data/update", json)) {
    lastShadowMs = now;
    sentState = latestState;
    sentAlert = latestAlert;
    sentMode = latestMode;
    sentOnline = online;
    sentEvents = noiseEvents;
    cloudPeak = 0;
  }
}

void netpiePublishLeaderboard() {
  if (!leaderboardPending || !hasGameResults()) return;
  unsigned long now = millis();
  if (lastLeaderboardTryMs != 0 && now - lastLeaderboardTryMs < NETPIE_RETRY_MS) return;
  lastLeaderboardTryMs = now;
  String payload = "{\"data\":";
  payload += gameLeaderboard();
  payload += ",\"store\":false,\"trigger\":false}";
  if (mqtt.publish("@shadow/data/update", payload.c_str())) leaderboardPending = false;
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
    sentMode = -2;  // force a fresh status after (re)connecting
    leaderboardPending = true;
    lastLeaderboardTryMs = 0;
  }
  mqtt.loop();
  netpiePublishShadow();
  netpiePublishLeaderboard();
}

void setup() {
  Serial.begin(115200);
  Serial1.begin(115200, SERIAL_8N1, STM_RX_PIN, STM_TX_PIN);
  delay(500);

  loadGameResults();
  connectWiFi();

  server.on("/", handleRoot);
  server.on("/api/status", handleStatus);
  server.on("/dash", handleDash);
  server.on("/api/set", handleSet);
  server.on("/api/cmd", handleCmd);
  server.on("/api/matches", HTTP_POST, handleMatchResult);
  server.on("/api/matches", HTTP_GET, handleRecentMatches);
  server.on("/api/leaderboard", HTTP_GET, handleLeaderboard);
  server.begin();
  Serial.println("WebServer started on port 80");

  mqtt.setServer(NETPIE_HOST, NETPIE_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(4096);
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
          int amp, warnTh, alertTh, state, mode = -1;
          unsigned long events = 0, encoder = 0;
          int parsed = sscanf(stmLine.c_str(), "STAT,%d,%d,%d,%d,%d,%lu,%lu",
                              &amp, &warnTh, &alertTh, &state, &mode, &events, &encoder);
          if (parsed == 4 || (parsed >= 6 && (mode == 0 || mode == 1))) {
            if (latestMode == 1 && mode != 1) gameSession = "";
            latestAmp   = amp;
            latestWarn  = warnTh;
            latestAlert = alertTh;
            latestState = state;
            latestMode  = mode;
            noiseEvents = events;
            gameEncoderSteps = encoder;
            hasGameEncoderSteps = parsed == 7;
            lastStmMs   = millis();
            if (mode == 0) cloudPeak = max(cloudPeak, amp);
            else cloudPeak = 0;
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
        } else if (stmLine == "ACK,GAME,0") {
          gameSession = "";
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

  if (!gameSession.isEmpty() && millis() - lastGameRequestMs >= GAME_SESSION_MS) gameSession = "";
  server.handleClient();
  netpieLoop();

  if (millis() - lastWifiCheckMs > 10000UL) {
    lastWifiCheckMs = millis();
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.reconnect();
    }
  }
}
