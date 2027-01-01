// Optional GPS / GNSS receiver: NMEA 0183 over a UART (UART1), such as the Heltec GPS hat on the
// RC32 header (Quectel L76K, 9600 baud).
//
// gps.enabled (on by default on the RC32). With gps.pins.rx -1 and gps.baud 0 (the defaults) the
// receiver is found at boot: the free header GPIOs are watched for serial traffic, the bit rate is
// measured from the shortest pulse, and the first pin that gives NMEA sentences with good checksums
// is used. A missing receiver only shows as "not found" in the status (and is looked for again
// now and then): the router never waits on it.
//
// What it gives: the position, altitude, speed, course, satellites and fix quality (status "gps",
// GET /api/gps, serial `gps`), and the clock from GPS time while NTP has not set it (gps.set_clock),
// so logs and the client list have the right time on a network with no internet.
//
// A position from the host (1.11, caps.gps_set): a device that knows where this unit is - the SegAP device
// it hangs on - sends its own (POST /api/gps/position, console `gps set`). Kept in RAM only, until its
// ttl_s is over; it works without a receiver and with GPS off. It is used while the unit has no fix of
// its own younger than 60 s, and never shown as its own: status gps.host, beside gps.fix / lat / lon.
#pragma once
#include <Arduino.h>
#include "config.h"

bool gpsBoardHas();                                      // every board can take a receiver on a UART
bool gpsValidate(const RouterConfig &c, String &err);    // pins vs. reserved / Ethernet / LoRa
void gpsBegin();
void gpsLoop();
// client sharing: 0 off, 1 no receiver (searching / not found), 2 receiver without a fix, 3 fix; sats = satellites used
int gpsSummary(int *sats);
// client sharing: where this unit is, and the position's age in s: its own fix younger than 60 s, else the
// host's (*host true), else its own last one; false without any
bool gpsPosition(double *lat, double *lon, uint32_t *ageS, bool *host);
bool gpsHostSet(const char *json, String &err);          // POST /api/gps/position
void gpsStatusJson(void *cjsonParent);                   // adds "gps" to the status object (a cJSON *)
String gpsJson();                                        // the same object on its own (GET /api/gps)
String gpsRawJson();                                     // {"lines":[...]}: the last NMEA sentences (GET /api/gps/raw)
bool gpsProbe();                                         // look for the receiver again (POST /api/gps/probe); false when off
String gpsConsole(const String &args);                   // serial `gps [probe|raw|set ...|clear]`
