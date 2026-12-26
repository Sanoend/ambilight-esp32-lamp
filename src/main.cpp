// Standalone Ambilight lamp for ESP32 (ESP32-D0WDQ6) + WS2812B 8x8 (64 LEDs).
//
// The ESP32 polls the Philips TV directly over the LAN -- no PC bridge needed:
//   HTTPS GET https://<TV_HOST>:<TV_PORT>/6/ambilight/processed
// The TV uses a self-signed certificate and this is a read-only GET on the
// local network, so certificate validation is disabled (setInsecure()).
//
// Colour logic:
//   * take only the TOP Ambilight zones (11 zones on 70PUS8108/60: top 0..10);
//   * subtract the TV's black floor of 11 per channel (black screen is 11,11,11);
//   * equal-weight average the top zones, smooth the result over time;
//   * drive ALL 64 LEDs (8x8 matrix) with that single colour.
//
// Hardware:
//   DATA (DIN) <- GPIO16 through 330 Ohm (or via 74AHCT125 level shifter)
//   5V/GND of the matrix from a separate 5V PSU, GND common with ESP32
//
// Local config (Wi-Fi credentials, TV address): src/config.h (2.4 GHz only;
// copy src/config.example.h to src/config.h; never commit config.h).
//
// Serial (115200):
//   B <0-255>  brightness (stored in NVS)
//   T          wiring test pattern on/off (R/O/Y/G/C/B/M/W rows, dim->bright)
//   S          status

#include <Arduino.h>
#include <FastLED.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"

namespace {

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
constexpr uint8_t LED_PIN = 16;
constexpr int NUM_LEDS = 64;
constexpr uint8_t DEFAULT_BRIGHTNESS = 128;
constexpr const char *HOSTNAME = "ambilight-esp32";

constexpr const char *TV_PATH = "/6/ambilight/processed";
constexpr float SMOOTH_OLD = 0.35f;          // temporal smoothing weight of old frame
constexpr uint32_t TV_POLL_INTERVAL_MS = 50; // minimum gap after a successful poll
constexpr uint32_t TV_FRAME_TIMEOUT_MS = 2500;
constexpr uint32_t TV_CONNECT_TIMEOUT_MS = 1200;
constexpr uint16_t TV_READ_TIMEOUT_MS = 1500;
constexpr unsigned long TV_HANDSHAKE_TIMEOUT_S = 2;

constexpr uint32_t RECONNECT_INTERVAL_MS = 5000;
constexpr uint32_t STATS_INTERVAL_MS = 5000;

struct RGB {
  uint8_t r, g, b;
};

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
CRGB leds[NUM_LEDS];
WiFiClientSecure tlsClient;
HTTPClient httpClient;
Preferences prefs;

char cmdBuf[48];
uint8_t cmdLen = 0;

bool wifiUp = false;
bool mdnsUp = false;
bool testMode = false;
bool idleShown = false;
bool blinkOn = false;
bool haveTarget = false;   // smoothing state initialized
bool displaying = false;   // last poll succeeded recently; LEDs follow TV
bool fading = false;       // no frames for too long -> fade out
uint8_t brightness = DEFAULT_BRIGHTNESS;

float smoothR = 0.0f;
float smoothG = 0.0f;
float smoothB = 0.0f;
RGB lastTarget = {0, 0, 0};
RGB shownRgb = {0, 0, 0};

uint32_t lastReconnectMs = 0;
uint32_t nextPollMs = 0;
uint32_t lastGoodMs = 0;
uint32_t lastFadeMs = 0;
uint32_t lastBlinkMs = 0;
uint32_t flashUntil = 0;
uint32_t lastStatsMs = 0;
uint32_t lastElapsedMs = 0;

uint32_t okTotal = 0;
uint32_t failTotal = 0;
uint32_t okWindow = 0;
uint32_t failWindow = 0;
uint32_t failStreak = 0;
int lastZones = 0;

// ---------------------------------------------------------------------------
// JSON: average the TOP Ambilight zones
// ---------------------------------------------------------------------------
const char *skipWs(const char *p, const char *end) {
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
  return p;
}

// Parses the "top": { ... } object of /6/ambilight/processed, subtracts
// TV_BLACK_FLOOR from each channel and returns the equal-weight average RGB.
bool parseTopAverage(const char *json, size_t len, RGB &out, int &zones) {
  zones = 0;
  const char *end = json + len;
  const char *topBody = nullptr;

  // Locate the exact "top" key of layer1 (not "topology" etc.).
  const char *p = json;
  while (true) {
    p = strstr(p, "\"top\"");
    if (!p || p >= end) return false;
    const char *q = skipWs(p + 5, end);
    if (q < end && *q == ':') {
      q = skipWs(q + 1, end);
      if (q < end && *q == '{') {
        topBody = q + 1;
        break;
      }
    }
    p += 5;
  }

  // Find the matching closing brace of the top object.
  int depth = 1;
  bool inStr = false;
  bool esc = false;
  const char *q = topBody;
  while (q < end && depth > 0) {
    const char c = *q++;
    if (inStr) {
      if (esc) {
        esc = false;
      } else if (c == '\\') {
        esc = true;
      } else if (c == '"') {
        inStr = false;
      }
    } else {
      if (c == '"') inStr = true;
      else if (c == '{') depth++;
      else if (c == '}') depth--;
    }
  }
  if (depth != 0) return false;
  const char *topEnd = q - 1;

  // Walk key/value pairs; accumulate each zone's r/g/b numbers.
  int r = -1, g = -1, b = -1;
  int count = 0;
  long sumR = 0, sumG = 0, sumB = 0;

  p = topBody;
  while (p < topEnd) {
    while (p < topEnd && *p != '"') p++;
    if (p >= topEnd) break;
    p++;
    const char *key = p;
    while (p < topEnd && *p != '"') p++;
    if (p >= topEnd) break;
    const size_t keyLen = (size_t)(p - key);
    p++;  // closing quote

    p = skipWs(p, topEnd);
    if (p >= topEnd || *p != ':') continue;
    p = skipWs(p + 1, topEnd);
    if (p >= topEnd) break;

    if (keyLen == 1 && (key[0] == 'r' || key[0] == 'g' || key[0] == 'b')) {
      char *numEnd = nullptr;
      const long v = strtol(p, &numEnd, 10);
      if (numEnd == p) return false;
      p = numEnd;
      if (key[0] == 'r') r = (int)v;
      else if (key[0] == 'g') g = (int)v;
      else b = (int)v;

      if (r >= 0 && g >= 0 && b >= 0) {
        const int rr = max(0, r - (int)TV_BLACK_FLOOR);
        const int gg = max(0, g - (int)TV_BLACK_FLOOR);
        const int bb = max(0, b - (int)TV_BLACK_FLOOR);
        sumR += rr;
        sumG += gg;
        sumB += bb;
        count++;
        r = g = b = -1;
      }
    }
  }

  if (count == 0) return false;
  zones = count;
  out.r = (uint8_t)((sumR + count / 2) / count);
  out.g = (uint8_t)((sumG + count / 2) / count);
  out.b = (uint8_t)((sumB + count / 2) / count);
  return true;
}

// ---------------------------------------------------------------------------
// HTTPS poll of the TV
// ---------------------------------------------------------------------------
bool fetchTopAverage(RGB &out, int &zones, int &httpCode, String &err) {
  zones = 0;
  httpCode = -1;

  tlsClient.setHandshakeTimeout(TV_HANDSHAKE_TIMEOUT_S);
  httpClient.setConnectTimeout(TV_CONNECT_TIMEOUT_MS);
  httpClient.setTimeout(TV_READ_TIMEOUT_MS);

  if (!httpClient.begin(tlsClient, TV_HOST, TV_PORT, TV_PATH, true)) {
    err = "HTTPClient.begin failed";
    return false;
  }
  httpClient.setUserAgent("ambilight-esp32-lamp/2.0");

  const int code = httpClient.GET();
  httpCode = code;
  if (code != HTTP_CODE_OK) {
    err = (code < 0) ? HTTPClient::errorToString(code) : ("HTTP " + String(code));
    httpClient.end();
    tlsClient.stop();
    return false;
  }

  String body = httpClient.getString();
  httpClient.end();
  tlsClient.stop();

  if (body.length() == 0) {
    err = "empty body";
    return false;
  }
  if (!parseTopAverage(body.c_str(), body.length(), out, zones)) {
    err = "parse failed (" + String(body.length()) + " bytes)";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// LED state machine
// ---------------------------------------------------------------------------
void applyTarget(const RGB &t) {
  if (!haveTarget || fading) {
    smoothR = (float)t.r;
    smoothG = (float)t.g;
    smoothB = (float)t.b;
    haveTarget = true;
  } else {
    const float k = 1.0f - SMOOTH_OLD;
    smoothR = smoothR * SMOOTH_OLD + (float)t.r * k;
    smoothG = smoothG * SMOOTH_OLD + (float)t.g * k;
    smoothB = smoothB * SMOOTH_OLD + (float)t.b * k;
  }

  fading = false;
  displaying = true;
  flashUntil = 0;
  idleShown = false;

  shownRgb.r = (uint8_t)(smoothR + 0.5f);
  shownRgb.g = (uint8_t)(smoothG + 0.5f);
  shownRgb.b = (uint8_t)(smoothB + 0.5f);
  fill_solid(leds, NUM_LEDS, CRGB(shownRgb.r, shownRgb.g, shownRgb.b));
  FastLED.show();
}

void pollTvOnce() {
  const uint32_t start = millis();
  RGB target = {0, 0, 0};
  int zones = 0;
  int code = -1;
  String err;
  const bool ok = fetchTopAverage(target, zones, code, err);
  const uint32_t now = millis();
  lastElapsedMs = now - start;

  if (ok) {
    okTotal++;
    okWindow++;
    if (failStreak > 0) {
      Serial.printf("[tv] recovered after %lu failed poll(s)\n", (unsigned long)failStreak);
    }
    failStreak = 0;
    lastTarget = target;
    lastZones = zones;
    lastGoodMs = now;
    if (okTotal == 1) {
      Serial.printf("[tv] ok: top zones=%d target=(%u,%u,%u) in %lums\n",
                    zones, target.r, target.g, target.b, (unsigned long)lastElapsedMs);
    }
    applyTarget(target);
    nextPollMs = now + TV_POLL_INTERVAL_MS;
  } else {
    failTotal++;
    failWindow++;
    failStreak++;
    if (failStreak == 1 || failStreak == 10 || failStreak == 100) {
      Serial.printf("[tv] poll failed (%lu): %s (http=%d, %lums)\n",
                    (unsigned long)failStreak, err.c_str(), code,
                    (unsigned long)lastElapsedMs);
    }
    nextPollMs = now + (failStreak >= 3 ? 1000 : 250);
  }
}

void updateLeds() {
  if (testMode) return;

  const uint32_t now = millis();

  if (displaying && (now - lastGoodMs > TV_FRAME_TIMEOUT_MS)) {
    displaying = false;
    fading = true;
    haveTarget = false;
    lastFadeMs = now;
    Serial.printf("[tv] no valid frame for %lu ms -> fade out\n",
                  (unsigned long)(now - lastGoodMs));
  }

  if (fading && (now - lastFadeMs >= 20)) {
    lastFadeMs = now;
    bool any = false;
    for (int i = 0; i < NUM_LEDS; i++) {
      leds[i].nscale8(200);
      if (leds[i].r || leds[i].g || leds[i].b) any = true;
    }
    FastLED.show();
    if (!any) {
      fading = false;
      shownRgb = {0, 0, 0};
      FastLED.clear();
      FastLED.show();
      idleShown = true;
    }
  }
}

void updateStatusLeds() {
  if (testMode) return;

  const uint32_t now = millis();

  if (!wifiUp) {
    // Slow dim blue blink on the first LED while Wi-Fi is not connected.
    if (now - lastBlinkMs >= 500) {
      lastBlinkMs = now;
      blinkOn = !blinkOn;
      FastLED.clear();
      if (blinkOn) leds[0] = CRGB(0, 0, 80);
      FastLED.show();
    }
    return;
  }

  if (displaying || fading) return;
  if (flashUntil && now < flashUntil) return;

  if (!idleShown) {
    FastLED.clear();
    FastLED.show();
    idleShown = true;
  }
}

// ---------------------------------------------------------------------------
// Wi-Fi and mDNS
// ---------------------------------------------------------------------------
void printStatus() {
  const uint32_t now = millis();
  const unsigned long age = displaying ? (now - lastGoodMs) : 0;
  Serial.printf("[status] wifi=%s ip=%s rssi=%d tv=%s z=%d target=(%u,%u,%u) shown=(%u,%u,%u) "
                "last=%lums age=%lums ok=%lu fail=%lu br=%u %s heap=%lu\n",
                wifiUp ? "up" : "down",
                wifiUp ? WiFi.localIP().toString().c_str() : "-",
                wifiUp ? (int)WiFi.RSSI() : 0,
                displaying ? "ok" : (fading ? "fade" : "wait"),
                lastZones, lastTarget.r, lastTarget.g, lastTarget.b,
                shownRgb.r, shownRgb.g, shownRgb.b,
                (unsigned long)lastElapsedMs, age,
                (unsigned long)okTotal, (unsigned long)failTotal,
                brightness, testMode ? "test" : "run",
                (unsigned long)ESP.getFreeHeap());
}

void onWifiLost() {
  wifiUp = false;
  displaying = false;
  fading = false;
  haveTarget = false;
  flashUntil = 0;
  idleShown = false;
  if (mdnsUp) {
    MDNS.end();
    mdnsUp = false;
  }
  if (!testMode) {
    shownRgb = {0, 0, 0};
    FastLED.clear();
    FastLED.show();
  }
  Serial.println("[wifi] disconnected");
}

void onWifiConnected() {
  wifiUp = true;
  displaying = false;
  fading = false;
  haveTarget = false;
  idleShown = false;
  flashUntil = 0;
  failStreak = 0;
  okWindow = 0;
  failWindow = 0;
  lastStatsMs = millis();
  nextPollMs = 0;  // poll the TV immediately

  String ip = WiFi.localIP().toString();
  Serial.printf("[wifi] connected ip=%s gw=%s rssi=%d ch=%d\n",
                ip.c_str(), WiFi.gatewayIP().toString().c_str(),
                (int)WiFi.RSSI(), (int)WiFi.channel());
  Serial.printf("[tv] target https://%s:%u%s (top zones only, black floor %u)\n",
                TV_HOST, (unsigned)TV_PORT, TV_PATH, (unsigned)TV_BLACK_FLOOR);

  if (MDNS.begin(HOSTNAME)) {
    mdnsUp = true;
    Serial.printf("[mdns] hostname %s.local\n", HOSTNAME);
  } else {
    mdnsUp = false;
    Serial.println("[mdns] begin failed");
  }

  // Short, dim green acknowledgement that the network is up (unless the
  // wiring test pattern is being shown).
  if (!testMode) {
    FastLED.clear();
    fill_solid(leds, NUM_LEDS, CRGB(0, 32, 0));
    FastLED.show();
    flashUntil = millis() + 450;
  }

  Serial.printf("[lamp] ready: %d LEDs, brightness=%u; serial commands: B <0-255>, T test, S\n",
                NUM_LEDS, brightness);
}

void connectWifi() {
  const uint32_t now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    if (!wifiUp) onWifiConnected();
    return;
  }
  if (wifiUp) onWifiLost();
  if (now - lastReconnectMs >= RECONNECT_INTERVAL_MS) {
    lastReconnectMs = now;
    Serial.println("[wifi] connecting to 2.4 GHz network...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }
}

// ---------------------------------------------------------------------------
// Serial commands
// ---------------------------------------------------------------------------
void printHelp() {
  Serial.println("[cmd] commands: B <0-255> brightness, T wiring test, S status");
}

// Wiring test: 8 consecutive groups of 8 LEDs, each group has its own base
// colour (R, O, Y, G, C, B, M, W), brightness ramps 1/8 -> 8/8 inside a group.
void setTestPattern(bool on) {
  testMode = on;
  displaying = false;
  fading = false;
  haveTarget = false;
  flashUntil = 0;
  if (on) {
    static const CRGB base[8] = {
        CRGB(255, 0, 0),     // group 0, indices 0..7
        CRGB(255, 96, 0),    // group 1, indices 8..15
        CRGB(255, 220, 0),   // group 2, indices 16..23
        CRGB(0, 255, 0),     // group 3, indices 24..31
        CRGB(0, 255, 255),   // group 4, indices 32..39
        CRGB(0, 0, 255),     // group 5, indices 40..47
        CRGB(255, 0, 255),   // group 6, indices 48..55
        CRGB(255, 255, 255), // group 7, indices 56..63
    };
    for (int idx = 0; idx < NUM_LEDS; idx++) {
      const int g = (idx / 8) % 8;
      const int level = (idx % 8) + 1;  // 1..8
      leds[idx] = CRGB(base[g].r * level / 8,
                       base[g].g * level / 8,
                       base[g].b * level / 8);
    }
    FastLED.show();
    idleShown = false;
    Serial.println("[test] pattern ON: 8 groups x 8 LEDs, colours R,O,Y,G,C,B,M,W, dim->bright in each group; send T again to stop");
  } else {
    FastLED.clear();
    FastLED.show();
    idleShown = true;
    nextPollMs = 0;  // refresh from the TV immediately
    Serial.println("[test] pattern OFF");
  }
}

void handleLine(char *line) {
  while (*line == ' ' || *line == '\t') line++;
  if (!*line) return;

  if (line[0] == 'T' || line[0] == 't') {
    setTestPattern(!testMode);
    return;
  }

  if (line[0] == 'B' || line[0] == 'b') {
    char *p = line + 1;
    while (*p == ' ' || *p == '\t') p++;
    if (isdigit((unsigned char)*p)) {
      const int v = atoi(p);
      if (v >= 0 && v <= 255) {
        brightness = (uint8_t)v;
        FastLED.setBrightness(brightness);
        prefs.putUChar("bri", brightness);
        Serial.printf("[cmd] brightness=%u (saved)\n", brightness);
        FastLED.show();
        return;
      }
    }
    Serial.println("[cmd] usage: B <0-255>");
    return;
  }

  if (line[0] == 'S' || line[0] == 's') {
    printStatus();
    return;
  }

  printHelp();
}

void pollSerial() {
  while (Serial.available() > 0) {
    const char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      if (cmdLen > 0) {
        cmdBuf[cmdLen] = '\0';
        handleLine(cmdBuf);
        cmdLen = 0;
      }
    } else if (cmdLen < sizeof(cmdBuf) - 1) {
      cmdBuf[cmdLen++] = c;
    }
  }
}

void printStatsIfDue() {
  const uint32_t now = millis();
  if (now - lastStatsMs < STATS_INTERVAL_MS) return;

  const uint32_t dt = now - lastStatsMs;
  const float fps = (float)okWindow * 1000.0f / (float)dt;
  const float failRate = (float)failWindow * 1000.0f / (float)dt;
  const unsigned long age = displaying ? (now - lastGoodMs) : 0;
  Serial.printf("[stat] wifi=%s rssi=%d %s top=%d target=(%u,%u,%u) shown=(%u,%u,%u) "
                "fps=%.2f fail/s=%.2f last=%lums age=%lums br=%u heap=%lu\n",
                wifiUp ? "up" : "down",
                wifiUp ? (int)WiFi.RSSI() : 0,
                testMode ? "test" : (displaying ? "tv" : (fading ? "fade" : "idle")),
                lastZones, lastTarget.r, lastTarget.g, lastTarget.b,
                shownRgb.r, shownRgb.g, shownRgb.b,
                fps, failRate, (unsigned long)lastElapsedMs, age, brightness,
                (unsigned long)ESP.getFreeHeap());

  lastStatsMs = now;
  okWindow = 0;
  failWindow = 0;
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("Ambilight lamp (standalone): ESP32 + WS2812B 8x8");

  prefs.begin("ambilight", false);
  brightness = prefs.getUChar("bri", DEFAULT_BRIGHTNESS);

  FastLED.addLeds<WS2812B, LED_PIN, GRB>(leds, NUM_LEDS);
  FastLED.setBrightness(brightness);
  FastLED.clear(true);
  Serial.printf("[lamp] GPIO%d, %d LEDs, brightness=%u\n", LED_PIN, NUM_LEDS, brightness);

  tlsClient.setInsecure();  // TV self-signed cert, LAN-only read-only GET

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setSleep(false);          // disable modem sleep: lower latency
  WiFi.setAutoReconnect(false);  // reconnect is managed in connectWifi()
  lastReconnectMs = millis() - RECONNECT_INTERVAL_MS;
  connectWifi();

  printHelp();
}

void loop() {
  pollSerial();
  connectWifi();

  if (wifiUp && !testMode && (int32_t)(millis() - nextPollMs) >= 0) {
    pollTvOnce();
  }

  updateLeds();
  updateStatusLeds();
  printStatsIfDue();
  delay(1);
}
