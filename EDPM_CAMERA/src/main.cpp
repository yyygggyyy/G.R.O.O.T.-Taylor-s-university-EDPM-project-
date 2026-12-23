// AI Thinker ESP32-CAM (OV3660): takes a JPEG every few seconds and POSTs it to the server.
// Photos only (no live stream). Frames are never stored on the board.

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include "esp_camera.h"

// ======================= SETTINGS =======================
// Wi-Fi: university WPA2-Enterprise (PEAP / MSCHAPv2)
#define WIFI_SSID               "Taylors Student"
#define WIFI_EAP_IDENTITY       "0378300"
#define WIFI_EAP_USERNAME       "0378300"
#define WIFI_EAP_PASSWORD       "RCzIkPlW"
#define WIFI_CONNECT_TIMEOUT_MS 20000UL

// Server (FastAPI on the VM). Upload endpoint: POST /upload?level=<1|2|3>
#define SERVER_BASE_URL         "http://groot-g8.malaysiawest.cloudapp.azure.com:8000"
#define GROOT_API_KEY           "sbYDk4lK5NWfYLjhg7HCQtIt8mZXQf33F5pj-4CJHs0"   // MUST match GROOT_API_KEY on the server
#define HTTP_TIMEOUT_MS         10000

// Lead-screw level the camera is at: 1 = bottom, 2 = middle, 3 = top.
// Constant for now (1). Replace getCurrentLevel() with the real sensor reading later.
#define CURRENT_LEVEL           1

// Timing
#define CAPTURE_INTERVAL_MS     5000UL   // one photo every 5 seconds
#define RETRY_DELAY_MS          2000UL   // after a failed POST, wait this long before the next try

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

static unsigned long lastCaptureMs = 0;
static unsigned long nextDelayMs = 0;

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

// Joins the WPA2-Enterprise network. Retries until connected.
static void wifiConnect() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  while (WiFi.status() != WL_CONNECTED) {
    Serial.printf("WiFi: connecting to '%s'\n", WIFI_SSID);
    WiFi.begin(WIFI_SSID, WPA2_AUTH_PEAP, WIFI_EAP_IDENTITY, WIFI_EAP_USERNAME, WIFI_EAP_PASSWORD);
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_CONNECT_TIMEOUT_MS) {
      delay(250);
    }
    if (WiFi.status() != WL_CONNECTED) {
      Serial.printf("WiFi failed (status %d), retrying\n", WiFi.status());
      WiFi.disconnect(true);
      delay(2000);
    }
  }
  Serial.printf("WiFi up, IP %s\n", WiFi.localIP().toString().c_str());
}

// Captures one JPEG and POSTs it to /upload?level=N.
// Returns true on HTTP 200. The frame buffer is returned on every path.
static bool capturePhotoAndUpload() {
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

  int level = getCurrentLevel();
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

  Serial.printf("POST /upload?level=%d (%u bytes) -> HTTP %d, body: %s\n",
                level, (unsigned)sent, code, body.c_str());
  return code == 200;
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  if (!cameraInit()) {
    Serial.println("Halting: camera init failed. Fix it and press RESET.");
    while (true) delay(1000);
  }
  wifiConnect();
  lastCaptureMs = millis();
  nextDelayMs = 0;   // first photo right away
}

void loop() {
  // Keep Wi-Fi up; reconnect if it dropped.
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi lost, reconnecting");
    wifiConnect();
  }

  if (millis() - lastCaptureMs < nextDelayMs) {
    delay(10);
    return;
  }
  lastCaptureMs = millis();

  bool ok = capturePhotoAndUpload();
  nextDelayMs = ok ? CAPTURE_INTERVAL_MS : RETRY_DELAY_MS;
  if (!ok) Serial.println("Upload failed, will retry");
}
