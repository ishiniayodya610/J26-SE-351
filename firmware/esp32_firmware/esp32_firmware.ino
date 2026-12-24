/**
 * AquaGuard AI — Autonomous Edge TinyML IoT Controller & Gatekeeper
 * Target Hardware: NodeMCU ESP32 30-Pin USB-C (MD0935 / ESP-WROOM-32 / CP2102)
 *
 * Bench-verified rules enforced in this firmware:
 *   1. Glitch-free Active-LOW relay boot (digitalWrite HIGH before pinMode OUTPUT).
 *   2. pH 1:2 voltage divider math on GPIO 34 using factory-calibrated analogReadMilliVolts().
 *   3. Sequential TDS power-gated sampling (GPIO 25) to prevent water ground-loop drift.
 *   4. DS18B20 fault check (-127°C / 85°C) with fail-safe heater lockout.
 *   5. 3-point piecewise 2-slope pH calibration (6.86 / 4.01 / 9.18) + ATC in NVS.
 *   6. 1-point TDS calibration (k_tds) with temperature compensation in NVS.
 *   7. Non-blocking 3-button state machine (BTN1 D33, BTN2 D32, BTN3 D19) + 3-page OLED.
 *   8. On-device INT8 TinyML Gatekeeper (delta_temp, delta_ph, delta_tds @ 1 Hz).
 *   9. Safe USB-only DRY_RUN_TEST_MODE and ENABLE_WIFI flag for phased bring-up.
 */

#include "config.h"
#include <Preferences.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <math.h>
#include <string.h>

#if ENABLE_TINYML
#include <AquaGuard-TinyML-Gatekeeper_inferencing.h>
#endif

#if USE_OLED_DISPLAY
#include <Wire.h>
#include <Adafruit_GFX.h>
#if USE_SH1106_OLED
#include <Adafruit_SH110X.h>
Adafruit_SH1106G display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
#define OLED_WHITE SH110X_WHITE
#define OLED_BLACK SH110X_BLACK
#else
#include <Adafruit_SSD1306.h>
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
#define OLED_WHITE SSD1306_WHITE
#define OLED_BLACK SSD1306_BLACK
#endif
bool display_active = false;
#endif

#if ENABLE_WIFI
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <HTTPClient.h>
WebServer server(80);
DNSServer dnsServer;
const byte DNS_PORT = 53;
#endif

// ==============================================================================
// SYSTEM MODES & DATA STRUCTURES
// ==============================================================================
enum SystemMode {
    MODE_NORMAL = 0,
    MODE_FAULT,
    MODE_SELF_CHECK,
    MODE_CALIBRATION,
    MODE_MAINTENANCE,
    MODE_ESTOP,
    MODE_WIFI_PROVISION
};

enum CalTarget {
    CAL_PH_686 = 0,
    CAL_PH_401,
    CAL_PH_918,
    CAL_TDS_REF,
    CAL_FACTORY_RESET,
    CAL_COUNT
};

struct CalibrationData {
    float ph_v686;
    float ph_v401;
    float ph_v918;
    float tds_k;
    bool  saved_in_nvs;
};

struct RuntimeConfig {
    float target_temp_c;
    float target_ph;
    int   target_tds_ppm;
    char  wifi_ssid[32];
    char  wifi_pass[64];
    char  server_url[128];
    char  device_uid[32];
    char  tank_id[64];
};

struct SensorReading {
    float temp_c;
    float ph_voltage;     // Reconstructed true MD0415 Po voltage (2x divider)
    float ph_pin_mv;      // Raw calibrated mV at GPIO 34
    float ph;
    float tds_voltage;    // Direct voltage at GPIO 35
    float tds_pin_mv;     // Raw calibrated mV at GPIO 35
    float tds_ppm;
    bool  temp_valid;
    bool  ph_valid;
    bool  tds_valid;
};

struct GatekeeperOutput {
    bool  temp_fault;
    bool  ph_fault;
    bool  tds_fault;
    bool  thermal_runaway;
    const char* classification;
    float confidence;
    int   dsp_ms;
    int   infer_ms;
    float normal_conf;
    float temp_conf;
    float ph_conf;
    float tds_conf;
};

// Non-blocking button state tracker
struct ButtonTracker {
    uint8_t       pin;
    bool          stable_pressed;
    bool          last_raw_pressed;
    unsigned long last_debounce_ms;
    unsigned long press_start_ms;
    bool          hold1_fired;
    bool          hold2_fired;
};

// ==============================================================================
// GLOBALS
// ==============================================================================
Preferences prefs;
OneWire oneWire(PIN_DS18B20);
DallasTemperature tempSensors(&oneWire);

CalibrationData calData = {
    DEFAULT_PH_V_686,
    DEFAULT_PH_V_401,
    DEFAULT_PH_V_918,
    DEFAULT_TDS_K_FACTOR,
    false
};

RuntimeConfig sysConfig = {
    DEFAULT_TARGET_TEMP_C,
    DEFAULT_TARGET_PH,
    DEFAULT_TARGET_TDS_PPM,
    "",
    "",
    DEFAULT_SERVER_URL,
    DEFAULT_DEVICE_UID,
    DEFAULT_TANK_ID
};

SystemMode currentMode = MODE_NORMAL;
CalTarget  calStep = CAL_PH_686;
uint8_t    oledPage = 0; // 0: Live, 1: TinyML Health, 2: Pairing/Info

// Sensor & TinyML state
SensorReading lastRaw = { DEFAULT_TARGET_TEMP_C, 0, 0, DEFAULT_TARGET_PH, 0, 0, 0, false, false, false };
float prev_temp = DEFAULT_TARGET_TEMP_C;
float prev_ph   = DEFAULT_TARGET_PH;
float prev_tds  = (float)DEFAULT_TARGET_TDS_PPM;
float last_delta_temp = 0.0f;
float last_delta_ph   = 0.0f;
float last_delta_tds  = 0.0f;
bool  first_reading = true;
bool  simulated_fault = false;
int   health_score = 100;
int   active_fault_count = 0;

GatekeeperOutput lastMl = {
    false, false, false, false, "OPTIMAL", 1.0f, 0, 0, 1.0f, 0.0f, 0.0f, 0.0f
};

// Actuator state & timers
bool heater_active = false;
bool pump_active   = false;
bool heater_lockout = false;
bool pump_lockout   = false;
bool thermal_runaway_active = false;
unsigned long last_heater_switch_ms = 0;
unsigned long last_dose_ms = 0;
unsigned long pump_pulse_end_ms = 0;

// Cycle & self-check timers
unsigned long last_cycle_ms = 0;
unsigned long last_oled_ms  = 0;
unsigned long self_check_start_ms = 0;
int self_check_last_sec = -1;

// Buttons
ButtonTracker btnOk   = { PIN_BTN_OK,   false, false, 0, 0, false, false };
ButtonTracker btnMode = { PIN_BTN_MODE, false, false, 0, 0, false, false };
ButtonTracker btnStop = { PIN_BTN_STOP, false, false, 0, 0, false, false };

// ==============================================================================
// SAFE RELAY HELPERS (ACTIVE-LOW: LOW = ON, HIGH = OFF)
// ==============================================================================
void setHeaterRelay(bool turnOn) {
    if (turnOn && (currentMode != MODE_NORMAL || heater_lockout || thermal_runaway_active)) {
        turnOn = false;
    }
    digitalWrite(PIN_RELAY_HEATER, turnOn ? RELAY_ON : RELAY_OFF);
    if (heater_active != turnOn) {
        heater_active = turnOn;
        last_heater_switch_ms = millis();
    }
}

void setPumpRelay(bool turnOn) {
    if (turnOn && (currentMode != MODE_NORMAL || pump_lockout)) {
        turnOn = false;
    }
    digitalWrite(PIN_RELAY_PUMP, turnOn ? RELAY_ON : RELAY_OFF);
    pump_active = turnOn;
}

void forceAllRelaysOff() {
    digitalWrite(PIN_RELAY_HEATER, RELAY_OFF);
    digitalWrite(PIN_RELAY_PUMP,   RELAY_OFF);
    heater_active = false;
    pump_active   = false;
    pump_pulse_end_ms = 0;
}

void triggerPumpPulse(unsigned long durationMs, const char* reason) {
    if (currentMode != MODE_NORMAL || pump_lockout) {
        Serial.println("[PUMP] Blocked — relays locked in current mode.");
        return;
    }
    Serial.printf("[PUMP] %s (%lu ms pulse, D27 LOW -> Red LED 2 ON)\n", reason, durationMs);
    setPumpRelay(true);
    pump_pulse_end_ms = millis() + durationMs;
}

void updatePumpPulseTimer() {
    if (pump_active && pump_pulse_end_ms > 0 && (long)(millis() - pump_pulse_end_ms) >= 0) {
        setPumpRelay(false);
        pump_pulse_end_ms = 0;
        Serial.println("[PUMP] Pulse complete (D27 HIGH -> Red LED 2 OFF).");
    }
}

// ==============================================================================
// NVS STORAGE (NAMESPACE: "aquaguard")
// ==============================================================================
void loadFromNVS() {
    prefs.begin("aquaguard", true);
    calData.ph_v686      = prefs.getFloat("ph_v686", DEFAULT_PH_V_686);
    calData.ph_v401      = prefs.getFloat("ph_v401", DEFAULT_PH_V_401);
    calData.ph_v918      = prefs.getFloat("ph_v918", DEFAULT_PH_V_918);
    calData.tds_k        = prefs.getFloat("tds_k",   DEFAULT_TDS_K_FACTOR);
    calData.saved_in_nvs = prefs.getBool("cal_saved", false);

    sysConfig.target_temp_c  = prefs.getFloat("target_temp", DEFAULT_TARGET_TEMP_C);
    sysConfig.target_ph      = prefs.getFloat("target_ph",   DEFAULT_TARGET_PH);
    sysConfig.target_tds_ppm = prefs.getInt("target_tds",    DEFAULT_TARGET_TDS_PPM);
    prefs.getString("wifi_ssid",  sysConfig.wifi_ssid,  sizeof(sysConfig.wifi_ssid));
    prefs.getString("wifi_pass",  sysConfig.wifi_pass,  sizeof(sysConfig.wifi_pass));
    prefs.getString("server_url", sysConfig.server_url, sizeof(sysConfig.server_url));
    prefs.getString("tank_id",    sysConfig.tank_id,    sizeof(sysConfig.tank_id));
    prefs.end();

    if (strlen(sysConfig.server_url) == 0) {
        strncpy(sysConfig.server_url, DEFAULT_SERVER_URL, sizeof(sysConfig.server_url));
    }
}

void saveCalibrationToNVS() {
    prefs.begin("aquaguard", false);
    prefs.putFloat("ph_v686", calData.ph_v686);
    prefs.putFloat("ph_v401", calData.ph_v401);
    prefs.putFloat("ph_v918", calData.ph_v918);
    prefs.putFloat("tds_k",   calData.tds_k);
    prefs.putBool("cal_saved", true);
    prefs.end();
    calData.saved_in_nvs = true;
}

void resetCalibrationInNVS() {
    prefs.begin("aquaguard", false);
    prefs.remove("ph_v686");
    prefs.remove("ph_v401");
    prefs.remove("ph_v918");
    prefs.remove("tds_k");
    prefs.putBool("cal_saved", false);
    prefs.end();

    calData.ph_v686      = DEFAULT_PH_V_686;
    calData.ph_v401      = DEFAULT_PH_V_401;
    calData.ph_v918      = DEFAULT_PH_V_918;
    calData.tds_k        = DEFAULT_TDS_K_FACTOR;
    calData.saved_in_nvs = false;
}

void printCalibrationSummary() {
    Serial.println("\n--- NVS CALIBRATION (namespace: aquaguard) ---");
    Serial.printf("  Status : %s\n", calData.saved_in_nvs ? "SAVED" : "DEFAULT");
    Serial.printf("  v_686  : %.3f V\n", calData.ph_v686);
    Serial.printf("  v_401  : %.3f V\n", calData.ph_v401);
    Serial.printf("  v_918  : %.3f V\n", calData.ph_v918);
    Serial.printf("  k_tds  : %.4f\n",   calData.tds_k);
    Serial.println("----------------------------------------------");
}

// ==============================================================================
// SENSOR MATH: TRIMMED-MEAN ADC, ATC 3-POINT pH, 1-POINT TDS
// ==============================================================================
float readPinMilliVoltsTrimmed(uint8_t pin) {
    uint32_t samples[ADC_SAMPLE_COUNT];
    for (int i = 0; i < ADC_SAMPLE_COUNT; i++) {
        samples[i] = analogReadMilliVolts(pin);
        delayMicroseconds(600);
    }
    // Simple insertion sort (fast for 25 samples)
    for (int i = 1; i < ADC_SAMPLE_COUNT; i++) {
        uint32_t key = samples[i];
        int j = i - 1;
        while (j >= 0 && samples[j] > key) {
            samples[j + 1] = samples[j];
            j--;
        }
        samples[j + 1] = key;
    }
    // Average the middle ~50% (trimmed mean)
    int trim = ADC_SAMPLE_COUNT / 4;
    uint32_t sum = 0;
    int count = 0;
    for (int i = trim; i < ADC_SAMPLE_COUNT - trim; i++) {
        sum += samples[i];
        count++;
    }
    return (count > 0) ? ((float)sum / (float)count) : 0.0f;
}

// Automatic Temperature Compensation for 6.86 / 4.01 / 9.18 buffers
float getBufferPhAtTemp(float ref25, float tempC) {
    float t = isnan(tempC) ? 25.0f : constrain(tempC, 15.0f, 40.0f);
    float dt = t - 25.0f;
    if (fabsf(ref25 - 6.86f) < 0.05f) {
        return 6.86f - (0.0025f * dt); // ~6.85 at 28-30°C
    } else if (fabsf(ref25 - 9.18f) < 0.05f) {
        return 9.18f - (0.0090f * dt); // ~9.14 at 28-30°C
    }
    return 4.01f; // ~4.01 across 25-30°C
}

float computePhPiecewise(float v_ph, float tempC) {
    float ph686 = getBufferPhAtTemp(6.86f, tempC);
    float ph401 = getBufferPhAtTemp(4.01f, tempC);
    float ph918 = getBufferPhAtTemp(9.18f, tempC);

    float v686 = calData.ph_v686;
    float v401 = calData.ph_v401;
    float v918 = calData.ph_v918;

    bool acidIsHigher = (v401 >= v686);
    bool onAcidSide = acidIsHigher ? (v_ph >= v686) : (v_ph <= v686);

    float ph = ph686;
    if (onAcidSide) {
        float denom = v401 - v686;
        if (fabsf(denom) > 0.02f) {
            ph = ph686 + ((v_ph - v686) / denom) * (ph401 - ph686);
        }
    } else {
        float denom = v918 - v686;
        if (fabsf(denom) > 0.02f) {
            ph = ph686 + ((v_ph - v686) / denom) * (ph918 - ph686);
        }
    }
    return constrain(ph, 0.0f, 14.0f);
}

float computeTdsPpmRaw(float v_tds, float tempC, float kFactor) {
    float t = isnan(tempC) ? 25.0f : tempC;
    float c_comp = 1.0f + TDS_TEMP_COEFFICIENT * (t - 25.0f);
    if (c_comp < 0.1f) c_comp = 0.1f;
    float v_comp = v_tds / c_comp;
    float tds = kFactor * 0.5f * (133.42f * powf(v_comp, 3) - 255.86f * powf(v_comp, 2) + 857.39f * v_comp);
    return (tds > 0.0f) ? tds : 0.0f;
}

// Strict sequential read to eliminate water ground-loop drift between pH and TDS
SensorReading acquireSensorsSequential() {
    SensorReading r = { 0 };

    // 1. Ensure TDS power is OFF and let water potential settle
    digitalWrite(PIN_TDS_PWR, LOW);
    delay(TDS_OFF_SETTLE_MS);

    // 2. Sample DS18B20 Temperature
    tempSensors.requestTemperatures();
    float t = tempSensors.getTempCByIndex(0);
    if (t == DEVICE_DISCONNECTED_C || t == 85.0f || t < -10.0f || t > 60.0f) {
        r.temp_valid = false;
        r.temp_c = t;
    } else {
        r.temp_valid = true;
        r.temp_c = t;
    }

    // 3. Sample pH (1:2 voltage divider -> multiply by 2.0)
    r.ph_pin_mv  = readPinMilliVoltsTrimmed(PIN_PH_ADC);
    r.ph_voltage = 2.0f * (r.ph_pin_mv / 1000.0f);
    r.ph_valid   = (r.ph_pin_mv > 20.0f && r.ph_pin_mv < 3250.0f);
    r.ph         = computePhPiecewise(r.ph_voltage, r.temp_valid ? r.temp_c : 25.0f);

    // 4. Power ON MD0838 TDS board and wait to stabilize
    digitalWrite(PIN_TDS_PWR, HIGH);
    delay(TDS_ON_STABILIZE_MS);

    // 5. Sample TDS directly (0-2.3V)
    r.tds_pin_mv  = readPinMilliVoltsTrimmed(PIN_TDS_ADC);
    r.tds_voltage = r.tds_pin_mv / 1000.0f;
    r.tds_valid   = (r.tds_pin_mv < 3250.0f);
    r.tds_ppm     = computeTdsPpmRaw(r.tds_voltage, r.temp_valid ? r.temp_c : 25.0f, calData.tds_k);

    // 6. Immediately power OFF TDS board
    digitalWrite(PIN_TDS_PWR, LOW);

    if (simulated_fault) {
        r.ph_valid = false;
    }
    return r;
}

// ==============================================================================
// TINYML GATEKEEPER INFERENCE (INT8, 3 DELTA FEATURES)
// ==============================================================================
GatekeeperOutput runTinyMLGatekeeper(float dTemp, float dPh, float dTds, float currentTemp, bool tempValid) {
    GatekeeperOutput out = {
        false, false, false, false, "OPTIMAL", 1.0f, 0, 0, 1.0f, 0.0f, 0.0f, 0.0f
    };

#if ENABLE_TINYML
    float features[3] = { dTemp, dPh, dTds };
    signal_t signal;
    numpy::signal_from_buffer(features, 3, &signal);

    ei_impulse_result_t ei_result = { 0 };
    EI_IMPULSE_ERROR res = run_classifier(&signal, &ei_result, false);

    if (res == EI_IMPULSE_OK) {
        out.dsp_ms   = ei_result.timing.dsp;
        out.infer_ms = ei_result.timing.classification;
        for (size_t i = 0; i < EI_CLASSIFIER_LABEL_COUNT; i++) {
            const char* label = ei_result.classification[i].label;
            float val = ei_result.classification[i].value;
            if (strcmp(label, "normal") == 0) {
                out.normal_conf = val;
            } else if (strcmp(label, "temp_fault") == 0) {
                out.temp_conf = val;
                if (val >= 0.50f) { out.temp_fault = true; out.classification = "temp_fault"; out.confidence = val; }
            } else if (strcmp(label, "ph_fault") == 0) {
                out.ph_conf = val;
                if (val >= 0.50f) { out.ph_fault = true; out.classification = "ph_fault"; out.confidence = val; }
            } else if (strcmp(label, "tds_fault") == 0) {
                out.tds_conf = val;
                if (val >= 0.50f) { out.tds_fault = true; out.classification = "tds_fault"; out.confidence = val; }
            }
        }
    }
#endif

    if (tempValid && (currentTemp >= THERMAL_RUNAWAY_MAX_TEMP || (!heater_active && dTemp >= THERMAL_RUNAWAY_SLOPE))) {
        out.thermal_runaway = true;
        out.classification = "THERMAL_RUNAWAY";
    }
    return out;
}

// ==============================================================================
// OLED DISPLAY (DM0056 128x64 @ 0x3C)
// ==============================================================================
void initDisplay() {
#if USE_OLED_DISPLAY
    Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL);
    Wire.setClock(100000); // Reliable 100 kHz for breadboard jumper wires
    delay(80);
#if USE_SH1106_OLED
    bool ok = display.begin(OLED_I2C_ADDR, true);
#else
    bool ok = display.begin(SSD1306_SWITCHCAPVCC, OLED_I2C_ADDR, true, false);
    if (ok) {
        display.ssd1306_command(SSD1306_SETSTARTLINE | 0x00);
        display.ssd1306_command(SSD1306_MEMORYMODE);
        display.ssd1306_command(0x00);
        display.ssd1306_command(SSD1306_DISPLAYALLON_RESUME);
        display.ssd1306_command(SSD1306_NORMALDISPLAY);
        display.ssd1306_command(SSD1306_DISPLAYON);
    }
#endif
    if (ok) {
        display_active = true;
        display.clearDisplay();
        display.display();
        delay(30);
        display.clearDisplay();
        display.setTextColor(OLED_WHITE);
        display.setTextSize(1);
        display.setCursor(22, 10);
        display.println("AQUAGUARD AI");
        display.setCursor(16, 26);
        display.println("ESP32 MD0935 Hub");
        display.setCursor(14, 42);
#if DRY_RUN_TEST_MODE
        display.println("DRY-RUN BENCH MODE");
#else
        display.println("Initializing...");
#endif
        display.display();
        Serial.printf("[OLED] DM0056 %s 128x64 active at 0x%02X (100 kHz, SDA=21, SCL=22).\n",
                      USE_SH1106_OLED ? "SH1106" : "SSD1306", OLED_I2C_ADDR);
        delay(800);
    } else {
        display_active = false;
        Serial.println("[OLED] WARN: Not detected at 0x3C. Continuing on Serial Monitor.");
    }
#endif
}

const char* calStepName(CalTarget step) {
    switch (step) {
        case CAL_PH_686:        return "pH 6.86 Neutral";
        case CAL_PH_401:        return "pH 4.01 Acidic";
        case CAL_PH_918:        return "pH 9.18 Alkaline";
        case CAL_TDS_REF:       return "TDS 342 ppm Ref";
        case CAL_FACTORY_RESET: return "Factory Reset";
        default:                return "Unknown";
    }
}

void drawOledHeader(const char* leftTitle) {
    display.fillRect(0, 0, SCREEN_WIDTH, 11, OLED_WHITE);
    display.setTextColor(OLED_BLACK, OLED_WHITE);
    display.setTextSize(1);
    display.setCursor(2, 2);
    display.print(leftTitle);

    display.setCursor(78, 2);
    display.printf("H:%c P:%c", heater_active ? '1' : '0', pump_active ? '1' : '0');
    display.setTextColor(OLED_WHITE);
}

void renderOLED() {
#if USE_OLED_DISPLAY
    if (!display_active) return;

    display.clearDisplay();
    display.setTextSize(1);

    if (currentMode == MODE_FAULT) {
        drawOledHeader("SENSOR FAULT!");
        display.setCursor(0, 16);
        if (simulated_fault)       display.println("Fault: Simulated");
        else if (!lastRaw.temp_valid) display.println("DS18B20 Err/Unplug");
        else if (!lastRaw.ph_valid)   display.println("pH Probe Out/Dry");
        else                          display.println("TinyML Fault Alert");
        display.setCursor(0, 28);
        display.println("Relays: LOCKED OFF");
        display.setCursor(0, 40);
        display.println("Fix probe, then:");
        display.setCursor(0, 54);
        display.println("BTN1: 15s Self-Check");
    } else if (currentMode == MODE_SELF_CHECK) {
        int elapsed = (int)((millis() - self_check_start_ms) / 1000UL);
        int left = max(0, FAULT_SELF_CHECK_SEC - elapsed);
        drawOledHeader("SELF-CHECK");
        display.setCursor(0, 18);
        display.printf("Verifying... %2ds left\n", left);
        display.setCursor(0, 30);
        if (lastRaw.temp_valid) display.printf("T:%4.1fC  pH:%4.2f\n", lastRaw.temp_c, lastRaw.ph);
        else                    display.printf("T:ERR    pH:%4.2f\n", lastRaw.ph);
        display.setCursor(0, 42);
        display.printf("TDS:%4.0f ppm\n", lastRaw.tds_ppm);
        display.setCursor(0, 54);
        display.println("RELAYS LOCKED OFF");
    } else if (currentMode == MODE_CALIBRATION) {
        drawOledHeader("CAL MODE");
        display.setCursor(0, 15);
        display.println(calStepName(calStep));
        display.setCursor(0, 28);
        if (calStep == CAL_TDS_REF) {
            display.printf("V_TDS: %.3f V\n", lastRaw.tds_voltage);
            display.printf("TDS  : %.0f ppm\n", lastRaw.tds_ppm);
        } else if (calStep == CAL_FACTORY_RESET) {
            display.println("Press BTN1 to wipe");
            display.println("saved NVS cal data.");
        } else {
            display.printf("V_pH : %.3f V\n", lastRaw.ph_voltage);
            display.printf("Temp : %.1f C\n", lastRaw.temp_valid ? lastRaw.temp_c : 25.0f);
        }
        display.setCursor(0, 54);
        display.println("1:Save 2:Next 3:Exit");
    } else if (currentMode == MODE_MAINTENANCE) {
        drawOledHeader("MAINTENANCE");
        display.setCursor(0, 18);
        display.println("Water Change Safe");
        display.setCursor(0, 30);
        display.println("Heater: OFF (HIGH)");
        display.setCursor(0, 42);
        display.println("Pump  : OFF (HIGH)");
        display.setCursor(0, 54);
        display.println("Hold BTN2 3s: Resume");
    } else if (currentMode == MODE_ESTOP) {
        drawOledHeader("E-STOP!!");
        display.setCursor(0, 18);
        display.println("ALL RELAYS FORCED");
        display.setCursor(0, 30);
        display.println("OFF IMMEDIATELY!");
        display.setCursor(0, 54);
        display.println("BTN1: Clear & Resume");
    } else if (currentMode == MODE_WIFI_PROVISION) {
        drawOledHeader("WI-FI SETUP");
        display.setCursor(0, 18);
#if ENABLE_WIFI
        display.println("AP: AquaGuard-Setup");
        display.setCursor(0, 30);
        display.println("Open: 192.168.4.1");
#else
        display.println("Wi-Fi disabled in");
        display.setCursor(0, 30);
        display.println("config.h (bench mode)");
#endif
        display.setCursor(0, 54);
        display.println("BTN3: Exit");
    } else {
        // MODE_NORMAL — 3 pages
        if (oledPage == 0) {
            drawOledHeader(DRY_RUN_TEST_MODE ? "DRY-RUN" : "LIVE");
            display.setCursor(0, 15);
            display.printf("pH  : %5.2f  (%4.2fV)\n", lastRaw.ph, lastRaw.ph_voltage);
            display.setCursor(0, 26);
            if (lastRaw.temp_valid) display.printf("Temp: %5.1f C\n", lastRaw.temp_c);
            else                    display.println("Temp: ERR (-127/85)");
            display.setCursor(0, 37);
            display.printf("TDS : %5.0f ppm\n", lastRaw.tds_ppm);
            display.drawLine(0, 48, SCREEN_WIDTH - 1, 48, OLED_WHITE);
            display.setCursor(0, 52);
            display.printf("AI:%-7s  P1/3", lastMl.classification);
        } else if (oledPage == 1) {
            drawOledHeader("HEALTH");
            display.setCursor(0, 15);
            display.printf("Score : %3d / 100\n", health_score);
            display.setCursor(0, 26);
            display.printf("Faults: %d Active\n", active_fault_count);
            display.setCursor(0, 37);
            display.printf("TinyML: %d ms (%2.0f%%)\n", lastMl.infer_ms, lastMl.normal_conf * 100.0f);
            display.setCursor(0, 52);
            display.printf("Cal:%-7s P2/3", calData.saved_in_nvs ? "SAVED" : "DEFAULT");
        } else {
            drawOledHeader("DEVICE");
            display.setCursor(0, 16);
#if ENABLE_WIFI
            display.printf("WiFi: %s\n", WiFi.status() == WL_CONNECTED ? "OK" : "OFFLINE");
            display.setCursor(0, 28);
            display.printf("IP: %s\n", WiFi.localIP().toString().c_str());
#else
            display.println("WiFi: OFF (BENCH)");
            display.setCursor(0, 28);
            display.println("Mode: USB Dry-Run");
#endif
            display.setCursor(0, 40);
            display.printf("ID:%s\n", sysConfig.device_uid);
            display.setCursor(0, 52);
            display.println("BTN2:Next     P3/3");
        }
    }

    display.display();
#endif
}

// ==============================================================================
// MODE TRANSITIONS & CALIBRATION SAVE
// ==============================================================================
void enterMode(SystemMode nextMode, const char* reason) {
    currentMode = nextMode;
    if (nextMode != MODE_NORMAL) {
        forceAllRelaysOff();
    }
    first_reading = true; // Re-anchor deltas whenever returning to NORMAL
    Serial.printf("[MODE] -> %s (%s)\n",
                  nextMode == MODE_NORMAL ? "NORMAL" :
                  nextMode == MODE_FAULT ? "FAULT" :
                  nextMode == MODE_SELF_CHECK ? "SELF_CHECK" :
                  nextMode == MODE_CALIBRATION ? "CALIBRATION" :
                  nextMode == MODE_MAINTENANCE ? "MAINTENANCE" :
                  nextMode == MODE_ESTOP ? "E-STOP" : "WIFI_PROVISION",
                  reason);
    renderOLED();
}

void saveCurrentCalibrationStep() {
    SensorReading s = acquireSensorsSequential();
    lastRaw = s;
    switch (calStep) {
        case CAL_PH_686:
            calData.ph_v686 = s.ph_voltage;
            saveCalibrationToNVS();
            Serial.printf("[CAL] Saved pH 6.86 = %.3f V\n", calData.ph_v686);
            break;
        case CAL_PH_401:
            calData.ph_v401 = s.ph_voltage;
            saveCalibrationToNVS();
            Serial.printf("[CAL] Saved pH 4.01 = %.3f V\n", calData.ph_v401);
            break;
        case CAL_PH_918:
            calData.ph_v918 = s.ph_voltage;
            saveCalibrationToNVS();
            Serial.printf("[CAL] Saved pH 9.18 = %.3f V\n", calData.ph_v918);
            break;
        case CAL_TDS_REF: {
            float rawPpm = computeTdsPpmRaw(s.tds_voltage, s.temp_valid ? s.temp_c : 25.0f, 1.0f);
            if (rawPpm > 10.0f) {
                calData.tds_k = DEFAULT_TDS_REF_PPM / rawPpm;
                saveCalibrationToNVS();
                Serial.printf("[CAL] Saved TDS k_factor = %.4f (ref %.0f ppm)\n", calData.tds_k, DEFAULT_TDS_REF_PPM);
            } else {
                Serial.println("[CAL] ERROR: TDS reading too low to calibrate! Dip probe in reference solution.");
            }
            break;
        }
        case CAL_FACTORY_RESET:
            resetCalibrationInNVS();
            Serial.println("[CAL] Factory reset done — NVS calibration wiped.");
            break;
        default:
            break;
    }
    calStep = (CalTarget)((calStep + 1) % CAL_COUNT);
    renderOLED();
}

// ==============================================================================
// NON-BLOCKING 3-BUTTON HANDLER
// ==============================================================================
void onBtnOkShort() {
    Serial.println("[BTN 1 / D33] Short Click");
    if (currentMode == MODE_FAULT) {
        self_check_start_ms = millis();
        self_check_last_sec = -1;
        simulated_fault = false;
        enterMode(MODE_SELF_CHECK, "BTN1 started 15s live sensor self-check");
    } else if (currentMode == MODE_CALIBRATION) {
        saveCurrentCalibrationStep();
    } else if (currentMode == MODE_ESTOP) {
        heater_lockout = false;
        pump_lockout = false;
        thermal_runaway_active = false;
        enterMode(MODE_NORMAL, "E-Stop cleared by BTN1");
    }
}

void onBtnOkHold3s() {
    Serial.println("[BTN 1 / D33] Hold 3s -> Calibration Mode");
    calStep = CAL_PH_686;
    enterMode(MODE_CALIBRATION, "Entered calibration (relays locked OFF)");
}

void onBtnModeShort() {
    Serial.println("[BTN 2 / D32] Short Click");
    if (currentMode == MODE_CALIBRATION) {
        calStep = (CalTarget)((calStep + 1) % CAL_COUNT);
        Serial.printf("[CAL] Target -> %s\n", calStepName(calStep));
        renderOLED();
    } else if (currentMode == MODE_NORMAL) {
        oledPage = (oledPage + 1) % 3;
        Serial.printf("[OLED] Page -> %d/3\n", oledPage + 1);
        renderOLED();
    }
}

void onBtnModeHold3s() {
    if (currentMode == MODE_MAINTENANCE) {
        Serial.println("[BTN 2 / D32] Hold 3s -> Exit Maintenance");
        enterMode(MODE_NORMAL, "Resumed from maintenance");
    } else if (currentMode == MODE_NORMAL || currentMode == MODE_FAULT) {
        Serial.println("[BTN 2 / D32] Hold 3s -> Maintenance Mode");
        enterMode(MODE_MAINTENANCE, "Water-change safe mode");
    }
}

void onBtnModeHold8s() {
    Serial.println("[BTN 2 / D32] Hold 8s -> Wi-Fi Reset");
#if ENABLE_WIFI
    prefs.begin("aquaguard", false);
    prefs.remove("wifi_ssid");
    prefs.remove("wifi_pass");
    prefs.end();
    Serial.println("[WIFI] Credentials wiped. Restarting into AP setup...");
    delay(400);
    ESP.restart();
#else
    enterMode(MODE_WIFI_PROVISION, "Wi-Fi is disabled in config.h for bench testing");
#endif
}

void onBtnStopShort() {
    Serial.println("[BTN 3 / D19] Short Click");
    if (currentMode == MODE_CALIBRATION || currentMode == MODE_WIFI_PROVISION) {
        enterMode(MODE_NORMAL, "Exited safely via BTN3");
    } else if (currentMode == MODE_NORMAL) {
        triggerPumpPulse(DOSE_PULSE_DURATION_MS, "Manual 0.4s prime pulse (BTN3)");
    }
}

void onBtnStopHold2s() {
    Serial.println("[BTN 3 / D19] Hold 2s -> EMERGENCY STOP!");
    enterMode(MODE_ESTOP, "Emergency Stop triggered");
}

void pollButton(ButtonTracker& b,
                void (*onShort)(),
                void (*onHold1)(), unsigned long hold1Ms,
                void (*onHold2)(), unsigned long hold2Ms) {
    bool rawPressed = (digitalRead(b.pin) == LOW);
    unsigned long now = millis();

    if (rawPressed != b.last_raw_pressed) {
        b.last_debounce_ms = now;
        b.last_raw_pressed = rawPressed;
    }

    if ((now - b.last_debounce_ms) >= BTN_DEBOUNCE_MS) {
        if (rawPressed != b.stable_pressed) {
            b.stable_pressed = rawPressed;
            if (b.stable_pressed) {
                b.press_start_ms = now;
                b.hold1_fired = false;
                b.hold2_fired = false;
            } else {
                // Released: trigger short click only if no long-hold fired
                if (!b.hold1_fired && !b.hold2_fired && onShort) {
                    onShort();
                }
            }
        } else if (b.stable_pressed) {
            unsigned long held = now - b.press_start_ms;
            if (onHold2 && hold2Ms > 0 && !b.hold2_fired && held >= hold2Ms) {
                b.hold2_fired = true;
                onHold2();
            } else if (onHold1 && hold1Ms > 0 && !b.hold1_fired && held >= hold1Ms) {
                b.hold1_fired = true;
                onHold1();
            }
        }
    }
}

void pollAllButtons() {
    pollButton(btnOk,   onBtnOkShort,   onBtnOkHold3s,   BTN_OK_CAL_HOLD_MS,     nullptr,         0);
    pollButton(btnMode, onBtnModeShort, onBtnModeHold3s, BTN_MODE_MAINT_HOLD_MS, onBtnModeHold8s, BTN_MODE_WIFI_HOLD_MS);
    pollButton(btnStop, onBtnStopShort, onBtnStopHold2s, BTN_STOP_ESTOP_HOLD_MS, nullptr,         0);
}

// ==============================================================================
// DRY-RUN SERIAL BENCH TEST MENU (115200 BAUD)
// ==============================================================================
void printBenchMenu() {
    Serial.println("\n================ AQUAGUARD BENCH MENU (115200) ================");
    Serial.println("  s : Read sensors NOW (DS18B20, pH mV/V/pH, TDS mV/V/ppm)");
    Serial.println("  t : Run TinyML Gatekeeper inference test (current deltas)");
    Serial.println("  h : Toggle Heater Relay + Red LED 1 (GPIO 26, Active-LOW)");
    Serial.println("  p : Pulse Pump Relay + Red LED 2 (GPIO 27, 400 ms)");
    Serial.println("  o : Force ALL relays OFF (GPIO 26 & 27 HIGH)");
    Serial.println("  f : Simulate Sensor Fault (test lockout + BTN1 15s check)");
    Serial.println("  c : Clear Fault / E-Stop -> Normal Mode");
    Serial.println("  n : Cycle OLED page (1/3 -> 2/3 -> 3/3)");
    Serial.println("  k : Show NVS calibration values");
    Serial.println("  ? : Show this menu");
    Serial.println("===============================================================");
}

void printSensorReport(const SensorReading& s) {
    Serial.printf("[SENSORS] T=%s", s.temp_valid ? "" : "ERR/");
    if (s.temp_valid) Serial.printf("%.2f°C", s.temp_c);
    else              Serial.printf("%.1f°C (FAULT)", s.temp_c);
    Serial.printf(" | pH=%.2f (pin %.0fmV, probe %.3fV) | TDS=%.0f ppm (pin %.0fmV, %.3fV)\n",
                  s.ph, s.ph_pin_mv, s.ph_voltage,
                  s.tds_ppm, s.tds_pin_mv, s.tds_voltage);
}

void printTinyMLReport(const GatekeeperOutput& ml, float dT, float dPh, float dTds) {
    Serial.printf("[TINYML] dT=%+.3f dPh=%+.3f dTDS=%+.1f -> %s | normal=%.2f tempF=%.2f phF=%.2f tdsF=%.2f | %d ms\n",
                  dT, dPh, dTds, ml.classification,
                  ml.normal_conf, ml.temp_conf, ml.ph_conf, ml.tds_conf,
                  ml.infer_ms);
}

void handleSerialCommands() {
    while (Serial.available()) {
        char cmd = (char)Serial.read();
        if (cmd == '\r' || cmd == '\n' || cmd == ' ') continue;

        if (cmd == 's' || cmd == 'S') {
            lastRaw = acquireSensorsSequential();
            printSensorReport(lastRaw);
            renderOLED();
        } else if (cmd == 't' || cmd == 'T') {
            GatekeeperOutput testMl = runTinyMLGatekeeper(last_delta_temp, last_delta_ph, last_delta_tds,
                                                          lastRaw.temp_c, lastRaw.temp_valid);
            printTinyMLReport(testMl, last_delta_temp, last_delta_ph, last_delta_tds);
        } else if (cmd == 'h' || cmd == 'H') {
            bool nextState = !heater_active;
            if (currentMode != MODE_NORMAL) {
                Serial.println("[HEATER] Cannot toggle outside NORMAL mode.");
            } else {
                setHeaterRelay(nextState);
                Serial.printf("[HEATER] D26 -> %s (Red LED 1 %s)\n",
                              heater_active ? "LOW (ON)" : "HIGH (OFF)",
                              heater_active ? "ON" : "OFF");
                renderOLED();
            }
        } else if (cmd == 'p' || cmd == 'P') {
            triggerPumpPulse(DOSE_PULSE_DURATION_MS, "Manual Serial pump test");
            renderOLED();
        } else if (cmd == 'o' || cmd == 'O') {
            forceAllRelaysOff();
            Serial.println("[RELAYS] ALL FORCED OFF (D26=HIGH, D27=HIGH).");
            renderOLED();
        } else if (cmd == 'f' || cmd == 'F') {
            simulated_fault = true;
            active_fault_count = 1;
            health_score = 40;
            enterMode(MODE_FAULT, "Simulated sensor fault from Serial");
        } else if (cmd == 'c' || cmd == 'C') {
            simulated_fault = false;
            heater_lockout = false;
            pump_lockout = false;
            thermal_runaway_active = false;
            active_fault_count = 0;
            health_score = 100;
            enterMode(MODE_NORMAL, "Cleared from Serial");
        } else if (cmd == 'n' || cmd == 'N') {
            oledPage = (oledPage + 1) % 3;
            Serial.printf("[OLED] Page -> %d/3\n", oledPage + 1);
            renderOLED();
        } else if (cmd == 'k' || cmd == 'K') {
            printCalibrationSummary();
        } else if (cmd == '?') {
            printBenchMenu();
        }
    }
}

// ==============================================================================
// CLOSED-LOOP CONTROL (ACTIVE ONLY WHEN DRY_RUN_TEST_MODE == false)
// ==============================================================================
void runClosedLoopActuators(float cleanTemp, float cleanPh, const GatekeeperOutput& ml) {
#if DRY_RUN_TEST_MODE
    // Never auto-switch relays during USB bench testing
    (void)cleanTemp;
    (void)cleanPh;
    (void)ml;
    return;
#else
    if (ml.thermal_runaway) {
        heater_lockout = true;
        thermal_runaway_active = true;
        setHeaterRelay(false);
        enterMode(MODE_FAULT, "Thermal runaway emergency cutoff");
        return;
    }

    if (ml.temp_fault || !lastRaw.temp_valid) {
        heater_lockout = true;
        setHeaterRelay(false);
    } else {
        heater_lockout = false;
        unsigned long now = millis();
        if ((now - last_heater_switch_ms) >= HEATER_MIN_SWITCH_MS) {
            if (!heater_active && cleanTemp < (sysConfig.target_temp_c - TEMP_HYSTERESIS_C)) {
                setHeaterRelay(true);
            } else if (heater_active && cleanTemp > (sysConfig.target_temp_c + TEMP_HYSTERESIS_C)) {
                setHeaterRelay(false);
            }
        }
    }

    if (ml.ph_fault || !lastRaw.ph_valid) {
        pump_lockout = true;
        setPumpRelay(false);
    } else {
        pump_lockout = false;
        unsigned long now = millis();
        if (!pump_active && cleanPh > (sysConfig.target_ph + PH_DOSE_THRESHOLD) &&
            (now - last_dose_ms) >= MIN_DOSE_INTERVAL_MS) {
            triggerPumpPulse(DOSE_PULSE_DURATION_MS, "Auto pH buffer micro-dose");
            last_dose_ms = now;
        }
    }
#endif
}

// ==============================================================================
// SETUP
// ==============================================================================
void setup() {
    // 1. MANDATORY GLITCH-FREE ACTIVE-LOW BOOT ORDER (HIGH BEFORE OUTPUT)
    digitalWrite(PIN_RELAY_HEATER, RELAY_OFF);
    digitalWrite(PIN_RELAY_PUMP,   RELAY_OFF);
    pinMode(PIN_RELAY_HEATER, OUTPUT);
    pinMode(PIN_RELAY_PUMP,   OUTPUT);

    // Ensure TDS sensor power starts OFF
    digitalWrite(PIN_TDS_PWR, LOW);
    pinMode(PIN_TDS_PWR, OUTPUT);

    Serial.begin(115200);
    delay(400);

    // 2. Buttons (diagonal wiring to GND, internal pull-ups)
    pinMode(PIN_BTN_OK,   INPUT_PULLUP);
    pinMode(PIN_BTN_MODE, INPUT_PULLUP);
    pinMode(PIN_BTN_STOP, INPUT_PULLUP);

    // 3. ADC1 factory-calibrated attenuation for GPIO 34 (pH) & GPIO 35 (TDS)
    analogSetPinAttenuation(PIN_PH_ADC,  ADC_11db);
    analogSetPinAttenuation(PIN_TDS_ADC, ADC_11db);

    // 4. Start DS18B20 1-Wire bus
    tempSensors.begin();

    // 5. Generate unique hardware UID from chip eFuse MAC (no Wi-Fi required)
    uint64_t chipMac = ESP.getEfuseMac();
    snprintf(sysConfig.device_uid, sizeof(sysConfig.device_uid),
             "AG-ESP32-%02X%02X%02X",
             (uint8_t)(chipMac >> 24), (uint8_t)(chipMac >> 32), (uint8_t)(chipMac >> 40));

    // 6. Load NVS calibration & targets
    loadFromNVS();

    // 7. Init OLED display
    initDisplay();

    // 8. Print startup banner
    Serial.println("\n==============================================================");
    Serial.println("  AquaGuard AI — ESP32 MD0935 Dual-Breadboard Firmware");
    Serial.printf ("  Device UID : %s\n", sysConfig.device_uid);
    Serial.printf ("  Dry-Run    : %s\n", DRY_RUN_TEST_MODE ? "ON (USB-only safe bench mode)" : "OFF (Live Tank)");
    Serial.printf ("  Wi-Fi      : %s\n", ENABLE_WIFI ? "ENABLED" : "DISABLED (Phase 1 offline test)");
    Serial.printf ("  TinyML     : %s\n", ENABLE_TINYML ? "ENABLED (INT8 3-delta Gatekeeper)" : "DISABLED");
    Serial.println("  Pins       : H=D26 P=D27 DS18B20=D4 TDS_PWR=D25");
    Serial.println("               pH=D34 TDS=D35 OLED=D21/D22");
    Serial.println("               BTN1=D33 BTN2=D32 BTN3=D19");
    Serial.println("==============================================================");
    printCalibrationSummary();
    printBenchMenu();

    renderOLED();
}

// ==============================================================================
// MAIN LOOP (NON-BLOCKING)
// ==============================================================================
void loop() {
    pollAllButtons();
    handleSerialCommands();
    updatePumpPulseTimer();

    unsigned long now = millis();

    // Handle 15-second live sensor self-check countdown
    if (currentMode == MODE_SELF_CHECK) {
        int elapsed = (int)((now - self_check_start_ms) / 1000UL);
        if (elapsed != self_check_last_sec) {
            self_check_last_sec = elapsed;
            lastRaw = acquireSensorsSequential();
            printSensorReport(lastRaw);
            renderOLED();
        }
        if (elapsed >= FAULT_SELF_CHECK_SEC) {
            if (lastRaw.temp_valid) {
                active_fault_count = 0;
                health_score = 100;
                Serial.println("[SELF-CHECK] PASSED! Resuming NORMAL mode.");
                enterMode(MODE_NORMAL, "15s self-check passed");
            } else {
                Serial.println("[SELF-CHECK] FAILED (DS18B20 invalid). Returning to FAULT mode.");
                enterMode(MODE_FAULT, "Self-check failed");
            }
        }
        return;
    }

    // 1 Hz measurement + TinyML cycle
    if ((now - last_cycle_ms) >= SENSOR_CYCLE_INTERVAL_MS) {
        last_cycle_ms = now;

        lastRaw = acquireSensorsSequential();

        if (currentMode == MODE_NORMAL) {
            if (!lastRaw.temp_valid && !DRY_RUN_TEST_MODE) {
                heater_lockout = true;
                active_fault_count = 1;
                health_score = 35;
                enterMode(MODE_FAULT, "DS18B20 disconnected/invalid reading");
                return;
            }

            if (first_reading) {
                if (!lastRaw.temp_valid) {
                    Serial.println("[BOOT] Waiting for valid DS18B20 reading before anchoring baseline...");
                    printSensorReport(lastRaw);
                    renderOLED();
                    return;
                }
                prev_temp = lastRaw.temp_c;
                prev_ph   = lastRaw.ph;
                prev_tds  = lastRaw.tds_ppm;
                last_delta_temp = 0.0f;
                last_delta_ph   = 0.0f;
                last_delta_tds  = 0.0f;
                first_reading = false;
                Serial.printf("[BOOT] Baseline anchored at T=%.2f°C, pH=%.2f, TDS=%.0f ppm. 1 Hz TinyML started.\n",
                              prev_temp, prev_ph, prev_tds);
                printSensorReport(lastRaw);
                renderOLED();
                return;
            }

            float curTemp = lastRaw.temp_valid ? lastRaw.temp_c : prev_temp;
            last_delta_temp = curTemp - prev_temp;
            last_delta_ph   = lastRaw.ph - prev_ph;
            last_delta_tds  = lastRaw.tds_ppm - prev_tds;

            lastMl = runTinyMLGatekeeper(last_delta_temp, last_delta_ph, last_delta_tds,
                                         curTemp, lastRaw.temp_valid);

            float cleanTemp = lastMl.temp_fault ? prev_temp : curTemp;
            float cleanPh   = lastMl.ph_fault   ? prev_ph   : lastRaw.ph;
            if (!lastMl.temp_fault && lastRaw.temp_valid) prev_temp = curTemp;
            if (!lastMl.ph_fault)  prev_ph  = lastRaw.ph;
            if (!lastMl.tds_fault) prev_tds = lastRaw.tds_ppm;

            active_fault_count = (lastMl.temp_fault ? 1 : 0) + (lastMl.ph_fault ? 1 : 0) + (lastMl.tds_fault ? 1 : 0);
            if (!lastRaw.temp_valid) active_fault_count++;
            health_score = max(0, min(100, (int)roundf(lastMl.normal_conf * 100.0f)));

            runClosedLoopActuators(cleanTemp, cleanPh, lastMl);

            printSensorReport(lastRaw);
            printTinyMLReport(lastMl, last_delta_temp, last_delta_ph, last_delta_tds);
        }

        renderOLED();
    }
}
