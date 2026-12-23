// Online firmware update, see fwupdate.h.
#include "halow_if.h"   // first include (lwIP struct layout)
#include "fwupdate.h"
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include <esp_random.h>
#include <Preferences.h>
#include <freertos/semphr.h>
#include <time.h>
#include "mbedtls/platform.h"
#include "cJSON.h"

#include "board.h"
#include "config.h"
#include "logbuf.h"
#include "netmgr.h"
#include "webui.h"
#include "mgmtstore.h"
#include "clients.h"

#define FWUP_REPO "oshri-almog/HaLowRouter"
static const char *kLatestUrl = "https://github.com/" FWUP_REPO "/releases/latest";

// mbedTLS allocates from internal RAM in this SDK (CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC): a TLS
// session takes ~40 KB there, more than the router can spare under load. While an update
// talks to GitHub its allocations prefer PSRAM. Both allocators free with heap_caps_free, so
// a block allocated before the switch (Wi-Fi's crypto) is freed correctly after it.
static void *psCalloc(size_t n, size_t size) {
  void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
static void psFree(void *p) { heap_caps_free(p); }
// what esp_mbedtls_mem_calloc does with CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC (its header declares it
// without C linkage, so it cannot be named from here)
static void *inCalloc(size_t n, size_t size) { return heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }

enum FwState : uint8_t { FS_IDLE, FS_CHECKING, FS_DOWNLOADING, FS_FLASH, FS_FLASHING, FS_REBOOT, FS_ERROR };
static const char *const kStateName[] = {"idle", "checking", "downloading", "flashing", "flashing", "rebooting", "error"};

static SemaphoreHandle_t s_mx;
static volatile FwState s_state = FS_IDLE;
static String s_latest;              // newest stable release ("1.3.1"), "" before a check
static String s_err;                 // last error (state error), or the auto updater's note
static uint32_t s_checkedMs = 0;     // millis() of the last successful check (0 = none)
static String s_installVer;          // version being installed
static uint16_t s_installConfirmS = 0;   // its confirm_s (0 = none), handed to the new image (MS_FWV)
static bool s_auto = false;          // the running job was started by the auto updater
static uint8_t *s_buf = nullptr;     // PSRAM image buffer
static size_t s_cap = 0;
static volatile size_t s_len = 0, s_total = 0;
static uint32_t s_rebootAt = 0;
static String s_badVer;              // an auto install of this version did not come up
static String s_autoNote;            // what the auto updater did last
// auto schedule: the day (year * 400 + yday) of the last check started in the window, its minute
static int s_autoDay = -1, s_autoMin = -1;
static uint32_t s_autoRetryAt = 0;   // millis(); 0 = none
static uint8_t s_autoTries = 0;

static void lock() { xSemaphoreTake(s_mx, portMAX_DELAY); }
static void unlock() { xSemaphoreGive(s_mx); }

// "1.3.0" -> comparable; false when not M.m.p
static bool verParse(const char *s, uint32_t &v) {
  unsigned a, b, c;
  char tail;
  if (!s || sscanf(s, "%u.%u.%u%c", &a, &b, &c, &tail) != 3 || a > 255 || b > 255 || c > 65535) return false;
  v = (a << 24) | (b << 16) | c;
  return true;
}
static int verCmp(const char *x, const char *y) {
  uint32_t a = 0, b = 0;
  verParse(x, a);
  verParse(y, b);
  return a < b ? -1 : a > b;
}

static String assetName(const String &ver) {
#if defined(HLR_BOARD_XIAO) && defined(HLR_XIAO_ELECROW)
  return "HaLowRouter-xiao-elecrow-v" + ver + ".bin";
#elif defined(HLR_BOARD_XIAO)
  return "HaLowRouter-xiao-v" + ver + ".bin";
#else
  return "HaLowRouter-v" + ver + ".bin";
#endif
}

// ---- HTTP -------------------------------------------------------------------

struct Req {
  String location;   // the redirect target (latest-release lookup)
  bool overflow = false;
};

static esp_err_t onEvent(esp_http_client_event_t *e) {
  Req *r = (Req *)e->user_data;
  if (e->event_id == HTTP_EVENT_ON_HEADER && r && e->header_key && e->header_value &&
      !strcasecmp(e->header_key, "Location")) {
    r->location = e->header_value;
  } else if (e->event_id == HTTP_EVENT_ON_DATA && !r && e->data_len > 0 &&
             esp_http_client_get_status_code(e->client) == 200) {
    // image download (redirect bodies have another status and are skipped)
    if (!s_total) {
      int64_t cl = esp_http_client_get_content_length(e->client);
      if (cl > 0) s_total = (size_t)cl;
    }
    if (s_len + e->data_len > s_cap) return ESP_FAIL;   // larger than the OTA partition
    memcpy(s_buf + s_len, e->data, e->data_len);
    s_len += e->data_len;
  }
  return ESP_OK;
}

// redirect = false: report a redirect (its Location) instead of following it
static esp_http_client_handle_t client(const char *url, Req *r, bool redirect) {
  esp_http_client_config_t c = {};
  c.url = url;
  c.method = HTTP_METHOD_GET;
  c.crt_bundle_attach = esp_crt_bundle_attach;
  c.timeout_ms = 30000;               // per socket operation (a HaLow link can be slow)
  c.buffer_size = 8192;               // > 4 KB: malloc takes these from PSRAM
  c.buffer_size_tx = 6144;            // the redirect to the asset host has a long signed URL
  c.disable_auto_redirect = !redirect;   // the asset download follows it to the asset host
  c.max_redirection_count = 5;
  c.event_handler = onEvent;
  c.user_data = r;
  c.user_agent = FW_NAME "/" FW_VERSION;
  return esp_http_client_init(&c);
}

static String netErr(esp_err_t e) {
  if (e == ESP_ERR_HTTP_CONNECT) return "cannot connect to GitHub (no internet on the uplink, DNS or TLS failure)";
  if (e == ESP_ERR_HTTP_EAGAIN || e == ESP_ERR_TIMEOUT) return "GitHub did not answer in time";
  return String("download failed (") + esp_err_to_name(e) + ")";
}

// The newest stable release's version, from the redirect of /releases/latest.
static bool fetchLatest(String &ver, String &err) {
  Req r;
  esp_http_client_handle_t h = client(kLatestUrl, &r, false);
  if (!h) { err = "out of memory"; return false; }
  esp_err_t e = esp_http_client_perform(h);
  int st = esp_http_client_get_status_code(h);
  esp_http_client_cleanup(h);
  if (e != ESP_OK) { err = netErr(e); return false; }
  if (st != 301 && st != 302) { err = "unexpected answer from GitHub (HTTP " + String(st) + ")"; return false; }
  int i = r.location.indexOf("/releases/tag/v");
  if (i < 0) { err = "no stable release published yet"; return false; }
  String v = r.location.substring(i + 15);
  int q = v.indexOf('?');
  if (q >= 0) v = v.substring(0, q);
  uint32_t n;
  if (!verParse(v.c_str(), n)) { err = "latest release tag v" + v.substring(0, 24) + " is not a version"; return false; }
  ver = v;
  return true;
}

static bool download(const String &ver, String &err) {
  String url = "https://github.com/" FWUP_REPO "/releases/download/v" + ver + "/" + assetName(ver);
  const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);
  if (!part) { err = "no OTA partition"; return false; }
  s_cap = part->size;
  s_buf = (uint8_t *)heap_caps_malloc(s_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_buf) { err = "no PSRAM for the image"; return false; }
  s_len = s_total = 0;
  esp_http_client_handle_t h = client(url.c_str(), nullptr, true);
  if (!h) { err = "out of memory"; return false; }
  uint32_t t0 = millis();
  esp_err_t e = esp_http_client_perform(h);
  int st = esp_http_client_get_status_code(h);
  esp_http_client_cleanup(h);
  if (st == 404) { err = "release v" + ver + " has no " + assetName(ver) + " (no image for this board)"; return false; }
  if (e != ESP_OK) {
    err = s_len >= s_cap ? String("image larger than the OTA partition") : netErr(e);
    return false;
  }
  if (st != 200) { err = "download failed (HTTP " + String(st) + ")"; return false; }
  if (s_len < 4096 || (s_total && s_len != s_total)) {
    err = "download incomplete (" + String((unsigned)s_len) + " of " + String((unsigned)s_total) + " bytes)";
    return false;
  }
  logf("fwup: %s downloaded, %u bytes in %u s", assetName(ver).c_str(), (unsigned)s_len, (unsigned)((millis() - t0) / 1000));
  return true;
}

// ---- the job task -------------------------------------------------------------

static void freeBuf() {
  if (s_buf) heap_caps_free(s_buf);
  s_buf = nullptr;
  s_cap = 0;
}

static void finish(FwState st, const String &err) {
  lock();
  s_err = err;
  if (st == FS_ERROR && s_auto) s_autoNote = "failed: " + err;
  unlock();
  if (st == FS_ERROR) logf("fwup: %s", err.c_str());
  s_state = st;
}

static void job(void *arg) {
  bool install = arg != nullptr;
  mbedtls_platform_set_calloc_free(psCalloc, psFree);
  String ver, err;
  bool ok = true;
  if (!install || s_auto) {   // a check (an auto install checks first, in the same job)
    ok = fetchLatest(ver, err);
    if (ok) {
      lock();
      s_latest = ver;
      s_checkedMs = millis();
      s_err = "";
      unlock();
      bool newer = verCmp(ver.c_str(), FW_VERSION) > 0;
      logf("fwup: latest stable release %s, this unit runs %s%s", ver.c_str(), FW_VERSION, newer ? " (update available)" : "");
      if (s_auto) {
        String note;
        if (!newer) note = "up to date (" + ver + ")";
        else if (ver == s_badVer) note = ver + " is skipped: it did not start after an earlier automatic update";
        else install = true;
        if (!install) {
          lock();
          s_autoNote = note;
          unlock();
        }
      }
    }
  }
  if (ok && install) {
    lock();
    if (s_auto) s_installVer = ver;
    ver = s_installVer;
    unlock();
    s_state = FS_DOWNLOADING;
    logf("fwup: downloading %s%s", assetName(ver).c_str(), s_auto ? " (automatic update)" : "");
    ok = download(ver, err);
  }
  mbedtls_platform_set_calloc_free(inCalloc, psFree);
  if (!ok) {
    freeBuf();
    finish(FS_ERROR, err);
  } else if (install) {
    s_state = FS_FLASH;   // fwupLoop writes it (flash writes stay in the loop task, as the upload's)
  } else {
    finish(FS_IDLE, "");
  }
  vTaskDelete(nullptr);
}

static bool startJob(bool install, bool autoJob, String &err, int &code) {
  if (s_state == FS_CHECKING || s_state == FS_DOWNLOADING || s_state == FS_FLASH || s_state == FS_FLASHING ||
      s_state == FS_REBOOT) {
    err = "an update check or install is already running";
    code = 409;
    return false;
  }
  if (!psramFound()) {
    err = "online update needs PSRAM";
    code = 409;
    return false;
  }
  s_auto = autoJob;
  s_len = s_total = 0;
  s_state = FS_CHECKING;
  if (install && !autoJob) s_state = FS_DOWNLOADING;
  // 8 KB internal stack: the TLS handshake runs here
  if (xTaskCreatePinnedToCore(job, "fwup", 8192, install ? (void *)1 : nullptr, 1, nullptr, 0) != pdPASS) {
    s_state = FS_ERROR;
    err = "cannot start the update task (low memory)";
    code = 503;
    return false;
  }
  return true;
}

// ---- API ----------------------------------------------------------------------

bool fwupBusy() { return s_state == FS_DOWNLOADING || s_state == FS_FLASH || s_state == FS_FLASHING || s_state == FS_REBOOT; }

bool fwupStartCheck(String &err, int &code) { return startJob(false, false, err, code); }

bool fwupStartInstall(const char *ver, bool force, uint16_t confirmS, String &err, int &code) {
  code = 400;
  uint32_t n;
  if (!ver || !verParse(ver, n)) { err = "version must look like 1.3.1"; return false; }
  if (!force) {
    lock();
    String latest = s_latest;
    unlock();
    if (latest.isEmpty()) { err = "check for updates first"; code = 409; return false; }
    if (latest != ver) { err = String("v") + ver + " is not the newest stable release (" + latest + ")"; code = 409; return false; }
    if (verCmp(ver, FW_VERSION) <= 0) { err = String("v") + ver + " is not newer than this firmware (" FW_VERSION ")"; code = 409; return false; }
  }
  if (fwupBusy() || s_state == FS_CHECKING) { err = "an update check or install is already running"; code = 409; return false; }
  if (fwupPendingVerify()) { err = "the running firmware is still on trial (pending verify)"; code = 409; return false; }
  lock();
  s_installVer = ver;
  s_installConfirmS = confirmS;
  unlock();
  return startJob(true, false, err, code);
}

// ---- pending verify ------------------------------------------------------------------------
// With the rollback-capable bootloader (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE, as the core's prebuilt
// bootloader is built) a new image boots in PENDING_VERIFY, and any restart before it is marked
// valid boots the previous image. With a bootloader built without it the image stays NEW at boot;
// it then points the boot partition back at the previous image itself, so a restart (a crash, a
// power cut) still goes back, and points it at itself again once verified (fallback).

enum FvMode : uint8_t { FV_NONE, FV_BOOTLOADER, FV_APP };
static FvMode s_fv = FV_NONE;
static int64_t s_fvDeadlineUs = 0, s_fvHealthyUs = -1;   // esp_timer: rollback due; healthy since (-1: not)
static bool s_fvNeedConfirm = false, s_fvConfirmed = false;
static String s_fvNote;   // the last verify outcome (status "verify_note")
struct __attribute__((packed)) FwvRec { char ver[16]; uint16_t confirmS; };

// Arduino marks a pending image valid at boot unless this says the app does it (esp32-hal-misc.c)
extern "C" bool verifyRollbackLater() { return true; }

bool fwupPendingVerify() { return s_fv != FV_NONE; }

static void fvBegin() {
  FwvRec r;
  size_t len = 0;
  bool rec = mstoreRead(MS_FWV, &r, sizeof(r), &len) && len == sizeof(r);
  const esp_partition_t *run = esp_ota_get_running_partition();
  esp_ota_img_states_t st;
  if (run && esp_ota_get_state_partition(run, &st) == ESP_OK) {
    if (st == ESP_OTA_IMG_PENDING_VERIFY) {
      s_fv = FV_BOOTLOADER;
    } else if (st == ESP_OTA_IMG_NEW) {
      const esp_partition_t *prev = esp_ota_get_next_update_partition(nullptr);
      if (prev && esp_ota_set_boot_partition(prev) == ESP_OK) {
        s_fv = FV_APP;
      } else {
        logf("fwup: new image without a bootloader rollback and no valid previous image to go back to: kept");
        esp_ota_mark_app_valid_cancel_rollback();
      }
    }
  }
  if (s_fv == FV_NONE) {
    if (rec) mstoreErase(MS_FWV);   // left from an install that rolled back
    return;
  }
  r.ver[15] = 0;
  // the version the install named ("*": a web upload, whatever it holds)
  s_fvNeedConfirm = rec && (!strcmp(r.ver, FW_VERSION) || !strcmp(r.ver, "*")) && r.confirmS;
  // 10 minutes at least: a HaLow station can take a few minutes to associate after the restart
  uint32_t window = s_fvNeedConfirm && r.confirmS > 600 ? r.confirmS : 600;
  s_fvDeadlineUs = esp_timer_get_time() + (int64_t)window * 1000000;
  logf("fwup: firmware %s on trial (%s rollback): kept after 60 s healthy%s, else rolled back in %u s", FW_VERSION,
       s_fv == FV_BOOTLOADER ? "bootloader" : "app-level", s_fvNeedConfirm ? " and a confirm" : "", (unsigned)window);
}

// The uplink up (when there is one), the AP serving (when this is an AP); the loop task and with it
// the web server run, or this would not be called
static bool fvHealthy(const char **why) {
  if (configUplinks(cfg) && !netWanUp()) { *why = "uplink down"; return false; }
  if ((cfg.halow.mode == HALOW_AP || cfg.halow.mode == HALOW_MESH_GW) && !netHalowApServing()) { *why = "HaLow AP not serving"; return false; }
  if ((cfg.wifi.mode == WIFI_AP_M || cfg.wifi.mode == WIFI_APSTA_M) && configBoardHasWifi() && !netLanUp(CIF_WIFI)) {
    *why = "Wi-Fi AP not serving";
    return false;
  }
  *why = "";
  return true;
}

static uint32_t fvHealthyS() {
  return s_fvHealthyUs < 0 ? 0 : (uint32_t)((esp_timer_get_time() - s_fvHealthyUs) / 1000000);
}

static void fvKeep() {
  if (s_fv == FV_APP) esp_ota_set_boot_partition(esp_ota_get_running_partition());
  esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
  mstoreErase(MS_FWV);
  s_fvNote = String("kept ") + FW_VERSION + (s_fvNeedConfirm ? " (healthy and confirmed)" : " (healthy for 60 s)");
  logf("fwup: firmware %s verified, kept%s", FW_VERSION, e == ESP_OK ? "" : " (marking it valid failed)");
  s_fv = FV_NONE;
}

static void fvRollback(const char *why) {
  logf("fwup: firmware %s not verified (%s), rolling back to the previous image", FW_VERSION, why);
  mstoreErase(MS_FWV);
  netRestartRecord(RST_FW_ROLLBACK);
  delay(300);
  if (s_fv == FV_BOOTLOADER) {
    esp_err_t e = esp_ota_mark_app_invalid_rollback_and_reboot();   // returns only when it cannot
    logf("fwup: rollback failed (%s): no valid previous image, keeping %s", esp_err_to_name(e), FW_VERSION);
    s_fvNote = "rollback failed, kept";
    esp_ota_mark_app_valid_cancel_rollback();
    s_fv = FV_NONE;
    return;
  }
  esp_restart();   // FV_APP: the boot partition already points at the previous image
}

static void fvLoop() {
  static uint32_t lastMs = 0;
  if (s_fv == FV_NONE || millis() - lastMs < 1000) return;
  lastMs = millis();
  const char *why;
  int64_t now = esp_timer_get_time();
  if (fvHealthy(&why)) {
    if (s_fvHealthyUs < 0) s_fvHealthyUs = now;
  } else {
    s_fvHealthyUs = -1;
  }
  bool healthy60 = fvHealthyS() >= 60;
  if (healthy60 && (!s_fvNeedConfirm || s_fvConfirmed)) {
    fvKeep();
    return;
  }
  if (now >= s_fvDeadlineUs) fvRollback(!healthy60 ? (*why ? why : "not healthy for 60 s yet") : "no confirm (POST /api/fwup/confirm)");
}

void fwupNoteUploadConfirm(uint16_t confirmS) {
  if (!confirmS) { mstoreErase(MS_FWV); return; }
  FwvRec r = {};
  strcpy(r.ver, "*");
  r.confirmS = confirmS;
  mstoreWrite(MS_FWV, &r, sizeof(r));
}

bool fwupConfirm(String &msg, int &code) {
  code = 200;
  if (s_fv == FV_NONE) {
    code = 409;
    msg = String("no firmware is on trial (running ") + FW_VERSION + ")";
    return false;
  }
  s_fvConfirmed = true;
  if (fvHealthyS() >= 60) {
    fvKeep();
    msg = String("kept ") + FW_VERSION;
  } else {
    msg = String("confirmed; ") + FW_VERSION + " is kept once it has been healthy for 60 s";
  }
  return true;
}

String fwupStatusJson() {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "installed", FW_VERSION);
  cJSON_AddStringToObject(o, "board", HLR_BOARD_NAME);
  cJSON_AddStringToObject(o, "state", kStateName[s_state]);
  lock();
  cJSON_AddStringToObject(o, "latest", s_latest.c_str());
  cJSON_AddBoolToObject(o, "newer", s_latest.length() && verCmp(s_latest.c_str(), FW_VERSION) > 0);
  cJSON_AddStringToObject(o, "asset", s_latest.length() ? assetName(s_latest).c_str() : "");
  if (s_checkedMs) cJSON_AddNumberToObject(o, "checked_s", (millis() - s_checkedMs) / 1000);
  else cJSON_AddNullToObject(o, "checked_s");
  cJSON_AddStringToObject(o, "error", s_state == FS_ERROR ? s_err.c_str() : "");
  cJSON_AddStringToObject(o, "installing", fwupBusy() ? s_installVer.c_str() : "");
  cJSON_AddNumberToObject(o, "done", (double)s_len);
  cJSON_AddNumberToObject(o, "total", (double)s_total);
  cJSON *a = cJSON_AddObjectToObject(o, "auto");
  cJSON_AddBoolToObject(a, "on", cfg.sys.autoUpdate);
  cJSON_AddNumberToObject(a, "hour", cfg.sys.updateHour);
  cJSON_AddBoolToObject(a, "clock", time(nullptr) > 1700000000);
  cJSON_AddStringToObject(a, "last", s_autoNote.c_str());
  cJSON_AddStringToObject(a, "skip", s_badVer.c_str());
  unlock();
  // pending verify (docs/MGMT.md §9)
  cJSON_AddBoolToObject(o, "pending_verify", s_fv != FV_NONE);
  int64_t left = s_fv != FV_NONE ? s_fvDeadlineUs - esp_timer_get_time() : 0;
  cJSON_AddNumberToObject(o, "remaining_s", left > 0 ? (double)(left / 1000000) : 0);
  if (s_fv != FV_NONE) {
    cJSON *v = cJSON_AddObjectToObject(o, "verify");
    cJSON_AddStringToObject(v, "rollback", s_fv == FV_BOOTLOADER ? "bootloader" : "app");
    cJSON_AddNumberToObject(v, "healthy_s", fvHealthyS());
    cJSON_AddBoolToObject(v, "confirm", s_fvNeedConfirm);
    cJSON_AddBoolToObject(v, "confirmed", s_fvConfirmed);
  } else {
    cJSON_AddNullToObject(o, "verify");
  }
  cJSON_AddStringToObject(o, "verify_note", s_fvNote.c_str());
  char *s = cJSON_PrintUnformatted(o);
  String r = s ? s : "{}";
  cJSON_free(s);
  cJSON_Delete(o);
  return r;
}

void fwupBegin() {
  s_mx = xSemaphoreCreateMutex();
  fvBegin();
  // Did the last automatic install come up? (its version was noted right before the restart)
  Preferences p;
  if (p.begin("fwup", false)) {
    String tried = p.getString("try", "");
    s_badVer = p.getString("bad", "");
    if (tried.length()) {
      if (tried == FW_VERSION) {
        logf("fwup: automatic update to %s done", FW_VERSION);
        s_autoNote = String("updated to ") + FW_VERSION;
      } else {
        logf("fwup: automatic update to %s did not start (running %s); it is not installed automatically again",
             tried.c_str(), FW_VERSION);
        s_badVer = tried;
        p.putString("bad", tried);
        s_autoNote = tried + " did not start; skipped from now on";
      }
      p.remove("try");
    }
    p.end();
  }
}

static void autoLoop() {
  if (!cfg.sys.autoUpdate || s_state != FS_IDLE && s_state != FS_ERROR) return;
  time_t now = time(nullptr);
  if (now < 1700000000) return;   // no clock yet (NTP)
  struct tm t;
  localtime_r(&now, &t);
  int day = t.tm_year * 400 + t.tm_yday;
  if (t.tm_hour != cfg.sys.updateHour) {
    s_autoMin = -1;
    return;
  }
  if (s_autoMin < 0) {   // entered the window: a random minute spreads the units of one network
    s_autoMin = esp_random() % 45;
    if (day != s_autoDay) s_autoTries = 0;
  }
  if (s_autoRetryAt && (int32_t)(millis() - s_autoRetryAt) < 0) return;
  if (t.tm_min < s_autoMin || (day == s_autoDay && !s_autoRetryAt)) return;
  if (millis() < 120000) return;   // let the uplink settle after a boot
  s_autoDay = day;
  s_autoRetryAt = 0;
  s_autoTries++;
  String err;
  int code;
  logf("fwup: automatic update check");
  startJob(false, true, err, code);
}

void fwupLoop() {
  if (s_state == FS_FLASH) {
    s_state = FS_FLASHING;
    String ver, err;
    lock();
    ver = s_installVer;
    unlock();
    bool ok = otaFlashImage(s_buf, s_len, err);
    freeBuf();
    if (!ok) {
      finish(FS_ERROR, err);
      return;
    }
    if (s_auto) {   // checked at the next boot (fwupBegin)
      Preferences p;
      if (p.begin("fwup", false)) {
        p.putString("try", ver);
        p.end();
      }
    }
    // the new image reads this at its first boot: it waits for POST /api/fwup/confirm as well
    if (s_installConfirmS && !s_auto) {
      FwvRec r = {};
      strncpy(r.ver, ver.c_str(), sizeof(r.ver) - 1);
      r.confirmS = s_installConfirmS;
      mstoreWrite(MS_FWV, &r, sizeof(r));
    } else {
      mstoreErase(MS_FWV);
    }
    logf("fwup: firmware %s written, restarting", ver.c_str());
    s_rebootAt = millis() + 3000;   // the page sees "rebooting" before the unit goes
    if (!s_rebootAt) s_rebootAt = 1;
    s_state = FS_REBOOT;
    return;
  }
  if (s_state == FS_REBOOT) {
    if ((int32_t)(millis() - s_rebootAt) >= 0) netRestart(RST_OTA);
    return;
  }
  fvLoop();
  // an automatic check that failed (no internet yet, BASE restarting) is retried twice, 15 min apart
  if (s_state == FS_ERROR && s_auto && !s_autoRetryAt && s_autoTries < 3) s_autoRetryAt = millis() + 15 * 60000UL;
  if (s_state == FS_ERROR && s_auto && s_autoTries >= 3) s_autoRetryAt = 0;
  autoLoop();
}

String fwupConsole(const String &args) {
  String a = args;
  a.trim();
  String err;
  int code;
  if (a.isEmpty()) return fwupStatusJson();
  if (a == "check") return fwupStartCheck(err, code) ? "OK checking" : "ERR " + err;
  if (a.startsWith("install ")) {
    String v = a.substring(8);
    v.trim();
    bool force = v.endsWith(" force");
    if (force) { v = v.substring(0, v.length() - 6); v.trim(); }
    return fwupStartInstall(v.c_str(), force, 0, err, code) ? "OK installing " + v : "ERR " + err;
  }
  if (a == "confirm") return fwupConfirm(err, code) ? "OK " + err : "ERR " + err;
  return "ERR usage: update [check | install <version> [force] | confirm]";
}
