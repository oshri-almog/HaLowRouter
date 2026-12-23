// Loop watchdog, see loopwd.h.
#include "loopwd.h"
#include <Arduino.h>
#include <esp_timer.h>
#include "netmgr.h"

static volatile uint32_t s_beatMs = 0;
static volatile uint8_t s_phase = LP_NONE;

static const char *const kPhase[LP_COUNT] = {"",        "net",      "usbnet",  "clients", "dhcpkeep", "web",
                                             "tunnel",  "cfgsafe",  "lora",    "gps",     "battery",  "netstats",
                                             "display", "fwup",     "time",    "button",  "console"};

const char *loopWdPhaseName(uint8_t p) { return p < LP_COUNT ? kPhase[p] : "?"; }

void loopWdPhase(LoopPhase p) {
  s_phase = p;
  s_beatMs = millis();
}

void loopWdFeed() { s_beatMs = millis(); }

// Every 5 s from the esp_timer task (no task and stack of its own: internal RAM is scarce on an AP).
// Nothing here may block: the restart record, then the restart (the cause and module are reported
// after it; a log line could wait on the USB console).
static void watchCb(void *) {
  uint32_t idle = millis() - s_beatMs;
  if (idle < (uint32_t)LOOPWD_S * 1000) return;
  netRestartRecordWhere(RST_LOOP_STUCK, s_phase);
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
