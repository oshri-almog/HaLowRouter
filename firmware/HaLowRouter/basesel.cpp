// The BASE selector (F1). See basesel.h.
#include "halow_if.h"   // first, as in every file here (struct netif layout); nothing below touches lwIP
#include "basesel.h"
#include "halow_sta.h"
#include "ulprobe.h"
#include "uplinks.h"
#include "netmgr.h"
#include "logbuf.h"
#include "usbnet.h"
#include "cJSON.h"
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_system.h>

static_assert(sizeof(HalowCfg::bases) == HLR_BASES * 6, "halow.bases holds HLR_BASES BSSIDs");
static_assert(HLR_BASES >= 1 && HLR_BASES <= 9, "BASE numbers are one digit (switch to=1-4, status idx)");

// ---------------------------------------------------------------------------
// State: one block in PSRAM (internal RAM without it), loop task only
// ---------------------------------------------------------------------------

static const int CAND_LISTED = HLR_BASES;    // cand[0..3]: the listed BASEs, at their config index
static const int CAND_MAX = HLR_BASES + 4;   // + up to 4 unlisted same-SSID BSSIDs (the strongest)
static const int FAULT_SLOTS = 4;            // BSSID test faults; fault[FAULT_SLOTS] is the "all" entry
static const int SCAN_COPY_MAX = 32;         // the scan engine's result buffer (halow_sta.cpp)
static const int SIGHT_MAX = 8;              // the scan_rx_cb sightings ring (halow_sta.cpp)
static const uint32_t MS_CAP = 0x40000000u;  // badMs / stuckMs stop growing here (no wrap in a long outage)
static const uint8_t STRIKE_CAP = 16;

enum BsState : uint8_t { BSS_OFF, BSS_PAUSED, BSS_HELD, BSS_PINNED_WAIT, BSS_ASSOC_WAIT, BSS_ON_BASE, BSS_PROBING_ALT, BSS_NO_CAND };
static const char *const kStateName[] = {"off", "paused", "held", "pinned_wait", "assoc_wait", "on_base", "probing_alt", "no_candidate"};
// why a BASE failed (link .. inet), or why the pin moved (any of them)
enum BsWhy : uint8_t { BW_NONE, BW_LINK, BW_ADDR, BW_GW, BW_INET, BW_PIN, BW_MANUAL, BW_FAILBACK };
static const char *const kWhyName[] = {"", "link", "addr", "gw", "inet", "pin", "manual", "failback"};
static const char *const kFailText[] = {"", "link lost", "no address", "gateway not answering", "internet not answering"};
static const char *const kKindWord[] = {"", "link", "address", "gateway", "internet"};
enum BsAction : uint8_t { BA_NONE, BA_MOVE, BA_SCAN, BA_NO_CAND, BA_PAUSED };   // what a failure led to
static const char *const kActionName[] = {"", "move", "scan", "no_candidate", "paused"};
enum BsPurpose : uint8_t { BP_NONE, BP_FAILOVER, BP_FAILBACK, BP_RESCAN, BP_INFO };   // selector scans
static const char *const kPurposeName[] = {"", "failover", "failback", "rescan", "info"};
enum BsSeen : uint8_t { SEEN_UNKNOWN, SEEN_FRESH, SEEN_MISSED1, SEEN_ABSENT };
static const char *const kSeenName[] = {"unknown", "fresh", "missed1", "absent"};
enum BsBoot : uint8_t { BOOT_FIRST, BOOT_LAST_GOOD, BOOT_ROTATED, BOOT_UNPINNED };
static const char *const kBootName[] = {"first", "last_good", "rotated", "unpinned"};
static const char *const kBootWhy[] = {"first listed BASE", "last good BASE", "rotated after a watchdog restart",
                                       "crash guard: unpinned for this boot"};
enum BsPausedBy : uint8_t { PB_NONE, PB_CRASH_GUARD, PB_FLAP };
// the driver action the crash guard is armed for (BsRtc.armed)
enum BsArm : uint8_t { ARM_NONE, ARM_BOOT, ARM_RETARGET, ARM_REASSOC, ARM_SCAN, ARM_TEST };
static const char *const kFaultName[] = {"none", "link", "gw", "inet"};          // UlFault
static const char *const kEngineName[] = {"off", "no_socket", "stalled", "ok"};  // UlProbeEngine
static const char *const kScanStateName[] = {"idle", "claimed", "running", "ok", "terminated", "failed"};   // HalowScanState
static const char *const kOwnerName[] = {"none", "web", "sel"};                  // HalowScanOwner

template <size_t N>
static const char *nameOf(const char *const (&t)[N], unsigned i) { return i < N ? t[i] : "?"; }

struct BsCand {
  uint8_t bssid[6];
  bool used;            // a listed slot with a BSSID, or an unlisted entry
  bool rssiSet;
  uint8_t misses;       // authoritative misses since the last sighting
  uint8_t blWhy;        // BsWhy of the blacklist entry
  uint8_t strikes;      // gw/inet blacklistings since the last heal
  int16_t rssi;         // of the last sighting that had one
  uint16_t chan;        // S1G channel, 0 = unknown
  uint32_t seenMs;      // last sighting (scan result, scan_rx_cb, association), 0 = never
  uint32_t missMs;      // start of the scan that missed it last
  uint32_t blUntil;     // blacklist end, 0 = none
  uint32_t strikeMs;    // the last strike
};

struct BsFault {        // one test fault, RAM only
  uint8_t bssid[6];
  uint8_t mode;         // UlFault; ULF_NONE = free slot
  uint32_t until, setMs;
};

struct BsFail {         // status last_fail
  bool valid;
  uint8_t kind, action; // BW_LINK .. BW_INET; BsAction
  uint8_t bssid[6];     // the BASE that failed
  uint16_t badS;        // bad time when it was declared failed
  uint32_t atMs, detectMs;
};

struct BsMove {         // status last_move
  bool valid, hasFail;
  uint8_t why, scans;
  uint8_t from[6], to[6];
  uint32_t atMs, failAtMs, detectMs, scanMs, applyMs;
  uint32_t assocMs, tookMs;   // UINT32_MAX = not yet
  char reason[48];
};

struct BsScan {         // status last_scan: the latest engine scan that ended (selector or web)
  bool valid;
  uint8_t purpose, owner, st, n;
  uint32_t gen, ms, endMs;
};

struct BaseSel {
  BsCand cand[CAND_MAX];
  BsFault fault[FAULT_SLOTS + 1];
  uint32_t flapAt[BS_FLAP_N];       // automatic move times (0 = empty slot)
  uint32_t flapUntil;               // flap pause end, 0 = none
  uint8_t flapHead;
  // state
  uint8_t st, pausedBy, pendWhy;    // BsState, BsPausedBy, the move a flap pause holds back
  uint8_t pin[6];                   // the logical target; never all-zero while active
  bool manual, started, pinFailed, reapplied;
  uint32_t pinAtMs, stateAtMs, waitMs, otherSince, pinFailAtMs, pinWaitMs;
  char why[64];
  // inputs and health, every tick
  uint8_t cur[6];                   // the associated BSSID (valid while assoc)
  uint8_t tgtBssid[6];              // the target BSSID associated since tgtAssocMs (0 = not on target)
  uint32_t tgtAssocMs;
  bool assoc, prevAssoc, onTarget, linked, engOk, quiet, noGw, dataOk, sigInet, ok, bad;
  uint8_t kind;                     // BW_LINK / BW_ADDR / BW_GW / BW_INET
  uint32_t lastTick, lastGood, rounds, roundsAtGood, badMs, stuckMs, healthySince, unassocAtMs;
  // the failure being handled
  bool failRecorded;
  uint8_t foScans;                  // selector scans this failover ran
  uint32_t foScanMs;
  BsFail lf;
  BsMove mv;
  // selector scans
  bool scanPending, altEnded, altOk;
  uint8_t scanPurpose, lastSelPurpose, probePurpose, scanTry;
  uint32_t scanGenBefore, scanGen, scanReqMs, doneGen, altEndMs, roundsAtScanEnd;
  BsScan ls;
  // failback
  bool fbGo;
  int8_t fbPref;
  uint8_t fbSeen;
  uint32_t nextFbAt;
  // no_candidate
  bool ncCycling, ncScanDone, ncScanOk, ncEarly;   // ncEarly: an extra rescan is due (rescanStep)
  uint8_t ncWhy, ncRescanIdx, cycleN;
  uint16_t dwellS;
  uint32_t ncStart, ncNextScan, ncNextReassoc, ncLastReassoc, ncGraceUntil, cycleAt, ncLastScan;
  // driver pin
  bool repinPending;
  uint32_t drvBadSince;
  // crash guard
  uint8_t armKind;
  uint8_t armTarget[6];
  bool guardCleared;
  uint32_t armAtMs, armConnGen;
  // counters (status)
  uint32_t failovers, failbacks, manualMoves, pinFails, retargetFails, repins, reassocs, noCand, cycles, cyclePins,
      scans, scanFails, scanBusy, recovered, paused;
};
static_assert(sizeof(BaseSel) <= 1152, "the selector state is meant to stay near 1 KB of PSRAM");

// RTC slow memory: survives every reset but power-on (random then, hence the seal)
struct BsRtc {
  uint32_t magic;            // BS_RTC_MAGIC
  uint8_t good[6], cur[6];   // last-good BSSID; the logical pin at the last accepted pin
  uint8_t armed;             // BsArm of the action in flight, ARM_NONE = none
  uint8_t count;             // crash resets in a row with an action armed
  uint16_t pad;
  uint32_t check;            // magic ^ fnv1a(good, cur, armed, count) ^ 0xA5A55A5A
};
static_assert(sizeof(BsRtc) == 24, "BsRtc is 24 B of RTC memory");
RTC_NOINIT_ATTR static BsRtc s_bsRtc;
static const uint32_t BS_RTC_MAGIC = 0x48425331u;   // "HBS1"

static BaseSel *s_bs = nullptr;            // allocated by baseSelInit when configured
static volatile bool s_bsActive = false;   // any task: configured, not tripped, state allocated
static volatile bool s_bsBusy = false;     // any task: a move or a selector scan in progress
static bool s_tripped = false;             // crash guard: paused (and unpinned) for this boot
static bool s_bootPinned = false;
static uint8_t s_bootPin[6];
static uint8_t s_bootKind = BOOT_UNPINNED;
static const uint8_t kZero[6] = {0, 0, 0, 0, 0, 0};
static const uint8_t kBlackhole[6] = {BS_BLACKHOLE};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static inline uint32_t stamp(uint32_t t) { return t ? t : 1; }   // 0 means "not set" in every *Ms / *At field
static inline uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline bool isZero(const uint8_t m[6]) { return !memcmp(m, kZero, 6); }
// a deadline (0 = none) still ahead / a due time (0 = none) reached; millis() wrap-safe
static inline bool ahead(uint32_t until, uint32_t now) { return until && (int32_t)(until - now) > 0; }
static inline bool due(uint32_t at, uint32_t now) { return at && (int32_t)(now - at) >= 0; }
static inline uint32_t leftS(uint32_t until, uint32_t now) { return ahead(until, now) ? (until - now + 999) / 1000 : 0; }
static inline uint32_t leftOfS(uint32_t spanMs, uint32_t elapsedMs) { return spanMs > elapsedMs ? (spanMs - elapsedMs + 999) / 1000 : 0; }

static uint32_t failMs() { return (cfg.halow.failS < 20 ? 20 : cfg.halow.failS) * 1000UL; }
// one probe round plus slack: ulprobe's quiet window after a scan, and the wait for a post-scan round
static uint32_t probeGraceMs() { return cfg.ul.probeS * 1000UL + 2000; }

static String macStr(const uint8_t *m) {
  char s[18];
  snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(s);
}

static void addMac(cJSON *o, const char *k, const uint8_t *m) { cJSON_AddStringToObject(o, k, macStr(m).c_str()); }

static void addNum(cJSON *o, const char *k, bool has, double v) {
  if (has) cJSON_AddNumberToObject(o, k, v);
  else cJSON_AddNullToObject(o, k);
}

static void addStr(cJSON *o, const char *k, bool has, const char *v) {
  if (has) cJSON_AddStringToObject(o, k, v);
  else cJSON_AddNullToObject(o, k);
}

static void addMacOr(cJSON *o, const char *k, bool has, const uint8_t *m) {
  if (has) addMac(o, k, m);
  else cJSON_AddNullToObject(o, k);
}

// an uptime stamp in seconds (the sys.uptime clock), null when not set
static void addAtS(cJSON *o, const char *k, uint32_t ms) { addNum(o, k, ms != 0, ms / 1000); }

static String printAndFree(cJSON *root) {
  char *s = cJSON_PrintUnformatted(root);
  String out(s ? s : "{}");
  if (s) cJSON_free(s);
  cJSON_Delete(root);
  return out;
}

static int listedIndexOf(const uint8_t m[6]) {
  if (isZero(m)) return -1;
  for (int i = 0; i < HLR_BASES; i++)
    if (!memcmp(cfg.halow.bases[i], m, 6)) return i;
  return -1;
}

static int listedCount() {
  int n = 0;
  for (int i = 0; i < HLR_BASES; i++)
    if (!isZero(cfg.halow.bases[i])) n++;
  return n;
}

// "BASE 2 Barn", "BASE 2" without a name, "BASE AA:BB:CC:DD:EE:FF" when unlisted (logs, why)
static String label(const uint8_t m[6]) {
  int i = listedIndexOf(m);
  if (i < 0) return "BASE " + macStr(m);
  String s = String("BASE ") + (i + 1);
  if (cfg.halow.baseNames[i][0]) {
    s += ' ';
    s += cfg.halow.baseNames[i];
  }
  return s;
}

// the label plus the BSSID, without repeating it for an unlisted BASE
static String labelMac(const uint8_t m[6]) {
  String s = label(m);
  if (listedIndexOf(m) >= 0) {
    s += ' ';
    s += macStr(m);
  }
  return s;
}

// ---------------------------------------------------------------------------
// Test faults and the physical pin
// ---------------------------------------------------------------------------

static bool faultOn(const BsFault &f, uint32_t now) { return f.mode != ULF_NONE && ahead(f.until, now); }

// a fault of this mode applies to the BSSID: its own entry or the "all" entry
static bool faultHas(const BaseSel *b, const uint8_t m[6], uint8_t mode, uint32_t now) {
  const BsFault &all = b->fault[FAULT_SLOTS];
  if (faultOn(all, now) && all.mode == mode) return true;
  for (int i = 0; i < FAULT_SLOTS; i++) {
    const BsFault &f = b->fault[i];
    if (faultOn(f, now) && f.mode == mode && !memcmp(f.bssid, m, 6)) return true;
  }
  return false;
}

static bool linkFaulted(const BaseSel *b, const uint8_t m[6], uint32_t now) { return faultHas(b, m, ULF_LINK, now); }

// The probe swallow while associated to this BSSID. Written as comparisons: ULF_GW is 2 and
// ULF_INET is 3, so max() would pick the weaker fault.
static UlFault swallowOf(const BaseSel *b, const uint8_t m[6], uint32_t now) {
  if (faultHas(b, m, ULF_GW, now)) return ULF_GW;
  if (faultHas(b, m, ULF_INET, now)) return ULF_INET;
  return ULF_NONE;
}

// what the driver is pinned to for a logical pin: the black hole while a link fault applies
static void physicalPin(const BaseSel *b, const uint8_t logical[6], uint8_t out[6], uint32_t now) {
  memcpy(out, linkFaulted(b, logical, now) ? kBlackhole : logical, 6);
}

// ---------------------------------------------------------------------------
// RTC record and crash guard
//
// A reset counts as a crash when a selector driver action was armed and the reset reason is
// a panic or a watchdog, or a software restart without netmgr's restart record (MMOSAL asserts
// restart through esp_restart()). Two in a row: the selector is paused for the next boot, and
// that boot starts unpinned. Every deliberate restart writes a record first (netRestart).
// ---------------------------------------------------------------------------

static uint32_t fnv(uint32_t h, const uint8_t *p, size_t n) {
  while (n--) {
    h ^= *p++;
    h *= 16777619u;
  }
  return h;
}

static uint32_t rtcSealOf(const BsRtc &r) {
  uint32_t h = fnv(2166136261u, r.good, 6);
  h = fnv(h, r.cur, 6);
  h = fnv(h, &r.armed, 1);
  h = fnv(h, &r.count, 1);
  return r.magic ^ h ^ 0xA5A55A5Au;
}

static void rtcSeal() { s_bsRtc.check = rtcSealOf(s_bsRtc); }

static bool rtcValid() {
  return s_bsRtc.magic == BS_RTC_MAGIC && s_bsRtc.check == rtcSealOf(s_bsRtc) && s_bsRtc.armed <= ARM_TEST;
}

// Armed (and sealed) before every selector driver action; cleared when its outcome is seen
// (guardTick), on a refusal, or after BS_ARM_MAX_S. One slot: a new action replaces the old one.
static void armSet(BaseSel *b, uint8_t kind, const uint8_t target[6], uint32_t now) {
  b->armKind = kind;
  memcpy(b->armTarget, target ? target : kZero, 6);
  b->armAtMs = stamp(now);
  b->armConnGen = halowStaConnGen();
  s_bsRtc.armed = kind;
  rtcSeal();
}

static void armClear(BaseSel *b) {
  b->armKind = ARM_NONE;
  if (s_bsRtc.armed != ARM_NONE) {
    s_bsRtc.armed = ARM_NONE;
    rtcSeal();
  }
}

// ---------------------------------------------------------------------------
// Candidates
// ---------------------------------------------------------------------------

static int candFind(const BaseSel *b, const uint8_t m[6]) {
  if (isZero(m)) return -1;
  for (int i = 0; i < CAND_MAX; i++)
    if (b->cand[i].used && !memcmp(b->cand[i].bssid, m, 6)) return i;
  return -1;
}

static int rssiOf(const BsCand &c) { return c.rssiSet ? c.rssi : -32768; }

// fresh: seen within BS_FRESH_S, or associated. absent: 2+ authoritative misses in a row, the
// latest within BS_FRESH_S. missed1: one miss since its last sighting (2+ older ones: unknown).
static uint8_t seenOf(const BaseSel *b, int i, uint32_t now) {
  const BsCand &c = b->cand[i];
  if (b->assoc && !memcmp(c.bssid, b->cur, 6)) return SEEN_FRESH;
  if (c.misses >= 2 && now - c.missMs < BS_FRESH_S * 1000UL) return SEEN_ABSENT;
  if (c.misses == 1) return SEEN_MISSED1;
  if (c.seenMs && now - c.seenMs < BS_FRESH_S * 1000UL) return SEEN_FRESH;
  return SEEN_UNKNOWN;
}

// A new unlisted BSSID. A full table makes room only for a stronger newcomer: the weakest entry
// goes, never the target or the associated BSSID, and blacklisted entries only as a last resort.
static int candAdd(BaseSel *b, const uint8_t m[6], int16_t rssi, uint32_t now) {
  int slot = -1;
  for (int i = CAND_LISTED; i < CAND_MAX && slot < 0; i++)
    if (!b->cand[i].used) slot = i;
  if (slot < 0) {
    for (int pass = 0; pass < 2 && slot < 0; pass++)
      for (int i = CAND_LISTED; i < CAND_MAX; i++) {
        const BsCand &c = b->cand[i];
        if (!memcmp(c.bssid, b->pin, 6) || (b->assoc && !memcmp(c.bssid, b->cur, 6))) continue;
        if (!pass && ahead(c.blUntil, now)) continue;
        if (slot < 0 || rssiOf(c) < rssiOf(b->cand[slot])) slot = i;
      }
    if (slot < 0 || !rssi || rssiOf(b->cand[slot]) >= rssi) return -1;
  }
  BsCand &c = b->cand[slot];
  memset(&c, 0, sizeof(c));
  memcpy(c.bssid, m, 6);
  c.used = true;
  return slot;
}

// A sighting of a same-SSID BSSID at `at`: a scan result, a scan_rx_cb entry, or the association.
static void candNote(BaseSel *b, const uint8_t m[6], int16_t rssi, uint16_t chan, uint32_t at, uint32_t now) {
  if (isZero(m) || (m[0] & 1) || !memcmp(m, kBlackhole, 6)) return;
  if (linkFaulted(b, m, now)) return;   // a link-faulted BSSID looks gone
  int i = candFind(b, m);
  if (i < 0) i = candAdd(b, m, rssi, now);
  if (i < 0) return;
  BsCand &c = b->cand[i];
  at = stamp(at);
  if (!c.seenMs || (int32_t)(at - c.seenMs) > 0) c.seenMs = at;
  if (c.misses && (int32_t)(at - c.missMs) >= 0) c.misses = 0;   // seen during or after the scan that missed it
  if (rssi) {
    c.rssi = rssi;
    c.rssiSet = true;
  }
  if (chan) c.chan = chan;
}

// link, addr, pin and manual: BS_BL_SHORT_S. gw and inet: a strike, BS_BL_GW_S doubling per
// strike up to BS_BL_MAX_S. Returns the seconds.
static uint32_t blacklist(BaseSel *b, int i, uint8_t why, uint32_t now) {
  BsCand &c = b->cand[i];
  uint32_t secs = BS_BL_SHORT_S;
  if (why == BW_GW || why == BW_INET) {
    if (c.strikes < STRIKE_CAP) c.strikes++;
    c.strikeMs = stamp(now);
    secs = c.strikes > 8 ? (uint32_t)BS_BL_MAX_S : (uint32_t)BS_BL_GW_S << (c.strikes - 1);
    if (secs > BS_BL_MAX_S) secs = BS_BL_MAX_S;
  }
  c.blWhy = why;
  c.blUntil = stamp(now + secs * 1000UL);
  return secs;
}

static void unblacklist(BsCand &c) {
  c.blUntil = 0;
  c.blWhy = BW_NONE;
}

// May the selector move to cand[i] by itself? Not the target, not blacklisted, not ABSENT, and
// unlisted only with listed-BASEs-only off.
static bool allowed(const BaseSel *b, int i, uint32_t now) {
  const BsCand &c = b->cand[i];
  if (!c.used || !memcmp(c.bssid, b->pin, 6) || ahead(c.blUntil, now)) return false;
  if (i >= CAND_LISTED && cfg.halow.basesOnly) return false;
  return seenOf(b, i, now) != SEEN_ABSENT;
}

// A BASE whose blacklist end matters to no_candidate: one the selector may move to by itself once
// the entry is gone (not the target; unlisted only with listed-BASEs-only off).
static bool blMatters(const BaseSel *b, int i) {
  return memcmp(b->cand[i].bssid, b->pin, 6) && (i < CAND_LISTED || !cfg.halow.basesOnly);
}

// An allowed BASE that one OK scan since its last sighting missed (D5: one miss is no absence).
static bool missedOnce(const BaseSel *b, uint32_t now) {
  for (int i = 0; i < CAND_MAX; i++)
    if (allowed(b, i, now) && seenOf(b, i, now) == SEEN_MISSED1) return true;
  return false;
}

// Listed fresh, listed unknown, listed missed1 (each in config order), then unlisted fresh by
// RSSI; -1 if none. freshOnly: a gw/inet failure pins directly only a BASE seen recently.
static int pick(const BaseSel *b, bool freshOnly, uint32_t now) {
  static const uint8_t kOrder[] = {SEEN_FRESH, SEEN_UNKNOWN, SEEN_MISSED1};
  for (int p = 0; p < (freshOnly ? 1 : 3); p++)
    for (int i = 0; i < CAND_LISTED; i++)
      if (allowed(b, i, now) && seenOf(b, i, now) == kOrder[p]) return i;
  int best = -1;
  for (int i = CAND_LISTED; i < CAND_MAX; i++)
    if (allowed(b, i, now) && seenOf(b, i, now) == SEEN_FRESH && (best < 0 || rssiOf(b->cand[i]) > rssiOf(b->cand[best])))
      best = i;
  return best;
}

// the next listed BASE after the target in config order (wrapping; itself when alone), for
// no_candidate cycling, which ignores blacklist and ABSENT
static int nextListed(const BaseSel *b) {
  int ci = listedIndexOf(b->pin);   // -1 (unlisted target): start at BASE 1
  for (int k = 1; k <= HLR_BASES; k++) {
    int i = (ci + k) % HLR_BASES;
    if (b->cand[i].used) return i;
  }
  return -1;
}

// the failback target: the first listed, not blacklisted BASE ahead of the target in config
// order (any listed BASE while the target is unlisted); -1 if none
static int fbPreferred(const BaseSel *b, uint32_t now) {
  int ci = listedIndexOf(b->pin);
  int end = ci < 0 ? CAND_LISTED : ci;
  for (int i = 0; i < end; i++)
    if (b->cand[i].used && !ahead(b->cand[i].blUntil, now)) return i;
  return -1;
}

// ---------------------------------------------------------------------------
// Driver pin
// ---------------------------------------------------------------------------

// Every selector retarget (moves, cycle pins, re-pins, fault re-pins): crash guard first, then
// the owner wrapper with the physical pin. A refusal changes nothing but retarget_fails.
static bool retarget(BaseSel *b, const uint8_t logical[6], uint32_t &applyMs, uint32_t now) {
  uint8_t phys[6];
  physicalPin(b, logical, phys, now);
  armSet(b, ARM_RETARGET, phys, now);
  uint32_t t0 = millis();
  bool ok = netHalowRetarget(phys);
  applyMs = millis() - t0;   // the synchronous ApplyTarget on Heltec; a queue post on Morse
  if (applyMs > 2000) logf("halow: retarget to %s took %u ms", macStr(phys).c_str(), (unsigned)applyMs);
  if (!ok) {
    armClear(b);
    b->retargetFails++;
    return false;
  }
  b->repinPending = false;
  b->drvBadSince = 0;
  return true;
}

static void setPin(BaseSel *b, const uint8_t m[6], uint32_t now) {
  memcpy(b->pin, m, 6);
  b->pinAtMs = stamp(now);
  memcpy(s_bsRtc.cur, m, 6);   // the boot rotation after a watchdog restart reads it
  rtcSeal();
}

static bool driverPin(uint8_t out[6]) {
  if (halowStaPinned(out)) return true;
  memset(out, 0, 6);
  return false;
}

// A fault was set or ended (or a hold released): re-pin at once when the physical pin changed.
// A refusal is retried every tick.
static void repinStep(BaseSel *b, uint32_t now) {
  if (!b->repinPending) return;
  uint8_t d[6], want[6];
  driverPin(d);
  physicalPin(b, b->pin, want, now);
  if (!memcmp(d, want, 6)) {
    b->repinPending = false;
    return;
  }
  uint32_t applyMs;
  retarget(b, b->pin, applyMs, now);
}

// The driver's pin must equal physicalPin(pin). A difference that lasts BS_DRV_FIX_S (a lost
// queue message, a backend restart with its boot params) is re-applied.
static void drvStep(BaseSel *b, uint32_t now) {
  uint8_t d[6], want[6];
  driverPin(d);
  physicalPin(b, b->pin, want, now);
  if (!memcmp(d, want, 6)) {
    b->drvBadSince = 0;
    return;
  }
  if (!b->drvBadSince) {
    b->drvBadSince = stamp(now);
    return;
  }
  if (now - b->drvBadSince < BS_DRV_FIX_S * 1000UL) return;
  logf("halow: driver pin differs from the BASE pin; re-applying");
  uint32_t applyMs;
  if (retarget(b, b->pin, applyMs, now)) b->repins++;
  b->drvBadSince = stamp(now);   // checked again BS_DRV_FIX_S from now
}

// ---------------------------------------------------------------------------
// States
// ---------------------------------------------------------------------------

static void setState(BaseSel *b, uint8_t st, uint32_t now) {
  b->st = st;
  b->stateAtMs = stamp(now);
  if (st != BSS_PAUSED) b->pausedBy = PB_NONE;
}

// a new BASE, or a new attempt, gets a full fail window
static void resetWindow(BaseSel *b, uint32_t now) {
  b->lastGood = stamp(now);
  b->roundsAtGood = b->rounds;
  b->badMs = 0;
  b->bad = false;
}

static void enterPinnedWait(BaseSel *b, uint32_t secs, uint32_t now) {
  setState(b, BSS_PINNED_WAIT, now);
  b->waitMs = secs * 1000UL;
  b->otherSince = 0;
  b->reapplied = false;
  b->pinFailed = false;
  b->healthySince = 0;
  b->ncCycling = false;
  resetWindow(b, now);
}

static void enterAssocWait(BaseSel *b, bool reset, uint32_t now) {
  setState(b, BSS_ASSOC_WAIT, now);
  b->ncCycling = false;
  if (reset) resetWindow(b, now);
  BsMove &m = b->mv;
  if (m.valid && m.assocMs == UINT32_MAX && !memcmp(m.to, b->pin, 6)) m.assocMs = now - m.atMs;
}

static void enterOnBase(BaseSel *b, uint32_t now) {
  setState(b, BSS_ON_BASE, now);
  b->healthySince = stamp(now);
  b->failRecorded = false;
  b->foScans = 0;
  b->foScanMs = 0;
  b->ncCycling = false;
  b->pendWhy = BW_NONE;
  b->fbGo = false;
  b->fbSeen = 0;
  b->fbPref = -1;
  b->nextFbAt = stamp(now + BS_FB_HOLD_S * 1000UL);
  int i = candFind(b, b->pin);
  if (i >= 0) unblacklist(b->cand[i]);   // a BASE that works is no longer blacklisted
  BsMove &m = b->mv;
  if (m.valid && !memcmp(m.to, b->pin, 6)) {
    if (m.assocMs == UINT32_MAX) m.assocMs = now - m.atMs;
    if (m.tookMs == UINT32_MAX) m.tookMs = now - m.atMs;
  }
}

// ---------------------------------------------------------------------------
// Scans and sightings
// ---------------------------------------------------------------------------

// A selector scan: directed (our SSID), BS_SCAN_DWELL_MS per channel, claimed as HSO_SEL.
// 1 started (or our pending scan now serves this purpose), 0 engine busy (scan_busy),
// -1 refused (scan_fails).
static int startScan(BaseSel *b, uint8_t purpose, uint32_t now) {
  if (b->scanPending) {
    b->scanPurpose = b->lastSelPurpose = purpose;
    return 1;
  }
  if (halowScanBusy()) {
    b->scanBusy++;
    return 0;
  }
  armSet(b, ARM_SCAN, nullptr, now);
  b->lastSelPurpose = purpose;
  b->scanGenBefore = halowScanInfo().gen;
  if (!netHalowSelScan()) {
    armClear(b);
    b->scanFails++;
    return -1;
  }
  b->scans++;
  b->scanPending = true;
  b->scanPurpose = purpose;
  b->scanGen = 0;
  b->scanReqMs = stamp(now);
  return 1;
}

// Stop tracking our scan (HaLow held or stopped). A claim that never started is dropped; a
// running scan ends by itself (the hold, a retarget or the engine's own timeout aborts it).
static void scanAbandon(BaseSel *b) {
  if (!b->scanPending) return;
  if (!b->scanGen) halowScanRelease(HSO_SEL);
  b->scanPending = false;
  if (b->armKind == ARM_SCAN) armClear(b);
}

// Our scan ended: st is the engine's final state, or HSS_FAILED after BS_SCAN_S without an end.
static void scanEnded(BaseSel *b, uint8_t st, uint32_t startMs, uint32_t endMs) {
  b->scanPending = false;
  if (b->armKind == ARM_SCAN) armClear(b);
  if (st == HSS_FAILED) b->scanFails++;
  bool ok = st == HSS_OK;
  if (b->st == BSS_PROBING_ALT && b->probePurpose == b->scanPurpose) {
    b->altEnded = true;
    b->altOk = ok;
    b->altEndMs = stamp(endMs);
    b->roundsAtScanEnd = b->rounds;
    if (b->scanPurpose == BP_FAILOVER && startMs) b->foScanMs += endMs - startMs;
  }
  if (b->st == BSS_NO_CAND && b->scanPurpose == BP_RESCAN) {
    b->ncScanDone = true;
    b->ncScanOk = ok;
  }
}

// Every engine scan that ended (selector or web) feeds the candidates: same-SSID results are
// sightings, and a scan that ended OK is an authoritative miss for each candidate it did not
// report, unless it was seen after the scan began or is the associated BASE.
static void takeScanResults(BaseSel *b, const HalowScanInfo &si, uint32_t now) {
  bool ours = b->scanPending && b->scanGen == si.gen;
  BsScan &l = b->ls;
  l.valid = true;
  l.owner = si.owner;
  l.st = si.st;
  l.n = si.n;
  l.gen = si.gen;
  l.endMs = stamp(si.endMs ? si.endMs : now);
  l.ms = si.startMs ? l.endMs - si.startMs : 0;
  l.purpose = si.owner == HSO_SEL ? (ours ? b->scanPurpose : b->lastSelPurpose) : (uint8_t)BP_NONE;
  if (si.st == HSS_FAILED) return;
  bool seen[CAND_MAX] = {};
  if (si.n) {
    size_t sz = SCAN_COPY_MAX * sizeof(HalowScanEntry);
    HalowScanEntry *e = (HalowScanEntry *)(psramFound() ? heap_caps_malloc(sz, MALLOC_CAP_SPIRAM) : malloc(sz));
    if (!e) return;   // no memory now: this scan's results (and misses) are skipped
    int n = halowScanCopy(e, SCAN_COPY_MAX);
    if (halowScanInfo().gen != si.gen) {   // a newer scan reused the buffer while we copied
      free(e);
      return;
    }
    for (int k = 0; k < n; k++) {
      if (strcmp(e[k].ssid, cfg.halow.ssid)) continue;
      candNote(b, e[k].bssid, e[k].rssi, e[k].chan, l.endMs, now);
      int i = candFind(b, e[k].bssid);
      if (i >= 0) seen[i] = true;
    }
    free(e);
  }
  if (si.st != HSS_OK) return;   // TERMINATED: its results count, its silence does not
  for (int i = 0; i < CAND_MAX; i++) {
    BsCand &c = b->cand[i];
    if (!c.used || seen[i]) continue;
    if (b->assoc && !memcmp(c.bssid, b->cur, 6)) continue;
    if (c.seenMs && (int32_t)(c.seenMs - si.startMs) >= 0) continue;
    if (c.misses < 255) c.misses++;
    c.missMs = stamp(si.startMs);
  }
}

static void takeScans(BaseSel *b, uint32_t now) {
  HalowScanInfo si = halowScanInfo();
  // ours: the first selector-owned generation after our request (Morse starts it in the halow task)
  if (b->scanPending && !b->scanGen && si.owner == HSO_SEL && si.gen != b->scanGenBefore && si.st != HSS_IDLE &&
      si.st != HSS_CLAIMED)
    b->scanGen = si.gen;
  bool ended = si.st == HSS_OK || si.st == HSS_TERMINATED || si.st == HSS_FAILED;
  if (ended && si.gen != b->doneGen) {
    b->doneGen = si.gen;
    takeScanResults(b, si, now);
    if (b->scanPending && b->scanGen == si.gen) scanEnded(b, si.st, si.startMs, si.endMs ? si.endMs : now);
  }
  if (b->scanPending && now - b->scanReqMs >= BS_SCAN_S * 1000UL) {
    if (!b->scanGen) halowScanRelease(HSO_SEL);   // never started (Morse: a request may still be queued)
    scanEnded(b, HSS_FAILED, 0, now);
  }
}

static void takeSightings(BaseSel *b, uint32_t now) {
  HalowSighting s[SIGHT_MAX];
  int n = halowStaTakeSightings(s, SIGHT_MAX);
  for (int i = 0; i < n; i++) candNote(b, s[i].bssid, s[i].rssi, s[i].chan, s[i].atMs, now);
}

// ---------------------------------------------------------------------------
// Decisions
// ---------------------------------------------------------------------------

static void failure(BaseSel *b, uint8_t kind, uint32_t now);
static bool choose(BaseSel *b, uint8_t why, uint8_t blWhy, bool freshOnly, uint32_t now);
static void enterNoCand(BaseSel *b, uint8_t why, uint32_t now);

// Flap limiter: BS_FLAP_N automatic moves (link moves included) within BS_FLAP_WIN_S block the
// next non-link automatic move for BS_FLAP_PAUSE_S.
static bool flapBlocked(const BaseSel *b, uint32_t now) {
  if (ahead(b->flapUntil, now)) return true;
  int n = 0;
  for (int i = 0; i < BS_FLAP_N; i++)
    if (b->flapAt[i] && now - b->flapAt[i] < BS_FLAP_WIN_S * 1000UL) n++;
  return n >= BS_FLAP_N;
}

static void flapPush(BaseSel *b, uint32_t now) {
  b->flapAt[b->flapHead] = stamp(now);
  b->flapHead = (uint8_t)((b->flapHead + 1) % BS_FLAP_N);
}

// Moves wait; failure detection goes on and the pin stays. Link moves still go (pausedStep).
static void enterFlapPause(BaseSel *b, uint8_t why, uint32_t now) {
  if (b->failRecorded) b->lf.action = BA_PAUSED;
  b->pendWhy = why;
  if (!ahead(b->flapUntil, now)) {   // a new pause; the ring starts over after it
    b->flapUntil = stamp(now + BS_FLAP_PAUSE_S * 1000UL);
    memset(b->flapAt, 0, sizeof(b->flapAt));
    b->flapHead = 0;
    b->paused++;
    logf("halow: BASE moves paused for %u s (%u moves in %u min)", (unsigned)BS_FLAP_PAUSE_S, (unsigned)BS_FLAP_N,
         (unsigned)(BS_FLAP_WIN_S / 60));
  }
  if (b->st != BSS_PAUSED) setState(b, BSS_PAUSED, now);
  b->pausedBy = PB_FLAP;
  snprintf(b->why, sizeof(b->why), "BASE moves paused (%u moves in %u min)", (unsigned)BS_FLAP_N,
           (unsigned)(BS_FLAP_WIN_S / 60));
}

// An accepted move. The retarget comes first: a refusal changes nothing but retarget_fails, and
// is decided again on the next tick. blWhy: the blacklist entry for the BASE being left.
static bool moveTo(BaseSel *b, int ci, uint8_t why, uint8_t blWhy, uint32_t now) {
  uint8_t to[6], from[6];
  memcpy(to, b->cand[ci].bssid, 6);
  memcpy(from, b->pin, 6);
  uint32_t applyMs;
  if (!retarget(b, to, applyMs, now)) return false;
  int fi = candFind(b, from);
  if (blWhy != BW_NONE && fi >= 0 && fi != ci) blacklist(b, fi, blWhy, now);
  if (why == BW_MANUAL) unblacklist(b->cand[ci]);   // a manual move deletes the target's entry

  BsMove &m = b->mv;
  m.valid = true;
  memcpy(m.from, from, 6);
  memcpy(m.to, to, 6);
  m.why = why;
  m.atMs = stamp(now);
  m.applyMs = applyMs;
  m.assocMs = m.tookMs = UINT32_MAX;
  m.hasFail = false;
  m.failAtMs = m.detectMs = 0;
  m.scans = 0;
  m.scanMs = 0;
  if (why == BW_PIN) {
    m.hasFail = true;
    m.failAtMs = b->pinFailAtMs;
    m.detectMs = b->pinWaitMs;
    snprintf(m.reason, sizeof(m.reason), "not found within %u s", (unsigned)(b->pinWaitMs / 1000));
  } else if (why >= BW_LINK && why <= BW_INET) {
    if (b->lf.valid) {
      m.hasFail = true;
      m.failAtMs = b->lf.atMs;
      m.detectMs = b->lf.detectMs;
    }
    m.scans = b->foScans;
    m.scanMs = b->foScanMs;
    snprintf(m.reason, sizeof(m.reason), "%s for %u s", kFailText[why], (unsigned)b->lf.badS);
  } else if (why == BW_MANUAL) {
    strlcpy(m.reason, blWhy == BW_MANUAL ? "manual (next)" : "manual", sizeof(m.reason));
  } else {
    strlcpy(m.reason, "failback (seen in 2 scans)", sizeof(m.reason));
  }

  if (b->failRecorded && why >= BW_LINK && why <= BW_INET) b->lf.action = BA_MOVE;
  if (why == BW_MANUAL) {
    b->manualMoves++;
    b->manual = true;
  } else {
    if (why == BW_FAILBACK) b->failbacks++;
    else b->failovers++;
    b->manual = false;   // an automatic move ends a manual pin
    flapPush(b, now);
  }
  switch (why) {
    case BW_MANUAL: snprintf(b->why, sizeof(b->why), "manual (%s)", label(to).c_str()); break;
    case BW_FAILBACK: snprintf(b->why, sizeof(b->why), "failback (%s)", label(to).c_str()); break;
    case BW_PIN: snprintf(b->why, sizeof(b->why), "failover (%s not found)", label(from).c_str()); break;
    default: snprintf(b->why, sizeof(b->why), "failover (%s of %s)", kKindWord[why], label(from).c_str()); break;
  }
  if (why == BW_MANUAL || why == BW_FAILBACK)
    logf("halow: moving to %s (%s)", labelMac(to).c_str(), why == BW_MANUAL ? "manual" : "failback");
  else
    logf("halow: moving to %s (failover: %s)", labelMac(to).c_str(), why == BW_PIN ? "not found" : kKindWord[why]);

  setPin(b, to, now);
  b->failRecorded = false;
  b->foScans = 0;
  b->foScanMs = 0;
  b->pendWhy = BW_NONE;
  enterPinnedWait(b, BS_PIN_S, now);
  return true;
}

// no_candidate while not associated: a retarget like any other (crash guard armed), but not a
// move (no last_move, no flap ring, no counters but cycle_pins).
static bool cyclePin(BaseSel *b, int ci, uint32_t now) {
  uint8_t to[6];
  memcpy(to, b->cand[ci].bssid, 6);
  uint32_t applyMs;
  if (!retarget(b, to, applyMs, now)) return false;
  setPin(b, to, now);
  b->cyclePins++;
  b->cycleAt = stamp(now);
  b->manual = false;
  b->ncCycling = true;
  snprintf(b->why, sizeof(b->why), "no other BASE (trying %s)", label(to).c_str());
  return true;
}

// Pick, honour the flap limiter (never for link moves), move. No candidate: no_candidate.
static bool choose(BaseSel *b, uint8_t why, uint8_t blWhy, bool freshOnly, uint32_t now) {
  int ci = pick(b, freshOnly, now);
  if (ci < 0) {
    enterNoCand(b, why, now);
    return false;
  }
  if (why != BW_LINK && flapBlocked(b, now)) {
    enterFlapPause(b, why, now);
    return false;
  }
  return moveTo(b, ci, why, blWhy, now);
}

// The target was not associated within its wait (or kept associating elsewhere): blacklisted
// (pin), and the move away counts as a failover even after a manual pin. The side effects
// happen once; the move is tried again every tick until one is accepted.
static void pinFailure(BaseSel *b, uint32_t now) {
  if (!b->pinFailed) {
    b->pinFailed = true;
    if (b->armKind == ARM_BOOT || b->armKind == ARM_RETARGET) armClear(b);
    b->pinFailAtMs = stamp(now);
    b->pinWaitMs = now - b->stateAtMs;
    b->pinFails++;
    b->manual = false;
    int i = candFind(b, b->pin);
    uint32_t secs = i >= 0 ? blacklist(b, i, BW_PIN, now) : 0;
    logf("halow: %s not found within %u s; blacklisted for %u s", label(b->pin).c_str(), (unsigned)(b->pinWaitMs / 1000),
         (unsigned)secs);
  }
  choose(b, BW_PIN, BW_NONE, false, now);
}

static void startFailoverScan(BaseSel *b, uint8_t tryN, uint32_t now) {
  if (b->failRecorded) b->lf.action = BA_SCAN;
  b->scanTry = tryN;
  b->probePurpose = BP_FAILOVER;
  if (b->st != BSS_PROBING_ALT) setState(b, BSS_PROBING_ALT, now);
  b->altEnded = false;
  int r = startScan(b, BP_FAILOVER, now);
  if (r > 0) {
    b->foScans++;
    return;
  }
  b->altEnded = true;   // busy or refused: a try that did not complete OK
  b->altOk = false;
  b->altEndMs = stamp(now);
  b->roundsAtScanEnd = b->rounds;
}

// The target failed (link .. inet). Link and address: move at once, the pin wait is the search.
// Gateway and internet: a BASE seen recently gets a direct pin; with none, up to BS_SCAN_TRIES
// scans, each followed by one probe round of the current BASE (which may have recovered).
static void failure(BaseSel *b, uint8_t kind, uint32_t now) {
  if (!b->failRecorded) {
    b->failRecorded = true;
    BsFail &f = b->lf;
    f.valid = true;
    f.kind = kind;
    f.action = BA_NONE;
    memcpy(f.bssid, b->pin, 6);
    f.badS = (uint16_t)umin(b->badMs / 1000, 65535);
    f.atMs = stamp(now);
    f.detectMs = now - b->lastGood;
    b->foScans = 0;
    b->foScanMs = 0;
    b->healthySince = 0;
    logf("halow: %s: %s for %u s", label(b->pin).c_str(), kFailText[kind], (unsigned)f.badS);
  }
  if (kind == BW_LINK || kind == BW_ADDR) {
    // the blacklist kind is the recorded one: a link that goes after a gw/inet failure (e.g. in
    // a flap pause) still costs that BASE its strike
    choose(b, kind, !memcmp(b->lf.bssid, b->pin, 6) ? b->lf.kind : kind, false, now);
    return;
  }
  if (pick(b, true, now) >= 0) {
    choose(b, kind, kind, true, now);
    return;
  }
  if (pick(b, false, now) < 0) {   // every candidate ABSENT, or none at all
    enterNoCand(b, kind, now);
    return;
  }
  startFailoverScan(b, 1, now);
}

// probing_alt, failover: the decision waits for the scan's end (or BS_SCAN_S) and then one probe
// round of the current BASE outside the quiet window, at most one more scan time.
static void failoverScanStep(BaseSel *b, uint32_t now) {
  uint8_t k = b->lf.kind;
  if (!b->onTarget) {   // the link went during the scan: the BASE has failed already
    choose(b, BW_LINK, k, false, now);
    return;
  }
  if (!b->altEnded) return;
  uint32_t grace = probeGraceMs(), since = now - b->altEndMs;
  bool roundSeen = b->rounds != b->roundsAtScanEnd;
  if (since < grace + BS_SCAN_S * 1000UL && (b->quiet || (!roundSeen && since < grace))) return;
  if (b->ok) {
    b->recovered++;
    snprintf(b->why, sizeof(b->why), "recovered (%s answered again)", label(b->pin).c_str());
    enterOnBase(b, now);
    return;
  }
  if (pick(b, true, now) >= 0) {
    choose(b, k, k, true, now);
    return;
  }
  bool remain = pick(b, false, now) >= 0;   // not-ABSENT candidates left
  if (remain && b->scanTry < BS_SCAN_TRIES) {
    startFailoverScan(b, (uint8_t)(b->scanTry + 1), now);
    return;
  }
  if (remain && !b->altOk) {   // the last scan did not complete OK: one lossy scan removes nothing
    choose(b, k, k, false, now);
    return;
  }
  enterNoCand(b, k, now);
}

// probing_alt, failback: seen in this scan (a sighting since the request) counts toward the two
// scans in a row that the failback needs. The current link stays meanwhile.
static void failbackScanStep(BaseSel *b, uint32_t now) {
  if (!b->onTarget || b->bad) {   // back to the normal rules of on_base
    setState(b, BSS_ON_BASE, now);
    b->fbSeen = 0;
    b->nextFbAt = stamp(now + BS_FB_PERIOD_S * 1000UL);
    if (b->bad) failure(b, b->kind, now);
    return;
  }
  if (!b->altEnded) return;
  int p = b->fbPref;
  bool seen = p >= 0 && b->cand[p].seenMs && (int32_t)(b->cand[p].seenMs - b->scanReqMs) >= 0;
  if (seen) {
    if (b->fbSeen < 255) b->fbSeen++;
    b->nextFbAt = stamp(now + BS_FB_CONFIRM_S * 1000UL);
  } else {
    b->fbSeen = 0;
    b->nextFbAt = stamp(now + BS_FB_PERIOD_S * 1000UL);
  }
  if (b->fbSeen >= 2) b->fbGo = true;
  setState(b, BSS_ON_BASE, now);   // healthySince is kept
}

// on_base, with halow.failback on, no manual pin, healthy for BS_FB_HOLD_S
static void failbackStep(BaseSel *b, uint32_t now) {
  if (!cfg.halow.failback || b->manual || now - b->healthySince < BS_FB_HOLD_S * 1000UL) return;
  int p = fbPreferred(b, now);
  if (p != b->fbPref) {
    b->fbPref = (int8_t)p;
    b->fbSeen = 0;
    b->fbGo = false;
  }
  if (p < 0) return;
  if (b->fbGo) {
    if (flapBlocked(b, now)) {
      b->fbGo = false;
      enterFlapPause(b, BW_FAILBACK, now);
      return;
    }
    moveTo(b, p, BW_FAILBACK, BW_NONE, now);   // refused: tried again on the next tick
    return;
  }
  if (!due(b->nextFbAt, now)) return;
  if (startScan(b, BP_FAILBACK, now) <= 0) {   // engine busy or refused: again in BS_FB_CONFIRM_S
    b->nextFbAt = stamp(now + BS_FB_CONFIRM_S * 1000UL);
    return;
  }
  b->probePurpose = BP_FAILBACK;
  b->altEnded = false;
  setState(b, BSS_PROBING_ALT, now);
}

// Nothing to move to. Associated: stay, re-associate at once and every BS_REASSOC_EVERY_S,
// rescan now and then. Not associated: cycle the pin through the listed BASEs. The pin is
// never zero.
static void enterNoCand(BaseSel *b, uint8_t why, uint32_t now) {
  if (b->failRecorded) b->lf.action = BA_NO_CAND;
  if (b->st == BSS_NO_CAND) return;
  setState(b, BSS_NO_CAND, now);
  b->noCand++;
  b->ncWhy = why;
  b->ncStart = stamp(now);
  b->ncRescanIdx = 0;
  b->ncNextScan = stamp(now + BS_RESCAN_1_S * 1000UL);
  b->ncLastScan = 0;
  b->ncEarly = false;   // a blacklist that ended before the episode was seen by the choice that led here
  b->ncNextReassoc = stamp(now);
  b->ncLastReassoc = 0;
  b->ncGraceUntil = 0;
  b->ncCycling = false;
  b->ncScanDone = false;
  b->cycleAt = 0;
  b->cycleN = 0;
  b->dwellS = BS_PIN_S;
  if (b->onTarget) {
    snprintf(b->why, sizeof(b->why), "no other BASE (staying on %s)", label(b->pin).c_str());
    logf("halow: no other BASE available; staying on %s (re-associating)", label(b->pin).c_str());
  } else {
    snprintf(b->why, sizeof(b->why), "no other BASE (cycling the listed BASEs)");
    logf("halow: no other BASE available; cycling the pin through the listed BASEs");
  }
}

// Associated no_candidate, an extra rescan (ncEarly: a blacklist ended, or an OK rescan missed an
// allowed BASE once): no sooner than BS_RESCAN_1_S after the previous rescan (or the episode
// start). 0 = none due.
static uint32_t ncEarlyAt(const BaseSel *b, uint32_t now) {
  if (!b->onTarget || !b->ncEarly) return 0;
  uint32_t at = (b->ncLastScan ? b->ncLastScan : b->ncStart) + BS_RESCAN_1_S * 1000UL;   // no bunching
  return stamp((int32_t)(at - now) > 0 ? at : now);
}

// rescans at +60, +120, +300 s after the episode start, then every 300 s; while associated also
// an extra one (ncEarly) when a blacklist ends or after an OK rescan that missed an allowed BASE
// once, no sooner than BS_RESCAN_1_S after the previous rescan; an extra one leaves the schedule
// as it is (a scheduled one due within BS_RESCAN_1_S moves to BS_RESCAN_1_S after it). None within
// BS_REASSOC_GAP_S of a re-association. A rescan that cannot start counts as one that did not
// complete OK.
static void rescanStep(BaseSel *b, uint32_t now) {
  if (b->scanPending) return;
  uint32_t e = ncEarlyAt(b, now);
  bool early = e && due(e, now);
  if (!early && !due(b->ncNextScan, now)) return;
  if (b->ncLastReassoc && now - b->ncLastReassoc < BS_REASSOC_GAP_S * 1000UL) return;
  b->ncEarly = false;   // this scan starts after the event
  if (due(b->ncNextScan, now)) {
    if (b->ncRescanIdx < 255) b->ncRescanIdx++;
    uint8_t i = b->ncRescanIdx;   // the one starting now: 1 at +60 s, 2 at +120 s, 3 at +300 s, ...
    uint32_t next = i == 1   ? b->ncStart + BS_RESCAN_2_S * 1000UL
                    : i == 2 ? b->ncStart + BS_RESCAN_3_S * 1000UL
                             : now + BS_RESCAN_EVERY_S * 1000UL;
    if ((int32_t)(next - now) < (int32_t)(BS_RESCAN_1_S * 1000UL)) next = now + BS_RESCAN_1_S * 1000UL;   // no bunching
    b->ncNextScan = stamp(next);
  } else if ((int32_t)(b->ncNextScan - now) < (int32_t)(BS_RESCAN_1_S * 1000UL)) {
    b->ncNextScan = stamp(now + BS_RESCAN_1_S * 1000UL);   // no bunching: the scheduled one moves back
  }
  b->ncLastScan = stamp(now);
  if (startScan(b, BP_RESCAN, now) <= 0) {
    b->ncScanDone = true;
    b->ncScanOk = false;
  }
}

static void noCandStep(BaseSel *b, uint32_t now) {
  if (b->onTarget && b->ncCycling) {   // the cycle target answered
    enterAssocWait(b, true, now);
    return;
  }
  if (b->onTarget && b->ok) {
    enterOnBase(b, now);
    return;
  }
  // leaving the BASE that failed: its blacklist entry is written now; a cycle target gets none
  // (also after its link went: the target is still the BASE that failed)
  uint8_t bl = b->failRecorded && !memcmp(b->lf.bssid, b->pin, 6) ? b->lf.kind : (uint8_t)BW_NONE;
  if (pick(b, true, now) >= 0) {   // a fresh sighting of an allowed BASE ends the episode at once
    choose(b, b->ncWhy, bl, true, now);
    return;
  }
  if (b->ncScanDone) {
    b->ncScanDone = false;
    if (!b->ncScanOk && pick(b, false, now) >= 0) {
      choose(b, b->ncWhy, bl, false, now);
      return;
    }
    // an OK rescan that missed an allowed BASE once: one more in BS_RESCAN_1_S, not at the next
    // 300 s slot (a second miss makes it ABSENT, and the schedule applies)
    if (b->onTarget && b->ncScanOk && missedOnce(b, now)) b->ncEarly = true;
  }
  if (b->onTarget) {
    // ncGraceUntil is left to run out: on Morse the queued re-association may drop the link
    // only after this tick, and that drop must still find the grace
    if (!b->scanPending && !halowScanBusy() && due(b->ncNextReassoc, now)) {   // never while a scan runs
      armSet(b, ARM_REASSOC, b->cur, now);
      if (netHalowReassociate("no other BASE", true)) {
        b->reassocs++;
        b->ncLastReassoc = stamp(now);
        b->ncNextReassoc = stamp(now + BS_REASSOC_EVERY_S * 1000UL);
        b->ncGraceUntil = stamp(now + BS_PIN_S * 1000UL);   // the drop it causes is expected
      } else {
        armClear(b);   // tried again on the next tick
      }
      return;
    }
    rescanStep(b, now);
    return;
  }
  if (ahead(b->ncGraceUntil, now)) return;
  b->ncGraceUntil = 0;
  if (!cfg.halow.basesOnly) rescanStep(b, now);
  if (b->scanPending || halowScanBusy()) return;   // a retarget would end the scan (ours or a web one)
  if (b->cycleAt && now - b->cycleAt < b->dwellS * 1000UL) return;
  if (b->cycleN >= listedCount()) {   // a full cycle without an association: dwell longer
    b->cycleN = 0;
    b->cycles++;
    b->dwellS = (uint16_t)umin(b->dwellS * 2u, BS_DWELL_MAX_S);
  }
  // the link to the BASE that failed went: its blacklist entry (and strike) is written before the
  // pin leaves it, or the next pick() would choose that BASE again once it is no longer the target
  if (b->failRecorded && !memcmp(b->lf.bssid, b->pin, 6)) {
    int fi = candFind(b, b->pin);
    if (fi >= 0) blacklist(b, fi, b->lf.kind, now);
    b->failRecorded = false;
  }
  int ni = nextListed(b);
  if (ni >= 0 && cyclePin(b, ni, now)) b->cycleN++;
}

// paused by the flap limiter. A link failure still moves; when the pause ends, a failure that is
// still there is acted on at once.
static void pausedStep(BaseSel *b, uint32_t now) {
  if (b->ok && b->pendWhy >= BW_LINK && b->pendWhy <= BW_INET) b->pendWhy = BW_NONE;   // recovered meanwhile
  // not for a held pin move: the pin wait's link time is no link loss, and would void the pause
  if (b->bad && b->kind == BW_LINK && b->pendWhy != BW_PIN) {
    failure(b, BW_LINK, now);
    return;
  }
  if (ahead(b->flapUntil, now)) return;
  b->flapUntil = 0;
  uint8_t p = b->pendWhy;
  b->pendWhy = BW_NONE;
  if (p == BW_PIN && !b->onTarget) {
    choose(b, BW_PIN, BW_NONE, false, now);
    return;
  }
  if (b->ok) {
    enterOnBase(b, now);
    return;
  }
  if (b->onTarget && p >= BW_ADDR && p <= BW_INET) {
    failure(b, b->kind, now);
    return;
  }
  if (b->onTarget) setState(b, BSS_ASSOC_WAIT, now);   // the fail window goes on
  else enterPinnedWait(b, BS_PIN_S, now);
}

static void pinnedWaitStep(BaseSel *b, uint32_t now) {
  if (b->onTarget) {
    enterAssocWait(b, true, now);
    return;
  }
  if (!b->pinFailed) {
    if (b->assoc) {   // associated to another BSSID: re-apply the pin once, then a pin failure
      if (!b->otherSince) {
        b->otherSince = stamp(now);
      } else if (now - b->otherSince >= BS_OTHER_BSSID_S * 1000UL) {
        if (b->reapplied) {
          pinFailure(b, now);
          return;
        }
        uint32_t applyMs;
        if (retarget(b, b->pin, applyMs, now)) {
          b->reapplied = true;
          b->repins++;
          b->otherSince = stamp(now);
        }
        return;
      }
    } else {
      b->otherSince = 0;
    }
    if (now - b->stateAtMs < b->waitMs) return;
  }
  pinFailure(b, now);
}

static void onBaseStep(BaseSel *b, uint32_t now) {
  if (b->bad) {
    failure(b, b->kind, now);
    return;
  }
  if (!b->ok || !b->healthySince) return;   // within its fail window
  uint32_t h = now - b->healthySince;
  int i = candFind(b, b->pin);
  if (i >= 0 && b->cand[i].strikes && h >= BS_STRIKE_HEAL_S * 1000UL) {
    b->cand[i].strikes = 0;
    b->cand[i].strikeMs = 0;
  }
  if (h >= BS_RTC_GOOD_S * 1000UL && memcmp(s_bsRtc.good, b->pin, 6)) {   // the next boot's pin
    memcpy(s_bsRtc.good, b->pin, 6);
    rtcSeal();
  }
  failbackStep(b, now);
}

static void stateStep(BaseSel *b, uint32_t now) {
  switch (b->st) {
    case BSS_PINNED_WAIT: pinnedWaitStep(b, now); break;
    case BSS_ASSOC_WAIT:
      if (b->ok) enterOnBase(b, now);
      else if (b->bad) failure(b, b->kind, now);
      break;
    case BSS_ON_BASE: onBaseStep(b, now); break;
    case BSS_PROBING_ALT:
      if (b->probePurpose == BP_FAILBACK) failbackScanStep(b, now);
      else failoverScanStep(b, now);
      break;
    case BSS_NO_CAND: noCandStep(b, now); break;
    case BSS_PAUSED: pausedStep(b, now); break;
    default: break;
  }
}

// ---------------------------------------------------------------------------
// Every tick
// ---------------------------------------------------------------------------

static void readInputs(BaseSel *b, uint32_t now) {
  uint8_t c[6];
  b->assoc = halowStaAssocBssid(c);
  if (b->assoc) memcpy(b->cur, c, 6);
  b->onTarget = b->assoc && (s_tripped || !memcmp(c, b->pin, 6));   // crash guard: any BASE is the target
  if (!b->onTarget) {
    b->tgtAssocMs = 0;
  } else if (!b->tgtAssocMs || memcmp(b->tgtBssid, c, 6)) {
    memcpy(b->tgtBssid, c, 6);
    b->tgtAssocMs = stamp(now);
  }
  b->linked = netUplinkLinked(WAN_HALOW);
  b->engOk = ulProbeEngine(WAN_HALOW) == ULP_OK;
  b->quiet = ulProbeHalowQuiet();
  b->sigInet = configInetProbeOn(cfg);
  UlProbeSnap sn{};
  bool hs = ulProbeSnap(WAN_HALOW, sn);
  if (hs) b->rounds = sn.rounds;
  b->noGw = !hs || !sn.gw;   // a static address without a gateway: link and address only, as F2
  b->dataOk = ulProbeHalowDataOk();
  // without a working probe engine health is link and address only (latched while quiet). The
  // reply ages survive associations: a reply must be younger than this association, so the
  // last one from the BASE just left does not pass for the new one.
  uint32_t age = b->sigInet ? sn.inAge : sn.gwAge;
  bool freshOk = !b->engOk || b->noGw ||
                 (ulProbeHalowFresh(b->sigInet) && hs && b->tgtAssocMs && age < now - b->tgtAssocMs);
  b->ok = b->onTarget && b->linked && freshOk;
  b->kind = !b->onTarget ? BW_LINK : !b->linked ? BW_ADDR : b->sigInet ? BW_INET : BW_GW;
}

static void noteAssoc(BaseSel *b, uint32_t now) {
  if (b->assoc && !b->prevAssoc) {
    // back after a long absence: the held stuck time and the old reply ages are stale
    if (b->unassocAtMs && now - b->unassocAtMs >= BS_REASSOC_EVERY_S * 1000UL) b->stuckMs = 0;
  } else if (!b->assoc && b->prevAssoc) {
    b->unassocAtMs = stamp(now);
  }
  b->prevAssoc = b->assoc;
  if (b->assoc) candNote(b, b->cur, 0, 0, now, now);   // associated is seen: the BASE just left stays fresh
}

// Link and address fail on time alone. Gateway and internet fail on bad time outside quiet
// windows (scans), plus 2 probe rounds closed since the last good signal: a stalled tcpip
// thread does not look like a dead BASE. Stuck time (the watchdog's) grows only while
// associated, linked and judged by a working engine without data; it is held, not cleared, in
// between.
static void healthStep(BaseSel *b, uint32_t now, uint32_t dt) {
  bool timeOnly = b->kind == BW_LINK || b->kind == BW_ADDR;
  if (b->ok) {
    b->lastGood = stamp(now);
    b->roundsAtGood = b->rounds;
    b->badMs = 0;
  } else if (timeOnly || !b->quiet) {
    b->badMs = umin(b->badMs + dt, MS_CAP);
  }
  b->bad = !b->ok && b->badMs >= failMs() && (timeOnly || (int32_t)(b->rounds - b->roundsAtGood) >= 2);
  if (b->dataOk) b->stuckMs = 0;
  else if (b->assoc && b->linked && b->engOk && !b->noGw && !b->quiet) b->stuckMs = umin(b->stuckMs + dt, MS_CAP);
}

static void expire(BaseSel *b, uint32_t now) {
  for (int i = 0; i <= FAULT_SLOTS; i++) {
    BsFault &f = b->fault[i];
    if (f.mode == ULF_NONE || ahead(f.until, now)) continue;
    logf("halow: BASE test fault %s on %s ended", nameOf(kFaultName, f.mode),
         i == FAULT_SLOTS ? "all BASEs" : macStr(f.bssid).c_str());
    memset(&f, 0, sizeof(f));
    b->repinPending = true;   // the physical pin may change back
  }
  for (int i = 0; i < CAND_MAX; i++) {
    BsCand &c = b->cand[i];
    if (!c.used) continue;
    if (c.blUntil && !ahead(c.blUntil, now)) {
      unblacklist(c);
      if (b->st == BSS_NO_CAND && blMatters(b, i)) b->ncEarly = true;   // no_candidate rescans soon (rescanStep)
    }
    if (c.strikes && now - c.strikeMs >= BS_STRIKE_FORGET_S * 1000UL) {
      c.strikes = 0;
      c.strikeMs = 0;
    }
    if (i < CAND_LISTED || c.blUntil || !memcmp(c.bssid, b->pin, 6) || (b->assoc && !memcmp(c.bssid, b->cur, 6)))
      continue;
    if (!c.seenMs || now - c.seenMs >= BS_UNLISTED_TTL_S * 1000UL) memset(&c, 0, sizeof(c));   // unlisted, gone
  }
  if (b->flapUntil && b->st != BSS_PAUSED && !ahead(b->flapUntil, now)) b->flapUntil = 0;
}

// Disarm when the armed action's outcome is seen, or after BS_ARM_MAX_S. The boot pin's window
// starts when HaLow runs; it is dropped if HaLow is still not running BS_BOOT_RUN_S after boot.
static void guardTick(BaseSel *b, bool running, uint32_t now) {
  if (s_bsActive && !b->guardCleared && now >= BS_GUARD_CLEAR_S * 1000UL) {   // active this long: not a loop
    b->guardCleared = true;
    if (s_bsRtc.count) {
      s_bsRtc.count = 0;
      rtcSeal();
    }
  }
  if (b->armKind == ARM_NONE || b->armKind == ARM_TEST) return;
  if (b->armKind == ARM_BOOT && !b->armAtMs) {
    if (running) b->armAtMs = stamp(now);
    else if (now >= BS_BOOT_RUN_S * 1000UL) armClear(b);
    return;
  }
  bool at = b->assoc && !memcmp(b->cur, b->armTarget, 6);
  bool done = false;
  switch (b->armKind) {
    case ARM_BOOT: done = at; break;
    case ARM_RETARGET: done = at && halowStaConnGen() != b->armConnGen; break;
    case ARM_REASSOC: done = b->assoc && halowStaConnGen() != b->armConnGen; break;
    case ARM_SCAN: done = !b->scanPending; break;
    default: break;
  }
  if (done || now - b->armAtMs >= BS_ARM_MAX_S * 1000UL) armClear(b);
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

bool baseSelConfigured() { return cfg.halow.mode == HALOW_STA && configHalowBases(cfg) > 0; }
bool baseSelActive() { return s_bsActive; }
bool baseSelBusy() { return s_bsBusy; }

uint32_t baseSelStuckS() {
  BaseSel *b = s_bs;
  return b && s_bsActive ? b->stuckMs / 1000 : 0;
}

// netBegin, after restartRecordTake() and before the HaLow bring-up. The state is allocated
// here, so a unit without the memory for it simply boots unpinned (any BASE).
void baseSelInit() {
  // The RTC record first, configured or not: an armed flag left by an earlier boot must never
  // count a later, unrelated crash.
  esp_reset_reason_t r = esp_reset_reason();
  if (r == ESP_RST_POWERON || !rtcValid()) {
    memset(&s_bsRtc, 0, sizeof(s_bsRtc));
    s_bsRtc.magic = BS_RTC_MAGIC;
  }
  // an assert in the driver, a driver call that never returned (1.10.2), or any restart nobody recorded (1.10.1 names them)
  uint8_t lc = netLastRestartCause();
  bool crashReset = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT ||
                    (r == ESP_RST_SW && (lc == RST_NONE || lc == RST_HALOW_ASSERT || lc == RST_LOOP_STUCK || lc == RST_UNRECORDED));
  bool crash = s_bsRtc.armed != ARM_NONE && crashReset;
  s_bsRtc.count = crash ? (uint8_t)(s_bsRtc.count < 255 ? s_bsRtc.count + 1 : 255) : 0;
  s_bsRtc.armed = ARM_NONE;
  rtcSeal();
  if (!baseSelConfigured()) return;
  if (crash) logf("halow: reset with a BASE selector action armed (%u in a row)", (unsigned)s_bsRtc.count);
  s_tripped = s_bsRtc.count >= 2;

  BaseSel *b = (BaseSel *)(psramFound() ? heap_caps_calloc(1, sizeof(BaseSel), MALLOC_CAP_SPIRAM)
                                        : calloc(1, sizeof(BaseSel)));
  if (!b) {
    logf("halow: no memory for the BASE selector; HaLow starts unpinned (any BASE)");
    return;
  }
  for (int i = 0; i < CAND_LISTED; i++) {   // listed slots keep their config index
    if (isZero(cfg.halow.bases[i])) continue;
    memcpy(b->cand[i].bssid, cfg.halow.bases[i], 6);
    b->cand[i].used = true;
  }
  b->fbPref = -1;
  b->dwellS = BS_PIN_S;
  b->mv.assocMs = b->mv.tookMs = UINT32_MAX;
  s_bs = b;
  if (s_tripped) {
    b->st = BSS_PAUSED;
    b->pausedBy = PB_CRASH_GUARD;
    strlcpy(b->why, kBootWhy[BOOT_UNPINNED], sizeof(b->why));
    logf("halow: BASE selector paused for this boot (crash guard: %u crashes in a row with a BASE action armed)",
         (unsigned)s_bsRtc.count);
    return;
  }

  // The boot pin: after a watchdog restart the first listed BASE other than the one pinned at
  // that restart (a dead first BASE cannot loop the unit); else the last good BASE if still
  // allowed; else the first listed one.
  int first = -1;
  for (int i = 0; i < HLR_BASES && first < 0; i++)
    if (!isZero(cfg.halow.bases[i])) first = i;
  uint8_t cause = netLastRestartCause();
  const uint8_t *g = s_bsRtc.good;
  bool goodOk = !isZero(g) && !(g[0] & 1) && memcmp(g, kBlackhole, 6) && (listedIndexOf(g) >= 0 || !cfg.halow.basesOnly);
  if (cause == RST_HALOW_WD || cause == RST_WAN_WD) {
    int sel = -1;
    for (int i = 0; i < HLR_BASES && sel < 0; i++)
      if (!isZero(cfg.halow.bases[i]) && memcmp(cfg.halow.bases[i], s_bsRtc.cur, 6)) sel = i;
    memcpy(s_bootPin, cfg.halow.bases[sel >= 0 ? sel : first], 6);
    s_bootKind = BOOT_ROTATED;
  } else if (goodOk) {
    memcpy(s_bootPin, g, 6);
    s_bootKind = BOOT_LAST_GOOD;
  } else {
    memcpy(s_bootPin, cfg.halow.bases[first], 6);
    s_bootKind = BOOT_FIRST;
  }
  memcpy(s_bsRtc.cur, s_bootPin, 6);
  s_bsRtc.armed = ARM_BOOT;   // the bring-up with this pin is the first selector action
  rtcSeal();
  s_bootPinned = true;

  b->st = BSS_OFF;   // until HaLow runs
  memcpy(b->pin, s_bootPin, 6);
  b->pinAtMs = stamp(millis());
  if (candFind(b, b->pin) < 0) candAdd(b, b->pin, 0, millis());   // an unlisted last-good BASE
  b->armKind = ARM_BOOT;
  memcpy(b->armTarget, s_bootPin, 6);
  b->armAtMs = 0;   // the window starts when HaLow runs (guardTick)
  snprintf(b->why, sizeof(b->why), "boot (%s)", kBootWhy[s_bootKind]);
  s_bsActive = true;

  char list[200];
  size_t len = 0;
  int n = 0;
  list[0] = 0;
  for (int i = 0; i < HLR_BASES; i++) {
    const uint8_t *m = cfg.halow.bases[i];
    if (isZero(m)) continue;
    const char *nm = cfg.halow.baseNames[i];
    int w = snprintf(list + len, sizeof(list) - len, "%s%d%s%s %02X:%02X:%02X:%02X:%02X:%02X", n ? ", " : "", i + 1,
                     nm[0] ? " " : "", nm, m[0], m[1], m[2], m[3], m[4], m[5]);
    if (w > 0) len = umin(len + (size_t)w, sizeof(list) - 1);
    n++;
  }
  logf("halow: BASE selector on: %d BASE%s (%s), fail %u s, failback %s%s", n, n == 1 ? "" : "s", list,
       (unsigned)(failMs() / 1000), cfg.halow.failback ? "on" : "off", cfg.halow.basesOnly ? ", listed BASEs only" : "");
  logf("halow: boot pin %s (%s)", labelMac(s_bootPin).c_str(), kBootWhy[s_bootKind]);
}

bool baseSelBootPin(uint8_t out[6]) {
  memcpy(out, s_bootPinned ? s_bootPin : kZero, 6);
  return s_bootPinned;
}

// netBegin end, after the bring-up: scans that ended before now are not the selector's.
void baseSelBegin() {
  BaseSel *b = s_bs;
  if (b) b->doneGen = halowScanInfo().gen;
}

void baseSelLoop(uint32_t now) {
  BaseSel *b = s_bs;
  if (!b) return;
  uint32_t dt = b->lastTick ? umin(now - b->lastTick, 2000) : 1000;   // a stalled loop adds at most 2 s
  b->lastTick = stamp(now);
  readInputs(b, now);
  noteAssoc(b, now);
  expire(b, now);
  takeSightings(b, now);
  takeScans(b, now);
  bool running = netHalowRunning();
  guardTick(b, running, now);

  if (s_tripped) {   // crash guard: status only, no driver action this boot
    healthStep(b, now, dt);
    ulProbeSetHalowBaseFault(ULF_NONE);
    s_bsBusy = false;
    return;
  }
  if (!running) {   // Morse bring-up not done (or backend paused): timers wait
    if (b->st != BSS_OFF) {
      scanAbandon(b);
      setState(b, BSS_OFF, now);
      strlcpy(b->why, "HaLow is not running", sizeof(b->why));
    }
    b->drvBadSince = 0;
    ulProbeSetHalowBaseFault(ULF_NONE);
    s_bsBusy = false;
    return;
  }
  if (b->st == BSS_OFF) {   // HaLow runs: the pin wait starts now
    enterPinnedWait(b, b->started ? BS_PIN_S : BS_PIN_BOOT_S, now);
    b->started = true;
  }
  if (halowStaHeld()) {   // an uplink link fault holds the station: no retarget, re-association or scan
    if (b->st != BSS_HELD) {
      scanAbandon(b);
      armClear(b);
      setState(b, BSS_HELD, now);
      strlcpy(b->why, "held by an uplink test fault", sizeof(b->why));
      logf("halow: BASE selector held (uplink test fault on HaLow)");
    }
    b->drvBadSince = 0;
    ulProbeSetHalowBaseFault(ULF_NONE);
    s_bsBusy = false;
    return;
  }
  if (b->st == BSS_HELD) {   // released: the same logical pin, a fresh wait (not a move)
    enterPinnedWait(b, BS_PIN_S, now);
    b->repinPending = true;   // a fault set meanwhile applies now
    b->failRecorded = false;
    strlcpy(b->why, "back from an uplink test fault", sizeof(b->why));
  }

  healthStep(b, now, dt);
  ulProbeSetHalowBaseFault(b->assoc ? swallowOf(b, b->cur, now) : ULF_NONE);
  stateStep(b, now);
  repinStep(b, now);
  drvStep(b, now);
  s_bsBusy = b->st == BSS_PINNED_WAIT || b->st == BSS_ASSOC_WAIT || b->st == BSS_PROBING_ALT;
}

// seconds until the state that refuses a switch or a scan should be over (at least 1)
static uint32_t busyLeftS(const BaseSel *b, uint32_t now) {
  uint32_t s = 1;
  switch (b->st) {
    case BSS_PINNED_WAIT: s = leftOfS(b->waitMs, now - b->stateAtMs); break;
    case BSS_ASSOC_WAIT: s = leftOfS(failMs(), b->badMs); break;
    case BSS_PROBING_ALT:
      if (!b->altEnded) s = leftOfS(BS_SCAN_S * 1000UL, now - b->scanReqMs) + (probeGraceMs() + 999) / 1000;
      else s = leftOfS(probeGraceMs(), now - b->altEndMs);
      break;
    default:
      if (b->scanPending) s = leftOfS(BS_SCAN_S * 1000UL, now - b->scanReqMs);
      break;
  }
  return s ? s : 1;
}

static String switchReply(const BaseSel *b) {
  cJSON *r = cJSON_CreateObject();
  cJSON_AddBoolToObject(r, "ok", true);
  cJSON_AddStringToObject(r, "state", nameOf(kStateName, b->st));
  addMac(r, "pin", b->pin);
  int li = listedIndexOf(b->pin);
  cJSON_AddStringToObject(r, "name", li >= 0 ? cfg.halow.baseNames[li] : "");
  cJSON_AddBoolToObject(r, "manual", b->manual);
  return printAndFree(r);
}

bool baseSelSwitch(const char *to, String &err, int &code, String *okJson) {
  code = 409;
  const char *t = to ? to : "";
  enum { T_IDX, T_MAC, T_NEXT, T_AUTO } kind;
  int idx = -1;
  uint8_t mac[6];
  if (!strcasecmp(t, "auto")) kind = T_AUTO;
  else if (!strcasecmp(t, "next")) kind = T_NEXT;
  else if (t[0] >= '1' && t[0] < '1' + HLR_BASES && !t[1]) {
    kind = T_IDX;
    idx = t[0] - '1';
  } else if (configParseMac(t, mac)) kind = T_MAC;
  else {
    code = 400;
    err = "to must be 1-4, a BSSID, next or auto";
    return false;
  }
  BaseSel *b = s_bs;
  if (!baseSelConfigured()) {
    err = "no BASEs are listed (halow.bases)";
    return false;
  }
  if (s_tripped) {
    err = "the BASE selector is paused for this boot (crash guard)";
    return false;
  }
  if (!b) {
    err = "the BASE selector is not running (no memory)";
    return false;
  }
  if (kind == T_AUTO) {
    if (b->manual) {
      b->manual = false;
      logf("halow: BASE selection automatic again");
    }
    code = 200;
    if (okJson) *okJson = "{\"ok\":true,\"manual\":false}";
    return true;
  }
  uint32_t now = millis();
  if (!netHalowRunning() || b->st == BSS_OFF) {
    err = "HaLow is not running";
    return false;
  }
  if (halowStaHeld() || b->st == BSS_HELD) {
    err = "HaLow is held by an uplink test fault";
    return false;
  }
  if (b->st == BSS_PINNED_WAIT || b->st == BSS_ASSOC_WAIT) {
    err = String("a BASE move is in progress, try again in ") + busyLeftS(b, now) + " s";
    return false;
  }
  if (b->st == BSS_PROBING_ALT) {
    err = String("busy: scanning for BASEs, try again in ") + busyLeftS(b, now) + " s";
    return false;
  }
  int ci = -1;
  if (kind == T_IDX) {
    if (!b->cand[idx].used) {
      err = String("BASE ") + (idx + 1) + " is empty";
      return false;
    }
    ci = idx;
  } else if (kind == T_MAC) {
    ci = candFind(b, mac);
    if (ci < 0 || ci >= CAND_LISTED) {
      if (cfg.halow.basesOnly) {
        err = macStr(mac) + " is not a listed BASE (listed BASEs only is on)";
        return false;
      }
      if (ci < 0 || seenOf(b, ci, now) != SEEN_FRESH) {
        err = macStr(mac) + " has not been seen recently; scan first";
        return false;
      }
    }
  } else {   // next: the BASE left is blacklisted (manual) once the move is accepted
    ci = pick(b, false, now);
    if (ci < 0) {
      err = "no other BASE is available";
      return false;
    }
  }
  if (kind != T_NEXT && !memcmp(b->cand[ci].bssid, b->pin, 6) && b->st == BSS_ON_BASE) {
    code = 200;
    if (okJson) *okJson = "{\"ok\":true,\"state\":\"on_base\",\"note\":\"already on this BASE\"}";
    return true;
  }
  if (!moveTo(b, ci, BW_MANUAL, kind == T_NEXT ? BW_MANUAL : BW_NONE, now)) {
    err = "the HaLow driver did not accept the request, try again";
    return false;
  }
  code = 200;
  if (okJson) *okJson = switchReply(b);
  return true;
}

bool baseSelFault(const char *target, const char *mode, uint32_t secs, String &err, String *okJson) {
  BaseSel *b = s_bs;
  if (!baseSelConfigured()) {
    err = "no BASEs are listed (halow.bases)";
    return false;
  }
  if (s_tripped) {
    err = "the BASE selector is paused for this boot (crash guard)";
    return false;
  }
  if (!b) {
    err = "the BASE selector is not running (no memory)";
    return false;
  }
  const char *t = target ? target : "";
  bool all = false;
  int idx = -1;
  uint8_t mac[6];
  if (!strcasecmp(t, "all")) {
    all = true;
    memset(mac, 0, 6);
  } else if (!strcasecmp(t, "current")) {
    if (!halowStaAssocBssid(mac)) memcpy(mac, b->pin, 6);   // the associated BSSID, else the target
  } else if (t[0] >= '1' && t[0] < '1' + HLR_BASES && !t[1]) {
    idx = t[0] - '1';
  } else if (!configParseMac(t, mac)) {
    err = "target must be current, 1-4, a BSSID or all";
    return false;
  }
  int f = 0;
  while (f <= ULF_INET && strcasecmp(mode ? mode : "", kFaultName[f])) f++;
  if (f > ULF_INET) {
    err = "mode must be none, link, gw or inet";
    return false;
  }
  if (f != ULF_NONE && (secs < 1 || secs > BS_FAULT_MAX_S)) {
    err = "secs must be 1-3600";
    return false;
  }
  if (idx >= 0) {
    if (!b->cand[idx].used) {
      err = String("BASE ") + (idx + 1) + " is empty";
      return false;
    }
    memcpy(mac, b->cand[idx].bssid, 6);
  }
  int slot = all ? FAULT_SLOTS : -1;
  for (int i = 0; i < FAULT_SLOTS && slot < 0; i++)
    if (b->fault[i].mode != ULF_NONE && !memcmp(b->fault[i].bssid, mac, 6)) slot = i;
  for (int i = 0; i < FAULT_SLOTS && slot < 0 && f != ULF_NONE; i++)
    if (b->fault[i].mode == ULF_NONE) slot = i;
  if (slot < 0 && f != ULF_NONE) {
    err = "at most 4 BASE faults at once; clear one first";
    return false;
  }
  uint32_t now = millis();
  String who = all ? String("all BASEs") : labelMac(mac);
  if (slot >= 0) {
    BsFault &x = b->fault[slot];
    uint8_t was = x.mode;
    if (f == ULF_NONE) {
      memset(&x, 0, sizeof(x));
      if (was != ULF_NONE) logf("halow: BASE test fault %s on %s cleared", nameOf(kFaultName, was), who.c_str());
    } else {
      memcpy(x.bssid, mac, 6);
      x.mode = (uint8_t)f;
      x.setMs = stamp(now);
      x.until = stamp(now + secs * 1000UL);
      logf("halow: BASE test fault %s on %s for %u s", kFaultName[f], who.c_str(), (unsigned)secs);
    }
  }
  b->repinPending = true;   // a link fault (or its end) on the target changes the physical pin now
  if (s_bsActive && netHalowRunning() && !halowStaHeld() && b->st != BSS_OFF && b->st != BSS_HELD) repinStep(b, now);
  if (okJson) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "bssid", all ? "all" : macStr(mac).c_str());
    cJSON_AddStringToObject(r, "mode", kFaultName[f]);
    cJSON_AddNumberToObject(r, "secs", f != ULF_NONE ? secs : 0);
    *okJson = printAndFree(r);
  }
  return true;
}

bool baseSelScanNow(String &err) {
  BaseSel *b = s_bs;
  if (!baseSelConfigured()) {
    err = "no BASEs are listed (halow.bases)";
    return false;
  }
  if (s_tripped || !b) {
    err = s_tripped ? "busy: the BASE selector is paused for this boot (crash guard)"
                    : "busy: the BASE selector is not running (no memory)";
    return false;
  }
  uint32_t now = millis();
  if (!netHalowRunning() || b->st == BSS_OFF) {
    err = "busy: HaLow is not running";
    return false;
  }
  if (halowStaHeld() || b->st == BSS_HELD) {
    err = "busy: HaLow is held by an uplink test fault";
    return false;
  }
  if (b->scanPending || b->st == BSS_PROBING_ALT) {
    err = String("busy: scanning for BASEs, try again in ") + busyLeftS(b, now) + " s";
    return false;
  }
  if (b->st == BSS_PINNED_WAIT || b->st == BSS_ASSOC_WAIT) {
    err = String("busy: a BASE move is in progress, try again in ") + busyLeftS(b, now) + " s";
    return false;
  }
  if (b->ncLastReassoc && now - b->ncLastReassoc < BS_REASSOC_GAP_S * 1000UL) {
    err = String("busy: re-associating, try again in ") + leftOfS(BS_REASSOC_GAP_S * 1000UL, now - b->ncLastReassoc) +
          " s";
    return false;
  }
  int r = startScan(b, BP_INFO, now);
  if (r == 0) {
    err = "busy: a HaLow scan is already running, try again";
    return false;
  }
  if (r < 0) {
    err = "busy: the HaLow driver did not accept the scan, try again";
    return false;
  }
  return true;
}

void baseSelClear(bool all) {
  BaseSel *b = s_bs;
  if (!b) return;
  uint32_t now = millis();
  for (int i = 0; i < CAND_MAX; i++) {
    BsCand &c = b->cand[i];
    unblacklist(c);
    c.strikes = 0;
    c.strikeMs = 0;
  }
  if (b->st == BSS_NO_CAND) b->ncEarly = true;   // a cleared blacklist: no_candidate rescans soon
  if (!all) {
    logf("halow: BASE blacklist cleared");
    return;
  }
  bool hadFault = false;
  for (int i = 0; i <= FAULT_SLOTS; i++)
    if (b->fault[i].mode != ULF_NONE) hadFault = true;
  memset(b->fault, 0, sizeof(b->fault));
  b->flapUntil = 0;   // a flap pause ends on the next tick
  memset(b->flapAt, 0, sizeof(b->flapAt));
  b->flapHead = 0;
  for (int i = 0; i < CAND_MAX; i++) {   // every candidate back to unknown, but the associated one
    BsCand &c = b->cand[i];
    if (!c.used || (b->assoc && !memcmp(c.bssid, b->cur, 6))) continue;
    if (i >= CAND_LISTED && memcmp(c.bssid, b->pin, 6)) {
      memset(&c, 0, sizeof(c));
      continue;
    }
    c.seenMs = 0;
    c.misses = 0;
    c.missMs = 0;
  }
  memset(s_bsRtc.good, 0, 6);
  s_bsRtc.count = 0;
  rtcSeal();
  if (hadFault) {
    b->repinPending = true;
    if (s_bsActive && netHalowRunning() && !halowStaHeld() && b->st != BSS_OFF && b->st != BSS_HELD) repinStep(b, now);
  }
  logf("halow: BASE selector memory cleared (blacklist, faults, flap pause, sightings, last good, crash count)");
}

static void addGuard(cJSON *o) {
  cJSON *g = cJSON_AddObjectToObject(o, "crash_guard");
  cJSON_AddNumberToObject(g, "count", s_bsRtc.count);
  cJSON_AddBoolToObject(g, "tripped", s_tripped);
}

static void addK(cJSON *o) {
  cJSON *k = cJSON_AddObjectToObject(o, "k");
  cJSON_AddNumberToObject(k, "pin_s", BS_PIN_S);
  cJSON_AddNumberToObject(k, "pin_boot_s", BS_PIN_BOOT_S);
  cJSON_AddNumberToObject(k, "bl_short_s", BS_BL_SHORT_S);
  cJSON_AddNumberToObject(k, "bl_gw_s", BS_BL_GW_S);
  cJSON_AddNumberToObject(k, "bl_max_s", BS_BL_MAX_S);
  cJSON_AddNumberToObject(k, "fresh_s", BS_FRESH_S);
  cJSON_AddNumberToObject(k, "scan_s", BS_SCAN_S);
  cJSON_AddNumberToObject(k, "scan_tries", BS_SCAN_TRIES);
  cJSON_AddNumberToObject(k, "scan_dwell_ms", BS_SCAN_DWELL_MS);
  cJSON_AddNumberToObject(k, "fb_hold_s", BS_FB_HOLD_S);
  cJSON_AddNumberToObject(k, "fb_confirm_s", BS_FB_CONFIRM_S);
  cJSON_AddNumberToObject(k, "fb_period_s", BS_FB_PERIOD_S);
  cJSON_AddNumberToObject(k, "reassoc_every_s", BS_REASSOC_EVERY_S);
  cJSON_AddNumberToObject(k, "flap_n", BS_FLAP_N);
  cJSON_AddNumberToObject(k, "flap_win_s", BS_FLAP_WIN_S);
  cJSON_AddNumberToObject(k, "flap_pause_s", BS_FLAP_PAUSE_S);
  cJSON_AddNumberToObject(k, "stuck_reboot_s", BS_STUCK_REBOOT_S);
  cJSON_AddNumberToObject(k, "arm_max_s", BS_ARM_MAX_S);
  // the remaining tunables, after the documented keys
  cJSON_AddNumberToObject(k, "strike_heal_s", BS_STRIKE_HEAL_S);
  cJSON_AddNumberToObject(k, "reassoc_gap_s", BS_REASSOC_GAP_S);
  cJSON_AddNumberToObject(k, "dwell_max_s", BS_DWELL_MAX_S);
  cJSON_AddNumberToObject(k, "rtc_good_s", BS_RTC_GOOD_S);
  cJSON_AddNumberToObject(k, "guard_clear_s", BS_GUARD_CLEAR_S);
  cJSON_AddNumberToObject(k, "drv_fix_s", BS_DRV_FIX_S);
}

// next_try_s: when the selector acts next by itself (no_candidate, flap pause); false = null
static bool nextTryS(const BaseSel *b, uint32_t now, uint32_t &out) {
  if (b->st == BSS_PAUSED && b->pausedBy == PB_FLAP) {
    out = leftS(b->flapUntil, now);
    return true;
  }
  if (b->st != BSS_NO_CAND) return false;
  uint32_t t = UINT32_MAX;
  if ((b->onTarget || !cfg.halow.basesOnly) && !b->scanPending) t = umin(t, leftS(b->ncNextScan, now));
  uint32_t e = ncEarlyAt(b, now);   // an extra rescan (a blacklist end, a miss), BS_REASSOC_GAP_S aside
  if (e && !b->scanPending) t = umin(t, leftS(e, now));
  if (b->onTarget) {
    if (!b->scanPending) t = umin(t, leftS(b->ncNextReassoc, now));
  } else if (ahead(b->ncGraceUntil, now)) {
    t = umin(t, leftS(b->ncGraceUntil, now));
  } else {
    t = umin(t, b->cycleAt ? leftOfS(b->dwellS * 1000UL, now - b->cycleAt) : 0);
  }
  if (t == UINT32_MAX) return false;
  out = t;
  return true;
}

void baseSelStatusJson(cJSON *halow) {
  if (!halow || !baseSelConfigured()) return;
  cJSON *o = cJSON_AddObjectToObject(halow, "base");
  if (!o) return;
  BaseSel *b = s_bs;
  uint32_t now = millis();
  if (!b) {
    cJSON_AddStringToObject(o, "state", "off");
    cJSON_AddNullToObject(o, "paused_by");
    cJSON_AddStringToObject(o, "why", "no memory for the BASE selector");
    cJSON_AddStringToObject(o, "boot", kBootName[BOOT_UNPINNED]);
    cJSON_AddStringToObject(o, "error", "no memory for the BASE selector");
    addGuard(o);
    addK(o);
    return;
  }
  uint8_t cur[6];
  bool assoc = halowStaAssocBssid(cur);
  if (!assoc) memset(cur, 0, 6);

  cJSON_AddStringToObject(o, "state", nameOf(kStateName, b->st));
  if (b->st == BSS_PAUSED) cJSON_AddStringToObject(o, "paused_by", b->pausedBy == PB_CRASH_GUARD ? "crash_guard" : "flap");
  else cJSON_AddNullToObject(o, "paused_by");
  cJSON_AddStringToObject(o, "why", b->why);
  cJSON_AddStringToObject(o, "boot", nameOf(kBootName, s_bootKind));
  addMac(o, "pin", b->pin);
  addAtS(o, "pin_at_s", b->pinAtMs);
  uint8_t drv[6];
  driverPin(drv);   // all-zero = any AP
  addMac(o, "drv_pin", drv);
  addAtS(o, "drv_pin_at_s", halowStaPinnedAtMs());
  addMac(o, "bssid", cur);
  // name / idx / chan / rssi: of the associated BASE, else of the target
  const uint8_t *shown = assoc ? cur : b->pin;
  int li = listedIndexOf(shown), ci = candFind(b, shown);
  cJSON_AddStringToObject(o, "name", li >= 0 ? cfg.halow.baseNames[li] : "");
  addNum(o, "idx", li >= 0, li + 1);
  addNum(o, "chan", ci >= 0 && b->cand[ci].chan, ci >= 0 ? b->cand[ci].chan : 0);
  // live RSSI from netmgr's halow object (no driver call here), else the last sighting's
  cJSON *lr = assoc ? cJSON_GetObjectItemCaseSensitive(halow, "rssi") : nullptr;
  if (cJSON_IsNumber(lr)) cJSON_AddNumberToObject(o, "rssi", lr->valuedouble);
  else addNum(o, "rssi", ci >= 0 && b->cand[ci].rssiSet, ci >= 0 ? b->cand[ci].rssi : 0);
  const char *health = !b->assoc ? "down" : b->ok ? "ok" : (b->bad || b->st == BSS_NO_CAND) ? "bad" : "checking";
  cJSON_AddStringToObject(o, "health", health);
  cJSON_AddStringToObject(o, "signal", b->sigInet ? "inet" : "gw");
  cJSON_AddNumberToObject(o, "bad_s", b->badMs / 1000);
  cJSON_AddNumberToObject(o, "fail_s", failMs() / 1000);
  cJSON_AddBoolToObject(o, "bases_only", cfg.halow.basesOnly);
  cJSON_AddBoolToObject(o, "bases_only_suspended", s_tripped && cfg.halow.basesOnly);
  cJSON_AddBoolToObject(o, "failback", cfg.halow.failback);
  cJSON_AddBoolToObject(o, "manual", b->manual);
  cJSON_AddBoolToObject(o, "default_creds", configHalowDefaultCreds(cfg) && !cfg.halow.basesOnly);
  cJSON_AddNumberToObject(o, "stuck_s", s_bsActive ? b->stuckMs / 1000 : 0);
  if (b->st == BSS_PINNED_WAIT) cJSON_AddNumberToObject(o, "pin_left_s", leftOfS(b->waitMs, now - b->stateAtMs));
  else if (b->st == BSS_NO_CAND && b->ncCycling && b->cycleAt)
    cJSON_AddNumberToObject(o, "pin_left_s", leftOfS(b->dwellS * 1000UL, now - b->cycleAt));
  else cJSON_AddNullToObject(o, "pin_left_s");
  uint32_t nt = 0;
  bool hasNt = nextTryS(b, now, nt);
  addNum(o, "next_try_s", hasNt, nt);
  bool fb = b->st == BSS_ON_BASE && cfg.halow.failback && !b->manual && fbPreferred(b, now) >= 0;
  addNum(o, "failback_in_s", fb, b->fbGo ? 0 : leftS(b->nextFbAt, now));
  addAtS(o, "unassoc_at_s", b->unassocAtMs);
  addGuard(o);

  cJSON *p = cJSON_AddObjectToObject(o, "probe");
  UlProbeSnap sn{};
  bool hs = ulProbeSnap(WAN_HALOW, sn);
  cJSON_AddStringToObject(p, "engine", nameOf(kEngineName, ulProbeEngine(WAN_HALOW)));
  cJSON_AddStringToObject(p, "signal", b->sigInet ? "inet" : "gw");
  cJSON_AddNumberToObject(p, "gw_ok", hs ? sn.gwOk : -1);
  cJSON_AddNumberToObject(p, "inet_ok", hs ? sn.inOk : -1);
  addNum(p, "gw_rtt_ms", hs && sn.gwAge != UINT32_MAX, hs ? sn.gwRtt : 0);
  addNum(p, "inet_rtt_ms", hs && sn.inAge != UINT32_MAX, hs ? sn.inRtt : 0);
  addNum(p, "gw_age_ms", hs && sn.gwAge != UINT32_MAX, hs ? sn.gwAge : 0);
  addNum(p, "inet_age_ms", hs && sn.inAge != UINT32_MAX, hs ? sn.inAge : 0);
  cJSON_AddNumberToObject(p, "rounds", hs ? sn.rounds : 0);
  cJSON_AddNumberToObject(p, "paused_rounds", hs ? sn.paused : 0);
  cJSON_AddNumberToObject(p, "sent", hs ? sn.sent : 0);
  cJSON_AddNumberToObject(p, "ok", hs ? sn.ok : 0);
  cJSON_AddBoolToObject(p, "quiet", ulProbeHalowQuiet());

  cJSON_AddNumberToObject(o, "moves", b->failovers + b->failbacks + b->manualMoves);
  cJSON_AddNumberToObject(o, "failovers", b->failovers);
  cJSON_AddNumberToObject(o, "failbacks", b->failbacks);
  cJSON_AddNumberToObject(o, "manual_moves", b->manualMoves);
  cJSON_AddNumberToObject(o, "pin_fails", b->pinFails);
  cJSON_AddNumberToObject(o, "retarget_fails", b->retargetFails);
  cJSON_AddNumberToObject(o, "repins", b->repins);
  cJSON_AddNumberToObject(o, "reassocs", b->reassocs);
  cJSON_AddNumberToObject(o, "no_cand", b->noCand);
  cJSON_AddNumberToObject(o, "cycles", b->cycles);
  cJSON_AddNumberToObject(o, "cycle_pins", b->cyclePins);
  cJSON_AddNumberToObject(o, "scans", b->scans);
  cJSON_AddNumberToObject(o, "scan_fails", b->scanFails);
  cJSON_AddNumberToObject(o, "scan_busy", b->scanBusy);
  cJSON_AddNumberToObject(o, "recovered", b->recovered);
  cJSON_AddNumberToObject(o, "paused", b->paused);
  cJSON_AddNumberToObject(o, "queue_drops", netHalowQueueDrops());

  // last_scan / last_fail / last_move are always objects (every key present), with null
  // values until there is one, so the UI and the key fixture read the same paths on any unit
  {
    const BsScan &l = b->ls;
    cJSON *s = cJSON_AddObjectToObject(o, "last_scan");
    addStr(s, "purpose", l.valid, l.owner == HSO_WEB ? "web" : nameOf(kPurposeName, l.purpose));
    addStr(s, "owner", l.valid, nameOf(kOwnerName, l.owner));
    addStr(s, "state", l.valid, nameOf(kScanStateName, l.st));
    addNum(s, "ms", l.valid, l.ms);
    addNum(s, "n", l.valid, l.n);
    addNum(s, "at_s", l.valid, l.endMs / 1000);
    addNum(s, "gen", l.valid, l.gen);
  }
  {
    const BsFail &l = b->lf;
    cJSON *f = cJSON_AddObjectToObject(o, "last_fail");
    addStr(f, "kind", l.valid, nameOf(kWhyName, l.kind));
    addNum(f, "at_s", l.valid, l.atMs / 1000);
    addNum(f, "detect_ms", l.valid, l.detectMs);
    addStr(f, "action", l.valid && l.action != BA_NONE, nameOf(kActionName, l.action));
  }
  {
    const BsMove &m = b->mv;
    cJSON *v = cJSON_AddObjectToObject(o, "last_move");
    addMacOr(v, "from", m.valid, m.from);
    addMacOr(v, "to", m.valid, m.to);
    addStr(v, "why", m.valid, nameOf(kWhyName, m.why));
    addStr(v, "reason", m.valid, m.reason);
    addNum(v, "at_s", m.valid, m.atMs / 1000);
    addNum(v, "fail_at_s", m.valid && m.hasFail, m.failAtMs / 1000);
    addNum(v, "detect_ms", m.valid && m.hasFail, m.detectMs);
    addNum(v, "scans", m.valid, m.scans);
    addNum(v, "scan_ms", m.valid, m.scanMs);
    addNum(v, "apply_ms", m.valid, m.applyMs);
    addNum(v, "assoc_ms", m.valid && m.assocMs != UINT32_MAX, m.assocMs);
    addNum(v, "took_ms", m.valid && m.tookMs != UINT32_MAX, m.tookMs);
  }

  cJSON *cl = cJSON_AddArrayToObject(o, "cands");
  for (int i = 0; i < CAND_MAX; i++) {
    const BsCand &c = b->cand[i];
    if (!c.used) continue;
    cJSON *x = cJSON_CreateObject();
    bool listed = i < CAND_LISTED, bl = ahead(c.blUntil, now);
    addNum(x, "idx", listed, i + 1);
    addMac(x, "bssid", c.bssid);
    cJSON_AddStringToObject(x, "name", listed ? cfg.halow.baseNames[i] : "");
    cJSON_AddBoolToObject(x, "listed", listed);
    // the target; on a crash-guard boot (no target) the associated BASE
    cJSON_AddBoolToObject(x, "current", s_tripped ? assoc && !memcmp(c.bssid, cur, 6) : !memcmp(c.bssid, b->pin, 6));
    cJSON_AddStringToObject(x, "seen", nameOf(kSeenName, seenOf(b, i, now)));
    addNum(x, "seen_s", c.seenMs != 0, (now - c.seenMs) / 1000);
    cJSON_AddNumberToObject(x, "misses", c.misses);
    addNum(x, "rssi", c.rssiSet, c.rssi);
    addNum(x, "chan", c.chan != 0, c.chan);
    cJSON_AddNumberToObject(x, "bl_s", bl ? leftS(c.blUntil, now) : 0);
    if (bl) cJSON_AddStringToObject(x, "bl_why", nameOf(kWhyName, c.blWhy));
    else cJSON_AddNullToObject(x, "bl_why");
    cJSON_AddNumberToObject(x, "strikes", c.strikes);
    cJSON_AddItemToArray(cl, x);
  }
  cJSON *fl = cJSON_AddArrayToObject(o, "faults");
  for (int i = 0; i <= FAULT_SLOTS; i++) {
    const BsFault &f = b->fault[i];
    if (!faultOn(f, now)) continue;
    cJSON *x = cJSON_CreateObject();
    if (i == FAULT_SLOTS) cJSON_AddStringToObject(x, "bssid", "all");
    else addMac(x, "bssid", f.bssid);
    cJSON_AddStringToObject(x, "mode", nameOf(kFaultName, f.mode));
    cJSON_AddNumberToObject(x, "left_s", leftS(f.until, now));
    cJSON_AddNumberToObject(x, "set_s", f.setMs / 1000);
    cJSON_AddItemToArray(fl, x);
  }
  addK(o);
}

bool baseSelTestCrash(bool sw, String &err) {
  BaseSel *b = s_bs;
  if (!s_bsActive || !b) {
    err = "the BASE selector is not active";
    return false;
  }
  armSet(b, ARM_TEST, b->pin, millis());   // sealed in RTC memory before the reset
  Stream &con = consoleStream();
  con.println(sw ? "OK restarting (no restart record) with the BASE selector armed"
                 : "OK crashing (abort) with the BASE selector armed");
  con.flush();
  delay(200);
  if (sw) esp_restart();   // reset reason SW without netmgr's record: counted like an MMOSAL assert
  abort();                 // reset reason PANIC
  return true;             // not reached
}

String baseSelCommand(const char *args) {
  if (!baseSelConfigured()) return "ERR no BASEs are listed (halow.bases)";
  char buf[96];
  strlcpy(buf, args ? args : "", sizeof(buf));
  char *save = nullptr, *a[5];
  for (int i = 0; i < 5; i++) a[i] = strtok_r(i ? nullptr : buf, " ", &save);
  String err, ok;
  if (!a[0]) {   // one JSON line, {"base":{...}}
    cJSON *root = cJSON_CreateObject();
    baseSelStatusJson(root);
    return printAndFree(root);
  }
  if (!strcmp(a[0], "switch") && a[1] && !a[2]) {
    int code;
    if (!baseSelSwitch(a[1], err, code, &ok)) return "ERR " + err;
    return "OK " + ok;
  }
  if (!strcmp(a[0], "fault") && a[1] && a[2] && !a[4]) {
    uint32_t secs = BS_FAULT_DEFAULT_S;
    if (a[3]) {
      char *end;
      unsigned long v = strtoul(a[3], &end, 10);
      secs = *end ? 0 : v > BS_FAULT_MAX_S ? BS_FAULT_MAX_S + 1 : (uint32_t)v;
    }
    if (!baseSelFault(a[1], a[2], secs, err, &ok)) return "ERR " + err;
    return "OK " + ok;
  }
  if (!strcmp(a[0], "clear") && (!a[1] || (!strcmp(a[1], "all") && !a[2]))) {
    baseSelClear(a[1] != nullptr);
    return String("OK {\"cleared\":\"") + (a[1] ? "all" : "blacklist") + "\"}";
  }
  if (!strcmp(a[0], "scan") && !a[1]) {
    if (!baseSelScanNow(err)) return "ERR " + err;
    return "OK {\"started\":true}";
  }
  return "ERR usage: halow base [switch <1-4|BSSID|next|auto> | fault <current|1-4|BSSID|all> <none|link|gw|inet> [secs] "
         "| clear [all] | scan]";
}
