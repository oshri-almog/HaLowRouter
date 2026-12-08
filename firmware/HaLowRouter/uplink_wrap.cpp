// Linker wraps on netif_set_default / dns_setserver. See uplink_wrap.h.
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers.
#include "halow_if.h"
#include <lwip/netif.h>
#include <lwip/dns.h>
#include <lwip/ip.h>
#include <lwip/tcpip.h>
#include <freertos/task.h>
#include "uplink_wrap.h"
#include "netmgr.h"

// The wraps read struct netif fields, so its layout must be the precompiled lwIP's.
static_assert(LWIP_NETIF_LINK_CALLBACK == 1, "struct netif layout must match the precompiled lwIP");

volatile bool g_ulRecord = false;
volatile bool g_ulMulti = false;
bool g_ulOwn = false;
struct netif *g_ulActive = nullptr;
volatile int8_t g_ulActiveIdx = -1;
struct netif *g_ulNif[WAN_IF_COUNT] = {};
TaskHandle_t volatile g_tcpipTask = nullptr;
volatile uint32_t g_ulBlocked = 0, g_ulDnsRec = 0, g_ulSeenDef = 0, g_ulSeenDns = 0, g_ulDnsBlocked = 0;
volatile bool g_ulDnsDirty = false;
portMUX_TYPE g_ulDnsMux = portMUX_INITIALIZER_UNLOCKED;
uint32_t g_ulDns[WAN_IF_COUNT][2] = {};
uint32_t g_dnsGlobal[2] = {};
volatile uint32_t g_dnsForeign = 0;

static volatile bool s_selfTestPending = false;

// The tcpip thread's handle once it exists (the self-test caches it at boot). Looked up by
// name until then: xTaskGetHandle walks the task lists, but only until the handle is cached.
static TaskHandle_t tcpipTask() {
  TaskHandle_t t = g_tcpipTask;
  if (!t) {
    t = xTaskGetHandle(TCPIP_THREAD_NAME);
    if (t) g_tcpipTask = t;
  }
  return t;
}

bool ulInTcpip() {
  TaskHandle_t t = tcpipTask();
  return t && xTaskGetCurrentTaskHandle() == t;   // unknown -> "not tcpip"
}

bool ulDnsGet(int u, int i, uint32_t *ip) {
  if (u < 0 || u >= WAN_IF_COUNT || i < 0 || i > 1) return false;
  portENTER_CRITICAL(&g_ulDnsMux);
  *ip = g_ulDns[u][i];
  portEXIT_CRITICAL(&g_ulDnsMux);
  return *ip != 0;
}

extern "C" void __real_netif_set_default(struct netif *n);
extern "C" void __real_dns_setserver(u8_t i, const ip_addr_t *s);

#if HLR_HALOW_MORSE
// One uplink: nothing to arbitrate.
extern "C" void __wrap_netif_set_default(struct netif *n) {
  g_ulSeenDef = 1;
  __real_netif_set_default(n);
}

extern "C" void __wrap_dns_setserver(u8_t i, const ip_addr_t *s) {
  g_ulSeenDns = 1;
  __real_dns_setserver(i, s);
}
#else
// tcpip: uplink index (wanIdx) of a netif, -1 if it is not an uplink
static int ulIdxOfNetifT(const struct netif *in) {
  for (int k = 0; k < WAN_IF_COUNT; k++)
    if (g_ulNif[k] == in) return k;
  // a lease can arrive before the next routing pass refreshes g_ulNif
  for (int k = 0; k < WAN_IF_COUNT; k++) {
    WanIf w = (WanIf)(k + 1);   // inverse of wanIdx()
    if (configIsUplink(cfg, w) && netUplinkNetif(w) == in) {
      g_ulNif[k] = (struct netif *)in;
      return k;
    }
  }
  return -1;
}

// tcpip: one of our own addresses (a LAN's or an uplink's), as learnWanDns filters them
static bool ulOwnAddress(uint32_t v) {
  if (netIsLanAddress(IPAddress(v))) return true;
  for (int k = 0; k < WAN_IF_COUNT; k++) {
    struct netif *n = g_ulNif[k];
    if (n && netif_is_up(n) && ip4_addr_get_u32(netif_ip4_addr(n)) == v) return true;
  }
  return false;
}

extern "C" void __wrap_netif_set_default(struct netif *n) {
  g_ulSeenDef = 1;
  // Only a tcpip-thread caller can be checked race-free (g_ulActive is tcpip state). Others
  // pass; the routing re-assert puts the active uplink back within 2 s.
  if (g_ulMulti && !g_ulOwn && ulInTcpip()) {
    struct netif *a = g_ulActive;
    if (a && n != a && netif_is_up(a) && ip4_addr_get_u32(netif_ip4_addr(a))) {
      g_ulBlocked = g_ulBlocked + 1;
      return;
    }
  }
  __real_netif_set_default(n);
}

extern "C" void __wrap_dns_setserver(u8_t i, const ip_addr_t *s) {
  g_ulSeenDns = 1;
  // ip_current_input_netif() is set only while the tcpip thread processes a packet: a
  // DHCP answer (or IPv6 router advertisement) that arrived on that netif.
  struct netif *in = (g_ulRecord && i < 2 && !g_ulOwn && ulInTcpip()) ? ip_current_input_netif() : nullptr;
  int u = in ? ulIdxOfNetifT(in) : -1;
  if (u >= 0) {
    if (s && !IP_IS_V4(s)) {   // IPv6 RDNSS: the global list belongs to the active uplink
      if (g_ulMulti) return;
    } else {
      uint32_t v = s ? ip4_addr_get_u32(ip_2_ip4(s)) : 0;
      if (v && !ulOwnAddress(v)) {
        portENTER_CRITICAL(&g_ulDnsMux);
        g_ulDns[u][i] = v;
        if (i == 0) g_ulDns[u][1] = 0;   // a lease with one server has no second one
        portEXIT_CRITICAL(&g_ulDnsMux);
        g_ulDnsRec = g_ulDnsRec + 1;
      }
      if (g_ulMulti) {   // applyRoutingCb installs the active uplink's servers
        g_ulDnsDirty = true;
        // never the blocking post from the tcpip thread; on a full mbox netLoop retries
        (void)tcpip_try_callback(netApplyRoutingCbThunk, nullptr);
        return;
      }
    }
  } else if (g_ulMulti && !g_ulOwn) {
    // Several uplinks: the routing pass is the list's only writer (it installs the active
    // uplink's servers: recorded leases, static ones from the config). Held back here, all on
    // the tcpip thread with no input netif: esp_netif clears servers 0 and 1 in
    // esp_netif_dhcpc_start_api and esp_netif_set_ip_info_api, which run on every Wi-Fi STA
    // association (esp_netif_action_connected), every Ethernet link-up and every Arduino STA
    // connect() (config() with no address); and IPv6 RDNSS from a non-uplink netif. The
    // static WiFi / ETH / HaLow config() calls run in netBegin, before multi mode starts.
    g_ulDnsBlocked = g_ulDnsBlocked + 1;
    return;
  }
  __real_dns_setserver(i, s);   // our own calls, the present uplink's lease, one uplink: pass
}
#endif

// tcpip: calls both wrapped functions with values that change nothing, so status
// routing.wraps shows the wraps are linked and reached on every unit.
static void ulSelfTestCb(void *) {
  g_tcpipTask = xTaskGetCurrentTaskHandle();
  g_ulOwn = true;
  netif_set_default(netif_default);
  ip_addr_t keep = *dns_getserver(DNS_MAX_SERVERS - 1);   // an index the firmware never sets
  dns_setserver(DNS_MAX_SERVERS - 1, &keep);
  g_ulOwn = false;
}

// tcpip_try_callback() asserts while the tcpip mbox does not exist, and the mbox is created
// before the thread: post once the thread exists (on the Heltec backend the first interface
// to start creates it).
static void ulSelfTestPost() {
  s_selfTestPending = !tcpipTask() || tcpip_try_callback(ulSelfTestCb, nullptr) != ERR_OK;
}

void ulWrapBegin() { ulSelfTestPost(); }

void ulWrapLoop() {
  if (s_selfTestPending) ulSelfTestPost();
}

bool ulWrapsSeen() { return g_ulSeenDef && g_ulSeenDns; }
