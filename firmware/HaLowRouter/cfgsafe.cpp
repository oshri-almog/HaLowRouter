// Safe config changes: rev and commit-confirm, see cfgsafe.h.
#include "cfgsafe.h"
#include <esp_timer.h>
#include "cJSON.h"
#include "config.h"
#include "logbuf.h"
#include "mgmt.h"
#include "mgmtstore.h"
#include "netmgr.h"

static uint8_t s_salt[16];
static bool s_saltOk = false;

enum : uint8_t { PF_LIVE = 1, PF_STARTED = 2 };
struct __attribute__((packed)) PendRec {
  char newRev[17], prevRev[17];
  uint16_t confirmS;
  uint8_t boots;   // boots with the new config, counted at boot
  uint8_t flags;   // PF_*
};
static PendRec s_pend;
static bool s_active = false;
static int64_t s_deadlineUs = 0;   // esp_timer time the confirm is due (PF_STARTED)

void cfgsafeRev(const char *blob, size_t len, char out[17]) {
  // "HLR1 rev\n" || blob under the salt
  uint8_t m[32];
  size_t n = 9 + len;
  char *buf = (char *)malloc(n);
  if (buf) {
    memcpy(buf, "HLR1 rev\n", 9);
    memcpy(buf + 9, blob, len);
    mgmtHmac(s_salt, sizeof(s_salt), buf, n, m);
    free(buf);
  } else {
    mgmtHmac(s_salt, sizeof(s_salt), blob, len, m);
  }
  static const char *const H = "0123456789abcdef";
  for (int i = 0; i < 8; i++) { out[2 * i] = H[m[i] >> 4]; out[2 * i + 1] = H[m[i] & 15]; }
  out[16] = 0;
}

static void pendSave() { mstoreWrite(MS_PEND, &s_pend, sizeof(s_pend)); }

static void pendClear() {
  s_active = false;
  mstoreErase(MS_PEND);
}

// The config the pending change replaced, back into NVS
static bool restorePrev(String &blob, String &err) {
  size_t cap = mstoreMaxLen(MS_PREV), len = 0;
  char *buf = (char *)ps_malloc(cap + 1);
  if (!buf) buf = (char *)malloc(cap + 1);
  if (!buf) { err = "out of memory"; return false; }
  bool ok = mstoreRead(MS_PREV, buf, cap, &len);
  if (ok) {
    buf[len] = 0;
    blob = buf;
    memset(buf, 0, len);
  }
  free(buf);
  if (!ok) { err = "the previous config is not in the store (damaged?)"; return false; }
  if (!configWriteBlob(blob)) { err = "writing the previous config to NVS failed"; return false; }
  return true;
}

void cfgsafeBoot() {
  size_t len = 0;
  if (mstoreRead(MS_SALT, s_salt, sizeof(s_salt), &len) && len == sizeof(s_salt)) {
    s_saltOk = true;
  } else {
    mgmtRandom(s_salt, sizeof(s_salt));
    s_saltOk = mstoreWrite(MS_SALT, s_salt, sizeof(s_salt));
  }
  if (!mstoreRead(MS_PEND, &s_pend, sizeof(s_pend), &len) || len != sizeof(s_pend)) return;
  s_pend.newRev[16] = s_pend.prevRev[16] = 0;
  s_pend.boots++;
  s_pend.flags = PF_STARTED;   // applied by this boot; a live change is now a saved one like any other
  if (s_pend.boots > CFGSAFE_MAX_BOOTS) {
    String blob, err;
    logf("config: change %s not confirmed after %d boots, reverting to %s", s_pend.newRev, CFGSAFE_MAX_BOOTS, s_pend.prevRev);
    if (!restorePrev(blob, err)) logf("config: revert failed: %s", err.c_str());
    pendClear();
    return;
  }
  pendSave();
  s_active = true;
  s_deadlineUs = esp_timer_get_time() + (int64_t)s_pend.confirmS * 1000000;
  logf("config: change %s waits for its confirm (%u s, boot %u of %d)", s_pend.newRev, (unsigned)s_pend.confirmS,
       (unsigned)s_pend.boots, CFGSAFE_MAX_BOOTS);
}

bool cfgsafeArm(const String &prevBlob, const char *prevRev, const char *newRev, uint16_t confirmS, bool live, String &err) {
  if (!mstoreReady()) { err = "commit-confirm needs the spiffs partition"; return false; }
  if (!mstoreWrite(MS_PREV, prevBlob.c_str(), prevBlob.length())) { err = "storing the previous config failed"; return false; }
  memset(&s_pend, 0, sizeof(s_pend));
  strncpy(s_pend.newRev, newRev, 16);
  strncpy(s_pend.prevRev, prevRev, 16);
  s_pend.confirmS = confirmS;
  s_pend.flags = live ? (PF_LIVE | PF_STARTED) : 0;
  if (!mstoreWrite(MS_PEND, &s_pend, sizeof(s_pend))) { err = "storing the pending change failed"; return false; }
  s_active = true;
  if (live) s_deadlineUs = esp_timer_get_time() + (int64_t)confirmS * 1000000;
  logf("config: change %s saved, confirm within %u s %s", newRev, (unsigned)confirmS, live ? "(applied live)" : "of the apply");
  return true;
}

bool cfgsafePending() { return s_active; }
const char *cfgsafePendingRev() { return s_active ? s_pend.newRev : ""; }

bool cfgsafeConfirm(const String &rev, String &msg, int &code) {
  code = 200;
  if (!s_active) {
    if (rev == configSavedRev()) { msg = "nothing pending: this config is already kept"; return true; }
    code = 409;
    msg = "nothing to confirm";
    return false;
  }
  if (rev != s_pend.newRev) {
    code = 409;
    msg = "rev mismatch: the pending change is " + String(s_pend.newRev);
    return false;
  }
  pendClear();
  logf("config: change %s confirmed", rev.c_str());
  msg = "confirmed";
  return true;
}

// Live keys of a config blob into the running config (a live change reverts live)
static void applyLiveFrom(const String &blob) {
  RouterConfig *p = new RouterConfig();
  String err;
  configDefaults(*p);
  bool ok = blob.isEmpty() || configParse(blob.c_str(), *p, *p, err);
  if (ok) {
    cfg.halow.apIsolate = p->halow.apIsolate;
    cfg.sys.autoUpdate = p->sys.autoUpdate;
    cfg.sys.updateHour = p->sys.updateHour;
    configNoteRunning();
  } else {
    logf("config: previous config does not parse (%s); live keys left as they are", err.c_str());
  }
  delete p;
}

static bool doRevert(bool *reboot, String &err, const char *why) {
  bool live = s_pend.flags & PF_LIVE, started = s_pend.flags & PF_STARTED;
  String blob;
  logf("config: %s, reverting change %s to %s", why, s_pend.newRev, s_pend.prevRev);
  if (!restorePrev(blob, err)) {
    logf("config: revert failed: %s", err.c_str());
    return false;
  }
  pendClear();
  if (live) applyLiveFrom(blob);
  if (reboot) *reboot = started && !live;
  return true;
}

bool cfgsafeRevert(bool *reboot, String &err, int &code) {
  code = 200;
  if (!s_active) {
    code = 409;
    err = "nothing pending";
    return false;
  }
  if (!doRevert(reboot, err, "revert requested")) {
    code = 500;
    return false;
  }
  return true;
}

void cfgsafeLoop() {
  if (!s_active || !(s_pend.flags & PF_STARTED) || esp_timer_get_time() < s_deadlineUs) return;
  bool reboot = false;
  String err;
  char why[64];
  snprintf(why, sizeof(why), "no confirm within %u s", (unsigned)s_pend.confirmS);
  if (!doRevert(&reboot, err, why)) {
    s_deadlineUs = esp_timer_get_time() + 60 * 1000000LL;   // try again in a minute
    return;
  }
  if (reboot) netRestart(RST_CONFIG_REVERT);
}

void cfgsafeStatusJson(void *sysObj) {
  cJSON *sys = (cJSON *)sysObj;
  if (!s_active) {
    cJSON_AddNullToObject(sys, "config_pending");
  } else {
    cJSON *p = cJSON_AddObjectToObject(sys, "config_pending");
    bool started = s_pend.flags & PF_STARTED;
    int64_t left = s_deadlineUs - esp_timer_get_time();
    cJSON_AddStringToObject(p, "rev", s_pend.newRev);
    cJSON_AddStringToObject(p, "prev_rev", s_pend.prevRev);
    cJSON_AddNumberToObject(p, "remaining_s", started ? (left > 0 ? (double)(left / 1000000) : 0) : (double)s_pend.confirmS);
    cJSON_AddNumberToObject(p, "boots", s_pend.boots);
    cJSON_AddNumberToObject(p, "confirm_s", s_pend.confirmS);
    cJSON_AddBoolToObject(p, "live", s_pend.flags & PF_LIVE);
    cJSON_AddBoolToObject(p, "started", started);   // false: saved with apply=0, the timer starts at the next boot
  }
  cJSON_AddBoolToObject(sys, "restart_pending", configRestartPending());
}
