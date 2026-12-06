// Several gateways on one 802.11s HaLow mesh (F3, Heltec backend only).
//
// Roles, fixed once in meshgwBegin (any config change reboots the unit):
//  - MG_GW, a numbered gateway (halow.mode mesh_gw, halow.mesh_gw_id 1-4): hands out only its
//    share of the shared /24 (.100+25(k-1) to .124+25(k-1)) and filters the HaLow DHCP server
//    so it never answers a point bound to another gateway (option 54, slice), purging the
//    leases such requests created; test injection (`mesh inject`) exercises that filter.
//  - MG_POINT, a following mesh point (halow.mode mesh_point, halow.mesh_select not off): chooses
//    one announced gateway (internet first, then the mesh_select preference, mesh_prio, the number;
//    failback after mesh_failback_s) and makes it the HaLow netif's gateway and its DNS; inert
//    (exactly 1.2) until the first announcement, and again after 300 s without a usable gateway.
// Both announce roles listen on UDP MESHGW_PORT (HaLow netif only); a numbered gateway broadcasts
// {"v":1,"t":"gw",...} every 5-5.5 s. Both keep a table of the gateways heard and report conflicts
// (duplicate numbers, addresses, subnets, overlapping pools, unannounced DHCP servers).
//  - MG_NONE: everything else, including the Morse backend. Nothing runs: exactly 1.2.
//
// Threads: the loop task owns the timers, the console and the status; the tcpip thread owns
// lwIP state (the DHCP filter, tracking, sweep, injection). The loop reaches tcpip only by
// posting meshgwTickT (tcpip_try_callback, at most one post outstanding) with "want" bits set
// first. Nothing in the tcpip thread posts or blocks.
#pragma once
#include <Arduino.h>
#include "config.h"

struct cJSON;
struct udp_pcb;

enum MgVerdictCode : uint8_t { MG_PASS = 0, MG_DROP = 1 };
// One DHCP message as the HaLow server's receive hook parsed it (clients.cpp); lwIP order.
struct MgDhcpMsg {
  uint8_t raw;      // option 53 as sent (0 = none)
  bool boot;        // a BOOTREQUEST with the DHCP cookie
  uint8_t mac[6];
  uint32_t reqIp, ciaddr, sid;   // option 50, ciaddr, option 54
};

#if !HLR_HALOW_MORSE
void meshgwBegin(bool halowStarted);                     // netBegin, at the end: fixes the role, allocates, logs
void meshgwLoop(uint32_t now);                           // netLoop, EVERY pass, directly before the 1 s gate
extern "C" void meshgwTickT(void *);                     // tcpip; unmangled for the post-link check
MgVerdictCode meshgwDhcpBeforeT(void *arg, struct udp_pcb *pcb, const MgDhcpMsg &m);   // tcpip, HaLow server only
void meshgwDhcpAfterT(void *arg, struct udp_pcb *pcb, const MgDhcpMsg &m);             // tcpip, after a PASS
void meshgwStatusJson(cJSON *halow);                     // loop: adds halow.mesh (Heltec mesh modes)
String meshgwConsole(const String &args);                // loop: serial `mesh ...` (args after "mesh"): "OK ..." / "ERR ..."
// The point's gateway selection:
void meshgwApplyGwT();                                   // tcpip: applyRoutingCb step 0
bool meshgwSelChangedT();                                // tcpip: selection generation moved since the last call
uint32_t meshgwDns(uint8_t idx);                         // any task; 0 = no mesh DNS
bool meshgwPointActive();                                // any task: point with a selection
const char *meshgwSelectedName();                        // loop; "" when none; sanitised
int meshgwUse(const char *arg, String &msg);             // loop: 200 / 400 / 409
// The point's gateway watchdog ladder (netmgr.cpp halowGwResult / halowLinkCheck):
uint32_t meshgwPingTarget(uint32_t netifGw);             // loop: the selection, else netifGw
bool meshgwFaultUnreach();                               // loop: `mesh fault unreach` fails every check
int meshgwOnGwDead();                                    // loop: 0 today's path, 1 reselected, 2 PREQ sent
bool meshgwRepeerDue();                                  // loop, each failed check: restart now to re-peer
void meshgwGwOk();                                       // loop: a check passed (ends the episode)
// REPORT fan-out (clients.cpp reportTick): with a selection, the HaLow uplink in use and
// sys.share_clients on, the selection (nr 0) and up to 3 other usable gateways (nr 1) in rank
// order; returns their number, 0 = today's single REPORT to the WAN gateway.
int meshgwReportTargets(uint32_t dst[4], uint8_t nr[4]); // loop
#else
static inline void meshgwBegin(bool) {}
static inline void meshgwLoop(uint32_t) {}
static inline MgVerdictCode meshgwDhcpBeforeT(void *, struct udp_pcb *, const MgDhcpMsg &) { return MG_PASS; }
static inline void meshgwDhcpAfterT(void *, struct udp_pcb *, const MgDhcpMsg &) {}
static inline void meshgwStatusJson(cJSON *) {}
static inline String meshgwConsole(const String &) { return String("ERR not available on this firmware (no mesh)"); }
static inline void meshgwApplyGwT() {}
static inline bool meshgwSelChangedT() { return false; }
static inline uint32_t meshgwDns(uint8_t) { return 0; }
static inline bool meshgwPointActive() { return false; }
static inline uint32_t meshgwPingTarget(uint32_t netifGw) { return netifGw; }
static inline int meshgwReportTargets(uint32_t *, uint8_t *) { return 0; }
static inline const char *meshgwSelectedName() { return ""; }
static inline bool meshgwFaultUnreach() { return false; }
static inline int meshgwOnGwDead() { return 0; }
static inline bool meshgwRepeerDue() { return false; }
static inline void meshgwGwOk() {}
static inline int meshgwUse(const char *arg, String &msg) {   // same order as Heltec: argument first
  char *end = nullptr;
  long k = arg && *arg ? strtol(arg, &end, 10) : 0;
  if (!(arg && !strcasecmp(arg, "auto")) && !(end && !*end && k >= 1 && k <= 4)) {
    msg = "gw must be 1-4 or auto";
    return 400;
  }
  msg = "not available on this firmware (no mesh)";
  return 409;
}
#endif
