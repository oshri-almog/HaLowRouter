// Link status probes (every variant), for the client list's map: while someone watches it, each
// unit pings its own links and shares the results (clients.cpp).
//
// Watching: GET /api/clients?watch=1 (the web UI's Clients page, SegAP's network map) watches for
// 60 s; a plain GET /api/clients only reads what is still fresh. A "w" (seconds left) in a sharing
// message from a neighbouring unit watches for at most 60 s. Nothing is probed otherwise: an
// unwatched unit posts no tick and holds no raw PCB (the state, PSRAM first, is allocated at the
// first watch).
//
// While watched, from the tcpip thread (ticks posted every 1 s by linkProbeLoop):
//  - one 16-byte ICMP echo every 5 s to each target the loop task hands over (the live local
//    devices with an address: child routers and the USB host included), sent out of that LAN's
//    netif, at most LP_PER_TICK echoes per tick;
//  - the same to the active uplink's gateway, unless ulprobe.cpp already probes that uplink (its
//    gateway results are used instead), and never while a HaLow scan has the station off
//    channel.
// Every echo has a random id (esp-lwip's NAPT files echoes by id, see ulprobe.cpp), and the
// receive callback eats only replies to its own open echo: anything else goes on to the other
// raw PCBs (ulprobe, esp_ping) and lwIP's ICMP code.
//
// Results per target: the RTT of the latest reply among the last up-to-8 echoes and the loss
// over them. They expire 30 s after the newest measurement (a reply or a closed echo), and an RTT
// whose reply is older than that is never shown. The PCB is removed once the watch ends, and what
// is left is dropped once the watch has been over for longer than the expiry.
#pragma once
#include <Arduino.h>

static const int LP_DEV_MAX = 48;   // targets per tick (the client registry's size)

struct LpResult {
  bool hasRtt, hasLoss;
  uint16_t rttMs;
  uint8_t lossPct;   // 0..100
  uint32_t ageS;     // seconds since these values were measured
};

// loop: someone watches for secs more (clamped to 60); never shortens the watch. true = the
// watch began with this call (it was not watching).
bool linkProbeWatch(uint32_t secs);
uint32_t linkProbeWatchLeftS();   // loop: whole seconds of the watch left, 0 = not watching

// loop, every 1 s (clientsLoop): linkProbeWant() true = hand over this second's targets with
// linkProbeTarget() (lan: ClientIf), then call linkProbeLoop() in any case.
bool linkProbeWant(uint32_t now);
void linkProbeTarget(uint8_t lan, const uint8_t mac[6], uint32_t ip);
void linkProbeLoop(uint32_t now);

// loop: the link to a local device (its address must match the probed one) / to the uplink's
// gateway. false = nothing known.
bool linkProbeDevice(uint8_t lan, const uint8_t mac[6], uint32_t ip, LpResult &r);
bool linkProbeUplink(LpResult &r);
// loop: this unit's own reading of its uplink parent in dBm (-127..-1), 0 = unknown or wired.
// Read once a second while watched.
int8_t linkProbeUplinkRssi();

extern "C" void linkProbeTickT(void *);   // tcpip: one probe tick
