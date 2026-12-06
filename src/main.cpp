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
  if (epd::dirtyCount() >= DIRTY_LIMIT) refreshHalf();
  else                                  refreshFast();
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

  // Pass 1: find a font size where every space-delimited run fits.
  int font = F_HUGE;
  for (; font > F_SMALL; font--) {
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

  const int lineH = gfx::fontH(font) + gfx::fontH(font) / 4;
  int y = (H - (int)lines.size() * lineH) / 2;
  for (const auto& ln : lines) {
    gfx::textC(y, ln.c_str(), font);
    y += lineH;
  }
  showFast();
}

// ---- WiFi + MQTT ------------------------------------------------------------
WiFiClient netClient;
PubSubClient mqtt(netClient);

static volatile bool pendingRender = false;
static std::string  pendingText;

static void onMqtt(char*, byte* payload, unsigned int len) {
  pendingText.assign((const char*)payload, len);
  pendingRender = true;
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
      Serial.printf("[mqtt] subscribed %s\n", PEEK_MQTT_TOPIC);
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
  delay(200);
  Serial.println("\n[peek-mqtt] boot");

  keys::begin();
  epd::begin();
  showStatus("peek.mqtt");

  connectWifi();
  showStatus(WiFi.status() == WL_CONNECTED ? "wifi ok" : "wifi FAILED");

  mqtt.setServer(PEEK_MQTT_HOST, PEEK_MQTT_PORT);
  mqtt.setCallback(onMqtt);
  mqtt.setBufferSize(1024);
  connectMqtt();

  showStatus("ready");
}

void loop() {
  if (keys::powerHeldFor(1500)) { quitToReader(); return; }

  if (WiFi.status() != WL_CONNECTED) { connectWifi(); return; }
  if (!mqtt.connected()) connectMqtt();
  mqtt.loop();

  if (pendingRender) {
    pendingRender = false;
    renderCentered(pendingText);
  }
  delay(20);
}
