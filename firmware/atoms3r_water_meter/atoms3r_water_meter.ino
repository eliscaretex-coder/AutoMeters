// =============================================================================
//  AutoMeters central unit (gateway) - M5Stack AtomS3R
//
//  Receives the readings of the XIAO ESP32-C6 meter readers over ESP-NOW,
//  sends them to Supabase (function submit_reading, see /supabase) and shows
//  each reader's values on the screen. It does not read any water meter
//  itself (unless "This Atom also reads a machine" is ticked, see below).
//
//  Set-up at installation: web page ("SETUP" mode, the Atom's own Wi-Fi).
//  - First power-up (no Wi-Fi configured): goes into SETUP by itself.
//  - Afterwards: hold the button (the screen) for 5 s to enter SETUP.
//  - When on Wi-Fi, the page is also at http://<atom-ip>/
//    (user "admin" + the password chosen in the settings).
//
//  The Atom is only the gateway (no meters wired to it, it counts no pulses):
//  the screen lists the readers. (Before 2.9.2 it could also read a machine.)
//
//  Screen, per inlet: litres used this week (Monday to Sunday, from
//  Supabase, the same numbers as the web page), the total litres and the
//  counter (pulses, the number to compare with the 7111).
//  Bottom bar = Internet status: green ONLINE (Wi-Fi and Supabase OK), red
//  blinking NO WI-FI / NO INTERNET, orange when Supabase refuses (the reason,
//  e.g. "wrong token"), grey CONNECTING. On a reader's page: the dot at the top.
//
//  Gateway: the Atom listens for the battery meter readers (XIAO
//  ESP32-C6) over ESP-NOW, answers them and forwards their readings to
//  Supabase. The readers find the Atom's Wi-Fi channel by themselves; both
//  sides need the same "Network key".
//  Readers with a "machine running" input also send each start / stop; the
//  Atom forwards them with the time they happened (the web page shows the
//  periods) and marks a running machine with a green dot on the screen.
//  Mains powered readers say "still here" every minute; when one goes silent
//  for 2.5 min the Atom reports its machine as switched off.
//  Readers with the older firmware (link version 1) still work.
//
//  No Internet: nothing is lost. Every reading (from the readers and the
//  Atom's own inlets) is first written to the Atom's flash with the time it
//  was received, then sent from there, oldest first, as soon as Supabase can
//  be reached. It survives a restart. Supabase stores each reading at its own
//  time, so the days of an outage show their real usage (needs the SQL file
//  20261211000000_offline_backlog.sql). The list page shows "N kept" while
//  readings are waiting. A long outage: when the flash fills up, the readings
//  kept get further apart (5 to 60 min per meter; the totals are cumulative,
//  so no water is lost, only detail); at the very end the oldest are dropped.
//  The Atom also says "still here" to Supabase every 10 min (heartbeat), for
//  the e-mail alert when it goes silent.
//
//  Without an Atom: the same sketch builds for a XIAO ESP32-C6 (Tools > Board
//  > XIAO_ESP32C6) as a gateway without a screen, see xiao_gateway_stub.h.
//
//  Mounted upside down: tick "Screen upside down" on the settings page.
//
//  Firmware update over Wi-Fi: http://<atom-ip>/update for the Atom itself
//  (build with Tools > Partition Scheme > "8M with spiffs (3MB APP/1.5MB
//  SPIFFS)", the first time over USB). For a XIAO: "Open setup" next to it
//  on this page, then its own page at http://192.168.4.1/update.
// =============================================================================
#if CONFIG_IDF_TARGET_ESP32C6
#include "xiao_gateway_stub.h"  // the same gateway on a XIAO ESP32-C6 (no screen)
#else
#include <M5Unified.h>
#endif
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include <time.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_idf_version.h>
#include <Update.h>
#include <freertos/queue.h>
#include "supabase_roots.h"

#define FW_VERSION "2.9.3"

// ----------------------------------------------------------------------------
// Supabase project, publishable key and ingest token
// Used whenever the matching field on the settings page is left blank.
// Optional: copy secrets.example.h to secrets.h (never committed) to build the
// key and token into the firmware, so new Atoms only need the Wi-Fi details.
// ----------------------------------------------------------------------------
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#include "espnow_link.h"   // after secrets.h, which may set MESH_KEY
#include "backlog.h"
#ifndef SUPABASE_URL
#define SUPABASE_URL "https://obdltdjykzrxxpozupqt.supabase.co"
#endif
#ifndef SUPABASE_KEY
#define SUPABASE_KEY "sb_publishable_BQwFl3_6XV9igdkYUJTFbA_UHM5OhOZ"   // publishable key (public by design)
#endif
#ifndef INGEST_TOKEN
#define INGEST_TOKEN ""   // from: select private.create_ingest_token('...');
#endif
static const char *DEFAULT_URL = SUPABASE_URL;
static const char *DEFAULT_KEY = SUPABASE_KEY;
static const char *DEFAULT_TOKEN = INGEST_TOKEN;
static const char *RPC_PATH = "/rest/v1/rpc/submit_reading";
static const char *RPC_BATCH_PATH = "/rest/v1/rpc/submit_readings";

// ----------------------------------------------------------------------------
// Constants
// ----------------------------------------------------------------------------
static const int NUM_CH = 3;
static const char *CH_NAMES[NUM_CH] = {"Cold", "Warm", "Hot"};
static const char *CH_SHORT[NUM_CH] = {"C", "W", "H"};
// Free AtomS3R GPIOs (bottom header + Grove port)
static const uint8_t ALLOWED_PINS[] = {5, 6, 7, 8, 38, 39, 1, 2};
static const uint8_t DEFAULT_PINS[NUM_CH] = {5, 6, 7};

static const uint32_t SAVE_EVERY_MS = 30UL * 1000;      // save counts to flash
static const uint32_t FIRST_SEND_DELAY_MS = 20UL * 1000; // first send after connecting
static const uint32_t CONFIG_LONGPRESS_MS = 5000;
static const uint32_t CONFIG_AP_TIMEOUT_MS = 15UL * 60 * 1000;
static const uint32_t WATCHDOG_RESTART_MS = 30UL * 60 * 1000;  // no Wi-Fi / no Internet this long: restart
static const char *AP_PASSWORD = "watermeter";           // password of the SETUP Wi-Fi

enum InputMode : uint8_t {
  MODE_PARALLEL_7111 = 0, // no pull-up (advanced: an external pull-up holds the level)
  MODE_PULLUP = 1         // ESP internal pull-up: via 1N4148 diode to the 7111, optocoupler or bare sensor
};

// ----------------------------------------------------------------------------
// Settings (stored in flash, namespace "cfg")
// ----------------------------------------------------------------------------
struct ChannelCfg {
  bool enabled;
  uint8_t pin;
  float lpp;     // litres per pulse
  uint8_t mode;  // InputMode
};

struct Config {
  String machine;
  String ssid;
  String pass;
  String url;      // Supabase project URL (https://<ref>.supabase.co)
  String key;      // Supabase publishable / anon key (safe to be public)
  String token;    // ingest token (secret, checked by submit_reading)
  String adminPass;
  String tz;       // POSIX time zone
  uint16_t intervalMin;
  uint16_t debounceMs;
  uint16_t screenOffS;  // screen turns off after this many seconds (0 = always on)
  bool flip;            // screen upside down (Atom mounted upside down)
  bool gateway;         // receive readings from the XIAO readers (ESP-NOW)
  bool ownMeter;        // this Atom also reads a machine (its own 3 inlets)
  String meshKey;       // ESP-NOW network key, same as on the readers
  ChannelCfg ch[NUM_CH];
} cfg;

Preferences prefs;

static void loadConfig() {
  prefs.begin("cfg", true);
  cfg.machine = prefs.getString("mach", "Machine 01");
  cfg.ssid = prefs.getString("ssid", "");
  cfg.pass = prefs.getString("pass", "");
  cfg.url = prefs.getString("url", "");
  cfg.key = prefs.getString("key", "");
  cfg.token = prefs.getString("tok", "");
  // Settings from firmware 1.x pointed at the Google Apps Script: drop them.
  if (cfg.url.indexOf("script.google") >= 0) { cfg.url = ""; cfg.token = ""; }
  if (cfg.url.isEmpty()) cfg.url = DEFAULT_URL;
  if (cfg.key.isEmpty()) cfg.key = DEFAULT_KEY;
  if (cfg.token.isEmpty()) cfg.token = DEFAULT_TOKEN;
  cfg.adminPass = prefs.getString("adm", "watermeter");
  cfg.tz = prefs.getString("tz", "GMT0IST,M3.5.0/1,M10.5.0");
  cfg.intervalMin = prefs.getUShort("int", 60);
  cfg.debounceMs = prefs.getUShort("deb", 30);
  cfg.screenOffS = prefs.getUShort("scr", 60);
  cfg.flip = prefs.getBool("flip", false);
  cfg.gateway = prefs.getBool("gw", true);
  // Gateways never read a meter themselves (no pulses): only the XIAO readers do
  cfg.ownMeter = false;
  cfg.gateway = true;
  cfg.meshKey = prefs.getString("mkey", "");
  if (cfg.meshKey.isEmpty()) cfg.meshKey = MESH_KEY;
  for (int i = 0; i < NUM_CH; i++) {
    char k[8];
    snprintf(k, sizeof k, "c%den", i);  cfg.ch[i].enabled = prefs.getBool(k, true);
    snprintf(k, sizeof k, "c%dpin", i); cfg.ch[i].pin = prefs.getUChar(k, DEFAULT_PINS[i]);
    snprintf(k, sizeof k, "c%dlpp", i); cfg.ch[i].lpp = prefs.getFloat(k, 1.0f);
    snprintf(k, sizeof k, "c%dmod", i); cfg.ch[i].mode = prefs.getUChar(k, MODE_PULLUP);
  }
  prefs.end();
  if (cfg.intervalMin < 1) cfg.intervalMin = 1;
  if (cfg.debounceMs < 2) cfg.debounceMs = 2;
}

static void saveConfig() {
  prefs.begin("cfg", false);
  prefs.putString("mach", cfg.machine);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("pass", cfg.pass);
  prefs.putString("url", cfg.url);
  prefs.putString("key", cfg.key);
  prefs.putString("tok", cfg.token);
  prefs.putString("adm", cfg.adminPass);
  prefs.putString("tz", cfg.tz);
  prefs.putUShort("int", cfg.intervalMin);
  prefs.putUShort("deb", cfg.debounceMs);
  prefs.putUShort("scr", cfg.screenOffS);
  prefs.putBool("flip", cfg.flip);
  prefs.putBool("gw", cfg.gateway);
  prefs.putBool("own", cfg.ownMeter);
  prefs.putString("mkey", cfg.meshKey);
  for (int i = 0; i < NUM_CH; i++) {
    char k[8];
    snprintf(k, sizeof k, "c%den", i);  prefs.putBool(k, cfg.ch[i].enabled);
    snprintf(k, sizeof k, "c%dpin", i); prefs.putUChar(k, cfg.ch[i].pin);
    snprintf(k, sizeof k, "c%dlpp", i); prefs.putFloat(k, cfg.ch[i].lpp);
    snprintf(k, sizeof k, "c%dmod", i); prefs.putUChar(k, cfg.ch[i].mode);
  }
  prefs.end();
}

static bool pinAllowed(int p) {
  for (uint8_t a : ALLOWED_PINS) if (a == p) return true;
  return false;
}

// ----------------------------------------------------------------------------
// Pulse counting (sampled every 1 ms with a debounce filter)
// ----------------------------------------------------------------------------
struct ChState {
  bool en;
  gpio_num_t pin;
  uint8_t stable;     // current stable level (1 = open, 0 = closed)
  uint16_t run;       // consecutive ms at the new level
  uint64_t pulses;
  uint32_t lastPulseMs;
};

static ChState st[NUM_CH];
static portMUX_TYPE countMux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint16_t g_debounce = 30;
static esp_timer_handle_t tickTimer;
static uint64_t savedPulses[NUM_CH];
static uint32_t lastSaveMs = 0;

static void tickCb(void *) {
  uint32_t now = millis();
  for (int i = 0; i < NUM_CH; i++) {
    ChState &c = st[i];
    if (!c.en) continue;
    uint8_t lvl = gpio_get_level(c.pin) ? 1 : 0;
    if (lvl != c.stable) {
      if (++c.run >= g_debounce) {
        c.stable = lvl;
        c.run = 0;
        if (lvl == 0) {               // contact closed = 1 pulse
          portENTER_CRITICAL(&countMux);
          c.pulses++;
          portEXIT_CRITICAL(&countMux);
          c.lastPulseMs = now;
        }
      }
    } else {
      c.run = 0;
    }
  }
}

static uint64_t getPulses(int i) {
  portENTER_CRITICAL(&countMux);
  uint64_t v = st[i].pulses;
  portEXIT_CRITICAL(&countMux);
  return v;
}

static void setPulses(int i, uint64_t v) {
  portENTER_CRITICAL(&countMux);
  st[i].pulses = v;
  portEXIT_CRITICAL(&countMux);
}

static double litres(int i) { return (double)getPulses(i) * (double)cfg.ch[i].lpp; }

static void loadCounts() {
  prefs.begin("cnt", true);
  uint64_t v[NUM_CH] = {0, 0, 0};
  if (prefs.getBytesLength("p") == sizeof v) prefs.getBytes("p", v, sizeof v);
  prefs.end();
  for (int i = 0; i < NUM_CH; i++) { st[i].pulses = v[i]; savedPulses[i] = v[i]; }
}

static void saveCounts(bool force) {
  uint64_t v[NUM_CH];
  bool changed = false;
  for (int i = 0; i < NUM_CH; i++) {
    v[i] = getPulses(i);
    if (v[i] != savedPulses[i]) changed = true;
  }
  if (!changed && !force) return;
  prefs.begin("cnt", false);
  prefs.putBytes("p", v, sizeof v);
  prefs.end();
  for (int i = 0; i < NUM_CH; i++) savedPulses[i] = v[i];
}

static void setupCounting() {
  g_debounce = cfg.debounceMs;
  for (int i = 0; i < NUM_CH; i++) {
    ChState &c = st[i];
    c.en = cfg.ownMeter && cfg.ch[i].enabled && pinAllowed(cfg.ch[i].pin);
    c.pin = (gpio_num_t)cfg.ch[i].pin;
    c.run = 0;
    c.lastPulseMs = 0;
    if (!c.en) continue;
    pinMode(c.pin, cfg.ch[i].mode == MODE_PULLUP ? INPUT_PULLUP : INPUT);
    delay(5);
    c.stable = gpio_get_level(c.pin) ? 1 : 0;  // initial state is not counted
  }
  esp_timer_create_args_t args = {};
  args.callback = &tickCb;
  args.name = "pulses";
  esp_timer_create(&args, &tickTimer);
  esp_timer_start_periodic(tickTimer, 1000);  // 1 ms
}

// ----------------------------------------------------------------------------
// Network / sending state
// ----------------------------------------------------------------------------
static bool configMode = false;
static uint32_t configStartMs = 0;
static WebServer server(80);
static DNSServer dns;
static String apName;

static volatile bool sendRequested = false;
static String lastSendMsg = "waiting";
static time_t lastSendOkAt = 0;
static bool lastSendOk = false;
static uint32_t sendSeq = 0;
static uint32_t bootId = 0;

// Internet status for the screen: the result of the last exchange with Supabase
// (uploads, the "this week" fetch, or a small check every 2 min when idle).
enum CloudState : uint8_t { CLOUD_UNKNOWN, CLOUD_OK, CLOUD_ERROR, CLOUD_DOWN };
static volatile uint8_t cloudState = CLOUD_UNKNOWN;  // CLOUD_ERROR: Supabase answered, but refused
static volatile uint32_t cloudCheckedMs = 0;         // millis() of the last exchange (0 = none yet)
static char cloudMsg[24] = "";                       // why, for CLOUD_ERROR
static portMUX_TYPE cloudMux = portMUX_INITIALIZER_UNLOCKED;

// code: HTTP status (<= 0 = Supabase could not be reached). msg: short reason when refused.
static volatile uint32_t cloudOkMs = 0;  // last time Supabase answered (for the watchdog)
static void noteCloud(int code, const char *msg = nullptr) {
  portENTER_CRITICAL(&cloudMux);
  if (code > 0) cloudOkMs = millis() | 1;  // Supabase answered (even an error): the Internet works
  if (code <= 0) cloudState = CLOUD_DOWN;
  else if (code >= 200 && code < 300) cloudState = CLOUD_OK;
  else {
    cloudState = CLOUD_ERROR;
    if (msg) strncpy(cloudMsg, msg, sizeof cloudMsg - 1);
    else snprintf(cloudMsg, sizeof cloudMsg, "error %d", code);
    cloudMsg[sizeof cloudMsg - 1] = 0;
  }
  cloudCheckedMs = millis();
  portEXIT_CRITICAL(&cloudMux);
}

// This week's usage is read back from Supabase after uploads (see "This week" below)
static volatile bool weekDirty = true;     // fetch again soon
static volatile uint32_t weekDirtyMs = 0;  // when it became dirty

static String twoDigits(int v) { return (v < 10 ? "0" : "") + String(v); }

static String clockStr(time_t t) {
  if (t < 1600000000) return "--:--";
  struct tm tmv;
  localtime_r(&t, &tmv);
  return twoDigits(tmv.tm_hour) + ":" + twoDigits(tmv.tm_min);
}

// POST a JSON body to a Supabase function (path like /rest/v1/rpc/...).
// Returns the HTTP status (<= 0 = Supabase could not be reached); resp = the answer.
static int rpcPost(const char *path, const String &body, String &resp) {
  resp = "";
  String url = cfg.url;
  while (url.endsWith("/")) url.remove(url.length() - 1);
  url += path;
  WiFiClientSecure client;
  client.setCACert(SUPABASE_ROOT_CAS);
  HTTPClient http;
  http.setTimeout(20000);
  if (!http.begin(client, url)) return -100;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("apikey", cfg.key);
  // Legacy anon keys are JWTs and also go in Authorization. New sb_publishable_
  // keys must only go in the apikey header.
  if (cfg.key.startsWith("eyJ")) http.addHeader("Authorization", "Bearer " + cfg.key);
  int code = http.POST(body);
  if (code > 0) resp = http.getString();
  http.end();
  if (code != 200) Serial.printf("%s: HTTP %d %s\n", path, code, resp.substring(0, 200).c_str());
  return code;
}

static bool deliver(JsonDocument &doc, const char *key, bool important, uint32_t atMs);

// A reading of the Atom's own inlets (only with "This Atom also reads a machine")
static bool doSend() {
  JsonDocument doc;
  JsonObject p = doc["payload"].to<JsonObject>();
  p["machine"] = cfg.machine;
  p["kind"] = "washer";  // washer | boiler | canteen | other (used when the device is first seen)
  p["device"] = WiFi.macAddress();
  p["fw"] = FW_VERSION;
  p["boot"] = bootId;
  p["seq"] = ++sendSeq;
  p["uptime_s"] = (uint32_t)(millis() / 1000);
  if (WiFi.status() == WL_CONNECTED) p["rssi"] = WiFi.RSSI();
  JsonArray arr = p["channels"].to<JsonArray>();
  for (int i = 0; i < NUM_CH; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["name"] = CH_NAMES[i];
    o["enabled"] = st[i].en;
    o["pulses"] = (unsigned long long)getPulses(i);
    o["lpp"] = cfg.ch[i].lpp;
    o["litres"] = litres(i);
  }
  bool ok = deliver(doc, WiFi.macAddress().c_str(), false, millis());
  lastSendMsg = ok ? "kept " + clockStr(time(nullptr)) + ", sending" : String("flash full");
  return ok;
}

// ----------------------------------------------------------------------------
// Gateway: readings from the XIAO readers over ESP-NOW
// ----------------------------------------------------------------------------
struct NodeInfo {
  bool used;
  uint8_t mac[6];
  char machine[33];
  uint32_t boot, seq;
  uint32_t lastSeenMs;
  int8_t rssi;
  uint16_t battMv;
  uint8_t run;     // LINK_RUN_* / LINK_KEEPALIVE flags of the last packet
  bool offReported;  // reported to Supabase as switched off (silent), waiting for it to come back
  uint16_t offK;     // switched-off reports for this boot (gives the event numbers -1, -2, -3...)
  uint32_t offTryMs; // last attempt to report it
  uint8_t ver;        // link version of the reader (1 = cannot be asked to open SETUP)
  uint8_t cmdPending; // LINK_CMD_* to send in the next answer
  uint32_t setupMs;   // when it was told to open SETUP (its silence is not "machine off" for a while)
  uint8_t nch;
  uint8_t enabled[LINK_MAX_CH];
  char chName[LINK_MAX_CH][9];
  uint64_t pulses[LINK_MAX_CH];
  float lpp[LINK_MAX_CH];
  char status[24];
  bool heard;         // heard since this Atom started (false = remembered from flash, waiting for it)
  uint8_t power;      // 0 = battery (sends every few minutes), 1 = always on (sends every minute)
};

static const int MAX_NODES = 24;
static const uint32_t SETUP_QUIET_MS = 20UL * 60 * 1000;  // a reader in SETUP is silent up to 15 min
static NodeInfo nodes[MAX_NODES];
static portMUX_TYPE nodesMux = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t rxQueue = nullptr;   // radio -> gateway task
static QueueHandle_t upQueue = nullptr;   // gateway task -> sender task
static bool gatewayRunning = false;
static uint32_t gwReceived = 0, gwBadKey = 0;  // only written by the gateway task

static String macStr(const uint8_t *m) {
  char b[18];
  snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return b;
}

// The reader list is kept in flash, so after the Atom restarts its readers are
// still listed ("waiting") until each one sends again. Only what does not change
// at every reading is saved (name, inlets, power mode), and only when it changes.
struct __attribute__((packed)) SavedNode {
  uint8_t mac[6];
  char machine[33];
  uint8_t power;
  uint8_t ver;
  uint8_t nch;
  uint8_t enabled[LINK_MAX_CH];
  char chName[LINK_MAX_CH][9];
  float lpp[LINK_MAX_CH];
};
static const uint8_t NODES_SAVE_VERSION = 1;
static volatile bool nodesDirty = false;   // the saved list is out of date

static void loadNodes() {
  SavedNode saved[MAX_NODES];
  prefs.begin("nodes", true);
  size_t len = prefs.getBytesLength("list");
  bool ok = prefs.getUChar("v", 0) == NODES_SAVE_VERSION && len && len <= sizeof saved && len % sizeof(SavedNode) == 0 &&
            prefs.getBytes("list", saved, len) == len;
  prefs.end();
  if (!ok) return;
  int count = len / sizeof(SavedNode);
  portENTER_CRITICAL(&nodesMux);
  for (int i = 0; i < count && i < MAX_NODES; i++) {
    NodeInfo &n = nodes[i];
    memset(&n, 0, sizeof n);
    n.used = true;
    n.heard = false;  // not "switched off": run has no LINK_KEEPALIVE until it is heard
    memcpy(n.mac, saved[i].mac, 6);
    memcpy(n.machine, saved[i].machine, sizeof n.machine);
    n.machine[sizeof n.machine - 1] = 0;
    n.power = saved[i].power;
    n.ver = saved[i].ver;
    n.nch = saved[i].nch > LINK_MAX_CH ? LINK_MAX_CH : saved[i].nch;
    for (int c = 0; c < LINK_MAX_CH; c++) {
      n.enabled[c] = saved[i].enabled[c];
      memcpy(n.chName[c], saved[i].chName[c], 9);
      n.chName[c][8] = 0;
      n.lpp[c] = saved[i].lpp[c];
    }
    strncpy(n.status, "waiting", sizeof n.status - 1);
  }
  portEXIT_CRITICAL(&nodesMux);
  Serial.printf("Reader list: %d reader(s) remembered, waiting for them to send\n", count);
}

// Called by the sender task (flash writes are slow: not in the radio task)
static void saveNodesIfDirty() {
  static uint32_t lastSave = 0;
  if (!nodesDirty || millis() - lastSave < 5000) return;
  lastSave = millis();
  SavedNode saved[MAX_NODES];
  int count = 0;
  memset(saved, 0, sizeof saved);
  portENTER_CRITICAL(&nodesMux);
  nodesDirty = false;
  for (int i = 0; i < MAX_NODES; i++) {
    const NodeInfo &n = nodes[i];
    if (!n.used) continue;
    SavedNode &s = saved[count++];
    memcpy(s.mac, n.mac, 6);
    memcpy(s.machine, n.machine, sizeof s.machine);
    s.power = n.power;
    s.ver = n.ver;
    s.nch = n.nch;
    for (int c = 0; c < LINK_MAX_CH; c++) {
      s.enabled[c] = n.enabled[c];
      memcpy(s.chName[c], n.chName[c], 9);
      s.lpp[c] = n.lpp[c];
    }
  }
  portEXIT_CRITICAL(&nodesMux);
  prefs.begin("nodes", false);
  if (count) prefs.putBytes("list", saved, count * sizeof(SavedNode));
  else prefs.remove("list");
  prefs.putUChar("v", NODES_SAVE_VERSION);
  prefs.end();
  Serial.printf("Reader list saved (%d reader(s))\n", count);
}

#if ESP_IDF_VERSION_MAJOR >= 5
static void onLinkRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  const uint8_t *mac = info->src_addr;
  int8_t rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
#else
static void onLinkRecv(const uint8_t *mac, const uint8_t *data, int len) {
  int8_t rssi = 0;
#endif
  if (!rxQueue || len < 4) return;
  uint8_t ver = data[2];
  bool v2 = ver == LINK_VERSION && len == (int)sizeof(LinkReading);
  bool v1 = ver == LINK_VERSION_V1 && len == (int)sizeof(LinkReadingV1);
  if (!v1 && !v2) return;
  RxItem it;
  memset(&it, 0, sizeof it);
  memcpy(it.mac, mac, 6);
  it.rssi = rssi;
  it.ver = ver;
  it.rxMs = millis();
  if (v2) {
    memcpy(&it.r, data, sizeof it.r);
  } else {
    // Older reader: same fields up to the tag, no running input
    memcpy(&it.r, data, offsetof(LinkReadingV1, tag));
    memcpy(&it.r.tag, data + offsetof(LinkReadingV1, tag), sizeof it.r.tag);
  }
  if (it.r.magic != LINK_MAGIC || it.r.type != LINK_READING) return;
  // The tag covers the packet as it was sent (so check it before the copy is changed)
  it.tagOk = it.r.tag == link_tag(cfg.meshKey.c_str(), data, len);
  if (it.r.nev > LINK_MAX_EV) it.r.nev = LINK_MAX_EV;
  xQueueSend(rxQueue, &it, 0);
}

static void sendAck(const RxItem &it, uint8_t cmd) {
  LinkAck a;
  memset(&a, 0, sizeof a);
  a.magic = LINK_MAGIC;
  a.version = it.ver;  // older readers only accept an answer of their own version (and size)
  a.type = LINK_ACK;
  a.boot = it.r.boot;
  a.seq = it.r.seq;
  a.channel = (uint8_t)WiFi.channel();
  a.rssi = it.rssi;
  memcpy(a.dest, it.mac, 6);
  size_t len = sizeof a;
  if (it.ver == LINK_VERSION_V1) {
    len = sizeof(LinkAckV1);  // no cmd: the tag goes where cmd is
    uint64_t t = link_tag(cfg.meshKey.c_str(), &a, len);
    memcpy((uint8_t *)&a + offsetof(LinkAckV1, tag), &t, sizeof t);
  } else {
    a.cmd = cmd;
    a.tag = link_tag(cfg.meshKey.c_str(), &a, sizeof a);
  }
  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof peer);
  memcpy(peer.peer_addr, it.mac, 6);
  peer.channel = 0;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;
  bool added = esp_now_add_peer(&peer) == ESP_OK;
  esp_now_send(it.mac, (const uint8_t *)&a, len);
  if (added) {
    delay(5);
    esp_now_del_peer(it.mac);
  }
}

static void gatewayTask(void *) {
  RxItem it;
  for (;;) {
    if (xQueueReceive(rxQueue, &it, portMAX_DELAY) != pdTRUE) continue;
    if (!it.tagOk) { gwBadKey++; continue; }
    it.r.machine[sizeof it.r.machine - 1] = 0;
    it.r.kind[sizeof it.r.kind - 1] = 0;
    it.r.fw[sizeof it.r.fw - 1] = 0;
    if (it.r.nch > LINK_MAX_CH) it.r.nch = LINK_MAX_CH;
    // A command waiting for this reader goes in the answer (version 2 readers only)
    uint8_t cmd = LINK_CMD_NONE;
    if (it.ver != LINK_VERSION_V1) {
      portENTER_CRITICAL(&nodesMux);
      for (int i = 0; i < MAX_NODES; i++)
        if (nodes[i].used && memcmp(nodes[i].mac, it.mac, 6) == 0 && nodes[i].cmdPending) {
          cmd = nodes[i].cmdPending;
          nodes[i].cmdPending = LINK_CMD_NONE;
          nodes[i].setupMs = millis() | 1;
          strncpy(nodes[i].status, "SETUP opened", sizeof nodes[i].status - 1);
        }
      portEXIT_CRITICAL(&nodesMux);
    }
    sendAck(it, cmd);  // answer first: the reader waits only ~120 ms
    if (cmd) Serial.printf("Reader %s: asked to open SETUP\n", macStr(it.mac).c_str());
    gwReceived++;
#ifdef XIAO_GATEWAY
    xiaoLedOnMs = millis() | 1;  // LED flash: a reading arrived
#endif

    bool isNew = true;
    portENTER_CRITICAL(&nodesMux);
    int idx = -1, freeIdx = -1, oldest = 0;
    for (int i = 0; i < MAX_NODES; i++) {
      if (nodes[i].used && memcmp(nodes[i].mac, it.mac, 6) == 0) { idx = i; break; }
      if (!nodes[i].used && freeIdx < 0) freeIdx = i;
      if (nodes[i].lastSeenMs < nodes[oldest].lastSeenMs) oldest = i;
    }
    if (idx < 0) { idx = freeIdx >= 0 ? freeIdx : oldest; memset(&nodes[idx], 0, sizeof nodes[idx]); }
    NodeInfo &n = nodes[idx];
    // The same reading again (our answer got lost): answer, but do not upload twice
    if (n.used && n.boot == it.r.boot && it.r.seq <= n.seq) isNew = false;
    // Machine switched off? A mains powered reader that restarted was off since we last heard it
    // (unless that silence was already reported); one that comes back with no restart is "back".
    it.offN = it.backN = 0;
    bool inSetup = n.setupMs && it.rxMs - n.setupMs < SETUP_QUIET_MS;  // silent / restarting on purpose
    if (isNew && n.used && (n.run & LINK_KEEPALIVE)) {
      if (n.boot != it.r.boot) {
        // Off only when it started from no power (not a restart after settings or an update)
        if (!n.offReported && !inSetup && (it.r.run & LINK_POWERED_UP)) {
          it.offN = -1;  // first event number of the new boot (the reader's own numbers start at 1)
          it.offAgoS = (it.rxMs - n.lastSeenMs) / 1000;
        }
        n.offReported = false;
        n.offK = it.offN ? 1 : 0;
      } else if (n.offReported) {
        it.backN = -(int32_t)(2 * n.offK);
        n.offReported = false;
      }
    } else if (n.used && n.boot != it.r.boot) {
      n.offReported = false;
      n.offK = 0;
    }
    // Name, inlets or power mode new / changed: save the list again
    bool changed = !n.used || n.power != it.r.power || n.ver != it.ver || n.nch != it.r.nch ||
                   strncmp(n.machine, it.r.machine, sizeof n.machine) != 0;
    for (int c = 0; c < it.r.nch && !changed; c++)
      changed = n.enabled[c] != it.r.ch[c].enabled || strncmp(n.chName[c], it.r.ch[c].name, 8) != 0 || n.lpp[c] != it.r.ch[c].lpp;
    if (changed) nodesDirty = true;
    if (!n.heard && n.used) n.status[0] = 0;  // was "waiting" (remembered from before the restart)
    n.used = true;
    n.heard = true;
    n.power = it.r.power;
    memcpy(n.mac, it.mac, 6);
    strncpy(n.machine, it.r.machine, sizeof n.machine);
    n.boot = it.r.boot;
    if (isNew) n.seq = it.r.seq;
    n.lastSeenMs = millis();
    n.rssi = it.rssi;
    n.battMv = it.r.battery_mv;
    n.run = it.r.run;
    n.ver = it.ver;
    n.nch = it.r.nch;
    for (int c = 0; c < n.nch; c++) {
      n.enabled[c] = it.r.ch[c].enabled;
      memcpy(n.chName[c], it.r.ch[c].name, 8);
      n.chName[c][8] = 0;
      n.pulses[c] = it.r.ch[c].pulses;
      n.lpp[c] = it.r.ch[c].lpp;
    }
    // A "still here" is only uploaded when it carries changes
    bool upload = isNew && (!(it.r.run & LINK_ALIVE_ONLY) || it.r.nev || it.offN || it.backN);
    if (upload) strncpy(n.status, "queued", sizeof n.status);
    portEXIT_CRITICAL(&nodesMux);

    if (upload && xQueueSend(upQueue, &it, 0) != pdTRUE) {
      RxItem dropped;  // queue full: drop the oldest, the totals are in the next reading anyway
      xQueueReceive(upQueue, &dropped, 0);
      xQueueSend(upQueue, &it, 0);
    }
    if (!upload && isNew) continue;  // "still here": nothing to print
    Serial.printf("Reader %s (%s): reading %lu, %d dBm%s%s\n", macStr(it.mac).c_str(), it.r.machine,
                  (unsigned long)it.r.seq, it.rssi, isNew ? "" : " (repeat)",
                  (it.r.run & LINK_RUN_IN_USE) ? ((it.r.run & LINK_RUN_ACTIVE) ? ", machine running" : ", machine stopped") : "");
  }
}

static void setNodeStatus(const uint8_t *mac, const String &msg) {
  portENTER_CRITICAL(&nodesMux);
  for (int i = 0; i < MAX_NODES; i++)
    if (nodes[i].used && memcmp(nodes[i].mac, mac, 6) == 0) strncpy(nodes[i].status, msg.c_str(), sizeof nodes[i].status - 1);
  portEXIT_CRITICAL(&nodesMux);
}

// ----------------------------------------------------------------------------
// Readings waiting to be sent (see backlog.h)
// Every reading is first kept in the flash with the time it was received, then
// sent from there, oldest first (up to 25 per call), when Supabase can be
// reached. Supabase stores it at that time ("at"), not at the time it arrives.
// ----------------------------------------------------------------------------
static Backlog backlog;
static const size_t BACKLOG_MAX_BYTES = 1024UL * 1024;  // ~4000 readings (LittleFS partition: 1.5 MB)
static const int BATCH_MAX = 25;
static const size_t BATCH_BYTES = 9000;
static const uint32_t HEARTBEAT_MS = 10UL * 60 * 1000;
static bool batchRpc = true;        // submit_readings exists (false: older SQL, one reading per call)
static bool singleNext = false;     // the last batch was refused: try the first reading alone
static uint32_t flushWaitUntil = 0; // millis() before which no new attempt is made
static volatile uint32_t backlogSent = 0;

static bool clockOk() { return time(nullptr) > 1700000000; }

// A long outage fills the flash: then the plain readings of one meter are kept
// further apart (every reading while it is nearly empty, then one per 5 / 15 /
// 30 / 60 min). The totals are cumulative, so no water is lost, only detail.
// Start / stop events are always kept.
static uint32_t backlogSpacingMs() {
  float f = backlog.fill();
  if (f < 0.10f) return 0;
  if (f < 0.25f) return 5UL * 60000;
  if (f < 0.50f) return 15UL * 60000;
  if (f < 0.75f) return 30UL * 60000;
  return 60UL * 60000;
}

// Per meter: when its last reading was kept, and the newest one not kept yet
// (it is kept when its turn comes, so the latest totals always get through)
struct PendingReading {
  char key[24];
  uint32_t storedMs;
  bool has;
  std::string data;
};
static const int PENDING_SLOTS = MAX_NODES + 2;
static PendingReading pending[PENDING_SLOTS];

static bool backlogPush(const std::string &d) { return backlog.push((const uint8_t *)d.data(), d.size()); }

// Index of the slot for this meter (an int: the Arduino IDE declares functions before the struct)
static int pendingSlot(const char *key) {
  int freeI = -1, oldest = 0;
  for (int i = 0; i < PENDING_SLOTS; i++) {
    if (pending[i].key[0] && strcmp(pending[i].key, key) == 0) return i;
    if (!pending[i].key[0] && freeI < 0) freeI = i;
    if (pending[i].storedMs < pending[oldest].storedMs) oldest = i;
  }
  int idx = freeI >= 0 ? freeI : oldest;
  PendingReading &s = pending[idx];
  if (s.has) backlogPush(s.data);  // slot reused: keep what it held
  strncpy(s.key, key, sizeof s.key - 1);
  s.key[sizeof s.key - 1] = 0;
  s.storedMs = 0;
  s.has = false;
  s.data.clear();
  return idx;
}

// Keep one reading (doc["payload"], without the token) to be sent.
// key: the meter (MAC). important: always kept (start / stop events).
// atMs: millis() when the reading was received. False = no room.
static bool deliver(JsonDocument &doc, const char *key, bool important, uint32_t atMs) {
  JsonObject p = doc["payload"].as<JsonObject>();
  p.remove("token");
  if (clockOk()) {
    p["at"] = (uint32_t)(time(nullptr) - (time_t)((millis() - atMs) / 1000));
  } else {  // no Internet time yet: worked out later (same power-up only)
    p["_ms"] = atMs;
    p["_b"] = bootId;
  }
  size_t n = measureMsgPack(p);
  if (!n || n > Backlog::REC_MAX) return false;
  std::string buf(n, '\0');
  serializeMsgPack(p, &buf[0], n);

  PendingReading &s = pending[pendingSlot(key)];
  uint32_t gap = backlogSpacingMs();
  if (important || !gap || !s.storedMs || millis() - s.storedMs >= gap) {
    s.has = false;  // a newer reading: it replaces the one waiting
    s.data.clear();
    s.storedMs = millis() | 1;
    return backlogPush(buf);
  }
  s.data.swap(buf);
  s.has = true;
  return true;
}

// Keep the waiting readings whose turn has come
static void flushPending() {
  uint32_t gap = backlogSpacingMs();
  for (int i = 0; i < PENDING_SLOTS; i++) {
    PendingReading &s = pending[i];
    if (!s.has || (gap && millis() - s.storedMs < gap)) continue;
    backlogPush(s.data);
    s.has = false;
    s.data.clear();
    s.storedMs = millis() | 1;
  }
}

// A reading kept before the clock was set: its time, if it can be worked out
static void fixTime(JsonObject o) {
  if (o["_ms"].isNull()) return;
  if (o["_b"].as<uint32_t>() == bootId && clockOk())
    o["at"] = (uint32_t)(time(nullptr) - (time_t)((millis() - o["_ms"].as<uint32_t>()) / 1000));
  o.remove("_ms");
  o.remove("_b");
}

// Send what is waiting, oldest first. clockWaited: the Internet clock had its
// chance (readings kept before it was set get their time from it).
static void flushBacklog(bool clockWaited) {
  if (!backlog.count() || (int32_t)(millis() - flushWaitUntil) < 0) return;
  if (!clockOk() && !clockWaited) return;
  if (cfg.url.isEmpty() || cfg.key.isEmpty() || cfg.token.isEmpty()) {
    noteCloud(400, cfg.url.isEmpty() ? "no URL" : cfg.key.isEmpty() ? "no API key" : "no token");
    flushWaitUntil = millis() + 60000;
    return;
  }
  for (int round = 0; round < 4 && backlog.count(); round++) {
    bool single = !batchRpc || singleNext;
    JsonDocument items;
    JsonArray arr = items.to<JsonArray>();
    String macs[BATCH_MAX];
    int nMacs = 0;
    Backlog::Pos pos;
    int damaged = 0;
    int n = backlog.peek(single ? 1 : BATCH_MAX, BATCH_BYTES, [&](const uint8_t *d, size_t len) {
      JsonDocument rec;
      if (deserializeMsgPack(rec, d, len) || !rec.is<JsonObject>() || (rec["device"] | "")[0] == 0) {
        damaged++;  // cannot be read back: dropped (an empty reading would become an "unnamed" meter)
        return true;
      }
      JsonObject o = rec.as<JsonObject>();
      fixTime(o);
      String mac = o["device"] | "";
      bool seen = false;
      for (int i = 0; i < nMacs && !seen; i++) seen = macs[i] == mac;
      if (!seen && nMacs < BATCH_MAX) macs[nMacs++] = mac;
      arr.add(o);
      return true;
    }, pos);
    if (!n) return;
    if (damaged) Serial.printf("Backlog: %d damaged reading(s) dropped\n", damaged);
    if (!arr.size()) {  // only damaged ones: nothing to send
      backlog.commit(pos);
      continue;
    }

    JsonDocument req;
    if (single) {
      req["payload"] = arr[0];
      req["payload"]["token"] = cfg.token;
    } else {
      req["payload"]["token"] = cfg.token;
      req["payload"]["items"] = arr;
    }
    String body, resp;
    serializeJson(req, body);
    int code = rpcPost(single ? RPC_PATH : RPC_BATCH_PATH, body, resp);
    JsonDocument r;
    bool parsed = code == 200 && !deserializeJson(r, resp) && r.is<JsonObject>();
    bool ok = parsed && r["ok"] == true;
    String err = parsed ? String(r["error"] | "") : String();

    if (ok || (parsed && single && err != "token")) {
      // Stored (or, alone, refused for good: a bad reading must not block the others)
      if (!ok) Serial.printf("Backlog: reading refused by Supabase (%s), skipped\n", err.c_str());
      backlog.commit(pos);
      backlogSent += n;
      singleNext = false;
      noteCloud(200);
      weekDirty = true;
      weekDirtyMs = millis();
      String msg = "sent " + clockStr(time(nullptr));
      String me = WiFi.macAddress();
      for (int i = 0; i < nMacs; i++) {
        if (macs[i] == me) { lastSendMsg = msg; lastSendOk = true; lastSendOkAt = time(nullptr); continue; }
        uint8_t m[6];
        if (sscanf(macs[i].c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6)
          setNodeStatus(m, backlog.count() ? String("sending backlog") : msg);
      }
      if (n > 1 || backlog.count()) Serial.printf("Backlog: %d sent, %lu waiting\n", n, (unsigned long)backlog.count());
      continue;
    }
    // Not sent: try again later
    if (code == 404 && !single) {  // older SQL without submit_readings: one by one
      Serial.println("Backlog: submit_readings missing (run 20261211000000_offline_backlog.sql), sending one by one");
      batchRpc = false;
      continue;
    }
    if (code <= 0) {
      noteCloud(code);
      flushWaitUntil = millis() + 30000;
    } else {
      String msg = err == "token" ? "wrong token" : code == 401 ? "wrong API key" : code == 404 ? "run SQL setup" : "error " + String(code);
      noteCloud(code == 200 ? 400 : code, msg.c_str());
      if (!single && err != "token" && code != 401) {
        singleNext = true;  // something in this batch: try the first one alone
        flushWaitUntil = millis() + 5000;
      } else {
        flushWaitUntil = millis() + 60000;
      }
      if (cfg.ownMeter) { lastSendMsg = msg; lastSendOk = false; }
    }
    return;
  }
}

// "Still here" to Supabase every 10 min (for the e-mail alert when the Atom goes silent)
static void maybeHeartbeat() {
  static uint32_t last = 0;
  static bool done = false;
  if (done && millis() - last < HEARTBEAT_MS) return;
  if (cfg.url.isEmpty() || cfg.key.isEmpty() || cfg.token.isEmpty()) return;
  JsonDocument d;
  JsonObject p = d["payload"].to<JsonObject>();
  p["token"] = cfg.token;
  p["report"] = "heartbeat";
  p["device"] = WiFi.macAddress();
  p["machine"] = cfg.machine;
  p["fw"] = FW_VERSION;
  p["ip"] = WiFi.localIP().toString();
  p["backlog"] = backlog.count();
  String body, resp;
  serializeJson(d, body);
  int code = rpcPost(RPC_PATH, body, resp);
  done = true;
  last = millis();
  if (code <= 0) {
    noteCloud(code);
    last = millis() - HEARTBEAT_MS + 60000;  // again in 1 min
  } else if (code == 200 && resp.indexOf("\"ok\":true") >= 0) {
    noteCloud(200);
  }  // older SQL answers "payload": nothing to show
}

// Called by the sender task: upload what the readers sent
static void uploadNodeReadings() {
  if (!upQueue) return;
  RxItem it;
  while (xQueueReceive(upQueue, &it, 0) == pdTRUE) {  // with or without Internet: kept until sent
    JsonDocument doc;
    JsonObject p = doc["payload"].to<JsonObject>();
    p["machine"] = it.r.machine;
    p["kind"] = it.r.kind;
    p["device"] = macStr(it.mac);
    p["fw"] = it.r.fw;
    p["board"] = "xiao-esp32c6";
    p["boot"] = it.r.boot;
    p["seq"] = it.r.seq;
    p["uptime_s"] = it.r.uptime_s;
    p["rssi"] = it.rssi;
    p["wakes"] = it.r.wakes;
    // A plain number: serialized() would put the text "3.72" raw into the MessagePack
    // record kept in flash, which then cannot be read back (the reading was lost).
    if (it.r.battery_mv > 2000) p["battery_v"] = (double)(it.r.battery_mv / 10) / 100.0;
    p["power"] = it.r.power ? "always_on" : "battery";
    p["link"] = "espnow";
    p["via"] = WiFi.macAddress();
    JsonArray arr = p["channels"].to<JsonArray>();
    for (int c = 0; c < it.r.nch; c++) {
      JsonObject o = arr.add<JsonObject>();
      char name[9] = {0};
      memcpy(name, it.r.ch[c].name, 8);
      o["name"] = name;
      o["enabled"] = it.r.ch[c].enabled != 0;
      o["pulses"] = (unsigned long long)it.r.ch[c].pulses;
      o["lpp"] = it.r.ch[c].lpp;
      o["litres"] = (double)it.r.ch[c].pulses * (double)it.r.ch[c].lpp;
    }
    // Machine running: state now and each start / stop, as "seconds ago" counted
    // back from when the Atom received the reading ("at"; the reader's clock only
    // counts from its power-up; Supabase turns it into a time)
    if ((it.r.run & LINK_RUN_IN_USE) || it.offN || it.backN) {
      JsonObject run = p["run"].to<JsonObject>();
      if (it.r.run & LINK_RUN_IN_USE) run["active"] = (it.r.run & LINK_RUN_ACTIVE) != 0;
      JsonArray evs = run["events"].to<JsonArray>();
      if (it.offN) {  // switched off since the last time we heard it
        JsonObject o = evs.add<JsonObject>();
        o["n"] = it.offN;
        o["on"] = false;
        o["power_off"] = true;
        o["ago_s"] = it.offAgoS;
      }
      if (it.backN) {  // back after a silence that was reported as "off" (no restart)
        JsonObject o = evs.add<JsonObject>();
        o["n"] = it.backN;
        o["on"] = (it.r.run & LINK_RUN_ACTIVE) != 0;
        o["ago_s"] = 0;
      }
      for (int e = 0; e < it.r.nev; e++) {
        const LinkRunEvent &ev = it.r.ev[e];
        JsonObject o = evs.add<JsonObject>();
        o["n"] = ev.n;
        o["on"] = (ev.on & LINK_EV_ON) != 0;
        if (ev.on & LINK_EV_POWERUP) o["power_up"] = true;
        o["ago_s"] = it.r.uptime_s >= ev.t_s ? it.r.uptime_s - ev.t_s : 0;
      }
    }
    // Start / stop events are always kept; plain readings may be spaced out in a long outage
    bool important = it.r.nev || it.offN || it.backN;
    bool ok = deliver(doc, macStr(it.mac).c_str(), important, it.rxMs);
    setNodeStatus(it.mac, !ok ? String("flash full") : cloudState == CLOUD_OK ? String("sending") : String("kept (offline)"));
  }
}

// ----------------------------------------------------------------------------
// This week (Monday 00:00 to Sunday 24:00, local time)
// The litres used this week come from Supabase (view daily_usage, the same
// numbers as the web page), so they survive restarts and match the page.
// Between fetches the screen adds the pulses counted since the last reading
// the server has (view latest_totals).
// ----------------------------------------------------------------------------
struct WeekInfo {
  char mac[18];
  uint8_t nch;
  char ch[LINK_MAX_CH][9];
  double litres[LINK_MAX_CH];    // used this week, up to the server's last reading
  uint64_t pulses[LINK_MAX_CH];  // counter in the server's last reading
  bool hasPulses[LINK_MAX_CH];
};
static const int MAX_WEEK = 40;
static WeekInfo weekInfo[MAX_WEEK];
static int weekCount = 0;
static char weekStart[11] = "";   // Monday of the loaded week ("" = not loaded yet)
static portMUX_TYPE weekMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t weekFetchedMs = 0, weekTriedMs = 0;
static const uint32_t WEEK_REFRESH_MS = 30UL * 60 * 1000;  // also refresh every 30 min
static const uint32_t WEEK_RETRY_MS = 60UL * 1000;

// Monday of the current week as YYYY-MM-DD (local time). False until the clock is set.
static bool mondayKey(char out[11]) {
  time_t now = time(nullptr);
  if (now < 1600000000) return false;
  struct tm t;
  localtime_r(&now, &t);
  t.tm_mday -= (t.tm_wday + 6) % 7;  // tm_wday: 0 = Sunday
  t.tm_hour = 12;                    // midday: safe on clock-change days
  t.tm_min = t.tm_sec = 0;
  t.tm_isdst = -1;
  time_t mon = mktime(&t);
  localtime_r(&mon, &t);
  strftime(out, 11, "%Y-%m-%d", &t);
  return true;
}

static bool supabaseGet(const String &pathAndQuery, JsonDocument &doc) {
  if (cfg.url.isEmpty() || cfg.key.isEmpty()) return false;
  String url = cfg.url;
  while (url.endsWith("/")) url.remove(url.length() - 1);
  url += "/rest/v1/" + pathAndQuery;
  WiFiClientSecure client;
  client.setCACert(SUPABASE_ROOT_CAS);
  HTTPClient http;
  http.setTimeout(20000);
  if (!http.begin(client, url)) return false;
  http.addHeader("apikey", cfg.key);
  if (cfg.key.startsWith("eyJ")) http.addHeader("Authorization", "Bearer " + cfg.key);
  http.addHeader("Accept", "application/json");
  int code = http.GET();
  noteCloud(code);
  bool ok = false;
  if (code == 200) ok = !deserializeJson(doc, http.getString()) && doc.is<JsonArray>();
  else Serial.printf("Week fetch: HTTP %d for %s\n", code, pathAndQuery.c_str());
  http.end();
  return ok;
}

// Built by fetchWeek(), then copied into weekInfo
static WeekInfo weekTmp[MAX_WEEK];
static int weekTmpCount = 0;

// Entry for (mac, channel) in weekTmp, added when missing. Returns the channel slot or -1.
// (No WeekInfo in the parameters: the Arduino IDE declares functions before the struct.)
static int weekSlot(const char *mac, const char *ch) {
  WeekInfo *arr = weekTmp;
  int &count = weekTmpCount;
  int i = 0;
  for (; i < count; i++) if (strcmp(arr[i].mac, mac) == 0) break;
  if (i == count) {
    if (count >= MAX_WEEK) return -1;
    memset(&arr[i], 0, sizeof arr[i]);
    strncpy(arr[i].mac, mac, sizeof arr[i].mac - 1);
    count++;
  }
  WeekInfo &w = arr[i];
  for (int c = 0; c < w.nch; c++) if (strncmp(w.ch[c], ch, 8) == 0) return i * LINK_MAX_CH + c;
  if (w.nch >= LINK_MAX_CH) return -1;
  strncpy(w.ch[w.nch], ch, 8);
  return i * LINK_MAX_CH + w.nch++;
}

// This week's totals from device_week() (checks the ingest token: the data
// itself is readable only by logged-in users). Returns 1 = loaded, 0 = failed,
// -1 = the function does not exist yet (older SQL: use the old way).
static int fetchWeekRpc(const char *mon) {
  if (cfg.url.isEmpty() || cfg.key.isEmpty() || cfg.token.isEmpty()) return 0;
  String url = cfg.url;
  while (url.endsWith("/")) url.remove(url.length() - 1);
  url += "/rest/v1/rpc/device_week";
  JsonDocument req;
  req["p_token"] = cfg.token;
  req["p_from"] = mon;
  String body;
  serializeJson(req, body);

  WiFiClientSecure client;
  client.setCACert(SUPABASE_ROOT_CAS);
  HTTPClient http;
  http.setTimeout(20000);
  if (!http.begin(client, url)) return 0;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
  http.addHeader("apikey", cfg.key);
  if (cfg.key.startsWith("eyJ")) http.addHeader("Authorization", "Bearer " + cfg.key);
  int code = http.POST(body);
  if (code != 404) noteCloud(code);  // 404: older SQL, the views are tried next
  JsonDocument doc;
  bool ok = code == 200 && !deserializeJson(doc, http.getString()) && doc.is<JsonArray>();
  if (code != 200) Serial.printf("Week fetch: HTTP %d from device_week\n", code);
  http.end();
  if (code == 404) return -1;
  if (!ok) return 0;

  WeekInfo *tmp = weekTmp;
  for (JsonObject r : doc.as<JsonArray>()) {
    const char *mac = r["mac"] | "";
    if (!*mac) continue;
    int s = weekSlot(mac, r["channel"] | "Water");
    if (s < 0) continue;
    tmp[s / LINK_MAX_CH].litres[s % LINK_MAX_CH] += r["used_l"].as<double>();
    if (!r["pulses"].isNull()) {
      tmp[s / LINK_MAX_CH].pulses[s % LINK_MAX_CH] = r["pulses"].as<unsigned long long>();
      tmp[s / LINK_MAX_CH].hasPulses[s % LINK_MAX_CH] = true;
    }
  }
  return 1;
}

// Older SQL (before the login-only file): read the views with the publishable key.
static bool fetchWeekViews(const char *mon) {
  WeekInfo *tmp = weekTmp;

  // device id -> MAC
  JsonDocument devs;
  if (!supabaseGet("devices?select=id,mac", devs)) return false;
  auto macOf = [&](long id) -> const char * {
    for (JsonObject d : devs.as<JsonArray>()) if (d["id"].as<long>() == id) return d["mac"] | "";
    return "";
  };

  JsonDocument doc;
  if (!supabaseGet(String("daily_usage?select=device_id,channel,used_l&day=gte.") + mon, doc)) return false;
  for (JsonObject r : doc.as<JsonArray>()) {
    const char *mac = macOf(r["device_id"].as<long>());
    if (!*mac) continue;
    int s = weekSlot(mac, r["channel"] | "Water");
    if (s >= 0) tmp[s / LINK_MAX_CH].litres[s % LINK_MAX_CH] += r["used_l"].as<double>();
  }
  doc.clear();
  if (!supabaseGet("latest_totals?select=device_id,channel,pulses", doc)) return false;
  for (JsonObject r : doc.as<JsonArray>()) {
    const char *mac = macOf(r["device_id"].as<long>());
    if (!*mac || r["pulses"].isNull()) continue;
    int s = weekSlot(mac, r["channel"] | "Water");
    if (s < 0) continue;
    tmp[s / LINK_MAX_CH].pulses[s % LINK_MAX_CH] = r["pulses"].as<unsigned long long>();
    tmp[s / LINK_MAX_CH].hasPulses[s % LINK_MAX_CH] = true;
  }
  return true;
}

static bool fetchWeek() {
  char mon[11];
  if (!mondayKey(mon)) return false;
  weekTmpCount = 0;
  int r = fetchWeekRpc(mon);
  if (r < 0) {
    weekTmpCount = 0;
    if (!fetchWeekViews(mon)) return false;
  } else if (r == 0) {
    return false;
  }

  portENTER_CRITICAL(&weekMux);
  memcpy(weekInfo, weekTmp, sizeof(WeekInfo) * weekTmpCount);
  weekCount = weekTmpCount;
  memcpy(weekStart, mon, sizeof weekStart);
  portEXIT_CRITICAL(&weekMux);
  Serial.printf("Week from %s loaded: %d meters\n", mon, weekTmpCount);
  return true;
}

// Called by the sender task: refresh after uploads, every 30 min and when a new week starts.
static void maybeFetchWeek() {
  char mon[11];
  if (!mondayKey(mon)) return;
  bool newWeek = strcmp(mon, weekStart) != 0;
  bool due = newWeek || millis() - weekFetchedMs >= WEEK_REFRESH_MS ||
             (weekDirty && millis() - weekDirtyMs >= 5000);  // let a burst of uploads finish
  if (!due || (weekTriedMs && millis() - weekTriedMs < WEEK_RETRY_MS && !weekDirty)) return;
  weekTriedMs = millis();
  weekDirty = false;
  if (fetchWeek()) weekFetchedMs = millis();
}

// Litres used this week by one inlet. pulses/lpp: what the meter counts now.
// False when unknown (clock not set, not fetched yet, or never sent to Supabase).
static bool weekLitres(const String &mac, const char *ch, uint64_t pulses, float lpp, double &out) {
  char mon[11];
  if (!mondayKey(mon)) return false;
  bool ok = false;
  portENTER_CRITICAL(&weekMux);
  if (strcmp(mon, weekStart) == 0) {
    for (int i = 0; i < weekCount && !ok; i++) {
      if (strcmp(weekInfo[i].mac, mac.c_str()) != 0) continue;
      for (int c = 0; c < weekInfo[i].nch; c++) {
        if (strncmp(weekInfo[i].ch[c], ch, 8) != 0) continue;
        out = weekInfo[i].litres[c];
        if (weekInfo[i].hasPulses[c] && pulses > weekInfo[i].pulses[c])
          out += (double)(pulses - weekInfo[i].pulses[c]) * (double)lpp;
        ok = true;
        break;
      }
    }
  }
  portEXIT_CRITICAL(&weekMux);
  return ok;
}

// Called by the sender task: a mains powered reader that has been silent for
// 2.5 min was switched off with its machine. Report it as off from the last
// time we heard it (the reader's power-up later ends that period).
static const uint32_t SILENT_OFF_MS = 150UL * 1000;
static void reportSilentNodes() {
  for (int i = 0; i < MAX_NODES; i++) {
    NodeInfo n;
    portENTER_CRITICAL(&nodesMux);
    n = nodes[i];
    portEXIT_CRITICAL(&nodesMux);
    uint32_t now = millis();
    if (!n.used || !(n.run & LINK_KEEPALIVE) || n.offReported || now - n.lastSeenMs < SILENT_OFF_MS) continue;
    if (n.setupMs && now - n.setupMs < SETUP_QUIET_MS) continue;  // in SETUP (firmware update): not switched off
    if (n.offTryMs && now - n.offTryMs < 60000UL) continue;
    uint16_t k = n.offK + 1;
    char machine[34];
    strncpy(machine, n.machine, sizeof machine);
    machine[33] = 0;
    JsonDocument doc;
    JsonObject p = doc["payload"].to<JsonObject>();
    p["report"] = "power_off";
    p["device"] = macStr(n.mac);
    p["machine"] = machine;
    p["boot"] = n.boot;
    p["via"] = WiFi.macAddress();
    JsonObject o = p["run"]["events"].to<JsonArray>().add<JsonObject>();
    o["n"] = -(int32_t)(2 * k - 1);
    o["on"] = false;
    o["power_off"] = true;
    o["ago_s"] = (now - n.lastSeenMs) / 1000;
    bool ok = deliver(doc, macStr(n.mac).c_str(), true, now);
    Serial.printf("Reader %s (%s) silent for %lu s: machine off%s\n", macStr(n.mac).c_str(), machine,
                  (unsigned long)((now - n.lastSeenMs) / 1000), ok ? "" : " (not kept: flash full)");
    portENTER_CRITICAL(&nodesMux);
    if (nodes[i].used && memcmp(nodes[i].mac, n.mac, 6) == 0 && nodes[i].lastSeenMs == n.lastSeenMs) {
      nodes[i].offTryMs = now ? now : 1;
      if (ok) {
        nodes[i].offReported = true;
        nodes[i].offK = k;
        strncpy(nodes[i].status, "machine off", sizeof nodes[i].status - 1);
      }
    }
    portEXIT_CRITICAL(&nodesMux);
  }
}

static void startGateway() {
  if (gatewayRunning || !cfg.gateway) return;
  WiFi.setSleep(false);  // keep the radio listening for the readers
  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed"); return; }
  rxQueue = xQueueCreate(16, sizeof(RxItem));
  upQueue = xQueueCreate(24, sizeof(RxItem));
  esp_now_register_recv_cb(onLinkRecv);
  xTaskCreatePinnedToCore(gatewayTask, "gateway", 6144, nullptr, 5, nullptr, 0);
  gatewayRunning = true;
  Serial.printf("Gateway on: listening for readers on channel %d\n", (int)WiFi.channel());
}

// When nothing else talked to Supabase for a while, check it is still reachable,
// so the screen shows a lost Internet connection within a couple of minutes.
static const uint32_t CLOUD_CHECK_MS = 2UL * 60 * 1000;
static const uint32_t CLOUD_RETRY_MS = 30UL * 1000;  // faster while it is down
static void maybeCheckCloud() {
  uint32_t every = cloudState == CLOUD_DOWN || cloudState == CLOUD_UNKNOWN ? CLOUD_RETRY_MS : CLOUD_CHECK_MS;
  if (cloudCheckedMs && millis() - cloudCheckedMs < every) return;
  if (cfg.url.isEmpty()) { noteCloud(400, "no URL"); return; }
  String url = cfg.url;
  while (url.endsWith("/")) url.remove(url.length() - 1);
  url += "/auth/v1/health";
  WiFiClientSecure client;
  client.setCACert(SUPABASE_ROOT_CAS);
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(client, url)) { noteCloud(400, "bad URL"); return; }
  if (cfg.key.length()) http.addHeader("apikey", cfg.key);
  int code = http.GET();
  http.end();
  if (code <= 0) {
    Serial.printf("Internet check: Supabase not reachable (%d)\n", code);
    noteCloud(code);
  } else if (cloudState != CLOUD_ERROR) {
    noteCloud(200);  // it answered: the Internet works (a refused upload keeps showing until one succeeds)
  } else {
    cloudCheckedMs = millis();
  }
}

static void sendTask(void *) {
  uint32_t connectedAt = 0;
  uint32_t lastOwn = 0;
  bool firstOwn = false;
  for (;;) {
    // The Atom's own inlets: a reading every interval, with or without Internet
    if (cfg.ownMeter && !configMode) {
      uint32_t interval = (uint32_t)cfg.intervalMin * 60000UL;
      bool due = (!firstOwn && millis() >= FIRST_SEND_DELAY_MS) || (firstOwn && millis() - lastOwn >= interval);
      if (due || sendRequested) {
        firstOwn = true;
        lastOwn = millis();
        doSend();
      }
    }
    if (sendRequested) { sendRequested = false; flushWaitUntil = millis(); }  // "Send now": try again at once
    uploadNodeReadings();  // into the backlog (flash) first, then sent from there
    flushPending();
    if (!configMode && WiFi.status() == WL_CONNECTED) {
      if (connectedAt == 0) connectedAt = millis();
      reportSilentNodes();
      if (millis() - connectedAt >= 3000) {  // let DNS settle after connecting
        flushBacklog(millis() - connectedAt >= 120000);
        maybeHeartbeat();
        maybeFetchWeek();
        maybeCheckCloud();
      }
    } else {
      connectedAt = 0;
      if (cloudState != CLOUD_UNKNOWN) { cloudState = CLOUD_UNKNOWN; cloudCheckedMs = 0; }  // check again when Wi-Fi is back
    }
    saveNodesIfDirty();
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// ----------------------------------------------------------------------------
// Settings page
// ----------------------------------------------------------------------------
static String esc(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"': o += "&quot;"; break;
      case '\'': o += "&#39;"; break;
      default: o += c;
    }
  }
  return o;
}

static bool checkAuth() {
  if (configMode) return true;  // on the SETUP Wi-Fi, its password already protects the page
  if (!server.authenticate("admin", cfg.adminPass.c_str())) {
    server.requestAuthentication(BASIC_AUTH, "Water meter");
    return false;
  }
  return true;
}

static const char PAGE_HEAD[] PROGMEM = R"HTML(<!doctype html><html lang="en-IE"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Water meter</title><style>
body{font-family:system-ui,sans-serif;margin:0;padding:16px;background:#f4f6f8;color:#1b1f24;max-width:640px}
h1{font-size:20px;margin:0 0 4px}h2{font-size:16px;margin:20px 0 8px}
fieldset{border:1px solid #cdd3da;border-radius:8px;margin:0 0 12px;padding:10px 12px;background:#fff}
legend{font-weight:600;padding:0 4px}label{display:block;font-size:13px;margin:8px 0 2px;color:#4a5560}
input,select{width:100%;box-sizing:border-box;padding:8px;font-size:15px;border:1px solid #b9c1ca;border-radius:6px}
input[type=checkbox]{width:auto}button{padding:10px 16px;font-size:15px;border:0;border-radius:6px;background:#0b6bcb;color:#fff;margin-top:8px}
.muted{color:#6a7580;font-size:13px}.row{display:flex;gap:8px}.row>div{flex:1}
table{border-collapse:collapse;width:100%;background:#fff}td,th{border:1px solid #dde2e7;padding:6px;font-size:14px;text-align:left}
.warn{background:#fff4d6;border:1px solid #f0c94a;padding:8px;border-radius:6px;font-size:13px}
</style></head><body>)HTML";

static void handleRoot() {
  if (!checkAuth()) return;
  String h;
  h.reserve(9000);
  h += FPSTR(PAGE_HEAD);
  h += "<h1>Water meter &middot; " + esc(cfg.machine) + "</h1>";
  h += "<div class='muted'>Firmware " FW_VERSION " &middot; " + WiFi.macAddress() + "</div>";

  // Current status
  if (cfg.ownMeter) {
    h += "<h2>Current readings</h2><table><tr><th>Inlet</th><th>Pulses</th><th>Litres</th></tr>";
    for (int i = 0; i < NUM_CH; i++) {
      h += "<tr><td>" + String(CH_NAMES[i]) + (st[i].en ? "" : " (off)") + "</td><td>" +
           String((unsigned long long)getPulses(i)) + "</td><td>" + String(litres(i), 1) + "</td></tr>";
    }
    h += "</table>";
  }
  h += "<div class='muted'>Wi-Fi: " +
       (WiFi.status() == WL_CONNECTED ? esc(WiFi.SSID()) + " (" + WiFi.localIP().toString() + ", " + String(WiFi.RSSI()) + " dBm)" : String("not connected")) +
       (cfg.ownMeter ? " &middot; last send: " + esc(lastSendMsg) : String("")) + "</div>";
  h += "<div class='muted'>Readings waiting to be sent: " + String(backlog.count()) +
       (backlog.inFlash() ? " (kept in flash, " + String((int)(backlog.fill() * 100)) + "% full)" : String(" (RAM only: no LittleFS partition)")) +
       " &middot; sent from the backlog since start-up: " + String(backlogSent) +
       (backlog.dropped() ? " &middot; <b>" + String(backlog.dropped()) + " dropped (flash full)</b>" : String("")) + "</div>";

  // Readers heard over ESP-NOW
  if (cfg.gateway) {
    h += "<h2>XIAO readers</h2>";
    if (!gatewayRunning) h += "<div class='muted'>Starts when the Atom is on the Wi-Fi.</div>";
    else h += "<div class='muted'>Listening on channel " + String(WiFi.channel()) + " &middot; " + String(gwReceived) + " readings received" +
              (gwBadKey ? " &middot; " + String(gwBadKey) + " with a different network key" : String("")) + "</div>";
    h += "<table><tr><th>Reader</th><th>Last heard</th><th>Power</th><th>Signal</th><th>Battery</th><th>Pulses</th><th>Machine</th><th>Supabase</th></tr>";
    int shown = 0;
    for (int i = 0; i < MAX_NODES; i++) {
      NodeInfo n;
      portENTER_CRITICAL(&nodesMux);
      n = nodes[i];
      portEXIT_CRITICAL(&nodesMux);
      if (!n.used) continue;
      shown++;
      uint32_t ago = (millis() - n.lastSeenMs) / 1000;
      String pulses;
      for (int c = 0; c < n.nch; c++) {
        if (!n.enabled[c]) continue;
        if (pulses.length()) pulses += " / ";
        pulses += String((unsigned long long)n.pulses[c]);
      }
      char machine[34];
      strncpy(machine, n.machine, sizeof machine);
      machine[33] = 0;
      // Battery mode: the reader sleeps and is only heard at its next send ("Send every" on its page)
      String power = n.power == 1 ? String("always on<br><span class='muted'>every minute</span>")
                                  : String("<b>battery</b><br><span class='muted'>only at its next send</span>");
      String heard = !n.heard ? String("<b>not yet</b><br><span class='muted'>since the Atom restarted</span>")
                     : ago < 120 ? String(ago) + " s ago" : String(ago / 60) + " min ago";
      h += "<tr><td>" + esc(machine) + "<br><span class='muted'>" + macStr(n.mac) + "</span></td><td>" + heard + "</td><td>" + power + "</td><td>" +
           (n.heard ? String(n.rssi) + " dBm" : String("-")) + "</td><td>" +
           (n.heard && n.battMv > 2000 ? String(n.battMv / 1000.0f, 2) + " V" : String("-")) + "</td><td>" + (n.heard ? pulses : String("-")) + "</td><td>" +
           (n.offReported ? String("<b>switched off</b>") :
            (n.run & LINK_RUN_IN_USE) ? String((n.run & LINK_RUN_ACTIVE) ? "<b>running</b>" : "stopped") : String("-")) +
           "</td><td>" + esc(String(n.status)) +
           (n.ver >= LINK_VERSION ? "<form method='post' action='/reader-setup' style='margin:0'><input type='hidden' name='mac' value='" + macStr(n.mac) +
                    "'><button type='submit' style='padding:4px 8px;font-size:12px;margin-top:4px'>" +
                    (n.cmdPending ? String("Waiting...") : String("Open setup")) + "</button></form>" : String("")) +
           "<form method='post' action='/reader-forget' style='margin:0' onsubmit=\"return confirm('Remove this reader from the list? It comes back if it sends again.')\">"
           "<input type='hidden' name='mac' value='" + macStr(n.mac) +
           "'><button type='submit' style='padding:4px 8px;font-size:12px;margin-top:4px;background:#666'>Forget</button></form>"
           "</td></tr>";
    }
    if (!shown) h += "<tr><td colspan='8' class='muted'>None yet. Press BOOT on a reader to make it send.</td></tr>";
    h += "</table>";
  }

  h += "<div class='muted' style='margin-top:12px'>Atom firmware " FW_VERSION " &middot; <a href='/update'>Update over Wi-Fi</a></div>";

  // Main form
  // Warn while a password or key is still the one published on GitHub.
  if (cfg.adminPass == "watermeter" || cfg.meshKey == "autometers-net") {
    h += "<div style='background:#fdecea;color:#8a1c1c;border:1px solid #e0a3a3;border-radius:6px;padding:8px;margin:10px 0'><b>Security:</b> ";
    if (cfg.adminPass == "watermeter") h += "this page still uses the default password. Set a new one below (Password for this page). ";
    if (cfg.meshKey == "autometers-net") h += "The network key is still the default one, so anyone nearby could send fake readings. Set your own key here and the same one on every reader. ";
    h += "</div>";
  }

  h += "<form method='post' action='/save'>";
  h += "<h2>Machine and network</h2><fieldset><legend>General</legend>";
  h += "<label>Gateway name (e.g. Atom 2)</label><input name='mach' maxlength='32' value='" + esc(cfg.machine) + "'>";
  h += "<label>Wi-Fi network</label><input name='ssid' list='nets' value='" + esc(cfg.ssid) + "'><datalist id='nets'>";
  int n = WiFi.scanComplete();
  if (n > 0) for (int i = 0; i < n; i++) h += "<option value='" + esc(WiFi.SSID(i)) + "'>";
  h += "</datalist>";
  h += "<label>Wi-Fi password (leave blank to keep)</label><input name='pass' type='password'>";
  h += "<label>Supabase project URL</label><input name='url' value='" + esc(cfg.url) + "'>";
  h += "<label>Supabase publishable key (sb_publishable_...)</label><input name='key' value='" + esc(cfg.key) + "'>";
  h += "<label>Ingest token (blank = keep)</label><input name='tok' type='password' placeholder='" + String(cfg.token.length() ? "saved" : "not set") + "'>";
#ifndef XIAO_GATEWAY  // no screen on the XIAO
  h += "<label>Screen off after (seconds, 0 = always on)</label><input name='scr' type='number' min='0' max='3600' value='" + String(cfg.screenOffS) + "'>";
  h += "<label><input type='checkbox' name='flip' value='1'" + String(cfg.flip ? " checked" : "") + "> Screen upside down (Atom mounted upside down)</label>";
#endif
  h += "<label>Network key (the same on every XIAO reader)</label><input name='mkey' maxlength='32' value='" + esc(cfg.meshKey) + "'>";
  h += "<label>Time zone (POSIX)</label><input name='tz' value='" + esc(cfg.tz) + "'>";
  h += "<div class='muted'>Ireland: GMT0IST,M3.5.0/1,M10.5.0</div>";
  h += "<label>Password for this page, user admin (blank = keep)</label><input name='adm' type='password'>";
  h += "</fieldset>";

  if (cfg.ownMeter) h += "<h2>Water inlets</h2>";
  for (int i = 0; i < NUM_CH && cfg.ownMeter; i++) {
    String p = "c" + String(i);
    h += "<fieldset><legend>" + String(CH_NAMES[i]) + "</legend>";
    h += "<label><input type='checkbox' name='" + p + "en' value='1'" + (cfg.ch[i].enabled ? " checked" : "") + "> Inlet in use</label>";
    h += "<div class='row'><div><label>Pin</label><select name='" + p + "pin'>";
    for (uint8_t a : ALLOWED_PINS) {
      h += "<option value='" + String(a) + "'" + (cfg.ch[i].pin == a ? " selected" : "") + ">G" + String(a) + "</option>";
    }
    h += "</select></div><div><label>Litres per pulse</label><input name='" + p + "lpp' type='number' step='any' min='0.0001' value='" + String(cfg.ch[i].lpp, 4) + "'></div></div>";
    h += "<label>Wiring</label><select name='" + p + "mod'>";
    h += String("<option value='0'") + (cfg.ch[i].mode == MODE_PARALLEL_7111 ? " selected" : "") + ">No pull-up (advanced)</option>";
    h += String("<option value='1'") + (cfg.ch[i].mode == MODE_PULLUP ? " selected" : "") + ">Internal pull-up: diode to the 7111, optocoupler or bare sensor</option>";
    h += "</select></fieldset>";
  }
  h += "<button type='submit'>Save and restart</button></form>";

  // Count adjustment
  if (cfg.ownMeter) {
  h += "<h2>Match the count to the 7111</h2><form method='post' action='/counts'><fieldset><legend>Current pulses</legend>";
  h += "<div class='muted'>Type the number shown on each 7111 counter. Blank = leave as is.</div>";
  for (int i = 0; i < NUM_CH; i++) {
    h += "<label>" + String(CH_NAMES[i]) + " (now: " + String((unsigned long long)getPulses(i)) + ")</label><input name='p" + String(i) + "' type='number' min='0' step='1'>";
  }
  h += "</fieldset><button type='submit'>Save count</button></form>";

  h += "<h2>Test</h2><form method='post' action='/send'><button type='submit'>Send a reading now</button></form>";
  }
  if (configMode) h += "<form method='post' action='/exit'><button type='submit' style='background:#55606b'>Leave SETUP mode</button></form>";
  h += "</body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

static void sendMessagePage(const String &title, const String &msg, bool back) {
  String h = FPSTR(PAGE_HEAD);
  h += "<h1>" + title + "</h1><p>" + msg + "</p>";
  if (back) h += "<p><a href='/'>Back</a></p>";
  h += "</body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

static void handleSave() {
  if (!checkAuth()) return;
  Config n = cfg;
  n.machine = server.arg("mach"); n.machine.trim();
  if (n.machine.isEmpty()) n.machine = "Machine";
  n.ssid = server.arg("ssid"); n.ssid.trim();
  if (server.arg("pass").length()) n.pass = server.arg("pass");
  n.url = server.arg("url"); n.url.trim();
  n.key = server.arg("key"); n.key.trim();
  if (server.arg("tok").length()) { n.token = server.arg("tok"); n.token.trim(); }
  n.screenOffS = constrain(server.arg("scr").toInt(), 0, 3600);
  n.flip = server.hasArg("flip");
  M5.Display.setRotation(n.flip ? 2 : 0);  // at once (also kept after a restart)
  n.gateway = true;    // always a gateway
  n.ownMeter = false;  // never reads a meter itself
  n.meshKey = server.arg("mkey"); n.meshKey.trim();
  if (n.meshKey.isEmpty()) n.meshKey = MESH_KEY;
  n.tz = server.arg("tz"); n.tz.trim();
  if (n.tz.isEmpty()) n.tz = "GMT0";
  if (server.arg("adm").length()) n.adminPass = server.arg("adm");

  String err;
  // The inlet fields are only on the page when this Atom reads a machine
  for (int i = 0; i < NUM_CH && server.hasArg("c0lpp"); i++) {
    String p = "c" + String(i);
    n.ch[i].enabled = server.hasArg(p + "en");
    n.ch[i].pin = (uint8_t)server.arg(p + "pin").toInt();
    n.ch[i].lpp = server.arg(p + "lpp").toFloat();
    n.ch[i].mode = server.arg(p + "mod").toInt() == 1 ? MODE_PULLUP : MODE_PARALLEL_7111;
    if (!pinAllowed(n.ch[i].pin)) err += "Invalid pin for " + String(CH_NAMES[i]) + ". ";
    if (n.ch[i].lpp <= 0) err += "Invalid litres per pulse for " + String(CH_NAMES[i]) + ". ";
  }
  for (int i = 0; i < NUM_CH && n.ownMeter; i++)
    for (int j = i + 1; j < NUM_CH; j++)
      if (n.ch[i].enabled && n.ch[j].enabled && n.ch[i].pin == n.ch[j].pin)
        err += String(CH_NAMES[i]) + " and " + CH_NAMES[j] + " are on the same pin. ";
  if (err.length()) { sendMessagePage("Nothing was saved", esc(err), true); return; }

  cfg = n;
  saveConfig();
  saveCounts(true);
  prefs.begin("cfg", false); prefs.putBool("forceAP", false); prefs.end();
  sendMessagePage("Saved", "Restarting. If the Wi-Fi details are right, the screen will show the readings and the IP address.", false);
  delay(1500);
  ESP.restart();
}

static void handleCounts() {
  if (!checkAuth()) return;
  for (int i = 0; i < NUM_CH; i++) {
    String v = server.arg("p" + String(i));
    v.trim();
    if (v.length()) setPulses(i, strtoull(v.c_str(), nullptr, 10));
  }
  saveCounts(true);
  server.sendHeader("Location", "/");
  server.send(303);
}

static void handleSendNow() {
  if (!checkAuth()) return;
  if (configMode) { sendMessagePage("SETUP mode", "To send, save the settings first (the Atom joins the Wi-Fi after restarting).", true); return; }
  sendRequested = true;
  sendMessagePage("Sending", "Send requested. Check the result on the Atom screen, or refresh the main page in a few seconds.", true);
}

static void handleExit() {
  saveCounts(true);
  prefs.begin("cfg", false); prefs.putBool("forceAP", false); prefs.end();
  sendMessagePage("Leaving", "Restarting in normal mode.", false);
  delay(1000);
  ESP.restart();
}

// Remove a reader from the list (a reader that was taken away). It comes back if it sends again.
static void handleReaderForget() {
  if (!checkAuth()) return;
  String mac = server.arg("mac");
  bool found = false;
  portENTER_CRITICAL(&nodesMux);
  for (int i = 0; i < MAX_NODES; i++)
    if (nodes[i].used && macStr(nodes[i].mac) == mac) {
      memset(&nodes[i], 0, sizeof nodes[i]);
      found = true;
    }
  if (found) nodesDirty = true;
  portEXIT_CRITICAL(&nodesMux);
  server.sendHeader("Location", "/");
  server.send(303);
}

// A reader opens its SETUP Wi-Fi (to update its firmware) at its next send
static void handleReaderSetup() {
  if (!checkAuth()) return;
  String mac = server.arg("mac");
  bool found = false;
  portENTER_CRITICAL(&nodesMux);
  for (int i = 0; i < MAX_NODES; i++)
    if (nodes[i].used && macStr(nodes[i].mac) == mac) {
      nodes[i].cmdPending = LINK_CMD_SETUP;
      strncpy(nodes[i].status, "SETUP asked", sizeof nodes[i].status - 1);
      found = true;
    }
  portEXIT_CRITICAL(&nodesMux);
  if (!found) { sendMessagePage("Not found", "That reader is not in the list.", true); return; }
  sendMessagePage("SETUP asked",
                  "At its next send (within a minute when fed from the machine) the reader opens its Wi-Fi <b>WaterMeter-XXXX</b> "
                  "(password <code>watermeter</code>) for 15 minutes. Connect to it and open "
                  "<a href='http://192.168.4.1/update'>http://192.168.4.1/update</a> (user admin, the reader's page password). "
                  "During those minutes it is not reported as switched off.", true);
}

// ---- Firmware update of the Atom (asks for the page password, user admin) ----
static bool otaAllowed = false;
static String otaMsg;

static void handleUpdatePage() {
  if (!server.authenticate("admin", cfg.adminPass.c_str())) { server.requestAuthentication(BASIC_AUTH, "Water meter"); return; }
  String h = FPSTR(PAGE_HEAD);
  h += "<h1>Atom firmware update</h1><div class='muted'>Now: " FW_VERSION "</div>";
  h += "<p>Choose the <b>.bin</b> made by Arduino IDE (Sketch &gt; Export Compiled Binary) with "
       "<b>Partition Scheme: 8M with spiffs (3MB APP/1.5MB SPIFFS)</b>. Settings are kept. The Atom restarts when done.</p>";
  h += "<form method='post' action='/update' enctype='multipart/form-data'><input type='file' name='fw' accept='.bin' required>"
       "<button type='submit'>Update</button></form><p><a href='/'>Back</a></p></body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

static void handleUpdateUpload() {
  HTTPUpload &u = server.upload();
  if (u.status == UPLOAD_FILE_START) {
    otaAllowed = server.authenticate("admin", cfg.adminPass.c_str());
    otaMsg = "";
    if (!otaAllowed) return;
    if (cfg.ownMeter) saveCounts(true);
    Serial.printf("Firmware update: %s\n", u.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) otaMsg = Update.errorString();
  } else if (!otaAllowed || otaMsg.length()) {
    if (u.status == UPLOAD_FILE_ABORTED) Update.abort();
    return;
  } else if (u.status == UPLOAD_FILE_WRITE) {
    if (Update.write(u.buf, u.currentSize) != u.currentSize) otaMsg = Update.errorString();
  } else if (u.status == UPLOAD_FILE_END) {
    if (!Update.end(true)) otaMsg = Update.errorString();
    else Serial.printf("Firmware update: %u bytes OK\n", (unsigned)u.totalSize);
  } else if (u.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    otaMsg = "upload cancelled";
  }
}

static void handleUpdateDone() {
  if (!otaAllowed) { server.requestAuthentication(BASIC_AUTH, "Water meter"); return; }
  if (otaMsg.length() || !Update.isFinished()) {
    String why = otaMsg.length() ? otaMsg : String("incomplete file");
    if (why.indexOf("Space") >= 0 || why.indexOf("space") >= 0)
      why += " (the first time, flash over USB with Partition Scheme \"8M with spiffs\")";
    sendMessagePage("Update failed", "Nothing was changed: " + esc(why), true);
    return;
  }
  sendMessagePage("Updated", "Restarting with the new firmware.", false);
  delay(1500);
  ESP.restart();
}

static void setupServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/reader-setup", HTTP_POST, handleReaderSetup);
  server.on("/reader-forget", HTTP_POST, handleReaderForget);
  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/counts", HTTP_POST, handleCounts);
  server.on("/send", HTTP_POST, handleSendNow);
  server.on("/exit", HTTP_POST, handleExit);
  server.onNotFound([]() {
    if (configMode) {  // captive portal: any address opens the settings
      server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
      server.send(302);
    } else {
      server.send(404, "text/plain", "Not found");
    }
  });
  server.begin();
}

// ----------------------------------------------------------------------------
// 128x128 screen
// ----------------------------------------------------------------------------
static M5Canvas canvas(&M5.Display);
static uint16_t chColor[NUM_CH];
static const uint16_t COUNTER_COLOR = 0xFE60;  // amber, like the 7111 digits

// Always whole litres, so the three inlets use the same unit.
static String fmtLitres(double l) {
  if (l < 0) l = 0;
  return String((unsigned long)(l + 0.5)) + " L";
}

// Internet status, the same everywhere: Wi-Fi + reaching Supabase.
//   green  ONLINE       Wi-Fi and Supabase OK
//   red    NO WI-FI     not connected to the Wi-Fi
//   red    NO INTERNET  on the Wi-Fi, but Supabase cannot be reached
//   orange <reason>     on the Internet, but Supabase refused (wrong token, ...)
//   grey   CONNECTING   on the Wi-Fi, first check still running
static uint16_t netColor(String &label, String &detail) {
  detail = "";
  if (WiFi.status() != WL_CONNECTED) { label = "NO WI-FI"; return TFT_RED; }
  uint8_t stt;
  portENTER_CRITICAL(&cloudMux);
  stt = cloudState;
  detail = cloudMsg;
  portEXIT_CRITICAL(&cloudMux);
  switch (stt) {
    case CLOUD_OK:    label = "ONLINE"; detail = ""; return TFT_GREEN;
    case CLOUD_DOWN:  label = "NO INTERNET"; detail = ""; return TFT_RED;
    case CLOUD_ERROR: label = detail.length() ? detail : String("SUPABASE ERROR"); detail = ""; return TFT_ORANGE;
    default:          label = "CONNECTING"; detail = ""; return 0x8410;
  }
}

// Wi-Fi signal: 0..4 bars
static int wifiBars() {
  if (WiFi.status() != WL_CONNECTED) return 0;
  int r = WiFi.RSSI();
  return r >= -55 ? 4 : r >= -67 ? 3 : r >= -78 ? 2 : 1;
}

// Bottom bar (y 112..127): coloured by the Internet status, Wi-Fi bars, label, and
// on the right the clock (or the reason when Supabase refuses).
static void drawNetBar(const String &extra) {
  String label, detail;
  uint16_t col = netColor(label, detail);
  bool red = col == TFT_RED;
  // Offline blinks slowly so it is noticed from across the room
  if (red && (millis() / 700) % 2) col = 0x8000;
  uint16_t ink = (col == TFT_GREEN || col == TFT_ORANGE) ? TFT_BLACK : TFT_WHITE;
  canvas.fillRoundRect(0, 112, 128, 16, 3, col);
  // Wi-Fi bars
  int bars = wifiBars();
  for (int b = 0; b < 4; b++) {
    int h = 3 + b * 3;
    if (b < bars) canvas.fillRect(3 + b * 3, 125 - h, 2, h, ink);
    else canvas.drawFastHLine(3 + b * 3, 124, 2, ink);
  }
  if (WiFi.status() != WL_CONNECTED) {  // a cross over the bars
    canvas.drawLine(3, 114, 13, 124, ink);
    canvas.drawLine(3, 124, 13, 114, ink);
  }
  canvas.setTextColor(ink);
  canvas.setTextDatum(ML_DATUM);
  canvas.setFont(&fonts::Font0);
  String right = clockStr(time(nullptr));
  int rightW = canvas.textWidth(right) + 4;
  canvas.setFont(&fonts::Font2);
  if (17 + canvas.textWidth(label) + rightW > 125) canvas.setFont(&fonts::Font0);
  if (17 + canvas.textWidth(label) + rightW > 125) { right = ""; rightW = 0; }  // a long reason: no clock
  while (label.length() > 1 && 17 + canvas.textWidth(label) > 125) label.remove(label.length() - 1);
  canvas.drawString(label, 17, 120);
  int x = 17 + canvas.textWidth(label) + 4;
  canvas.setFont(&fonts::Font0);
  canvas.setTextDatum(MR_DATUM);
  canvas.drawString(right, 125, 120);
  // Something extra (e.g. the gateway channel) only when it fits
  if (extra.length() && x + canvas.textWidth(extra) + rightW <= 125) {
    canvas.setTextDatum(ML_DATUM);
    canvas.drawString(extra, x, 120);
  }
  canvas.setTextDatum(TL_DATUM);
}

// Small status dot for a header (same colours as the bar)
static void drawNetDot(int x, int y) {
  String label, detail;
  uint16_t col = netColor(label, detail);
  canvas.fillCircle(x, y, 4, col);
}

// One inlet row, 28 px high:
//   [C]  week          1234 L     <- litres used this week (Mon-Sun)
//        tot 45678 L   0045678    <- total litres | counter (compare with the 7111)
static const char *g_inletOffText = "off";  // what a row without counts says ("wait" for a reader not heard yet)
static void drawInletRow(int y, int c, bool en, bool weekOk, double weekL, double totalL, uint64_t pulses, bool flash) {
  canvas.fillRoundRect(0, y, 18, 28, 3, en ? chColor[c] : 0x4208);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(TFT_BLACK);
  canvas.setTextDatum(MC_DATUM);
  canvas.drawString(CH_SHORT[c], 9, y + 14);
  if (flash) canvas.fillCircle(13, y + 4, 2, TFT_WHITE);  // a pulse just came in
  if (!en) {
    canvas.setTextDatum(MR_DATUM);
    canvas.setTextColor(0x8410);
    canvas.drawString(g_inletOffText, 126, y + 14);
    canvas.setTextDatum(TL_DATUM);
    return;
  }
  canvas.setFont(&fonts::Font0);
  canvas.setTextDatum(TL_DATUM);
  canvas.setTextColor(0x8410);
  canvas.drawString("week", 23, y + 4);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(TR_DATUM);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(weekOk ? fmtLitres(weekL) : String("--"), 126, y);

  canvas.setFont(&fonts::Font0);
  String counter = String((unsigned long long)pulses);
  String total = "tot " + fmtLitres(totalL);
  if (canvas.textWidth(total) + canvas.textWidth(counter) > 98) total = fmtLitres(totalL);
  canvas.setTextColor(0xAD55);
  canvas.setTextDatum(TL_DATUM);
  canvas.drawString(total, 23, y + 19);
  canvas.setTextColor(COUNTER_COLOR);
  canvas.setTextDatum(TR_DATUM);
  canvas.drawString(counter, 126, y + 19);
  canvas.setTextDatum(TL_DATUM);
}

// Gateway-only screen. Page 0: one row per reader with this week's litres.
// Tap the screen: next page = one machine with week / total / counter per inlet.
static int gwPage = 0;

static void drawGateway() {
  NodeInfo list[MAX_NODES];
  int n = 0;
  portENTER_CRITICAL(&nodesMux);
  for (int i = 0; i < MAX_NODES; i++) if (nodes[i].used) list[n++] = nodes[i];
  portEXIT_CRITICAL(&nodesMux);
  // Pages in a stable order: by machine name
  for (int a = 0; a < n; a++)
    for (int b = a + 1; b < n; b++)
      if (strncmp(list[b].machine, list[a].machine, sizeof list[a].machine) < 0) { NodeInfo t = list[a]; list[a] = list[b]; list[b] = t; }
  if (gwPage > n) gwPage = 0;

  canvas.fillScreen(TFT_BLACK);
  canvas.setTextDatum(TL_DATUM);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(TFT_WHITE);

  if (gwPage == 0) {
    // ---- list of machines
    canvas.drawString("This week", 2, 0);
    canvas.setTextDatum(TR_DATUM);
    uint32_t waiting = backlog.count();
    if (waiting && (cloudState != CLOUD_OK || waiting > 10)) {  // readings kept while offline, still to be sent
      canvas.setFont(&fonts::Font0);
      canvas.setTextColor(TFT_ORANGE);
      canvas.drawString(String(waiting) + " kept", 126, 4);
      canvas.setFont(&fonts::Font2);
    } else {
      canvas.setTextColor(0x8410);
      canvas.drawString(String(n), 126, 0);
    }
    canvas.setTextDatum(TL_DATUM);
    canvas.drawFastHLine(0, 17, 128, 0x4208);
    canvas.setFont(&fonts::Font0);
    if (n == 0) {
      canvas.setTextColor(0x8410);
      canvas.drawString("No readers yet.", 2, 30);
      canvas.drawString("Press BOOT on a", 2, 46);
      canvas.drawString("XIAO to send.", 2, 58);
    }
    for (int i = 0; i < n && i < 6; i++) {
      int y = 21 + i * 15;
      uint32_t ago = (millis() - list[i].lastSeenMs) / 60000;
      bool late = ago > 2UL * cfg.intervalMin + 5;
      char name[34];
      strncpy(name, list[i].machine, sizeof name);
      name[33] = 0;
      double week = 0;
      bool weekOk = true;
      String mac = macStr(list[i].mac);
      for (int c = 0; c < list[i].nch; c++) {
        if (!list[i].enabled[c]) continue;
        double w;
        if (weekLitres(mac, list[i].chName[c], list[i].pulses[c], list[i].lpp[c], w)) week += w;
        else weekOk = false;
      }
      String right = weekOk ? fmtLitres(week) : String("--");
      if (!list[i].heard) { right = "wait"; late = false; }  // remembered from before the restart, not heard yet
      String nm = name;
      canvas.setTextColor(!list[i].heard ? 0x8410 : late ? TFT_ORANGE : TFT_WHITE);
      while (nm.length() > 1 && canvas.textWidth(nm) + canvas.textWidth(right) > 112) nm.remove(nm.length() - 1);
      // Green dot = machine running now
      if ((list[i].run & LINK_RUN_ACTIVE) && !late) canvas.fillCircle(3, y + 3, 2, TFT_GREEN);
      canvas.drawString(nm, 8, y);
      canvas.setTextDatum(TR_DATUM);
      canvas.setTextColor(!list[i].heard ? 0x8410 : late ? TFT_ORANGE : 0xAD55);
      canvas.drawString(right, 126, y);
      canvas.setTextDatum(TL_DATUM);
    }
    if (n > 6) { canvas.setTextColor(0x8410); canvas.drawString("+" + String(n - 6) + " more, tap", 2, 21 + 6 * 15); }
  } else {
    // ---- one machine
    const NodeInfo &m = list[gwPage - 1];
    char name[34];
    strncpy(name, m.machine, sizeof name);
    name[33] = 0;
    String title = name;
    String pg = String(gwPage) + "/" + String(n);
    canvas.setTextDatum(TR_DATUM);
    int pgW = canvas.textWidth(pg);
    while (title.length() > 1 && canvas.textWidth(title) > 128 - pgW - 18) title.remove(title.length() - 1);
    canvas.setTextDatum(TL_DATUM);
    canvas.drawString(title, 2, 0);
    drawNetDot(126 - pgW - 7, 8);  // Internet status (green = online)
    canvas.setTextDatum(TR_DATUM);
    canvas.setTextColor(0x8410);
    canvas.drawString(pg, 126, 0);
    canvas.drawFastHLine(0, 17, 128, 0x4208);
    String mac = macStr(m.mac);
    g_inletOffText = m.heard ? "off" : "wait";
    for (int c = 0; c < NUM_CH; c++) {
      bool en = c < m.nch && m.enabled[c] && m.heard;  // not heard since the restart: no counts yet
      double w = 0;
      bool wOk = en && weekLitres(mac, m.chName[c], m.pulses[c], m.lpp[c], w);
      drawInletRow(21 + c * 30, c, en, wOk, w, en ? (double)m.pulses[c] * m.lpp[c] : 0, en ? m.pulses[c] : 0, false);
    }
    g_inletOffText = "off";
    canvas.setTextDatum(TL_DATUM);
    canvas.drawFastHLine(0, 112, 128, 0x4208);
    canvas.setFont(&fonts::Font0);
    uint32_t ago = (millis() - m.lastSeenMs) / 60000;
    String foot = !m.heard ? String("waiting") : ago < 60 ? String(ago) + " min ago" : String(ago / 60) + " h ago";
    canvas.setTextColor(!m.heard ? 0x8410 : ago > 2UL * cfg.intervalMin + 5 ? TFT_ORANGE : TFT_GREENYELLOW);
    canvas.drawString(foot, 2, 117);
    if (m.offReported || (m.run & LINK_RUN_IN_USE)) {
      canvas.setTextDatum(TC_DATUM);
      bool on = !m.offReported && (m.run & LINK_RUN_ACTIVE);
      canvas.setTextColor(m.offReported ? TFT_ORANGE : on ? TFT_GREEN : 0x8410);
      canvas.drawString(m.offReported ? "OFF" : on ? "RUN" : "STOP", 72, 117);
      canvas.setTextDatum(TL_DATUM);
    }
    canvas.setTextColor(0x8410);
    canvas.setTextDatum(TR_DATUM);
    canvas.drawString(m.power != 1 ? String("batt") : !m.heard ? String("") :
                      m.battMv > 2000 ? String(m.battMv / 1000.0f, 2) + " V" : String(m.rssi) + " dBm", 126, 117);
    canvas.setTextDatum(TL_DATUM);
    canvas.pushSprite(0, 0);
    return;
  }

  // footer for the list page
  drawNetBar(WiFi.status() == WL_CONNECTED ? "ch " + String((int)WiFi.channel()) : String(""));
  canvas.pushSprite(0, 0);
}

static void drawScreen() {
  if (!cfg.ownMeter && !configMode) { drawGateway(); return; }
  canvas.fillScreen(TFT_BLACK);
  canvas.setTextDatum(TL_DATUM);

  // Header: machine name
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(TFT_WHITE);
  String title = cfg.machine;
  while (title.length() > 1 && canvas.textWidth(title) > 124) title.remove(title.length() - 1);
  canvas.drawString(title, 2, 0);
  canvas.drawFastHLine(0, 17, 128, 0x4208);

  if (configMode) {
    canvas.setTextColor(TFT_YELLOW);
    canvas.drawString("SETUP MODE", 2, 22);
    canvas.setFont(&fonts::Font0);
    canvas.setTextColor(TFT_WHITE);
    canvas.drawString("Wi-Fi:", 2, 44);
    canvas.drawString(apName, 2, 56);
    canvas.drawString("Password:", 2, 72);
    canvas.drawString(AP_PASSWORD, 2, 84);
    canvas.drawString("Open 192.168.4.1", 2, 100);
    canvas.drawString(cfg.ownMeter ? "Still counting" : "Gateway paused", 2, 116);
    canvas.pushSprite(0, 0);
    return;
  }

  // 3 rows: Cold / Warm / Hot, each with this week / total / counter
  String myMac = WiFi.macAddress();
  for (int i = 0; i < NUM_CH; i++) {
    uint64_t p = getPulses(i);
    double w = 0;
    bool wOk = st[i].en && weekLitres(myMac, CH_NAMES[i], p, cfg.ch[i].lpp, w);
    bool flash = millis() - st[i].lastPulseMs < 300 && st[i].lastPulseMs != 0;
    drawInletRow(21 + i * 30, i, st[i].en, wOk, w, (double)p * cfg.ch[i].lpp, p, flash);
  }
  canvas.setTextDatum(TL_DATUM);

  // Footer: network and sending
  drawNetBar("");
  canvas.pushSprite(0, 0);
}

static void drawIpBriefly() {
  canvas.fillScreen(TFT_BLACK);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString("Connected", 2, 30);
  canvas.drawString(WiFi.localIP().toString(), 2, 52);
  canvas.setFont(&fonts::Font0);
  canvas.drawString("config: http://<ip>/", 2, 80);
  canvas.pushSprite(0, 0);
}

// ----------------------------------------------------------------------------
// Wi-Fi
// ----------------------------------------------------------------------------
static void startConfigMode() {
  configMode = true;
  configStartMs = millis();
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char buf[24];
  snprintf(buf, sizeof buf, "WaterMeter-%02X%02X", mac[4], mac[5]);
  apName = buf;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apName.c_str(), AP_PASSWORD);
  dns.start(53, "*", WiFi.softAPIP());
  WiFi.scanNetworks(true);  // network list for the page
  Serial.printf("SETUP mode: Wi-Fi %s password %s -> http://192.168.4.1/\n", apName.c_str(), AP_PASSWORD);
}

static void startStation() {
  String host = "watermeter-" + cfg.machine;
  host.replace(" ", "-");
  host.toLowerCase();
  host = host.substring(0, 31);
  WiFi.setHostname(host.c_str());  // before WiFi.mode()
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
  configTzTime(cfg.tz.c_str(), "pool.ntp.org", "time.google.com");
}

// ----------------------------------------------------------------------------
// setup / loop
// ----------------------------------------------------------------------------
void setup() {
  auto mcfg = M5.config();
  M5.begin(mcfg);
  Serial.begin(115200);
  M5.Display.setBrightness(80);
  canvas.setColorDepth(16);
  canvas.createSprite(128, 128);
  chColor[0] = M5.Display.color565(70, 160, 255);   // Cold
  chColor[1] = M5.Display.color565(255, 190, 60);   // Warm
  chColor[2] = M5.Display.color565(255, 80, 70);    // Hot

  bootId = esp_random();
  loadConfig();
  M5.Display.setRotation(cfg.flip ? 2 : 0);  // 2 = turned 180 degrees
  if (cfg.gateway) loadNodes();
  loadCounts();
  setupCounting();
  backlog.begin(BACKLOG_MAX_BYTES);  // readings not sent yet (kept across restarts)

  prefs.begin("cfg", true);
  bool forceAP = prefs.getBool("forceAP", false);
  prefs.end();

  // Button held at power-up = SETUP
  M5.update();
  bool btnAtBoot = M5.BtnA.isPressed();

  if (cfg.ssid.isEmpty() || forceAP || btnAtBoot) startConfigMode();
  else startStation();

  setupServer();
  xTaskCreatePinnedToCore(sendTask, "sender", 16384, nullptr, 1, nullptr, 0);
}

void loop() {
  M5.update();
  if (configMode) dns.processNextRequest();
  server.handleClient();

  // Screen timeout: any press wakes the screen
  static uint32_t lastActivity = 0;
  static bool screenOn = true;
  static bool wakePress = false;  // the press that woke the screen does not toggle
  if (M5.BtnA.wasPressed()) {
    if (!screenOn) {
      screenOn = true;
      wakePress = true;
      M5.Display.wakeup();
      M5.Display.setBrightness(80);
    }
    lastActivity = millis();
  }
  if (screenOn && !configMode && cfg.screenOffS > 0 && !M5.BtnA.isPressed() &&
      millis() - lastActivity > (uint32_t)cfg.screenOffS * 1000UL) {
    screenOn = false;
    M5.Display.setBrightness(0);
    M5.Display.sleep();
  }

  // Button: tap = next machine (gateway screen); 5 s = SETUP mode
  static bool longHandled = false;
  if (M5.BtnA.pressedFor(CONFIG_LONGPRESS_MS) && !longHandled) {
    longHandled = true;
    if (!configMode) {
      saveCounts(true);
      prefs.begin("cfg", false); prefs.putBool("forceAP", true); prefs.end();
      ESP.restart();
    }
  }
  if (M5.BtnA.wasReleased()) {
    if (!longHandled && !wakePress) {
      if (!cfg.ownMeter) gwPage++;  // next machine (wraps back to the list)
    }
    longHandled = false;
    wakePress = false;
  }

  // Leave SETUP by itself after a while (if Wi-Fi is already configured)
  if (configMode && !cfg.ssid.isEmpty() && millis() - configStartMs > CONFIG_AP_TIMEOUT_MS) {
    saveCounts(true);
    prefs.begin("cfg", false); prefs.putBool("forceAP", false); prefs.end();
    ESP.restart();
  }

  // Show the IP for 5 s after connecting
  static bool wasConnected = false;
  static uint32_t ipShownAt = 0;
  bool conn = WiFi.status() == WL_CONNECTED;
  if (conn && !wasConnected && !configMode) {
    ipShownAt = millis();
    Serial.printf("IP: %s\n", WiFi.localIP().toString().c_str());
    startGateway();
  }
  wasConnected = conn;

  // Watchdog: router or Internet switched off and back on (maintenance at night).
  // The Wi-Fi library does not always reconnect by itself, so: a new attempt
  // every minute without Wi-Fi, and a restart after 30 min without Wi-Fi or
  // 30 min with Wi-Fi but no answer from Supabase. Nothing is lost: the
  // readings waiting are in the flash.
  static uint32_t wifiLostMs = 0, wifiRetryMs = 0, wifiUpMs = 0;
  if (!configMode && !cfg.ssid.isEmpty()) {
    uint32_t now = millis();
    if (conn) {
      wifiLostMs = 0;
      if (!wifiUpMs) wifiUpMs = now | 1;
      uint32_t ok = cloudOkMs;
      uint32_t since = ok && ok > wifiUpMs ? ok : wifiUpMs;  // last answer, or when Wi-Fi came up
      if (now - since > WATCHDOG_RESTART_MS) {
        Serial.println("Watchdog: Wi-Fi up but no answer from Supabase for 30 min: restarting");
        saveCounts(true);
        delay(200);
        ESP.restart();
      }
    } else {
      wifiUpMs = 0;
      if (!wifiLostMs) { wifiLostMs = now | 1; wifiRetryMs = now; }
      if (now - wifiRetryMs >= 60000UL) {
        wifiRetryMs = now;
        Serial.println("Watchdog: no Wi-Fi, trying again");
        WiFi.disconnect();
        WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
      }
      if (now - wifiLostMs > WATCHDOG_RESTART_MS) {
        Serial.println("Watchdog: no Wi-Fi for 30 min: restarting");
        saveCounts(true);
        delay(200);
        ESP.restart();
      }
    }
  }
  // No Wi-Fi for a minute after power-up (router down): listen to the readers
  // anyway, their readings are kept until the Internet is back
  if (!conn && !configMode && !gatewayRunning && cfg.gateway && millis() > 60000) {
    Serial.println("No Wi-Fi yet: starting the gateway anyway");
    startGateway();
  }

  static uint32_t lastDraw = 0;
  if (screenOn && millis() - lastDraw >= 200) {
    lastDraw = millis();
    if (ipShownAt && millis() - ipShownAt < 5000) drawIpBriefly();
    else drawScreen();
  }

  if (millis() - lastSaveMs >= SAVE_EVERY_MS) {
    lastSaveMs = millis();
    saveCounts(false);
  }
  delay(2);
}
