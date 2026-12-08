// Linker wraps on lwIP's netif_set_default() and dns_setserver() (-Wl,--wrap, see
// build.ps1 / README), linked into every variant.
//
// With several uplinks only one may own the default route and the global DNS list, but
// esp_netif, lwIP's DHCP client and the HaLow libraries set both whenever any interface
// gets a lease, so a standby uplink reconnecting would steal them. The wraps:
//  - netif_set_default: in multi mode, a tcpip-thread caller may not move the default
//    away from the active uplink while that one is up with an address (counted);
//  - dns_setserver: a DHCP-supplied server (the call runs during IP input from an uplink
//    netif) is recorded per uplink; in multi mode it never reaches the global list, and
//    applyRoutingCb installs the active uplink's servers instead. In multi mode every
//    other call is held back too (counted, routing.dns_blocked): esp_netif clears the list
//    whenever a Wi-Fi STA associates or an Ethernet link comes up.
// netif_set_default calls from other tasks cannot be checked race-free: they pass, and the
// 2 s routing re-assert undoes them. Our own calls (applyRoutingCb) pass by setting
// g_ulOwn around them inside tcpip callbacks.
//
// On a Morse build (one uplink) every wrap only sets its seen flag and passes the call on.
// A self-test posted at boot calls both through the wraps in every variant, so status
// routing.wraps proves they are linked and reached.
#pragma once
#include <stdint.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "config.h"   // WAN_IF_COUNT

struct netif;

extern volatile bool g_ulRecord;   // Heltec, 2+ uplinks configured or USB an uplink: record DHCP DNS per uplink
extern volatile bool g_ulMulti;    // Heltec, 2+ uplinks present: block foreign defaults / DNS
extern bool g_ulOwn;               // set only inside tcpip callbacks around our own calls
// tcpip only (applyRoutingCb writes, the wraps and tcpip-side consumers read)
extern struct netif *g_ulActive;          // active uplink netif
extern volatile int8_t g_ulActiveIdx;     // wanIdx() of the active uplink, -1 none
extern struct netif *g_ulNif[WAN_IF_COUNT];   // uplink netifs by wanIdx() (nullptr: not an uplink / not started)
extern TaskHandle_t volatile g_tcpipTask;
// counters (status "routing"): defaults blocked, DHCP DNS servers recorded,
// global DNS list changed behind our back (multi mode); seen flags for routing.wraps
extern volatile uint32_t g_ulBlocked, g_ulDnsRec, g_ulSeenDef, g_ulSeenDns, g_ulDnsBlocked;
extern volatile bool g_ulDnsDirty;        // a recorded server changed: the routing pass re-applies
extern portMUX_TYPE g_ulDnsMux;           // g_ulDns, g_dnsGlobal
extern uint32_t g_ulDns[WAN_IF_COUNT][2];    // recorded DHCP DNS per uplink (network order, 0 = none)
extern uint32_t g_dnsGlobal[2];           // lwIP's global list as the last routing pass found it
extern volatile uint32_t g_dnsForeign;

bool ulDnsGet(int u, int i, uint32_t *ip);   // any task: recorded DNS i of uplink u (false if none)
bool ulInTcpip();                            // the current task is the tcpip thread
void ulWrapBegin();                          // netBegin: posts the self-test
void ulWrapLoop();                           // netLoop, every 1 s: retries a self-test that could not be posted
bool ulWrapsSeen();                          // both wraps were reached (status routing.wraps)
