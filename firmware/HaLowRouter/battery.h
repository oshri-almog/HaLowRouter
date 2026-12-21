// Optional battery monitor: the voltage of a single-cell Li-ion / LiPo battery through a resistor
// divider on an ADC pin (battery.pin, battery.divider), such as the battery port of a GPS hat on
// the RC32 header. Reported as status "battery" (voltage, an estimated charge from the cell's
// discharge curve, low / absent) and on the overview.
//
// Serial `battery scan` reads every free ADC-capable header GPIO (those Ethernet, LoRa and GPS do
// not use) to find the pin a hat wires its divider to.
#pragma once
#include <Arduino.h>
#include "config.h"

bool batteryValidate(const RouterConfig &c, String &err);
void batteryBegin();
void batteryLoop();
int batteryPercent();                        // 0..100, -1 when off or no cell is read (client sharing)
void batteryStatusJson(void *cjsonParent);   // adds "battery" to the status object (a cJSON *)
String batteryConsole(const String &args);   // serial `battery [scan]`
