// Loop watchdog, see loopwd.h.
#include "loopwd.h"
#include <Arduino.h>
#include <esp_timer.h>
#include "netmgr.h"
#include "logbuf.h"
#include "halow_log.h"

static volatile uint32_t s_beatMs = 0;
static volatile uint8_t s_phase = LP_NONE;
static volatile uint32_t s_limitS = LOOPWD_S;

static const char *const kPhase[LP_COUNT] = {"",        "net",      "usbnet",  "clients", "dhcpkeep", "web",
                                             "tunnel",  "cfgsafe",  "lora",    "gps",     "battery",  "netstats",
                                             "display", "fwup",     "time",    "button",  "console"};

const char *loopWdPhaseName(uint8_t p) { return p < LP_COUNT ? kPhase[p] : "?"; }

void loopWdPhase(LoopPhase p) {
  s_phase = p;
  s_beatMs = millis();
}

void loopWdFeed() { s_beatMs = millis(); }

void loopWdLimit(uint32_t s) {
  s_beatMs = millis();
  s_limitS = s ? s : LOOPWD_S;
}

// Every 5 s from the esp_timer task (no task and stack of its own: internal RAM is scarce on an AP).
// Nothing here may block: the restart record, then the restart (the cause and module are reported
// after it; a log line could wait on the USB console).
static void watchCb(void *) {
  uint32_t idle = millis() - s_beatMs;
  if ((int32_t)idle < (int32_t)(s_limitS * 1000)) return;   // signed: the loop may have beaten just now
  uint8_t p = s_phase;
  netRestartRecordWhere(RST_LOOP_STUCK, p);   // RTC memory: read back by the next boot (netmgr.cpp)
  halowLogLastWords();   // what the HaLow driver said meanwhile
  char b[80];
  snprintf(b, sizeof(b), "loop: stuck in %s for %u s, restarting", loopWdPhaseName(p), (unsigned)(idle / 1000));
  logLastWords(b);   // the next boot prints it (logbuf.h)
  esp_restart();
}

void loopWdBegin() {
  s_beatMs = millis();
  static esp_timer_handle_t t = nullptr;
  esp_timer_create_args_t a = {};
  a.callback = watchCb;
  a.name = "loopwd";
  if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_periodic(t, 5000000ULL);
}
