// HaLow station backend on the Morse Micro API. See halow_morse.h.
//
// Bring-up (what Heltec's HalowClass::init + HalowSTAClass::begin do, minus their
// license check and with every error checked instead of asserted):
//   mmhal_init -> mmwlan_init -> regulatory channel list -> power save off ->
//   mmwlan_boot -> [TX power override] -> mmipal_init -> link callback -> mmwlan_sta_enable
// The STA association args and re-association / retarget live in halow_sta.cpp (shared
// with the Heltec backend); this task is their owner on this backend.
// The event loop / tcpip thread are created by netmgr (Network.begin()) before this runs.
//
// This translation unit is empty unless the firmware is built with HLR_HALOW_MORSE=1.
#if HLR_HALOW_MORSE
#include "halow_if.h"
#include <esp_system.h>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <lwip/tcpip.h>
#include <lwip/netif.h>
#include <lwip/dns.h>
#include "mmhal.h"
#include "logbuf.h"
#include "memguard.h"
#include "halow_sta.h"

#ifndef HLR_HALOW_SUBBANDS
#define HLR_HALOW_SUBBANDS 1   // 0: mmwlan_set_subbands_enabled(false) (fallback for some BCFs)
#endif

HalowMorseClass HalowM;

// ---------------------------------------------------------------------------
// State shared between the halow task and the getters
// ---------------------------------------------------------------------------

static volatile HalowMorseClass::State s_state = HalowMorseClass::IDLE;
static volatile wl_status_t s_status = WL_STOPPED;
static const char *s_error = "";           // static strings only
static char s_errBuf[96];
static uint32_t s_startMs = 0;
static HalowMorseParams s_p;
static HlrHalowEventCb s_cb = nullptr;
static TaskHandle_t s_task = nullptr;
static QueueHandle_t s_q = nullptr;
static SemaphoreHandle_t s_done = nullptr;
static const struct mmwlan_s1g_channel_list *s_chanList = nullptr;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
  struct netif *nif;
  uint8_t mac[6];
  bool macOk;
  uint32_t ip;
  uint32_t dns[2];
  uint8_t bssid[6];
  bool bssidOk;
  bool statsOk;
  int16_t rssi;
  int8_t noise;
  uint8_t bw;
  uint32_t freqHz;
} s_snap;

static char s_verLib[MMWLAN_MORSELIB_VERSION_MAXLEN], s_verFw[MMWLAN_FW_VERSION_MAXLEN],
    s_verChip[MMWLAN_CHIP_ID_STRING_MAXLEN];
static bool s_verOk = false;
static char s_bcfDesc[MMWLAN_BCF_BOARD_DESC_MAXLEN + 1], s_bcfVer[MMWLAN_BCF_BUILD_VERSION_MAXLEN + 1];
static bool s_bcfOk = false;

// ---------------------------------------------------------------------------
// Bring-up guard (RTC memory, survives every reset except power-on)
//
// Armed from just before mmhal_init until the first association, or 45 s after
// mmwlan_sta_enable, or a clean bring-up failure. A reset of any kind while it is
// armed counts: MMOSAL asserts restart through esp_restart(), so they would slip
// past a "panic only" counter. After 3 such resets in a row HaLow is skipped for
// one boot (state PAUSED, chip held in reset) so the web UI / console stay usable.
// ---------------------------------------------------------------------------

struct HalowRtc {
  uint32_t magic, armed, fails, check;
};
RTC_NOINIT_ATTR static HalowRtc s_rtc;
static const uint32_t RTC_MAGIC = 0x484C5731u;   // "HLW1"
static const uint32_t GUARD_MAX_FAILS = 3;
static const uint32_t GUARD_DISARM_MS = 45000;

static uint32_t rtcSealOf(const HalowRtc &r) { return r.magic ^ r.armed ^ (r.fails << 8) ^ 0xA5C3E1F0u; }
static void rtcSeal() { s_rtc.check = rtcSealOf(s_rtc); }
static void guardArm(bool on) {
  s_rtc.armed = on ? 1 : 0;
  rtcSeal();
}

// ---------------------------------------------------------------------------
// Events: driver callbacks only queue a message; the halow task handles them
// ---------------------------------------------------------------------------

enum : uint32_t { MSG_STA = 1, MSG_LINK = 2, MSG_SCAN = 3, MSG_REASSOC = 4, MSG_TARGET = 5 };
static inline uint32_t msg(uint32_t type, uint32_t val) { return (type << 24) | (val & 0xFFFFFF); }
// at most one request of each kind waits in the queue, so requests cannot crowd out driver events
static volatile bool s_reassocQueued = false, s_targetQueued = false;
// the last queued re-association could not enable the station (halow_sta.cpp then retries
// every 10 s); netmgr's watchdog takes this and restarts instead of waiting
static volatile bool s_reassocFailed = false;

// morse thread: must not block or call mmwlan
static void staCb(enum mmwlan_sta_state st) {
  uint32_t m = msg(MSG_STA, (uint32_t)st);
  xQueueSend(s_q, &m, 0);
}

// tcpip thread: capture the DNS servers DHCP just set, before anything else can
// overwrite lwIP's global DNS list (netmgr points it at the upstream later)
static void linkCb(const struct mmipal_link_status *ls) {
  bool up = ls->link_state == MMIPAL_LINK_UP;
  if (up) {
    uint32_t d[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
      const ip_addr_t *a = dns_getserver(i);
      if (a && IP_IS_V4(a)) d[i] = ip4_addr_get_u32(ip_2_ip4(a));
    }
    portENTER_CRITICAL(&s_mux);
    s_snap.dns[0] = d[0];
    s_snap.dns[1] = d[1];
    portEXIT_CRITICAL(&s_mux);
  }
  uint32_t m = msg(MSG_LINK, up ? 1 : 0);
  xQueueSend(s_q, &m, 0);
}

// ---------------------------------------------------------------------------
// Scan (requested by the loop task, run by the halow task)
// ---------------------------------------------------------------------------

static const int SCAN_MAX = 32;
static HalowScanEntry s_scan[SCAN_MAX];
static int s_scanN = 0;
static volatile uint32_t s_scanGen = 0;
static volatile int s_scanState = 0;   // 0 idle, 1 running, 2 done ok, 3 terminated, 4 request failed
static SemaphoreHandle_t s_scanSem = nullptr;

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

// morse thread: copy only, never block
static void scanRxCb(const struct mmwlan_scan_result *r, void *arg) {
  if ((uint32_t)(uintptr_t)arg != s_scanGen) return;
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
  portENTER_CRITICAL(&s_mux);
  int k = 0;
  for (; k < s_scanN; k++)
    if (!memcmp(s_scan[k].bssid, e.bssid, 6)) break;
  if (k < s_scanN) {
    if (e.rssi > s_scan[k].rssi) s_scan[k] = e;
  } else if (s_scanN < SCAN_MAX) {
    s_scan[s_scanN++] = e;
  }
  portEXIT_CRITICAL(&s_mux);
}

static void scanDoneCb(enum mmwlan_scan_state st, void *arg) {
  if ((uint32_t)(uintptr_t)arg != s_scanGen) return;   // a scan the caller gave up on
  s_scanState = st == MMWLAN_SCAN_SUCCESSFUL ? 2 : 3;
  xSemaphoreGive(s_scanSem);
}

static void startScan() {
  portENTER_CRITICAL(&s_mux);
  s_scanN = 0;
  portEXIT_CRITICAL(&s_mux);
  struct mmwlan_scan_req req = MMWLAN_SCAN_REQ_INIT;
  req.scan_rx_cb = scanRxCb;
  req.scan_complete_cb = scanDoneCb;
  req.scan_cb_arg = (void *)(uintptr_t)s_scanGen;
  enum mmwlan_status st = mmwlan_scan_request(&req);
  if (st != MMWLAN_SUCCESS) {
    s_scanState = 4;
    xSemaphoreGive(s_scanSem);
  }
}

// ---------------------------------------------------------------------------
// halow task
// ---------------------------------------------------------------------------

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void fail(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s_errBuf, sizeof(s_errBuf), fmt, ap);
  va_end(ap);
  s_error = s_errBuf;
  s_state = HalowMorseClass::FAILED;
  guardArm(false);   // a clean, deterministic error is not a crash
  logf("halow: bring-up FAILED: %s", s_errBuf);
}

static void ipStr(IPAddress a, mmipal_ip_addr_t out) { strlcpy(out, a.toString().c_str(), sizeof(mmipal_ip_addr_t)); }

static SemaphoreHandle_t s_nifSem = nullptr;
static void findNetifCb(void *) {   // tcpip thread: netif_list is only safe to walk here
  struct netif *found = nullptr;
  for (struct netif *n = netif_list; n; n = n->next)
    if (n->name[0] == 'M' && n->name[1] == 'M') { found = n; break; }
  portENTER_CRITICAL(&s_mux);
  s_snap.nif = found;
  portEXIT_CRITICAL(&s_mux);
  xSemaphoreGive(s_nifSem);
}

static void refreshSnapshot() {
  uint8_t mac[6];
  bool macOk = mmwlan_get_vif_mac_addr(MMWLAN_VIF_STA, mac) == MMWLAN_SUCCESS;
  bool conn = s_status == WL_CONNECTED;
  uint32_t ip = 0;
  uint8_t bssid[6] = {0};
  bool bssidOk = false, statsOk = false;
  struct mmipal_sta_rssi r = {};
  if (conn) {
    struct mmipal_ip_config c = MMIPAL_IP_CONFIG_DEFAULT;
    IPAddress a;
    if (mmipal_get_ip_config(&c) == MMIPAL_SUCCESS && a.fromString(c.ip_addr)) ip = (uint32_t)a;
    bssidOk = mmwlan_get_bssid(bssid) == MMWLAN_SUCCESS;
    if (bssidOk) statsOk = mmipal_get_sta_rssi(bssid, &r) == MMIPAL_SUCCESS;
    if (!statsOk) {
      int32_t v = mmwlan_get_rssi();
      r.rssi = v == INT32_MIN ? 0 : (int16_t)v;
    }
  }
  portENTER_CRITICAL(&s_mux);
  if (macOk) memcpy(s_snap.mac, mac, 6);
  s_snap.macOk = s_snap.macOk || macOk;
  s_snap.ip = ip;
  memcpy(s_snap.bssid, bssid, 6);
  s_snap.bssidOk = bssidOk;
  s_snap.statsOk = statsOk;
  s_snap.rssi = r.rssi;
  s_snap.noise = r.noise_dbm;
  s_snap.bw = r.bw_mhz;
  s_snap.freqHz = (uint32_t)r.freq_100khz * 100000u;
  portEXIT_CRITICAL(&s_mux);
}

static bool bringUp() {
  const HalowMorseParams &p = s_p;
  guardArm(true);
  // SAE / DRBG randomness comes from esp_random(): netBegin() has already turned on the
  // SAR-ADC entropy source (entropyBegin in netmgr.cpp), which keeps it a true RNG with
  // the 2.4 GHz radio off.
  HEAPWATCH("before mmhal_init");
  mmhal_init();
  mmwlan_init();
  HEAPWATCH("after mmwlan_init");

  s_chanList = mmwlan_lookup_regulatory_domain(get_regulatory_db(), p.region);
  if (!s_chanList) { fail("region %s is not in the regulatory database", p.region); return false; }
  enum mmwlan_status st = mmwlan_set_channel_list(s_chanList);
  if (st != MMWLAN_SUCCESS) { fail("mmwlan_set_channel_list failed (status %d)", (int)st); return false; }
  halowStaSetChannelList(s_chanList);
  // WAKE / BUSY are not fitted on the XIAO module: with power save on the driver stalls.
  // Off on every Morse build (a router wants it off anyway).
  enum mmwlan_status ps = mmwlan_set_power_save_mode(MMWLAN_PS_DISABLED);
#if HLR_HALOW_SUBBANDS == 0
  st = mmwlan_set_subbands_enabled(false);
  logf("halow: sub-bands disabled (%s)", st == MMWLAN_SUCCESS ? "ok" : "not applied");
#endif

  struct mmwlan_boot_args boot = MMWLAN_BOOT_ARGS_INIT;
  st = mmwlan_boot(&boot);
  HEAPWATCH("after mmwlan_boot");
  if (st != MMWLAN_SUCCESS) {
    fail("MM6108 boot failed (status %d): check module power (5 V for the PA on the XIAO), wiring, BCF", (int)st);
    return false;
  }
  enum mmwlan_status ps2 = mmwlan_set_power_save_mode(MMWLAN_PS_DISABLED);
  memguardHalowUp();
  struct mmwlan_version v;
  memset(&v, 0, sizeof(v));
  if (mmwlan_get_version(&v) == MMWLAN_SUCCESS) {
    strlcpy(s_verLib, v.morselib_version, sizeof(s_verLib));
    strlcpy(s_verFw, v.morse_fw_version, sizeof(s_verFw));
    strlcpy(s_verChip, v.morse_chip_id_string, sizeof(s_verChip));
    s_verOk = true;
  }
  struct mmwlan_bcf_metadata m;
  memset(&m, 0, sizeof(m));
  if (mmwlan_get_bcf_metadata(&m) == MMWLAN_SUCCESS) {
    strlcpy(s_bcfDesc, m.board_desc, sizeof(s_bcfDesc));
    strlcpy(s_bcfVer, m.build_version, sizeof(s_bcfVer));
    s_bcfOk = true;
  }
  logf("halow: morse %s fw %s chip %s, BCF '%s' %s, power save %s", s_verLib, s_verFw, s_verChip, s_bcfDesc, s_bcfVer,
       ps == MMWLAN_SUCCESS || ps2 == MMWLAN_SUCCESS ? "off" : "NOT disabled");

  if (p.txPowerDbm) {
    // can only lower the power below the regulatory maximum
    enum mmwlan_status tp = mmwlan_override_max_tx_power(p.txPowerDbm);
    logf("halow: max TX power %u dBm (%s)", p.txPowerDbm, tp == MMWLAN_SUCCESS ? "ok" : "not applied");
  }

  struct mmipal_init_args a = MMIPAL_INIT_ARGS_DEFAULT;
  a.mode = p.dhcp ? MMIPAL_DHCP : MMIPAL_STATIC;
  if (!p.dhcp) {
    ipStr(p.ip, a.ip_addr);
    ipStr(p.mask, a.netmask);
    ipStr(p.gw, a.gateway_addr);
  }
  a.ip6_mode = MMIPAL_IP6_DISABLED;   // the router is IPv4-only (Heltec's wrapper autoconfigures IPv6)
  enum mmipal_status is = mmipal_init(&a);
  HEAPWATCH("after mmipal_init");
  if (is != MMIPAL_SUCCESS) { fail("mmipal_init failed (status %d)", (int)is); return false; }
  if (!p.dhcp) {
    mmipal_ip_addr_t d;
    ipStr(p.dns1, d);
    mmipal_set_dns_server(0, d);
    if ((uint32_t)p.dns2) {
      ipStr(p.dns2, d);
      mmipal_set_dns_server(1, d);
    }
  }
  mmipal_set_link_status_callback(linkCb);
  s_nifSem = xSemaphoreCreateBinary();
  if (s_nifSem && tcpip_callback(findNetifCb, nullptr) == ERR_OK) xSemaphoreTake(s_nifSem, pdMS_TO_TICKS(2000));
  if (!s_snap.nif) logf("halow: warning: MM netif not found after mmipal_init");

  s_status = WL_DISCONNECTED;
  st = halowStaStart(p.ssid, p.pass, nullptr, staCb);
  memset(s_p.pass, 0, sizeof(s_p.pass));   // halow_sta keeps the one copy re-association needs
  if (st != MMWLAN_SUCCESS) {
    s_status = WL_STOPPED;
    fail("mmwlan_sta_enable failed (status %d)", (int)st);
    return false;
  }
  HEAPWATCH("after sta_enable");
  refreshSnapshot();
  s_state = HalowMorseClass::RUNNING;
  return true;
}

static void halowTask(void *) {
  bool ok = bringUp();
  uint32_t disarmAt = ok ? millis() + GUARD_DISARM_MS : 0;
  if (!disarmAt && ok) disarmAt = 1;
  xSemaphoreGive(s_done);
  if (!ok) {
    vTaskDelete(nullptr);
    return;
  }
  for (;;) {
    uint32_t m;
    if (xQueueReceive(s_q, &m, pdMS_TO_TICKS(2000)) == pdTRUE) {
      uint32_t type = m >> 24, val = m & 0xFFFFFF;
      int ev = -1;
      if (type == MSG_STA) {
        switch ((enum mmwlan_sta_state)val) {
          case MMWLAN_STA_CONNECTING: ev = HLR_HEV_STA_CONNECTING; break;
          case MMWLAN_STA_CONNECTED:
            s_status = WL_IDLE_STATUS;
            ev = HLR_HEV_STA_CONNECTED;
            if (disarmAt) { guardArm(false); disarmAt = 0; }
            break;
          case MMWLAN_STA_DISABLED:
            s_status = WL_DISCONNECTED;
            ev = HLR_HEV_STA_DISCONNECTED;
            break;
        }
      } else if (type == MSG_LINK) {
        // link down only demotes "connected": after STA_DISABLED (e.g. while re-associating)
        // it must not make the station look associated again
        if (val) s_status = WL_CONNECTED;
        else if (s_status == WL_CONNECTED) s_status = WL_IDLE_STATUS;
        ev = val ? HLR_HEV_GOT_IP : HLR_HEV_LOST_IP;
      } else if (type == MSG_SCAN) {
        startScan();
      } else if (type == MSG_REASSOC || type == MSG_TARGET) {
        if (type == MSG_REASSOC) s_reassocQueued = false;
        else s_targetQueued = false;
        // a reset inside the driver calls counts toward the bring-up guard (3 in a row -> PAUSED)
        bool arm = !disarmAt;
        if (arm) guardArm(true);
        if (type == MSG_REASSOC) s_reassocFailed = halowStaReassociate("watchdog") != MMWLAN_SUCCESS;
        else halowStaApplyTarget();
        if (arm) guardArm(false);
      }
      if (ev >= 0) {
        HEAPWATCH(HalowM.eventName((HlrHalowEvent)ev));
        refreshSnapshot();
        if (s_cb) s_cb((HlrHalowEvent)ev);
      }
      if (type == MSG_STA) halowStaService();   // association change (BSSID read right after CONNECTED)
    } else {
      refreshSnapshot();
      halowStaService();   // enable retries, a BSSID that was not readable yet
    }
    if (disarmAt && (int32_t)(millis() - disarmAt) >= 0) {
      guardArm(false);
      disarmAt = 0;
    }
  }
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

void HalowMorseClass::beginSta(const HalowMorseParams &p, HlrHalowEventCb cb, uint32_t waitMs) {
  if (s_state != IDLE) return;
  // bring-up guard
  bool valid = s_rtc.magic == RTC_MAGIC && s_rtc.check == rtcSealOf(s_rtc) && s_rtc.armed <= 1 &&
               s_rtc.fails <= GUARD_MAX_FAILS;
  if (!valid || esp_reset_reason() == ESP_RST_POWERON) {
    memset(&s_rtc, 0, sizeof(s_rtc));
    s_rtc.magic = RTC_MAGIC;
  }
  s_rtc.fails = s_rtc.armed ? s_rtc.fails + 1 : 0;
  s_rtc.armed = 0;
  if (s_rtc.fails >= GUARD_MAX_FAILS) {
    s_rtc.fails = 0;
    rtcSeal();
    s_state = PAUSED;
    s_error = "safe mode: 3 resets in a row during HaLow bring-up; HaLow paused until the next reset";
    pinMode(CONFIG_MM_RESET_N, OUTPUT);   // hold the MM6108 in reset
    digitalWrite(CONFIG_MM_RESET_N, LOW);
    logf("halow: %s", s_error);
    return;
  }
  if (s_rtc.fails) logf("halow: %u reset(s) in a row during HaLow bring-up", (unsigned)s_rtc.fails);
  rtcSeal();

  s_p = p;
  s_cb = cb;
  s_q = xQueueCreate(16, sizeof(uint32_t));
  s_done = xSemaphoreCreateBinary();
  s_scanSem = xSemaphoreCreateBinary();
  if (!s_q || !s_done || !s_scanSem) {
    s_state = FAILED;
    s_error = "out of memory";
    return;
  }
  s_startMs = millis();
  s_state = STARTING;
  if (xTaskCreatePinnedToCore(halowTask, "halow", 8192, nullptr, 5, &s_task, 1) != pdPASS) {
    s_state = FAILED;
    s_error = "cannot start the halow task";
    return;
  }
  xSemaphoreTake(s_done, pdMS_TO_TICKS(waitMs));
}

HalowMorseClass::State HalowMorseClass::state() const { return s_state; }

const char *HalowMorseClass::stateName() const {
  switch (s_state) {
    case PAUSED: return "paused";
    case STARTING: return "starting";
    case RUNNING: return "running";
    case FAILED: return "failed";
    default: return "idle";
  }
}

const char *HalowMorseClass::error() const { return s_error; }

uint32_t HalowMorseClass::startingForMs() const {
  if (s_state != STARTING) return 0;
  uint32_t d = millis() - s_startMs;
  return d ? d : 1;
}

wl_status_t HalowMorseClass::status() { return s_state == RUNNING ? (wl_status_t)s_status : WL_STOPPED; }

struct netif *HalowMorseClass::netif() {
  portENTER_CRITICAL(&s_mux);
  struct netif *n = s_snap.nif;
  portEXIT_CRITICAL(&s_mux);
  return n;
}

IPAddress HalowMorseClass::localIP() {
  if (status() != WL_CONNECTED) return IPAddress();
  portENTER_CRITICAL(&s_mux);
  uint32_t ip = s_snap.ip;
  portEXIT_CRITICAL(&s_mux);
  return IPAddress(ip);
}

IPAddress HalowMorseClass::dnsIP(uint8_t n) {
  if (status() != WL_CONNECTED || n > 1) return IPAddress();
  portENTER_CRITICAL(&s_mux);
  uint32_t d = s_snap.dns[n];
  portEXIT_CRITICAL(&s_mux);
  return IPAddress(d);
}

String HalowMorseClass::macAddress() {
  uint8_t m[6];
  portENTER_CRITICAL(&s_mux);
  memcpy(m, s_snap.mac, 6);
  portEXIT_CRITICAL(&s_mux);
  char b[18];
  snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(b);
}

uint8_t *HalowMorseClass::BSSID(uint8_t *buf) {
  if (!buf || status() != WL_CONNECTED) return nullptr;
  portENTER_CRITICAL(&s_mux);
  bool ok = s_snap.bssidOk;
  memcpy(buf, s_snap.bssid, 6);
  portEXIT_CRITICAL(&s_mux);
  return ok ? buf : nullptr;
}

String HalowMorseClass::BSSIDstr() {
  uint8_t b[6];
  if (!BSSID(b)) return String();
  char s[18];
  snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
  return String(s);
}

int8_t HalowMorseClass::RSSI() {
  if (status() != WL_CONNECTED) return 0;
  portENTER_CRITICAL(&s_mux);
  int16_t r = s_snap.rssi;
  portEXIT_CRITICAL(&s_mux);
  return (int8_t)constrain(r, -128, 0);
}

bool HalowMorseClass::linkStats(int16_t &rssi, int8_t &noise, uint8_t &bw, uint32_t &freqHz) {
  if (status() != WL_CONNECTED) return false;
  portENTER_CRITICAL(&s_mux);
  bool ok = s_snap.statsOk;
  rssi = s_snap.rssi;
  noise = s_snap.noise;
  bw = s_snap.bw;
  freqHz = s_snap.freqHz;
  portEXIT_CRITICAL(&s_mux);
  return ok;
}

bool HalowMorseClass::version(String &morselib, String &fw, String &chip) {
  if (!s_verOk) return false;
  morselib = s_verLib;
  fw = s_verFw;
  chip = s_verChip;
  return true;
}

bool HalowMorseClass::bcf(String &boardDesc, String &buildVer) {
  if (!s_bcfOk) return false;
  boardDesc = s_bcfDesc;
  buildVer = s_bcfVer;
  return true;
}

const char *HalowMorseClass::eventName(HlrHalowEvent ev) {
  switch (ev) {
    case HLR_HEV_STA_CONNECTING: return "STA_CONNECTING";
    case HLR_HEV_STA_CONNECTED: return "STA_CONNECTED";
    case HLR_HEV_STA_DISCONNECTED: return "STA_DISCONNECTED";
    case HLR_HEV_GOT_IP: return "GOT_IP";
    case HLR_HEV_LOST_IP: return "LOST_IP";
  }
  return "UNKNOWN";
}

int HalowMorseClass::scan(HalowScanEntry *out, int max, uint32_t timeoutMs, String &err) {
  if (s_state != RUNNING) { err = "HaLow is not running"; return -1; }
  xSemaphoreTake(s_scanSem, 0);   // drop a late completion of an abandoned scan
  s_scanGen = s_scanGen + 1;
  s_scanState = 1;
  uint32_t m = msg(MSG_SCAN, 0);
  if (xQueueSend(s_q, &m, pdMS_TO_TICKS(1000)) != pdTRUE) { err = "HaLow task busy, try again"; return -1; }
  if (xSemaphoreTake(s_scanSem, pdMS_TO_TICKS(timeoutMs + 5000)) != pdTRUE) {
    s_scanGen = s_scanGen + 1;   // ignore whatever this scan still reports
    err = "scan timed out";
    return -1;
  }
  int st = s_scanState;
  int n = 0;
  portENTER_CRITICAL(&s_mux);
  n = s_scanN < max ? s_scanN : max;
  memcpy(out, s_scan, sizeof(HalowScanEntry) * n);
  portEXIT_CRITICAL(&s_mux);
  if (st == 4) { err = "scan request rejected by the driver"; return -1; }
  if (st == 3 && n == 0) { err = "scan rejected (radio busy, try again)"; return -1; }
  return n;
}

static bool postRequest(volatile bool &queued, uint32_t type) {
  if (s_state != HalowMorseClass::RUNNING) return false;
  if (queued) return true;
  queued = true;
  uint32_t m = msg(type, 0);
  if (xQueueSend(s_q, &m, 0) != pdTRUE) {
    queued = false;
    return false;
  }
  return true;
}

bool HalowMorseClass::reassociate() { return postRequest(s_reassocQueued, MSG_REASSOC); }

bool HalowMorseClass::takeReassocFailed() {
  bool f = s_reassocFailed;
  s_reassocFailed = false;
  return f;
}

bool HalowMorseClass::retarget(const uint8_t bssid[6]) {
  halowStaSetTarget(bssid);
  return postRequest(s_targetQueued, MSG_TARGET);
}

void HalowMorseClass::testArmGuardAndRestart() {
  if (s_rtc.magic != RTC_MAGIC) {
    memset(&s_rtc, 0, sizeof(s_rtc));
    s_rtc.magic = RTC_MAGIC;
  }
  guardArm(true);
  logf("halow: test: bring-up guard armed, restarting");
  delay(200);
  esp_restart();
}

#endif  // HLR_HALOW_MORSE
