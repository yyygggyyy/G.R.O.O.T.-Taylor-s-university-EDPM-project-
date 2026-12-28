// AI Thinker ESP32-CAM (OV3660): takes a JPEG every few seconds and POSTs it to the server.
// Photos only (no live stream). Frames are never stored on the board.
//
// Power plan: Wi-Fi stays connected all the time (so the server can always reach the board
// through its polls) in the deepest Wi-Fi modem sleep the chip allows, at 80 MHz (the lowest
// speed Wi-Fi supports). The camera sensor is powered down unless the dashboard Start button
// is pressed. The board asks the server every POLL_INTERVAL_MS whether to capture; while capturing,
// one photo every CAPTURE_INTERVAL_MS. Each upload reply also says whether to continue.

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include "esp_camera.h"
#include "esp_wifi.h"

// ======================= SETTINGS =======================
// Wi-Fi: university WPA2-Enterprise (PEAP / MSCHAPv2)
#define WIFI_SSID               "Taylors Student"
#define WIFI_EAP_IDENTITY       "0378300"
#define WIFI_EAP_USERNAME       "0378300"
#define WIFI_EAP_PASSWORD       "RCzIkPlW"
#define WIFI_CONNECT_TIMEOUT_MS 20000UL

// Server (FastAPI on the VM). Endpoints: POST /upload?level=<1|2|3>, GET /camera/poll
#define SERVER_BASE_URL         "http://groot-g8.malaysiawest.cloudapp.azure.com:8000"
#define GROOT_API_KEY           "sbYDk4lK5NWfYLjhg7HCQtIt8mZXQf33F5pj-4CJHs0"   // MUST match GROOT_API_KEY on the server
#define HTTP_TIMEOUT_MS         10000

// Lead-screw level the camera is at: 1 = bottom, 2 = middle, 3 = top.
// Constant for now (1). Replace getCurrentLevel() with the real sensor reading later.
#define CURRENT_LEVEL           1

// Timing
#define POLL_INTERVAL_MS        10000UL  // ask the server "capture?" this often (also detects Start)
#define CAPTURE_INTERVAL_MS     5000UL   // while capturing: one photo every 5 seconds
#define RETRY_DELAY_MS          2000UL   // after a failed POST, wait this long before the next try
#define MAX_FAILED_UPLOADS      5        // in a row: camera off until the server asks again
#define WIFI_RETRY_MS           30000UL  // while Wi-Fi is down, try again this often

// Camera
#define MAX_FRAME_BYTES         2000000  // server limit; larger frames are skipped
// ========================================================

// AI Thinker ESP32-CAM pin map
#define PWDN_GPIO_NUM   32
#define RESET_GPIO_NUM  -1
#define XCLK_GPIO_NUM    0
#define SIOD_GPIO_NUM   26
#define SIOC_GPIO_NUM   27
#define Y9_GPIO_NUM     35
#define Y8_GPIO_NUM     34
#define Y7_GPIO_NUM     39
#define Y6_GPIO_NUM     36
#define Y5_GPIO_NUM     21
#define Y4_GPIO_NUM     19
#define Y3_GPIO_NUM     18
#define Y2_GPIO_NUM      5
#define VSYNC_GPIO_NUM  25
#define HREF_GPIO_NUM   23
#define PCLK_GPIO_NUM   22

static bool cameraOn = false;
static int failedUploads = 0;
static unsigned long lastPollMs = 0;
static unsigned long lastCaptureMs = 0;
static unsigned long lastWifiTryMs = 0;

// Demonstration (set from the server's poll reply). While demoMode is on, the camera takes no
// photos on its own timer. It takes `shotsLeft` photos at `shotLevel` each time the server sends a new burst id.
static bool demoMode = false;
static long lastBurst = 0;
static int shotsLeft = 0;
static int shotLevel = CURRENT_LEVEL;

static int getCurrentLevel() {
  return CURRENT_LEVEL;   // TODO: read from the lead-screw sensor
}

static bool cameraInit() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;
  c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;
  c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;
  c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;
  c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM;
  c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM;
  c.pin_href = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM;
  c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM;
  c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.grab_mode = CAMERA_GRAB_LATEST;
  c.fb_count = 1;

  if (psramFound()) {
    c.frame_size = FRAMESIZE_VGA;        // 640x480
    c.jpeg_quality = 12;
    c.fb_location = CAMERA_FB_IN_PSRAM;
  } else {
    c.frame_size = FRAMESIZE_QVGA;       // no PSRAM: smaller frame
    c.jpeg_quality = 15;
    c.fb_location = CAMERA_FB_IN_DRAM;
  }

  esp_err_t err = esp_camera_init(&c);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x\n", err);
    return false;
  }
  Serial.println("Camera ready");
  return true;
}

static void cameraStart() {
  if (cameraOn) return;
  if (!cameraInit()) return;           // try again at the next poll
  cameraOn = true;
  failedUploads = 0;
  lastCaptureMs = millis() - CAPTURE_INTERVAL_MS;   // first photo right away
  Serial.println("Capturing: one photo every 5 s until Stop is pressed");
}

static void cameraStop() {
  if (!cameraOn) return;
  esp_camera_deinit();                 // sensor off, saves power
  cameraOn = false;
  Serial.println("Camera off");
}

// Joins the WPA2-Enterprise network once. Returns true when connected.
static bool wifiConnect() {
  WiFi.mode(WIFI_STA);
  Serial.printf("WiFi: connecting to '%s'\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WPA2_AUTH_PEAP, WIFI_EAP_IDENTITY, WIFI_EAP_USERNAME, WIFI_EAP_PASSWORD);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_CONNECT_TIMEOUT_MS) {
    delay(250);
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("WiFi failed (status %d)\n", WiFi.status());
    WiFi.disconnect(true);
    return false;
  }
  Serial.printf("WiFi up, IP %s\n", WiFi.localIP().toString().c_str());
  // Deepest modem sleep: the radio wakes only for beacons and when data is waiting.
  // Connection stays up, so the server can always reach the board through its polls.
  esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
  return true;
}

// Reads the number after "key": in the server reply. Returns def when the key is missing.
static long jsonLong(const String &s, const char *key, long def) {
  String k = String("\"") + key + "\":";
  int i = s.indexOf(k);
  if (i < 0) return def;
  return atol(s.c_str() + i + k.length());
}

// Asks the server whether the camera should be taking photos. Returns the HTTP code (negative = no connection).
// Also reads the demonstration fields: demo mode, and a new photo burst (burst id, shots, level).
static int pollCaptureWanted(bool &wanted) {
  HTTPClient http;
  http.begin(String(SERVER_BASE_URL) + "/camera/poll");
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("x-api-key", GROOT_API_KEY);
  int code = http.GET();
  if (code == 200) {
    String body = http.getString();
    wanted = body.indexOf("\"capture\":true") >= 0;
    demoMode = body.indexOf("\"demo\":true") >= 0;
    long burst = jsonLong(body, "burst", 0);
    if (burst > 0 && burst != lastBurst) {          // a new burst from the server: take its photos
      lastBurst = burst;
      shotsLeft = (int)jsonLong(body, "shots", 0);
      shotLevel = (int)jsonLong(body, "level", CURRENT_LEVEL);
      Serial.printf("demo: burst %ld, %d photos at level %d\n", burst, shotsLeft, shotLevel);
    }
  }
  http.end();
  return code;
}

// Captures one JPEG and POSTs it to /upload?level=N.
// Returns true on HTTP 200. wanted is set to false if the server's reply says Stop.
// The frame buffer is returned on every path.
static bool capturePhotoAndUpload(bool &wanted) {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("Capture failed");
    return false;
  }

  if (fb->len == 0 || fb->len > MAX_FRAME_BYTES) {
    Serial.printf("Frame size %u not allowed, skipped\n", (unsigned)fb->len);
    esp_camera_fb_return(fb);
    return false;
  }

  int level = demoMode ? shotLevel : getCurrentLevel();
  String url = String(SERVER_BASE_URL) + "/upload?level=" + String(level);

  HTTPClient http;
  http.begin(url);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "image/jpeg");
  http.addHeader("x-api-key", GROOT_API_KEY);
  int code = http.POST(fb->buf, fb->len);
  String body = (code > 0) ? http.getString() : String("(no response)");
  http.end();

  size_t sent = fb->len;
  esp_camera_fb_return(fb);

  if (body.indexOf("\"capture\":false") >= 0) wanted = false;   // Stop pressed on the dashboard

  Serial.printf("POST /upload?level=%d (%u bytes) -> HTTP %d, body: %s\n",
                level, (unsigned)sent, code, body.c_str());
  return code == 200;
}

void setup() {
  Serial.begin(115200);
  delay(500);
  setCpuFrequencyMhz(80);              // lowest clock Wi-Fi supports: less power
  wifiConnect();                        // loop() keeps retrying if this fails
  lastWifiTryMs = millis();
}

void loop() {
  unsigned long now = millis();

  // Keep Wi-Fi up; retry every WIFI_RETRY_MS while it is down.
  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastWifiTryMs >= WIFI_RETRY_MS) {
      lastWifiTryMs = now;
      cameraStop();                     // no server = no reason to run the camera
      wifiConnect();
    }
    delay(100);
    return;
  }

  // Ask the server whether to capture. Start/Stop from the dashboard take effect here.
  if (now - lastPollMs >= POLL_INTERVAL_MS) {
    lastPollMs = now;
    bool wanted = false;
    int code = pollCaptureWanted(wanted);
    if (code == 200) {
      if (wanted) cameraStart();
      else        cameraStop();
    } else {
      Serial.printf("Server poll failed (HTTP %d)\n", code);
    }
  }

  // While capturing: one photo every CAPTURE_INTERVAL_MS. In demo mode only while the server's burst has photos left.
  if (cameraOn && (!demoMode || shotsLeft > 0) && now - lastCaptureMs >= CAPTURE_INTERVAL_MS) {
    lastCaptureMs = now;
    bool wanted = true;
    bool ok = capturePhotoAndUpload(wanted);
    if (ok) {
      failedUploads = 0;
      if (demoMode) shotsLeft--;
    } else if (++failedUploads >= MAX_FAILED_UPLOADS) {
      Serial.println("Too many failed uploads, camera off until the server asks again");
      cameraStop();
    } else {
      lastCaptureMs = now - CAPTURE_INTERVAL_MS + RETRY_DELAY_MS;   // retry sooner after a failure
    }
    if (!wanted) cameraStop();          // server said Stop in the upload reply
  }

  delay(100);                           // let the Wi-Fi task run; the radio sleeps between beacons
}
