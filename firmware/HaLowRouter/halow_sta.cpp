// Raw HaLow station control. See halow_sta.h.
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers.
#include "halow_if.h"
#include "halow_sta.h"
#include <freertos/FreeRTOS.h>
#include "mmwlan.h"
#include "mmipal.h"
#include "logbuf.h"

static const uint32_t RETRY_MS = 10000;

// owner only
static struct mmwlan_sta_args s_args;   // kept for re-association (holds the passphrase, as HaLow.begin()'s did)
static bool s_running = false;
static bool s_held = false;             // halowStaHold: off on purpose until released
static uint32_t s_retryAt = 0;          // millis() of the next enable attempt, 0 = none
static const struct mmwlan_s1g_channel_list *s_chanList = nullptr;
static uint32_t s_seenGen = 0;          // association-change detection
static uint8_t s_last[6];
static bool s_haveLast = false;

// written by the driver thread
static HalowStaSink s_sink = nullptr;
static volatile enum mmwlan_sta_state s_state = MMWLAN_STA_DISABLED;
static volatile uint32_t s_connGen = 0;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;   // s_target, s_change
static uint8_t s_target[6];
static HalowStaChange s_change;
static bool s_changePending = false;

static bool isZero(const uint8_t *b) {
  static const uint8_t z[6] = {0};
  return !memcmp(b, z, 6);
}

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
  (void)mmwlan_scan_abort();   // one scan owner: a user scan in progress ends as TERMINATED
  enum mmwlan_status st = mmwlan_sta_disable();
  // the chip was booted with mmwlan_boot(), so disable keeps it powered (SHUTDOWN_BLOCKED)
  if (st != MMWLAN_SUCCESS && st != MMWLAN_SHUTDOWN_BLOCKED)
    logf("halow: %s: mmwlan_sta_disable returned %d", what, (int)st);
  return enableNow(what);
}

enum mmwlan_status halowStaStart(const char *ssid, const char *pass, const uint8_t bssid[6], HalowStaSink sink) {
  struct mmwlan_sta_args a = MMWLAN_STA_ARGS_INIT;
  size_t sl = strnlen(ssid, sizeof(a.ssid));
  memcpy(a.ssid, ssid, sl);
  a.ssid_len = sl;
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
  s_args = a;
  memset(a.passphrase, 0, sizeof(a.passphrase));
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
