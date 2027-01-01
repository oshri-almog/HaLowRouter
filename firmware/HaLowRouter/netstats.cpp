// Traffic and CPU-load counters (see netstats.h).
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include "netstats.h"
#include "netmgr.h"
#include "cJSON.h"
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/tcpip.h>
#include <netif/ethernet.h>
#include <driver/gptimer.h>
#include <esp_heap_caps.h>
#include <freertos/task.h>

// ------------------------------------------------------------------ traffic
// One slot per netif that has carried a frame. Written by the tcpip thread (lwIP's core), read by
// the loop task: 64-bit counters behind a spinlock, held for a few instructions per frame.
struct NsSlot {
  struct netif *nif;
  uint64_t rx, tx;
  int8_t kind;        // NsKind of this netif (-1 = not one of ours), set by the mapping callback
  bool wan;           // this netif is the active WAN uplink
};
static const int NS_SLOTS = 10;
static NsSlot *s_slot = nullptr;   // NS_SLOTS entries in PSRAM (netstatsBegin); frames before that are not counted
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static inline void count(struct netif *n, uint32_t bytes, bool tx) {
  if (!n || !s_slot) return;
  portENTER_CRITICAL_SAFE(&s_mux);
  int free = -1;
  for (int i = 0; i < NS_SLOTS; i++) {
    if (s_slot[i].nif == n) { (tx ? s_slot[i].tx : s_slot[i].rx) += bytes; portEXIT_CRITICAL_SAFE(&s_mux); return; }
    if (!s_slot[i].nif && free < 0) free = i;
  }
  if (free >= 0) {
    s_slot[free].nif = n;
    s_slot[free].rx = tx ? 0 : bytes;
    s_slot[free].tx = tx ? bytes : 0;
    s_slot[free].kind = -1;
    s_slot[free].wan = false;
  }
  portEXIT_CRITICAL_SAFE(&s_mux);
}

extern "C" err_t __real_ethernet_input(struct pbuf *p, struct netif *netif);
extern "C" err_t __wrap_ethernet_input(struct pbuf *p, struct netif *netif) {
  if (p && netWifiBlockedFrame(netif, p)) {   // wifi.blocked
    pbuf_free(p);
    return ERR_OK;
  }
  if (p) count(netif, p->tot_len, false);
  return __real_ethernet_input(p, netif);
}
extern "C" err_t __real_ethernet_output(struct netif *netif, struct pbuf *p, const struct eth_addr *src,
                                        const struct eth_addr *dst, u16_t eth_type);
extern "C" err_t __wrap_ethernet_output(struct netif *netif, struct pbuf *p, const struct eth_addr *src,
                                        const struct eth_addr *dst, u16_t eth_type) {
  if (p) count(netif, p->tot_len + SIZEOF_ETH_HDR, true);
  return __real_ethernet_output(netif, p, src, dst, eth_type);
}

// tcpip thread: which interface each counted netif belongs to (netifs come and go as interfaces
// restart; a slot whose netif is no longer any interface's is freed, keeping its bytes in the kind)
static uint64_t s_gone[NS_KINDS][2];   // bytes of freed slots, per kind (loop-task copy below)
static volatile bool s_mapBusy = false;
static void mapCb(void *) {
  if (!s_slot) { s_mapBusy = false; return; }
  struct netif *up[5] = {nullptr, netUplinkNetif(WAN_ETH), netUplinkNetif(WAN_WIFI), netUplinkNetif(WAN_HALOW), netUplinkNetif(WAN_USB)};
  struct netif *lan[4] = {netLanNetif(0), netLanNetif(1), netLanNetif(2), netLanNetif(3)};   // eth, wifi, halow, usb
  static const int8_t upKind[5] = {-1, NS_ETH, NS_WIFI, NS_HALOW, NS_USB};
  static const int8_t lanKind[4] = {NS_ETH, NS_WIFI, NS_HALOW, NS_USB};
  struct netif *wan = up[netActiveWan() <= WAN_USB ? netActiveWan() : 0];
  portENTER_CRITICAL_SAFE(&s_mux);
  for (int i = 0; i < NS_SLOTS; i++) {
    NsSlot &s = s_slot[i];
    if (!s.nif) continue;
    int8_t k = -1;
    for (int w = 1; w < 5 && k < 0; w++) if (up[w] == s.nif) k = upKind[w];
    for (int l = 0; l < 4 && k < 0; l++) if (lan[l] == s.nif) k = lanKind[l];
    bool alive = false;
    for (struct netif *n = netif_list; n && !alive; n = n->next) alive = n == s.nif;
    if (!alive) {   // the netif was removed: keep its bytes, free the slot
      if (s.kind >= 0) { s_gone[s.kind][0] += s.rx; s_gone[s.kind][1] += s.tx; }
      s.nif = nullptr;
      continue;
    }
    if (k >= 0) s.kind = k;   // a LAN without its host (USB) is unmapped for a while: keep counting it as its kind
    s.wan = wan && s.nif == wan;
  }
  portEXIT_CRITICAL_SAFE(&s_mux);
  s_mapBusy = false;
}

// loop task: totals and smoothed rates per kind
static uint64_t s_tot[NS_KINDS][2], s_prev[NS_KINDS][2];
static float s_rate[NS_KINDS][2];
static uint32_t s_lastMs = 0;
static uint64_t s_wanBase[2];   // WAN: the active uplink's bytes are summed per second (the uplink can change)
static struct netif *s_wanNif = nullptr;
static bool s_rateInit = false;

static void sample() {
  uint64_t t[NS_KINDS][2] = {};
  uint64_t wanNow[2] = {0, 0};
  struct netif *wanN = nullptr;
  if (!s_slot) return;
  portENTER_CRITICAL(&s_mux);
  for (int k = 0; k < NS_KINDS; k++) { t[k][0] = s_gone[k][0]; t[k][1] = s_gone[k][1]; }
  for (int i = 0; i < NS_SLOTS; i++) {
    const NsSlot &s = s_slot[i];
    if (!s.nif || s.kind < 0) continue;
    t[s.kind][0] += s.rx;
    t[s.kind][1] += s.tx;
    if (s.wan) { wanNow[0] = s.rx; wanNow[1] = s.tx; wanN = s.nif; }
  }
  portEXIT_CRITICAL(&s_mux);
  uint32_t now = millis();
  float dt = s_lastMs ? (now - s_lastMs) / 1000.0f : 0;
  for (int k = 0; k < NS_WAN; k++)
    for (int d = 0; d < 2; d++) {
      uint64_t delta = t[k][d] >= s_prev[k][d] ? t[k][d] - s_prev[k][d] : 0;
      if (dt > 0.2f && s_rateInit) s_rate[k][d] = s_rate[k][d] * 0.5f + (delta / dt) * 0.5f;
      s_prev[k][d] = t[k][d];
      s_tot[k][d] = t[k][d];
    }
  // WAN: the active uplink netif's counters; a change of uplink restarts the rate from the new one
  bool sameWan = wanN && wanN == s_wanNif;
  s_wanNif = wanN;
  for (int d = 0; d < 2; d++) {
    uint64_t delta = sameWan && wanNow[d] >= s_wanBase[d] ? wanNow[d] - s_wanBase[d] : 0;
    if (!wanN) s_rate[NS_WAN][d] = 0;
    else if (dt > 0.2f && s_rateInit) {
      s_rate[NS_WAN][d] = s_rate[NS_WAN][d] * 0.5f + (delta / dt) * 0.5f;
      s_tot[NS_WAN][d] += delta;
    }
    s_wanBase[d] = wanNow[d];
  }
  s_rateInit = true;
  s_lastMs = now;
}

uint64_t netstatsBytes(NsKind k, bool tx) { return k < NS_KINDS ? s_tot[k][tx] : 0; }
uint32_t netstatsRate(NsKind k, bool tx) { return k < NS_KINDS ? (uint32_t)s_rate[k][tx] : 0; }

// ------------------------------------------------------------------ CPU load
// Sampled: a hardware timer interrupt about 1000 times a second checks, for each core, whether
// that core is running its idle task. The share of samples that find it busy is its load. (The
// IDF's run-time statistics are not compiled in; counting idle-hook calls overshoots, since every
// interrupt wakes the idle loop.)
static gptimer_handle_t s_cpuTimer = nullptr;
static TaskHandle_t s_idleTask[2] = {nullptr, nullptr};
static volatile uint32_t s_samp[2], s_busy[2];
static uint32_t s_sampPrev[2], s_busyPrev[2];
static int s_load[2] = {-1, -1};

static bool IRAM_ATTR cpuSampleIsr(gptimer_handle_t, const gptimer_alarm_event_data_t *, void *) {
  for (int c = 0; c < portNUM_PROCESSORS && c < 2; c++) {
    s_samp[c] = s_samp[c] + 1;
    if (xTaskGetCurrentTaskHandleForCPU(c) != s_idleTask[c]) s_busy[c] = s_busy[c] + 1;
  }
  return false;
}

static void cpuSample() {
  for (int c = 0; c < portNUM_PROCESSORS && c < 2; c++) {
    uint32_t n = s_samp[c] - s_sampPrev[c], b = s_busy[c] - s_busyPrev[c];
    s_sampPrev[c] = s_samp[c];
    s_busyPrev[c] = s_busy[c];
    if (n < 100) continue;   // the timer is not running (or the first second)
    int l = (int)((b * 100 + n / 2) / n);
    s_load[c] = s_load[c] < 0 ? l : (s_load[c] + l + 1) / 2;
  }
}

static void cpuBegin() {
  for (int c = 0; c < portNUM_PROCESSORS && c < 2; c++) s_idleTask[c] = xTaskGetIdleTaskHandleForCPU(c);
  gptimer_config_t tc = {};
  tc.clk_src = GPTIMER_CLK_SRC_DEFAULT;
  tc.direction = GPTIMER_COUNT_UP;
  tc.resolution_hz = 1000000;
  if (gptimer_new_timer(&tc, &s_cpuTimer) != ESP_OK) { s_cpuTimer = nullptr; return; }
  gptimer_event_callbacks_t cb = {};
  cb.on_alarm = cpuSampleIsr;
  gptimer_alarm_config_t al = {};
  al.alarm_count = 997;   // ~1003 Hz: not a multiple of the 1 kHz tick, so samples drift across it
  al.reload_count = 0;
  al.flags.auto_reload_on_alarm = true;
  if (gptimer_register_event_callbacks(s_cpuTimer, &cb, nullptr) != ESP_OK || gptimer_set_alarm_action(s_cpuTimer, &al) != ESP_OK ||
      gptimer_enable(s_cpuTimer) != ESP_OK || gptimer_start(s_cpuTimer) != ESP_OK) {
    gptimer_del_timer(s_cpuTimer);
    s_cpuTimer = nullptr;
  }
}

int netstatsCpuLoad(int core) {
  if (core == 2) {
    if (s_load[0] < 0) return -1;
    return portNUM_PROCESSORS > 1 && s_load[1] >= 0 ? (s_load[0] + s_load[1]) / 2 : s_load[0];
  }
  return core >= 0 && core < 2 ? s_load[core] : -1;
}

// ------------------------------------------------------------------ public
void netstatsBegin() {
  NsSlot *p = (NsSlot *)heap_caps_calloc(NS_SLOTS, sizeof(NsSlot), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  portENTER_CRITICAL(&s_mux);
  s_slot = p;
  portEXIT_CRITICAL(&s_mux);
  cpuBegin();
}

void netstatsLoop() {
  uint32_t now = millis();
  if (now - s_lastMs < 1000 && s_lastMs) return;
  if (!s_slot) { cpuSample(); s_lastMs = now; return; }   // no PSRAM for the traffic slots: CPU load only
  if (!s_mapBusy) {
    s_mapBusy = true;
    if (tcpip_try_callback(mapCb, nullptr) != ERR_OK) s_mapBusy = false;
  }
  sample();
  cpuSample();
}

static const char *const kKindName[NS_KINDS] = {"halow", "wifi", "eth", "usb", "wan"};

void netstatsStatusJson(void *parent) {
  cJSON *tr = cJSON_AddObjectToObject((cJSON *)parent, "traffic");
  for (int k = 0; k < NS_KINDS; k++) {
    cJSON *o = cJSON_AddObjectToObject(tr, kKindName[k]);
    cJSON_AddNumberToObject(o, "rx_bytes", (double)s_tot[k][0]);
    cJSON_AddNumberToObject(o, "tx_bytes", (double)s_tot[k][1]);
    cJSON_AddNumberToObject(o, "rx_bps", (double)(uint32_t)s_rate[k][0]);
    cJSON_AddNumberToObject(o, "tx_bps", (double)(uint32_t)s_rate[k][1]);
  }
  cJSON *cpu = cJSON_AddObjectToObject((cJSON *)parent, "cpu");
  int a = netstatsCpuLoad(2);
  if (a >= 0) cJSON_AddNumberToObject(cpu, "load", a); else cJSON_AddNullToObject(cpu, "load");
  cJSON *cores = cJSON_AddArrayToObject(cpu, "cores");
  for (int c = 0; c < portNUM_PROCESSORS && c < 2; c++) cJSON_AddItemToArray(cores, s_load[c] >= 0 ? cJSON_CreateNumber(s_load[c]) : cJSON_CreateNull());
  cJSON_AddNumberToObject(cpu, "mhz", getCpuFrequencyMhz());
}
