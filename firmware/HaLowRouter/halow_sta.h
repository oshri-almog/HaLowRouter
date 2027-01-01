// Raw HaLow station control, shared by both HaLow backends. The firmware builds the
// mmwlan_sta_enable() arguments itself (one implementation for both backends) instead of
// Heltec's HaLow.begin(), whose private sta_args leave the reconnect scan back-off at the
// SDK default of 512 s:
//  - reconnect scan back-off capped at HLR_HALOW_SCAN_LIMIT_S (30 s): a remote finds a
//    BASE that came back (or another BASE with the same SSID) within 30 s;
//  - background scan / roaming explicitly off, so the driver never moves the station on
//    its own (the firmware decides);
//  - optional BSSID pin (all zero = any AP with the SSID).
// This file uses only the Morse API (no Heltec wrapper code), so a Morse build links no
// Heltec library objects. The Heltec glue (status, events) is in netmgr.cpp.
//
// Owner task: functions marked "owner" call the Morse driver and must run in the one task
// that makes the backend's STA calls: the loop task on the Heltec backend (setup, netLoop,
// web handlers), the "halow" task on the Morse backend. The others are safe from any task.
#pragma once
#include <Arduino.h>
#include "mmwlan.h"

#ifndef HLR_HALOW_SCAN_LIMIT_S
#define HLR_HALOW_SCAN_LIMIT_S 30   // reconnect scan back-off limit (SDK default 512 s)
#endif

// Called on the Morse driver thread for every STA state change: must not block or call mmwlan.
typedef void (*HalowStaSink)(enum mmwlan_sta_state st);

// owner: store the args and enable the station. bssid nullptr / all zero = any AP.
// On failure the enable is retried every 10 s by halowStaService().
enum mmwlan_status halowStaStart(const char *ssid, const char *pass, const uint8_t bssid[6], HalowStaSink sink);
// owner: abort any scan, disable, enable again with the same args (sets up a fresh association).
enum mmwlan_status halowStaReassociate(const char *why);
// any task: the BSSID the next halowStaApplyTarget() pins (all zero = any AP). A static
// under a mux, because the Morse backend's queue messages are only 32 bits.
void halowStaSetTarget(const uint8_t bssid[6]);
// owner: apply the target set above (abort scan, disable, enable with the new BSSID).
enum mmwlan_status halowStaApplyTarget();
// owner, every 1-2 s and after STA events: enable retries, association-change detection.
void halowStaService();
// owner: hold the station off (a link test fault of the uplink engine: abort any scan,
// disable, no retries or re-associations meanwhile), or release it (enable again).
void halowStaHold(bool hold);

void halowStaSetChannelList(const struct mmwlan_s1g_channel_list *cl);   // before halowStaStart
bool halowStaRunning();                   // any task: halowStaStart() was called
enum mmwlan_sta_state halowStaState();    // any task: last state the driver reported
uint32_t halowStaConnGen();               // any task: number of MMWLAN_STA_CONNECTED events
bool halowStaHeld();                      // any task: halowStaHold(true) in force
#if !HLR_HALOW_MORSE
// owner: halowtest chip (the radio chip is reset behind the driver's back, as one that crashed), then, with
// [restart], the station restart that hangs on such a chip
bool halowStaTestChip(bool restart);
#endif
enum mmwlan_status halowStaTestStall();   // owner: halowtest stall (station off, the firmware not told)
// any task: associated, and the BSSID was read (halowStaService) since the latest CONNECTED,
// so it is the current AP and not the one before a re-association. out is zeroed when false.
bool halowStaAssocBssid(uint8_t out[6]);
// any task: the BSSID the station is pinned to (the last start or apply; it stays pinned while
// an enable is retried); false and all zero = any AP
bool halowStaPinned(uint8_t out[6]);
uint32_t halowStaPinnedAtMs();            // any task: millis() when that pin last changed, 0 = never

// owner getters (driver calls)
bool halowStaBssid(uint8_t out[6]);       // false unless associated
int16_t halowStaRssi();                   // dBm, 0 if unknown
uint16_t halowStaChannel();               // S1G channel of the current AP, 0 if unknown

// S1G channel of a frequency / bandwidth (opBw 0 = unknown) in a channel list, 0 if none.
uint16_t halowChanOf(const struct mmwlan_s1g_channel_list *cl, uint32_t freqHz, uint8_t bw, uint8_t opBw);

// The station associated again (to another BSSID, or to the same one after a disconnect or
// a re-association). The first association after boot is not reported. Any task; the latest
// change is kept until taken.
struct HalowStaChange {
  uint8_t bssid[6], was[6];
  bool moved;       // bssid != was
  uint16_t chan;    // 0 if not known yet
};
bool halowStaTakeChange(HalowStaChange &c);

// APs with our SSID that the station's own connection scans heard (sta_args.scan_rx_cb): one
// entry per BSSID with its latest time and strongest signal since the last take, at most 8
// (when full the oldest goes). Any task; the call drains what it returns.
struct HalowSighting {
  uint8_t bssid[6];
  int16_t rssi;
  uint16_t chan;    // 0 if not known
  uint32_t atMs;    // millis() of the latest sighting
};
int halowStaTakeSightings(HalowSighting *out, int max);

// Scan engine: one mmwlan scan at a time, shared by the web scans and the BASE selector. A
// caller claims it (any task), the owner starts the scan, the driver callbacks fill a 32-entry
// buffer (PSRAM when present) and end it, and any task reads the state and the results.
// STA mode only: Heltec AP and mesh scans keep the library's own path (netmgr.cpp).
struct HalowScanEntry {
  char ssid[33];
  uint8_t bssid[6];
  int16_t rssi;
  int8_t noise;
  uint32_t freqHz;
  uint8_t bw, opBw;
  uint16_t chan;          // S1G channel of the AP's operating channel, 0 if unknown
  char sec[8];            // OPEN / SAE / OWE / PSK / UNKNOWN
};
enum HalowScanOwner : uint8_t { HSO_NONE, HSO_WEB, HSO_SEL };
enum HalowScanState : uint8_t { HSS_IDLE, HSS_CLAIMED, HSS_RUNNING, HSS_OK, HSS_TERMINATED, HSS_FAILED };
// The latest scan. HSS_CLAIMED: a claim waits for its start, and gen and the other fields still
// describe the scan before it (the start makes gen + 1). startMs / endMs are never 0 once set.
struct HalowScanInfo {
  HalowScanState st;
  HalowScanOwner owner;
  uint32_t gen, startMs, endMs;
  uint8_t n;              // entries in the buffer
  bool directed;          // only our SSID was asked for (and kept)
};
// any task: false while another claim or a scan is active. A claim that has not started stops
// blocking others after 10 s; its holder can still start until another claim replaces it.
bool halowScanClaim(HalowScanOwner o);
void halowScanRelease(HalowScanOwner o);   // any task: drop o's claim if it never started
// owner: start the scan o claimed (the claim is used up). directed = our SSID only; dwellMs 0 =
// SDK default. Without o's claim: MMWLAN_INVALID_ARGUMENT and nothing changes. With it, a
// refusal (MMWLAN_UNAVAILABLE while the station is not started or is held, MMWLAN_NO_MEM) or a
// rejected request ends this scan at once (HSS_FAILED, or HSS_TERMINATED when the driver's own
// completion came first) and wakes halowScanWait().
enum mmwlan_status halowScanStart(HalowScanOwner o, bool directed, uint32_t dwellMs);
// owner, every 1-2 s: a scan without a completion for 90 s is aborted (HSS_FAILED, unless the
// abort completes it as HSS_TERMINATED)
void halowScanService();
HalowScanInfo halowScanInfo();                      // any task
int halowScanCopy(HalowScanEntry *out, int max);    // any task: the latest scan's entries
bool halowScanBusy();                               // any task: claimed (not expired) or running
bool halowScanWait(uint32_t ms);   // blocks until a scan ends or ms pass (Morse scan()); true = ended
