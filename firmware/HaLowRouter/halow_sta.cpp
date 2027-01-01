// Raw HaLow station control. See halow_sta.h.
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers.
#include "halow_if.h"
#include "halow_sta.h"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_heap_caps.h>
#include "mmwlan.h"
#include "mmipal.h"
#include "mmhal_wlan.h"
#include "logbuf.h"
#include "memguard.h"
#include "loopwd.h"

#ifndef HLR_STA_QUIESCE_MS
#define HLR_STA_QUIESCE_MS 200   // queued HaLow TX data drains before a station restart (Heltec)
#endif

#ifndef HLR_STA_RESTART_MAX_S
#define HLR_STA_RESTART_MAX_S 20   // a station restart that takes longer never ends (Heltec)
#endif

// Around the driver calls that wait for the radio chip (mmwlan_sta_disable waits without limit): with a chip that no longer
// answers they never return (bench, 2026-12-30: an RC32 station under load), the network stack stands still with them, and
// only a restart helps. Heltec only: the loop task makes these calls there; on Morse builds the halow task does.
struct ChipCall {
#if !HLR_HALOW_MORSE
  static int depth;
  ChipCall() { if (!depth++) loopWdLimit(HLR_STA_RESTART_MAX_S); }
  ~ChipCall() { if (!--depth) loopWdLimit(0); }
#else
  ChipCall() {}   // not empty by default: no "unused variable"
#endif
};
#if !HLR_HALOW_MORSE
int ChipCall::depth = 0;   // loop task only
#endif

static const uint32_t RETRY_MS = 10000;

// owner only
static struct mmwlan_sta_args s_args;   // kept for re-association (holds the passphrase, as HaLow.begin()'s did)
static bool s_running = false;
static volatile bool s_held = false;    // halowStaHold: off on purpose until released (read by any task)
static uint32_t s_retryAt = 0;          // millis() of the next enable attempt, 0 = none
static const struct mmwlan_s1g_channel_list *s_chanList = nullptr;
static uint32_t s_seenGen = 0;          // association-change detection
static uint8_t s_last[6];
static bool s_haveLast = false;
// our SSID, written by halowStaStart before the station is enabled; then read by the driver
// thread (sightings filter, directed scan results) and by the owner (directed scans)
static uint8_t s_ssid[MMWLAN_SSID_MAXLEN];
static uint8_t s_ssidLen = 0;

// written by the driver thread
static HalowStaSink s_sink = nullptr;
static volatile enum mmwlan_sta_state s_state = MMWLAN_STA_DISABLED;
static volatile uint32_t s_connGen = 0;

// s_target, s_change, the published BSSIDs, the sightings and the scan engine state
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_target[6];
static HalowStaChange s_change;
static bool s_changePending = false;
static uint8_t s_assoc[6];              // the BSSID halowStaService read after CONNECTED number s_assocGen
static uint32_t s_assocGen = 0;
static uint8_t s_pinned[6];             // mirror of s_args.bssid for any task
static uint32_t s_pinnedAtMs = 0;
static const int SIGHT_MAX = 8;
static HalowSighting s_sight[SIGHT_MAX];
static uint8_t s_sightN = 0;

static bool isZero(const uint8_t *b) {
  static const uint8_t z[6] = {0};
  return !memcmp(b, z, 6);
}

static uint32_t stamp(uint32_t ms) { return ms ? ms : 1; }   // millis() kept as a time, 0 = never

static void fmtMac(const uint8_t *m, char *b) {   // b >= 18 bytes
  snprintf(b, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

// Morse driver thread: must not block or call mmwlan
static void staCb(enum mmwlan_sta_state st) {
  if (st == MMWLAN_STA_CONNECTED) s_connGen = s_connGen + 1;   // only writer
  s_state = st;
  HalowStaSink k = s_sink;
  if (k) k(st);
}

static enum mmwlan_status enableNow(const char *what) {
  ChipCall limit;
  enum mmwlan_status st = mmwlan_sta_enable(&s_args, staCb);
  if (st == MMWLAN_SUCCESS) {
    s_retryAt = 0;
  } else {
    // never assert (HaLow.begin() did): the chip is booted, only STA mode is off; try again
    s_retryAt = millis() + RETRY_MS;
    if (!s_retryAt) s_retryAt = 1;
    logf("halow: %s: mmwlan_sta_enable failed (status %d), retrying in %u s", what, (int)st, (unsigned)(RETRY_MS / 1000));
  }
  return st;
}

// abort any scan, disable, enable with the current args
static enum mmwlan_status restartSta(const char *what) {
  ChipCall limit;
#if !HLR_HALOW_MORSE
  // Heltec library (bench, E2): a disable while IP data is being paged to the chip can break
  // the host-chip link ("morse_pageset_write Failed to write page", command timeouts, then an
  // MMOSAL assert and a restart ~25 s later). So no new data frames from here to the enable,
  // and the ones already queued get HLR_STA_QUIESCE_MS to reach the chip first.
  memguardTxHold(true);
#endif
  (void)mmwlan_scan_abort();   // one scan owner: a user scan in progress ends as TERMINATED
#if !HLR_HALOW_MORSE
  vTaskDelay(pdMS_TO_TICKS(HLR_STA_QUIESCE_MS));
#endif
  enum mmwlan_status st = mmwlan_sta_disable();
  // the chip was booted with mmwlan_boot(), so disable keeps it powered (SHUTDOWN_BLOCKED)
  if (st != MMWLAN_SUCCESS && st != MMWLAN_SHUTDOWN_BLOCKED)
    logf("halow: %s: mmwlan_sta_disable returned %d", what, (int)st);
  st = enableNow(what);
#if !HLR_HALOW_MORSE
  memguardTxHold(false);
#endif
  return st;
}

// Morse driver thread: what the station's own connection scans hear (sta_args.scan_rx_cb).
// Copy only, never block or call mmwlan.
static void staScanRxCb(const struct mmwlan_scan_result *r, void *) {
  if (!s_ssidLen || !r->bssid || !r->ssid || r->ssid_len != s_ssidLen || memcmp(r->ssid, s_ssid, s_ssidLen)) return;
  HalowSighting h;
  memcpy(h.bssid, r->bssid, 6);
  h.rssi = r->rssi;
  h.chan = halowChanOf(s_chanList, r->channel_freq_hz, r->bw_mhz, r->op_bw_mhz);
  h.atMs = stamp(millis());
  portENTER_CRITICAL(&s_mux);
  int k = 0, old = 0;
  for (; k < s_sightN; k++) {
    if (!memcmp(s_sight[k].bssid, h.bssid, 6)) break;
    if ((int32_t)(s_sight[k].atMs - s_sight[old].atMs) < 0) old = k;
  }
  if (k < s_sightN) {   // heard again since the last take: latest time, strongest signal
    HalowSighting &e = s_sight[k];
    e.atMs = h.atMs;
    if (h.rssi > e.rssi) e.rssi = h.rssi;
    if (h.chan) e.chan = h.chan;
  } else if (s_sightN < SIGHT_MAX) {
    s_sight[s_sightN++] = h;
  } else {
    s_sight[old] = h;   // nobody took them: the oldest goes
  }
  portEXIT_CRITICAL(&s_mux);
}

// owner: s_args.bssid changed (start or apply); any task reads the mirror
static void pinMirror(const uint8_t b[6]) {
  uint32_t now = stamp(millis());
  portENTER_CRITICAL(&s_mux);
  if (memcmp(s_pinned, b, 6)) {
    memcpy(s_pinned, b, 6);
    s_pinnedAtMs = now;
  }
  portEXIT_CRITICAL(&s_mux);
}

enum mmwlan_status halowStaStart(const char *ssid, const char *pass, const uint8_t bssid[6], HalowStaSink sink) {
  struct mmwlan_sta_args a = MMWLAN_STA_ARGS_INIT;
  size_t sl = strnlen(ssid, sizeof(a.ssid));
  memcpy(a.ssid, ssid, sl);
  a.ssid_len = sl;
  memcpy(s_ssid, a.ssid, sl);   // before the enable: the callbacks below read it
  s_ssidLen = sl;
  if (bssid) memcpy(a.bssid, bssid, 6);
  if (pass && pass[0]) {
    a.security_type = MMWLAN_SAE;
    strlcpy(a.passphrase, pass, sizeof(a.passphrase));
    a.passphrase_len = strlen(a.passphrase);
  } else {
    a.security_type = MMWLAN_OPEN;   // empty passphrase, never NULL
  }
  // written out so a different SDK default cannot turn roaming on behind the firmware's back
  a.bgscan_short_interval_s = 0;
  a.bgscan_long_interval_s = 0;
  a.bgscan_signal_threshold_dbm = 0;
  a.scan_interval_base_s = MMWLAN_DEFAULT_SCAN_INTERVAL_BASE_S;
  a.scan_interval_limit_s = HLR_HALOW_SCAN_LIMIT_S;
  // the connection scans report every AP they hear: other BASEs with our SSID become sightings
  a.scan_rx_cb = staScanRxCb;
  a.scan_rx_cb_arg = nullptr;
  s_args = a;
  memset(a.passphrase, 0, sizeof(a.passphrase));
  pinMirror(a.bssid);
  s_sink = sink;
  s_running = true;
  return enableNow("start");
}

enum mmwlan_status halowStaReassociate(const char *why) {
  if (!s_running || s_held) return MMWLAN_UNAVAILABLE;
  logf("halow: re-associating (%s)", why);
  return restartSta("re-associate");
}

void halowStaSetTarget(const uint8_t bssid[6]) {
  portENTER_CRITICAL(&s_mux);
  if (bssid) memcpy(s_target, bssid, 6);
  else memset(s_target, 0, 6);
  portEXIT_CRITICAL(&s_mux);
}

enum mmwlan_status halowStaApplyTarget() {
  if (!s_running || s_held) return MMWLAN_UNAVAILABLE;
  uint8_t b[6];
  portENTER_CRITICAL(&s_mux);
  memcpy(b, s_target, 6);
  portEXIT_CRITICAL(&s_mux);
  memcpy(s_args.bssid, b, 6);   // kept for later re-associations
  pinMirror(b);                 // before the restart: an enable that is retried keeps this pin
  char m[18];
  fmtMac(b, m);
  logf("halow: retarget to %s", isZero(b) ? "any AP" : m);
  return restartSta("retarget");
}

void halowStaService() {
  if (!s_running || s_held) return;   // held: no enable retries (and nothing associates)
  if (s_retryAt && (int32_t)(millis() - s_retryAt) >= 0) enableNow("retry");

  uint32_t g = s_connGen;
  if (g == s_seenGen || s_state != MMWLAN_STA_CONNECTED) return;
  uint8_t b[6];
  if (mmwlan_get_bssid(b) != MMWLAN_SUCCESS || isZero(b)) return;   // not readable yet: next call
  s_seenGen = g;
  portENTER_CRITICAL(&s_mux);   // every association, the first one too
  memcpy(s_assoc, b, 6);
  s_assocGen = g;
  portEXIT_CRITICAL(&s_mux);
  if (s_haveLast) {   // the first association after boot has nothing stale to clean up
    HalowStaChange c;
    memcpy(c.bssid, b, 6);
    memcpy(c.was, s_last, 6);
    c.moved = memcmp(b, s_last, 6) != 0;
    c.chan = halowStaChannel();
    portENTER_CRITICAL(&s_mux);
    s_change = c;
    s_changePending = true;
    portEXIT_CRITICAL(&s_mux);
  }
  memcpy(s_last, b, 6);
  s_haveLast = true;
}

void halowStaHold(bool hold) {
  if (!s_running || hold == s_held) return;
  s_held = hold;
  if (!hold) {
    enableNow("resume");
    return;
  }
  s_retryAt = 0;
  ChipCall limit;
  (void)mmwlan_scan_abort();
  enum mmwlan_status st = mmwlan_sta_disable();
  if (st != MMWLAN_SUCCESS && st != MMWLAN_SHUTDOWN_BLOCKED) logf("halow: hold: mmwlan_sta_disable returned %d", (int)st);
}

bool halowStaTakeChange(HalowStaChange &c) {
  portENTER_CRITICAL(&s_mux);
  bool p = s_changePending;
  if (p) c = s_change;
  s_changePending = false;
  portEXIT_CRITICAL(&s_mux);
  return p;
}

void halowStaSetChannelList(const struct mmwlan_s1g_channel_list *cl) { s_chanList = cl; }
bool halowStaRunning() { return s_running; }
enum mmwlan_sta_state halowStaState() { return s_state; }
uint32_t halowStaConnGen() { return s_connGen; }
bool halowStaHeld() { return s_held; }

// halowtest stall (owner task, Heltec): switch the station off behind the firmware's back, which is
// how a supplicant that stopped retrying looks from here: enabled, never associating again. Tests
// the no-link ladder (netmgr.cpp halowDownCheck); a re-association or restart ends it.
enum mmwlan_status halowStaTestStall() {
  if (!s_running || s_held) return MMWLAN_UNAVAILABLE;
  s_retryAt = 0;   // a pending enable retry would undo the stall
  ChipCall limit;
#if !HLR_HALOW_MORSE
  memguardTxHold(true);   // as restartSta: no data paged to the chip around the disable
#endif
  (void)mmwlan_scan_abort();
#if !HLR_HALOW_MORSE
  vTaskDelay(pdMS_TO_TICKS(HLR_STA_QUIESCE_MS));
#endif
  enum mmwlan_status st = mmwlan_sta_disable();
#if !HLR_HALOW_MORSE
  memguardTxHold(false);
#endif
  return st == MMWLAN_SHUTDOWN_BLOCKED ? MMWLAN_SUCCESS : st;
}

#if !HLR_HALOW_MORSE
bool halowStaTestChip(bool restart) {
  if (!s_running || s_held) return false;
  mmhal_wlan_hard_reset();
  if (restart) restartSta("test");
  return true;
}
#endif

bool halowStaAssocBssid(uint8_t out[6]) {
  portENTER_CRITICAL(&s_mux);
  bool ok = s_state == MMWLAN_STA_CONNECTED && s_assocGen == s_connGen;
  if (ok) memcpy(out, s_assoc, 6);
  portEXIT_CRITICAL(&s_mux);
  if (!ok) memset(out, 0, 6);
  return ok;
}

bool halowStaPinned(uint8_t out[6]) {
  portENTER_CRITICAL(&s_mux);
  memcpy(out, s_pinned, 6);
  portEXIT_CRITICAL(&s_mux);
  return !isZero(out);
}

uint32_t halowStaPinnedAtMs() {
  portENTER_CRITICAL(&s_mux);
  uint32_t t = s_pinnedAtMs;
  portEXIT_CRITICAL(&s_mux);
  return t;
}

int halowStaTakeSightings(HalowSighting *out, int max) {
  portENTER_CRITICAL(&s_mux);
  int n = max > 0 ? (s_sightN < max ? s_sightN : max) : 0;
  if (n) memcpy(out, s_sight, sizeof(HalowSighting) * n);
  s_sightN -= n;
  if (s_sightN) memmove(s_sight, s_sight + n, sizeof(HalowSighting) * s_sightN);
  portEXIT_CRITICAL(&s_mux);
  return n;
}

bool halowStaBssid(uint8_t out[6]) {
  return s_state == MMWLAN_STA_CONNECTED && mmwlan_get_bssid(out) == MMWLAN_SUCCESS && !isZero(out);
}

int16_t halowStaRssi() {
  if (s_state != MMWLAN_STA_CONNECTED) return 0;
  int32_t v = mmwlan_get_rssi();
  return v == INT32_MIN ? 0 : (int16_t)v;
}

// mmwlan has no "current channel" getter: use the frequency / bandwidth of the last data
// frame from the AP (needs traffic, so 0 right after association)
uint16_t halowStaChannel() {
  uint8_t b[6];
  struct mmipal_sta_rssi r = {};
  if (!halowStaBssid(b) || mmipal_get_sta_rssi(b, &r) != MMIPAL_SUCCESS) return 0;
  return halowChanOf(s_chanList, (uint32_t)r.freq_100khz * 100000u, r.bw_mhz, 0);
}

// The AP's operating channel: the regulatory entry of its operating bandwidth that
// contains the frequency the frame arrived on (the AP's primary channel).
uint16_t halowChanOf(const struct mmwlan_s1g_channel_list *cl, uint32_t freqHz, uint8_t bw, uint8_t opBw) {
  if (!cl) return 0;
  for (unsigned i = 0; opBw && i < cl->num_channels; i++) {
    const struct mmwlan_s1g_channel &c = cl->channels[i];
    uint32_t half = (uint32_t)c.bw_mhz * 500000u;
    if (c.bw_mhz == opBw && freqHz + half > c.centre_freq_hz && freqHz < c.centre_freq_hz + half) return c.s1g_chan_num;
  }
  for (unsigned i = 0; i < cl->num_channels; i++)
    if (cl->channels[i].centre_freq_hz == freqHz && cl->channels[i].bw_mhz == bw) return cl->channels[i].s1g_chan_num;
  return 0;
}

// ---------------------------------------------------------------------------
// Scan engine (was halow_morse.cpp's scan, now shared by both backends)
//
// One scan at a time: the claim keeps a second requester out between "claimed" (any task) and
// the start in the owner task, which matters on Morse, where the start is queued. Results
// carry the generation they belong to, so a late callback of an older scan changes nothing.
// ---------------------------------------------------------------------------

static const int SCAN_MAX = 32;                 // result entries (60 B each)
static const uint32_t CLAIM_MS = 10000;         // an unstarted claim stops blocking others
static const uint32_t SCAN_ABORT_MS = 90000;    // no completion this long: abort, FAILED

// all under s_mux
static HalowScanEntry *s_scanBuf = nullptr;     // the owner allocates it at the first start; never freed
static HalowScanInfo s_scan = {};               // the latest scan (never HSS_CLAIMED: see halowScanInfo)
static HalowScanOwner s_claim = HSO_NONE;       // a claim waiting for its start
static uint32_t s_claimMs = 0;
static SemaphoreHandle_t s_scanSem = nullptr;   // given when a scan ends; created by the first claim

static bool claimLive(uint32_t now) { return s_claim != HSO_NONE && now - s_claimMs < CLAIM_MS; }   // under s_mux

// AKM suite selector from the RSN element (id 48): 00-0F-AC:<type>
static const char *rsnSecurity(const uint8_t *ies, uint16_t len) {
  uint16_t off = 0;
  while (off + 2 <= len) {
    uint8_t id = ies[off], l = ies[off + 1];
    if (off + 2 + l > len) return "UNKNOWN";
    if (id == 48) {
      const uint8_t *p = ies + off + 2;
      // version(2) group cipher(4) pairwise count(2) + 4*n, AKM count(2) + 4*m
      if (l < 8) return "UNKNOWN";
      uint16_t np = p[6] | (p[7] << 8);
      uint32_t a = 8 + 4u * np;
      if (l < a + 2) return "UNKNOWN";
      uint16_t na = p[a] | (p[a + 1] << 8);
      if (!na) return "OPEN";
      if (l < a + 2 + 4) return "UNKNOWN";
      const uint8_t *s = p + a + 2;
      if (s[0] == 0x00 && s[1] == 0x0F && s[2] == 0xAC) {
        switch (s[3]) {
          case 8: return "SAE";
          case 18: return "OWE";
          case 2:
          case 6: return "PSK";
        }
      }
      return "UNKNOWN";
    }
    off += 2 + l;
  }
  return "OPEN";
}

// Morse driver thread: copy only, never block
static void scanRxCb(const struct mmwlan_scan_result *r, void *arg) {
  HalowScanEntry e;
  memset(&e, 0, sizeof(e));
  uint8_t sl = r->ssid_len > 32 ? 32 : r->ssid_len;
  if (r->ssid && sl) memcpy(e.ssid, r->ssid, sl);
  if (r->bssid) memcpy(e.bssid, r->bssid, 6);
  e.rssi = r->rssi;
  e.noise = r->noise_dbm;
  e.freqHz = r->channel_freq_hz;
  e.bw = r->bw_mhz;
  e.opBw = r->op_bw_mhz;
  e.chan = halowChanOf(s_chanList, r->channel_freq_hz, r->bw_mhz, r->op_bw_mhz);
  strlcpy(e.sec, r->ies ? rsnSecurity(r->ies, r->ies_len) : "OPEN", sizeof(e.sec));
  bool ours = sl == s_ssidLen && !memcmp(e.ssid, s_ssid, sl);
  uint32_t gen = (uint32_t)(uintptr_t)arg;
  portENTER_CRITICAL(&s_mux);
  if (gen == s_scan.gen && s_scan.st == HSS_RUNNING && s_scanBuf && (ours || !s_scan.directed)) {
    int k = 0;
    for (; k < s_scan.n; k++)
      if (!memcmp(s_scanBuf[k].bssid, e.bssid, 6)) break;
    if (k < s_scan.n) {
      if (e.rssi > s_scanBuf[k].rssi) s_scanBuf[k] = e;
    } else if (s_scan.n < SCAN_MAX) {
      s_scanBuf[s_scan.n++] = e;
    }
  }
  portEXIT_CRITICAL(&s_mux);
}

// Morse driver thread (or inside mmwlan_scan_request / mmwlan_scan_abort)
static void scanDoneCb(enum mmwlan_scan_state st, void *arg) {
  uint32_t gen = (uint32_t)(uintptr_t)arg, now = stamp(millis());
  SemaphoreHandle_t s = nullptr;
  portENTER_CRITICAL(&s_mux);
  if (gen == s_scan.gen && s_scan.st == HSS_RUNNING) {   // not a scan that already ended or was replaced
    s_scan.st = st == MMWLAN_SCAN_SUCCESSFUL ? HSS_OK : HSS_TERMINATED;
    s_scan.endMs = now;
    s = s_scanSem;
  }
  portEXIT_CRITICAL(&s_mux);
  if (s) xSemaphoreGive(s);
}

bool halowScanClaim(HalowScanOwner o) {
  if (o == HSO_NONE) return false;
  if (!s_scanSem) {
    SemaphoreHandle_t s = xSemaphoreCreateBinary();
    if (!s) return false;
    portENTER_CRITICAL(&s_mux);
    bool used = !s_scanSem;
    if (used) s_scanSem = s;
    portEXIT_CRITICAL(&s_mux);
    if (!used) vSemaphoreDelete(s);   // another task created it meanwhile
  }
  uint32_t now = millis();
  portENTER_CRITICAL(&s_mux);
  bool ok = s_scan.st != HSS_RUNNING && !claimLive(now);
  if (ok) {
    s_claim = o;
    s_claimMs = now;
  }
  portEXIT_CRITICAL(&s_mux);
  return ok;
}

void halowScanRelease(HalowScanOwner o) {
  portENTER_CRITICAL(&s_mux);
  if (s_claim == o) s_claim = HSO_NONE;
  portEXIT_CRITICAL(&s_mux);
}

enum mmwlan_status halowScanStart(HalowScanOwner o, bool directed, uint32_t dwellMs) {
  bool can = s_running && !s_held;   // held: halowStaHold aborted the scans and disabled the station
  if (can && !s_scanBuf) {
    HalowScanEntry *b = (HalowScanEntry *)(psramFound() ? heap_caps_calloc(SCAN_MAX, sizeof(HalowScanEntry), MALLOC_CAP_SPIRAM)
                                                        : calloc(SCAN_MAX, sizeof(HalowScanEntry)));
    portENTER_CRITICAL(&s_mux);
    s_scanBuf = b;
    portEXIT_CRITICAL(&s_mux);
  }
  enum mmwlan_status pre = !can ? MMWLAN_UNAVAILABLE : !s_scanBuf ? MMWLAN_NO_MEM : MMWLAN_SUCCESS;
  uint32_t now = stamp(millis()), gen = 0;
  portENTER_CRITICAL(&s_mux);
  bool mine = o != HSO_NONE && s_claim == o;
  if (mine) {
    s_claim = HSO_NONE;
    gen = ++s_scan.gen;
    s_scan.owner = o;
    s_scan.directed = directed;
    s_scan.startMs = now;
    s_scan.n = 0;
    s_scan.st = pre == MMWLAN_SUCCESS ? HSS_RUNNING : HSS_FAILED;
    s_scan.endMs = pre == MMWLAN_SUCCESS ? 0 : now;
  }
  SemaphoreHandle_t sem = s_scanSem;
  portEXIT_CRITICAL(&s_mux);
  if (!mine) return MMWLAN_INVALID_ARGUMENT;   // released, or replaced after it expired
  // (a claim always has the semaphore: halowScanClaim fails without it)
  if (pre != MMWLAN_SUCCESS) {
    xSemaphoreGive(sem);   // a waiting scan() returns at once
    return pre;
  }
  (void)xSemaphoreTake(sem, 0);   // drop the end of an earlier scan that nobody waited for
  struct mmwlan_scan_req req = MMWLAN_SCAN_REQ_INIT;
  req.scan_rx_cb = scanRxCb;
  req.scan_complete_cb = scanDoneCb;
  req.scan_cb_arg = (void *)(uintptr_t)gen;
  if (directed) {
    memcpy(req.args.ssid, s_ssid, s_ssidLen);
    req.args.ssid_len = s_ssidLen;
  }
  if (dwellMs) req.args.dwell_time_ms = dwellMs;   // the dwell on the home channel stays the SDK's
  enum mmwlan_status st;
  {
    ChipCall limit;
    st = mmwlan_scan_request(&req);
  }
  if (st != MMWLAN_SUCCESS) {
    // a rejected request may already have ended it through scanDoneCb (TERMINATED)
    now = stamp(millis());
    portENTER_CRITICAL(&s_mux);
    bool fin = s_scan.gen == gen && s_scan.st == HSS_RUNNING;
    if (fin) {
      s_scan.st = HSS_FAILED;
      s_scan.endMs = now;
    }
    portEXIT_CRITICAL(&s_mux);
    if (fin) xSemaphoreGive(sem);
  }
  return st;
}

void halowScanService() {
  uint32_t now = millis();
  portENTER_CRITICAL(&s_mux);
  bool stuck = s_scan.st == HSS_RUNNING && now - s_scan.startMs >= SCAN_ABORT_MS;
  uint32_t gen = s_scan.gen;
  portEXIT_CRITICAL(&s_mux);
  if (!stuck) return;
  (void)mmwlan_scan_abort();   // may end it through scanDoneCb (TERMINATED)
  now = stamp(millis());
  SemaphoreHandle_t s = nullptr;
  portENTER_CRITICAL(&s_mux);
  if (s_scan.gen == gen && s_scan.st == HSS_RUNNING) {
    s_scan.st = HSS_FAILED;
    s_scan.endMs = now;
    s = s_scanSem;
  }
  portEXIT_CRITICAL(&s_mux);
  if (s) xSemaphoreGive(s);
  logf("halow: scan %u had no completion after %u s, aborted", (unsigned)gen, (unsigned)(SCAN_ABORT_MS / 1000));
}

HalowScanInfo halowScanInfo() {
  uint32_t now = millis();
  portENTER_CRITICAL(&s_mux);
  HalowScanInfo i = s_scan;
  if (i.st != HSS_RUNNING && claimLive(now)) {
    i.st = HSS_CLAIMED;
    i.owner = s_claim;
  }
  portEXIT_CRITICAL(&s_mux);
  return i;
}

int halowScanCopy(HalowScanEntry *out, int max) {
  portENTER_CRITICAL(&s_mux);
  int n = s_scanBuf && max > 0 ? (s_scan.n < max ? s_scan.n : max) : 0;
  if (n) memcpy(out, s_scanBuf, sizeof(HalowScanEntry) * n);
  portEXIT_CRITICAL(&s_mux);
  return n;
}

bool halowScanBusy() {
  uint32_t now = millis();
  portENTER_CRITICAL(&s_mux);
  bool b = s_scan.st == HSS_RUNNING || claimLive(now);
  portEXIT_CRITICAL(&s_mux);
  return b;
}

bool halowScanWait(uint32_t ms) {
  SemaphoreHandle_t s = s_scanSem;
  return s && xSemaphoreTake(s, pdMS_TO_TICKS(ms)) == pdTRUE;
}
