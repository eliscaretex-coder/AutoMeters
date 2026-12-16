// =============================================================================
//  Built for a XIAO ESP32-C6 (Tools > Board > XIAO_ESP32C6) instead of the
//  AtomS3R: the same gateway, without a screen. This file stands in for
//  M5Unified: drawing does nothing, the button is the XIAO's BOOT button
//  (hold 5 s = SETUP) and the orange LED shows the state:
//    short flash        = a reading arrived from a meter (all OK)
//    slow blink (1 s)   = no Wi-Fi (out of range or wrong password)
//    fast blink         = SETUP mode (its own Wi-Fi is open)
//  Do not hold BOOT while powering up: that starts the USB flash mode.
//  Build with Tools > Partition Scheme > "No OTA (2MB APP/2MB SPIFFS)": the
//  gateway is too big for the default scheme (so update it over USB only).
// =============================================================================
#pragma once
#include <Arduino.h>
#include <WiFi.h>

#define XIAO_GATEWAY 1

static const int XIAO_PIN_BOOT = 9;
static const int XIAO_PIN_LED = 15;      // LOW = on
static const int XIAO_PIN_RF_POWER = 3;  // LOW = antenna switch on
static const int XIAO_PIN_RF_SELECT = 14; // LOW = built-in antenna

enum { TL_DATUM, TC_DATUM, TR_DATUM, ML_DATUM, MC_DATUM, MR_DATUM, BL_DATUM, BC_DATUM, BR_DATUM };
enum : uint16_t {
  TFT_BLACK = 0x0000, TFT_WHITE = 0xFFFF, TFT_GREEN = 0x07E0, TFT_RED = 0xF800,
  TFT_ORANGE = 0xFDA0, TFT_YELLOW = 0xFFE0, TFT_GREENYELLOW = 0xB7E0
};
namespace fonts { struct Font { int w; }; static const Font Font0{6}, Font2{8}; }

struct XiaoDisplay {
  template <typename... A> void setRotation(A...) {}
  template <typename... A> void setBrightness(A...) {}
  void wakeup() {}
  void sleep() {}
  uint16_t color565(uint8_t r, uint8_t g, uint8_t b) { return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3); }
};

class M5Canvas {
public:
  explicit M5Canvas(XiaoDisplay *) {}
  void setFont(const fonts::Font *f) { w_ = f->w; }
  int textWidth(const String &s) { return (int)s.length() * w_; }
  int textWidth(const char *s) { return (int)strlen(s) * w_; }
  template <typename... A> void setColorDepth(A...) {}
  template <typename... A> void createSprite(A...) {}
  template <typename... A> void pushSprite(A...) {}
  template <typename... A> void fillScreen(A...) {}
  template <typename... A> void setTextColor(A...) {}
  template <typename... A> void setTextDatum(A...) {}
  template <typename... A> void drawString(A...) {}
  template <typename... A> void drawFastHLine(A...) {}
  template <typename... A> void drawLine(A...) {}
  template <typename... A> void fillCircle(A...) {}
  template <typename... A> void fillRect(A...) {}
  template <typename... A> void fillRoundRect(A...) {}
private:
  int w_ = 6;
};

struct XiaoButton {
  bool now = false, was = false;
  uint32_t since = 0;
  void update() {
    was = now;
    now = digitalRead(XIAO_PIN_BOOT) == LOW;
    if (now != was) since = millis();
  }
  bool isPressed() const { return now; }
  bool wasPressed() const { return now && !was; }
  bool wasReleased() const { return !now && was; }
  bool pressedFor(uint32_t ms) const { return now && millis() - since >= ms; }
};

static volatile uint32_t xiaoLedOnMs = 0;  // set when a reading arrives

struct XiaoM5 {
  XiaoDisplay Display;
  XiaoButton BtnA;
  int config() { return 0; }
  void begin(int) {
    pinMode(XIAO_PIN_BOOT, INPUT_PULLUP);
    pinMode(XIAO_PIN_LED, OUTPUT);
    digitalWrite(XIAO_PIN_LED, HIGH);
    pinMode(XIAO_PIN_RF_POWER, OUTPUT);
    digitalWrite(XIAO_PIN_RF_POWER, LOW);
    pinMode(XIAO_PIN_RF_SELECT, OUTPUT);
    digitalWrite(XIAO_PIN_RF_SELECT, LOW);
  }
  void update() {
    BtnA.update();
    uint32_t on = xiaoLedOnMs;
    bool lit = on && millis() - on < 150;
    if (WiFi.getMode() & WIFI_AP) lit = (millis() / 150) % 2;               // SETUP
    else if (WiFi.status() != WL_CONNECTED) lit = (millis() / 1000) % 2;    // no Wi-Fi
    digitalWrite(XIAO_PIN_LED, lit ? LOW : HIGH);
  }
};
static XiaoM5 M5;
