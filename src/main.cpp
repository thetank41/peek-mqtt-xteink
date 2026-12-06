// peek-mqtt — Xteink X3 companion firmware.
//
// Boot into app1 (CrossPoint stays untouched in app0). Join Wi-Fi, connect to
// an MQTT broker, subscribe to a topic. Every message is rendered centered on
// the display and promoted to a ghost-scrub refresh every DIRTY_LIMIT frames.
// Long-hold POWER (1500 ms) reboots back into CrossPoint.
//
// Panel driver, LUTs, pin map, button ladder and bitmap font are the
// PapyriX-derived set lifted via jalfern/xteink-blackjack — see NOTICE.md.

#include <Arduino.h>
#include <string.h>
#include <string>
#include <vector>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <WiFi.h>
#include <PubSubClient.h>

#include "panel.h"
#include "gfx.h"
#include "input.h"

using namespace epd;
using keys::Key;

// ---- build-time config ------------------------------------------------------
#ifndef PEEK_WIFI_SSID
#define PEEK_WIFI_SSID      "GreenNet"
#endif
#ifndef PEEK_WIFI_PASS
#define PEEK_WIFI_PASS      ""
#endif
#ifndef PEEK_MQTT_HOST
#define PEEK_MQTT_HOST      "broker.hivemq.com"
#endif
#ifndef PEEK_MQTT_PORT
#define PEEK_MQTT_PORT      1883
#endif
#ifndef PEEK_MQTT_TOPIC
#define PEEK_MQTT_TOPIC     "peek/text/thetank41"
#endif
// Raw 1-bit framebuffer topic: payload is exactly 52272 bytes
// (792*528/8 = PHYS_W * PHYS_H / 8), MSB-first, byte N is 8 pixels of
// physical row (N / 99), starting at physical column (N % 99) * 8.
// 0 = black, 1 = white.
#ifndef PEEK_MQTT_RAW_TOPIC
#define PEEK_MQTT_RAW_TOPIC "peek/raw/thetank41"
#endif
#ifndef PEEK_MQTT_CLIENT_ID
#define PEEK_MQTT_CLIENT_ID "xteink-peek-01"
#endif

// ---- escape hatch: long-hold POWER -> boot back to app0 (CrossPoint) --------

static void quitToReader() {
  const esp_partition_t* app0 = esp_ota_get_next_update_partition(NULL);
  if (app0 && strcmp(app0->label, "app0") == 0) {
    Serial.println("[peek] POWER held: rebooting to app0 (CrossPoint)");
    epd::deepSleep();
    esp_ota_set_boot_partition(app0);
    esp_restart();
  }
  Serial.println("[peek] POWER held but app0 not found - staying");
}

// ---- refresh cadence --------------------------------------------------------
// jalfern/xteink-blackjack showFast() pattern: scrub every DIRTY_LIMIT fast
// refreshes to clear accumulated ghosting. Panel API already exposes the
// counter.
static void showFast() {
  if (epd::g_dirty >= DIRTY_LIMIT) refreshHalf();
  else                             refreshFast();
}

// ---- render -----------------------------------------------------------------
// Portrait: W=528, H=792 (see panel.h). Center a single answer line, wrap long
// words across rows, pick the biggest font that fits. Simpler than word
// shaping — the AI's answers are rarely more than a short phrase.

static constexpr int SIDE_MARGIN = 20;

static int pickFont(const char* s) {
  const int maxW = W - 2 * SIDE_MARGIN;
  if (gfx::textW(s, F_HUGE) <= maxW) return F_HUGE;
  if (gfx::textW(s, F_BIG)  <= maxW) return F_BIG;
  if (gfx::textW(s, F_MED)  <= maxW) return F_MED;
  return F_SMALL;
}

static void renderCentered(const std::string& text) {
  clear(true);

  // Pass 1: try each font from biggest to smallest; pick the biggest where
  // every space-delimited word fits the line width.
  int font = F_HUGE;
  for (; font >= F_SMALL; font--) {
    bool fits = true;
    size_t i = 0;
    while (i < text.size()) {
      size_t j = text.find_first_of(" \n", i);
      if (j == std::string::npos) j = text.size();
      std::string word = text.substr(i, j - i);
      if (gfx::textW(word.c_str(), font) > W - 2 * SIDE_MARGIN) { fits = false; break; }
      i = j + 1;
    }
    if (fits) break;
  }
  if (font < F_SMALL) font = F_SMALL;
  Serial.printf("[render] font=%d (0=SMALL 1=MED 2=BIG 3=HUGE) text='%s'\n", font, text.c_str());

  // Pass 2: greedy wrap at the chosen size.
  std::vector<std::string> lines;
  std::string line;
  const int maxW = W - 2 * SIDE_MARGIN;
  size_t i = 0;
  while (i < text.size()) {
    size_t j = text.find_first_of(" \n", i);
    char sep = (j < text.size()) ? text[j] : '\0';
    if (j == std::string::npos) j = text.size();
    std::string word = text.substr(i, j - i);
    std::string cand = line.empty() ? word : line + " " + word;
    if (gfx::textW(cand.c_str(), font) <= maxW) line = cand;
    else { if (!line.empty()) lines.push_back(line); line = word; }
    if (sep == '\n') { lines.push_back(line); line.clear(); }
    i = j + 1;
  }
  if (!line.empty()) lines.push_back(line);

  // Generous line spacing — 1.6× cell height reads much better than 1.25×.
  const int lineH = gfx::fontH(font) * 8 / 5;
  int y = (H - (int)lines.size() * lineH) / 2;
  Serial.printf("[render] %d lines at font cellH=%d lineH=%d start y=%d\n",
                (int)lines.size(), gfx::fontH(font), lineH, y);
  for (const auto& ln : lines) {
    int w = gfx::textW(ln.c_str(), font);
    Serial.printf("[render]   \"%s\" textW=%d at y=%d\n", ln.c_str(), w, y);
    gfx::textC(y, ln.c_str(), font);
    y += lineH;
  }
  // First render after boot has no "previous frame" baseline for FAST_REFRESH,
  // so lines look washed out. Force a full refresh when the dirty counter
  // suggests we just came from a scrub too.
  refreshFull();
}

// ---- WiFi + MQTT ------------------------------------------------------------
WiFiClient netClient;
PubSubClient mqtt(netClient);

static volatile bool pendingRender = false;
static volatile bool pendingRaw    = false;
static std::string  pendingText;
// Raw framebuffer staging. Panel is 792x528 = 52272 bytes, 1 bpp MSB-first,
// 1=white. PC pre-renders with Pillow at TTF quality and publishes the raw
// bytes to PEEK_MQTT_RAW_TOPIC.
static uint8_t      pendingFbBuf[epd::FB_SIZE];
static size_t       pendingFbLen = 0;

static void onMqtt(char* topic, byte* payload, unsigned int len) {
  if (strcmp(topic, PEEK_MQTT_RAW_TOPIC) == 0) {
    if (len != epd::FB_SIZE) {
      Serial.printf("[mqtt raw] bad length %u (need %u) - dropping\n",
                    len, (unsigned)epd::FB_SIZE);
      return;
    }
    memcpy(pendingFbBuf, payload, epd::FB_SIZE);
    pendingFbLen = len;
    pendingRaw = true;
    Serial.printf("[mqtt raw] %u bytes queued\n", len);
  } else {
    pendingText.assign((const char*)payload, len);
    pendingRender = true;
  }
}

static void showStatus(const char* msg) {
  clear(true);
  gfx::textC(H / 2 - gfx::fontH(F_BIG) / 2, msg, F_BIG);
  refreshFull();   // full the first few boot screens so they look crisp
}

static void connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(PEEK_WIFI_SSID, PEEK_WIFI_PASS);
  Serial.printf("[wifi] joining %s", PEEK_WIFI_SSID);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 30000) {
    delay(300); Serial.print(".");
    if (keys::powerHeldFor(1500)) { quitToReader(); return; }
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED)
    Serial.printf("[wifi] ok  ip=%s\n", WiFi.localIP().toString().c_str());
}

static void connectMqtt() {
  while (!mqtt.connected()) {
    Serial.printf("[mqtt] connecting %s:%d as %s ...", PEEK_MQTT_HOST, PEEK_MQTT_PORT, PEEK_MQTT_CLIENT_ID);
    if (mqtt.connect(PEEK_MQTT_CLIENT_ID)) {
      Serial.println(" ok");
      mqtt.subscribe(PEEK_MQTT_TOPIC);
      mqtt.subscribe(PEEK_MQTT_RAW_TOPIC);
      Serial.printf("[mqtt] subscribed %s and %s\n",
                    PEEK_MQTT_TOPIC, PEEK_MQTT_RAW_TOPIC);
    } else {
      Serial.printf(" fail rc=%d\n", mqtt.state());
      for (int i = 0; i < 30; i++) {
        if (keys::powerHeldFor(1500)) { quitToReader(); return; }
        delay(100);
      }
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n[peek-mqtt] boot");
  // Tell the bootloader we booted OK so it doesn't 3-strike-rollback us while
  // we're debugging. Default arduino-esp32 does this at app_main, but we want
  // it as early as possible in case panel init hangs.
  esp_ota_mark_app_valid_cancel_rollback();
  Serial.println("[peek-mqtt] marked valid, will not rollback");
  delay(100);

  Serial.println("[peek-mqtt] keys::begin()");
  keys::begin();
  Serial.println("[peek-mqtt] epd::begin()");
  epd::begin();
  Serial.println("[peek-mqtt] epd ok -- showing status");
  showStatus("peek.mqtt");

  connectWifi();
  showStatus(WiFi.status() == WL_CONNECTED ? "wifi ok" : "wifi FAILED");

  mqtt.setServer(PEEK_MQTT_HOST, PEEK_MQTT_PORT);
  mqtt.setCallback(onMqtt);
  // 52272 raw framebuffer bytes + MQTT headers + topic. Try biggest first;
  // PubSubClient mallocs on setBufferSize, so on ESP32-C3 OOM is real.
  for (uint32_t sz : {65536u, 56000u, 53000u}) {
    if (mqtt.setBufferSize(sz)) {
      Serial.printf("[mqtt] bufferSize = %u ok  heap free=%u\n", sz, ESP.getFreeHeap());
      break;
    }
    Serial.printf("[mqtt] bufferSize(%u) FAILED  heap free=%u\n", sz, ESP.getFreeHeap());
  }
  connectMqtt();

  showStatus("ready");
}

void loop() {
  if (keys::powerHeldFor(1500)) { quitToReader(); return; }

  if (WiFi.status() != WL_CONNECTED) { connectWifi(); return; }
  if (!mqtt.connected()) connectMqtt();
  mqtt.loop();

  if (pendingRaw) {
    pendingRaw = false;
    // Blit the PC-rendered framebuffer in and force a full refresh for the
    // cleanest paint. The PC produces exactly what the panel wants, in
    // physical-row MSB-first order; no on-device font engine involved.
    memcpy(epd::fb(), pendingFbBuf, epd::FB_SIZE);
    epd::refreshFull();
    Serial.println("[peek] rendered raw framebuffer");
  } else if (pendingRender) {
    pendingRender = false;
    renderCentered(pendingText);
  }
  delay(20);
}
