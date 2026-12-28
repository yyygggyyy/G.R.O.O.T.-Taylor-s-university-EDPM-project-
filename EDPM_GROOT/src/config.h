#pragma once

// ---- WiFi (ESP32-S3 supports 2.4 GHz only) ----
#define WIFI_SSID       "Taylors Student"
#define WIFI_PASSWORD   "0"

// University WiFi with student ID + password (WPA2-Enterprise / 802.1X, PEAP).
// 1 = use the login below, 0 = normal WiFi with just WIFI_PASSWORD.
#define WIFI_ENTERPRISE  1
#define WIFI_EAP_IDENTITY  "0378300"   // often the same as the username
#define WIFI_EAP_USERNAME  "0378300"
#define WIFI_EAP_PASSWORD  "RCzIkPlW"

// ---- Server (FastAPI on the Azure VM) ----
#define SERVER_URL      "http://groot-g8.malaysiawest.cloudapp.azure.com:8000/sensor"
#define API_KEY         "sbYDk4lK5NWfYLjhg7HCQtIt8mZXQf33F5pj-4CJHs0"      // sent in the x-api-key header

// ---- DHT22 ----
#define DHT_PIN         5
#define DHT_TYPE        DHT22
#define DHT_LEVEL       1        // hydroponic level (part) this DHT22 is installed on: 1, 2 or 3

// ---- DS18B20 water temperature (OneWire, needs 4.7k pull-up DATA->3.3V) ----
#define DS18B20_PIN     4

// ---- I2C bus (INA219 solar sensor) ----
#define I2C_SDA         8
#define I2C_SCL         9

// ---- TDS meter (analog AO). Use ADC1 pins only (GPIO1-10): ADC2 is unusable with WiFi ----
#define TDS_PIN         6

// ---- Red water level sensor (analog S pin) ----
#define WATER_LEVEL_PIN 7

// ---- Endstop limit switches (digital, other leg to GND, internal pull-up) ----
#define ENDSTOP_TOP_PIN     40    // top of the rail (moved from GPIO10 to free it for the battery)
#define ENDSTOP_BOTTOM_PIN  2   // bottom of the rail
// Level the pin has when a switch is PRESSED. LOW = switch closes to GND (default).
// If serial 'p' shows endstop = 1 while released, change this to HIGH.
#define ENDSTOP_PRESSED_LEVEL LOW

// ---- Timing ----
#define CPU_MHZ            80        // CPU clock (80 MHz is the minimum WiFi needs on the S3)
#define SAMPLE_PERIOD_MS   30000UL   // one record every 30 s. Ticks stay aligned to :00 and :30 once NTP syncs
#define ANALOG_WINDOW_MS   15000UL   // sampling window = the last 15 s of each cycle (analog, INA219, DHT22)
#define ANALOG_SAMPLE_MS     100UL   // one analog sample every 100 ms in the window -> 150 samples per cycle
#define ANALOG_MAX_PER_CYCLE 200     // buffer size per channel (150 used per cycle)
#define ANALOG_READS_PER_SAMPLE 4    // raw ADC reads averaged into each sample (the first read after switching the pin is dropped)
#define RING_CAPACITY      1440      // 30 s records kept while offline (12 hours)
#define BACKLOG_PER_CYCLE  5         // old records sent per cycle, so the backlog clears
#define UPLOAD_BUDGET_MS   8000UL    // no new backlog record is started after this much time in one upload
#define HTTP_TIMEOUT_MS    10000UL   // was 4000. Slow replies on a weak WiFi link get more time. Blocks loop() while waiting
#define WIFI_RETRY_MS      30000UL

// ---- Sensor power switching: TDS and water level are powered only around the sampling window ----
#define SENSOR_POWER_PIN      41     // GPIO -> gate of a P-channel MOSFET on the TDS + water level supply. Check it is free
#define SENSOR_POWER_ON_LEVEL LOW    // P-channel high-side switch: LOW = sensors on
#define SENSOR_WARMUP_MS      3000UL // wait after power-on before the first sample
#define SENSOR_POWER_ON_MS    (SAMPLE_PERIOD_MS - ANALOG_WINDOW_MS - SENSOR_WARMUP_MS)  // 12 s into each cycle

// ---- Retries and filtering ----
#define DHT_RETRY_GAP_MS    2000UL   // DHT22 needs at least 2 s between reads
#define DHT_MAX_ATTEMPTS    3        // reads per cycle before the air value is left empty
#define ENDSTOP_DEBOUNCE_MS 30UL     // a switch must hold its new state this long before it is reported
#define WATER_TEMP_PERIOD_MS 2000UL  // DS18B20: read + start a new conversion every 2 s in the window, then averaged

// ---- Time (NTP, used for the minute timestamps and the dashboard) ----
#define NTP_SERVER         "pool.ntp.org"
#define NTP_TZ_OFFSET_S    (8 * 3600)   // Malaysia, UTC+8

// ---- INA219 solar panel current (I2C) ----
#define INA219_ADDR        0x40

// ---- Health alerts (VM turns these into notifications) ----
#define ALERT_URL          "http://groot-g8.malaysiawest.cloudapp.azure.com:8000/alerts/report"

// ---- Battery voltage (BMS P+ -> divider -> ADC1 pin) ----
#define BATT_PIN           10       // ADC1_CH9
#define BATT_R_TOP_OHM     99400.0f   // P+ to ADC pin
#define BATT_R_BOT_OHM     99200.0f   // ADC pin to GND (100 nF across this one). 4.2 V -> 2.1 V at the pin
#define BATT_CAL_SCALE     1.0f       // calibration: true pack voltage / reported voltage. 1.0 = uncalibrated
#define BATT_CELLS         1        // 1S = 4.2 V full

// ---- Lead screw stepper (A4988 driver module: STEP/DIR/ENABLE, microstep set by MS1-MS3 pins) ----
#define STEP_PIN            12      // driver STEP
#define DIR_PIN             13      // driver DIR
#define MOTOR_UP_DIR        LOW     // flipped: "up" now moves the cam up (was HIGH)
#define STEPS_PER_REV      200      // 1.8 deg NEMA 17
#define MICROSTEPS          16      // 1/16 needs MS1, MS2, MS3 all HIGH (3200 steps/rev). Not set = full step!
#define LEAD_SCREW_MM       8.0f    // T8 lead per turn. Check your screw: 8 mm for 4-start, 2 mm for 1-start
#define MAX_TRAVEL_MM       650.0f  // software limit from the bottom switch. Must be >= LEVEL_3_MM and
                                    // a bit less than the real bottom-to-top-switch distance
#define MOVE_STEP_MM        100.0f  // one button press = 10 cm

// Speed. Time between steps in microseconds (lower = faster). Must be a multiple of 20.
#define MOTOR_RUN_STEP_US    300UL   // cruise: 400 us = 2500 steps/s = 6.25 mm/s with 8 mm lead
#define MOTOR_START_STEP_US 1500UL   // slow start / stop speed (1500 us = 1.6 mm/s)
#define MOTOR_RAMP_STEPS    6400     // steps to speed up and slow down (6400 = two screw turns at 1/16, 16 mm)

// ---- Driver enable (ENA-). Motor is disabled (no holding current) while idle at the bottom switch ----
#define ENA_PIN             14      // driver ENABLE pin (A4988: active LOW, LOW = enabled)
#define ENA_ENABLE_LEVEL    LOW     // A4988 ENABLE is active LOW

// ---- Hydroponic levels, height in mm above the bottom switch (level 1 = bottom switch = 0 mm) ----
#define LEVEL_1_MM          0.0f
#define LEVEL_2_MM          220.0f  // 28 cm
#define LEVEL_3_MM          500.0f  // 56 cm
#define LEVEL_DWELL_MS      30000UL // wait at each level during a sequence (time for the camera shot)
#define LEVEL_TOL_MM        3.0f    // camera counts as "at level N" within this distance of LEVEL_N_MM

// ---- Emergency stop (NC mushroom button between this pin and GND) ----
#define ESTOP_ENABLED       0       // 0 = no button wired yet (ignore GPIO16). Set 1 once the NC button is installed
#define ESTOP_PIN           16
#define ESTOP_PRESSED_LEVEL HIGH    // NC: pressed opens the circuit, so the pin is pulled HIGH

// ---- Motor control from the VM ----
#define MOTOR_POLL_ENABLED 1        // 1 = poll the VM every MOTOR_POLL_MS for dashboard commands and the demonstration. 0 = no polling
#define MOTOR_POLL_MS      300UL
#define MOTOR_POLL_URL     "http://groot-g8.malaysiawest.cloudapp.azure.com:8000/motor/poll"

// ---- Water pump (LR7843 MOSFET; gate on PUMP_PIN via ~100 ohm, 10k gate-to-GND). Speed = PWM duty ----
#define PUMP_PIN           21      // MOSFET gate
#define PUMP_PWM_HZ        5000    // PWM frequency
#define PUMP_PWM_BITS      8       // duty resolution, 0-255
// Dashboard on/off: the board asks the VM every PUMP_POLL_MS and sets the pump to match (on = 100 %, off = 0 %)
#define PUMP_POLL_MS       5000UL
#define PUMP_POLL_URL      "http://groot-g8.malaysiawest.cloudapp.azure.com:8000/pump/poll"
