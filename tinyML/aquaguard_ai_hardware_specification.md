# AquaGuard AI — Hardware & Firmware Specification (`ESP32 MD0935`)

> **Target Usage:** Reference document for firmware development (Arduino IDE / PlatformIO / Antigravity). Every GPIO assignment, voltage rule, and active-logic state below is bench-verified against the finalized dual-breadboard build.

---

## 1. Core Hardware Bill of Materials (Exact Parts)

| Subsystem | Exact Module / Part | Key Electrical / Driver Details |
| :--- | :--- | :--- |
| **MCU** | NodeMCU ESP32 30-Pin USB-C (`MD0935`) | `ESP-WROOM-32`, `CP2102` USB-UART, `$3.3\text{V}$` logic (NOT `$5\text{V}$`-tolerant) |
| **Power Supply** | `S-10-5` SMPS (`PS0001`) | Tuned to `$5.00\text{V}$` DC, `$2\text{A}$`. Powers ESP32 `VIN`, both relays, pH board, and `$5\text{V}$` pump |
| **Display** | `DM0056` 0.96" I2C OLED | `$128 \times 64$`, `SSD1306`, I2C address `0x3C`, `$3.3\text{V}$` powered (`GND \| VCC \| SCL \| SDA`) |
| **Temperature** | `MD0094` `DS18B20` Waterproof Probe | 1-Wire digital sensor on `$3.3\text{V}$` with `$10\text{ k}\Omega$` (`RP0047`) external pull-up |
| **pH Sensor** | `MD0415` (`PH-4502C`) + BNC Electrode | `$5\text{V}$` powered; analog `Po` (`$0\text{--}5\text{V}$`) stepped down via 1:2 (`$10\text{ k}\Omega$ / $10\text{ k}\Omega$`) voltage divider |
| **TDS Sensor** | `MD0838` Analog TDS Meter V1.0 | GPIO-switched `$3.3\text{V}$` power (`$3\text{--}6\text{ mA}$`); direct `$0\text{--}2.3\text{V}$` analog output |
| **User Inputs** | 3x `BU0007` Tactile Pushbuttons | Wired diagonally to `GND`; uses ESP32 internal `INPUT_PULLUP` (zero external resistors) |
| **Relays (x2)** | 2x `MD0486` 1-Ch `$5\text{V}$` Relay (`JQC3F-05VDC-C`) | **Active-LOW (PNP)** batch; each `IN` wired in series with a **Red LED** (`~1.8V` drop) |
| **Heater Load** | `$230\text{V}$` AC Aquarium Heater | Switched on Relay 1 `COM` / `NO` (**LIVE Brown wire only**; `NC` empty) |
| **Pump Load** | `RB0127` `$5\text{V}$` Submersible Pump | Switched on Relay 2 `COM` / `NO` (`$5\text{V}$`) with reverse-biased `1N4007` flyback diode |

---

## 2. Exact ESP32 GPIO Pinout (`MD0935`)

All analog inputs strictly use **ADC1** (`GPIO 34`, `GPIO 35`) so Wi-Fi never conflicts with sensor readings.

| ESP32 Pin | GPIO | Direction / Mode | Connected Hardware | Logic / Electrical Spec |
| :--- | :---: | :--- | :--- | :--- |
| **`D4`** | `4` | 1-Wire (`OneWire`) | `DS18B20` Temp Probe (`DATA`) | `$10\text{ k}\Omega$` pull-up to `$3.3\text{V}$` |
| **`D19`** | `19` | `INPUT_PULLUP` | `BTN 3` (ACTION / STOP) | `LOW` = Pressed, `HIGH` = Released |
| **`D21`** | `21` | I2C `SDA` | `DM0056` OLED `SDA` | Default ESP32 hardware I2C (`$3.3\text{V}$`) |
| **`D22`** | `22` | I2C `SCL` | `DM0056` OLED `SCL` | Default ESP32 hardware I2C (`$3.3\text{V}$`) |
| **`D25`** | `25` | `OUTPUT` | `MD0838` TDS Power (`+`) | `HIGH` (`$3.3\text{V}$`) = ON, `LOW` = OFF |
| **`D26`** | `26` | `OUTPUT` | Red LED 1 (`-`) -> Relay 1 `IN` (Heater) | **Active-LOW:** `LOW` = ON, `HIGH` = OFF |
| **`D27`** | `27` | `OUTPUT` | Red LED 2 (`-`) -> Relay 2 `IN` (Pump) | **Active-LOW:** `LOW` = ON, `HIGH` = OFF |
| **`D32`** | `32` | `INPUT_PULLUP` | `BTN 2` (MODE / NEXT) | `LOW` = Pressed, `HIGH` = Released |
| **`D33`** | `33` | `INPUT_PULLUP` | `BTN 1` (OK / CLEAR / CAL) | `LOW` = Pressed, `HIGH` = Released |
| **`D34`** | `34` | Analog In (`ADC1_CH6`) | `MD0415` pH Divider Midpoint | Input-only, `$\le 2.50\text{V}$` (multiply reading by 2) |
| **`D35`** | `35` | Analog In (`ADC1_CH7`) | `MD0838` TDS Analog (`A`) | Input-only, `$0\text{--}2.3\text{V}$` direct |

### Ready-to-Use Pin Definitions (`pins.h`)

```cpp
#pragma once

// --- Relays (Active-LOW PNP via Inline Red LEDs) ---
#define PIN_RELAY_HEATER  26
#define PIN_RELAY_PUMP    27
#define RELAY_ON          LOW
#define RELAY_OFF         HIGH

// --- Sensors ---
#define PIN_DS18B20       4
#define PIN_TDS_PWR       25
#define PIN_PH_ADC        34
#define PIN_TDS_ADC       35

// --- I2C OLED (DM0056 SSD1306 128x64 @ 0x3C) ---
#define PIN_OLED_SDA      21
#define PIN_OLED_SCL      22
#define OLED_I2C_ADDR     0x3C

// --- Tactile Buttons (BU0007, INPUT_PULLUP, Active-LOW) ---
#define PIN_BTN_OK        33  // BTN 1: OK / Clear Fault / Cal Mode
#define PIN_BTN_MODE      32  // BTN 2: Next Page / Maint Mode / Wi-Fi Reset
#define PIN_BTN_STOP      19  // BTN 3: Pump Prime / Exit / Emergency Stop
```

---

## 3. Non-Negotiable Safety & Electrical Firmware Rules

### Rule 1: Active-LOW Relays & Glitch-Free Boot Sequence
Both `MD0486` modules are **Active-LOW (PNP)** relays with a series Red LED (`Short Leg / Flat Edge (-)` -> ESP32 GPIO; `Long Leg (+)` -> Relay `IN`).
* When GPIO is `HIGH` (`$3.3\text{V}$`): `$3.3\text{V} + 1.8\text{V} = 5.1\text{V}$` -> `$0\text{ mA}$` leakage -> Relay **100% OFF**, Red LED **OFF**.
* When GPIO is `LOW` (`$0.0\text{V}$`): Relay `IN` drops to `$1.8\text{V}$` -> Relay clicks **ON**, Red LED **ON**.
* **Mandatory Boot Order in `setup()`:** Always drive the pins `HIGH` **before** setting them as `OUTPUT` to prevent a momentary heater/pump twitch on reset:
  ```cpp
  digitalWrite(PIN_RELAY_HEATER, RELAY_OFF);
  digitalWrite(PIN_RELAY_PUMP,   RELAY_OFF);
  pinMode(PIN_RELAY_HEATER, OUTPUT);
  pinMode(PIN_RELAY_PUMP,   OUTPUT);
  ```

### Rule 2: pH 1:2 Voltage Divider Math (`GPIO 34`)
The `MD0415` `Po` pin passes through two `$10\text{ k}\Omega$` resistors (`R1` and `R2`), halving the true sensor voltage before it reaches `GPIO 34`.
* Always use ESP32's factory-calibrated `analogReadMilliVolts(PIN_PH_ADC)` (with `analogSetPinAttenuation(PIN_PH_ADC, ADC_11db)`) rather than raw 12-bit counts.
* Reconstruct the true sensor output voltage in volts:
  $$V_{\text{pH}} = 2.0 \times \frac{\text{analogReadMilliVolts}(34)}{1000.0}$$

### Rule 3: Sequential Sampling for TDS Ground-Loop Prevention (`GPIO 25` & `GPIO 35`)
Because the pH and TDS probes sit in the same aquarium water, powering the TDS board while sampling pH causes severe ground-loop drift. **Never read pH and TDS simultaneously.** Follow this strict sequence on every measurement cycle:
1. Ensure TDS power is OFF: `digitalWrite(PIN_TDS_PWR, LOW);`
2. Wait `100 ms` for water potential to settle.
3. Sample **DS18B20** temperature (`$T$`) and **pH** (`PIN_PH_ADC`, take 20–30 samples and apply a median or trimmed mean filter).
4. Turn TDS power ON: `digitalWrite(PIN_TDS_PWR, HIGH);`
5. Wait `300 ms` for the `MD0838` excitation circuit to stabilize.
6. Sample **TDS** (`PIN_TDS_ADC`, take 20–30 samples, apply median/trimmed mean).
7. Immediately turn TDS power OFF: `digitalWrite(PIN_TDS_PWR, LOW);`

### Rule 4: Fail-Safe Actuator Interlocks
* Lock **both relays OFF (`HIGH`)** during:
  * Calibration Mode
  * Maintenance / Water-Change Mode
  * Emergency Stop (`E-Stop`)
  * Sensor Fault / 15-Second Fault Self-Check
  * Wi-Fi Provisioning Mode
* Implement **heater hysteresis** (e.g., target `$\pm 0.3^{\circ}\text{C}$`) and a **minimum relay switching interval** (e.g., `$\ge 10\text{ s}$`) to protect the mechanical relay contacts from chattering.
* Enforce a **maximum pump dosing duration & cooldown** (e.g., short pulse + mixing lockout) so the `RB0127` pump can never overdose buffer or run dry.

---

## 4. Sensor Math, Calibration & NVS Persistence

Store all calibration constants permanently in ESP32 NVS using `Preferences.h` (namespace `"aquaguard"`).

### A. Temperature (`DS18B20` on `GPIO 4`)
* Check for disconnected/error values (`$T == -127.0^{\circ}\text{C}$` or `$T == 85.0^{\circ}\text{C}$` power-on reset) before trusting the reading or driving the heater relay.
* If sensor reads invalid -> trigger **Sensor Fault** and force Heater Relay `OFF`.

### B. 3-Point Piecewise 2-Slope pH Calibration (`6.86 / 4.01 / 9.18`) + ATC
Save three buffer voltages (`v_686`, `v_401`, `v_918`) measured in the exact buffer cups alongside the `DS18B20` probe. Apply Automatic Temperature Compensation (ATC) to buffer target values based on measured `$T$` (`$^{\circ}\text{C}$`):
* Neutral buffer (`6.86` at `$25^{\circ}\text{C}$`): shifts slightly to `~6.85` at `$28\text{--}30^{\circ}\text{C}$`.
* Acidic buffer (`4.01` at `$25^{\circ}\text{C}$`): `~4.01` across `$25\text{--}30^{\circ}\text{C}$`.
* Alkaline buffer (`9.18` at `$25^{\circ}\text{C}$`): shifts to `~9.14` at `$28\text{--}30^{\circ}\text{C}$`.

Compute live pH using piecewise linear interpolation around the neutral point (`v_686`):
* **Acidic side** (when `$V_{\text{pH}}$` is on the `4.01` side of `v_686`):
  $$\text{pH} = \text{pH}_{686} + \frac{V_{\text{pH}} - V_{686}}{V_{401} - V_{686}} \times (\text{pH}_{401} - \text{pH}_{686})$$
* **Alkaline side** (when `$V_{\text{pH}}$` is on the `9.18` side of `v_686`):
  $$\text{pH} = \text{pH}_{686} + \frac{V_{\text{pH}} - V_{686}}{V_{918} - V_{686}} \times (\text{pH}_{918} - \text{pH}_{686})$$

### C. 1-Point TDS Calibration (`MD0838` on `GPIO 35`)
1. Read `$V_{\text{TDS}} = \frac{\text{analogReadMilliVolts}(35)}{1000.0}$`.
2. Apply temperature compensation using `DS18B20` temperature `$T$`:
   $$C_{\text{comp}} = 1.0 + 0.02 \times (T - 25.0), \qquad V_{\text{comp}} = \frac{V_{\text{TDS}}}{C_{\text{comp}}}$$
3. Standard `MD0838` cubic conversion with NVS-stored calibration factor `$k_{\text{tds}}$` (default `1.0`):
   $$\text{TDS (ppm)} = k_{\text{tds}} \times 0.5 \times \left(133.42 V_{\text{comp}}^3 - 255.86 V_{\text{comp}}^2 + 857.39 V_{\text{comp}}\right)$$

---

## 5. 3-Button & OLED (`128x64`) State Machine

Debounce all 3 buttons in software (`~35–50 ms`) and distinguish short click vs. long press cleanly without blocking the main loop (`millis()`-based, non-blocking).

| Button | GPIO | Short Click | Long Hold |
| :--- | :---: | :--- | :--- |
| **BTN 1** (`OK / CLEAR`) | `33` | **Fault Mode:** Start 15s live sensor self-check<br>**Cal Mode:** Save current target to NVS<br>**E-Stop:** Clear & resume Normal | **Hold 3s:** Enter Calibration Mode (relays locked OFF) |
| **BTN 2** (`MODE / NEXT`) | `32` | **Normal Mode:** Cycle OLED pages (`1/3` -> `2/3` -> `3/3`)<br>**Cal Mode:** Next target (`6.86` -> `4.01` -> `9.18` -> `TDS` -> `Factory Reset`) | **Hold 3s:** Toggle Maintenance / Water-Change Mode (relays locked OFF)<br>**Hold 8s:** Wipe Wi-Fi credentials & open AP (`AquaGuard-Setup`) |
| **BTN 3** (`ACTION / STOP`) | `19` | **Normal Mode:** Safe `0.4s` manual pump prime pulse<br>**Cal / Wi-Fi Mode:** Exit safely to Normal Mode | **Hold 2s:** Emergency Stop (`E-Stop` — forces both relays OFF immediately) |

### OLED Normal Mode Pages (`DM0056`, `128x64`)
* **Top Status Bar (all pages):** Mode/Page Title on left, `H:ON/OFF P:ON/OFF` on right.
* **Page 1/3 (`AQUAGUARD LIVE`):** Live `pH`, `Temp (°C)`, `TDS (ppm)`, and `AI / Health Status`.
* **Page 2/3 (`TINYML HEALTH`):** Health score (`0–100`), Drift status, Active Fault count, `NVS Cal: SAVED/DEFAULT`.
* **Page 3/3 (`PAIRING QR & IP`):** Wi-Fi status, local IP address, and pairing QR / device ID.

---

## 6. Recommended Build Environment & Libraries

* **Board:** `ESP32 Dev Module` (`esp32dev`, `CP2102`, Upload Speed `115200` or `921600`, Serial Monitor `115200` baud).
* **Core Libraries:**
  * `Wire` (built-in)
  * `Preferences` (built-in NVS)
  * `Adafruit GFX Library` + `Adafruit SSD1306`
  * `OneWire` + `DallasTemperature`

---

## 7. Safe Bench Dry-Run Test Mode (USB-Only First)

Before ever wiring the `$230\text{V}$` heater or `$5\text{V}$` pump to the relay screw terminals:
1. Keep `S-10-5` SMPS, `$230\text{V}$` heater, and `$5\text{V}$` pump **unplugged**.
2. Power via **Laptop USB-C** (with `BB1 f2 VIN` jumper installed **only while `S-10-5` is disconnected** so USB supplies `$~5\text{V}$` to the empty relay coils).
3. Keep the wet storage cap **ON** the pH glass bulb during dry desk testing.
4. Include a `#define DRY_RUN_TEST_MODE` (or Serial menu command) that lets the user verify:
   * OLED draws cleanly at `0x3C`
   * All 3 buttons register Short Click & Long Hold accurately
   * `DS18B20` reads room temp (`~28–30 °C`) and rises when pinched
   * `TDS` toggles `D25` cleanly and reads `0 ppm` dry
   * Heater Relay (`D26`) and Pump Relay (`D27`) toggle cleanly: `RELAY_ON` (`LOW`) lights both the breadboard **Red LED** + Relay **Green LED** with a sharp click; `RELAY_OFF` (`HIGH`) turns both LEDs completely OFF.