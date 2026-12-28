/*
 * EDPM_GROOT - hydroponic sensor node -> G.R.O.O.T. server (4D Systems gen4-ESP32-S3 R8N16)
 *
 * Sensors (pins are in config.h):
 *   DHT22            air temperature + humidity   (DHT_PIN)            - read in the sampling window, retried every 2 s
 *   DS18B20          water temperature            (DS18B20_PIN)        - read every 2 s in the window, averaged
 *   INA219           solar voltage/current/power  (I2C)                - average of the sampling window
 *   TDS meter        dissolved solids, ppm        (TDS_PIN)            - average of the window, powered only around it
 *   Red water level  analog water level, mV       (WATER_LEVEL_PIN)    - average of the window, powered only around it
 *   Battery          pack voltage + percent       (BATT_PIN)           - average of the window (always powered)
 *   Endstops         top / bottom, 1 = pressed    (ENDSTOP_*_PIN)      - debounced, reported with each record
 *
 * One record every SAMPLE_PERIOD_MS (30 s). Timeline of each cycle, counted from the last record:
 *   0 s   record built from the window's medians, pushed to the ring buffer, upload to the server
 *   12 s  sensor power (TDS, water level) switched on through SENSOR_POWER_PIN
 *   15 s  sampling window opens: analog + INA219 sampled every ANALOG_SAMPLE_MS (150 samples),
 *         DHT22 read with retries, DS18B20 read every 2 s
 *   30 s  next record built
 *
 * Upload: the oldest unsent records go first (BACKLOG_PER_CYCLE per cycle, stopping after
 * UPLOAD_BUDGET_MS), then the status values for the dashboard.
 * WiFi stays associated in modem-sleep. The CPU runs at CPU_MHZ and uses automatic light sleep
 * between jobs when the PM driver is enabled. Motor control (poll, endstops, emergency stop)
 * runs as before and is not affected by the record schedule.
 *
 * Server endpoints used (same as before):
 *   POST /sensor        {"sensor":"<name>","level":<1-3>,"value":<number>,"ts":<epoch>}
 *   POST /alerts/report {"sensor":"<name>","message":"<text>"}
 *   GET  /motor/poll
 * "ts" is the epoch time of the record; it is ignored if the server doesn't use it.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <DHT.h>
#include <Adafruit_INA219.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#if CONFIG_BT_ENABLED
#include "esp_bt.h"
#endif
#include "config.h"
#include "motor.h"
#include "pump.h"

DHT dht(DHT_PIN, DHT_TYPE);
Adafruit_INA219 solarIna(INA219_ADDR);
bool solarOk = false;
OneWire oneWire(DS18B20_PIN);
DallasTemperature waterTempSensor(&oneWire);

// One record (every 30 s). NaN = no valid reading (that field is not sent).
struct Reading {
  uint32_t ts;
  int level;                  // camera level when the air reading was taken: 1..3, 0 = base/moving
  float battVolt, battPct;
  float solarVolt, solarAmp, solarWatt;
  float airTemp, humidity, waterTemp;
  float levelMv, tds;
  float leadMm;
  float endTop, endBottom;
};

// Ring buffer of records, oldest at ringHead. Lives in PSRAM when available.
static Reading *ring = nullptr;
static int ringHead = 0;
static int ringCount = 0;
static unsigned long ringDropped = 0;

static unsigned long nextTickMs = 0;     // millis() of the next record tick
static bool tickAligned = false;         // true once the tick is aligned to the real clock
static unsigned long lastWifiAttempt = 0;
static bool wasOnline = false;

// Cycle state. cycleStartMs is the millis() of the last record tick; everything else is timed from it.
static unsigned long cycleStartMs = 0;
static bool sensorPowerOn = false;
static unsigned long lastSampleMs = 0;

static uint32_t bootCount = 0;           // stored in NVS, survives power loss
static uint32_t bootEpoch = 0;           // unix time of the last boot (valid after NTP sync)
static bool bootReported = false;

// Endstops: raw pin states are debounced before they are reported or latched
struct Debounced {
  int stable;                 // the state that is reported
  int candidate;              // the last raw state seen
  unsigned long since;        // when the candidate first appeared
};
static Debounced dbTop = {0, 0, 0};
static Debounced dbBottom = {0, 0, 0};

int lastEndstopTop = -1;
int lastEndstopBottom = -1;
volatile bool limitTopHit = false;      // top switch closed since the last status upload (set in loop, cleared by the upload task)
volatile bool limitBottomHit = false;   // bottom switch closed since the last status upload

// ---------- helpers ----------

static bool online() { return WiFi.status() == WL_CONNECTED; }

// After 2023 means NTP has synced
static bool timeValid() { return time(nullptr) > 1700000000; }

static uint32_t nowEpoch() { return timeValid() ? (uint32_t)time(nullptr) : 0; }

// Sorts v[0..n-1] in place (insertion sort; n is at most a few hundred here).
static void sortFloats(float *v, int n) {
  for (int i = 1; i < n; i++) {
    float key = v[i];
    int j = i - 1;
    while (j >= 0 && v[j] > key) {
      v[j + 1] = v[j];
      j--;
    }
    v[j + 1] = key;
  }
}

// Interquartile mean: sorts v in place, drops the lowest and highest 25 % and averages the middle half.
// Like the median it ignores spikes, but it uses half of the samples too, so it is less noisy.
static float interquartileMean(float *v, int n) {
  if (n <= 0) return NAN;
  sortFloats(v, n);
  int lo = n / 4;
  int hi = n - n / 4;                 // exclusive; hi > lo for every n >= 1
  double sum = 0;
  for (int i = lo; i < hi; i++) sum += v[i];
  return (float)(sum / (hi - lo));
}

// Returns v if it is inside [lo, hi], otherwise NaN (the value is dropped and reported as missing).
static float inRange(float v, float lo, float hi) {
  return (isnan(v) || v < lo || v > hi) ? NAN : v;
}

// ---------- power ----------

static void configurePower() {
  setCpuFrequencyMhz(CPU_MHZ);

#if CONFIG_BT_ENABLED
  esp_bt_controller_disable();   // Bluetooth is not used; no-op if the controller was never started
#endif

#if CONFIG_PM_ENABLE
  esp_pm_config_t pm = {};
  pm.max_freq_mhz = CPU_MHZ;
  pm.min_freq_mhz = 40;          // 40 MHz = XTAL on this board
  pm.light_sleep_enable = true;  // CPU sleeps automatically whenever no task needs it
  esp_pm_configure(&pm);
  Serial.println("Power: CPU at 80 MHz, automatic light sleep on");
#else
  Serial.println("Power: CPU at 80 MHz, light sleep NOT available (CONFIG_PM_ENABLE off)");
#endif
}

// ---------- boot counter ----------

static uint32_t loadBootCount() {
  Preferences prefs;
  prefs.begin("groot", false);
  uint32_t count = prefs.getUInt("boots", 0) + 1;
  prefs.putUInt("boots", count);
  prefs.end();
  return count;
}

// ---------- ring buffer ----------

// The sampling loop pushes records and the upload task reads and pops them, so every access takes ringMutex.
static SemaphoreHandle_t ringMutex = nullptr;
static TaskHandle_t uploadTaskHandle = nullptr;   // notified by recordTick() when a record is ready

static void ringInit() {
  ringMutex = xSemaphoreCreateMutex();
  size_t bytes = sizeof(Reading) * RING_CAPACITY;
  bool psram = psramFound();
  ring = (Reading *)(psram ? ps_malloc(bytes) : malloc(bytes));
  if (ring) Serial.printf("Buffer: %d records in %s\n", RING_CAPACITY, psram ? "PSRAM" : "RAM");
  else      Serial.println("Buffer: allocation FAILED, readings will not be buffered");
}

static void ringPush(const Reading &r) {
  if (!ring) return;
  xSemaphoreTake(ringMutex, portMAX_DELAY);
  int idx = (ringHead + ringCount) % RING_CAPACITY;
  if (ringCount == RING_CAPACITY) {          // full: drop the oldest record
    ringHead = (ringHead + 1) % RING_CAPACITY;
    ringDropped++;
  } else {
    ringCount++;
  }
  ring[idx] = r;
  xSemaphoreGive(ringMutex);
}

static int ringSize() {
  xSemaphoreTake(ringMutex, portMAX_DELAY);
  int n = ringCount;
  xSemaphoreGive(ringMutex);
  return n;
}

// Copies the oldest record without removing it. Returns false if the buffer is empty.
// 'dropped' is the drop counter at that moment, to pass to ringPopPeeked().
static bool ringPeek(Reading &out, unsigned long &dropped) {
  bool ok = false;
  xSemaphoreTake(ringMutex, portMAX_DELAY);
  if (ringCount > 0) {
    out = ring[ringHead];
    dropped = ringDropped;
    ok = true;
  }
  xSemaphoreGive(ringMutex);
  return ok;
}

// Removes the record that ringPeek() returned, after it was sent. If the buffer dropped its oldest
// record while the upload ran, that record is already gone and the head is a different (unsent) one: remove nothing.
static void ringPopPeeked(unsigned long droppedAtPeek) {
  xSemaphoreTake(ringMutex, portMAX_DELAY);
  if (ringDropped == droppedAtPeek && ringCount > 0) {
    ringHead = (ringHead + 1) % RING_CAPACITY;
    ringCount--;
  }
  xSemaphoreGive(ringMutex);
}

// ---------- WiFi ----------

// Logs every WiFi disconnect with its reason code, so a dropout says why it happened.
// Common codes: 15 = 4-way handshake timeout, 23 = 802.1X (enterprise) auth failed,
// 201 = AP not found, 202 = auth failed, 203 = association failed, 8 = left the network.
static void wifiEvent(arduino_event_t *event) {
  if (event->event_id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    Serial.printf("WiFi: disconnected, reason %d\n", event->event_info.wifi_sta_disconnected.reason);
  } else if (event->event_id == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
    Serial.println("WiFi: got IP");
  }
}

// One-time scan at boot: lists every network the ESP can hear with its signal strength,
// so we can see how strong the target network is from where the board sits.
static void wifiScanOnce() {
  static bool done = false;
  // Wait 8 s after boot: output printed in the first moments is lost while the USB serial port is re-enumerating
  if (done || millis() < 8000) return;
  done = true;
  Serial.println("WiFi scan: starting");
  WiFi.disconnect(false, false);  // the radio can't scan while a connection attempt is running; keep the radio on
  delay(200);
  int n = WiFi.scanNetworks();
  Serial.printf("WiFi scan: %d networks found\n", n);
  for (int i = 0; i < n; i++) {
    int ch = WiFi.channel(i);
    Serial.printf("  %-32s RSSI %4d dBm  ch %2d  %s  enc %d%s\n",
                  WiFi.SSID(i).c_str(), WiFi.RSSI(i), ch,
                  ch <= 14 ? "2.4GHz" : "5GHz",
                  (int)WiFi.encryptionType(i),
                  WiFi.SSID(i) == WIFI_SSID ? "  <-- target" : "");
  }
  WiFi.scanDelete();
}

static void wifiStart() {
  static bool eventsRegistered = false;
  if (!eventsRegistered) {
    WiFi.onEvent(wifiEvent);
    eventsRegistered = true;
  }
  Serial.printf("WiFi: connecting to '%s'\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  wifiScanOnce();
  // Clear any attempt that is still stuck in "connecting" from the last try, otherwise begin() is refused.
  // false = keep the radio on (true would switch WiFi off)
  WiFi.disconnect(false, false);
  WiFi.setSleep(WIFI_PS_MIN_MODEM);   // modem-sleep: radio off between beacons, stays associated
#if WIFI_ENTERPRISE
  WiFi.begin(WIFI_SSID, WPA2_AUTH_PEAP, WIFI_EAP_IDENTITY, WIFI_EAP_USERNAME, WIFI_EAP_PASSWORD);
#else
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
#endif
  lastWifiAttempt = millis();
}

// Non-blocking: called every loop, starts NTP on connect and retries if the link is down.
static void wifiService() {
  bool on = online();
  if (on && !wasOnline) {
    Serial.printf("WiFi up, IP %s\n", WiFi.localIP().toString().c_str());
    configTime(NTP_TZ_OFFSET_S, 0, NTP_SERVER);
  }
  if (!on && wasOnline) Serial.println("WiFi lost: buffering readings until it returns");
  wasOnline = on;

  if (!on && millis() - lastWifiAttempt >= WIFI_RETRY_MS) wifiStart();
}

// ---------- server ----------

// Adds one value to an open HTTP connection. valueText is already formatted.
// level 0 = no "level" field. ts 0 = no "ts" field.
static int postSensor(HTTPClient &http, const char *sensor, const String &valueText, int level, uint32_t ts) {
  String body = String("{\"sensor\":\"") + sensor + "\"";
  if (level > 0) body += ",\"level\":" + String(level);
  body += ",\"value\":" + valueText;
  if (ts > 0) body += ",\"ts\":" + String(ts);
  body += "}";
  esp_task_wdt_reset();
  int code = http.POST(body);
  vTaskDelay(pdMS_TO_TICKS(1));   // let the idle task run so the task watchdog stays happy
  // Returns the HTTP code (negative on connection error). Non-2xx responses are logged.
  if (code < 200 || code >= 300) Serial.printf("  POST %s failed: HTTP %d, body %s\n", sensor, code, body.c_str());
  return code;
}

// Tell the VM that a sensor gave no valid reading. The VM turns this into a notification.
static int sendProblem(const char *sensor, const char *message) {
  esp_task_wdt_reset();
  HTTPClient http;
  http.begin(ALERT_URL);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-api-key", API_KEY);
  String body = String("{\"sensor\":\"") + sensor + "\",\"message\":\"" + message + "\"}";
  int code = http.POST(body);
  vTaskDelay(pdMS_TO_TICKS(1));   // let the idle task run so the task watchdog stays happy
  if (code < 0) Serial.printf("  alert send failed: %d\n", code);
  http.end();
  return code;
}

// Alerts are queued and sent by the upload task, so a slow server never blocks sampling.
struct AlertMsg { char sensor[24]; char message[64]; };
static QueueHandle_t alertQueue = nullptr;

static void alertNow(const char *sensor, const char *message) {
  Serial.printf("%-12s: %s\n", sensor, message);
  if (!alertQueue) return;
  AlertMsg a;
  snprintf(a.sensor, sizeof a.sensor, "%s", sensor);
  snprintf(a.message, sizeof a.message, "%s", message);
  xQueueSend(alertQueue, &a, 0);   // queue full: drop it (already printed above)
}

static void alertIfMissing(const char *sensor, float value) {
  if (isnan(value)) alertNow(sensor, "no valid reading from sensor");
}

// Sends all valid values of one record. Returns false if a POST failed (the record is kept and retried).
static bool sendRecord(HTTPClient &http, const Reading &r) {
  struct Item { const char *name; float value; int level; };
  const Item items[] = {
    {"battery_volt",   r.battVolt,   0},
    {"battery_pct",    r.battPct,    0},
    {"solar_volt",     r.solarVolt,  0},
    {"solar_amp",      r.solarAmp,   0},
    {"solar_watt",     r.solarWatt,  0},
    {"temperature",    r.airTemp,    r.level},
    {"humidity",       r.humidity,   r.level},
    {"water_temp",     r.waterTemp,  0},
    {"water_level",    r.levelMv,    0},
    {"tds",            r.tds,        0},
    {"endstop_top",    r.endTop,     0},
    {"endstop_bottom", r.endBottom,  0},
    {"lead_screw",     r.leadMm,     0},
  };
  for (const Item &it : items) {
    if (isnan(it.value)) continue;
    int code = postSensor(http, it.name, String(it.value, 2), it.level, r.ts);
    if (code >= 200 && code < 300) continue;
    // The server rejected this value (4xx): skip just this one so it can't block the queue.
    if (code >= 400 && code < 500) {
      Serial.printf("  skipping %s: server rejected it (HTTP %d)\n", it.name, code);
      continue;
    }
    return false;   // connection error or server error (5xx): keep the record and retry next cycle
  }
  return true;
}

// Status values for the dashboard. Sent once per upload cycle while online.
static void sendStatus(HTTPClient &http) {
  postSensor(http, "esp_last_wake",    String(nowEpoch()),              0, 0);   // last record time
  postSensor(http, "esp_boot_count",   String(bootCount),               0, 0);
  postSensor(http, "esp_reset_reason", String((int)esp_reset_reason()), 0, 0);

  // Lead screw state for the VM: where the camera is and which limit switches have closed
  postSensor(http, "lead_pos_mm",  String(motorPositionMm(), 1),        0, 0);
  postSensor(http, "lead_level",   String(motorLevel()),                0, 0);   // 0 = base/between, 1-3 = level
  postSensor(http, "lead_homed",   String(motorIsHomed() ? 1 : 0),      0, 0);
  postSensor(http, "lead_moving",  String(motorIsMoving() ? 1 : 0),     0, 0);
  postSensor(http, "limit_top",    String(dbTop.stable),                0, 0);   // debounced now: 1 = pressed
  postSensor(http, "limit_bottom", String(dbBottom.stable),             0, 0);
  // Latched: 1 if the switch closed since the last upload. Cleared after the upload.
  int topCode = postSensor(http, "limit_top_hit",    String(limitTopHit ? 1 : 0), 0, 0);
  int bottomCode = postSensor(http, "limit_bottom_hit", String(limitBottomHit ? 1 : 0), 0, 0);
  if (topCode >= 200 && topCode < 300) limitTopHit = false;
  if (bottomCode >= 200 && bottomCode < 300) limitBottomHit = false;
  if (!bootReported && bootEpoch > 0) {
    int code = postSensor(http, "esp_boot_time", String(bootEpoch), 0, 0);
    bootReported = code >= 200 && code < 300;
  }
}

// Sets the system clock from an HTTP Date header, e.g. "Tue, 15 Dec 2026 10:00:00 GMT".
// Used when NTP is blocked (no valid time yet). Returns true if the clock is now valid.
static bool setTimeFromHttpDate(const String &d) {
  if (d.length() < 25) return false;
  static const char *MON[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
  int month = -1;
  String mon = d.substring(8, 11);
  for (int i = 0; i < 12; i++) if (mon == MON[i]) month = i;
  if (month < 0) return false;
  long y = d.substring(12, 16).toInt();
  long m = month + 1;                            // 1..12
  long day = d.substring(5, 7).toInt();
  if (y < 2020) return false;                    // not a real date
  // days since 1970-01-01 (proleptic Gregorian, H. Hinnant's days_from_civil)
  long yy = y - (m <= 2 ? 1 : 0);
  long era = (yy >= 0 ? yy : yy - 399) / 400;
  long yoe = yy - era * 400;
  long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long days = era * 146097 + doe - 719468;
  time_t utc = (time_t)(days * 86400L + d.substring(17, 19).toInt() * 3600L +
                        d.substring(20, 22).toInt() * 60L + d.substring(23, 25).toInt());
  struct timeval tv = {utc, 0};
  settimeofday(&tv, nullptr);
  return timeValid();
}

// Send up to BACKLOG_PER_CYCLE of the oldest records (no new record after UPLOAD_BUDGET_MS), then the status values.
static void uploadPending() {
  if (!online()) return;

  HTTPClient http;
  http.begin(SERVER_URL);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-api-key", API_KEY);
  const char *hdrKeys[] = {"Date"};
  http.collectHeaders(hdrKeys, 1);            // keep the Date header for the clock fallback

  unsigned long started = millis();
  int sent = 0;
  while (sent < BACKLOG_PER_CYCLE && millis() - started < UPLOAD_BUDGET_MS) {
    Reading r;
    unsigned long dropped = 0;
    if (!ringPeek(r, dropped)) break;               // buffer empty
    if (!sendRecord(http, r)) break;                // server or link problem: keep it, try next cycle
    ringPopPeeked(dropped);
    sent++;
  }
  if (!timeValid()) {
    if (setTimeFromHttpDate(http.header("Date"))) Serial.println("clock: set from server Date header (NTP not available)");
  }
  if (timeValid()) sendStatus(http);
  http.end();

  int waiting = ringSize();
  if (sent > 0 && waiting > 0) Serial.printf("  %d record(s) still waiting to be sent\n", waiting);
}

// ---------- pump (on/off from the dashboard) ----------

// Asks the VM whether the pump should run, and reports the current speed. Runs from the upload task,
// every PUMP_POLL_MS. The pump is set only when the answer differs, so a manual speed from serial
// stays until the next dashboard change.
static void pollPumpServer() {
  static unsigned long lastPollMs = 0;
  static bool firstPoll = true;
  unsigned long now = millis();
  if (!firstPoll && now - lastPollMs < PUMP_POLL_MS) return;
  firstPoll = false;
  lastPollMs = now;
  if (!online()) return;

  String url = String(PUMP_POLL_URL) + "?percent=" + String(pumpGetPercent());
  HTTPClient http;
  http.begin(url);
  http.setTimeout(3000);
  http.addHeader("x-api-key", API_KEY);
  int code = http.GET();
  if (code == 200) {
    JsonDocument doc;
    if (deserializeJson(doc, http.getString()) == DeserializationError::Ok) {
      int want = (doc["on"] | false) ? 100 : 0;
      if (want != pumpGetPercent()) pumpSetPercent(want);
    }
  } else {
    Serial.printf("pump poll failed: HTTP %d\n", code);
  }
  http.end();
}

// ---------- upload task ----------

// Level report: "Camera located at level N" / "... at base". Sent when the camera is still and homed,
// and only when the level changes. The change is remembered only after the VM accepts it, so a failed send is retried.
static void levelReportService() {
  static int lastReportedLevel = -2;   // -2 = nothing sent yet
  if (motorIsMoving() || !motorIsHomed() || !online()) return;
  int lvl = motorLevel();              // 1..3, or 0 = base (between levels)
  if (lvl == lastReportedLevel) return;
  char msg[48];
  if (lvl == 0) snprintf(msg, sizeof msg, "Camera located at base");
  else          snprintf(msg, sizeof msg, "Camera located at level %d", lvl);
  int code = sendProblem("lead_screw", msg);
  Serial.printf("lead: %s (HTTP %d)\n", msg, code);
  if (code >= 200 && code < 300) lastReportedLevel = lvl;
}

// Sends queued alerts. Alerts raised while offline are dropped, as before.
static void drainAlerts() {
  AlertMsg a;
  while (alertQueue && xQueueReceive(alertQueue, &a, 0) == pdTRUE) {
    if (online()) sendProblem(a.sensor, a.message);
  }
}

// All network work runs here, so loop() (sampling, motor, endstops) never waits on HTTP.
// Woken by recordTick() when a record is ready, and every second for alerts and level reports.
static void uploadTask(void *) {
  for (;;) {
    uint32_t records = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    drainAlerts();
    levelReportService();
    pollPumpServer();
    if (records > 0) uploadPending();
  }
}

// ---------- sensor readers ----------

// 1 = pressed, 0 = released. ENDSTOP_PRESSED_LEVEL in config.h sets which pin level means pressed.
static float readEndstop(uint8_t pin) {
  return (digitalRead(pin) == ENDSTOP_PRESSED_LEVEL) ? 1.0f : 0.0f;
}

// A new raw state is accepted only after it has held for ENDSTOP_DEBOUNCE_MS.
static void debounceUpdate(Debounced &d, int raw, unsigned long now) {
  if (raw != d.candidate) {
    d.candidate = raw;
    d.since = now;
  } else if (d.candidate != d.stable && now - d.since >= ENDSTOP_DEBOUNCE_MS) {
    d.stable = d.candidate;
  }
}

// Called every loop: updates the debounced endstop states.
static void endstopService() {
  unsigned long now = millis();
  debounceUpdate(dbTop, (int)readEndstop(ENDSTOP_TOP_PIN), now);
  debounceUpdate(dbBottom, (int)readEndstop(ENDSTOP_BOTTOM_PIN), now);
}

// DS18B20 without waiting. In the window, every WATER_TEMP_PERIOD_MS the previous conversion is read and a
// new one is started, so no read ever blocks the loop (a conversion takes about 750 ms).
static float waterBuf[ANALOG_MAX_PER_CYCLE];
static int waterCount = 0;
static unsigned long lastWaterMs = 0;

static float readWaterRaw() {
  float t = waterTempSensor.getTempCByIndex(0);
  return inRange((t == DEVICE_DISCONNECTED_C) ? NAN : t, 0.0f, 60.0f);
}

// Water temperature for the record: the window average, or one raw read if the window gave none (first record).
static float waterEstimate() {
  static float tmp[ANALOG_MAX_PER_CYCLE];
  if (waterCount <= 0) return readWaterRaw();
  for (int i = 0; i < waterCount; i++) tmp[i] = waterBuf[i];
  return interquartileMean(tmp, waterCount);
}

static void waterTempService(unsigned long now) {
  if (now - lastWaterMs < WATER_TEMP_PERIOD_MS) return;
  lastWaterMs = now;
  float t = readWaterRaw();
  if (!isnan(t) && waterCount < ANALOG_MAX_PER_CYCLE) waterBuf[waterCount++] = t;
  waterTempSensor.requestTemperatures();
}

// DFRobot-style TDS conversion from volts, compensated to 25 C with the water temperature.
// Calibrate against a known TDS solution before trusting the ppm numbers.
static float tdsPpmFromVolts(float volts, float waterTempC) {
  float tempC = isnan(waterTempC) ? 25.0f : waterTempC;
  float compensation = 1.0f + 0.02f * (tempC - 25.0f);
  float v = volts / compensation;
  float ppm = (133.42f * v * v * v - 255.86f * v * v + 857.39f * v) * 0.5f;
  return (ppm < 0) ? 0 : ppm;
}

// Rough Li-ion percentage from the resting voltage of one cell
static float liIonPercent(float cellV) {
  static const float V[] = {4.20f, 4.00f, 3.85f, 3.75f, 3.65f, 3.55f, 3.45f, 3.30f, 3.00f};
  static const float P[] = {100,   90,    75,    60,    40,    20,    10,    5,     0};
  if (cellV >= V[0]) return 100;
  for (int i = 0; i < 8; i++) {
    if (cellV >= V[i + 1]) {
      return P[i + 1] + (cellV - V[i + 1]) / (V[i] - V[i + 1]) * (P[i] - P[i + 1]);
    }
  }
  return 0;
}

// ---------- sampling window ----------

// Analog channels and the INA219 are sampled every ANALOG_SAMPLE_MS while the window is open.
// The buffers hold the current cycle; they are cleared when the record is built.
static float battBuf[ANALOG_MAX_PER_CYCLE];
static float levelBuf[ANALOG_MAX_PER_CYCLE];
static float tdsBuf[ANALOG_MAX_PER_CYCLE];
static float solarVBuf[ANALOG_MAX_PER_CYCLE];
static float solarABuf[ANALOG_MAX_PER_CYCLE];
static float solarWBuf[ANALOG_MAX_PER_CYCLE];
static int analogCount = 0;

// Average of ANALOG_READS_PER_SAMPLE reads of one pin. The first read after the ADC switches to this pin
// is dropped: the input needs a moment to settle, so that value is stale.
static float readMvAvg(uint8_t pin) {
  analogReadMilliVolts(pin);
  uint32_t sum = 0;
  for (int i = 0; i < ANALOG_READS_PER_SAMPLE; i++) sum += analogReadMilliVolts(pin);
  return (float)sum / ANALOG_READS_PER_SAMPLE;
}

static void sampleStep() {
  if (analogCount >= ANALOG_MAX_PER_CYCLE) return;
  battBuf[analogCount]  = readMvAvg(BATT_PIN);
  levelBuf[analogCount] = readMvAvg(WATER_LEVEL_PIN);
  tdsBuf[analogCount]   = readMvAvg(TDS_PIN);
  if (solarOk) {
    solarVBuf[analogCount] = solarIna.getBusVoltage_V();
    solarABuf[analogCount] = solarIna.getCurrent_mA() / 1000.0f;
    solarWBuf[analogCount] = solarIna.getPower_mW() / 1000.0f;
  }
  analogCount++;
}

// Estimate of one channel over this cycle's samples (interquartile mean). NaN if there are none.
static float analogEstimate(const float *buf) {
  static float tmp[ANALOG_MAX_PER_CYCLE];
  if (analogCount <= 0) return NAN;
  for (int i = 0; i < analogCount; i++) tmp[i] = buf[i];
  return interquartileMean(tmp, analogCount);
}

// DHT22 in the window: a failed read is retried after DHT_RETRY_GAP_MS, up to DHT_MAX_ATTEMPTS.
static float dhtTemp = NAN;
static float dhtHum = NAN;
static int dhtLevel = 0;               // camera level the valid DHT reading was taken at
static int dhtAttempts = 0;
static unsigned long dhtLastMs = 0;

static void dhtService(unsigned long now) {
  if (!isnan(dhtTemp) || dhtAttempts >= DHT_MAX_ATTEMPTS) return;   // done, or gave up this cycle
  if (dhtAttempts > 0 && now - dhtLastMs < DHT_RETRY_GAP_MS) return;
  int lvl = motorLevel();
  if (lvl == 0) return;                // air reading only at a camera level
  dhtAttempts++;
  dhtLastMs = now;
  float t = inRange(dht.readTemperature(false, true), -40.0f, 80.0f);   // forced read
  float h = inRange(dht.readHumidity(), 0.0f, 100.0f);                  // same read (cached)
  if (!isnan(t) && !isnan(h)) {
    dhtTemp = t;
    dhtHum = h;
    dhtLevel = lvl;
  }
}

// Start of a cycle: clear the window buffers and the DHT state.
static void beginCycle() {
  cycleStartMs = millis();
  analogCount = 0;
  waterCount = 0;
  lastWaterMs = 0;
  dhtTemp = NAN;
  dhtHum = NAN;
  dhtLevel = 0;
  dhtAttempts = 0;
  lastSampleMs = 0;
}

// Sensor power and the sampling window, timed from the last record tick. Called every loop.
static void sensorAndWindowService(unsigned long now) {
  unsigned long phase = now - cycleStartMs;

  bool powerWanted = phase >= SENSOR_POWER_ON_MS && phase < SAMPLE_PERIOD_MS;
  if (powerWanted != sensorPowerOn) {
    sensorPowerOn = powerWanted;
    digitalWrite(SENSOR_POWER_PIN, powerWanted ? SENSOR_POWER_ON_LEVEL : !SENSOR_POWER_ON_LEVEL);
  }

  bool inWindow = phase >= SAMPLE_PERIOD_MS - ANALOG_WINDOW_MS && phase < SAMPLE_PERIOD_MS;
  if (!inWindow) return;
  if (now - lastSampleMs >= ANALOG_SAMPLE_MS) {
    lastSampleMs = now;
    sampleStep();
  }
  waterTempService(now);
  dhtService(now);
}

// ---------- motor (unchanged) ----------

// Ask the VM for the next motor command and report position, endstops and button state.
// A command is executed once per id, so an old command is never repeated after a reboot.
static void pollMotorServer() {
  int top = dbTop.stable;
  int bottom = dbBottom.stable;
  int btn = (ESTOP_ENABLED && digitalRead(ESTOP_PIN) == ESTOP_PRESSED_LEVEL) ? 1 : 0;

  String url = String(MOTOR_POLL_URL) + "?pos_mm=" + String(motorPositionMm(), 1) +
               "&top=" + (int)top + "&bottom=" + (int)bottom + "&btn=" + btn +
               "&moving=" + (motorIsMoving() ? 1 : 0) +
               "&homed=" + (motorIsHomed() ? 1 : 0);

  HTTPClient http;
  http.begin(url);
  http.setTimeout(2000);
  http.addHeader("x-api-key", API_KEY);
  int code = http.GET();

  if (code == 200) {
    JsonDocument doc;
    if (deserializeJson(doc, http.getString()) == DeserializationError::Ok) {
      bool estop = (doc["estop"] | false) || btn == 1;
      motorSetEstop(estop);

      static long lastId = -1;
      long id = doc["id"] | 0L;
      const char *cmd = doc["cmd"] | "none";

      if (lastId < 0) {
        lastId = id;                    // first poll after boot: adopt the id, run nothing
      } else if (id != lastId) {
        lastId = id;
        if (strcmp(cmd, "up10") == 0)        motorRequestMove(+MOVE_STEP_MM);
        else if (strcmp(cmd, "down10") == 0) motorRequestMove(-MOVE_STEP_MM);
        else if (strcmp(cmd, "stop") == 0)   motorStop();
        else if (strcmp(cmd, "zero") == 0)   motorSetZeroHere();
        else if (strcmp(cmd, "level1") == 0) motorGoToLevel(1);   // demonstration: refused if not homed or busy
        else if (strcmp(cmd, "level2") == 0) motorGoToLevel(2);
        else if (strcmp(cmd, "level3") == 0) motorGoToLevel(3);
        Serial.printf("motor command: %s\n", cmd);
      }
    }
  } else {
    // Poll failures repeat every 300 ms; log them at the same rate as the sensor readings.
    static unsigned long lastFailLog = 0;
    static int failCount = 0;
    failCount++;
    unsigned long nowMs = millis();
    if (lastFailLog == 0 || nowMs - lastFailLog >= SAMPLE_PERIOD_MS) {
      Serial.printf("motor poll failed %d time(s) in last %lu s: last HTTP %d\n",
                    failCount, SAMPLE_PERIOD_MS / 1000UL, code);
      lastFailLog = nowMs;
      failCount = 0;
    }
  }
  http.end();
}

// ---------- record ----------

// Build one record from the window's medians and the cached readings. Alerts for missing values are sent here.
static Reading buildRecord(uint32_t ts) {
  Reading r;
  r.ts = ts;

  // Air temperature / humidity: the window reading, only if it was taken at the camera's current level
  r.level = motorLevel();               // 1..3, or 0 = base / between levels / moving / not homed
  if (r.level > 0 && dhtLevel == r.level) {
    r.airTemp  = dhtTemp;
    r.humidity = dhtHum;
  } else {
    r.airTemp = r.humidity = NAN;
  }

  r.waterTemp = waterEstimate();
  r.solarVolt = solarOk ? inRange(analogEstimate(solarVBuf), 0.0f, 32.0f) : NAN;
  r.solarAmp  = solarOk ? inRange(analogEstimate(solarABuf), -2.0f, 2.0f) : NAN;
  r.solarWatt = solarOk ? inRange(analogEstimate(solarWBuf), 0.0f, 64.0f) : NAN;

  r.endTop = (float)dbTop.stable;
  r.endBottom = (float)dbBottom.stable;
  r.leadMm = motorPositionMm();

  // Analog sensors: interquartile mean of this cycle's window samples
  r.levelMv = inRange(analogEstimate(levelBuf), 0.0f, 3300.0f);
  float tdsVolts = analogEstimate(tdsBuf) / 1000.0f;
  r.tds = inRange(tdsPpmFromVolts(tdsVolts, r.waterTemp), 0.0f, 5000.0f);

  // Battery: pack V = pin V * (R_top + R_bottom) / R_bottom, times the calibration factor
  float pinV = analogEstimate(battBuf) / 1000.0f;
  r.battVolt = NAN;
  r.battPct = NAN;
  if (isnan(pinV)) {                  // no samples this cycle (e.g. just booted)
    Serial.println("battery      : no samples this cycle");
  } else if (pinV < 0.05f) {          // nothing connected
    alertNow("battery", "no voltage on battery ADC pin");
  } else if (pinV > 3.1f) {           // would saturate the ADC: wrong divider or battery too high
    Serial.printf("battery      : ADC input %.2f V too high, check divider\n", pinV);
    alertNow("battery", "ADC input over 3.1 V, check the voltage divider");
  } else {
    float packV = pinV * (BATT_R_TOP_OHM + BATT_R_BOT_OHM) / BATT_R_BOT_OHM * BATT_CAL_SCALE;
    r.battVolt = inRange(packV, 0.0f, 4.5f * BATT_CELLS);
    if (!isnan(r.battVolt)) r.battPct = liIonPercent(r.battVolt / BATT_CELLS);
  }

  if (r.level > 0) {                    // no alert at base: the air reading is not expected there
    alertIfMissing("temperature", r.airTemp);
    alertIfMissing("humidity", r.humidity);
  }
  alertIfMissing("water_temp", r.waterTemp);

  Serial.printf("[%lu] samples %d | batt %.2f V %.0f%% | solar %.2f V %.2f A %.2f W | air %.1f C %.0f%% | "
                "water %.1f C | level %.0f mV | tds %.0f ppm | lead %.1f mm\n",
                (unsigned long)ts, analogCount, r.battVolt, r.battPct, r.solarVolt, r.solarAmp, r.solarWatt,
                r.airTemp, r.humidity, r.waterTemp, r.levelMv, r.tds, r.leadMm);
  return r;
}

// Called every SAMPLE_PERIOD_MS: build the record, start the next cycle, buffer the record, upload.
static void recordTick() {
  Reading r = buildRecord(nowEpoch());
  beginCycle();
  ringPush(r);
  if (uploadTaskHandle) xTaskNotifyGive(uploadTaskHandle);   // upload task sends it; this returns at once
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== G.R.O.O.T. sensor node ===");

  configurePower();

  bootCount = loadBootCount();
  Serial.printf("Boot #%lu, reset reason %d\n", (unsigned long)bootCount, (int)esp_reset_reason());

  ringInit();

  pinMode(SENSOR_POWER_PIN, OUTPUT);
  digitalWrite(SENSOR_POWER_PIN, !SENSOR_POWER_ON_LEVEL);   // TDS + water level off until their window

  dht.begin();

  Wire.begin(I2C_SDA, I2C_SCL);

  solarOk = solarIna.begin(&Wire);
  if (solarOk) solarIna.setCalibration_32V_2A();   // up to 2 A, 32 V range
  else Serial.println("INA219: not found (check SDA/SCL, VCC, address)");

  waterTempSensor.begin();
  waterTempSensor.setWaitForConversion(false);     // conversions run in the background
  waterTempSensor.requestTemperatures();           // first conversion, so the first record has a value
  Serial.printf("DS18B20: %d device(s) found\n", waterTempSensor.getDeviceCount());

  analogSetPinAttenuation(TDS_PIN, ADC_11db);          // 0 - ~3.1 V range
  analogSetPinAttenuation(WATER_LEVEL_PIN, ADC_11db);
  analogSetPinAttenuation(BATT_PIN, ADC_11db);

  pinMode(ENDSTOP_TOP_PIN, INPUT_PULLUP);
  pinMode(ENDSTOP_BOTTOM_PIN, INPUT_PULLUP);
  dbTop.stable = dbTop.candidate = (int)readEndstop(ENDSTOP_TOP_PIN);
  dbBottom.stable = dbBottom.candidate = (int)readEndstop(ENDSTOP_BOTTOM_PIN);
  lastEndstopTop = dbTop.stable;
  lastEndstopBottom = dbBottom.stable;
  Serial.printf("Endstop initial state: top=%d bottom=%d\n", lastEndstopTop, lastEndstopBottom);

  wifiStart();

  motorInit();

  pumpInit();                       // pump starts off

  // Network work runs in its own task on core 0, so sampling on core 1 never waits on HTTP
  alertQueue = xQueueCreate(8, sizeof(AlertMsg));
  xTaskCreatePinnedToCore(uploadTask, "upload", 12288, nullptr, 1, &uploadTaskHandle, 0);

  nextTickMs = millis() + 5000UL;   // first record a few seconds after boot; aligned once NTP syncs
  beginCycle();
}

// ---------- serial pump entry ----------

// Pump speed typed as "P" + digits + Enter (e.g. "P60"). Digits are not motor commands while typing.
static bool pumpEntry = false;
static char pumpBuf[8];
static uint8_t pumpLen = 0;

static void pumpEntryChar(char c) {
  if (c == '\n' || c == '\r') {
    if (pumpLen > 0) {
      pumpBuf[pumpLen] = '\0';
      pumpSetPercent(atoi(pumpBuf));
    } else {
      Serial.println("pump: no value (example: P60 then Enter)");
    }
    pumpEntry = false;
    pumpLen = 0;
  } else if (c >= '0' && c <= '9' && pumpLen < sizeof(pumpBuf) - 1) {
    pumpBuf[pumpLen++] = c;
  } else {
    pumpEntry = false;
    pumpLen = 0;
    Serial.println("pump: cancelled (only digits allowed)");
  }
}

void loop() {
  esp_task_wdt_reset();

  // Serial test commands, for bench testing without the VM:
  //   h = home (go down to the bottom switch = 0 mm), must be done after every boot
  //   1 / 2 / 3 = go to level 1 / 2 / 3
  //   a = run the sequence level 1 -> 2 -> 3 -> 1 (dwell at each level)
  //   u = up 10 cm, d = down 10 cm, s = stop (also cancels the sequence), p = print position
  //   Pump: o = on 100 %, f = off, + / - = 10 % faster / slower, P<0-100> then Enter = set speed
  while (Serial.available()) {
    char c = Serial.read();
    if (pumpEntry) { pumpEntryChar(c); continue; }
    if (c == 'P') {
      pumpEntry = true;
      pumpLen = 0;
      Serial.println("pump: type a speed 0-100, then Enter");
    }
    else if (c == 'o') pumpSetPercent(100);
    else if (c == 'f') pumpSetPercent(0);
    else if (c == '+') pumpSetPercent(pumpGetPercent() + 10);
    else if (c == '-') pumpSetPercent(pumpGetPercent() - 10);
    else if (c == 'u')      Serial.println(motorRequestMove(+MOVE_STEP_MM) ? "test: up 10 cm" : "test: refused (home first, or still moving)");
    else if (c == 'd') Serial.println(motorRequestMove(-MOVE_STEP_MM) ? "test: down 10 cm" : "test: refused (home first, or still moving)");
    else if (c == 's') { motorStop(); Serial.println("test: stop"); }
    else if (c == 'h') Serial.println(motorHome() ? "test: homing, going down to the bottom switch" : "test: home refused (busy or e-stop)");
    else if (c == '1' || c == '2' || c == '3') {
      int level = c - '0';
      Serial.println(motorGoToLevel(level) ? "test: moving to level" : "test: refused (home first, or busy)");
    }
    else if (c == 'a') motorStartSequence();
    else if (c == 'p') {
      Serial.printf("test: pos %.1f mm, homed %d, moving %d, endstop top %d bottom %d, estop pin %s\n",
                    motorPositionMm(), motorIsHomed() ? 1 : 0, motorIsMoving() ? 1 : 0,
                    (int)readEndstop(ENDSTOP_TOP_PIN), (int)readEndstop(ENDSTOP_BOTTOM_PIN),
                    !ESTOP_ENABLED ? "disabled" :
                    (digitalRead(ESTOP_PIN) == ESTOP_PRESSED_LEVEL ? "PRESSED" : "released"));
    }
  }

  motorService();   // level sequence and homing messages

  // Debounced endstops: a change is printed and latched once the switch has settled
  endstopService();
  if (dbTop.stable != lastEndstopTop) {
    lastEndstopTop = dbTop.stable;
    if (lastEndstopTop == 1) limitTopHit = true;
    Serial.printf("Endstop TOP changed -> %d\n", lastEndstopTop);
  }
  if (dbBottom.stable != lastEndstopBottom) {
    lastEndstopBottom = dbBottom.stable;
    if (lastEndstopBottom == 1) limitBottomHit = true;
    Serial.printf("Endstop BOTTOM changed -> %d\n", lastEndstopBottom);
  }

  wifiService();

  unsigned long now = millis();
  if (MOTOR_POLL_ENABLED && online()) {
    static unsigned long lastPoll = 0;
    if (now - lastPoll >= MOTOR_POLL_MS) {
      lastPoll = now;
      pollMotorServer();
    }
  }

  // Align the record ticks to the real clock once NTP has synced
  if (!tickAligned && timeValid()) {
    unsigned long secsToTick = SAMPLE_PERIOD_MS / 1000UL - (time(nullptr) % (SAMPLE_PERIOD_MS / 1000UL));
    nextTickMs = millis() + secsToTick * 1000UL;
    bootEpoch = (uint32_t)(time(nullptr) - millis() / 1000UL);
    tickAligned = true;
  }

  // Sensor power and the sampling window
  sensorAndWindowService(now);

  if ((long)(millis() - nextTickMs) >= 0) {
    nextTickMs += SAMPLE_PERIOD_MS;
    // If we fell far behind (long WiFi stall), skip ahead instead of firing several ticks at once
    if ((long)(millis() - nextTickMs) > (long)SAMPLE_PERIOD_MS) nextTickMs = millis() + SAMPLE_PERIOD_MS;
    recordTick();
  }
}
