/*
 * LinkyTree - offline-first firmware for the ESP32-C3 SuperMini tree ornament.
 *
 * Hardware (from linkytree.kicad_pcb / schematic):
 *   - ESP32-C3 SuperMini (ESP32-C3_SUPERMINI_TH)
 *   - 7 x SK6812MINI-E addressable LEDs, D1..D7, daisy-chained in that order
 *   - GPIO0 -> R1 (470 ohm) -> D1 DIN; D7 DOUT is not connected
 *   - 5 V USB power, C1 100 uF bulk + C2..C8 0.1 uF per LED
 *
 * Behaviour:
 *   - Starts a WPA2 SoftAP (no router or internet needed)
 *   - Serves the self-contained tree UI at http://192.168.4.1/
 *   - GET  /api/state : full state (clean "tree" object plus read-only metadata)
 *   - PATCH/POST /api/state : partial update, e.g. {"tree":{"leds":{"d3":true}}}
 *   - PUT  /api/state : full replace of the "tree" object
 *   - Persists state in NVS via Preferences; survives refresh and power cycles
 *   - Keeps the original tree/leds/d1..d7 JSON shape so a cloud sync worker can
 *     be added later without changing the local UI or state schema.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <Adafruit_NeoPixel.h>
#include <ArduinoJson.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "web_ui.h"  // generated from web/index.html by scripts/embed_web.py

// ---------------------------------------------------------------------------
// Build-time configuration. Override with build_flags if desired, e.g.
//   -DLINKYTREE_AP_SSID=\"XmasTree\" -DLINKYTREE_AP_PASSWORD=\"my-secret-123\"
// ---------------------------------------------------------------------------
#ifndef LINKYTREE_AP_SSID
#define LINKYTREE_AP_SSID "LinkyTree"
#endif
#ifndef LINKYTREE_AP_PASSWORD
#define LINKYTREE_AP_PASSWORD "linkytree"  // WPA2 needs 8..63 chars; "" = open AP
#endif
#ifndef LINKYTREE_AP_CHANNEL
#define LINKYTREE_AP_CHANNEL 1
#endif
#ifndef LINKYTREE_AP_MAX_CLIENTS
#define LINKYTREE_AP_MAX_CLIENTS 4
#endif
#ifndef LINKYTREE_LED_PIN
#define LINKYTREE_LED_PIN 0  // GPIO0 -> R1 470 ohm -> D1 DIN
#endif
#ifndef LINKYTREE_BRIGHTNESS_CAP
#define LINKYTREE_BRIGHTNESS_CAP 96  // of 255; ~158 mA worst-case for 7 LEDs
#endif
#ifndef LINKYTREE_DEFAULT_BRIGHTNESS
#define LINKYTREE_DEFAULT_BRIGHTNESS 60  // of 255; ~100 mA worst-case
#endif
#ifndef LINKYTREE_DEFAULT_COLOR
#define LINKYTREE_DEFAULT_COLOR 0xFFA03CUL  // warm white (#FFA03C)
#endif
#ifndef LINKYTREE_DEFAULT_ALL_ON
#define LINKYTREE_DEFAULT_ALL_ON 1  // only used on a blank NVS / first boot
#endif
#ifndef LINKYTREE_ENABLE_CAPTIVE_PORTAL
#define LINKYTREE_ENABLE_CAPTIVE_PORTAL 1
#endif

#define LINKYTREE_FIRMWARE_VERSION "1.0.0"

static_assert(LINKYTREE_BRIGHTNESS_CAP >= 0 && LINKYTREE_BRIGHTNESS_CAP <= 255,
              "LINKYTREE_BRIGHTNESS_CAP must fit in a byte");
static_assert(LINKYTREE_DEFAULT_BRIGHTNESS >= 0,
              "LINKYTREE_DEFAULT_BRIGHTNESS must not be negative");
static_assert(LINKYTREE_AP_MAX_CLIENTS >= 1 && LINKYTREE_AP_MAX_CLIENTS <= 8,
              "ESP32-C3 SoftAP supports 1..8 clients");

namespace {

// ---------------------------------------------------------------------------
// Hardware constants
// ---------------------------------------------------------------------------
constexpr uint8_t LED_PIN = LINKYTREE_LED_PIN;
constexpr uint16_t LED_COUNT = 7;  // must match D1..D7 and the d1..d7 JSON keys
static_assert(LED_COUNT == 7, "State schema and web UI expect exactly 7 LEDs (D1..D7)");

constexpr uint8_t MAX_BRIGHTNESS = static_cast<uint8_t>(LINKYTREE_BRIGHTNESS_CAP);
constexpr uint8_t DEFAULT_BRIGHTNESS = static_cast<uint8_t>(
    (LINKYTREE_DEFAULT_BRIGHTNESS > LINKYTREE_BRIGHTNESS_CAP) ? LINKYTREE_BRIGHTNESS_CAP
                                                               : LINKYTREE_DEFAULT_BRIGHTNESS);
constexpr uint32_t DEFAULT_COLOR_RGB = static_cast<uint32_t>(LINKYTREE_DEFAULT_COLOR) & 0xFFFFFFUL;
constexpr bool DEFAULT_ALL_ON = (LINKYTREE_DEFAULT_ALL_ON != 0);

constexpr uint16_t HTTP_PORT = 80;
constexpr uint16_t DNS_PORT = 53;
constexpr size_t MAX_JSON_BODY = 1024;
constexpr const char *NVS_NAMESPACE = "linkytree";

const IPAddress AP_IP(192, 168, 4, 1);
const IPAddress AP_MASK(255, 255, 255, 0);

// NEO_GRB + NEO_KHZ800 matches SK6812MINI-E. If red and green are swapped on
// your batch, change NEO_GRB to NEO_RGB and rebuild.
Adafruit_NeoPixel strip(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);
WebServer server(HTTP_PORT);
DNSServer dnsServer;
Preferences prefs;

// ---------------------------------------------------------------------------
// Persistent state
// ---------------------------------------------------------------------------
struct TreeState {
  bool leds[LED_COUNT];
  uint8_t brightness;  // 0..MAX_BRIGHTNESS, directly in NeoPixel units
  uint8_t r, g, b;
};

TreeState state;
TreeState persisted;  // last values known to be in NVS (to write only changed keys)
bool prefsReady = false;
uint32_t revision = 1;  // increments on every accepted change; informational

TreeState makeDefaultState() {
  TreeState s{};
  for (uint16_t i = 0; i < LED_COUNT; ++i) s.leds[i] = DEFAULT_ALL_ON;
  s.brightness = DEFAULT_BRIGHTNESS;
  s.r = static_cast<uint8_t>((DEFAULT_COLOR_RGB >> 16) & 0xFF);
  s.g = static_cast<uint8_t>((DEFAULT_COLOR_RGB >> 8) & 0xFF);
  s.b = static_cast<uint8_t>(DEFAULT_COLOR_RGB & 0xFF);
  return s;
}

bool sameState(const TreeState &a, const TreeState &b) {
  if (a.brightness != b.brightness || a.r != b.r || a.g != b.g || a.b != b.b) return false;
  for (uint16_t i = 0; i < LED_COUNT; ++i) {
    if (a.leds[i] != b.leds[i]) return false;
  }
  return true;
}

// d1..d7 for index 0..6
void ledKey(uint16_t index, char out[3]) {
  out[0] = 'd';
  out[1] = static_cast<char>('1' + index);
  out[2] = '\0';
}

void loadState() {
  state = makeDefaultState();
  persisted = state;

  prefsReady = prefs.begin(NVS_NAMESPACE, false);
  if (!prefsReady) {
    Serial.println("[nvs] could not open namespace; running without persistence");
    return;
  }

  char key[3];
  for (uint16_t i = 0; i < LED_COUNT; ++i) {
    ledKey(i, key);
    state.leds[i] = prefs.getBool(key, state.leds[i]);
  }

  const uint8_t storedBrightness = prefs.getUChar("bright", state.brightness);
  state.brightness = (storedBrightness > MAX_BRIGHTNESS) ? MAX_BRIGHTNESS : storedBrightness;

  const uint32_t color = prefs.getUInt("color", DEFAULT_COLOR_RGB);
  state.r = static_cast<uint8_t>((color >> 16) & 0xFF);
  state.g = static_cast<uint8_t>((color >> 8) & 0xFF);
  state.b = static_cast<uint8_t>(color & 0xFF);

  persisted = state;
  Serial.printf("[nvs] loaded d1..d7=%d%d%d%d%d%d%d bright=%u color=#%02X%02X%02X\n",
                state.leds[0] ? 1 : 0, state.leds[1] ? 1 : 0, state.leds[2] ? 1 : 0,
                state.leds[3] ? 1 : 0, state.leds[4] ? 1 : 0, state.leds[5] ? 1 : 0,
                state.leds[6] ? 1 : 0, static_cast<unsigned>(state.brightness),
                static_cast<unsigned>(state.r), static_cast<unsigned>(state.g),
                static_cast<unsigned>(state.b));
}

// Writes only keys that actually changed. Called synchronously on each accepted
// change so a 200 response means the new state is already in NVS.
void saveStateChanges() {
  if (!prefsReady) return;

  bool wrote = false;
  char key[3];
  for (uint16_t i = 0; i < LED_COUNT; ++i) {
    if (state.leds[i] != persisted.leds[i]) {
      ledKey(i, key);
      prefs.putBool(key, state.leds[i]);
      persisted.leds[i] = state.leds[i];
      wrote = true;
    }
  }

  if (state.brightness != persisted.brightness) {
    prefs.putUChar("bright", state.brightness);
    persisted.brightness = state.brightness;
    wrote = true;
  }

  const uint32_t color = (static_cast<uint32_t>(state.r) << 16) |
                         (static_cast<uint32_t>(state.g) << 8) |
                         static_cast<uint32_t>(state.b);
  const uint32_t oldColor = (static_cast<uint32_t>(persisted.r) << 16) |
                            (static_cast<uint32_t>(persisted.g) << 8) |
                            static_cast<uint32_t>(persisted.b);
  if (color != oldColor) {
    prefs.putUInt("color", color);
    persisted.r = state.r;
    persisted.g = state.g;
    persisted.b = state.b;
    wrote = true;
  }

  if (wrote) Serial.println("[nvs] state saved");
}

// ---------------------------------------------------------------------------
// LED output
// ---------------------------------------------------------------------------
void renderLeds() {
  strip.setBrightness(state.brightness);
  for (uint16_t i = 0; i < LED_COUNT; ++i) {
    if (state.leds[i]) {
      strip.setPixelColor(i, state.r, state.g, state.b);
    } else {
      strip.setPixelColor(i, 0, 0, 0);
    }
  }
  strip.show();
}

// ---------------------------------------------------------------------------
// JSON helpers
// ---------------------------------------------------------------------------
int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool parseHexColor(const char *text, size_t length, uint8_t &r, uint8_t &g, uint8_t &b) {
  if (text == nullptr || length != 7 || text[0] != '#') return false;
  int values[6];
  for (int i = 0; i < 6; ++i) {
    values[i] = hexNibble(text[i + 1]);
    if (values[i] < 0) return false;
  }
  r = static_cast<uint8_t>((values[0] << 4) | values[1]);
  g = static_cast<uint8_t>((values[2] << 4) | values[3]);
  b = static_cast<uint8_t>((values[4] << 4) | values[5]);
  return true;
}

void addTreeToJson(JsonObject tree, const TreeState &s) {
  JsonObject leds = tree["leds"].to<JsonObject>();
  char key[3];
  for (uint16_t i = 0; i < LED_COUNT; ++i) {
    ledKey(i, key);
    leds[key] = s.leds[i];
  }
  tree["brightness"] = s.brightness;

  char color[8];
  snprintf(color, sizeof(color), "#%02X%02X%02X", s.r, s.g, s.b);
  tree["color"] = color;  // ArduinoJson copies the string into the document
}

String buildStateJson() {
  JsonDocument doc;
  doc["rev"] = revision;

  // "tree" is the only persistent/syncable part; it maps directly to /tree in
  // the old Firebase layout (tree/leds/d1..d7). The rest is read-only metadata.
  addTreeToJson(doc["tree"].to<JsonObject>(), state);

  JsonObject device = doc["device"].to<JsonObject>();
  device["name"] = "LinkyTree";
  device["firmware"] = LINKYTREE_FIRMWARE_VERSION;
  device["apSsid"] = LINKYTREE_AP_SSID;
  const IPAddress ip = WiFi.softAPIP();
  char ipText[16];
  snprintf(ipText, sizeof(ipText), "%u.%u.%u.%u",
           static_cast<unsigned>(ip[0]), static_cast<unsigned>(ip[1]),
           static_cast<unsigned>(ip[2]), static_cast<unsigned>(ip[3]));
  device["apIp"] = ipText;
  device["ledCount"] = LED_COUNT;
  device["dataPin"] = LED_PIN;
  device["maxBrightness"] = MAX_BRIGHTNESS;

  String out;
  out.reserve(512);
  serializeJson(doc, out);
  return out;
}

void sendJson(int code, const String &payload) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", payload);
}

void sendStateResponse() {
  sendJson(200, buildStateJson());
}

void sendError(int code, const String &message) {
  JsonDocument doc;
  doc["error"] = message;
  String out;
  out.reserve(128);
  serializeJson(doc, out);
  sendJson(code, out);
}

bool validateBrightness(JsonVariantConst value, uint8_t &out, String &error) {
  if (!value.is<int>()) {
    error = "brightness must be an integer";
    return false;
  }
  const int valueAsInt = value.as<int>();
  if (valueAsInt < 0 || valueAsInt > static_cast<int>(MAX_BRIGHTNESS)) {
    error = String("brightness must be between 0 and ") + static_cast<int>(MAX_BRIGHTNESS);
    return false;
  }
  out = static_cast<uint8_t>(valueAsInt);
  return true;
}

// Validates a "tree" object and applies it to next.
// replace=true (PUT) requires leds.d1..d7, brightness and color.
// replace=false (PATCH/POST) accepts any non-empty subset of those fields.
bool parseTreeUpdate(JsonObjectConst tree, bool replace, TreeState &next, String &error) {
  bool hasLeds = false;
  bool hasBrightness = false;
  bool hasColor = false;
  uint16_t ledFieldCount = 0;
  bool seenLed[LED_COUNT] = {false};

  for (JsonPairConst kv : tree) {
    const char *name = kv.key().c_str();
    JsonVariantConst value = kv.value();

    if (strcmp(name, "leds") == 0) {
      hasLeds = true;
      if (!value.is<JsonObjectConst>()) {
        error = "leds must be an object with keys d1..d7";
        return false;
      }
      JsonObjectConst leds = value.as<JsonObjectConst>();
      for (JsonPairConst led : leds) {
        const char *ledName = led.key().c_str();
        if (strlen(ledName) != 2 || ledName[0] != 'd' ||
            ledName[1] < '1' || ledName[1] > '0' + LED_COUNT) {
          error = String("unknown led key: ") + ledName + " (expected d1..d7)";
          return false;
        }
        if (!led.value().is<bool>()) {
          error = String("led ") + ledName + " must be true or false";
          return false;
        }
        const uint16_t index = static_cast<uint16_t>(ledName[1] - '1');
        if (seenLed[index]) {
          error = String("duplicate led key: ") + ledName;
          return false;
        }
        seenLed[index] = true;
        ++ledFieldCount;
        next.leds[index] = led.value().as<bool>();
      }
      if (ledFieldCount == 0) {
        error = "leds must contain at least one of d1..d7";
        return false;
      }
    } else if (strcmp(name, "brightness") == 0) {
      hasBrightness = true;
      if (!validateBrightness(value, next.brightness, error)) return false;
    } else if (strcmp(name, "color") == 0) {
      hasColor = true;
      if (!value.is<const char *>()) {
        error = "color must be a #RRGGBB string";
        return false;
      }
      const char *text = value.as<const char *>();
      if (!parseHexColor(text, text != nullptr ? strlen(text) : 0, next.r, next.g, next.b)) {
        error = "color must be a #RRGGBB string";
        return false;
      }
    } else {
      error = String("unknown field in tree: ") + name;
      return false;
    }
  }

  if (replace) {
    if (!hasLeds || !hasBrightness || !hasColor) {
      error = "PUT requires leds, brightness and color";
      return false;
    }
    for (uint16_t i = 0; i < LED_COUNT; ++i) {
      if (!seenLed[i]) {
        error = String("PUT requires leds.d") + static_cast<int>(i + 1);
        return false;
      }
    }
  } else if (!hasLeds && !hasBrightness && !hasColor) {
    error = "tree must contain at least one update";
    return false;
  }

  return true;
}

// ---------------------------------------------------------------------------
// HTTP handlers
// ---------------------------------------------------------------------------
void handleIndex() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
}

void handleFavicon() {
  server.send(204, "text/plain", "");
}

void redirectToPortal() {
  const String location = String("http://") + AP_IP.toString() + "/";
  server.sendHeader("Location", location, true);
  server.sendHeader("Cache-Control", "no-store");
  server.send(302, "text/plain", "LinkyTree: open " + location);
}

void handleNotFound() {
  if (server.uri().startsWith("/api/")) {
    sendError(404, "not found");
    return;
  }
  if (LINKYTREE_ENABLE_CAPTIVE_PORTAL &&
      (server.method() == HTTP_GET || server.method() == HTTP_HEAD)) {
    redirectToPortal();
    return;
  }
  server.send(404, "text/plain", "Not found");
}

void handleWrite(bool replace) {
  if (!server.hasArg("plain")) {
    sendError(400, "missing JSON body");
    return;
  }
  const String body = server.arg("plain");
  if (body.length() == 0) {
    sendError(400, "empty JSON body");
    return;
  }
  if (body.length() > MAX_JSON_BODY) {
    sendError(413, "JSON body too large");
    return;
  }

  JsonDocument doc;
  const DeserializationError parseError = deserializeJson(doc, body);
  if (parseError) {
    sendError(400, String("invalid JSON: ") + parseError.c_str());
    return;
  }
  if (!doc.is<JsonObjectConst>()) {
    sendError(400, "body must be a JSON object");
    return;
  }

  JsonObjectConst root = doc.as<JsonObjectConst>();
  for (JsonPairConst kv : root) {
    if (strcmp(kv.key().c_str(), "tree") != 0) {
      sendError(400, String("unknown top-level field: ") + kv.key().c_str());
      return;
    }
  }
  if (!root["tree"].is<JsonObjectConst>()) {
    sendError(400, "missing tree object");
    return;
  }

  TreeState next = state;
  String error;
  if (!parseTreeUpdate(root["tree"].as<JsonObjectConst>(), replace, next, error)) {
    sendError(400, error);
    return;
  }

  if (!sameState(next, state)) {
    state = next;
    ++revision;
    if (revision == 0) revision = 1;  // 0 reserved for "no revision"
    saveStateChanges();               // commit before acknowledging
    renderLeds();
    Serial.printf("[state] rev=%lu updated\n", static_cast<unsigned long>(revision));
  }

  sendStateResponse();
}

void configureWebServer() {
  server.on("/", HTTP_GET, handleIndex);
  server.on("/index.html", HTTP_GET, handleIndex);
  server.on("/favicon.ico", HTTP_GET, handleFavicon);

  server.on("/api/state", HTTP_GET, []() { sendStateResponse(); });
  server.on("/api/state", HTTP_PATCH, []() { handleWrite(false); });
  server.on("/api/state", HTTP_POST, []() { handleWrite(false); });
  server.on("/api/state", HTTP_PUT, []() { handleWrite(true); });
  server.on("/api/state", HTTP_OPTIONS, []() {
    server.sendHeader("Allow", "GET, PUT, PATCH, POST, OPTIONS");
    server.send(204, "text/plain", "");
  });

  // Common captive-portal probes. Any other GET is also redirected by handleNotFound().
  static const char *const captivePaths[] = {
      "/generate_204", "/gen_204", "/hotspot-detect.html", "/library/test/success.html",
      "/ncsi.txt", "/connecttest.txt", "/redirect"};
  for (const char *path : captivePaths) {
    server.on(path, HTTP_GET, redirectToPortal);
  }

  server.onNotFound(handleNotFound);
  server.begin();
}

// ---------------------------------------------------------------------------
// Network setup
// ---------------------------------------------------------------------------
void startAccessPoint() {
  WiFi.persistent(false);  // never write Wi-Fi config to NVS
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);  // keep HTTP responses snappy

  const char *const configuredPassword = LINKYTREE_AP_PASSWORD;
  const size_t passwordLength = (configuredPassword != nullptr) ? strlen(configuredPassword) : 0;
  const char *apPassword = nullptr;
  if (passwordLength >= 8 && passwordLength <= 63) {
    apPassword = configuredPassword;
  } else if (passwordLength > 0) {
    Serial.println("[wifi] LINKYTREE_AP_PASSWORD must be 8..63 characters; starting an OPEN access point");
  }

  if (!WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK)) {
    Serial.println("[wifi] softAPConfig failed; using driver default AP IP");
  }

  const bool started = WiFi.softAP(LINKYTREE_AP_SSID, apPassword, LINKYTREE_AP_CHANNEL, 0,
                                   LINKYTREE_AP_MAX_CLIENTS);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);  // SuperMini boards are happier at reduced TX power
  delay(100);

  if (!started) {
    Serial.println("[wifi] SoftAP failed to start; check power and reset the board");
  }
  Serial.printf("[wifi] SoftAP \"%s\" (%s), channel %u, IP %s\n", LINKYTREE_AP_SSID,
                apPassword != nullptr ? "WPA2" : "OPEN",
                static_cast<unsigned>(LINKYTREE_AP_CHANNEL), WiFi.softAPIP().toString().c_str());
}

void startDiscoveryServices() {
#if LINKYTREE_ENABLE_CAPTIVE_PORTAL
  dnsServer.start(DNS_PORT, "*", AP_IP);  // every hostname resolves to the ornament
  Serial.println("[dns] captive portal DNS: * -> 192.168.4.1");
#endif
  if (MDNS.begin("linkytree")) {
    MDNS.addService("http", "tcp", HTTP_PORT);
    Serial.println("[mdns] http://linkytree.local (optional; IP is more reliable)");
  } else {
    Serial.println("[mdns] responder did not start; use http://192.168.4.1/");
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Arduino entry points
// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  Serial.println();
  Serial.println("LinkyTree offline firmware " LINKYTREE_FIRMWARE_VERSION);

  // Start the chain dark before bringing up Wi-Fi. GPIO0 may glitch briefly
  // during reset; R1 limits current into D1 DIN and we latch a clean frame here.
  strip.begin();
  strip.clear();
  strip.show();

  loadState();
  renderLeds();

  Serial.printf("[led] %u LEDs on GPIO%u, colour #%02X%02X%02X, brightness cap %u/255\n",
                static_cast<unsigned>(LED_COUNT), static_cast<unsigned>(LED_PIN),
                static_cast<unsigned>(state.r), static_cast<unsigned>(state.g),
                static_cast<unsigned>(state.b), static_cast<unsigned>(MAX_BRIGHTNESS));

  startAccessPoint();
  startDiscoveryServices();
  configureWebServer();

  Serial.printf("[http] open http://%s/ on a phone or laptop\n", WiFi.softAPIP().toString().c_str());
  Serial.println("[http] state API: GET/PATCH/PUT/POST /api/state");
}

void loop() {
#if LINKYTREE_ENABLE_CAPTIVE_PORTAL
  dnsServer.processNextRequest();
#endif
  server.handleClient();
  delay(2);  // let the idle task and USB CDC run
}
