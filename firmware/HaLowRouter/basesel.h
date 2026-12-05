// The BASE selector (F1). A HaLow client (halow.mode "sta") that lists BASE BSSIDs in
// halow.bases stays pinned by BSSID to one BASE and moves to another one when it goes bad,
// without rebooting and without ever going back to an unpinned station (bssid 0) while the
// selector runs:
//  - health comes from the probe core (ulprobe.cpp): association, address, gateway and (with
//    wan.inet_probe on) internet replies over HaLow; a BASE that stays bad for halow.fail_s
//    is blacklisted and the next candidate is pinned;
//  - link and address failures move at once (the pin wait is the search); gateway and
//    internet failures move straight to a BASE seen recently, otherwise after up to two
//    directed scans, each followed by one probe round of the current BASE;
//  - with nothing to move to the station stays (re-associating every 10 min) or, while it is
//    not associated, cycles the pin through the listed BASEs;
//  - optional failback to an earlier listed BASE (halow.failback), a flap limiter, RAM-only
//    BSSID-scoped test faults (serial `halow base fault`), and a crash guard in RTC memory: two
//    crash resets in a row while a selector driver action was armed pause the selector for the
//    next boot, which then starts unpinned.
//
// Threads (all loop task unless noted):
//  - baseSelLoop runs from netLoop every 1 s, after halowAssocCheck() and ulProbeLoop(). The
//    status, the web handlers and the serial console run in the loop task too, so the selector
//    state (PSRAM) is the loop task's alone and needs no lock;
//  - driver actions go through netmgr's owner wrappers (netHalowRetarget, netHalowSelScan,
//    netHalowReassociate): called directly on the Heltec backend, queued to the "halow" task on
//    Morse. The selector never calls mmwlan itself and adds no tcpip post;
//  - baseSelConfigured / baseSelActive / baseSelBusy may be called from any task.
//
// basesel.cpp has no backend #if. Units without BASEs (or not a HaLow station) run none of it:
// no allocation, no boot pin, no "base" status object.
#pragma once
#include <Arduino.h>
#include "config.h"

struct cJSON;

// ---- Constants (-D tunable; the ones marked "k" are exported in status halow.base.k) -------
#ifndef BS_PIN_S
#define BS_PIN_S 50              // k: wait for association to a new pin
#endif
#ifndef BS_PIN_BOOT_S
#define BS_PIN_BOOT_S 60         // k: wait for association to the boot pin
#endif
#ifndef BS_BL_SHORT_S
#define BS_BL_SHORT_S 120        // k: blacklist after link, addr, pin or manual (no strike)
#endif
#ifndef BS_BL_GW_S
#define BS_BL_GW_S 300           // k: gw/inet blacklist 300 * 2^(strikes - 1) ...
#endif
#ifndef BS_BL_MAX_S
#define BS_BL_MAX_S 1800         // k: ... capped here
#endif
#ifndef BS_STRIKE_HEAL_S
#define BS_STRIKE_HEAL_S 600     // k: healthy time on a BASE that clears its strikes
#endif
#ifndef BS_STRIKE_FORGET_S
#define BS_STRIKE_FORGET_S 3600  // strikes are also cleared this long after the last one
#endif
#ifndef BS_FRESH_S
#define BS_FRESH_S 120           // k: a sighting is fresh; a miss counts toward ABSENT this long
#endif
#ifndef BS_SCAN_S
#define BS_SCAN_S 25             // k: the selector waits this long for one scan
#endif
#ifndef BS_SCAN_TRIES
#define BS_SCAN_TRIES 2          // k: failover scans before a direct pin
#endif
#ifndef BS_SCAN_DWELL_MS
#define BS_SCAN_DWELL_MS 60      // k: selector scan dwell per channel (netmgr / halow_morse use it)
#endif
#ifndef BS_FB_HOLD_S
#define BS_FB_HOLD_S 60          // k: failback: healthy this long before the first scan
#endif
#ifndef BS_FB_CONFIRM_S
#define BS_FB_CONFIRM_S 60       // k: failback: next scan after the preferred BASE was seen
#endif
#ifndef BS_FB_PERIOD_S
#define BS_FB_PERIOD_S 300       // k: failback: next scan after it was not seen
#endif
#ifndef BS_RESCAN_1_S
#define BS_RESCAN_1_S 60         // no_candidate rescans: +60, +120, +300 s after the episode start ...
#endif
#ifndef BS_RESCAN_2_S
#define BS_RESCAN_2_S 120
#endif
#ifndef BS_RESCAN_3_S
#define BS_RESCAN_3_S 300
#endif
#ifndef BS_RESCAN_EVERY_S
#define BS_RESCAN_EVERY_S 300    // ... then every 300 s
#endif
#ifndef BS_REASSOC_EVERY_S
#define BS_REASSOC_EVERY_S 600   // k: no_candidate re-association period
#endif
#ifndef BS_REASSOC_GAP_S
#define BS_REASSOC_GAP_S 30      // k: no selector scan within this long of a re-association
#endif
#ifndef BS_DWELL_MAX_S
#define BS_DWELL_MAX_S 300       // k: max pin dwell while cycling
#endif
#ifndef BS_FLAP_N
#define BS_FLAP_N 6              // k: flap limiter: automatic moves ...
#endif
#ifndef BS_FLAP_WIN_S
#define BS_FLAP_WIN_S 600        // k: ... within this window ...
#endif
#ifndef BS_FLAP_PAUSE_S
#define BS_FLAP_PAUSE_S 300      // k: ... then moves pause this long (link moves excepted)
#endif
#ifndef BS_STUCK_REBOOT_S
#define BS_STUCK_REBOOT_S 600    // k: stuck time that restarts the unit; must equal netmgr's WD_STUCK_RESTART_MS / 1000
#endif
#ifndef BS_RTC_GOOD_S
#define BS_RTC_GOOD_S 60         // k: healthy time before the last-good BSSID is written
#endif
#ifndef BS_ARM_MAX_S
#define BS_ARM_MAX_S 70          // k: max crash-guard arm per action
#endif
#ifndef BS_GUARD_CLEAR_S
#define BS_GUARD_CLEAR_S 600     // k: active uptime that clears the crash count
#endif
#ifndef BS_DRV_FIX_S
#define BS_DRV_FIX_S 5           // k: driver pin != physical pin this long -> retarget again
#endif
#ifndef BS_OTHER_BSSID_S
#define BS_OTHER_BSSID_S 10      // pinned_wait: associated to another BSSID this long -> re-apply once
#endif
#ifndef BS_BOOT_RUN_S
#define BS_BOOT_RUN_S 120        // the boot arm is dropped if HaLow is not running this long after boot
#endif
#ifndef BS_UNLISTED_TTL_S
#define BS_UNLISTED_TTL_S 600    // an unlisted BSSID unseen this long is forgotten
#endif
#ifndef BS_FAULT_DEFAULT_S
#define BS_FAULT_DEFAULT_S 300   // test fault default length ...
#endif
#ifndef BS_FAULT_MAX_S
#define BS_FAULT_MAX_S 3600      // ... and maximum
#endif
#ifndef BS_BLACKHOLE
#define BS_BLACKHOLE 0x02, 0x48, 0x4C, 0x52, 0x42, 0x48   // link test fault pin (locally administered, unicast)
#endif

// ---- API -----------------------------------------------------------------------------------
// netBegin, after restartRecordTake() / uplinksInit() and before the HaLow bring-up: the RTC
// record (crash counting), the selector state (PSRAM first), activation, the boot pin and its
// crash-guard arm. A unit without the memory for the state boots unpinned, as without BASEs.
void baseSelInit();
// what halowStaStart pins at boot (false = unpinned: no BASEs, a crash-guard boot, no memory)
bool baseSelBootPin(uint8_t out[6]);
// netBegin end, after the bring-up and before ulProbeBegin(mask): engine scans that ended
// before this point are not the selector's
void baseSelBegin();
void baseSelLoop(uint32_t now);   // netLoop, every 1 s
bool baseSelConfigured();         // any task: HaLow STA with >= 1 listed BSSID (status "base" present)
bool baseSelActive();             // any task: configured, not paused by the crash guard, state allocated
bool baseSelBusy();               // any task: pinned_wait / assoc_wait / probing_alt (web scans refuse)
uint32_t baseSelStuckS();         // halowWdSelector (netmgr): associated and linked without data, s
// Manual control: to = "1"-"4", a BSSID, "next" or "auto". false: err and the HTTP code
// (400 / 409). true: code 200 and, when okJson is given, the reply body.
bool baseSelSwitch(const char *to, String &err, int &code, String *okJson = nullptr);
// Test fault (RAM only): target "current", "1"-"4", a BSSID or "all"; mode "none", "link",
// "gw" or "inet"; secs 1-3600 (ignored for "none"). okJson: {"bssid","mode","secs"}.
bool baseSelFault(const char *target, const char *mode, uint32_t secs, String &err, String *okJson = nullptr);
bool baseSelScanNow(String &err);   // an informational selector scan; the state stays
void baseSelClear(bool all);        // `halow base clear [all]`
void baseSelStatusJson(cJSON *halow);   // adds halow.base when configured
// halowtest selcrash [sw]: arm, then abort() (or esp_restart() without a restart record).
// Returns only on refusal, with the reason in err.
bool baseSelTestCrash(bool sw, String &err);
// Serial `halow base [switch <1-4|BSSID|next|auto> | fault <current|1-4|BSSID|all>
// <none|link|gw|inet> [secs] | clear [all] | scan]` (args after "halow base"): the raw
// {"base":{...}} line without args, otherwise "OK <json>" or "ERR <reason>".
String baseSelCommand(const char *args);
