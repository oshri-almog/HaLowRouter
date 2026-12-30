// Loop watchdog: the web server, the console and most of the firmware's housekeeping run in
// Arduino's loop task, which no hardware watchdog watches (the task watchdog checks only the idle
// task). A call that never returns there leaves a unit that still routes and answers ping, but
// whose web API and console are dead until someone power-cycles it (seen on an RC32 HaLow station
// with no AP to join, 2026-12-23). So loop() marks each module it calls (loopWdPhase); an esp_timer
// callback restarts the unit when the loop has not moved for LOOPWD_S, recording the restart cause
// `loop_stuck` and the module it was in (sys.last_restart.where). Long work inside one call (a
// firmware upload received by the web server) feeds it with loopWdFeed().
#pragma once
#include <stdint.h>

#define LOOPWD_S 180

enum LoopPhase : uint8_t { LP_NONE, LP_NET, LP_USBNET, LP_CLIENTS, LP_DHCPKEEP, LP_WEB, LP_TUNNEL, LP_CFGSAFE, LP_LORA,
                           LP_GPS, LP_BATTERY, LP_NETSTATS, LP_DISPLAY, LP_FWUP, LP_TIME, LP_BUTTON, LP_CONSOLE, LP_COUNT };

void loopWdBegin();                 // end of setup(): starts the watch
void loopWdPhase(LoopPhase p);      // loop(): about to call module p (also feeds)
// A call that should be over in seconds (a HaLow station restart with a dead radio chip never returns,
// and the network stack stands still meanwhile): restart after s seconds instead; 0 = LOOPWD_S again.
void loopWdLimit(uint32_t s);
void loopWdFeed();                  // long work inside one module call: still alive
const char *loopWdPhaseName(uint8_t p);
