// Optional battery monitor (see battery.h).
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include "battery.h"
#include "logbuf.h"
#include "display.h"
#include "cJSON.h"

// ADC-capable GPIOs: RC32 header IO4/5/6 (ADC1) and IO16/17 (ADC2, shared with Wi-Fi), and the
// module's own unused ADC GPIOs 2, 7 (ADC1) and 15, 18 (ADC2), where a board-level VBAT divider
// would sit. XIAO: D5 (GPIO6), the one ADC pin the HaLow module leaves.
#if defined(HLR_BOARD_XIAO)
static const int8_t kAdcPins[] = {6};
#else
static const int8_t kAdcPins[] = {4, 5, 6, 16, 17, 2, 7, 15, 18};
#endif

static const char *pinUser(const RouterConfig &c, int p) {
  if (c.eth.mode != ETH_OFF) {
    const int8_t e[6] = {c.eth.pinCs, c.eth.pinSck, c.eth.pinMosi, c.eth.pinMiso, c.eth.pinRst, c.eth.pinInt};
    for (int8_t q : e) if (q >= 0 && q == p) return "Ethernet";
  }
  if (c.lora.enabled) {
    const int8_t l[8] = {c.lora.pinNss, c.lora.pinRst, c.lora.pinBusy, c.lora.pinIrq, c.lora.pinSck, c.lora.pinMosi, c.lora.pinMiso, c.lora.pinRxen};
    for (int8_t q : l) if (q >= 0 && q == p) return "LoRa";
  }
  if (c.gps.enabled && (p == c.gps.pinRx || p == c.gps.pinTx || p == c.gps.pinEn)) return "GPS";
  if (displayUsesPin(c, p)) return "the display";
  return nullptr;
}

static bool adcPin(int p) {
  for (int8_t q : kAdcPins) if (q == p) return true;
  return false;
}

bool batteryValidate(const RouterConfig &c, String &err) {
  const BatteryCfg &b = c.battery;
  if (b.pin < 0) return true;
  String list;
  for (int8_t q : kAdcPins) list += (list.length() ? ", " : "") + String(q);
  if (!adcPin(b.pin)) { err = "battery.pin must be -1 (none) or an ADC header pin (" + list + ")"; return false; }
  const char *u = pinUser(c, b.pin);
  if (u) { err = String("battery.pin ") + b.pin + " is used by " + u; return false; }
  if (b.dividerX100 < 100 || b.dividerX100 > 2000) { err = "battery.divider must be 1.00-20.00"; return false; }
  if (b.ctrlPin >= 0) {
    if (b.ctrlPin > 48 || !GPIO_IS_VALID_OUTPUT_GPIO(b.ctrlPin) || b.ctrlPin == 0 || (b.ctrlPin >= 19 && b.ctrlPin <= 20) ||
        (b.ctrlPin >= 26 && b.ctrlPin <= 37) || b.ctrlPin == b.pin) {
      err = String("battery.ctrl_pin ") + b.ctrlPin + " is reserved or invalid";
      return false;
    }
    const char *cu = pinUser(c, b.ctrlPin);
    if (cu) { err = String("battery.ctrl_pin ") + b.ctrlPin + " is used by " + cu; return false; }
  }
  return true;
}

// ------------------------------------------------------------------ measuring
static float s_v = -1;              // smoothed battery voltage, -1 = no reading yet
static uint32_t s_lastMs = 0, s_reads = 0, s_fails = 0;
static bool s_lowLogged = false;

static int readMv(int pin) {   // the mean of 16 samples
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(pin);
  return (int)(sum / 16);
}

// a single Li-ion / LiPo cell at a light load: voltage -> charge (%)
static const float kCurve[][2] = {{4.20f, 100}, {4.10f, 90}, {4.00f, 79}, {3.90f, 68}, {3.80f, 55}, {3.75f, 45},
                                  {3.70f, 35}, {3.65f, 25}, {3.60f, 15}, {3.50f, 6}, {3.40f, 2}, {3.30f, 0}};
static int percentFor(float v) {
  const int n = sizeof(kCurve) / sizeof(kCurve[0]);
  if (v >= kCurve[0][0]) return 100;
  for (int i = 1; i < n; i++)
    if (v >= kCurve[i][0]) {
      float f = (v - kCurve[i][0]) / (kCurve[i - 1][0] - kCurve[i][0]);
      return (int)lroundf(kCurve[i][1] + f * (kCurve[i - 1][1] - kCurve[i][1]));
    }
  return 0;
}

// the smallest ADC range that holds a full cell (4.4 V) after the divider
static adc_attenuation_t attenFor(uint16_t dividerX100) {
  float mv = 4400.0f * 100 / dividerX100;
  return mv < 750 ? ADC_0db : mv < 1050 ? ADC_2_5db : mv < 1500 ? ADC_6db : ADC_11db;   // ranges ~950 / 1250 / 1750 / 3100 mV
}

static void ctrl(bool on) {
  if (cfg.battery.ctrlPin < 0) return;
  digitalWrite(cfg.battery.ctrlPin, on == cfg.battery.ctrlHigh ? HIGH : LOW);
}

static void sample() {
  ctrl(true);   // the divider draws current only while measuring
  delay(10);    // its node settles (100k with the ADC's input capacitance)
  int mv = readMv(cfg.battery.pin);
  ctrl(false);
  s_reads++;
  if (mv < 0) { s_fails++; return; }
  float v = mv * cfg.battery.dividerX100 / 100000.0f;
  s_v = s_v < 0 ? v : s_v * 0.8f + v * 0.2f;
  bool low = s_reads >= 5 && s_v >= 2.5f && percentFor(s_v) < 10;   // after the average has settled
  if (low && !s_lowLogged) logf("battery: low (%.2f V)", s_v);
  s_lowLogged = low ? true : (percentFor(s_v) > 20 ? false : s_lowLogged);
}

void batteryBegin() {
  if (cfg.battery.pin < 0) return;
  if (cfg.battery.ctrlPin >= 0) {
    pinMode(cfg.battery.ctrlPin, OUTPUT);
    ctrl(false);
  }
  analogSetPinAttenuation(cfg.battery.pin, attenFor(cfg.battery.dividerX100));
  sample();
  s_v = -1;   // the first conversion after boot reads low: start the average on the second
  sample();
}

void batteryLoop() {
  if (cfg.battery.pin < 0 || millis() - s_lastMs < 2000) return;
  s_lastMs = millis();
  sample();
}

int batteryPercent() { return cfg.battery.pin >= 0 && s_v >= 2.5f ? percentFor(s_v) : -1; }

void batteryStatusJson(void *parent) {
  cJSON *o = cJSON_AddObjectToObject((cJSON *)parent, "battery");
  bool on = cfg.battery.pin >= 0;
  cJSON_AddBoolToObject(o, "enabled", on);
  cJSON_AddNumberToObject(o, "pin", cfg.battery.pin);
  cJSON_AddNumberToObject(o, "divider", cfg.battery.dividerX100 / 100.0);
  cJSON_AddNumberToObject(o, "ctrl_pin", cfg.battery.ctrlPin);
  // absent: under 2.5 V, nothing (or a dead cell) on the battery port
  const char *st = !on ? "off" : s_v < 0 ? "starting" : s_v < 2.5f ? "absent" : percentFor(s_v) < 10 ? "low" : "ok";
  cJSON_AddStringToObject(o, "state", st);
  if (on && s_v >= 0) {
    cJSON_AddNumberToObject(o, "voltage", lround(s_v * 100) / 100.0);
    if (s_v >= 2.5f) cJSON_AddNumberToObject(o, "percent", percentFor(s_v));
    else cJSON_AddNullToObject(o, "percent");
  } else {
    cJSON_AddNullToObject(o, "voltage");
    cJSON_AddNullToObject(o, "percent");
  }
  if (s_fails) cJSON_AddNumberToObject(o, "read_failures", s_fails);
}

String batteryConsole(const String &argsIn) {
  String a = argsIn;
  a.trim();
  if (a == "scan") {   // every free ADC header pin, as the pin sees it (before any divider)
    String r = "OK";
    for (int8_t p : kAdcPins) {
      const char *u = pinUser(cfg, p);
      r += "\n  GPIO " + String(p) + ": ";
      if (u && p != cfg.battery.pin) { r += String("in use (") + u + ")"; continue; }
      if (p == cfg.battery.ctrlPin) { r += "the battery divider's switch (battery.ctrl_pin)"; continue; }
      analogSetPinAttenuation(p, ADC_11db);
      bool mine = p == cfg.battery.pin;
      if (mine) { ctrl(true); delay(2); }
      int mv = readMv(p);
      if (mine) {
        ctrl(false);
        analogSetPinAttenuation(p, attenFor(cfg.battery.dividerX100));
        r += String(mv) + " mV (battery.pin, divider on: " + String(mv * cfg.battery.dividerX100 / 100000.0f, 2) + " V)";
        continue;
      }
      r += mv < 0 ? String("no reading") : String(mv) + " mV";
    }
    return r;
  }
  if (!a.isEmpty()) return "ERR usage: battery [scan]";
  cJSON *o = cJSON_CreateObject();
  batteryStatusJson(o);
  char *s = cJSON_PrintUnformatted(cJSON_GetObjectItem(o, "battery"));
  String r = s ? s : "{}";
  free(s);
  cJSON_Delete(o);
  return r;
}
