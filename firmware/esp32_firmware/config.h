/**
 * AquaGuard AI — Hardware & Firmware Configuration (ESP32 MD0935)
 *
 * Bench-verified against:
 *   - tinyML/aquaguard_ai_hardware_specification.md
 *   - tinyML/aquaguard_ai_complete_dual_breadboard_wiring_led_relay_fix_calibration_guide_esp32_md0935.html
 *
 * Board Target: NodeMCU ESP32 30-Pin USB-C (MD0935 / ESP-WROOM-32 / CP2102)
 */
#ifndef AQUAGUARD_CONFIG_H
#define AQUAGUARD_CONFIG_H

#include <Arduino.h>

// ==============================================================================
// 1. SAFE BRING-UP & MODE FLAGS
// ==============================================================================
// Step 1 (Bench Test): Keep DRY_RUN_TEST_MODE true and ENABLE_WIFI false while
// testing wiring, OLED, 3 buttons, sensors, Red LEDs, relays, and TinyML over USB.
// Step 2 (Live Tank):  Set DRY_RUN_TEST_MODE false once bench checks pass.
// Step 3 (Cloud Sync): Set ENABLE_WIFI true to enable SoftAP provisioning & VPS sync.
#define DRY_RUN_TEST_MODE         true
#define ENABLE_WIFI               false
#define ENABLE_TINYML             true
#define USE_PHYSICAL_SENSORS      true
#define USE_OLED_DISPLAY          true

// ==============================================================================
// 2. EXACT ESP32 MD0935 GPIO PINOUT
// ==============================================================================
// --- Relays (Active-LOW PNP via Inline Red LEDs: Short Leg (-) -> ESP32) ---
#define PIN_RELAY_HEATER          26    // D26 -> Red LED 1 (-) -> Relay 1 IN (Heater)
#define PIN_RELAY_PUMP            27    // D27 -> Red LED 2 (-) -> Relay 2 IN (Pump)
#define RELAY_ON                  LOW   // 0.0V sinks current -> Relay ON, Red LED ON
#define RELAY_OFF                 HIGH  // 3.3V -> 5.1V across LED -> 0mA -> Relay OFF

// --- Sensors (ADC1 ONLY so Wi-Fi never conflicts later) ---
#define PIN_DS18B20               4     // D4  -> DS18B20 DATA (10kΩ RP0047 pull-up to 3.3V)
#define PIN_TDS_PWR               25    // D25 -> MD0838 TDS Power (+) (HIGH = ON, LOW = OFF)
#define PIN_PH_ADC                34    // D34 -> MD0415 pH 1:2 divider midpoint (ADC1_CH6)
#define PIN_TDS_ADC               35    // D35 -> MD0838 TDS analog out 0-2.3V (ADC1_CH7)

// --- I2C OLED (DM0056 128x64 @ 0x3C, 3.3V) ---
// Set USE_SH1106_OLED true if your module uses an SH1106 controller (page-addressed,
// fixes top-line wrap + static snow); false for classic SSD1306.
#define USE_SH1106_OLED           true
#define PIN_OLED_SDA              21    // D21 -> OLED SDA
#define PIN_OLED_SCL              22    // D22 -> OLED SCL
#define OLED_I2C_ADDR             0x3C
#define SCREEN_WIDTH              128
#define SCREEN_HEIGHT             64
#define OLED_RESET                -1

// --- Tactile Pushbuttons (BU0007, diagonal wiring to GND, INPUT_PULLUP) ---
#define PIN_BTN_OK                33    // BTN 1 (D33): OK / Clear Fault / Cal Mode (hold 3s)
#define PIN_BTN_MODE              32    // BTN 2 (D32): Next Page / Maint (3s) / Wi-Fi Reset (8s)
#define PIN_BTN_STOP              19    // BTN 3 (D19): Pump Prime / Exit / E-Stop (hold 2s)

// ==============================================================================
// 3. DEFAULT WATER TARGETS & SAFETY INTERLOCKS
// ==============================================================================
#define DEFAULT_TARGET_TEMP_C     28.0f
#define DEFAULT_TARGET_PH         6.80f
#define DEFAULT_TARGET_TDS_PPM    150

#define TEMP_HYSTERESIS_C         0.30f // Heater turns ON below target-0.3, OFF above target+0.3
#define PH_DOSE_THRESHOLD         0.25f // Dose buffer when pH exceeds target + 0.25
#define HEATER_MIN_SWITCH_MS      10000 // Minimum 10s between heater relay state changes
#define DOSE_PULSE_DURATION_MS    400   // Safe 0.4s pump pulse (non-blocking)
#define MIN_DOSE_INTERVAL_MS      60000 // 60s mixing cooldown between automatic doses
#define THERMAL_RUNAWAY_MAX_TEMP  31.5f // Emergency ceiling temperature cutoff (°C)
#define THERMAL_RUNAWAY_SLOPE     0.10f // °C/s rising while heater commanded OFF

// ==============================================================================
// 4. SEQUENTIAL SENSOR SAMPLING & FILTERING
// ==============================================================================
#define SENSOR_CYCLE_INTERVAL_MS  1000  // 1 Hz cycle matching TinyML training interval
#define TDS_OFF_SETTLE_MS         100   // Wait after TDS OFF before reading pH (ground-loop fix)
#define TDS_ON_STABILIZE_MS       300   // Wait after TDS ON before reading MD0838
#define ADC_SAMPLE_COUNT          25    // Median/trimmed-mean filter window
#define TDS_TEMP_COEFFICIENT      0.02f // 2% per °C deviation from 25.0°C

// Default calibration values (overridden permanently once saved to NVS "aquaguard")
#define DEFAULT_PH_V_686          2.50f // Expected MD0415 Po voltage @ pH 6.86 (before divider)
#define DEFAULT_PH_V_401          3.05f // Expected MD0415 Po voltage @ pH 4.01
#define DEFAULT_PH_V_918          2.05f // Expected MD0415 Po voltage @ pH 9.18
#define DEFAULT_TDS_K_FACTOR      1.00f // 1-point TDS calibration multiplier
#define DEFAULT_TDS_REF_PPM       342.0f // Reference solution ppm for 1-point TDS cal

// ==============================================================================
// 5. BUTTON DEBOUNCE & LONG-PRESS TIMINGS
// ==============================================================================
#define BTN_DEBOUNCE_MS           40
#define BTN_OK_CAL_HOLD_MS        3000  // BTN 1 hold -> Enter Calibration Mode
#define BTN_MODE_MAINT_HOLD_MS    3000  // BTN 2 hold -> Toggle Maintenance Mode
#define BTN_MODE_WIFI_HOLD_MS     8000  // BTN 2 hold -> Wipe Wi-Fi & open AP
#define BTN_STOP_ESTOP_HOLD_MS    2000  // BTN 3 hold -> Emergency Stop
#define FAULT_SELF_CHECK_SEC      15    // 15s live sensor self-check before resuming relays

// ==============================================================================
// 6. CLOUD / PROVISIONING DEFAULTS (Used only when ENABLE_WIFI == true)
// ==============================================================================
// No hardcoded Wi-Fi credentials. When ENABLE_WIFI is enabled, the ESP32 launches
// the SoftAP Captive Portal "AquaGuard-Setup-XXXX" at http://192.168.4.1.
#define DEFAULT_SERVER_URL        "http://YOUR_VPS_IP:8000"
#define DEFAULT_DEVICE_UID        "AG-ESP32-DEV01"
#define DEFAULT_TANK_ID           "default_tank_5"

#endif // AQUAGUARD_CONFIG_H
