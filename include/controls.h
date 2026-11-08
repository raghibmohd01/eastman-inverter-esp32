#ifndef CONTROLS_H
#define CONTROLS_H

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <time.h>
#include <math.h>

// Safe GPIO Pins on ESP32 DevKit V1 (No boot strapping conflicts)
#define RELAY_GEYSER_PIN 18
#define RELAY_LIGHT_PIN  19

enum SocketMode {
  MODE_MANUAL = 0,
  MODE_AUTO = 1
};

struct SocketConfig {
  // Socket 1: Geyser
  int s1_mode;              // 0 = MANUAL, 1 = AUTO
  bool s1_manual_state;     // ON / OFF when in manual mode
  float s1_pv_on_watts;     // default 1000 W
  float s1_pv_off_watts;    // default 900 W
  float s1_load_max_pct;    // default 50.0 %
  float s1_soc_min_pct;     // default 80.0 %
  float s1_soc_cutoff_pct;  // default 70.0 %
  int s1_cooldown_sec;      // default 180 s

  // Socket 2: Light
  int s2_mode;              // 0 = MANUAL, 1 = AUTO
  bool s2_manual_state;     // ON / OFF when in manual mode
  int s2_off_hour;          // default 22 (10 PM)
  int s2_off_min;           // default 0
  float latitude;           // default 28.6139
  float longitude;          // default 77.2090
};

struct SocketRuntimeState {
  bool s1_actual_state;
  String s1_reason;
  unsigned long s1_last_turn_on_ms;
  unsigned long s1_last_turn_off_ms;
  unsigned long s1_low_pv_start_ms;
  int s1_cooldown_remaining_sec;

  bool s2_actual_state;
  String s2_reason;
  int s2_sunset_minutes;

  unsigned long last_relay_switch_ms;
  bool s1_physical_pin_state;
  bool s2_physical_pin_state;
};

class ControlsController {
private:
  Preferences prefs;
  SocketConfig config;
  SocketRuntimeState state;

public:
  ControlsController() {}

  void init() {
    // 1. Immediately drive pins LOW before configuring as OUTPUT
    digitalWrite(RELAY_GEYSER_PIN, LOW);
    digitalWrite(RELAY_LIGHT_PIN, LOW);
    pinMode(RELAY_GEYSER_PIN, OUTPUT);
    pinMode(RELAY_LIGHT_PIN, OUTPUT);
    digitalWrite(RELAY_GEYSER_PIN, LOW);
    digitalWrite(RELAY_LIGHT_PIN, LOW);

    state.s1_actual_state = false;
    state.s2_actual_state = false;
    state.s1_physical_pin_state = false;
    state.s2_physical_pin_state = false;
    state.s1_last_turn_on_ms = 0;
    state.s1_last_turn_off_ms = 0;
    state.s1_low_pv_start_ms = 0;
    state.s1_cooldown_remaining_sec = 0;
    state.last_relay_switch_ms = 0;
    state.s1_reason = "Booting...";
    state.s2_reason = "Booting...";
    state.s2_sunset_minutes = 18 * 60; // 18:00 fallback

    loadPreferences();
  }

  void loadPreferences() {
    prefs.begin("controls", false);
    config.s1_mode = prefs.getInt("s1_mode", MODE_AUTO);
    config.s1_manual_state = prefs.getBool("s1_m_state", false);
    config.s1_pv_on_watts = prefs.getFloat("s1_pvon", 1000.0f);
    config.s1_pv_off_watts = prefs.getFloat("s1_pvoff", 900.0f);
    config.s1_load_max_pct = prefs.getFloat("s1_ldmax", 50.0f);
    config.s1_soc_min_pct = prefs.getFloat("s1_socmin", 80.0f);
    config.s1_soc_cutoff_pct = prefs.getFloat("s1_soccut", 70.0f);
    config.s1_cooldown_sec = prefs.getInt("s1_cd", 180);

    config.s2_mode = prefs.getInt("s2_mode", MODE_AUTO);
    config.s2_manual_state = prefs.getBool("s2_m_state", false);
    config.s2_off_hour = prefs.getInt("s2_off_h", 22);
    config.s2_off_min = prefs.getInt("s2_off_m", 0);
    config.latitude = prefs.getFloat("lat", 28.6139f);
    config.longitude = prefs.getFloat("lon", 77.2090f);
    prefs.end();
  }

  void savePreferences() {
    prefs.begin("controls", false);
    prefs.putInt("s1_mode", config.s1_mode);
    prefs.putBool("s1_m_state", config.s1_manual_state);
    prefs.putFloat("s1_pvon", config.s1_pv_on_watts);
    prefs.putFloat("s1_pvoff", config.s1_pv_off_watts);
    prefs.putFloat("s1_ldmax", config.s1_load_max_pct);
    prefs.putFloat("s1_socmin", config.s1_soc_min_pct);
    prefs.putFloat("s1_soccut", config.s1_soc_cutoff_pct);
    prefs.putInt("s1_cd", config.s1_cooldown_sec);

    prefs.putInt("s2_mode", config.s2_mode);
    prefs.putBool("s2_m_state", config.s2_manual_state);
    prefs.putInt("s2_off_h", config.s2_off_hour);
    prefs.putInt("s2_off_m", config.s2_off_min);
    prefs.putFloat("lat", config.latitude);
    prefs.putFloat("lon", config.longitude);
    prefs.end();
  }

  // Exact 48V Lead-Acid / Tubular SOC calculation (aligned with Flutter app)
  static float calculateSOC(float voltage) {
    struct CurvePoint { float v; float soc; };
    static const CurvePoint pts[] = {
      {42.0f, 0.0f},  {44.5f, 10.0f}, {45.8f, 20.0f}, {46.8f, 30.0f},
      {47.6f, 40.0f}, {48.2f, 50.0f}, {48.7f, 60.0f}, {49.1f, 70.0f},
      {49.6f, 80.0f}, {50.0f, 90.0f}, {50.4f, 100.0f}, {54.0f, 100.0f}
    };
    const int count = sizeof(pts) / sizeof(pts[0]);
    if (voltage <= pts[0].v) return 0.0f;
    if (voltage >= pts[count - 1].v) return 100.0f;
    for (int i = 0; i < count - 1; i++) {
      if (voltage >= pts[i].v && voltage <= pts[i + 1].v) {
        float f = (voltage - pts[i].v) / (pts[i + 1].v - pts[i].v);
        return pts[i].soc + f * (pts[i + 1].soc - pts[i].soc);
      }
    }
    return 0.0f;
  }

  // Astronomical sunset estimation (minutes from midnight local time)
  static int calculateSunsetMinutes(int dayOfYear, float lat, float lon, float tzHours) {
    float gamma = 2.0f * (float)M_PI / 365.0f * (dayOfYear - 1);
    float eqtime = 229.18f * (0.000075f + 0.001868f * cos(gamma) - 0.032077f * sin(gamma)
                            - 0.014615f * cos(2.0f * gamma) - 0.040849f * sin(2.0f * gamma));
    float decl = 0.006918f - 0.399912f * cos(gamma) + 0.070257f * sin(gamma)
                 - 0.006758f * cos(2.0f * gamma) + 0.000907f * sin(2.0f * gamma)
                 - 0.002697f * cos(3.0f * gamma) + 0.00148f * sin(3.0f * gamma);
    float latRad = lat * (float)M_PI / 180.0f;
    float cosHa = (cos(90.833f * (float)M_PI / 180.0f) / (cos(latRad) * cos(decl))) - tan(latRad) * tan(decl);
    if (cosHa < -1.0f) cosHa = -1.0f;
    if (cosHa > 1.0f) cosHa = 1.0f;
    float ha = acos(cosHa) * 180.0f / (float)M_PI;
    float solarNoonUtc = 720.0f - 4.0f * lon - eqtime;
    float sunsetUtc = solarNoonUtc + ha * 4.0f;
    float sunsetLocal = sunsetUtc + tzHours * 60.0f;
    return (int)sunsetLocal;
  }

  void update(float pvPower, float loadPercentage, float batteryVoltage, bool isTelemetryFresh) {
    unsigned long now = millis();
    float soc = calculateSOC(batteryVoltage);

    // -------------------------------------------------------------
    // Socket 1: Geyser Logic
    // -------------------------------------------------------------
    if (config.s1_mode == MODE_MANUAL) {
      state.s1_actual_state = config.s1_manual_state;
      state.s1_reason = config.s1_manual_state ? "Manual ON" : "Manual OFF";
      state.s1_cooldown_remaining_sec = 0;
    } else {
      // AUTO Mode
      if (!isTelemetryFresh) {
        // Failsafe: Disconnect geyser if telemetry is lost
        if (state.s1_actual_state) {
          state.s1_actual_state = false;
          state.s1_last_turn_off_ms = now;
        }
        state.s1_reason = "Failsafe: Inverter telemetry lost";
      } else {
        // Calculate remaining cooldown if recently turned off
        unsigned long elapsedSinceOff = (state.s1_last_turn_off_ms == 0) ? 9999999UL : (now - state.s1_last_turn_off_ms);
        unsigned long cooldownMs = (unsigned long)config.s1_cooldown_sec * 1000UL;
        if (elapsedSinceOff < cooldownMs) {
          state.s1_cooldown_remaining_sec = (cooldownMs - elapsedSinceOff) / 1000UL;
        } else {
          state.s1_cooldown_remaining_sec = 0;
        }

        if (state.s1_actual_state) {
          // Geyser is currently ON -> Evaluate Cutoff Conditions
          bool trip = false;

          // 1. Absolute Emergency Overload (>85%)
          if (loadPercentage > 85.0f) {
            trip = true;
            state.s1_reason = "Emergency OFF: Inverter load > 85%";
          }
          // 2. Secondary appliance surge (effective house load without geyser exceeds max load %)
          // Geyser typically contributes ~28-32% on a 6kW inverter.
          else if ((loadPercentage - 28.0f) > config.s1_load_max_pct) {
            trip = true;
            state.s1_reason = "Auto OFF: Other appliance surge (Load > 50%)";
          }
          // 3. Battery SOC drop below cutoff threshold
          else if (soc < config.s1_soc_cutoff_pct) {
            trip = true;
            state.s1_reason = "Auto OFF: Battery SOC (" + String(soc, 0) + "%) < " + String(config.s1_soc_cutoff_pct, 0) + "%";
          }
          // 4. Solar PV deficit (>60s persistence)
          else if (pvPower < config.s1_pv_off_watts) {
            if (state.s1_low_pv_start_ms == 0) {
              state.s1_low_pv_start_ms = now;
            }
            if ((now - state.s1_low_pv_start_ms) > 60000UL) {
              trip = true;
              state.s1_reason = "Auto OFF: Solar PV < " + String((int)config.s1_pv_off_watts) + "W for > 60s";
            } else {
              int remaining = 60 - (int)((now - state.s1_low_pv_start_ms) / 1000UL);
              state.s1_reason = "Auto ON: Solar deficit grace (" + String(remaining) + "s)";
            }
          } else {
            state.s1_low_pv_start_ms = 0;
            state.s1_reason = "Auto ON: Solar heating active";
          }

          if (trip) {
            state.s1_actual_state = false;
            state.s1_last_turn_off_ms = now;
            state.s1_low_pv_start_ms = 0;
          }
        } else {
          // Geyser is currently OFF -> Evaluate Turn-ON Conditions
          if (state.s1_cooldown_remaining_sec > 0) {
            state.s1_reason = "Auto OFF: Cooldown (" + String(state.s1_cooldown_remaining_sec) + "s)";
          } else {
            bool pvOk = (pvPower >= config.s1_pv_on_watts);
            bool loadOk = (loadPercentage < config.s1_load_max_pct);
            bool socOk = (soc >= config.s1_soc_min_pct);

            if (pvOk && loadOk && socOk) {
              state.s1_actual_state = true;
              state.s1_last_turn_on_ms = now;
              state.s1_low_pv_start_ms = 0;
              state.s1_reason = "Auto ON: Solar surplus active";
            } else {
              if (!pvOk) {
                state.s1_reason = "Auto OFF: Solar PV (" + String((int)pvPower) + "W) < " + String((int)config.s1_pv_on_watts) + "W";
              } else if (!loadOk) {
                state.s1_reason = "Auto OFF: Load (" + String(loadPercentage, 0) + "%) >= " + String(config.s1_load_max_pct, 0) + "%";
              } else {
                state.s1_reason = "Auto OFF: Battery SOC (" + String(soc, 0) + "%) < " + String(config.s1_soc_min_pct, 0) + "%";
              }
            }
          }
        }
      }
    }

    // -------------------------------------------------------------
    // Socket 2: Outdoor Light Logic
    // -------------------------------------------------------------
    if (config.s2_mode == MODE_MANUAL) {
      state.s2_actual_state = config.s2_manual_state;
      state.s2_reason = config.s2_manual_state ? "Manual ON" : "Manual OFF";
    } else {
      // AUTO Mode (Sunset -> 22:00)
      struct tm timeinfo;
      if (getLocalTime(&timeinfo, 10)) {
        int currentMinutes = timeinfo.tm_hour * 60 + timeinfo.tm_min;
        int offMinutes = config.s2_off_hour * 60 + config.s2_off_min;
        state.s2_sunset_minutes = calculateSunsetMinutes(timeinfo.tm_yday + 1, config.latitude, config.longitude, 5.5f);

        if (currentMinutes >= state.s2_sunset_minutes && currentMinutes < offMinutes) {
          state.s2_actual_state = true;
          int sunsetH = state.s2_sunset_minutes / 60;
          int sunsetM = state.s2_sunset_minutes % 60;
          char buf[64];
          snprintf(buf, sizeof(buf), "Auto ON: Sunset active (from %02d:%02d to %02d:%02d)",
                   sunsetH, sunsetM, config.s2_off_hour, config.s2_off_min);
          state.s2_reason = String(buf);
        } else if (currentMinutes >= offMinutes) {
          state.s2_actual_state = false;
          state.s2_reason = "Auto OFF: Past " + String(config.s2_off_hour) + ":00 cutoff";
        } else {
          state.s2_actual_state = false;
          int sunsetH = state.s2_sunset_minutes / 60;
          int sunsetM = state.s2_sunset_minutes % 60;
          char buf[64];
          snprintf(buf, sizeof(buf), "Auto OFF: Daytime (Sunset at %02d:%02d)", sunsetH, sunsetM);
          state.s2_reason = String(buf);
        }
      } else {
        state.s2_actual_state = false;
        state.s2_reason = "Auto OFF: Waiting for NTP time sync";
      }
    }

    // Apply hardware outputs with 200ms anti-brownout staggering
    applyRelays();
  }

  void applyRelays() {
    unsigned long now = millis();

    // 1. Channel 1: Geyser
    if (state.s1_actual_state != state.s1_physical_pin_state) {
      if (now - state.last_relay_switch_ms >= 200UL) {
        state.s1_physical_pin_state = state.s1_actual_state;
        digitalWrite(RELAY_GEYSER_PIN, state.s1_physical_pin_state ? HIGH : LOW);
        state.last_relay_switch_ms = now;
        Serial.printf("[RELAY] Socket 1 (Geyser) set to %s\n", state.s1_physical_pin_state ? "HIGH (ON)" : "LOW (OFF)");
      }
      return; // Guarantee 200ms gap before next channel switches
    }

    // 2. Channel 2: Light
    if (state.s2_actual_state != state.s2_physical_pin_state) {
      if (now - state.last_relay_switch_ms >= 200UL) {
        state.s2_physical_pin_state = state.s2_actual_state;
        digitalWrite(RELAY_LIGHT_PIN, state.s2_physical_pin_state ? HIGH : LOW);
        state.last_relay_switch_ms = now;
        Serial.printf("[RELAY] Socket 2 (Light) set to %s\n", state.s2_physical_pin_state ? "HIGH (ON)" : "LOW (OFF)");
      }
    }
  }

  // Handle incoming command from App
  bool handleCommand(int socket, const String& modeStr, bool targetState) {
    bool changed = false;
    int mode = (modeStr == "MANUAL" || modeStr == "manual") ? MODE_MANUAL : MODE_AUTO;

    if (socket == 1) {
      if (config.s1_mode != mode || config.s1_manual_state != targetState) {
        config.s1_mode = mode;
        if (mode == MODE_MANUAL) {
          config.s1_manual_state = targetState;
          state.s1_actual_state = targetState;
          state.s1_reason = targetState ? "Manual ON" : "Manual OFF";
        }
        changed = true;
      }
    } else if (socket == 2) {
      if (config.s2_mode != mode || config.s2_manual_state != targetState) {
        config.s2_mode = mode;
        if (mode == MODE_MANUAL) {
          config.s2_manual_state = targetState;
          state.s2_actual_state = targetState;
          state.s2_reason = targetState ? "Manual ON" : "Manual OFF";
        }
        changed = true;
      }
    }

    if (changed) {
      savePreferences();
    }
    return changed;
  }

  // Handle incoming config update from App
  void updateConfig(JsonObject& cfgDoc) {
    if (cfgDoc["s1_pv_on"].is<float>()) config.s1_pv_on_watts = cfgDoc["s1_pv_on"].as<float>();
    if (cfgDoc["s1_pv_off"].is<float>()) config.s1_pv_off_watts = cfgDoc["s1_pv_off"].as<float>();
    if (cfgDoc["s1_load_max"].is<float>()) config.s1_load_max_pct = cfgDoc["s1_load_max"].as<float>();
    if (cfgDoc["s1_soc_min"].is<float>()) config.s1_soc_min_pct = cfgDoc["s1_soc_min"].as<float>();
    if (cfgDoc["s1_soc_cutoff"].is<float>()) config.s1_soc_cutoff_pct = cfgDoc["s1_soc_cutoff"].as<float>();
    if (cfgDoc["s1_cooldown"].is<int>()) config.s1_cooldown_sec = cfgDoc["s1_cooldown"].as<int>();
    if (cfgDoc["s2_off_hour"].is<int>()) config.s2_off_hour = cfgDoc["s2_off_hour"].as<int>();
    if (cfgDoc["s2_off_min"].is<int>()) config.s2_off_min = cfgDoc["s2_off_min"].as<int>();
    if (cfgDoc["latitude"].is<float>()) config.latitude = cfgDoc["latitude"].as<float>();
    if (cfgDoc["longitude"].is<float>()) config.longitude = cfgDoc["longitude"].as<float>();
    savePreferences();
  }

  void serializeState(JsonObject& root) {
    JsonObject s1 = root["socket1"].to<JsonObject>();
    s1["state"] = state.s1_actual_state;
    s1["mode"] = (config.s1_mode == MODE_MANUAL) ? "MANUAL" : "AUTO";
    s1["reason"] = state.s1_reason;
    s1["cooldown_remaining_sec"] = state.s1_cooldown_remaining_sec;

    JsonObject s2 = root["socket2"].to<JsonObject>();
    s2["state"] = state.s2_actual_state;
    s2["mode"] = (config.s2_mode == MODE_MANUAL) ? "MANUAL" : "AUTO";
    s2["reason"] = state.s2_reason;
    s2["sunset_minutes"] = state.s2_sunset_minutes;

    JsonObject cfg = root["config"].to<JsonObject>();
    cfg["s1_pv_on"] = config.s1_pv_on_watts;
    cfg["s1_pv_off"] = config.s1_pv_off_watts;
    cfg["s1_load_max"] = config.s1_load_max_pct;
    cfg["s1_soc_min"] = config.s1_soc_min_pct;
    cfg["s1_soc_cutoff"] = config.s1_soc_cutoff_pct;
    cfg["s1_cooldown"] = config.s1_cooldown_sec;
    cfg["s2_off_hour"] = config.s2_off_hour;
    cfg["s2_off_min"] = config.s2_off_min;
  }

  const SocketConfig& getConfig() const { return config; }
  const SocketRuntimeState& getState() const { return state; }
};

extern ControlsController controls;

#endif // CONTROLS_H

