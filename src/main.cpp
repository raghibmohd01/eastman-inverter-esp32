#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <WiFi.h>
#include <time.h>
#include <ArduinoOTA.h>
#include <TelnetStream.h>
#include <esp_task_wdt.h>

#define LOG_PRINT(x) { Serial.print(x); TelnetStream.print(x); }
#define LOG_PRINTLN(x) { Serial.println(x); TelnetStream.println(x); }
#define LOG_PRINTF(fmt, ...) { Serial.printf(fmt, ##__VA_ARGS__); TelnetStream.printf(fmt, ##__VA_ARGS__); }

#include "secrets.h"
#include "controls.h"

#include "addons/RTDBHelper.h"
#include "addons/TokenHelper.h"
#include <Firebase_ESP_Client.h>

FirebaseData fbdo;
FirebaseData fbdoCmd;
FirebaseAuth auth;
FirebaseConfig config;
unsigned long lastFirebaseUpdate = 0;

AsyncWebServer server(80);
ControlsController controls;

#define RXD2 27
#define TXD2 26
#define LED_PIN 2 // Built-in blue LED on ESP32 DevKit V1

struct TelemetryData {
  float batteryVoltage;
  float batteryCurrent;
  float pvVoltage;
  float pvCurrent;
  float pvPower;
  float acInputVoltage;
  float acInputFrequency;
  float acOutputVoltage;
  float acOutputFrequency;
  float loadPercentage;
  float pvEnergy;
  unsigned long lastUpdateTime;
  String rawHex;
} telemetry;

const int FRAME_SIZE = 26;
uint8_t buffer[FRAME_SIZE];
int bufferIndex = 0;
bool headerFound = false;
bool hasReceivedFrame = false;
unsigned long lastFrameByteMs = 0;

// Watchdog and Self-Healing Networking Config
const uint32_t WDT_TIMEOUT_SEC = 30;
const unsigned long WIFI_CONNECT_BOOT_TIMEOUT_MS = 15000;
const unsigned long WIFI_RECONNECT_INTERVAL_MS = 15000;
const unsigned long WIFI_ESCALATE_RESET_MS = 120000;       // 2 min -> full WiFi driver reset
const unsigned long WIFI_RESTART_TIMEOUT_MS = 5 * 60 * 1000; // 5 min -> reboot ESP32
const unsigned long FIREBASE_SESSION_RESET_MS = 90000;     // 90s -> re-init Firebase session
const unsigned long FIREBASE_RESTART_TIMEOUT_MS = 4 * 60 * 1000; // 4 min -> reboot ESP32
const unsigned long UART_RECOVERY_INTERVAL_MS = 30000;     // 30s without valid frame -> reset Serial2

bool wasWifiConnected = false;
bool networkServicesStarted = false;
bool firebaseStarted = false;
unsigned long wifiDisconnectedSince = 0;
unsigned long lastWifiReconnectAttempt = 0;
unsigned long lastNtpSyncAttempt = 0;
unsigned long lastFirebaseSuccessMs = 0;
unsigned long lastFirebaseResetMs = 0;
unsigned long lastUartRecoveryMs = 0;
unsigned long networkConnectedSinceMs = 0;

IPAddress local_IP(192, 168, 31, 127);
IPAddress gateway(192, 168, 31, 1);
IPAddress subnet(255, 255, 255, 0);
IPAddress primaryDNS(8, 8, 8, 8);
IPAddress secondaryDNS(8, 8, 4, 4);

// NTP Configuration
const char* ntpServer = "pool.ntp.org";
const long  gmtOffset_sec = 19800; // +05:30
const int   daylightOffset_sec = 0;

void handleTelemetry(AsyncWebServerRequest *request) {
  JsonDocument doc;
  bool isFresh = hasReceivedFrame && ((millis() - telemetry.lastUpdateTime) < 5000);
  doc["status"] = isFresh ? "online" : "stale";
  doc["inverter_connected"] = isFresh;

  JsonObject data = doc["data"].to<JsonObject>();
  data["batteryVoltage"] = telemetry.batteryVoltage;
  data["batteryCurrent"] = telemetry.batteryCurrent;
  data["pvVoltage"] = telemetry.pvVoltage;
  data["pvCurrent"] = telemetry.pvCurrent;
  data["pvPower"] = telemetry.pvPower;
  data["acInputVoltage"] = telemetry.acInputVoltage;
  data["acInputFrequency"] = telemetry.acInputFrequency;
  data["acOutputVoltage"] = telemetry.acOutputVoltage;
  data["acOutputFrequency"] = telemetry.acOutputFrequency;
  data["loadPercentage"] = telemetry.loadPercentage;
  data["pvEnergy"] = telemetry.pvEnergy;
  data["socket1State"] = controls.getState().s1_actual_state;
  data["socket2State"] = controls.getState().s2_actual_state;
  data["lastUpdateMs"] =
      millis() -
      telemetry.lastUpdateTime; // Or actual timestamp if NTP is configured

  AsyncResponseStream *response = request->beginResponseStream("application/json");
  serializeJson(doc, *response);
  request->send(response);
}

void handleGetControls(AsyncWebServerRequest *request) {
  JsonDocument doc;
  JsonObject root = doc.to<JsonObject>();
  controls.serializeState(root);
  AsyncResponseStream *response = request->beginResponseStream("application/json");
  serializeJson(doc, *response);
  request->send(response);
}

void pushControlsStateToFirebase(bool force = false) {
  if (!Firebase.ready()) return;

  static bool lastS1State = false;
  static int lastS1Mode = -1;
  static bool lastS2State = false;
  static int lastS2Mode = -1;
  static unsigned long lastPush = 0;

  bool s1State = controls.getState().s1_actual_state;
  int s1Mode = controls.getConfig().s1_mode;
  bool s2State = controls.getState().s2_actual_state;
  int s2Mode = controls.getConfig().s2_mode;

  bool stateChanged = (s1State != lastS1State || s1Mode != lastS1Mode ||
                       s2State != lastS2State || s2Mode != lastS2Mode);

  // Push only when state/mode changed, on command confirmation (force), or every 30s heartbeat
  // This drastically cuts down Firebase writes by >90% compared to unconditional 2.5s spam
  if (force || stateChanged || (millis() - lastPush > 30000) || lastPush == 0) {
    lastPush = millis();
    lastS1State = s1State;
    lastS1Mode = s1Mode;
    lastS2State = s2State;
    lastS2Mode = s2Mode;

    FirebaseJson ctrlJson;
    ctrlJson.set("socket1/state", s1State);
    ctrlJson.set("socket1/mode", (s1Mode == MODE_MANUAL) ? "MANUAL" : "AUTO");
    ctrlJson.set("socket1/reason", controls.getState().s1_reason);
    ctrlJson.set("socket1/cooldown_remaining_sec", controls.getState().s1_cooldown_remaining_sec);

    ctrlJson.set("socket2/state", s2State);
    ctrlJson.set("socket2/mode", (s2Mode == MODE_MANUAL) ? "MANUAL" : "AUTO");
    ctrlJson.set("socket2/reason", controls.getState().s2_reason);
    ctrlJson.set("socket2/sunset_minutes", controls.getState().s2_sunset_minutes);

    time_t nowTs;
    time(&nowTs);
    ctrlJson.set("last_updated", (long)nowTs);

    if (Firebase.RTDB.setJSON(&fbdo, "/telemetry/controls/state", &ctrlJson)) {
      lastFirebaseSuccessMs = millis();
      LOG_PRINTLN("[Firebase] Controls state pushed to /telemetry/controls/state");
    } else {
      LOG_PRINTF("[Firebase] Controls state push failed: %s\n", fbdo.errorReason().c_str());
    }
  }
}

// History Averaging Accumulators
float sumPvPower = 0;
float sumLoadPercentage = 0;
float sumBatteryVoltage = 0;
int historySampleCount = 0;

void parseEastmanFrame() {
  // According to official Eastman Solar Smart Max 6100 specification:
  // buffer[0..1] = 0xFFFF (Header)
  // buffer[2..3] = Battery Voltage (scaled by 100, e.g. 0x1333 = 4915
  // -> 49.15V) buffer[4..5] = Battery Current (scaled by 10, e.g. 0x00C8 = 200
  // -> 20.0A) buffer[6..7] = Panel Voltage (e.g. 0x00B4 = 180V) buffer[8..9] =
  // Panel Current (scaled by 10, e.g. 0x012C = 300 -> 30.0A) buffer[10..11] =
  // PV Power (e.g. 0x1388 = 5000W) buffer[12..13] = AC Input Voltage (e.g.
  // 0x00E6 = 230V) buffer[14..15] = AC Input Frequency (scaled by 10, e.g.
  // 0x01F4 = 500 -> 50.0Hz) buffer[16..17] = AC Output Voltage (e.g. 0x00E7 =
  // 231V) buffer[18..19] = AC Output Frequency (scaled by 10, e.g. 0x01F9 = 505
  // -> 50.5Hz) buffer[20..21] = Load Percentage (e.g. 0x0034 = 52%)
  // buffer[22..23] = PV Energy Low
  // buffer[24..25] = PV Energy High

  float battV = ((buffer[2] << 8) | buffer[3]) / 100.0;
  float battA = ((buffer[4] << 8) | buffer[5]) / 10.0;
  float pvV = (float)((buffer[6] << 8) | buffer[7]);
  float pvA = ((buffer[8] << 8) | buffer[9]) / 10.0;
  float pvW = (float)((buffer[10] << 8) | buffer[11]);
  float acInV = (float)((buffer[12] << 8) | buffer[13]);
  float acInF = ((buffer[14] << 8) | buffer[15]) / 10.0;
  float acOutV = (float)((buffer[16] << 8) | buffer[17]);
  float acOutF = ((buffer[18] << 8) | buffer[19]) / 10.0;
  float loadPct = (float)((buffer[20] << 8) | buffer[21]);
  float pvE = (float)((buffer[22] << 8) | buffer[23]);

  // Robust multi-field sanity checks to prevent frame misalignment artifacts
  // 1. Battery voltage must be within reasonable 24V or 48V PCU operating window
  if (battV < 18.0f || battV > 75.0f) {
    return;
  }

  // 2. Load Percentage cannot exceed 150% (hardware trips above ~120-130%)
  if (loadPct < 0.0f || loadPct > 150.0f) {
    LOG_PRINTF("[Eastman] Rejected invalid frame with impossible load: %.1f%%\n", loadPct);
    return;
  }

  // 3. AC Output Voltage check: 0V standby or 160V-280V operational
  // Any reading between 1V and 159V is physically impossible and indicates frame misalignment!
  if (acOutV > 0.0f && acOutV < 160.0f) {
    LOG_PRINTF("[Eastman] Rejected corrupt frame with impossible AC output voltage: %.1fV\n", acOutV);
    return;
  }
  if (acOutV > 280.0f) {
    LOG_PRINTF("[Eastman] Rejected corrupt frame with AC output overvoltage: %.1fV\n", acOutV);
    return;
  }

  // 4. Inverter Load Consistency: House load cannot exist if AC output voltage is 0
  if (loadPct > 10.0f && acOutV < 160.0f) {
    LOG_PRINTF("[Eastman] Rejected inconsistent frame (Load %.1f%% with AC Out %.1fV)\n", loadPct, acOutV);
    return;
  }

  // 5. AC Output Frequency check (0Hz standby or 45Hz-65Hz operational)
  if (acOutF < 0.0f || (acOutF > 0.0f && acOutF < 40.0f) || acOutF > 65.0f) {
    return;
  }

  // 6. Battery Current check (max ~150A)
  if (battA < 0.0f || battA > 200.0f) {
    return;
  }

  // 7. Solar PV Power check (max 8000W)
  if (pvW < 0.0f || pvW > 8500.0f) {
    return;
  }

  telemetry.batteryVoltage = battV;
  telemetry.batteryCurrent = battA;
  telemetry.pvVoltage = pvV;
  telemetry.pvCurrent = pvA;
  telemetry.pvPower = pvW;
  telemetry.acInputVoltage = acInV;
  telemetry.acInputFrequency = acInF;
  telemetry.acOutputVoltage = acOutV;
  telemetry.acOutputFrequency = acOutF;
  telemetry.loadPercentage = loadPct;
  telemetry.pvEnergy = pvE;
  telemetry.lastUpdateTime = millis();
  hasReceivedFrame = true;
  lastUartRecoveryMs = telemetry.lastUpdateTime;

  String hexDump = "";
  for (int i = 0; i < FRAME_SIZE; i++) {
    char h[4];
    snprintf(h, sizeof(h), "%02X ", buffer[i]);
    hexDump += h;
  }
  telemetry.rawHex = hexDump;

  sumPvPower += telemetry.pvPower;
  sumLoadPercentage += telemetry.loadPercentage;
  sumBatteryVoltage += telemetry.batteryVoltage;
  historySampleCount++;



  LOG_PRINTLN(
      "\n============================================================");
  LOG_PRINTLN("  🎉🎉🎉 VALID EASTMAN SMART MAX 6100 FRAME DECODED! 🎉🎉🎉");
  LOG_PRINTLN(
      "============================================================");
  LOG_PRINTF("  Battery:     %.2f V | %.1f A\n", telemetry.batteryVoltage,
                telemetry.batteryCurrent);
  LOG_PRINTF("  Solar PV:    %.1f V | %.1f A | %.0f W\n",
                telemetry.pvVoltage, telemetry.pvCurrent, telemetry.pvPower);
  LOG_PRINTF("  Grid Input:  %.1f V | %.1f Hz\n", telemetry.acInputVoltage,
                telemetry.acInputFrequency);
  LOG_PRINTF("  AC Output:   %.1f V | %.1f Hz\n", telemetry.acOutputVoltage,
                telemetry.acOutputFrequency);
  LOG_PRINTF("  Load:        %.0f %%\n", telemetry.loadPercentage);
  LOG_PRINTF("  Raw Frame:   %s\n", hexDump.c_str());
  LOG_PRINTLN(
      "============================================================\n");
}

void initSerial2() {
  Serial2.end();
  delay(20);
  // Official Eastman Smart Max 6100 Docklight baud rate is 115200, 8-N-1!
  pinMode(TXD2, OUTPUT);
  digitalWrite(TXD2, HIGH);
  Serial2.setRxBufferSize(2048); // Expand hardware FIFO to 2KB to prevent drops during network operations
  Serial2.begin(115200, SERIAL_8N1, RXD2, TXD2);
  while (Serial2.available()) {
    Serial2.read(); // Flush any startup/transient garbage
  }
  bufferIndex = 0;
  headerFound = false;
}

void configureAndBeginWiFi(bool fullDriverReset = false) {
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  if (fullDriverReset) {
    WiFi.disconnect(true, true);
    delay(100);
    WiFi.mode(WIFI_STA);
  }
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false); // Prevent modem sleep drops & static IP packet loss
  if (!WiFi.config(local_IP, gateway, subnet, primaryDNS, secondaryDNS)) {
    Serial.println("[WiFi] STA Failed to configure");
  }
  WiFi.begin(ssid, password);
}

void ensureNetworkServicesStarted() {
  if (!networkServicesStarted) {
    configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
    lastNtpSyncAttempt = millis();

    // OTA Setup
    ArduinoOTA.setHostname("eastman-inverter");
    ArduinoOTA.onStart([]() {
      esp_task_wdt_reset();
      Serial.println("\n[OTA] Start updating");
    });
    ArduinoOTA.onEnd([]() {
      esp_task_wdt_reset();
      Serial.println("\n[OTA] End");
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
      esp_task_wdt_reset();
      if (total > 0) {
        Serial.printf("[OTA] Progress: %u%%\r", (progress / (total / 100)));
      }
    });
    ArduinoOTA.onError([](ota_error_t error) {
      esp_task_wdt_reset();
      Serial.printf("[OTA] Error[%u]: ", error);
    });
    ArduinoOTA.begin();
    TelnetStream.begin();
    networkServicesStarted = true;
    Serial.println("OTA & Telnet Ready");
  }

  if (!firebaseStarted) {
    config.api_key = FIREBASE_API_KEY;
    config.database_url = FIREBASE_DATABASE_URL;
    auth.user.email = FIREBASE_USER_EMAIL;
    auth.user.password = FIREBASE_USER_PASSWORD;
    config.token_status_callback = tokenStatusCallback;
    config.timeout.socketConnection = 4000; // Bound SSL/TCP connect timeout to 4s
    config.timeout.serverResponse = 4000;   // Bound server response timeout to 4s
    config.timeout.networkReconnect = 10000;

    Firebase.begin(&config, &auth);
    Firebase.reconnectNetwork(true);
    firebaseStarted = true;
    lastFirebaseSuccessMs = millis();
    lastFirebaseResetMs = millis();
    Serial.println("Firebase client initialized");
  }
}

void maintainNetworkAndSelfHeal() {
  unsigned long now = millis();
  wl_status_t wifiStatus = WiFi.status();

  if (wifiStatus == WL_CONNECTED) {
    if (!wasWifiConnected) {
      wasWifiConnected = true;
      wifiDisconnectedSince = 0;
      networkConnectedSinceMs = now;
      lastFirebaseSuccessMs = now;
      lastFirebaseResetMs = now;
      LOG_PRINTF("[WiFi] Connected! IP: %s | RSSI: %d dBm\n",
                 WiFi.localIP().toString().c_str(), WiFi.RSSI());
      ensureNetworkServicesStarted();
    }

    // Retry NTP sync periodically if wall-clock time is not yet synced
    if (time(nullptr) < 1700000000L && (now - lastNtpSyncAttempt > 30000)) {
      lastNtpSyncAttempt = now;
      configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
      LOG_PRINTLN("[NTP] Retrying time sync...");
    }

    // Firebase session watchdog while Wi-Fi is healthy
    if (firebaseStarted) {
      unsigned long fbDownMs = now - lastFirebaseSuccessMs;
      if (fbDownMs > FIREBASE_RESTART_TIMEOUT_MS) {
        LOG_PRINTLN("[SELF-HEAL] Firebase unresponsive > 4 min with WiFi up. Restarting ESP32...");
        delay(500);
        ESP.restart();
      } else if (fbDownMs > FIREBASE_SESSION_RESET_MS &&
                 (now - lastFirebaseResetMs > FIREBASE_SESSION_RESET_MS)) {
        lastFirebaseResetMs = now;
        LOG_PRINTLN("[SELF-HEAL] Resetting stalled Firebase session...");
        fbdo.clear();
        fbdoCmd.clear();
        Firebase.reset(&config);
        Firebase.begin(&config, &auth);
        esp_task_wdt_reset();
      }
    }
  } else {
    if (wasWifiConnected) {
      wasWifiConnected = false;
      wifiDisconnectedSince = now;
      lastWifiReconnectAttempt = 0;
      Serial.println("[WiFi] Disconnected! Starting auto-recovery...");
    } else if (wifiDisconnectedSince == 0) {
      wifiDisconnectedSince = now;
    }

    unsigned long disconnectedFor = now - wifiDisconnectedSince;

    if (disconnectedFor > WIFI_RESTART_TIMEOUT_MS) {
      Serial.println("[SELF-HEAL] WiFi disconnected > 5 min. Rebooting ESP32 to reset RF...");
      delay(500);
      ESP.restart();
    }

    if (lastWifiReconnectAttempt == 0 ||
        (now - lastWifiReconnectAttempt > WIFI_RECONNECT_INTERVAL_MS)) {
      lastWifiReconnectAttempt = now;
      bool escalate = (disconnectedFor > WIFI_ESCALATE_RESET_MS);
      Serial.printf("[WiFi] Reconnect attempt (down %lus, fullReset=%d)...\n",
                    disconnectedFor / 1000UL, escalate ? 1 : 0);
      configureAndBeginWiFi(escalate);
    }
  }
}

void setup() {
  Serial.begin(115200);

  // Enable hardware Task Watchdog (30s panic reset if any loop/setup task hangs)
  esp_task_wdt_init(WDT_TIMEOUT_SEC, true);
  esp_task_wdt_add(NULL);

  // Initialize relay outputs immediately to LOW before any peripheral boots
  controls.init();

  initSerial2();
  lastUartRecoveryMs = millis();

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  Serial.println("\n\n==================================================");
  Serial.println("   EASTMAN SMART MAX 6100 - 115200 BAUD RECEIVER   ");
  Serial.println("==================================================");

  Serial.printf("Connecting to WiFi: %s (non-blocking boot)\n", ssid);
  configureAndBeginWiFi(false);

  unsigned long wifiWaitStart = millis();
  while (WiFi.status() != WL_CONNECTED &&
         (millis() - wifiWaitStart) < WIFI_CONNECT_BOOT_TIMEOUT_MS) {
    esp_task_wdt_reset();
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    wasWifiConnected = true;
    networkConnectedSinceMs = millis();
    Serial.println("WiFi connected!");
    Serial.print("IP Address: http://");
    Serial.println(WiFi.localIP());
    ensureNetworkServicesStarted();
  } else {
    wasWifiConnected = false;
    wifiDisconnectedSince = millis();
    lastWifiReconnectAttempt = millis();
    Serial.println("[WiFi] Router not ready at boot. Continuing offline & retrying in loop()...");
  }

  server.on("/telemetry", HTTP_GET, handleTelemetry);
  server.on("/controls", HTTP_GET, handleGetControls);
  server.on(
      "/controls", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL,
      [](AsyncWebServerRequest *request, uint8_t *data, size_t len,
         size_t index, size_t total) {
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, data, len);
        if (!err) {
          if (doc["socket"].is<int>()) {
            int sock = doc["socket"].as<int>();
            String mode = doc["mode"] | "AUTO";
            bool state = doc["state"] | false;
            controls.handleCommand(sock, mode, state);
          }
          if (doc["config"].is<JsonObject>()) {
            JsonObject cfg = doc["config"].as<JsonObject>();
            controls.updateConfig(cfg);
          }
          JsonDocument respDoc;
          JsonObject root = respDoc.to<JsonObject>();
          controls.serializeState(root);
          AsyncResponseStream *response =
              request->beginResponseStream("application/json");
          serializeJson(respDoc, *response);
          request->send(response);
        } else {
          request->send(400, "application/json", "{\"error\":\"invalid json\"}");
        }
      });
  server.begin();
  Serial.println("Web server started at http://" + WiFi.localIP().toString() +
                 "/telemetry");
}

void loop() {
  esp_task_wdt_reset(); // Feed hardware watchdog on every main loop pass

  maintainNetworkAndSelfHeal();

  if (networkServicesStarted && WiFi.status() == WL_CONNECTED) {
    ArduinoOTA.handle();
  }

  bool isFresh = hasReceivedFrame && ((millis() - telemetry.lastUpdateTime) < 5000);
  controls.update(telemetry.pvPower, telemetry.loadPercentage,
                  telemetry.batteryVoltage, isFresh, telemetry.acInputVoltage,
                  telemetry.batteryCurrent);

  // UART self-healing: re-initialize Serial2 if no valid inverter frame arrives for 30s
  if ((!hasReceivedFrame && (millis() - lastUartRecoveryMs > UART_RECOVERY_INTERVAL_MS)) ||
      (hasReceivedFrame && (millis() - telemetry.lastUpdateTime > UART_RECOVERY_INTERVAL_MS) &&
       (millis() - lastUartRecoveryMs > UART_RECOVERY_INTERVAL_MS))) {
    lastUartRecoveryMs = millis();
    LOG_PRINTLN("[SELF-HEAL] No valid inverter frame for 30s. Re-initializing Serial2...");
    initSerial2();
  }

  // Blink blue LED every 30 seconds if all systems are nominal (WiFi, Firebase, and Inverter data)
  static unsigned long lastBlinkTime = 0;
  if (millis() - lastBlinkTime > 30000) {
    lastBlinkTime = millis();
    if (isFresh && WiFi.status() == WL_CONNECTED && firebaseStarted && Firebase.ready()) {
      digitalWrite(LED_PIN, HIGH);
      delay(50);
      digitalWrite(LED_PIN, LOW);
    }
  }

  // Only interact with Firebase when WiFi is genuinely connected
  if (WiFi.status() == WL_CONNECTED && firebaseStarted && Firebase.ready() &&
      (millis() - lastFirebaseUpdate > 2500)) { // 2.5 seconds interval
    lastFirebaseUpdate = millis();
    esp_task_wdt_reset();

    time_t nowTs;
    time(&nowTs);

    FirebaseJson json;
    json.set("status", isFresh ? "online" : "stale");
    json.set("inverter_connected", isFresh);
    json.set("last_updated", (long)nowTs);
    json.set("data/batteryVoltage", telemetry.batteryVoltage);
    json.set("data/batteryCurrent", telemetry.batteryCurrent);
    json.set("data/pvVoltage", telemetry.pvVoltage);
    json.set("data/pvCurrent", telemetry.pvCurrent);
    json.set("data/pvPower", telemetry.pvPower);
    json.set("data/acInputVoltage", telemetry.acInputVoltage);
    json.set("data/acInputFrequency", telemetry.acInputFrequency);
    json.set("data/acOutputVoltage", telemetry.acOutputVoltage);
    json.set("data/acOutputFrequency", telemetry.acOutputFrequency);
    json.set("data/loadPercentage", telemetry.loadPercentage);
    json.set("data/pvEnergy", telemetry.pvEnergy);
    json.set("data/socket1State", controls.getState().s1_actual_state);
    json.set("data/socket2State", controls.getState().s2_actual_state);
    json.set("data/lastUpdateMs", millis() - telemetry.lastUpdateTime);

    if (Firebase.RTDB.setJSON(&fbdo, "/telemetry/live", &json)) {
      lastFirebaseSuccessMs = millis();
      LOG_PRINTLN("[Firebase] Push successful");
      // Push controls state to /telemetry/controls/state (smart filter: on change or 30s heartbeat)
      // Slashes write counts by >90% without losing instant reactivity
      pushControlsStateToFirebase(false);
    } else {
      LOG_PRINTF("[Firebase] Push failed: %s\n", fbdo.errorReason().c_str());
    }
    esp_task_wdt_reset();
  }

  // Check for incoming App commands via Firebase under /telemetry/controls/commands
  static unsigned long lastCmdCheck = 0;
  if (WiFi.status() == WL_CONNECTED && firebaseStarted && Firebase.ready() &&
      (millis() - lastCmdCheck > 2500)) {
    lastCmdCheck = millis();
    esp_task_wdt_reset();
    if (Firebase.RTDB.getJSON(&fbdoCmd, "/telemetry/controls/commands")) {
      lastFirebaseSuccessMs = millis();
      if (fbdoCmd.dataType() == "json") {
        FirebaseJson &cmdJson = fbdoCmd.jsonObject();
        FirebaseJsonData result;
        cmdJson.get(result, "pending");
        if (result.success && result.to<bool>() == true) {
          int socket = 1;
          String mode = "AUTO";
          bool targetState = false;

          cmdJson.get(result, "socket");
          if (result.success) socket = result.to<int>();
          cmdJson.get(result, "mode");
          if (result.success) mode = result.to<String>();
          cmdJson.get(result, "state");
          if (result.success) targetState = result.to<bool>();

          controls.handleCommand(socket, mode, targetState);

          Firebase.RTDB.setBool(&fbdoCmd, "/telemetry/controls/commands/pending", false);
          LOG_PRINTF("[COMMAND] Processed Socket %d: mode=%s, state=%d\n",
                     socket, mode.c_str(), targetState);

          // Immediately push updated state so mobile app gets instant response!
          pushControlsStateToFirebase(true);
        }
      }
    }
    esp_task_wdt_reset();
  }

  // Sync automation threshold config from Firebase every 60 seconds (1 read / min)
  static unsigned long lastConfigCheck = 0;
  if (WiFi.status() == WL_CONNECTED && firebaseStarted && Firebase.ready() &&
      (millis() - lastConfigCheck > 60000)) {
    lastConfigCheck = millis();
    esp_task_wdt_reset();
    if (Firebase.RTDB.getJSON(&fbdoCmd, "/telemetry/controls/config")) {
      lastFirebaseSuccessMs = millis();
      if (fbdoCmd.dataType() == "json") {
        FirebaseJson &cfgJson = fbdoCmd.jsonObject();
        String cfgStr;
        cfgJson.toString(cfgStr, false);
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, cfgStr);
        if (!err && doc.is<JsonObject>()) {
          JsonObject obj = doc.as<JsonObject>();
          controls.updateConfig(obj);
        }
      }
    }
    esp_task_wdt_reset();
  }

  // --- Historical Data Logging (30-day circular buffer) ---
  static unsigned long lastHistoryUpdate = millis(); // Start timer now, don't push on boot
  
  if (WiFi.status() == WL_CONNECTED && firebaseStarted && Firebase.ready() &&
      (millis() - lastHistoryUpdate > 300000)) {
    // Only attempt to push if we have fresh telemetry data
    if (hasReceivedFrame && (millis() - telemetry.lastUpdateTime < 10000) && historySampleCount > 0) {
      struct tm timeinfo;
      if (getLocalTime(&timeinfo, 10)) { // Don't block for long
        lastHistoryUpdate = millis();
        int timeSlot = (timeinfo.tm_hour * 60 + timeinfo.tm_min) / 5;
        int dayOfMonth = timeinfo.tm_mday;
        
        time_t now;
        time(&now);

        float avgPvPower = (historySampleCount > 0) ? (sumPvPower / historySampleCount) : 0;
        float avgLoad = (historySampleCount > 0) ? (sumLoadPercentage / historySampleCount) : 0;
        float avgBattV = (historySampleCount > 0) ? (sumBatteryVoltage / historySampleCount) : 0;

        FirebaseJson historyJson;
        historyJson.set("batteryVoltage", avgBattV);
        historyJson.set("loadPercentage", avgLoad);
        historyJson.set("pvPower", avgPvPower);
        historyJson.set("pvEnergy", telemetry.pvEnergy); // Cumulative counter, use snapshot
        historyJson.set("timestamp", (long)now);

        // Reset accumulators for the next 5 min window
        sumPvPower = 0;
        sumLoadPercentage = 0;
        sumBatteryVoltage = 0;
        historySampleCount = 0;

        char path[64];
        snprintf(path, sizeof(path), "/telemetry/history/day_%d/slot_%d", dayOfMonth, timeSlot);

        if (Firebase.RTDB.setJSON(&fbdo, path, &historyJson)) {
          lastFirebaseSuccessMs = millis();
          LOG_PRINTF("[History] Successfully pushed to %s\n", path);
        } else {
          LOG_PRINTF("[History] Failed to push to %s: %s\n", path, fbdo.errorReason().c_str());
        }
      }
    } else {
      // We have no fresh data, but we already successfully ran before. We'll wait another 5 mins.
      lastHistoryUpdate = millis();
      LOG_PRINTLN("[History] Skipping push: Telemetry data is stale or empty.");
    }
  }

  static unsigned long lastByteTime = 0;
  static unsigned long lastDiagTime = 0;
  static int totalBytes = 0;

  if (millis() - lastDiagTime > 3000) {
    lastDiagTime = millis();
    int rxState = digitalRead(RXD2);
    LOG_PRINTF(
        "\n[STATUS 115200] Pin %d (RX): %s | Status: %s | WiFi: %s | Total bytes: %d\n",
        RXD2, rxState ? "HIGH" : "LOW",
        isFresh ? "ONLINE (DATA STREAMING)" : "WAITING FOR 0xFFFF FRAME",
        (WiFi.status() == WL_CONNECTED) ? "CONNECTED" : "DISCONNECTED",
        totalBytes);
  }

  while (Serial2.available()) {
    uint8_t b = Serial2.read();
    unsigned long now = millis();
    totalBytes++;

    if (now - lastByteTime > 30) {
      Serial.print("\n[RAW 115200] ");
    }
    Serial.printf("%02X ", b);
    lastByteTime = now;

    // Reset partial frame if >100ms elapsed since previous frame byte (26 bytes take ~2.3ms at 115200)
    if (headerFound && (now - lastFrameByteMs > 100)) {
      bufferIndex = 0;
      headerFound = false;
    }
    lastFrameByteMs = now;

    // Detect 0xFFFF header
    if (!headerFound) {
      if (bufferIndex == 0 && b == 0xFF) {
        buffer[bufferIndex++] = b;
      } else if (bufferIndex == 1 && b == 0xFF) {
        buffer[bufferIndex++] = b;
        headerFound = true;
      } else {
        bufferIndex = (b == 0xFF) ? 1 : 0;
        if (b == 0xFF)
          buffer[0] = 0xFF;
      }
    } else {
      buffer[bufferIndex++] = b;
      if (bufferIndex >= FRAME_SIZE) {
        parseEastmanFrame();
        bufferIndex = 0;
        headerFound = false;
      }
    }
  }

  delay(1);
}
