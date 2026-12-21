// Optional TFT status display: the Heltec RS-T108 "TFT Display Extension Board for RadioCore"
// (1.08 inch, 128x220 RGB, NV3001B controller, 4-wire SPI, 3.3 V) on the RC32 2x10 header.
//
// T108 pins on the RC32 (Heltec RadioCore_Library, src/boards/heltec_rc32.h):
//   SCK 17, MOSI 38, CS 39, DC 16, RST 4, panel power enable 6 (active LOW), backlight 5 (active HIGH),
//   8 MHz SPI. The panel is write-only (no MISO), so it cannot be detected: "running" means the
//   firmware drives it, not that a panel answered.
//
// The display uses the SPI3 bus (HaLow owns SPI2) and header pins the W5500 Ethernet hat (38, 39, 4)
// and the LoRa module (5, 6, 16, 17, 38) also use, so it can only be enabled while Ethernet and LoRa
// are off. It is off by default.
//
// It shows the router's status on up to 8 pages, redrawn every refresh_s (5 s by default) from the same status the web UI
// reads. Each page has its own title, text size (1-3) and list of items from the catalog in
// display.cpp (system, CPU, memory, WAN, traffic, HaLow, Wi-Fi, Ethernet, USB, clients, network
// nodes, battery, GPS, LoRa, layout). The BOOT button turns to the next page and wakes a
// sleeping screen; display.page_s turns pages by itself, display.sleep_s switches the backlight off.
#pragma once
#include <Arduino.h>
#include "config.h"

bool displayBoardHas();                                       // the RC32 (header); not the XIAO
bool displayValidate(const RouterConfig &c, String &err);   // pins, board, Ethernet / LoRa conflicts
bool displayUsesPin(const RouterConfig &c, int p);           // true while the display is enabled and uses p
void displayBegin();
void displayLoop();
void displayStatusJson(void *cjsonParent);                    // adds "display" to the status object (a cJSON *)
String displayConsole(const String &args);                    // serial `display [next|page <n>|test|wake|sleep]`
String displayCommand(const String &args);                    // the same for POST /api/display ("next", "page 2", "test", ...)

// The item catalog (what a page can show). Items are saved by name in display.pages[].items.
int displayItemId(const char *name);                          // -1 = unknown
const char *displayItemName(uint8_t id);
String displayItemsJson();                                    // GET /api/display/items: [{id, group, desc, list}]
void displayDefaultPages(DisplayCfg &d);                      // overview, HaLow, clients, traffic, network
