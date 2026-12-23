// Loop watchdog, see loopwd.h.
#include "loopwd.h"
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "logbuf.h"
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

static void watchTask(void *) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(5000));
    uint32_t idle = millis() - s_beatMs;
    if (idle < (uint32_t)LOOPWD_S * 1000) continue;
    uint8_t p = s_phase;
    logf("loop: stuck in %s for %u s; restarting", loopWdPhaseName(p), (unsigned)(idle / 1000));
    netRestartRecordWhere(RST_LOOP_STUCK, p);
    vTaskDelay(pdMS_TO_TICKS(200));   // the log line out to the console, if it can still go
    esp_restart();
  }
}

void loopWdBegin() {
  s_beatMs = millis();
  // above the loop task (1), below lwIP and the drivers; on the loop's core, so a busy other core
  // cannot starve it
  xTaskCreatePinnedToCore(watchTask, "loopwd", 3072, nullptr, 3, nullptr, ARDUINO_RUNNING_CORE);
}
