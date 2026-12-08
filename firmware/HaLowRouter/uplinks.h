// Several uplinks on one unit. Every interface in a client role is an uplink (config.h:
// configIsUplink, wan.order); one of them at a time is active, and the default route, the
// router's DNS and the "WAN" status follow it (netmgr.cpp).
//
// With two or more present uplinks (Heltec backend) the engine in uplinks.cpp switches between
// them. The probe core (ulprobe.cpp) probes every uplink each wan.probe_s seconds from the
// tcpip thread: an ICMP echo to its gateway and, with the internet probe on, to the wan.probe
// hosts, sent out of that uplink's netif. The loop task turns the rounds into a state per
// uplink (checking / healthy / failed after wan.ok_n / wan.fail_n rounds) and picks the
// active uplink:
//  - failover at once to a better uplink;
//  - failback to an earlier one in wan.order once it has been healthy for wan.failback_s.
// The engine also handles:
//  - a cold Wi-Fi standby: the client connects only while it may be needed;
//  - a DHCP uplink whose subnet overlaps a LAN: refused, and a Wi-Fi one is parked for 10 min;
//  - RAM-only test faults (serial `uplink fault`).
//
// An uplink whose interface did not start (no Ethernet chip, say) is "absent": it is passed
// over for the active uplink (unless none started) and the UI warns about it, instead of the
// firmware rewriting the saved config.
//
// The Morse backend runs one uplink: there the functions below are inline stand-ins and
// nothing of uplinks.cpp is linked (build.ps1 checks that).
#pragma once
#include "config.h"

struct cJSON;

enum UlState : uint8_t { ULS_OFF, ULS_ABSENT, ULS_COLD, ULS_DOWN, ULS_CHECKING, ULS_HEALTHY, ULS_FAILED, ULS_REFUSED };
// Test faults: link = the uplink's link is taken down (HaLow station disabled, Wi-Fi client
// parked, Ethernet / USB netif link down); gw = no reply from anywhere (probes and data);
// inet = only hosts outside the uplink's subnet stop answering.
enum UlFault : uint8_t { ULF_NONE, ULF_LINK, ULF_GW, ULF_INET };

#if !HLR_HALOW_MORSE
void uplinksInit();             // netBegin, first: what the uplink wraps record; engine memory
void uplinksDecide();           // netBegin, once the interfaces started: presence, multi mode, the active uplink
bool uplinksMulti();            // several present uplinks are switched between
bool uplinksPresent(WanIf w);   // configured as an uplink and its interface started
// netLoop, every pass: state, selection, standby (1 s ticks, or at once after a kick)
// (extern "C": build.ps1 looks for it)
extern "C" void uplinksLoop(uint32_t now);
void uplinksKick();             // any task: a link event, so decide on the next netLoop pass
bool uplinksWifiWantedAtBoot(); // wifiBegin: false = cold Wi-Fi standby, do not connect yet
UlFault uplinksFaultOf(WanIf w);   // any task: the test fault on that uplink
// For the HaLow link watchdog (netmgr.cpp), loop task:
WanIf uplinksOtherHealthy(WanIf w);   // a healthy uplink other than w (the active one first), WAN_NONE if none
bool uplinksHalowIsTop();       // no present uplink ahead of HaLow in wan.order is usable (healthy or being checked)
// Probe-only mode: a numbered mesh gateway (configMeshGwNumbered) outside multi mode still
// probes its present uplinks and keeps their states (no selection, standby, refusal or pin),
// so it can announce whether it has internet. Loop task only:
bool uplinksProbeOnly();        // the engine runs in probe-only mode
bool uplinksProbeActive();      // the engine runs (multi or probe-only), the internet probe is on and a probe round can run
int8_t uplinksInetAny();        // 1 a present uplink is healthy; -1 one is still being checked (or its probes stalled); else 0
// loop task: pin the active uplink ("auto" clears the pin; runtime only), or set a test fault
// (RAM only, ends after secs, mode "none" clears it). false with the reason in err.
bool uplinksUse(const char *iface, String &err);
bool uplinksFault(const char *iface, const char *mode, uint32_t secs, String &err);
// netStatusJson, multi or probe-only mode: the engine's wan.* keys and the "uplinks" entries
void uplinksStatusJson(cJSON *wan, cJSON *uplinks);
// Serial `uplink [use <eth|halow|wifi|usb|auto> | fault <if> <none|link|gw|inet> [secs]]` (args
// after "uplink"): "OK <json>" or "ERR <reason>"
String uplinksCommand(const char *args);
#else
static inline void uplinksInit() {}
static inline void uplinksDecide() {}   // the active uplink stays the configured one
static inline bool uplinksMulti() { return false; }
// The HaLow station starts in the background on this backend, so presence is not known at
// boot; a single uplink is never left out anyway.
static inline bool uplinksPresent(WanIf w) { return configIsUplink(cfg, w); }
static inline void uplinksLoop(uint32_t) {}
static inline void uplinksKick() {}
static inline bool uplinksWifiWantedAtBoot() { return true; }
static inline UlFault uplinksFaultOf(WanIf) { return ULF_NONE; }
static inline WanIf uplinksOtherHealthy(WanIf) { return WAN_NONE; }
static inline bool uplinksHalowIsTop() { return true; }
static inline bool uplinksProbeOnly() { return false; }   // no numbered mesh gateway on this backend
static inline bool uplinksProbeActive() { return false; }
static inline int8_t uplinksInetAny() { return 0; }
static inline bool uplinksUse(const char *, String &err) {   // the web UI's "Use now"
  err = "not available on this firmware (one uplink only)";
  return false;
}
static inline void uplinksStatusJson(cJSON *, cJSON *) {}   // never multi: netmgr lists the one uplink
#endif
