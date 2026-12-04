#include <WiFi.h>
#include <PubSubClient.h>   // Library Manager: "PubSubClient" by Nick O'Leary
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include "secrets.h"

// ====== UART กับ STM32 ======
#define STM_RX_PIN 18
#define STM_TX_PIN 17
constexpr size_t STM_RX_BUFFER_BYTES = 4096;
constexpr size_t MATCH_ID_LENGTH = 32;
constexpr size_t MATCH_ID_SIZE = MATCH_ID_LENGTH + 1;
constexpr size_t UART_LINE_MAX = 96;  // longest STM32 message uses a 64-byte buffer

String stmLine = "";
String pcLine  = "";
bool discardStmLine = false;
bool discardPcLine = false;

int latestAmp   = 0;
int latestWarn  = 200;
int latestAlert = 400;
int latestState = 0; // 0=QUIET, 1=WARN, 2=ALERT
int latestMode = -1; // -1=legacy STAT, 0=monitor, 1=game
unsigned long noiseEvents = 0;
unsigned long gameEncoderSteps = 0;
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
String pendingRoarMatch;
bool awaitingRoarAck = false;
int pendingRoarThreshold = 0;
int pendingRoarDuration = 0;
String resultMatch;
int resultThreshold = 0;
int resultDuration = 0;
unsigned long lastWifiCheckMs = 0;
bool wifiWasConnected = false;

// ====== NETPIE 2020 (MQTT) ======
#if !defined(NETPIE_CLIENT_ID) || !defined(NETPIE_TOKEN) || !defined(NETPIE_SECRET)
#error "secrets.h must define NETPIE_CLIENT_ID, NETPIE_TOKEN and NETPIE_SECRET (see secrets.example.h)"
#endif
#define NETPIE_HOST              "mqtt.netpie.io"
#define NETPIE_PORT              1883
#define NETPIE_SHADOW_PERIOD_MS  2000UL
#define NETPIE_GAME_PERIOD_MS    350UL
#define NETPIE_MIN_GAP_MS        1000UL  // fastest upload when state or threshold changes
#define NETPIE_RETRY_MS          5000UL  // wait between MQTT reconnect attempts
// Cloud game commands use "<match id>|<command>". Dashboard thresholds use plain SET_TH.
//   NETPIE dashboard:           #["<device name>"].privateMsg("cmd", "SET_TH,800")  -> @private/cmd
//   Another device in the group: publish to "@msg/deciboo/cmd"
#define NETPIE_TOPIC_PRIVATE_CMD "@private/cmd"
#define NETPIE_TOPIC_MSG_CMD     "@msg/deciboo/cmd"

WiFiClient netClient;
PubSubClient mqtt(netClient);

struct CloudCommand {
  bool sharedTopic;
  char text[66];
};

struct CloudStatus {
  bool online;
  int amp, warn, alert, state, mode;
  unsigned long events, encoder;
  int roarSeq, roarPeak, roarHold, roarPass, roarThreshold, roarDuration, btnSeq;
  char session[MATCH_ID_SIZE];
  char roarMatch[MATCH_ID_SIZE];
};

// The main loop owns UART and game state. The MQTT task only receives
// a copy of current telemetry and queues commands for the main loop to apply.
QueueHandle_t cloudCommands = nullptr;
constexpr int CLOUD_COMMAND_CAPACITY = 8;
portMUX_TYPE cloudStatusLock = portMUX_INITIALIZER_UNLOCKED;
CloudStatus cloudStatus{};
int cloudPeak = 0;   // protected by cloudStatusLock
int localPeak = 0;   // since the last snapshot, owned by the main loop

unsigned long lastShadowMs  = 0;
int sentState = -1;   // last state / alert threshold uploaded (-1 = force next upload)
int sentAlert = -1;
int sentMode = -2;
bool sentOnline = false;
unsigned long sentEvents = 0;
int sentRoarSeq = -1;
int sentBtnSeq = -1;
char sentGameSession[MATCH_ID_SIZE] = "";

bool stmOnline() {
  return lastStmMs != 0 && millis() - lastStmMs < 3000UL;
}

bool validMatchId(const String &id) {
  if (id.length() != MATCH_ID_LENGTH) return false;
  for (size_t i = 0; i < id.length(); ++i) {
    char ch = id[i];
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
  }
  return true;
}

void clearPendingRoar() {
  awaitingRoarAck = false;
  pendingRoarMatch = "";
  pendingRoarThreshold = 0;
  pendingRoarDuration = 0;
}

void clearGameSession() {
  gameSession = "";
  clearPendingRoar();
}

bool monitorThresholdAvailable() {
  return stmOnline() && latestMode != 1 && gameSession.isEmpty();
}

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

int forwardCommand(const String &c, const String &match) {
  if (!isAllowedCmd(c)) return 400;
  if (!stmOnline() && c != "PING") return 503;
  if (c.startsWith("SET_TH,")) {
    if (!monitorThresholdAvailable()) return 409;
  } else if (c != "PING") {
    if ((!match.isEmpty() && !validMatchId(match)) ||
        (!gameSession.isEmpty() && match != gameSession) ||
        (!match.isEmpty() && gameSession.isEmpty() && (c != "GAME,1" || latestMode != 0))) return 409;
    if (c == "GAME,1" && !match.isEmpty() && gameSession.isEmpty()) {
      gameSession = match;
    }
    if (!gameSession.isEmpty()) lastGameRequestMs = millis();
    if (c.startsWith("ROAR,") || c == "ROAR_STOP" || c == "GAME,0") {
      clearPendingRoar();
      awaitingRoarAck = c.startsWith("ROAR,") && !gameSession.isEmpty();
    }
  }
  Serial1.print(c);
  Serial1.print('\n');
  Serial.printf("[NETPIE -> STM32] %s\n", c.c_str());
  return 200;
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.println("Connecting WiFi");
}

// ---------- NETPIE: cloud -> STM32 ----------
void onMqttMessage(char *topic, byte *payload, unsigned int len) {
  CloudCommand msg{};
  msg.sharedTopic = strcmp(topic, NETPIE_TOPIC_MSG_CMD) == 0;
  if (!msg.sharedTopic && strcmp(topic, NETPIE_TOPIC_PRIVATE_CMD) != 0) return;
  if (len >= sizeof(msg.text) || memchr(payload, '\0', len)) return;
  memcpy(msg.text, payload, len);
  if (xQueueSend(cloudCommands, &msg, 0) != pdPASS) {
    Serial.println("[NETPIE] Command queue full");
  }
}

void applyCloudCommand(const CloudCommand &msg) {
  String command(msg.text);
  command.trim();
  String match;
  int separator = command.indexOf('|');
  if (separator >= 0) {
    if (!msg.sharedTopic) return;
    match = command.substring(0, separator);
    if (!validMatchId(match)) return;
    command = command.substring(separator + 1);
  } else if (command != "PING") {
    int threshold;
    char suffix;
    if (sscanf(command.c_str(), "SET_TH,%d%c", &threshold, &suffix) != 1) return;
    command = "SET_TH," + String(constrain(threshold, 100, 4000));
  }
  int status = forwardCommand(command, match);
  if (status != 200) Serial.printf("[NETPIE] Command rejected: %d\n", status);
}

// ---------- NETPIE: STM32 -> cloud (device shadow) ----------
void copyStatusForCloud() {
  static unsigned long lastCopyMs = 0;
  const unsigned long now = millis();
  if (!cloudCommands || now - lastCopyMs < 20UL) return;
  lastCopyMs = now;
  CloudStatus status{stmOnline(), latestAmp, latestWarn, latestAlert, latestState, latestMode,
                     noiseEvents, gameEncoderSteps, roarSeq, roarPeak, roarHold, roarPass,
                     resultThreshold, resultDuration, btnSeq, {}, {}};
  gameSession.toCharArray(status.session, sizeof(status.session));
  resultMatch.toCharArray(status.roarMatch, sizeof(status.roarMatch));
  portENTER_CRITICAL(&cloudStatusLock);
  cloudStatus = status;
  cloudPeak = status.online && status.mode == 0 ? max(cloudPeak, localPeak) : 0;
  portEXIT_CRITICAL(&cloudStatusLock);
  localPeak = 0;
}

void netpiePublishShadow() {
  unsigned long now = millis();
  unsigned long gap = now - lastShadowMs;
  CloudStatus status;
  portENTER_CRITICAL(&cloudStatusLock);
  status = cloudStatus;
  const bool monitoring = status.online && status.mode == 0;
  const bool playing = status.online && status.mode == 1;
  const bool urgent = status.mode != sentMode || status.online != sentOnline ||
                      strcmp(sentGameSession, status.session) != 0 || status.roarSeq != sentRoarSeq ||
                      status.btnSeq != sentBtnSeq;
  const bool changed = monitoring && (status.state != sentState || status.alert != sentAlert ||
                                      status.events != sentEvents);
  const unsigned long period = playing ? NETPIE_GAME_PERIOD_MS : NETPIE_SHADOW_PERIOD_MS;
  const bool publish = urgent || gap >= period || (changed && gap >= NETPIE_MIN_GAP_MS);
  const int peak = max(cloudPeak, status.amp);
  if (publish && monitoring) cloudPeak = 0;
  portEXIT_CRITICAL(&cloudStatusLock);
  if (!publish) return;

  char json[768];
  char monitorFields[64] = "";
  if (monitoring) {
    snprintf(monitorFields, sizeof(monitorFields), "\"amp\":%d,\"peak\":%d,", status.amp, peak);
  } else {
    snprintf(monitorFields, sizeof(monitorFields), "\"gameAmp\":%d,", playing ? status.amp : 0);
  }
  snprintf(json, sizeof(json),
           "{\"data\":{%s\"warn\":%d,\"alert\":%d,\"state\":%d,\"stm\":%d,\"mode\":%d,"
           "\"monitor_active\":%d,\"noise_events\":%lu,\"game_encoder_steps\":%lu,"
           "\"game_session\":\"%s\",\"roarSeq\":%d,\"roarPeak\":%d,\"roarHold\":%d,\"roarPass\":%d,"
           "\"roar_match\":\"%s\",\"roar_threshold\":%d,\"roar_duration\":%d,\"btnSeq\":%d,\"uptime\":%lu}%s}",
           monitorFields, status.warn, status.alert, status.state, status.online ? 1 : 0, status.mode,
           monitoring ? 1 : 0, status.events, status.encoder, status.session,
           status.roarSeq, status.roarPeak, status.roarHold, status.roarPass, status.roarMatch,
           status.roarThreshold, status.roarDuration, status.btnSeq, now,
           monitoring ? "" : ",\"store\":false,\"trigger\":false");
  if (mqtt.publish("@shadow/data/update", json)) {
    lastShadowMs = now;
    sentState = status.state;
    sentAlert = status.alert;
    sentMode = status.mode;
    sentOnline = status.online;
    sentEvents = status.events;
    sentRoarSeq = status.roarSeq;
    sentBtnSeq = status.btnSeq;
    strcpy(sentGameSession, status.session);
  } else if (monitoring) {
    portENTER_CRITICAL(&cloudStatusLock);
    if (cloudStatus.online && cloudStatus.mode == 0) cloudPeak = max(cloudPeak, peak);
    portEXIT_CRITICAL(&cloudStatusLock);
  }
}

void netpieLoop() {
  static unsigned long lastMqttTryMs = millis() - NETPIE_RETRY_MS;
  if (WiFi.status() != WL_CONNECTED) return;
  if (!mqtt.connected()) {
    if (millis() - lastMqttTryMs < NETPIE_RETRY_MS) return;
    Serial.print("[NETPIE] connecting... ");
    const bool connected = mqtt.connect(NETPIE_CLIENT_ID, NETPIE_TOKEN, NETPIE_SECRET);
    lastMqttTryMs = millis();
    if (!connected) {
      Serial.printf("failed, rc=%d (retry in %lu s)\n", mqtt.state(), NETPIE_RETRY_MS / 1000UL);
      return;
    }
    Serial.println("OK");
    mqtt.subscribe(NETPIE_TOPIC_PRIVATE_CMD);
    mqtt.subscribe(NETPIE_TOPIC_MSG_CMD);
    sentMode = -2;  // force a fresh status after (re)connecting
  }
  if (mqtt.loop()) netpiePublishShadow();
}

void netpieTask(void *) {
  netClient.setConnectionTimeout(2000);  // TCP connect timeout, in milliseconds
  mqtt.setServer(NETPIE_HOST, NETPIE_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(4096);
  mqtt.setSocketTimeout(2);  // MQTT read/CONNACK timeout, in seconds

  for (;;) {
    netpieLoop();
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void setup() {
  Serial.begin(115200);
  Serial1.setRxBufferSize(STM_RX_BUFFER_BYTES);
  Serial1.begin(115200, SERIAL_8N1, STM_RX_PIN, STM_TX_PIN);
  stmLine.reserve(UART_LINE_MAX);
  pcLine.reserve(UART_LINE_MAX);

  connectWiFi();

  cloudCommands = xQueueCreate(CLOUD_COMMAND_CAPACITY, sizeof(CloudCommand));
  if (!cloudCommands || xTaskCreate(netpieTask, "NETPIE", 6144, nullptr, 1, nullptr) != pdPASS) {
    if (cloudCommands) vQueueDelete(cloudCommands);
    cloudCommands = nullptr;
    Serial.println("[NETPIE] Could not start MQTT task");
  }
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
            if (latestMode == 1 && mode != 1) clearGameSession();
            latestAmp   = amp;
            latestWarn  = warnTh;
            latestAlert = alertTh;
            latestState = state;
            latestMode  = mode;
            noiseEvents = events;
            gameEncoderSteps = encoder;
            lastStmMs   = millis();
            if (mode == 0) localPeak = max(localPeak, amp);
            else localPeak = 0;
          }
        } else if (stmLine.startsWith("ACK,ROAR,")) {
          int threshold, duration;
          if (awaitingRoarAck &&
              sscanf(stmLine.c_str(), "ACK,ROAR,%d,%d", &threshold, &duration) == 2) {
            awaitingRoarAck = false;
            pendingRoarMatch = gameSession;
            pendingRoarThreshold = threshold;
            pendingRoarDuration = duration;
          }
        } else if (stmLine.startsWith("RES,")) {
          int peak, hold, pass;
          if (sscanf(stmLine.c_str(), "RES,%d,%d,%d", &peak, &hold, &pass) == 3) {
            roarPeak = peak;
            roarHold = hold;
            roarPass = pass;
            resultMatch = pendingRoarMatch;
            resultThreshold = pendingRoarThreshold;
            resultDuration = pendingRoarDuration;
            roarSeq++;
            clearPendingRoar();
          }
        } else if (stmLine == "BTN") {
          btnSeq++;
        } else if (stmLine == "ACK,GAME,0") {
          clearGameSession();
        }
      }
      stmLine = "";
      discardStmLine = false;
    } else if (c != '\r' && !discardStmLine) {
      if (stmLine.length() < UART_LINE_MAX) {
        stmLine += c;
      } else {
        stmLine = "";
        discardStmLine = true;
      }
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
      discardPcLine = false;
    } else if (c != '\r' && !discardPcLine) {
      if (pcLine.length() < UART_LINE_MAX) {
        pcLine += c;
      } else {
        pcLine = "";
        discardPcLine = true;
      }
    }
  }

  if (!gameSession.isEmpty() && millis() - lastGameRequestMs >= GAME_SESSION_MS) clearGameSession();
  CloudCommand command;
  for (int i = 0; cloudCommands && i < CLOUD_COMMAND_CAPACITY; ++i) {
    if (xQueueReceive(cloudCommands, &command, 0) != pdPASS) break;
    applyCloudCommand(command);
  }
  copyStatusForCloud();

  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  if (wifiConnected && !wifiWasConnected) {
    Serial.println("WiFi connected; NETPIE MQTT task will connect");
  }
  wifiWasConnected = wifiConnected;
  if (millis() - lastWifiCheckMs > 10000UL) {
    lastWifiCheckMs = millis();
    if (!wifiConnected) WiFi.reconnect();
  }
  delay(1);
}
