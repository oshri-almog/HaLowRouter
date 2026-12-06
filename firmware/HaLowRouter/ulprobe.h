// The uplink health probes (every variant): from the tcpip thread, each second, every probed
// uplink gets a round every wan.probe_s seconds: an ICMP echo to its gateway and, with the
// internet probe on, to the wan.probe hosts, sent out of that uplink's netif with its own
// address. Each round's replies are published as a snapshot that the loop task reads.
//
// Users:
//  - the uplink engine (uplinks.cpp, Heltec, multi or probe-only mode): the present uplinks;
//  - the BASE selector (HaLow station with halow.bases): HaLow.
// A unit with neither allocates nothing (a pointer), uses no raw PCB and posts no tick.
//
// While a HaLow scan is claimed or runs (halowScanBusy()), HaLow's open round is voided and no
// new one opens: the radio is off channel, so a missing reply says nothing about the BASE. For
// a quiet window after it (wan.probe_s + 2 s), ulProbeHalowDataOk / ulProbeHalowFresh return
// what they were when the pause began.
#pragma once
#include "uplinks.h"

struct UlProbeSnap {
  uint32_t ip, mask, gw;
  uint32_t rounds;        // closed rounds
  uint32_t sent, ok;
  uint32_t gwAge, inAge;  // ms since the last gateway / internet reply as of the tick, UINT32_MAX = never
  uint32_t closedAtMs;    // millis() the last round closed, 0 = none yet
  uint32_t paused;        // rounds voided by a HaLow scan
  uint16_t gwRtt, inRtt;
  int8_t gwOk, inOk;      // the last closed round: -1 not asked, 0 no reply, 1 reply
};
// OFF: not probed (no state, or not in the mask); NO_SOCKET: no raw PCB; STALLED: linked, not
// quiet, and no round closed for 3 * probe_s + 2 s (the tick is not running); OK otherwise.
enum UlProbeEngine : uint8_t { ULP_OFF, ULP_NO_SOCKET, ULP_STALLED, ULP_OK };

void ulProbeInit();                       // netBegin, right after uplinksInit: the state (PSRAM first)
bool ulProbeReady();                      // the state is allocated
// netBegin end: which uplinks to probe (bit 1 << wanIdx). 0 frees the state; otherwise the raw
// PCB is set up (retried by ulProbeLoop). false = nothing is probed.
bool ulProbeBegin(uint8_t mask);
void ulProbeLoop(uint32_t now);           // netLoop, every 1 s: post the tick
bool ulProbeSnap(WanIf w, UlProbeSnap &o);   // loop task: false if w is not probed
UlProbeEngine ulProbeEngine(WanIf w);     // loop task
void ulProbeSetFault(WanIf w, UlFault f);    // loop task: mirror of uplinks.cpp's test fault (probe swallow; LINK stops rounds)
void ulProbeSetHalowBaseFault(UlFault f);    // loop task: the BASE selector's test fault on HaLow (gw / inet; LINK counts as none)
bool ulProbeHalowQuiet();                 // any task: a HaLow scan is claimed or runs, or ended within probe_s + 2 s
// loop task: HaLow's gateway or, with the internet probe on, an internet host answered within
// the last round (wan.probe_s + 2 s); true when HaLow is not probed or has no raw PCB (judged
// by its link only). Latched while quiet.
bool ulProbeHalowDataOk();
bool ulProbeHalowFresh(bool inet);        // loop task: the gateway (inet: an internet host) answered within probe_s + 2 s; latched while quiet
extern "C" void ulProbeTickT(void *);     // tcpip: one probe tick (extern "C": build.ps1 looks for it)
