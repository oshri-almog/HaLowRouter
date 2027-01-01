// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers
// so struct netif matches the precompiled libraries.
#include "halow_if.h"
#include <WiFi.h>
#include <ETH.h>
#include "eth_w5100.h"
#include <SPI.h>

#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <lwip/tcpip.h>
#include <lwip/netif.h>
#include <lwip/udp.h>
#include <lwip/dns.h>
#include <lwip/lwip_napt.h>
#include <lwip/etharp.h>
#include <lwip/prot/ip.h>
#include <dhcpserver/dhcpserver.h>
#include <dhcpserver/dhcpserver_options.h>

#include <ping/ping_sock.h>
#include "mmwlan.h"
#include "mmipal.h"
#include "mmregdb.h"
#include "cJSON.h"

#include "netmgr.h"
#include "mgmt.h"
#include "loopwd.h"
#include "cfgsafe.h"
#include "logbuf.h"
#include "portfwd.h"
#include "clients.h"
#include "usbnet.h"
#include "imgtag.h"
#include "memguard.h"
#include "ipfrag.h"
#include "udpnat.h"
#include "halow_sta.h"
#include "halow_log.h"
#include "dnsproxy.h"
#include "uplink_wrap.h"
#include "uplinks.h"
#include "ulprobe.h"
#include "basesel.h"
#include "meshgw.h"
#include "dhcpkeep.h"
#include "halow_relay.h"
#include "lora.h"
#include "gps.h"
#include "battery.h"
#include "display.h"
#include "netstats.h"
#include "lanfilter.h"
#include <esp_heap_caps.h>
#if HLR_HALOW_MORSE
#include <bootloader_random.h>
#endif

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

enum LanIdx { LAN_ETH = 0, LAN_WIFI = 1, LAN_HALOW = 2, LAN_USB = 3, LAN_COUNT = 4 };
static const char *const kLanName[LAN_COUNT] = {"eth", "wifi", "halow", "usb"};
// the client registry uses LAN indexes as its interface ids
static_assert((int)LAN_ETH == (int)CIF_ETH && (int)LAN_WIFI == (int)CIF_WIFI && (int)LAN_HALOW == (int)CIF_HALOW &&
                  (int)LAN_USB == (int)CIF_USB && (int)LAN_COUNT == (int)CIF_COUNT,
              "LanIdx != ClientIf");

static SPIClass s_ethSpi(HSPI);       // SPI3: HaLow owns SPI2
SPIClass &netEthSpi() { return s_ethSpi; }
static bool s_ethStarted = false;
static bool s_ethLinkUp = false;
static EthChip s_ethChip = ETH_CHIP_AUTO;   // chip actually started (AUTO = none)
bool netEthW5100() { return s_ethStarted && s_ethChip == ETH_CHIP_W5100; }
static bool s_ethWanRx = true;   // W5100 WAN: frames seen recently (see ethW5100WanCheck)
static bool s_wifiStarted = false;
// Wi-Fi client reconnect with exponential backoff (see onNetEvent / netLoop)
static uint32_t s_staRetryAt = 0;      // millis() of the next attempt (0 = none pending)
static uint32_t s_staBackoffMs = 5000;
static uint8_t s_staLastReason = 0;
static bool s_halowStarted = false;
static bool s_halowDhcpOn = false;
#if !HLR_HALOW_MORSE
// The HaLow AP's netif for the station relay, looked up once per HaLow start in the tcpip
// thread (HaLow.netif() walks netif_list without the lock and falls back to netif_default).
// Loop task only; the HaLow netif is never freed.
static struct netif *s_halowNif = nullptr;
static struct netif *volatile s_halowNifFound = nullptr;   // written by the tcpip thread
static volatile uint8_t s_halowNifLookup = 0;              // 0 idle, 1 posted, 2 answered
static uint32_t s_halowNifRetryAt = 0;
static void halowNifFindCb(void *) {   // tcpip thread: netif_list is only safe to walk here
  struct netif *found = nullptr;
  for (struct netif *n = netif_list; n; n = n->next)
    if (n->name[0] == 'M' && n->name[1] == 'M') { found = n; break; }
  s_halowNifFound = found;
  __sync_synchronize();
  s_halowNifLookup = 2;
}
// netLoop, every pass: the cached AP netif, or nullptr (not an AP, not started, not found yet)
static struct netif *halowApNif(uint32_t now) {
  if (!s_halowStarted || cfg.halow.mode != HALOW_AP) return nullptr;
  if (s_halowNif) return s_halowNif;
  if (s_halowNifLookup == 2) {
    s_halowNif = s_halowNifFound;
    s_halowNifLookup = 0;
    s_halowNifRetryAt = now + 1000;   // not there yet: ask again in a second
  } else if (s_halowNifLookup == 0 && (int32_t)(now - s_halowNifRetryAt) >= 0) {
    s_halowNifLookup = 1;
    if (tcpip_try_callback(halowNifFindCb, nullptr) != ERR_OK) {
      s_halowNifLookup = 0;
      s_halowNifRetryAt = now + 1000;
    }
  }
  return s_halowNif;
}
#endif
static uint32_t s_wanLostSince = 0;   // millis() when WAN went down (0 = up)
// The active uplink (a WanIf): the default route, the router's DNS and every "WAN" function
// and status field follow it. The configured primary until uplinksDecide() has seen which
// interfaces started. Written by the loop task, read from any task (one byte).
static volatile uint8_t s_activeWan = WAN_NONE;
// A routing pass that could not be posted (tcpip mbox full): netLoop retries it on its
// next 1 s tick. s_cbFail counts such posts (status routing.cb_fail).
static volatile bool s_routingDirty = false;
static volatile uint32_t s_cbFail = 0;
// Several uplinks (uplinks.cpp): why the Wi-Fi client is parked (BLOCK_*, loop task), why the
// Ethernet uplink is (PARK_*, loop task), and whether the last routing pass left the Ethernet
// link down for that (tcpip). eth_reparks counts links raised behind our back and parked again.
static volatile uint8_t s_staBlock = 0;
static volatile uint8_t s_ethPark = 0;
static volatile bool s_ethParkedApplied = false;
static volatile uint32_t s_ethReparks = 0;
// The same for the USB uplink (a link test fault): parked by the loop task, applied by the
// routing pass (tcpip), which also re-asserts it: usbnetLoop raises the lwIP link again whenever
// the host (re)selects the NCM data interface.
static volatile bool s_usbPark = false;
static volatile bool s_usbParkedApplied = false;
// WAN watchdog: when its clock started (WAN down and the watchdog not paused), 0 = WAN up
static uint32_t s_wdSince = 0;

// Raw lwIP DHCP servers for the ETH and USB LANs (the Wi-Fi AP uses esp_netif's,
// HaLow has its own). Only touched from the tcpip thread.
static dhcps_t *s_lanDhcps[LAN_COUNT] = {};
static uint32_t s_lanDhcpsIp[LAN_COUNT] = {};

// Applied routing state (only touched from the tcpip thread)
static uint32_t s_naptIp[LAN_COUNT] = {};
static uint32_t s_upstreamApplied = 0;
static uint32_t s_lanDnsApplied = 0;   // DNS handed out by LAN DHCP servers (proxy off)

// Upstream DNS learned from the WAN when it came up
static IPAddress s_wanDns[2];

// ---- DHCP lease table --------------------------------------------------------
struct Lease {
  uint8_t iface;      // LanIdx
  uint8_t mac[6];
  uint32_t ip;
  uint32_t seenMs;
  bool used;
};
static const int MAX_LEASES = 40;
static Lease s_leases[MAX_LEASES];
static portMUX_TYPE s_leaseMux = portMUX_INITIALIZER_UNLOCKED;

static void leaseRecord(uint8_t iface, const uint8_t mac[6], uint32_t ip) {
  if (dhcpKeepTestMac(mac)) return;   // a `mesh inject` test request, not a device
  portENTER_CRITICAL(&s_leaseMux);
  int slot = -1, oldest = 0;
  for (int i = 0; i < MAX_LEASES; i++) {
    if (s_leases[i].used && s_leases[i].iface == iface && !memcmp(s_leases[i].mac, mac, 6)) { slot = i; break; }
    if (!s_leases[i].used && slot < 0) slot = i;
    if (s_leases[i].seenMs < s_leases[oldest].seenMs) oldest = i;
  }
  if (slot < 0) slot = oldest;
  s_leases[slot].used = true;
  s_leases[slot].iface = iface;
  memcpy(s_leases[slot].mac, mac, 6);
  s_leases[slot].ip = ip;
  s_leases[slot].seenMs = millis();
  portEXIT_CRITICAL(&s_leaseMux);
  clientsNoteLease(iface, mac, ip);
}

static String macStr(const uint8_t *m) {
  char b[18];
  snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(b);
}

#if !HLR_HALOW_MORSE   // mesh peers only
static bool parseMac(const char *s, uint8_t out[6]) { return configParseMac(s, out); }
#endif

// ---------------------------------------------------------------------------
// Interface helpers
// ---------------------------------------------------------------------------

static bool lanActive(int i) {
  switch (i) {
    case LAN_ETH: return cfg.eth.mode == ETH_LAN;
    case LAN_WIFI: return cfg.wifi.mode == WIFI_AP_M || cfg.wifi.mode == WIFI_APSTA_M;
    case LAN_HALOW: return cfg.halow.mode == HALOW_AP || cfg.halow.mode == HALOW_MESH_GW;
    case LAN_USB: return cfg.usb.mode == USB_LAN;
  }
  return false;
}

static const LanCfg &lanCfg(int i) {
  if (i == LAN_ETH) return cfg.eth.lan;
  if (i == LAN_WIFI) return cfg.wifi.lan;
  if (i == LAN_USB) return cfg.usb.lan;
  return cfg.halow.lan;
}

static struct netif *implOf(esp_netif_t *n) {
  return n ? (struct netif *)esp_netif_get_netif_impl(n) : nullptr;
}

static struct netif *lanNetif(int i) {
  if (!lanActive(i)) return nullptr;
  switch (i) {
    case LAN_ETH: return s_ethStarted ? implOf(ETH.netif()) : nullptr;
    case LAN_WIFI: return s_wifiStarted ? implOf(WiFi.AP.netif()) : nullptr;
    case LAN_HALOW: return s_halowStarted ? HLR_HALOW.netif() : nullptr;
    case LAN_USB: return usbnetLinkUp() ? usbnetNetif() : nullptr;   // down while no host is attached
  }
  return nullptr;
}

struct netif *netUplinkNetif(WanIf w) {
  switch (w) {
    case WAN_ETH: return s_ethStarted ? implOf(ETH.netif()) : nullptr;
    case WAN_WIFI: return s_wifiStarted ? implOf(WiFi.STA.netif()) : nullptr;
    case WAN_HALOW: return s_halowStarted ? HLR_HALOW.netif() : nullptr;
    case WAN_USB: return cfg.usb.mode == USB_WAN ? usbnetNetif() : nullptr;
    default: return nullptr;
  }
}

// USB: by the configuration, as uplinksDecide() runs before usbnetBegin() (USB takes the port
// over last). An unplugged host is a down uplink, not an absent one; a boot with USB networking
// paused (maintenance, safe mode) or one where it failed to start has no USB netif: absent.
bool netUplinkPresent(WanIf w) {
  switch (w) {
    case WAN_ETH: return s_ethStarted;
    case WAN_WIFI: return s_wifiStarted;
    case WAN_HALOW: return s_halowStarted;
    case WAN_USB: return cfg.usb.mode == USB_WAN && !usbnetPaused() && !usbnetError();
    default: return false;
  }
}

static WanIf activeWan() { return (WanIf)s_activeWan; }
void netSetActiveWan(WanIf w) { s_activeWan = w; }
WanIf netActiveWan() { return activeWan(); }
static struct netif *wanNetif() { return netUplinkNetif(activeWan()); }

static uint32_t netifIp(struct netif *n) {
  if (!n || !netif_is_up(n)) return 0;
  return ip4_addr_get_u32(netif_ip4_addr(n));
}

bool netParkedByUs(WanIf w) { return (w == WAN_ETH && s_ethParkedApplied) || (w == WAN_USB && s_usbParkedApplied); }

// Linked only while the uplink is really connected. A static address stays on the
// netif when the link drops, so the address alone is not enough. An Ethernet uplink we
// parked is down for routing only; a link test fault counts as unplugged.
bool netUplinkLinked(WanIf w) {
  if (uplinksFaultOf(w) == ULF_LINK) return false;
  struct netif *n = netUplinkNetif(w);
  if (!netifIp(n) || !(netif_is_link_up(n) || netParkedByUs(w))) return false;
  switch (w) {
    case WAN_HALOW: return HLR_HALOW.status() == WL_CONNECTED;
    case WAN_WIFI: return WiFi.STA.connected();
    case WAN_ETH: return ETH.linkUp() && s_ethWanRx;   // W5100: linkUp() is not cable state
    case WAN_USB: return usbnetLinkUp();                // the host is attached and selected the NCM data interface
    default: return false;
  }
}

bool netWanUp() { return netUplinkLinked(activeWan()); }
IPAddress netWanIp() { return IPAddress(netifIp(wanNetif())); }

// The sys.dns override, else the uplink's static servers, else what its DHCP lease gave,
// else public resolvers. With one uplink in use the lease's servers are the ones
// learnWanDns() kept, as before. With several, lwIP's global list belongs to the active
// uplink, so the dns_setserver wrap records each uplink's lease instead (uplink_wrap.h).
IPAddress netUpstreamDnsFor(int u, uint8_t idx) {
  IPAddress over = idx == 0 ? cfg.sys.dns1 : cfg.sys.dns2;
  if ((uint32_t)over) return over;
  if (u >= 0 && u < WAN_IF_COUNT) {
    const UlAddr &a = cfg.ul.ifs[u];
    uint32_t st = idx == 0 ? a.dns1 : a.dns2;
    if (!a.dhcp && st) return IPAddress(st);
  }
  // a mesh point following several gateways: the selected gateway, then the next best
  if (u == wanIdx(WAN_HALOW)) {
    uint32_t g = meshgwDns(idx);
    if (g) return IPAddress(g);
  }
  // The USB uplink's DHCP servers are always recorded by the dns_setserver wrap (uplinksInit):
  // no GOT_IP event learns them for learnWanDns, and the routing pass would otherwise replace
  // the lease's servers with the public fallback, also with USB as the only uplink in use.
  uint32_t d;
  if (uplinksMulti()) {
    if (ulDnsGet(u, idx, &d)) return IPAddress(d);
  } else if (u == wanIdx(WAN_USB) && ulDnsGet(u, idx, &d)) {
    return IPAddress(d);
  } else if ((uint32_t)s_wanDns[idx]) {
    return s_wanDns[idx];
  }
  return idx == 0 ? IPAddress(1, 1, 1, 1) : IPAddress(8, 8, 8, 8);
}

IPAddress netUpstreamDns(uint8_t idx) { return netUpstreamDnsFor(wanIdx(activeWan()), idx); }

// The active uplink as the last routing pass published it, so a tcpip-side caller gets the
// servers of the same uplink as the egress netif g_ulActive (the loop task may have moved
// s_activeWan since)
IPAddress netUpstreamDnsT(uint8_t idx) { return netUpstreamDnsFor(g_ulActiveIdx, idx); }

bool netIsLanAddress(IPAddress addr) {
  uint32_t a = (uint32_t)addr;
  if (!a) return false;
  for (int i = 0; i < LAN_COUNT; i++)
    if (lanActive(i) && (uint32_t)lanCfg(i).ip == a) return true;
  return false;
}

// Is `peer` a host inside one of our LAN subnets (and not one of our own
// addresses)? Used to decide admin/DNS access by who is asking rather than by
// which of our addresses they asked: lwIP accepts packets for any local address
// on any interface, so a WAN host could otherwise reach a LAN address.
bool netIsLanClient(IPAddress peer) {
  uint32_t p = (uint32_t)peer;
  if (!p || netIsLanAddress(peer) || netIsWanAddress(peer)) return false;
  return netInLanSubnet(p);
}

bool netInLanSubnet(uint32_t addr) {
  if (!addr) return false;
  for (int i = 0; i < LAN_COUNT; i++) {
    if (!lanActive(i)) continue;
    uint32_t ip = (uint32_t)lanCfg(i).ip, m = (uint32_t)lanCfg(i).mask;
    if ((addr & m) == (ip & m)) return true;
  }
  return false;
}

// Two subnets overlap when they agree on the bits both masks cover (one may contain the other).
int netLanOverlap(uint32_t ip, uint32_t mask) {
  for (int i = 0; ip && i < LAN_COUNT; i++) {
    if (!lanActive(i)) continue;
    uint32_t l = (uint32_t)lanCfg(i).ip, m = mask & (uint32_t)lanCfg(i).mask;
    if ((ip & m) == (l & m)) return i;
  }
  return -1;
}

const char *netLanLabel(int lan) {
  static const char *const label[LAN_COUNT] = {"Ethernet LAN", "Wi-Fi AP LAN", "HaLow LAN", "USB LAN"};
  return lan >= 0 && lan < LAN_COUNT ? label[lan] : "";
}

// Every uplink's own address, not only the active one's: a standby uplink is outside too.
bool netIsWanAddress(IPAddress addr) {
  uint32_t a = (uint32_t)addr;
  if (!a) return false;
  for (WanIf w : {WAN_ETH, WAN_WIFI, WAN_HALOW, WAN_USB})
    if (configIsUplink(cfg, w) && netifIp(netUplinkNetif(w)) == a) return true;
  return false;
}

bool netIsHalowUplinkAddress(IPAddress addr) {
  uint32_t a = (uint32_t)addr;
  return a && configIsUplink(cfg, WAN_HALOW) && netifIp(netUplinkNetif(WAN_HALOW)) == a;
}

// "wan" mode with usb.wan_admin: a connection from the USB host itself to our USB uplink address.
// Both are checked: lwIP accepts packets for any of our addresses on any interface, so the
// local address alone would let any host that can route to it in, and the peer alone could be
// spoofed from another interface. The peer must be the uplink's gateway (the phone, our router),
// not any host in its subnet: traffic the phone forwards from its other networks keeps its own
// source address and stays refused (unless sys.remote_admin is on).
bool netUsbWanAdminPeer(IPAddress local, IPAddress peer) {
  if (cfg.usb.mode != USB_WAN || !cfg.usb.wanAdmin) return false;
  uint32_t ip, mask, gw;
  if (!usbnetUplinkAddr(ip, mask, gw) || !ip || !gw) return false;
  return (uint32_t)local == ip && (uint32_t)peer == gw;
}

int netLanOfNetif(const struct netif *n) {
  if (!n) return -1;
  for (int i = 0; i < LAN_COUNT; i++)
    if (lanNetif(i) == n) return i;
  return -1;
}

bool netIsWanNetif(const struct netif *n) { return n && n == wanNetif(); }

bool netIsUplinkNetifT(const struct netif *n) {
  for (int k = 0; n && k < WAN_IF_COUNT; k++)
    if (g_ulNif[k] == n) return true;
  return false;
}

bool netLanUp(int lan) { return lan >= 0 && lan < LAN_COUNT && netifIp(lanNetif(lan)) != 0; }

struct netif *netLanNetif(int lan) { return lan >= 0 && lan < LAN_COUNT ? lanNetif(lan) : nullptr; }

// cfg's LANs change only at a restart, so the table is made once, by the first packet
bool netIsolateDrop(const struct netif *inp, const struct pbuf *p) {
  static LanNet lan[LAN_COUNT];
  static int8_t any = -1;
  if (any < 0) {
    any = 0;
    for (int i = 0; i < LAN_COUNT; i++) {
      lan[i] = {lanActive(i), lanCfg(i).isolate, (uint32_t)lanCfg(i).ip, (uint32_t)lanCfg(i).mask};
      if (lan[i].active && lan[i].isolate) any = 1;
    }
  }
  if (!any) return false;
  int in = netLanOfNetif(inp);
  uint8_t h[76];   // the longest IPv4 header and the TCP flags
  size_t n = in < 0 ? 0 : pbuf_copy_partial(p, h, sizeof(h), 0);
  if (n < IP_HLEN) return false;   // from an uplink, or nothing lwIP would take
  ip4_addr_t dst;
  memcpy(&dst.addr, h + 16, 4);
  bool own = ip4_addr_ismulticast(&dst);
  for (struct netif *f = netif_list; f && !own; f = f->next)
    own = netif_is_up(f) && (ip4_addr_cmp(&dst, netif_ip4_addr(f)) || ip4_addr_isbroadcast(&dst, f));
  return lanFilterDrop(lan, LAN_COUNT, in, own, dst.addr, h, n,
                       in == LAN_HALOW && configMeshGwNumbered(cfg) ? MESHGW_PORT : 0);
}

static bool wifiBlocked(const uint8_t *mac) {
  for (int i = 0; i < cfg.wifi.blockedN; i++)
    if (!memcmp(cfg.wifi.blocked[i], mac, 6)) return true;
  return false;
}

bool netWifiBlockedFrame(const struct netif *inp, const struct pbuf *p) {
  return cfg.wifi.blockedN && p->len >= 12 && inp == lanNetif(LAN_WIFI) && wifiBlocked((const uint8_t *)p->payload + 6);
}

void netWifiKickBlocked() {
  if (!s_wifiStarted || !lanActive(LAN_WIFI)) return;
  uint16_t aid;
  for (int i = 0; i < cfg.wifi.blockedN; i++)
    if (esp_wifi_ap_get_sta_aid(cfg.wifi.blocked[i], &aid) == ESP_OK && aid) esp_wifi_deauth_sta(aid);
}

// The driver has no list of refused devices: a blocked one is sent away as soon as it has joined, and
// none of its frames is taken meanwhile (netWifiBlockedFrame), so it does not even get an address.
static bool refuseBlocked(const uint8_t *mac, uint8_t aid) {
  static uint8_t last[6];
  static uint32_t lastMs = 0;
  if (!wifiBlocked(mac)) return false;
  if (aid) esp_wifi_deauth_sta(aid);   // 0 would be everybody
  if (!lastMs || memcmp(last, mac, 6) || millis() - lastMs > 600000) {   // it keeps trying: one line in 10 minutes
    logf("wifi: AP client %s refused (wifi.blocked)", macStr(mac).c_str());
    memcpy(last, mac, 6);
    lastMs = millis() | 1;
  }
  return true;
}

int8_t netUplinkRssi(const uint8_t *gwMac) {
  int v = 0;
  switch (activeWan()) {
    case WAN_WIFI:
      if (s_wifiStarted && WiFi.isConnected()) v = WiFi.RSSI();
      break;
    case WAN_HALOW:
      if (!s_halowStarted) break;
#if HLR_HALOW_MORSE
      // the halow task's snapshot: no driver call from here
      if (HalowM.status() == WL_CONNECTED) {
        int16_t rssi;
        int8_t noise;
        uint8_t bw;
        uint32_t freqHz;
        v = HalowM.linkStats(rssi, noise, bw, freqHz) ? rssi : HalowM.RSSI();
      }
      (void)gwMac;
#else
      // the loop task owns the HaLow station's driver calls on this backend
      if (cfg.halow.mode == HALOW_STA) {
        uint8_t b[6];
        struct mmipal_sta_rssi r;
        v = halowStaBssid(b) && mmipal_get_sta_rssi(b, &r) == MMIPAL_SUCCESS ? r.rssi : halowStaRssi();
      } else if (cfg.halow.mode == HALOW_MESH_POINT && gwMac) {
        struct mmwlan_mesh_link_stats ls[MMWLAN_MESH_LINK_STATS_MAX];
        size_t cnt = HaLow.meshGetLinkStats(ls, MMWLAN_MESH_LINK_STATS_MAX);
        for (size_t i = 0; i < cnt && i < MMWLAN_MESH_LINK_STATS_MAX; i++)
          if (!memcmp(ls[i].peer, gwMac, 6)) { v = ls[i].rssi_avg; break; }
      }
#endif
      break;
    default:   // Ethernet, USB: wired
      break;
  }
  return v >= 0 ? 0 : v < -127 ? -127 : (int8_t)v;
}

uint32_t netWanGateway() {
  if (!netWanUp()) return 0;
  struct netif *w = wanNetif();
  return w ? ip4_addr_get_u32(netif_ip4_gw(w)) : 0;
}

bool netWanMac(uint8_t mac[6]) {
  struct netif *w = wanNetif();
  if (!w || w->hwaddr_len != 6) return false;
  memcpy(mac, w->hwaddr, 6);
  return true;
}

// DNS server handed out to DHCP clients on a LAN. Learned only while one uplink is in use:
// the GOT_IP getters read lwIP's global list, which with several uplinks belongs to the
// active uplink; there the dns_setserver wrap records each uplink's own servers instead.
static void learnWanDns(IPAddress d0, IPAddress d1) {
  if (!(uint32_t)d0 || netIsLanAddress(d0) || netIsWanAddress(d0)) return;   // our own address leaked in
  s_wanDns[0] = d0;
  s_wanDns[1] = (netIsLanAddress(d1) || netIsWanAddress(d1)) ? IPAddress() : d1;
}

static IPAddress lanDnsFor(int i) {
  return cfg.sys.dnsProxy ? lanCfg(i).ip : netUpstreamDns(0);
}

// ---------------------------------------------------------------------------
// Routing: default route, NAPT, port forwards (runs in the tcpip thread)
// ---------------------------------------------------------------------------

// The pair the last pass left in lwIP's global DNS list (0 = none), to tell a foreign change
// from our own switch to new servers.
static uint32_t s_dnsLast[2] = {};
// Status wan.default_if: the WanIf of the uplink whose netif holds lwIP's default route, or
// DEFAULT_IF_OTHER for any other netif. Written by each routing pass (tcpip), one byte.
static const uint8_t DEFAULT_IF_OTHER = WAN_IF_COUNT + 1;
static volatile uint8_t s_defaultIf = WAN_NONE;
// The netif the last pass left (or found) as the default route. With several uplinks, a
// default moved away from it before the next pass is someone else's doing (default_foreign;
// the wrap stops such calls from the tcpip thread, not from other tasks).
static struct netif *s_defaultLast = nullptr;
static volatile uint32_t s_routeForeign = 0;
static int8_t s_lastActiveIdx = -1;   // g_ulActiveIdx of the last pass

static void applyRoutingCb(void *) {
  if (!g_tcpipTask) g_tcpipTask = xTaskGetCurrentTaskHandle();   // the wraps' "in tcpip" test
  // uplink netifs and the active one, for the wraps (tcpip state)
  for (int k = 0; k < WAN_IF_COUNT; k++) {
    WanIf w = (WanIf)(k + 1);   // inverse of wanIdx()
    g_ulNif[k] = configIsUplink(cfg, w) ? netUplinkNetif(w) : nullptr;
  }
  WanIf a = activeWan();   // the loop task may change it: read once
  struct netif *wan = netUplinkNetif(a);
  g_ulActive = wan;
  g_ulActiveIdx = wanIdx(a);
  // 0) a mesh point following several gateways: the selected gateway on the HaLow netif
  meshgwApplyGwT();

  // 1) default route -> WAN. esp_netif re-picks the default whenever one of
  //    its interfaces changes state and it does not know about the HaLow
  //    netif, so this is re-asserted periodically.
  uint32_t wanIp = netifIp(wan);
  if (wan && wanIp && netif_default != wan) {
    if (g_ulMulti && s_defaultLast == wan) s_routeForeign = s_routeForeign + 1;
    g_ulOwn = true;   // our own call passes the netif_set_default wrap
    netif_set_default(wan);
    g_ulOwn = false;
  }
  s_defaultLast = wanIp ? wan : nullptr;
  struct netif *d = netif_default;
  uint8_t di = d ? DEFAULT_IF_OTHER : WAN_NONE;
  for (int k = 0; k < WAN_IF_COUNT; k++)
    if (d && g_ulNif[k] == d) di = k + 1;   // the WanIf of wanIdx k
  s_defaultIf = di;

  // 2) NAPT on each LAN that wants it
  for (int i = 0; i < LAN_COUNT; i++) {
    struct netif *n = lanNetif(i);
    uint32_t ip = netifIp(n);
    if (!ip) { s_naptIp[i] = 0; continue; }
    if (lanCfg(i).nat && s_naptIp[i] != ip) {
      ip_napt_enable_netif(n, 1);
      s_naptIp[i] = ip;
      logf("nat: NAPT enabled on %s LAN (%s)", kLanName[i], IPAddress(ip).toString().c_str());
    }
  }

  // 3) the router's own resolver uses the active uplink's upstream DNS (of this pass's
  //    snapshot, as g_ulActiveIdx)
  //    (port forwards are handled by portfwd.cpp: this lwIP build has no ip_portmap)
  uint32_t up = (uint32_t)netUpstreamDnsFor(wanIdx(a), 0);
  const ip_addr_t *cur0 = dns_getserver(0), *cur1 = dns_getserver(1);
  uint32_t up1 = (uint32_t)netUpstreamDnsFor(wanIdx(a), 1);
  uint32_t g0 = IP_IS_V4(cur0) ? ip4_addr_get_u32(ip_2_ip4(cur0)) : 0;
  uint32_t g1 = IP_IS_V4(cur1) ? ip4_addr_get_u32(ip_2_ip4(cur1)) : 0;
  bool same = IP_IS_V4(cur0) && g0 == up && IP_IS_V4(cur1) && g1 == up1;
  // status routing.dns_global is the real list as found, before the re-assert below; with
  // several uplinks, a change to the pair we left in place is someone else's (dns_foreign)
  bool foreign = g_ulMulti && wanIp && !same && s_dnsLast[0] == up && s_dnsLast[1] == up1;
  portENTER_CRITICAL(&g_ulDnsMux);
  g_dnsGlobal[0] = g0;
  g_dnsGlobal[1] = g1;
  if (foreign) g_dnsForeign = g_dnsForeign + 1;
  portEXIT_CRITICAL(&g_ulDnsMux);
  if (wanIp && !same) {
    ip_addr_t d1, d2;
    IP_ADDR4(&d1, 0, 0, 0, 0);
    ip_addr_set_ip4_u32(&d1, up);
    ip_addr_set_ip4_u32(&d2, up1);
    IP_SET_TYPE(&d1, IPADDR_TYPE_V4);
    IP_SET_TYPE(&d2, IPADDR_TYPE_V4);
    g_ulOwn = true;   // our own calls pass the dns_setserver wrap unrecorded
    dns_setserver(0, &d1);
    dns_setserver(1, &d2);
    g_ulOwn = false;
    s_upstreamApplied = up;
  }
  s_dnsLast[0] = wanIp ? up : 0;
  s_dnsLast[1] = wanIp ? up1 : 0;
  g_ulDnsDirty = false;
  // queries still waiting for an answer went out over the old uplink (or to the mesh gateway
  // used before): drop them, clients retry. The mesh test is always made, so it is consumed.
  bool meshSw = meshgwSelChangedT();
  if ((g_ulMulti && g_ulActiveIdx != s_lastActiveIdx) || meshSw) dnsProxyFlushT();
  s_lastActiveIdx = g_ulActiveIdx;

  // 4) several uplinks: a parked Ethernet uplink has its lwIP link held down, so no route
  //    uses it, while the engine's probes still go out through it (raw, per netif). Decided
  //    from the flag on every pass: esp_netif raises the link again whenever the driver
  //    reports it, and only a netif we parked is ever raised here.
  if (g_ulMulti) {
    struct netif *n = netUplinkNetif(WAN_ETH);
    if (s_ethPark && netifIp(n) && netif_is_link_up(n)) {
      if (s_ethParkedApplied) s_ethReparks = s_ethReparks + 1;
      netif_set_link_down(n);
      s_ethParkedApplied = true;
    } else if (!s_ethPark && s_ethParkedApplied) {
      if (n) netif_set_link_up(n);
      s_ethParkedApplied = false;
    }
    // the USB uplink the same way; let go, its link comes back only while the host is attached
    struct netif *u = netUplinkNetif(WAN_USB);
    if (s_usbPark && netifIp(u) && netif_is_link_up(u)) {
      netif_set_link_down(u);
      s_usbParkedApplied = true;
    } else if (!s_usbPark && s_usbParkedApplied) {
      if (u && usbnetLinkUp()) netif_set_link_up(u);
      s_usbParkedApplied = false;
    }
  } else if (s_usbParkedApplied) {   // multi mode ended (cannot at runtime): never leave it held
    struct netif *u = netUplinkNetif(WAN_USB);
    if (u && usbnetLinkUp()) netif_set_link_up(u);
    s_usbParkedApplied = false;
  }
}

void netApplyRoutingCbThunk(void *) { applyRoutingCb(nullptr); }

// Never blocks the caller: tcpip_callback() waits forever on a full tcpip mbox (64
// entries, shared with RX packets). Every routing pass is an idempotent re-assert, so a
// failed post only marks the routing dirty; netLoop posts again within 1 s.
static void scheduleRouting() {
  if (tcpip_try_callback(applyRoutingCb, nullptr) != ERR_OK) {
    s_routingDirty = true;
    s_cbFail = s_cbFail + 1;
  }
}

void netScheduleRouting() { scheduleRouting(); }
void netCountCbFail() { s_cbFail = s_cbFail + 1; }

// Several uplinks: park the Ethernet uplink (applyRoutingCb), or let it go once no reason is left.
void netEthPark(uint8_t reason, bool on) {
  uint8_t m = on ? (s_ethPark | reason) : (s_ethPark & ~reason);
  if (m == s_ethPark) return;
  s_ethPark = m;
  scheduleRouting();
}

void netUsbPark(bool on) {
  if (on == s_usbPark) return;
  s_usbPark = on;
  scheduleRouting();
}

// ---------------------------------------------------------------------------
// Ethernet (W5500 or W5100)
// ---------------------------------------------------------------------------

// cb_arg = LAN index
static void lanLeaseCb(void *arg, uint8_t ip[4], uint8_t mac[6]) {
  leaseRecord((uint8_t)(uintptr_t)arg, mac, IPAddress(ip[0], ip[1], ip[2], ip[3]));
}

// dhcps_start() binds its UDP PCB to an address only; also bind it to the
// LAN's netif so it never answers DHCP broadcasts from another interface.
static void bindDhcpsPcb(struct netif *n, uint32_t ip) {
  for (struct udp_pcb *pcb = udp_pcbs; pcb; pcb = pcb->next) {
    if (pcb->local_port == 67 && ip4_addr_get_u32(ip_2_ip4(&pcb->local_ip)) == ip) {
      udp_bind_netif(pcb, n);
      return;
    }
  }
}

// (Re)start the raw DHCP server of the ETH or USB LAN (arg = LAN index). Runs in
// the tcpip thread whenever that LAN's interface comes up; idempotent.
static void lanDhcpStartCb(void *arg) {
  int i = (int)(uintptr_t)arg;
  if ((i != LAN_ETH && i != LAN_USB) || !lanActive(i) || !lanCfg(i).dhcp) return;
  struct netif *n = i == LAN_ETH ? implOf(ETH.netif()) : lanNetif(i);
  uint32_t ip = netifIp(n);
  if (!ip) return;
  dhcps_t *&d = s_lanDhcps[i];
  if (d && s_lanDhcpsIp[i] == ip) { bindDhcpsPcb(n, ip); return; }
  if (d && s_lanDhcpsIp[i]) { dhcps_stop(d, n); s_lanDhcpsIp[i] = 0; }
  if (!d && !(d = dhcps_new())) { logf("%s: dhcps_new failed", kLanName[i]); return; }

  const LanCfg &l = lanCfg(i);
  dhcps_lease_t lease;
  lease.enable = true;
  lease.start_ip.addr = (uint32_t)l.dhcpStart;
  lease.end_ip.addr = (uint32_t)l.dhcpEnd;
  dhcps_set_option_info(d, REQUESTED_IP_ADDRESS, &lease, sizeof(lease));
  ip4_addr_t mask;
  mask.addr = (uint32_t)l.mask;
  dhcps_set_option_info(d, SUBNET_MASK, &mask, sizeof(mask));
  dhcps_time_t lt = l.leaseMin;
  dhcps_set_option_info(d, IP_ADDRESS_LEASE_TIME, &lt, sizeof(lt));
  dhcps_offer_t offerDns = OFFER_DNS;
  dhcps_set_option_info(d, DOMAIN_NAME_SERVER, &offerDns, sizeof(offerDns));
  // Router option (3). IDF 5.1 dhcpserver: ROUTER_SOLICITATION_ADDRESS sets the
  // dhcps_offer flags (dhcps_new() default: all set); the router option is only
  // added while OFFER_ROUTER is set (dhcps_router_enabled()). usb.offer_gateway=false
  // clears it, so the USB host keeps its own default route and only reaches the
  // router's subnet. The ETH LAN is left exactly as before (default).
  bool offerRouter = !(i == LAN_USB && !cfg.usb.offerGateway);
  if (!offerRouter) {
    dhcps_offer_t off = 0;
    dhcps_set_option_info(d, ROUTER_SOLICITATION_ADDRESS, &off, sizeof(off));
  }
  ip_addr_t dns;
  ip_addr_set_ip4_u32(&dns, (uint32_t)lanDnsFor(i));
  IP_SET_TYPE(&dns, IPADDR_TYPE_V4);
  dhcps_dns_setserver(d, &dns);
  dhcps_set_new_lease_cb(d, lanLeaseCb, (void *)(uintptr_t)i);

  ip4_addr_t sip;
  sip.addr = ip;
  if (dhcps_start(d, n, sip) != ERR_OK) {
    logf("%s: DHCP server start failed", kLanName[i]);
    return;
  }
  s_lanDhcpsIp[i] = ip;
  bindDhcpsPcb(n, ip);
  clientsDhcpServerStartedT();
  logf("%s: DHCP server %s - %s%s", kLanName[i], l.dhcpStart.toString().c_str(), l.dhcpEnd.toString().c_str(),
       offerRouter ? "" : " (no gateway offered)");
}

// Reset the W5500 and read its VERSIONR register (0x0039, always 0x04) over raw
// SPI. 0x00 / 0xFF means no SPI communication (wiring, power or pin numbers).
static void ethHwReset(const EthCfg &e) {
  if (e.pinRst >= 0) {
    pinMode(e.pinRst, OUTPUT);
    digitalWrite(e.pinRst, LOW);
    delay(2);
    digitalWrite(e.pinRst, HIGH);
    delay(70);   // W5100: PLL lock <= 10 ms; W5100S needs ~61 ms
  }
}

static int w5500Probe(const EthCfg &e) {
  ethHwReset(e);
  pinMode(e.pinCs, OUTPUT);
  digitalWrite(e.pinCs, HIGH);
  s_ethSpi.begin(e.pinSck, e.pinMiso, e.pinMosi);
  s_ethSpi.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  digitalWrite(e.pinCs, LOW);
  s_ethSpi.transfer(0x00);   // address high
  s_ethSpi.transfer(0x39);   // address low: VERSIONR
  s_ethSpi.transfer(0x00);   // control: common block, read, variable length
  int v = s_ethSpi.transfer(0x00);
  digitalWrite(e.pinCs, HIGH);
  s_ethSpi.endTransaction();
  return v;
}

static void lanDhcpDnsCb(void *) {
  for (int i = 0; i < LAN_COUNT; i++) {
    if (!s_lanDhcps[i]) continue;
    ip_addr_t dns;
    ip_addr_set_ip4_u32(&dns, (uint32_t)lanDnsFor(i));
    IP_SET_TYPE(&dns, IPADDR_TYPE_V4);
    dhcps_dns_setserver(s_lanDhcps[i], &dns);
  }
}

// Forced link speed (eth.speed 100 or 10), W5500 only. Autonegotiation off and
// half duplex: an autonegotiating partner falls back to parallel detection,
// which always picks half duplex, so a forced full duplex would mismatch.
// 10BASE-T also needs less transmit power than 100BASE-TX. The IDF requires
// the driver to be stopped while these are changed.
static void ethForceSpeed(uint8_t mbps) {
  esp_eth_handle_t h = ETH.handle();
  if (!h) return;
  bool an = false;
  eth_speed_t sp = mbps == 10 ? ETH_SPEED_10M : ETH_SPEED_100M;
  eth_duplex_t dx = ETH_DUPLEX_HALF;
  esp_err_t r = esp_eth_stop(h);
  if (r == ESP_OK) r = esp_eth_ioctl(h, ETH_CMD_S_AUTONEGO, &an);
  if (r == ESP_OK) r = esp_eth_ioctl(h, ETH_CMD_S_SPEED, &sp);
  if (r == ESP_OK) r = esp_eth_ioctl(h, ETH_CMD_S_DUPLEX_MODE, &dx);
  esp_err_t r2 = esp_eth_start(h);
  // esp_eth_stop/start post STOP and START events that the Arduino ETH class handles in the event
  // task (STOP clears its static-IP flag): let them run before ethBegin() sets the address.
  delay(300);
  if (r == ESP_OK && r2 == ESP_OK) logf("eth: link forced to %u Mbps half duplex (autonegotiation off)", mbps);
  else logf("eth: forcing %u Mbps FAILED (%s / start %s), autonegotiating", mbps, esp_err_to_name(r), esp_err_to_name(r2));
}

static void ethBegin() {
#ifdef HLR_BOARD_XIAO
  return;   // no Ethernet on the XIAO: its free GPIOs are taken by the HaLow module
#endif
  if (cfg.eth.mode == ETH_OFF) return;
  const EthCfg &e = cfg.eth;
  // Find the chip. A W5500 answers VERSIONR=0x04; a W5100 answers its RTR/RCR
  // reset values after a soft reset. Each probe is harmless to the other chip.
  EthChip chip = ETH_CHIP_AUTO;
  if (e.chip != ETH_CHIP_W5100) {
    int ver = w5500Probe(e);
    logf("eth: W5500 probe VERSIONR=0x%02X (%s)", ver, ver == 0x04 ? "ok" : "no response");
    if (ver == 0x04) chip = ETH_CHIP_W5500;
  }
  if (chip == ETH_CHIP_AUTO && e.chip != ETH_CHIP_W5500) {
    if (e.chip == ETH_CHIP_W5100) {   // the W5500 probe did not run: reset and start the bus here
      ethHwReset(e);
      pinMode(e.pinCs, OUTPUT);
      digitalWrite(e.pinCs, HIGH);
      s_ethSpi.begin(e.pinSck, e.pinMiso, e.pinMosi);
    }
    bool found = w5100Probe(s_ethSpi, e.pinCs);
    logf("eth: W5100 probe %s", found ? "ok" : "no response");
    if (found) chip = ETH_CHIP_W5100;
  }
  if (chip == ETH_CHIP_AUTO) {
    // Nothing answered. Still try the configured (or W5500) driver: its own init
    // check fails cleanly, and a chip that was just slow to power up may answer.
    chip = e.chip == ETH_CHIP_W5100 ? ETH_CHIP_W5100 : ETH_CHIP_W5500;
    logf("eth: no Ethernet chip answered on SPI (check wiring / power, pins CS=%d SCK=%d MOSI=%d MISO=%d RST=%d INT=%d)",
         e.pinCs, e.pinSck, e.pinMosi, e.pinMiso, e.pinRst, e.pinInt);
  }
  bool w5100 = chip == ETH_CHIP_W5100;
  // Checked before ETH.begin(): without the wrap the real W5500 driver would run
  // against the W5100, fail its own init and only report a generic failure.
  if (w5100 && !w5100WrapActive()) {
    logf("eth: this firmware was linked without the W5100 driver (--wrap flags missing; build with build.ps1)");
    s_ethSpi.end();
    return;
  }
  uint8_t mhz = w5100 && e.spiMhz > 13 ? 13 : e.spiMhz;   // W5100: SCLK >= 70 ns; 13 MHz leaves rounding margin
  w5100Select(w5100, &s_ethSpi, e.pinCs, e.pinRst, (uint32_t)mhz * 1000000u);
  // The W5100 driver always polls (common W5100 modules have no INT pin), so it
  // gets no IRQ pin; the W5500 uses INT when one is configured.
  bool ok = ETH.begin(ETH_PHY_W5500, 1, e.pinCs, w5100 ? -1 : e.pinInt, e.pinRst, s_ethSpi, mhz);
  if (!ok) {
    logf("eth: %s init FAILED (check wiring / power, pins CS=%d SCK=%d MOSI=%d MISO=%d RST=%d INT=%d)",
         w5100 ? "W5100" : "W5500", e.pinCs, e.pinSck, e.pinMosi, e.pinMiso, e.pinRst, e.pinInt);
    ETH.end();   // otherwise the half-started driver keeps polling and logging errors
    s_ethSpi.end();
    w5100Select(false, nullptr, -1, -1, 0);
    return;
  }
  s_ethChip = chip;
  logf("eth: %s driver started, SPI %u MHz%s", w5100 ? "W5100" : "W5500", mhz,
       w5100 ? " (polled; the W5100 has no link status)" : "");
  s_ethStarted = true;
  if (!w5100 && e.speed) ethForceSpeed(e.speed);
  ETH.setHostname(cfg.sys.hostname);
  const WanCfg wan = configUplinkWan(cfg, WAN_ETH);   // its own addressing as an uplink
  if (e.mode == ETH_LAN) {
    ETH.config(e.lan.ip, e.lan.ip, e.lan.mask, lanDnsFor(LAN_ETH));
    logf("eth: LAN %s/%s", e.lan.ip.toString().c_str(), e.lan.mask.toString().c_str());
  } else if (!wan.dhcp) {
    ETH.config(wan.ip, wan.gw, wan.mask, wan.dns1, wan.dns2);
    logf("eth: WAN static %s gw %s", wan.ip.toString().c_str(), wan.gw.toString().c_str());
  } else {
    logf("eth: WAN DHCP client");
  }
}

// ---------------------------------------------------------------------------
// 2.4 GHz Wi-Fi
// ---------------------------------------------------------------------------

static void wifiApDhcpSetup() {
  esp_netif_t *ap = WiFi.AP.netif();
  if (!ap) return;
  const LanCfg &l = cfg.wifi.lan;
  esp_netif_dhcps_stop(ap);
  dhcps_lease_t lease;
  lease.enable = true;
  lease.start_ip.addr = (uint32_t)l.dhcpStart;
  lease.end_ip.addr = (uint32_t)l.dhcpEnd;
  esp_err_t le = esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_REQUESTED_IP_ADDRESS, &lease, sizeof(lease));
  uint32_t lt = l.leaseMin;
  esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_IP_ADDRESS_LEASE_TIME, &lt, sizeof(lt));
  dhcps_offer_t offerDns = OFFER_DNS;
  esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offerDns, sizeof(offerDns));
  esp_netif_dns_info_t dns = {};
  dns.ip.type = ESP_IPADDR_TYPE_V4;
  dns.ip.u_addr.ip4.addr = (uint32_t)lanDnsFor(LAN_WIFI);
  esp_netif_set_dns_info(ap, ESP_NETIF_DNS_MAIN, &dns);
  s_lanDnsApplied = dns.ip.u_addr.ip4.addr;
  if (l.dhcp) {
    esp_err_t err = esp_netif_dhcps_start(ap);
    bool started = err == ESP_OK || err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED;
    if (started) clientsDhcpServerStarted();
    if (le == ESP_OK)
      logf("wifi: AP DHCP server %s - %s (%s)", l.dhcpStart.toString().c_str(), l.dhcpEnd.toString().c_str(),
           started ? "ok" : esp_err_to_name(err));
    else
      logf("wifi: DHCP pool %s - %s rejected by esp_netif (%s); server %s with its default pool",
           l.dhcpStart.toString().c_str(), l.dhcpEnd.toString().c_str(), esp_err_to_name(le), started ? "running" : "FAILED");
  }
}

static void staConnect() {
  if (s_staBlock) return;   // parked (netWifiBlock)
  const WifiCfg &w = cfg.wifi;
  // AP+client share one radio and the AP follows the uplink's channel; searching
  // only on the AP channel keeps the AP on-air while (re)connecting.
  int32_t ch = w.mode == WIFI_APSTA_M ? w.apChannel : 0;
  WiFi.begin(w.staSsid, w.staPass[0] ? w.staPass : nullptr, ch);
}

// Several uplinks: park the Wi-Fi client (cold standby, link test fault, subnet overlapping a
// LAN), or reconnect it once no reason is left.
void netWifiBlock(uint8_t reason, bool on) {
  uint8_t was = s_staBlock, m = on ? (was | reason) : (was & ~reason);
  if (m == was) return;
  s_staBlock = m;
  if (on) {
    s_staRetryAt = 0;
    logf("wifi: client parked (%s)", reason == BLOCK_COLD    ? "cold standby"
                                     : reason == BLOCK_FAULT ? "test fault"
                                                             : "subnet overlaps a LAN");
    // not WiFi.disconnect(): it does nothing unless connected, and a connect under way must end too
    esp_wifi_disconnect();
  } else if (!m) {
    logf("wifi: client unparked, connecting");
    s_staBackoffMs = 5000;
    staConnect();
  }
}

uint8_t netWifiBlocked() { return s_staBlock; }

String netWifiStaReason() {
  uint8_t r = s_staLastReason;
  if (!r) return "";
  if (r == WIFI_REASON_NO_AP_FOUND)   // apsta searches the AP channel only (staConnect)
    return cfg.wifi.mode == WIFI_APSTA_M ? "not found on channel " + String(cfg.wifi.apChannel) : "not found";
  if (r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || r == WIFI_REASON_HANDSHAKE_TIMEOUT) return "wrong password";
  return "reason " + String(r);
}

#if HLR_HALOW_MORSE
// ---------------------------------------------------------------------------
// Hardware entropy for the Morse backend.
//
// Everything random in the Morse stack (the SAE/WPA3 commit scalar and mask, the
// EAPOL nonces, the seed of its CTR_DRBG) comes from esp_random() via
// mmhal_random_u32(). On the ESP32-S3, esp_random() is only a true RNG while the
// Wi-Fi/BT RF subsystem is running; with the 2.4 GHz radio off (always on the XIAO,
// and on an RC32 + Morse build with wifi.mode "off") it is a pseudo-random generator,
// and the HaLow key exchange would not be secure. bootloader_random_enable() turns
// on the SAR-ADC internal-noise entropy source that IDF documents for exactly this
// case ("RF subsystem disabled"), so SAE is secure with the radio off.
//
// The SAR-ADC source must not run while the RF subsystem or the ADC is in use:
//  - Wi-Fi stays off for the whole boot (config changes apply at a reboot): the
//    source stays on. The chip temperature sensor is installed first, because its
//    one-time install claims and resets the APB SAR-ADC block; later readings only
//    touch the separate TSENS registers. Nothing else uses the ADC.
//  - Wi-Fi will start (RC32 + Morse): the source is on only while the HaLow driver
//    starts and seeds its DRBG, and wifiBegin() turns it off right before WiFi.mode();
//    from then on the running RF subsystem feeds esp_random().
// The default RC32 build (Heltec library) does not do any of this.
// ---------------------------------------------------------------------------
static bool s_sarEntropy = false;

static void entropyBegin() {
  bool keep = !configBoardHasWifi() || cfg.wifi.mode == WIFI_OFF_M;
  if (keep) (void)temperatureRead();
  bootloader_random_enable();
  s_sarEntropy = true;
  logf("rng: SAR-ADC entropy source on (%s)", keep ? "2.4 GHz radio off" : "until Wi-Fi starts");
}

static void entropyEndForRf() {
  if (!s_sarEntropy) return;
  bootloader_random_disable();
  s_sarEntropy = false;
  logf("rng: SAR-ADC entropy source off, Wi-Fi RF takes over");
}
#endif

#ifndef HLR_WIFI_DYN_TX_BUFS
#define HLR_WIFI_DYN_TX_BUFS 16
#endif
// Initialise the Wi-Fi driver ourselves, before the Arduino library does it with its own
// buffer counts (WiFiGeneric.cpp wifiLowLevelInit: 32 dynamic TX buffers). TX buffers are
// copies in internal DMA RAM (~1.7 KB each) held until the frame is sent or acked, so a
// busy or sleeping AP client could pin ~55 KB of internal RAM; HaLow-fed traffic does not
// need 32. RX buffers are left as Arduino sets them (they prefer PSRAM). esp_wifi_init()
// returns early once initialised, so Arduino's later call keeps this configuration.
static void wifiPreInit() {
  if (!Network.begin()) return;   // event loop + esp_netif, idempotent
  wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
  wc.static_rx_buf_num = 4;
  wc.dynamic_rx_buf_num = 32;
  wc.tx_buf_type = 1;
  wc.static_tx_buf_num = 0;
  wc.dynamic_tx_buf_num = HLR_WIFI_DYN_TX_BUFS;
  wc.cache_tx_buf_num = 0;
  esp_err_t e = esp_wifi_init(&wc);
  if (e != ESP_OK) logf("wifi: driver pre-init failed (%s), using the library defaults", esp_err_to_name(e));
}

static void wifiBegin() {
  WifiCfg &w = cfg.wifi;
#ifdef HLR_BOARD_XIAO
  // The XIAO build keeps the 2.4 GHz radio fully off: the Wi-Fi driver is never
  // initialised (validation only allows wifi.mode "off"). If anything did start it,
  // stop it again.
  wifi_mode_t cur;
  if (esp_wifi_get_mode(&cur) == ESP_OK) {
    esp_wifi_stop();
    esp_wifi_deinit();
  }
  logf("wifi: 2.4 GHz radio off (XIAO build)");
  return;
#endif
  if (w.mode == WIFI_OFF_M) {
    WiFi.mode(WIFI_OFF);
    return;
  }
  WiFi.setHostname(cfg.sys.hostname);
#if HLR_HALOW_MORSE
  entropyEndForRf();   // the SAR-ADC entropy source must be off before the RF subsystem starts
#endif
  wifi_mode_t m = w.mode == WIFI_AP_M ? WIFI_AP : w.mode == WIFI_STA_M ? WIFI_STA : WIFI_AP_STA;
  wifiPreInit();
  if (!WiFi.mode(m)) { logf("wifi: mode set failed"); return; }
  WiFi.setSleep(false);
  s_wifiStarted = true;
  if (w.txPowerQdBm >= 8 && w.txPowerQdBm <= 84) esp_wifi_set_max_tx_power(w.txPowerQdBm);

  if (w.mode == WIFI_AP_M || w.mode == WIFI_APSTA_M) {
    if (!WiFi.softAP(w.apSsid, w.apPass[0] ? w.apPass : nullptr, w.apChannel, w.apHidden, w.apMaxClients)) {
      logf("wifi: softAP start FAILED");
    } else {
      WiFi.softAPConfig(w.lan.ip, w.lan.ip, w.lan.mask);
      wifiApDhcpSetup();
      logf("wifi: AP '%s' ch %u, %s/%s", w.apSsid, w.apChannel, w.lan.ip.toString().c_str(),
           w.lan.mask.toString().c_str());
    }
  }
  if (w.mode == WIFI_STA_M || w.mode == WIFI_APSTA_M) {
    const WanCfg wan = configUplinkWan(cfg, WAN_WIFI);
    if (!wan.dhcp) WiFi.config(wan.ip, wan.gw, wan.mask, wan.dns1, wan.dns2);
    // Our own backoff instead of Arduino's immediate retries: in AP+client mode every
    // connect attempt scans away from the AP's channel, so a failing uplink retried
    // every few seconds makes the AP unusable for its clients.
    WiFi.setAutoReconnect(false);
    if (g_ulRecord && !uplinksWifiWantedAtBoot()) {   // a cold standby behind another uplink
      s_staBlock = s_staBlock | BLOCK_COLD;
      logf("wifi: cold standby, client connects only when needed");
    } else {
      staConnect();
      logf("wifi: connecting to '%s' (%s)", w.staSsid, wan.dhcp ? "DHCP" : "static");
    }
  }
}

// ---------------------------------------------------------------------------
// HaLow
// ---------------------------------------------------------------------------

#if HLR_HALOW_MORSE
// Morse backend (halow_morse.cpp): HaLow station only. Runs in the "halow" task.
static void halowEvent(HlrHalowEvent ev) {
  logf("halow: %s", HalowM.eventName(ev));
  if (ev == HLR_HEV_GOT_IP && configWanIf(cfg) == WAN_HALOW) {
    learnWanDns(HalowM.dnsIP(0), HalowM.dnsIP(1));
  }
  scheduleRouting();
}

static void halowBegin() {
  HalowCfg &h = cfg.halow;
  if (h.mode == HALOW_OFF) return;
#ifdef HLR_TEST_HALOW_OFF
  // a deliberately broken test image (build.ps1 -ExtraDefines "-DHLR_TEST_HALOW_OFF=1"): its firmware
  // verify must fail (no HaLow uplink / AP) and roll it back (tests/hil.py mgmt, tier ota)
  logf("halow: TEST IMAGE (HLR_TEST_HALOW_OFF): HaLow left off");
  return;
#endif

#ifdef HT_RC3268
  pinMode(HALOW_LDO_CTRL, OUTPUT);
  digitalWrite(HALOW_LDO_CTRL, HALOW_LDO_ENABLE);
  delay(20);
#endif

  // validation allows only "off" and "sta" on Morse builds
  const WanCfg wan = configUplinkWan(cfg, WAN_HALOW);
  HalowMorseParams p{};
  strlcpy(p.region, h.region, sizeof(p.region));
  strlcpy(p.ssid, h.ssid, sizeof(p.ssid));
  strlcpy(p.pass, h.pass, sizeof(p.pass));
  p.dhcp = wan.dhcp;
  p.ip = wan.ip;
  p.mask = wan.mask;
  p.gw = wan.gw;
  p.dns1 = wan.dns1;
  p.dns2 = wan.dns2;
  p.txPowerDbm = h.txPowerDbm;
  p.pinned = baseSelBootPin(p.bssid);   // the BASE selector's boot pin (false: any AP with the SSID)
  HalowM.beginSta(p, halowEvent, 10000);   // <= 10 s, then setup() continues regardless
  memset(p.pass, 0, sizeof(p.pass));
  logf("halow: STA '%s' region %s (%s), Morse backend %s", h.ssid, h.region, wan.dhcp ? "DHCP" : "static",
       HalowM.stateName());
  // s_halowStarted is set by netLoop() once the backend is running
}
#else
static void halowLeaseCb(IPAddress ip, const uint8_t mac[6]) {
  leaseRecord(LAN_HALOW, mac, (uint32_t)ip);
}

static void halowEvent(HaLowEvent_t ev) {
  logf("halow: %s", HaLow.eventName(ev));
  // HaLow as a configured uplink, not only as the primary: it is the uplink in use when the
  // primary's interface did not start
  // not on a mesh point with a selected gateway: lwIP's list then holds the mesh DNS we set
  if (ev == ARDUINO_HALOW_EVENT_GOT_IP && configIsUplink(cfg, WAN_HALOW) && !uplinksMulti() && !meshgwPointActive()) {
    learnWanDns(HaLow.dnsIP(0), HaLow.dnsIP(1));
  }
  scheduleRouting();   // as the Morse backend does: route / DNS follow the link at once
  uplinksKick();
}

// STA association through halow_sta.cpp instead of HaLow.begin(); the library's status and
// events are driven from here so HaLow.status(), its onEvent callbacks and netmgr see the same
// connected STA as with begin(). Runs on the Morse driver thread: must not block (mmwlan.h),
// unlike begin()'s own callback, which waits forever for room in the event queue.
static volatile uint32_t s_hevDropped = 0;
static void heltecStaSink(enum mmwlan_sta_state st) {
  int32_t ev = st == MMWLAN_STA_CONNECTED    ? HALOW_EVENT_STA_CONNECTED
               : st == MMWLAN_STA_CONNECTING ? HALOW_EVENT_STA_CONNECTING
                                             : HALOW_EVENT_STA_DISCONNECTED;
  if (esp_event_post(HALOW_EVENTS, ev, nullptr, 0, 0) == ESP_OK) return;
  // queue full: no direct status write here, the events still queued would overwrite it;
  // netLoop posts a reconcile behind them (halowReconcile)
  s_hevDropped = s_hevDropped + 1;
}

// After dropped STA events: runs on the event task behind the events queued before it, so
// the driver's real state wins. Link up (mmipal) is what the library's GOT_IP reports;
// HaLow.localIP() cannot be used, it reads 0 unless the status already is WL_CONNECTED.
ESP_EVENT_DEFINE_BASE(HLR_STA_EVENTS);
static void halowReconcile(void *, esp_event_base_t, int32_t, void *) {
  wl_status_t w = halowStaState() != MMWLAN_STA_CONNECTED   ? WL_DISCONNECTED
                  : mmipal_get_link_state() == MMIPAL_LINK_UP ? WL_CONNECTED
                                                             : WL_IDLE_STATUS;
  HalowSTAClass::_setStatus(w);
  scheduleRouting();
}

static void halowBegin() {
  HalowCfg &h = cfg.halow;
  if (h.mode == HALOW_OFF) return;
#ifdef HLR_TEST_HALOW_OFF
  // a deliberately broken test image (build.ps1 -ExtraDefines "-DHLR_TEST_HALOW_OFF=1"): its firmware
  // verify must fail (no HaLow uplink / AP) and roll it back (tests/hil.py mgmt, tier ota)
  logf("halow: TEST IMAGE (HLR_TEST_HALOW_OFF): HaLow left off");
  return;
#endif

#ifdef HT_RC3268
  pinMode(HALOW_LDO_CTRL, OUTPUT);
  digitalWrite(HALOW_LDO_CTRL, HALOW_LDO_ENABLE);
  delay(20);
#endif

  HaLow.onEvent(halowEvent);
  const char *pass = h.pass[0] ? h.pass : nullptr;
  bool isLan = h.mode == HALOW_AP || h.mode == HALOW_MESH_GW;
  const WanCfg wan = configUplinkWan(cfg, WAN_HALOW);   // STA / mesh point: its own addressing

  if (isLan) {
    IPAddress dns = lanDnsFor(LAN_HALOW);
    HaLow.config(h.lan.ip, h.lan.ip, h.lan.mask, dns, netUpstreamDns(1));
  } else if (!wan.dhcp) {
    HaLow.config(wan.ip, wan.gw, wan.mask, wan.dns1, wan.dns2);
  }
  if (h.mode == HALOW_AP) {
    if (h.beaconTU) HaLow.setBeaconIntervalTUs(h.beaconTU);
    if (h.dtim) HaLow.setDtimPeriod(h.dtim);
    HaLow.setMaxStas(h.maxStas);
  }

  HaLow.init(h.region);
  memguardHalowUp();
  if (h.mode == HALOW_STA) {
    // Heltec's library switches 802.11 power save off for an AP and a mesh, but not for this firmware's own
    // station start: the radio chip slept between frames, and every few minutes of traffic it did not wake
    // up again ("Failed to write page", 1.10.2). A router wants it off anyway, for the latency.
    if (mmwlan_set_power_save_mode(MMWLAN_PS_DISABLED) != MMWLAN_SUCCESS) logf("halow: power save could not be switched off");
    // A chip that stops answering nevertheless is found by the driver's health check. Its default of
    // 60-120 s is later than this firmware's own link check (40 s), whose re-association hangs on a dead
    // chip. An AP keeps the default.
    mmwlan_set_health_check_interval(10000, 15000);
  }
  if (h.txPowerDbm) {
    // can only lower the power below the regulatory maximum; useful for short links
    // and bench setups where full power saturates the other radio's receiver
    enum mmwlan_status ps = mmwlan_override_max_tx_power(h.txPowerDbm);
    logf("halow: max TX power %u dBm (%s)", h.txPowerDbm, ps == MMWLAN_SUCCESS ? "ok" : "not applied");
  }

  bool ok = false;
  switch (h.mode) {
    case HALOW_AP:
      ok = HaLow.AP(h.ssid, pass, h.channel, h.bwMhz, h.maxStas);
      logf("halow: AP '%s' region %s ch %u bw %u MHz -> %s", h.ssid, h.region, h.channel, h.bwMhz, ok ? "ok" : "FAILED");
      break;
    case HALOW_STA: {
      // What HaLow.begin() sets for the rest of the library: the VIF (macAddress) and the
      // status, whose event group is created here, before the driver thread can race its
      // lazy creation. WL_STOPPED until the first event, as after begin().
      halow_mode = MMWLAN_VIF_STA;
      HalowSTAClass::_setStatus(WL_STOPPED);
      if (esp_event_handler_register(HLR_STA_EVENTS, 0, halowReconcile, nullptr) != ESP_OK)
        logf("halow: STA reconcile handler not registered");
      halowStaSetChannelList(mmwlan_lookup_regulatory_domain(get_regulatory_db(), h.region));
      uint8_t pin[6];   // the BASE selector's boot pin (false: any AP with the SSID)
      bool pinned = baseSelBootPin(pin);
      enum mmwlan_status st = halowStaStart(h.ssid, h.pass, pinned ? pin : nullptr, heltecStaSink);
      ok = true;   // a failed enable is retried by halowStaService()
      logf("halow: STA connecting to '%s' region %s (%s), scan back-off <= %u s%s", h.ssid, h.region,
           wan.dhcp ? "DHCP" : "static", (unsigned)HLR_HALOW_SCAN_LIMIT_S, st == MMWLAN_SUCCESS ? "" : ", enable FAILED");
      break;
    }
    case HALOW_MESH_GW:
    case HALOW_MESH_POINT: {
      uint8_t peers[4][MMWLAN_MAC_ADDR_LEN];
      size_t n = 0;
      for (int i = 0; i < 4; i++)
        if (h.meshPeers[i][0] && parseMac(h.meshPeers[i], peers[n])) n++;
      if (n) HaLow.meshSetPeerWhitelist(peers, n);
      ok = HaLow.meshBegin(h.ssid, pass, h.channel, h.bwMhz, h.region);
      logf("halow: mesh %s '%s' ch %u bw %u MHz whitelist %u -> %s", h.mode == HALOW_MESH_GW ? "gateway" : "point",
           h.ssid, h.channel, h.bwMhz, (unsigned)n, ok ? "ok" : "FAILED");
      break;
    }
    default: break;
  }
  s_halowStarted = ok;
  s_halowNif = nullptr;   // looked up again by halowApNif()
  s_halowNifRetryAt = millis();
  if (ok && isLan) HaLow.setDhcpLeaseCallback(halowLeaseCb);
}
#endif

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

static void onNetEvent(arduino_event_id_t event, arduino_event_info_t info) {
  switch (event) {
    case ARDUINO_EVENT_ETH_CONNECTED:
      s_ethLinkUp = true;
      logf("eth: link up %u Mbps %s", ETH.linkSpeed(), ETH.fullDuplex() ? "full" : "half");
      tcpip_callback(lanDhcpStartCb, (void *)(uintptr_t)LAN_ETH);
      break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
      s_ethLinkUp = false;
      logf("eth: link down");
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      logf("eth: got IP %s gw %s", ETH.localIP().toString().c_str(), ETH.gatewayIP().toString().c_str());
      if (cfg.eth.mode == ETH_WAN && !uplinksMulti()) learnWanDns(ETH.dnsIP(0), ETH.dnsIP(1));
      tcpip_callback(lanDhcpStartCb, (void *)(uintptr_t)LAN_ETH);
      break;
    case ARDUINO_EVENT_ETH_LOST_IP: logf("eth: lost IP"); break;
    case ARDUINO_EVENT_WIFI_STA_CONNECTED: logf("wifi: connected to '%s'", cfg.wifi.staSsid); break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      uint8_t r = info.wifi_sta_disconnected.reason;
      if (r != s_staLastReason) logf("wifi: disconnected (reason %u)%s", r, s_staBlock ? "" : ", retrying with backoff");
      s_staLastReason = r;
      if (!s_staBlock && (cfg.wifi.mode == WIFI_STA_M || cfg.wifi.mode == WIFI_APSTA_M)) {
        s_staRetryAt = millis() + s_staBackoffMs;
        if (!s_staRetryAt) s_staRetryAt = 1;
        s_staBackoffMs = min(s_staBackoffMs * 2, (uint32_t)300000);
      }
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      s_staBackoffMs = 5000;
      s_staRetryAt = 0;
      s_staLastReason = 0;
      logf("wifi: got IP %s gw %s", WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str());
      if (!uplinksMulti()) learnWanDns(WiFi.dnsIP(0), WiFi.dnsIP(1));
      break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      if (refuseBlocked(info.wifi_ap_staconnected.mac, info.wifi_ap_staconnected.aid)) break;
      logf("wifi: AP client %s joined", macStr(info.wifi_ap_staconnected.mac).c_str());
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      if (!wifiBlocked(info.wifi_ap_stadisconnected.mac)) logf("wifi: AP client %s left", macStr(info.wifi_ap_stadisconnected.mac).c_str());
      break;
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED:
      leaseRecord(LAN_WIFI, info.wifi_ap_staipassigned.mac, info.wifi_ap_staipassigned.ip.addr);
      break;
    default: break;
  }
  scheduleRouting();
  uplinksKick();
}

// ---------------------------------------------------------------------------
// Restart record: why the firmware restarted itself (status sys.last_restart).
// esp_reset_reason() only says "software"; this tells a watchdog restart from a
// config apply or a user reboot, which the tests (and users) need to see.
// ---------------------------------------------------------------------------

#define RST_MAGIC 0x48525354u   // "HRST"
RTC_NOINIT_ATTR static uint32_t s_rstMagic;
RTC_NOINIT_ATTR static uint32_t s_rstCause;
RTC_NOINIT_ATTR static uint32_t s_rstUptime;
// halow_assert: the HaLow driver's MMOSAL_ASSERT (its file id and line); software: any other
// esp_restart() that wrote no record (the task that called it, see rstShutdown)
static const char *const kRestartCause[RST_COUNT] = {"", "halow_wd", "wan_wd", "config", "reboot", "factory", "ota", "dfu",
                                                          "mesh_repeer", "halow_down", "config_revert", "fw_rollback",
                                                          "loop_stuck", "halow_assert", "software"};
RTC_NOINIT_ATTR static uint32_t s_rstWhere;   // loop_stuck: the loop module (loopwd.h)
RTC_NOINIT_ATTR static uint32_t s_rstD1, s_rstD2;   // halow_assert: file id, line
RTC_NOINIT_ATTR static char s_rstTask[16];         // software: the task that called esp_restart()
static uint8_t s_lastRstCause = RST_NONE;   // the record this boot started from (RST_NONE = none)
static uint32_t s_lastRstUptime = 0;
static uint8_t s_lastRstWhere = 0;
static uint32_t s_lastRstD1 = 0, s_lastRstD2 = 0;
static char s_lastRstTask[16] = "";

// Valid only right after our own restart: RTC RAM is random after power-on, and a
// record left by a restart that never happened (a panic during the delay) is stale.
static void restartRecordTake() {
  if (esp_reset_reason() == ESP_RST_SW && s_rstMagic == RST_MAGIC && s_rstCause > RST_NONE && s_rstCause < RST_COUNT) {
    s_lastRstCause = (uint8_t)s_rstCause;
    s_lastRstUptime = s_rstUptime;
    s_lastRstWhere = s_rstCause == RST_LOOP_STUCK && s_rstWhere < LP_COUNT ? (uint8_t)s_rstWhere : 0;
    if (s_rstCause == RST_HALOW_ASSERT) {
      s_lastRstD1 = s_rstD1;
      s_lastRstD2 = s_rstD2;
    }
    if (s_rstCause == RST_UNRECORDED) {
      memcpy(s_lastRstTask, s_rstTask, sizeof(s_lastRstTask) - 1);
      for (char &c : s_lastRstTask) if (c && (c < ' ' || c > '~')) c = '?';
    }
  }
  s_rstMagic = 0;
}

// Every esp_restart() runs this (in the calling task) first. A restart that wrote no record of its
// own (an assert in a library, anything not ours) is recorded as "software" with the task that called
// it and the uptime: before 1.10.1 such a restart left nothing to go by.
static void rstShutdown() {
  if (s_rstMagic == RST_MAGIC) return;   // a cause was recorded in this boot
  netRestartRecord(RST_UNRECORDED);
  const char *t = pcTaskGetName(nullptr);
  memset(s_rstTask, 0, sizeof(s_rstTask));
  if (t) strncpy(s_rstTask, t, sizeof(s_rstTask) - 1);
  char b[64];
  snprintf(b, sizeof(b), "restart from task %s, no cause recorded", s_rstTask);
  logLastWords(b);
}

// The HaLow driver's assert handler (linker --wrap, build.ps1): MMOSAL_ASSERT logs the failure
// (file id, line) into preserved_failure_info, which this build zeroes at boot, then calls this. The
// record is kept in RTC memory, then the driver's own handler prints a backtrace and restarts in 1 s.
struct MmFailureInfo { uint32_t pc, lr, fileid, line, platform[4]; };
struct MmPreserved { uint32_t magic, count, displayed; MmFailureInfo info[4]; };   // MAX_FAILURE_RECORDS 4
extern "C" MmPreserved preserved_failure_info;
extern "C" void __real_mmosal_impl_assert(void);
extern "C" void __wrap_mmosal_impl_assert(void) {
  const MmPreserved &p = preserved_failure_info;
  const MmFailureInfo *f = p.magic == 0xabcd1234u && p.count ? &p.info[(p.count - 1) & 3] : nullptr;
  netRestartRecord(RST_HALOW_ASSERT);
  s_rstD1 = f ? f->fileid : 0;
  s_rstD2 = f ? f->line : 0;
  halowLogLastWords();   // what the driver said before, if the loop is stuck and did not write it to the log
  logLastWords("halow: MMOSAL assert in the HaLow driver, restarting");
  __real_mmosal_impl_assert();
}

// The record alone. Every deliberate restart writes one; from 1.10.1 an MMOSAL assert records
// halow_assert and any other esp_restart() "software" with its task (rstShutdown).
void netRestartRecord(uint8_t cause) {
  s_rstMagic = RST_MAGIC;
  s_rstCause = cause;
  s_rstUptime = millis() / 1000;
  s_rstWhere = 0;
}

void netRestartRecordWhere(uint8_t cause, uint8_t where) {
  netRestartRecord(cause);
  s_rstWhere = where;
}

uint8_t netLastRestartCause() { return s_lastRstCause; }

void netRestart(uint8_t cause) {
  netRestartRecord(cause);
  delay(200);   // let the last log line / serial reply / HTTP response out
  ESP.restart();
}

// ---------------------------------------------------------------------------
// HaLow link-health watchdog (HaLow client / mesh point as an uplink)
//
// Seen on hardware: after the AP restarts, the station sometimes re-associates
// into a state where it reports "connected" and keeps its IP, but no data passes
// in either direction until the station side is restarted. While HaLow is an
// uplink and claims to be connected, ping its gateway every 10 s; after 4
// consecutive failures (~40 s) restart, which reliably clears the condition.
// HaLow STA first re-associates once (cheaper, keeps the other interfaces up) and
// restarts only if the gateway still does not answer ~40 s after that, or the link is
// not back (WL_CONNECTED) within 60 s of the re-association; a mesh point
// (also a HaLow uplink, but no STA association to redo) restarts straight away.
//
// With several uplinks the uplink engine probes HaLow anyway, so its replies replace the
// ping: a check passes when the gateway, or with the internet probe on an internet host,
// answered over HaLow within the last probe round. A restart then also weighs the other
// uplinks (halowWdEscalate): while another one is healthy, the unit restarts only for a
// HaLow that is the uplink it should be using, and only once HaLow has been stuck for
// 10 min; a stuck backup HaLow never restarts the unit and is re-associated every 10 min.
// ---------------------------------------------------------------------------

// Consecutive watchdog restarts, kept across restarts in RTC memory, so a
// gateway that never answers (e.g. a wrong static gateway) cannot cause an
// endless restart loop: after 3 attempts the watchdog stands down until the
// gateway has answered once.
#define WD_MAGIC 0x48414C57u   // "HALW"
RTC_NOINIT_ATTR static uint32_t s_wdMagic;
RTC_NOINIT_ATTR static uint32_t s_wdRestarts;
static const uint32_t WD_MAX_RESTARTS = 3;
static bool s_wdGaveUp = false;

static esp_ping_handle_t s_gwPing = nullptr;
static volatile bool s_gwPingOk = false, s_gwPingDone = false;
// several uplinks: the next check takes the engine's replies over HaLow as its result, where
// a ping would have been started (so one result per 10 s, the first 10 s after the link is up)
static bool s_gwProbeDue = false;
static uint8_t s_gwFails = 0;
// Re-associate once before restarting. Cleared only when the gateway answers (or, with several
// uplinks, at most every 10 min: for a stuck backup HaLow, halowWdEscalate, and for one back from
// losing the BASE by itself, halowLinkCheck): the link drops while re-associating, and that path
// wipes s_gwFails (see halowLinkCheck).
static bool s_wdReassocTried = false;
// set while a watchdog re-association is pending: on Morse it runs in the halow task, and a
// failed enable there only retries every 10 s, so the link check decides here
static uint32_t s_wdReassocAt = 0;
static const uint32_t WD_REASSOC_MS = 60000;
// status halow.wd: re-associations started since boot, and since when (millis(), 0 = not)
// the gateway has not answered. The episode survives the link drops in between: only an
// answer ends it. But a disassociated HaLow is not stuck: while it is away (not watched, and
// no watchdog re-association pending, which is the watchdog's own drop) the episode's clock
// stands still, from s_halowAwaySince (0 = not away) until it is watched again.
static uint32_t s_wdReassocs = 0;
static uint32_t s_halowStuckSince = 0;
static uint32_t s_halowAwaySince = 0;

// ms HaLow has been stuck in this episode, without the time it was away
static uint32_t halowStuckMs() {
  return s_halowStuckSince ? (s_halowAwaySince ? s_halowAwaySince : millis()) - s_halowStuckSince : 0;
}
// Several uplinks with another one healthy (halowWdEscalate): HaLow stuck this long restarts
// the unit if HaLow is the uplink to use; a backup HaLow is re-associated this often instead.
static const uint32_t WD_STUCK_RESTART_MS = 600000;
static_assert(BS_STUCK_REBOOT_S * 1000UL == WD_STUCK_RESTART_MS, "the BASE selector's stuck restart is this one");
static uint32_t s_halowLastReassoc = 0;   // millis() of the last re-association attempt
static uint8_t s_wdEscLogged = 0;         // the escalation line logged this episode: 1 restart planned, 2 backup

// A HaLow station without its link (halowDownCheck). Found on the bench (v1.7.0): after about 1
// BASE restart in 23, an RC32 station stayed unassociated for 5 to 20+ minutes, sometimes until it
// was restarted by hand. Once mmwlan_sta_enable() has succeeded, re-association is left to the SDK's
// supplicant; halowStaService only retries a failed enable and the gateway watchdog above runs only
// while the link is up, so nothing re-drove a supplicant that had stopped trying.
// No link (not WL_CONNECTED: not associated, or associated without an IP) for WD_DOWN_REASSOC_MS:
// (Heltec backend only, see halowDownCheck) re-associate (a full station disable/enable), then every WD_DOWN_REASSOC_EVERY_MS, every
// WD_DOWN_REASSOC_SLOW_MS after WD_DOWN_REASSOC_FAST attempts in one episode.
// Not associated (the driver's own state, so a DHCP problem never restarts) for WD_DOWN_RESTART_MS,
// and as long with no other healthy uplink: restart, with its own cap of WD_DOWN_MAX_RESTARTS in a
// row in RTC RAM (the gateway watchdog's budget is not touched), reset once the link is up. Only a
// station that has had its link (s_downHadLink, RTC RAM: kept across restarts, cleared at power-on and
// by a config save or factory reset) restarts: a unit with no BASE in range, factory defaults
// included, only re-associates now and then.
static const uint32_t WD_DOWN_REASSOC_MS = 180000, WD_DOWN_REASSOC_EVERY_MS = 600000, WD_DOWN_REASSOC_SLOW_MS = 1800000;
static const uint32_t WD_DOWN_RESTART_MS = 600000, WD_DOWN_MAX_RESTARTS = 3;
static const uint8_t WD_DOWN_REASSOC_FAST = 3;
#define WD_DOWN_MAGIC 0x48444F57u   // "HDOW"
RTC_NOINIT_ATTR static uint32_t s_downMagic;
RTC_NOINIT_ATTR static uint32_t s_downRestarts;   // restarts in a row by this ladder
RTC_NOINIT_ATTR static uint32_t s_downHadLink;    // 1: the station has had its link (see above)
static uint32_t s_halowDownSince = 0;       // millis() since the link has been down, 0 = up (or not watched)
static uint32_t s_halowAloneSince = 0;      // millis() since unassociated with no other healthy uplink, 0 = not
static uint32_t s_halowDownReassocAt = 0;   // millis() of this episode's latest re-association, 0 = none yet
static uint8_t s_downEpisodeReassocs = 0;   // re-associations in this episode
static uint32_t s_wdDownReassocs = 0;       // status halow.wd.down_reassocs: since boot
static bool s_downGaveUp = false;           // the cap logged this boot

// the capped restart (WD_MAX_RESTARTS across restarts, then stand down)
static void halowWdRestart(const char *why, uint8_t cause = RST_HALOW_WD) {
  if (s_wdMagic != WD_MAGIC) { s_wdMagic = WD_MAGIC; s_wdRestarts = 0; }   // power-on: RTC RAM is random
  if (s_wdRestarts < WD_MAX_RESTARTS) {
    s_wdRestarts++;
    logf("halow: %s; restarting to recover the link (%u/%u)", why, (unsigned)s_wdRestarts, (unsigned)WD_MAX_RESTARTS);
    netRestart(cause);
  } else if (!s_wdGaveUp) {
    s_wdGaveUp = true;
    logf("halow: gateway still unreachable after %u restarts; link watchdog paused (check the WAN gateway setting)",
         (unsigned)WD_MAX_RESTARTS);
  }
}

// The STA driver calls of the watchdog and the BASE selector (basesel.cpp has no backend #if):
// made here in the loop task on Heltec (its owner), queued to the halow task on Morse.
bool netHalowRunning() {
#if HLR_HALOW_MORSE
  return HalowM.state() == HalowMorseClass::RUNNING;
#else
  return s_halowStarted && cfg.halow.mode == HALOW_STA && halowStaRunning();
#endif
}

bool netHalowApServing() {
  return s_halowStarted && (cfg.halow.mode == HALOW_AP || cfg.halow.mode == HALOW_MESH_GW) && HLR_HALOW.status() == WL_CONNECTED;
}

bool netHalowRetarget(const uint8_t b[6]) {
#if HLR_HALOW_MORSE
  return HalowM.retarget(b);   // queued (MSG_TARGET); false: not running or the queue is full
#else
  if (!s_halowStarted) return false;
  halowStaSetTarget(b);
  // UNAVAILABLE = not running or held: nothing changed. Any other failure is a failed enable,
  // which halowStaService retries with the new pin already in s_args, so it counts as accepted
  // (as a queued Morse request does)
  return halowStaApplyTarget() != MMWLAN_UNAVAILABLE;
#endif
}

bool netHalowSelScan() {
  if (!netHalowRunning() || !halowScanClaim(HSO_SEL)) return false;
#if HLR_HALOW_MORSE
  bool ok = HalowM.selScan();   // MSG_SCAN_SEL: the halow task starts it
#else
  bool ok = halowScanStart(HSO_SEL, true, BS_SCAN_DWELL_MS) == MMWLAN_SUCCESS;
#endif
  if (!ok) halowScanRelease(HSO_SEL);   // a claim that never started (a no-op once the engine ran it)
  return ok;
}

bool netHalowReassociate(const char *why, bool fromSelector) {
#if HLR_HALOW_MORSE
  (void)why;
  bool ok = HalowM.reassociate(fromSelector ? REASSOC_SEL : REASSOC_WD);
#else
  bool ok = s_halowStarted && halowStaReassociate(why) == MMWLAN_SUCCESS;
#endif
  if (ok && fromSelector) s_wdReassocs++;   // the watchdog's own call site counts its own
  return ok;
}

uint32_t netHalowQueueDrops() {
#if HLR_HALOW_MORSE
  return HalowM.queueDrops();
#else
  return 0;
#endif
}

#if !HLR_HALOW_MORSE
// Several uplinks, a link test fault on the HaLow STA (loop task, its owner here): the station
// is off until released. A watchdog re-association still pending is moot meanwhile.
void netHalowHold(bool hold) {
  if (!s_halowStarted || cfg.halow.mode != HALOW_STA) return;
  if (hold) {
    s_wdReassocAt = 0;
    s_gwFails = 0;
  }
  halowStaHold(hold);
}
#endif

static void gwPingOk(esp_ping_handle_t, void *) { s_gwPingOk = true; }
static void gwPingEnd(esp_ping_handle_t, void *) { s_gwPingDone = true; }

// HaLow is checked whenever it is an uplink and associated, active or not: a stuck standby
// would otherwise only be found when it is needed (a link test fault takes it off the air)
static bool halowWatching() {
  return configIsUplink(cfg, WAN_HALOW) && s_halowStarted && HLR_HALOW.status() == WL_CONNECTED &&
         uplinksFaultOf(WAN_HALOW) != ULF_LINK;
}

// What a stuck HaLow leads to once re-associating has not helped (or cannot be done): the
// capped restart, unless several uplinks are in use and another one is healthy. Then a
// disassociated HaLow is not this escalation's business (the no-link ladder, halowDownCheck,
// handles a station that stays away); a stuck one
// that is the uplink to use restarts the unit after 10 min of being stuck, still capped; a
// stuck backup never does, and is re-associated every 10 min instead.
static void halowWdEscalate(const char *why) {
  WanIf backup = uplinksMulti() ? uplinksOtherHealthy(WAN_HALOW) : WAN_NONE;
  if (backup == WAN_NONE) {
    halowWdRestart(why);
    return;
  }
  if (!halowWatching()) return;
  uint32_t now = millis(), stuck = halowStuckMs();
  if (uplinksHalowIsTop()) {
    if (stuck >= WD_STUCK_RESTART_MS) {
      halowWdRestart(why);
    } else if (s_wdEscLogged != 1) {
      s_wdEscLogged = 1;
      logf("halow: %s; %s carries the traffic, restart in %u s unless HaLow recovers", why, wanIfName(backup),
           (unsigned)((WD_STUCK_RESTART_MS - stuck + 999) / 1000));
    }
    return;
  }
  if (s_wdEscLogged != 2) {
    s_wdEscLogged = 2;
    logf("halow: %s; HaLow is a backup uplink, not restarting", why);
  }
  if (now - s_halowLastReassoc >= WD_STUCK_RESTART_MS) s_wdReassocTried = false;   // the next failed check re-associates
}

// One check while HaLow is watched: ok = its gateway answered the ping (several uplinks:
// ulProbeHalowDataOk). True when it started a re-association: the link is going down, so
// no new check this tick.
static bool halowGwResult(bool ok) {
  if (s_wdMagic != WD_MAGIC) { s_wdMagic = WD_MAGIC; s_wdRestarts = 0; }   // power-on: RTC RAM is random
  if (ok) {
    if (s_gwFails >= 2) logf("halow: gateway reachable again");
    s_gwFails = 0;
    s_wdRestarts = 0;
    s_wdGaveUp = false;
    s_wdReassocTried = false;
    s_wdReassocAt = 0;
    s_halowStuckSince = 0;
    s_halowAwaySince = 0;
    s_wdEscLogged = 0;
    meshgwGwOk();   // a mesh point: the selected gateway is reachable, its PREQ episode over
    return false;
  }
  if (!s_halowStuckSince) {
    uint32_t t = millis();
    s_halowStuckSince = t ? t : 1;
  }
  // A mesh point whose gateway restarted keeps a peer link the gateway no longer has: a restart
  // is the only way to re-peer, so take it after 2 fresh failed checks instead of the whole
  // ladder. Only where the ladder would end in a restart too: not with a healthy other uplink.
  if (cfg.halow.mode == HALOW_MESH_POINT && !(uplinksMulti() && uplinksOtherHealthy(WAN_HALOW) != WAN_NONE) &&
      meshgwRepeerDue()) {
    s_gwFails = 0;
    halowWdRestart("the mesh gateway restarted and does not answer since (stale mesh peer link)", RST_MESH_REPEER);
    return false;
  }
  if (++s_gwFails >= 4) {
    // A mesh point with several gateways first moves to another one, then refreshes the mesh
    // path once (PREQ); only then the usual path. Both keep the stuck clock running: only an
    // answer ends an episode. The next check starts this tick (to the new selection after 1).
    int r = cfg.halow.mode == HALOW_MESH_POINT ? meshgwOnGwDead() : 0;
    if (r == 1) { s_gwFails = 0; return false; }   // reselected: a new episode
    if (r == 2) { s_gwFails = 2; return false; }   // PREQ sent: two more failed checks first
    const char *why = "associated but the gateway has not answered for ~40 s";
    if (cfg.halow.mode == HALOW_STA && !s_wdReassocTried) {
      s_wdReassocTried = true;
      s_gwFails = 0;
      logf("halow: %s", why);   // halow_sta.cpp logs the re-association itself
      bool started = netHalowReassociate("watchdog", false);
      uint32_t t = millis();
      s_halowLastReassoc = t ? t : 1;
      if (started) {
        s_wdReassocAt = s_halowLastReassoc;
        s_wdReassocs++;
        return true;
      }
      why = "re-association could not be started";
    }
    halowWdEscalate(why);
  } else if (s_gwFails == 2) {
    logf("halow: gateway not answering (link check %u/4)", s_gwFails);
  }
  return false;
}

// The HaLow watchdog while the BASE selector runs (every 10 s): no ping and no watchdog
// re-association (every BASE move is a fresh association, and no_candidate re-associates); a
// restart only after BS_STUCK_REBOOT_S associated and linked without data, judged by a working
// probe engine, and only when HaLow is the uplink to use (still the capped restart).
static void halowWdSelector() {
#if HLR_HALOW_MORSE
  (void)HalowM.takeReassocFailed();   // set only by watchdog re-associations, none of which run here
#endif
  s_gwFails = 0;
  s_wdReassocAt = 0;
  if (ulProbeEngine(WAN_HALOW) != ULP_OK) return;              // cannot judge data: never restart blind
  if (ulProbeHalowDataOk()) { halowGwResult(true); return; }   // clears restarts, gave_up, F2's stuck clock
  if (baseSelStuckS() >= BS_STUCK_REBOOT_S && uplinksHalowIsTop())
    halowWdRestart("associated to BASEs for 10 min without data");
}

// A station uplink that should be associated: not held off on purpose (a link test fault, the
// several-uplinks hold), and not while the BASE selector runs (it cycles and re-associates itself)
static bool halowDownWatched() {
  return cfg.halow.mode == HALOW_STA && configIsUplink(cfg, WAN_HALOW) && s_halowStarted && !baseSelActive() &&
         uplinksFaultOf(WAN_HALOW) != ULF_LINK && !halowStaHeld();
}

// Every 10 s (halowLinkCheck): the no-link ladder, see WD_DOWN_REASSOC_MS
static void halowDownCheck(uint32_t now) {
  static bool booted = false;
  if (!booted) {
    booted = true;
    uint8_t c = netLastRestartCause();
    // power-on (RTC RAM is random), or new settings: the link this station had says nothing now
    if (s_downMagic != WD_DOWN_MAGIC || c == RST_CONFIG || c == RST_FACTORY) {
      s_downMagic = WD_DOWN_MAGIC;
      s_downRestarts = 0;
      s_downHadLink = 0;
    }
  }
  bool up = HLR_HALOW.status() == WL_CONNECTED;
  if (up) {
    s_downHadLink = 1;
    s_downRestarts = 0;
    s_downGaveUp = false;
  }
  // link up, not a watched station, or the gateway watchdog's own re-association, which has its
  // own 60 s clock (WD_REASSOC_MS): no episode
  if (up || !halowDownWatched() || s_wdReassocAt) {
    s_halowDownSince = s_halowAloneSince = s_halowDownReassocAt = 0;
    s_downEpisodeReassocs = 0;
    return;
  }
  uint32_t t = now ? now : 1;
  if (!s_halowDownSince) s_halowDownSince = t;
  bool assoc = halowStaState() == MMWLAN_STA_CONNECTED;
  bool alone = !assoc && !(uplinksMulti() && uplinksOtherHealthy(WAN_HALOW) != WAN_NONE);
  if (!alone) s_halowAloneSince = 0;
  else if (!s_halowAloneSince) s_halowAloneSince = t;
  if (s_halowAloneSince && now - s_halowAloneSince >= WD_DOWN_RESTART_MS && s_downHadLink == 1) {
    if (s_downRestarts < WD_DOWN_MAX_RESTARTS) {
      s_downRestarts++;
      logf("halow: not associated for %u min; restarting to recover the link (%u/%u)",
           (unsigned)((now - s_halowAloneSince) / 60000), (unsigned)s_downRestarts, (unsigned)WD_DOWN_MAX_RESTARTS);
      netRestart(RST_HALOW_DOWN);
    } else if (!s_downGaveUp) {
      s_downGaveUp = true;
      s_downEpisodeReassocs = WD_DOWN_REASSOC_FAST;   // the slow interval from now on
#if HLR_HALOW_MORSE
      logf("halow: still not associated after %u restarts; no more restarts until the link is up",
           (unsigned)WD_DOWN_MAX_RESTARTS);
#else
      logf("halow: still not associated after %u restarts; no more restarts until the link is up, re-associating every %u min",
           (unsigned)WD_DOWN_MAX_RESTARTS, (unsigned)(WD_DOWN_REASSOC_SLOW_MS / 60000));
#endif
    }
  }
#if HLR_HALOW_MORSE
  // XIAO: no re-association rung. The stall was only ever seen on the Heltec backend, and on the
  // Seeed XIAO + Seeed HaLow module a station restart's full-power scan burst power-on resets the
  // board (bench, 2026-12-17: every ladder re-association was followed by a reset), so here only
  // the restart above applies.
  return;
#endif
  uint32_t due = !s_halowDownReassocAt ? WD_DOWN_REASSOC_MS
                 : s_downEpisodeReassocs < WD_DOWN_REASSOC_FAST ? WD_DOWN_REASSOC_EVERY_MS : WD_DOWN_REASSOC_SLOW_MS;
  if (now - (s_halowDownReassocAt ? s_halowDownReassocAt : s_halowDownSince) < due) return;
  if (halowScanBusy()) return;   // a re-association aborts a scan (a user's, a selector's): next tick
  logf("halow: no link for %u min (%s); re-associating the station", (unsigned)((now - s_halowDownSince) / 60000),
       assoc ? "associated, no IP" : "not associated");
  s_halowDownReassocAt = t;   // a refused start counts too: tried again after the full interval
  if (s_downEpisodeReassocs < 255) s_downEpisodeReassocs++;
  if (netHalowReassociate("no link", false)) s_wdDownReassocs++;
}

static void halowLinkCheck() {
  halowDownCheck(millis());
  if (baseSelActive()) {   // the BASE selector's rules instead (F2's clock stays at 0 meanwhile)
    halowWdSelector();
    return;
  }
#if HLR_HALOW_MORSE
  // the queued re-association could not enable the station: restart now, as on Heltec
  if (HalowM.takeReassocFailed() && s_wdReassocAt) {
    s_wdReassocAt = 0;
    halowWdEscalate("re-association could not be started");
  }
#endif
  bool watching = halowWatching();
  uint32_t now = millis();
  if (!watching) {
    if (s_halowStuckSince && !s_wdReassocAt && !s_halowAwaySince) s_halowAwaySince = now ? now : 1;
  } else if (s_halowAwaySince) {   // back: the time away was not stuck time
    s_halowStuckSince += now - s_halowAwaySince;
    if (!s_halowStuckSince) s_halowStuckSince = 1;
    s_halowAwaySince = 0;
    // Several uplinks: the station lost the BASE by itself, so a new association that is still
    // stuck re-associates first again (at most every 10 min, as a stuck backup HaLow does).
    // With one uplink the restart follows at once, as before. Stations only: a mesh point
    // never re-associates (s_halowLastReassoc stays 0), so this would log the escalation line
    // again on every re-join instead of once per episode.
    if (uplinksMulti() && cfg.halow.mode == HALOW_STA && now - s_halowLastReassoc >= WD_STUCK_RESTART_MS) {
      s_wdReassocTried = false;
      s_wdEscLogged = 0;
    }
  }
  if (s_gwPing) {
    if (!s_gwPingDone) return;              // previous probe still running
    esp_ping_delete_session(s_gwPing);
    s_gwPing = nullptr;
    if (watching && halowGwResult(s_gwPingOk && !meshgwFaultUnreach())) return;   // re-associating: no probe this tick
  } else if (s_gwProbeDue) {
    s_gwProbeDue = false;
    if (watching && halowGwResult(ulProbeHalowDataOk() && !meshgwFaultUnreach())) return;
  }
  if (!watching) {
    s_gwFails = 0;   // s_wdReassocTried stays set on purpose
    // the re-association has not brought the link back (enable keeps failing, or associated
    // but never up): restart, still capped (a healthy backup uplink: no restart, see
    // halowWdEscalate); not kept in RTC RAM, so a BASE that is really gone costs at most
    // this one restart, not a boot loop
    if (s_wdReassocAt && configIsUplink(cfg, WAN_HALOW) && (int32_t)(now - s_wdReassocAt) >= (int32_t)WD_REASSOC_MS) {
      s_wdReassocAt = 0;
      halowWdEscalate("re-association did not bring the link back within 60 s");
    }
    return;
  }
  s_wdReassocAt = 0;   // associated again: the gateway probe takes over
  struct netif *w = netUplinkNetif(WAN_HALOW);
  // a mesh point with several gateways checks the selected one (never a gateway it has left)
  uint32_t gw = meshgwPingTarget(w ? ip4_addr_get_u32(netif_ip4_gw(w)) : 0);
  if (!gw) return;
  if (uplinksMulti()) {   // the uplink engine probes HaLow anyway: no ping session of our own
    s_gwProbeDue = true;
    return;
  }
  esp_ping_config_t pc = ESP_PING_DEFAULT_CONFIG();
  pc.count = 3;
  pc.interval_ms = 300;
  pc.timeout_ms = 1500;
  pc.task_stack_size = 3072;
  ip_addr_set_ip4_u32(&pc.target_addr, gw);
  IP_SET_TYPE(&pc.target_addr, IPADDR_TYPE_V4);
  esp_ping_callbacks_t cbs = {nullptr, gwPingOk, nullptr, gwPingEnd};
  s_gwPingOk = false;
  s_gwPingDone = false;
  if (esp_ping_new_session(&pc, &cbs, &s_gwPing) == ESP_OK) esp_ping_start(s_gwPing);
  else s_gwPing = nullptr;
}

// Status halow.wd.reboot_in_s: seconds until the restart halowWdEscalate holds back for a
// stuck HaLow that is the uplink to use while a backup carries the traffic (0 = at its next
// failed check), -1 while no such restart is ahead. With one uplink in use the restart follows
// the failed re-association directly, with no countdown.
static int32_t halowWdRebootIn() {
  if (!uplinksMulti() || !s_halowStuckSince || (s_wdMagic == WD_MAGIC && s_wdRestarts >= WD_MAX_RESTARTS) ||
      !halowWatching() || uplinksOtherHealthy(WAN_HALOW) == WAN_NONE || !uplinksHalowIsTop())
    return -1;
  // The restart comes with an escalation once HaLow has been stuck for 10 min: at the 4th
  // failed check in a row (one every 10 s) of one association, after a station's
  // re-association if that is still due (the next tick sees the re-join, then 4 checks
  // again). A link that drops and re-joins faster starts over each time. So: the later of
  // the 10 min mark and the checks still needed, the earliest the restart can come, and 0
  // only when the next failed check restarts.
  uint32_t stuck = halowStuckMs();
  uint32_t clock = stuck < WD_STUCK_RESTART_MS ? (WD_STUCK_RESTART_MS - stuck + 999) / 1000 : 0;
  bool reassocDue = cfg.halow.mode == HALOW_STA && !s_wdReassocTried;
  uint32_t left = 4 - (s_gwFails < 4 ? s_gwFails : 4);   // failed checks still needed
  uint32_t checks = reassocDue ? left * 10 + 10 + 40 : (left <= 1 ? 0 : left * 10);
  return (int32_t)(clock > checks ? clock : checks);
}

// The same while the BASE selector runs (status only, halowWdSelector decides): the stuck
// restart BS_STUCK_REBOOT_S into the selector's stuck clock, -1 while none is ahead
static int32_t halowWdSelectorRebootIn(uint32_t stuckS) {
  if (!stuckS || ulProbeEngine(WAN_HALOW) != ULP_OK || !uplinksHalowIsTop() ||
      (s_wdMagic == WD_MAGIC && s_wdRestarts >= WD_MAX_RESTARTS))
    return -1;
  return stuckS >= BS_STUCK_REBOOT_S ? 0 : (int32_t)(BS_STUCK_REBOOT_S - stuckS);
}

// tcpip thread. Every BASE answers on the same gateway IP with its own MAC: drop the
// old entries now instead of waiting out ARP_MAXAGE (300 s).
static void halowArpFlushCb(void *) {
  struct netif *n = s_halowStarted ? HLR_HALOW.netif() : nullptr;   // the HaLow netif is never freed
  if (n) etharp_cleanup_netif(n);
}

// Posted without blocking the loop task on a full tcpip mbox: while it cannot be posted,
// netLoop tries again every 1 s (counted in routing.cb_fail, as a routing pass is).
static bool s_arpFlushPending = false;
static void halowArpFlushPost() {
  s_arpFlushPending = tcpip_try_callback(halowArpFlushCb, nullptr) != ERR_OK;
  if (s_arpFlushPending) s_cbFail = s_cbFail + 1;
}

// The HaLow STA associated again: to another BASE, or to the same one after a drop or a
// re-association. Forget what was learned through the old association.
static void halowAssocCheck() {
  HalowStaChange c;
  if (!halowStaTakeChange(c)) return;
  if (cfg.halow.mode != HALOW_STA) return;   // (a HaLow STA is always an uplink)
  char ch[16] = "";
  if (c.chan) snprintf(ch, sizeof(ch), " ch %u", (unsigned)c.chan);
  if (c.moved)
    logf("halow: now on %s%s (was %s); refreshing ARP, DNS and the client list", macStr(c.bssid).c_str(), ch,
         macStr(c.was).c_str());
  else
    logf("halow: re-associated to %s%s; refreshing ARP, DNS and the client list", macStr(c.bssid).c_str(), ch);
  halowArpFlushPost();
  // the DNS answers and the client list came through the active uplink: a standby HaLow
  // re-associating leaves them valid
  if (!uplinksMulti() || activeWan() == WAN_HALOW) {
    dnsProxyFlush();
    clientsUplinkChanged();
  }
  scheduleRouting();
}

// W5100 as an uplink: the chip has no link-status register, so ETH.linkUp() only means
// "the chip answers on SPI" and an unplugged cable would look like a live uplink.
// Count the uplink as up only while frames arrive. After 10 s of silence, ping the
// gateway so its ARP / ICMP replies show up as traffic; after 30 s without any
// frame the uplink is no longer linked (netUplinkLinked), which the status page and
// the WAN watchdog see.
// With several uplinks the engine's probes go out through it every wan.probe_s anyway, so
// there is no ping; and a W5100 without frames is also parked: its lwIP link is held down
// (applyRoutingCb) so no route uses it, while the probes still go out and bring it back.
static const uint32_t ETH_WAN_PING_AFTER_MS = 10000, ETH_WAN_DEAD_AFTER_MS = 30000;
static esp_ping_handle_t s_ethPing = nullptr;
static volatile bool s_ethPingDone = false;
static uint32_t s_ethRxSeen = 0, s_ethRxAt = 0;

static void ethPingEnd(esp_ping_handle_t, void *) { s_ethPingDone = true; }

static void ethW5100WanCheck(uint32_t now) {
  if (s_ethPing && s_ethPingDone) {
    esp_ping_delete_session(s_ethPing);
    s_ethPing = nullptr;
  }
  if (!s_ethStarted || s_ethChip != ETH_CHIP_W5100 || cfg.eth.mode != ETH_WAN) {
    s_ethWanRx = true;
    s_ethRxAt = 0;
    return;
  }
  W5100Stats st;
  w5100GetStats(&st);
  if (!s_ethRxAt || st.rxFrames != s_ethRxSeen) {
    s_ethRxSeen = st.rxFrames;
    s_ethRxAt = now ? now : 1;
  }
  uint32_t quiet = now - s_ethRxAt;
  bool rx = quiet < ETH_WAN_DEAD_AFTER_MS;
  if (rx != s_ethWanRx) {
    s_ethWanRx = rx;
    if (uplinksMulti()) {
      logf(rx ? "eth: uplink frames arriving again"
              : "eth: no frames from the uplink for 30 s (cable or upstream down?); counted as down and parked");
      netEthPark(PARK_DEAD, !rx);
    } else {
      logf(rx ? "eth: WAN frames arriving again"
              : "eth: no frames from the WAN for 30 s (cable or upstream down?); WAN counted as down");
    }
  }
  if (uplinksMulti() || quiet < ETH_WAN_PING_AFTER_MS || s_ethPing) return;
  struct netif *w = netUplinkNetif(WAN_ETH);
  uint32_t gw = w ? ip4_addr_get_u32(netif_ip4_gw(w)) : 0;
  if (!gw) return;
  esp_ping_config_t pc = ESP_PING_DEFAULT_CONFIG();
  pc.count = 3;
  pc.interval_ms = 1000;
  pc.timeout_ms = 1000;
  pc.task_stack_size = 3072;
  ip_addr_set_ip4_u32(&pc.target_addr, gw);
  IP_SET_TYPE(&pc.target_addr, IPADDR_TYPE_V4);
  esp_ping_callbacks_t cbs = {nullptr, nullptr, nullptr, ethPingEnd};
  s_ethPingDone = false;
  if (esp_ping_new_session(&pc, &cbs, &s_ethPing) == ESP_OK) esp_ping_start(s_ethPing);
  else s_ethPing = nullptr;
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

void netBegin() {
  restartRecordTake();
  esp_register_shutdown_handler(rstShutdown);
  memset(s_leases, 0, sizeof(s_leases));
  Network.onEvent(onNetEvent);
  uplinksInit();
  // the health probes' state: for the uplink engine (F2's own rule, or a numbered mesh gateway's
  // probe-only mode) or the BASE selector
  if (configUplinks(cfg) >= 2 || configMeshGwNumbered(cfg) || baseSelConfigured()) ulProbeInit();
  s_activeWan = configWanIf(cfg);   // until uplinksDecide() knows which interfaces started
  {
    WanIf ul[WAN_IF_COUNT];
    int n = configUplinks(cfg, ul);
    char order[32] = "";   // "eth>halow>wifi>usb" at most
    for (int i = 0; i < n; i++) {
      if (i) strlcat(order, ">", sizeof(order));
      strlcat(order, wanIfName(ul[i]), sizeof(order));
    }
    logf("net: uplinks=%s eth=%s wifi=%s halow=%s usb=%s", n ? order : "none", ethModeName(cfg.eth.mode),
         wifiModeName(cfg.wifi.mode), halowModeName(cfg.halow.mode), usbModeName(cfg.usb.mode));
  }
  // HaLow first: it needs the most contiguous internal RAM for its buffers.
  // USB last: it takes the USB port over from USB-Serial/JTAG (console moves).
#if HLR_HALOW_MORSE
  // esp_netif / lwIP tcpip thread + default event loop, without touching the Wi-Fi
  // radio. Must exist before mmipal_init (it would otherwise start its own tcpip
  // thread) and for the USB LAN when HaLow is off and Wi-Fi is never started (XIAO).
  if (!Network.begin()) logf("net: esp_netif init FAILED");
  entropyBegin();   // before the HaLow driver seeds its DRBG (see entropyBegin)
#endif
  ulWrapBegin();   // the wrap self-test (posted once the tcpip thread exists)
  HEAPWATCH("netBegin start");
  baseSelInit();   // the crash guard's RTC record, then (BASEs listed) the selector and the boot pin
  halowBegin();
  HEAPWATCH("after halowBegin");
  wifiBegin();
  HEAPWATCH("after wifiBegin");
  ethBegin();
  HEAPWATCH("after ethBegin");
  // esp_netif's own state (its API semaphores, the default event loop) is set up only by
  // Network.begin(): Wi-Fi and Ethernet call it, but the Heltec HaLow driver starts lwIP's
  // tcpip thread itself. With Wi-Fi and Ethernet both off (a USB uplink, or a HaLow station
  // alone) nothing did, and the first esp_netif call made outside the tcpip thread asserted on
  // the missing semaphore: usbnetBegin's esp_netif_new() during setup, or (USB paused in safe
  // mode, or off) mDNS at 5 s - a boot loop. After halowBegin, so esp_netif_init sees lwIP
  // already running and only adds its own state (as with Wi-Fi on); idempotent.
  if (!Network.begin()) logf("net: esp_netif init FAILED");
  uplinksDecide();   // the interfaces started (or failed to; USB by its configuration): the active uplink
  if (!uplinksMulti()) logf("net: WAN=%s", wanIfName(activeWan()));
  usbnetBegin();
  HEAPWATCH("after usbnetBegin");
  {
    // what the health probes watch (1 << wanIdx): in multi or probe-only mode the present
    // uplinks, and HaLow for the BASE selector, by the configuration (on Morse HaLow becomes
    // present only later, in netLoop). None: the probe state is freed, no socket and no tick.
    // (A selector is a HaLow station, a numbered gateway a mesh gateway: never both.)
    uint8_t mask = 0;
    if (uplinksMulti() || uplinksProbeOnly())
      for (int k = 0; k < WAN_IF_COUNT; k++)
        if (uplinksPresent((WanIf)(k + 1))) mask |= 1 << k;
    if (baseSelActive()) mask |= 1 << wanIdx(WAN_HALOW);
    baseSelBegin();
    ulProbeBegin(mask);
  }
  meshgwBegin(s_halowStarted);   // several gateways on one mesh: the role (none on Morse)
  scheduleRouting();
}

// usbnetLoop(): the USB host attached (NCM data interface selected) or left. "lan": our DHCP
// server for it. "wan": an uplink linked or gone (no DHCP server: the host is the router).
void netUsbLinkChanged(bool up) {
  if (cfg.usb.mode == USB_WAN) uplinksKick();
  else if (up) tcpip_callback(lanDhcpStartCb, (void *)(uintptr_t)LAN_USB);
  scheduleRouting();
}

// The WAN watchdog reboots after sys.wan_watchdog_min without the WAN. That cannot bring back a
// USB host that was unplugged or is switched off, and it would restart the unit again and again
// meanwhile. Paused while every present uplink is USB (the RC32's factory Ethernet WAN without
// the hat is configured but absent, so the configuration is the wrong test), and with several
// in use while USB is the active one and no other present uplink is linked.
static bool wanWatchdogUsbOnly() {
  if (!uplinksPresent(WAN_USB)) return false;
  bool otherPresent = false, otherLinked = false;
  for (int k = 0; k < WAN_IF_COUNT; k++) {
    WanIf w = (WanIf)(k + 1);   // inverse of wanIdx()
    if (w == WAN_USB || !uplinksPresent(w)) continue;
    otherPresent = true;
    otherLinked |= netUplinkLinked(w);
  }
  return !otherPresent || (uplinksMulti() && activeWan() == WAN_USB && !otherLinked);
}

void netLoop() {
  static uint32_t lastTick = 0;
  uint32_t now = millis();
  uplinksLoop(now);   // several uplinks: every pass, so a link event is acted on at once
  meshgwLoop(now);    // several gateways on one mesh: every pass (announcement timing), own 1 s timer
#if !HLR_HALOW_MORSE
  // HaLow AP: station-to-station relay on / off and its station snapshot, every pass, so a
  // station is reachable from the others as soon as it is authorized (halow_relay.h)
  bssRelayLoop(halowApNif(now));
#endif
  if (now - lastTick < 1000) return;
  lastTick = now;
  // a routing post failed (tcpip mbox full), or the dns_setserver wrap's or the HaLow
  // ARP flush could not be posted: try again
  if (s_routingDirty || g_ulDnsDirty) {
    s_routingDirty = false;
    scheduleRouting();
  }
  if (s_arpFlushPending) halowArpFlushPost();
  ulWrapLoop();
  HEAPWATCH("loop");
#ifdef HLR_HEAPWATCH
  {
    static uint32_t lastMinLogged = UINT32_MAX;
    uint32_t mn = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    bool dropped = mn + 2048 < lastMinLogged;
    if (dropped) lastMinLogged = mn;
    if (memguardChanged() || dropped) memguardLog();
  }
#endif

  // Wi-Fi client reconnect (backoff scheduled by the disconnect event)
  if (s_staRetryAt && (int32_t)(now - s_staRetryAt) >= 0) {
    s_staRetryAt = 0;
    if (!WiFi.STA.connected()) staConnect();
  }
  // a parked client that connected anyway: Arduino retries once on its own after the first
  // failed connect, and a connect may have been under way
  if (s_staBlock && WiFi.STA.connected()) esp_wifi_disconnect();

#if HLR_HALOW_MORSE
  // Morse backend: HaLow counts as started once its bring-up task finished
  if (!s_halowStarted && HalowM.state() == HalowMorseClass::RUNNING) {
    s_halowStarted = true;
    scheduleRouting();
  }
  static bool slowLogged = false;
  if (!slowLogged && HalowM.startingForMs() > 60000) {
    slowLogged = true;
    logf("halow: bring-up has not finished after 60 s (MM6108 not answering?); reboot to retry");
  }
  (void)s_halowDhcpOn;
#else
  // HaLow AP / mesh gateway: start its DHCP server once the interface is up
  // (DNS proxy off: HaLow's DHCP server cannot change the DNS it hands out later,
  //  so give the WAN up to 60 s to provide the real upstream DNS first.)
  if (s_halowStarted && !s_halowDhcpOn && lanActive(LAN_HALOW) && cfg.halow.lan.dhcp &&
      HaLow.status() == WL_CONNECTED && (cfg.sys.dnsProxy || netWanUp() || millis() > 60000)) {
    const LanCfg &l = cfg.halow.lan;
    if (HaLow.isDhcpServerEnabled() || HaLow.enableDhcpServer(l.dhcpStart, l.dhcpEnd, lanDnsFor(LAN_HALOW))) {
      s_halowDhcpOn = true;
      clientsDhcpServerStarted();
      logf("halow: DHCP server %s - %s", l.dhcpStart.toString().c_str(), l.dhcpEnd.toString().c_str());
    }
  }
#endif

  // DNS proxy off: LAN clients are told the upstream DNS directly. That is only
  // known once the WAN is up (and can change on renewal), so push it to the
  // running DHCP servers when it changes. (HaLow's own DHCP server cannot be
  // updated at runtime; it keeps the value it was started with.)
  if (!cfg.sys.dnsProxy) {
    uint32_t d = (uint32_t)netUpstreamDns(0);
    if (d != s_lanDnsApplied && netWanUp()) {
      s_lanDnsApplied = d;
      if (s_wifiStarted && lanActive(LAN_WIFI) && WiFi.AP.netif()) {
        esp_netif_dns_info_t dns = {};
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        dns.ip.u_addr.ip4.addr = d;
        esp_netif_set_dns_info(WiFi.AP.netif(), ESP_NETIF_DNS_MAIN, &dns);   // live update, leases kept
      }
      tcpip_callback(lanDhcpDnsCb, nullptr);   // ETH / USB raw DHCP servers
      logf("dns: LAN clients now get %s", IPAddress(d).toString().c_str());
    }
  }

#if !HLR_HALOW_MORSE
  // HaLow STA through halow_sta.cpp: the loop task owns its driver calls on this backend
  // (on Morse the halow task runs this), the scan engine's timeout included
  if (s_halowStarted && halowStaRunning()) {
    halowStaService();
    halowScanService();
  }
  // dropped STA events: re-read the state behind the queued ones; if this post fails
  // too, the next pass tries again (unsigned difference survives the counter wrapping)
  static uint32_t hevDropped = 0;
  uint32_t dropped = s_hevDropped;
  if (dropped != hevDropped && esp_event_post(HLR_STA_EVENTS, 0, nullptr, 0, pdMS_TO_TICKS(100)) == ESP_OK) {
    logf("halow: event queue full, %u STA event(s) dropped; status re-read from the driver",
         (unsigned)(dropped - hevDropped));
    hevDropped = dropped;
  }
#endif
  halowAssocCheck();   // ARP / DNS / client list after a new association
  ulProbeLoop(now);    // the probe tick (uplinksLoop reads it on a later pass)
  baseSelLoop(now);    // the BASE selector, after this second's association and probe state

  // HaLow uplink health (every 10 s)
  static uint8_t linkTick = 0;
  if (++linkTick >= 10) { linkTick = 0; halowLinkCheck(); }

  // W5100 Ethernet uplink health (no link-status register)
  ethW5100WanCheck(now);

  // Re-assert routes / NAPT / port forwards every 2 s (all idempotent)
  static uint8_t n = 0;
  if (++n >= 2) { n = 0; scheduleRouting(); }

  // WAN watchdog. Its own clock restarts while it is paused for the USB uplink, so a pause that
  // ends (another uplink linked) gives the full wan_watchdog_min again.
  if (configWanIf(cfg) != WAN_NONE) {
    if (netWanUp()) {
      if (s_wanLostSince) logf("wan: up (%s)", netWanIp().toString().c_str());
      s_wanLostSince = 0;
      s_wdSince = 0;
    } else {
      if (!s_wanLostSince) s_wanLostSince = now ? now : 1;
      bool paused = cfg.sys.wanWatchdogMin && wanWatchdogUsbOnly();
      static bool pausedLogged = false;
      if (paused && !pausedLogged) {
        pausedLogged = true;
        logf("wan: watchdog paused: the only uplink is USB");
      }
      if (paused || !s_wdSince) s_wdSince = now ? now : 1;
      if (cfg.sys.wanWatchdogMin && now - s_wdSince > (uint32_t)cfg.sys.wanWatchdogMin * 60000UL) {
        logf(uplinksMulti() ? "wan: no uplink up for %u min, rebooting (watchdog)" : "wan: down for %u min, rebooting (watchdog)",
             cfg.sys.wanWatchdogMin);
        netRestart(RST_WAN_WD);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Status / scans
// ---------------------------------------------------------------------------

static void addIp(cJSON *o, const char *k, IPAddress ip) { cJSON_AddStringToObject(o, k, ip.toString().c_str()); }

// "host": hostname captured from the device's DHCP requests, when known
static void addHost(cJSON *o, uint8_t iface, const uint8_t mac[6]) {
  char h[CLIENT_HOST_MAX + 1];
  if (clientsHostname(iface, mac, h, sizeof(h))) cJSON_AddStringToObject(o, "host", h);
}

static String printAndFree(cJSON *root) {
  char *s = cJSON_PrintUnformatted(root);
  String out(s ? s : "{}");
  if (s) cJSON_free(s);
  cJSON_Delete(root);
  return out;
}

static const char *resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP: return "deep-sleep";
    case ESP_RST_USB: return "usb (flash / USB reset)";
    case ESP_RST_EXT: return "reset pin";
    default: return "other";
  }
}

// The active uplink ("wan"), every configured uplink ("uplinks") and the routing state:
// part of the status, and on its own the serial `uplink` command's reply.
static void addUplinkStatus(cJSON *root) {
  // WAN: the active uplink. multi = several uplinks are switched between; default_if = the
  // uplink lwIP's default route is on, as the last routing pass left it
  WanIf act = activeWan();
  cJSON *wan = cJSON_AddObjectToObject(root, "wan");
  cJSON_AddStringToObject(wan, "iface", wanIfName(act));
  cJSON_AddBoolToObject(wan, "up", netWanUp());
  bool dhcp = act != WAN_NONE ? cfg.ul.ifs[wanIdx(act)].dhcp : cfg.wan.dhcp;
  cJSON_AddStringToObject(wan, "proto", dhcp ? "dhcp" : "static");
  addIp(wan, "ip", netWanIp());
  {
    struct netif *w = wanNetif();
    addIp(wan, "mask", IPAddress(w ? ip4_addr_get_u32(netif_ip4_netmask(w)) : 0));
    addIp(wan, "gw", IPAddress(w ? ip4_addr_get_u32(netif_ip4_gw(w)) : 0));
  }
  addIp(wan, "dns1", netUpstreamDns(0));
  addIp(wan, "dns2", netUpstreamDns(1));
  cJSON_AddNumberToObject(wan, "down_s", s_wanLostSince ? (millis() - s_wanLostSince) / 1000 : 0);
  cJSON_AddBoolToObject(wan, "multi", uplinksMulti());
  // probe_only: a numbered mesh gateway's one uplink is probed (uplinks[] has the probe fields)
  cJSON_AddBoolToObject(wan, "probe_only", uplinksProbeOnly());
  uint8_t di = s_defaultIf;
  cJSON_AddStringToObject(wan, "default_if", di == DEFAULT_IF_OTHER ? "other" : wanIfName((WanIf)di));

  // Uplinks, the configured ones in priority order. With several in use, or in probe-only mode,
  // the engine reports their health (uplinks.cpp). Otherwise nothing is probed: the active
  // uplink's state is its link, and an uplink whose interface did not start is listed as absent
  // (the UI warns about it).
  WanIf ul[WAN_IF_COUNT];
  int nul = configUplinks(cfg, ul);
  cJSON *ups = cJSON_AddArrayToObject(root, "uplinks");
  if (uplinksMulti() || uplinksProbeOnly()) {
    uplinksStatusJson(wan, ups);
  } else {
    for (int i = 0; i < nul; i++) {
      WanIf w = ul[i];
      bool present = uplinksPresent(w);
      if (present && w != act) continue;   // not routed while one uplink is in use
      struct netif *n = netUplinkNetif(w);
      bool linked = netUplinkLinked(w);
      cJSON *o = cJSON_CreateObject();
      cJSON_AddStringToObject(o, "iface", wanIfName(w));
      cJSON_AddNumberToObject(o, "prio", i + 1);
      cJSON_AddBoolToObject(o, "active", w == act);
      cJSON_AddStringToObject(o, "state", !present ? "absent" : linked ? "healthy" : "down");
      cJSON_AddBoolToObject(o, "link", linked);
      cJSON_AddStringToObject(o, "proto", cfg.ul.ifs[wanIdx(w)].dhcp ? "dhcp" : "static");
      addIp(o, "ip", IPAddress(netifIp(n)));
      addIp(o, "mask", IPAddress(n ? ip4_addr_get_u32(netif_ip4_netmask(n)) : 0));
      addIp(o, "gw", IPAddress(n ? ip4_addr_get_u32(netif_ip4_gw(n)) : 0));
      addIp(o, "dns1", w == act ? netUpstreamDns(0) : IPAddress());
      addIp(o, "dns2", w == act ? netUpstreamDns(1) : IPAddress());
      for (const char *k : {"gw_ok", "gw_rtt_ms", "inet_ok", "inet_rtt_ms"}) cJSON_AddNullToObject(o, k);
      cJSON_AddItemToArray(ups, o);
    }
  }

  // Routing: multi as wan.multi; present = the configured uplinks whose interface started,
  // in priority order; wraps = the netif_set_default / dns_setserver wraps were reached
  // (uplink_wrap.h); default_foreign = default route moves the routing pass had to undo (see
  // applyRoutingCb); dns_global = lwIP's global DNS list as the last routing pass found it;
  // cb_fail = posts to the tcpip thread that failed and were retried (routing passes, see
  // scheduleRouting; the HaLow ARP flush; the uplink engine's ticks); eth_parked = the last
  // routing pass left the Ethernet uplink's lwIP link held down (uplinks[].link counts a
  // parked link as up); eth_reparks = a parked Ethernet uplink's link raised behind our back
  // and parked again
  cJSON *routing = cJSON_AddObjectToObject(root, "routing");
  cJSON_AddBoolToObject(routing, "multi", uplinksMulti());
  cJSON_AddBoolToObject(routing, "wraps", ulWrapsSeen());
  cJSON *pr = cJSON_AddArrayToObject(routing, "present");
  for (int i = 0; i < nul; i++)
    if (uplinksPresent(ul[i])) cJSON_AddItemToArray(pr, cJSON_CreateString(wanIfName(ul[i])));
  cJSON_AddNumberToObject(routing, "default_blocked", g_ulBlocked);
  cJSON_AddNumberToObject(routing, "default_foreign", s_routeForeign);
  {
    uint32_t g[2];
    portENTER_CRITICAL(&g_ulDnsMux);
    g[0] = g_dnsGlobal[0];
    g[1] = g_dnsGlobal[1];
    portEXIT_CRITICAL(&g_ulDnsMux);
    cJSON *dg = cJSON_AddArrayToObject(routing, "dns_global");
    for (int i = 0; i < 2; i++) cJSON_AddItemToArray(dg, cJSON_CreateString(IPAddress(g[i]).toString().c_str()));
  }
  cJSON_AddNumberToObject(routing, "dns_foreign", g_dnsForeign);
  cJSON_AddNumberToObject(routing, "dns_recorded", g_ulDnsRec);
  cJSON_AddNumberToObject(routing, "dns_blocked", g_ulDnsBlocked);
  cJSON_AddNumberToObject(routing, "cb_fail", s_cbFail);
  cJSON_AddBoolToObject(routing, "eth_parked", s_ethParkedApplied);
  cJSON_AddNumberToObject(routing, "eth_reparks", s_ethReparks);
  cJSON_AddNumberToObject(routing, "dns_flushes", dnsProxyFlushCount());
}

String netUplinkStatusJson() {
  cJSON *root = cJSON_CreateObject();
  addUplinkStatus(root);
  return printAndFree(root);
}

void *netStatusTree() {
  cJSON *root = cJSON_CreateObject();

  // System
  cJSON *sys = cJSON_AddObjectToObject(root, "sys");
  cJSON_AddStringToObject(sys, "fw", FW_VERSION);
  cJSON_AddStringToObject(sys, "hostname", cfg.sys.hostname);
  cJSON_AddNumberToObject(sys, "uptime", millis() / 1000);
  cJSON_AddNumberToObject(sys, "heap_free", ESP.getFreeHeap());
  cJSON_AddNumberToObject(sys, "heap_min", ESP.getMinFreeHeap());
  cJSON_AddNumberToObject(sys, "psram_free", ESP.getFreePsram());
  memguardJson(cJSON_AddObjectToObject(root, "mem"));
  ipfragJson(cJSON_AddObjectToObject(root, "ipfrag"));
  udpnatJson(cJSON_AddObjectToObject(root, "udpnat"));
  cJSON_AddNumberToObject(sys, "cpu_mhz", ESP.getCpuFreqMHz());
  cJSON_AddStringToObject(sys, "reset_reason", resetReasonStr());
  {
    cJSON *lr = cJSON_AddObjectToObject(sys, "last_restart");
    cJSON_AddStringToObject(lr, "cause", s_lastRstCause ? kRestartCause[s_lastRstCause] : resetReasonStr());
    if (s_lastRstCause) cJSON_AddNumberToObject(lr, "uptime_s", s_lastRstUptime);
    else cJSON_AddNullToObject(lr, "uptime_s");
    if (s_lastRstWhere) cJSON_AddStringToObject(lr, "where", loopWdPhaseName(s_lastRstWhere));   // loop_stuck (1.10)
    if (s_lastRstCause == RST_HALOW_ASSERT) {   // 1.10.1: the driver's file id and line
      char b[12];
      snprintf(b, sizeof(b), "0x%08lx", (unsigned long)s_lastRstD1);
      cJSON_AddStringToObject(lr, "fileid", b);
      cJSON_AddNumberToObject(lr, "line", s_lastRstD2);
    }
    if (s_lastRstCause == RST_UNRECORDED) cJSON_AddStringToObject(lr, "task", s_lastRstTask);   // 1.10.1
  }
  if (configWarning.length()) cJSON_AddStringToObject(sys, "config_warning", configWarning.c_str());
  {
    // the factory STA MAC: the unit's identity (the USB serial number is the same 12 hex digits)
    uint8_t m[6] = {0};
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    cJSON_AddStringToObject(sys, "mac", macStr(m).c_str());
  }
  cJSON_AddBoolToObject(sys, "default_pass", !strcmp(cfg.sys.adminPass, "admin"));   // apps ask for a new one
  cJSON_AddBoolToObject(sys, "halow_default_creds", configHalowDefaultCreds(cfg));   // the HaLow password is masked in the config
  cJSON_AddNumberToObject(sys, "temp_c", temperatureRead());
  time_t t = time(nullptr);
  cJSON_AddNumberToObject(sys, "time", t > 1700000000 ? (double)t : 0);
  // board / HaLow backend and what they support (the web UI hides what cannot be used)
  cJSON_AddStringToObject(sys, "board", HLR_BOARD_NAME);
  cJSON_AddStringToObject(sys, "halow_backend", HLR_HALOW_NAME);
  cJSON_AddStringToObject(sys, "image_tag", hlr_image_tag);
  {
    cJSON *caps = cJSON_AddObjectToObject(sys, "caps");
    cJSON *hm = cJSON_AddArrayToObject(caps, "halow_modes");
    for (int m = HALOW_OFF; m <= HALOW_MESH_POINT; m++)
      if (configHalowModeAllowed((HalowMode)m)) cJSON_AddItemToArray(hm, cJSON_CreateString(halowModeName((HalowMode)m)));
    int nr;
    const char *const *rl = configBoardRegions(nr);
    if (rl) cJSON_AddItemToObject(caps, "regions", cJSON_CreateStringArray(rl, nr));
    else cJSON_AddNullToObject(caps, "regions");
    cJSON_AddBoolToObject(caps, "wifi", configBoardHasWifi());
    cJSON_AddBoolToObject(caps, "eth", configBoardHasEth());
    cJSON_AddBoolToObject(caps, "halow_scan", true);
    cJSON_AddNumberToObject(caps, "max_uplinks", configMaxUplinks());
    cJSON_AddNumberToObject(caps, "halow_bases", HLR_BASES);   // halow.bases entries (BASE selector)
    cJSON_AddBoolToObject(caps, "halow_scan_async", true);     // GET /api/scan/halow?async=1
    cJSON_AddNumberToObject(caps, "mesh_gw_max", configMeshGwMax());   // several gateways on one mesh (0 on Morse)
    cJSON_AddBoolToObject(caps, "lora", loraBoardHas());               // optional LoRa module (lora.cpp)
  cJSON_AddStringToObject(caps, "lora_chip", loraChip());            // LR2021 (RC32) / SX1262 (XIAO)
    cJSON_AddBoolToObject(caps, "gps", gpsBoardHas());                 // optional GPS receiver (gps.cpp)
    cJSON_AddBoolToObject(caps, "gps_set", true);                      // 1.11: POST /api/gps/position
    cJSON_AddBoolToObject(caps, "lan_isolate", true);                  // 1.11: *.lan.isolate
    cJSON_AddBoolToObject(caps, "wifi_blocked", configBoardHasWifi()); // 1.11: wifi.blocked
    cJSON_AddBoolToObject(caps, "display", displayBoardHas());         // optional TFT display (display.cpp)
    cJSON *um = cJSON_AddArrayToObject(caps, "usb_modes");             // "wan" (USB uplink): Heltec backend only
    for (int m = USB_OFF; m <= USB_WAN; m++)
      if (configUsbModeAllowed((UsbMode)m)) cJSON_AddItemToArray(um, cJSON_CreateString(usbModeName((UsbMode)m)));
    mgmtCapsJson(caps);                                                // signed management (docs/MGMT.md §10)
  }
  mgmtStateJson(sys);         // sys.mgmt: paired, kid, auth_fail, last_ok_s, parent_pair, tunnel
  cfgsafeStatusJson(sys);     // sys.config_pending (commit-confirm), sys.restart_pending
  cJSON_AddStringToObject(sys, "rev", configSavedRev());
  cJSON_AddStringToObject(sys, "boot", mgmtBootId());   // 1.10: GET /api/mgmt's boot id, for signed readers (MGMT.md §12)

  addUplinkStatus(root);

  // Ethernet
  cJSON *eth = cJSON_AddObjectToObject(root, "eth");
  cJSON_AddStringToObject(eth, "mode", ethModeName(cfg.eth.mode));
  cJSON_AddBoolToObject(eth, "present", s_ethStarted);
  cJSON_AddStringToObject(eth, "chip", s_ethStarted ? ethChipName(s_ethChip) : "");
  // the W5100 has no PHY status register: its "link" only means the chip answers
  cJSON_AddBoolToObject(eth, "link_detect", !(s_ethStarted && s_ethChip == ETH_CHIP_W5100));
  if (s_ethStarted && s_ethChip == ETH_CHIP_W5100) {
    W5100Stats st;
    w5100GetStats(&st);
    cJSON *w = cJSON_AddObjectToObject(eth, "w5100");
    cJSON_AddBoolToObject(w, "alive", st.alive);
    cJSON_AddNumberToObject(w, "rx_frames", st.rxFrames);
    cJSON_AddNumberToObject(w, "tx_frames", st.txFrames);
    cJSON_AddNumberToObject(w, "rx_errors", st.rxErrors);
    cJSON_AddNumberToObject(w, "tx_errors", st.txErrors);
    cJSON_AddNumberToObject(w, "resets", st.resets);
  }
  cJSON_AddBoolToObject(eth, "link", s_ethStarted && ETH.linkUp());
  if (s_ethStarted) {
    cJSON_AddNumberToObject(eth, "speed", ETH.linkSpeed());
    cJSON_AddBoolToObject(eth, "full_duplex", ETH.fullDuplex());
    cJSON_AddStringToObject(eth, "mac", ETH.macAddress().c_str());
    addIp(eth, "ip", ETH.localIP());
  }

  // Wi-Fi
  cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
  cJSON_AddStringToObject(wifi, "mode", wifiModeName(cfg.wifi.mode));
  {
    wifi_mode_t wm;
    cJSON_AddBoolToObject(wifi, "radio_init", esp_wifi_get_mode(&wm) == ESP_OK);   // Wi-Fi driver initialised
  }
  if (s_wifiStarted) {
    if (lanActive(LAN_WIFI)) {
      cJSON_AddStringToObject(wifi, "ap_ssid", cfg.wifi.apSsid);
      cJSON_AddStringToObject(wifi, "ap_mac", WiFi.softAPmacAddress().c_str());
      addIp(wifi, "ap_ip", WiFi.softAPIP());
      cJSON_AddNumberToObject(wifi, "ap_channel", WiFi.channel());
      cJSON *cl = cJSON_AddArrayToObject(wifi, "clients");
      wifi_sta_list_t list;
      if (esp_wifi_ap_get_sta_list(&list) == ESP_OK) {
        for (int i = 0; i < list.num; i++) {
          cJSON *c = cJSON_CreateObject();
          cJSON_AddStringToObject(c, "mac", macStr(list.sta[i].mac).c_str());
          cJSON_AddNumberToObject(c, "rssi", list.sta[i].rssi);
          addHost(c, LAN_WIFI, list.sta[i].mac);
          cJSON_AddItemToArray(cl, c);
        }
      }
    }
    if (cfg.wifi.mode == WIFI_STA_M || cfg.wifi.mode == WIFI_APSTA_M) {
      cJSON_AddStringToObject(wifi, "sta_ssid", cfg.wifi.staSsid);
      cJSON_AddBoolToObject(wifi, "sta_connected", WiFi.isConnected());
      if (WiFi.isConnected()) {
        cJSON_AddNumberToObject(wifi, "sta_rssi", WiFi.RSSI());
        cJSON_AddStringToObject(wifi, "sta_bssid", WiFi.BSSIDstr().c_str());
        cJSON_AddNumberToObject(wifi, "sta_channel", WiFi.channel());
        addIp(wifi, "sta_ip", WiFi.localIP());
      }
    }
  }

  // HaLow
  cJSON *hl = cJSON_AddObjectToObject(root, "halow");
  cJSON_AddStringToObject(hl, "mode", halowModeName(cfg.halow.mode));
  cJSON_AddBoolToObject(hl, "started", s_halowStarted);
#if HLR_HALOW_MORSE
  if (cfg.halow.mode != HALOW_OFF) {
    cJSON_AddStringToObject(hl, "backend_state", HalowM.stateName());
    if (HalowM.error()[0]) cJSON_AddStringToObject(hl, "error", HalowM.error());
    cJSON_AddStringToObject(hl, "power_save", "off");
  }
#endif
  if (s_halowStarted) {
    cJSON_AddBoolToObject(hl, "connected", HLR_HALOW.status() == WL_CONNECTED);
    if (configIsUplink(cfg, WAN_HALOW)) cJSON_AddNumberToObject(hl, "link_check_fails", s_gwFails);
    cJSON_AddStringToObject(hl, "mac", HLR_HALOW.macAddress().c_str());
    addIp(hl, "ip", HLR_HALOW.localIP());
    cJSON_AddStringToObject(hl, "region", cfg.halow.region);
#if HLR_HALOW_MORSE
    String lib, fw, chip, bd, bv;
    if (HalowM.version(lib, fw, chip)) {
      cJSON_AddStringToObject(hl, "morselib", lib.c_str());
      cJSON_AddStringToObject(hl, "morse_fw", fw.c_str());
      cJSON_AddStringToObject(hl, "chip", chip.c_str());
    }
    if (HalowM.bcf(bd, bv)) cJSON_AddStringToObject(hl, "bcf", (bd + " " + bv).c_str());
    cJSON_AddStringToObject(hl, "ssid", cfg.halow.ssid);   // station only on Morse builds
    if (HalowM.status() == WL_CONNECTED) {
      cJSON_AddStringToObject(hl, "bssid", HalowM.BSSIDstr().c_str());
      int16_t rssi;
      int8_t noise;
      uint8_t bw;
      uint32_t freqHz;
      if (HalowM.linkStats(rssi, noise, bw, freqHz)) {
        cJSON_AddNumberToObject(hl, "rssi", rssi);
        cJSON_AddNumberToObject(hl, "noise", noise);
        cJSON_AddNumberToObject(hl, "bw", bw);
        cJSON_AddNumberToObject(hl, "freq_khz", (double)freqHz / 1000);
      } else {
        cJSON_AddNumberToObject(hl, "rssi", HalowM.RSSI());
      }
    }
#else
    struct mmwlan_version ver;
    if (mmwlan_get_version(&ver) == MMWLAN_SUCCESS) {
      cJSON_AddStringToObject(hl, "morselib", ver.morselib_version);
      cJSON_AddStringToObject(hl, "morse_fw", ver.morse_fw_version);
    }
    if (cfg.halow.mode == HALOW_AP) {
      cJSON_AddStringToObject(hl, "ssid", HaLow.HalowAPClass::SSID().c_str());
      cJSON_AddStringToObject(hl, "bssid", HaLow.HalowAPClass::BSSIDstr().c_str());
      cJSON_AddNumberToObject(hl, "channel", HaLow.getChannel());
      cJSON_AddNumberToObject(hl, "bw", HaLow.getBandwidth());
      cJSON_AddNumberToObject(hl, "freq_khz", HaLow.getFrequency() / 1000);
      cJSON *cl = cJSON_AddArrayToObject(hl, "clients");
      struct mmwlan_ap_sta_status sta[HALOW_AP_MAX_STAS];
      uint8_t cnt = HaLow.getStationList(sta, HALOW_AP_MAX_STAS);
      for (uint8_t i = 0; i < cnt; i++) {
        cJSON *c = cJSON_CreateObject();
        cJSON_AddStringToObject(c, "mac", macStr(sta[i].mac_addr).c_str());
        cJSON_AddNumberToObject(c, "aid", sta[i].aid);
        cJSON_AddStringToObject(c, "state", sta[i].state == MMWLAN_AP_STA_AUTHORIZED ? "authorized" : "associated");
        struct mmipal_sta_rssi r;
        if (mmipal_get_sta_rssi(sta[i].mac_addr, &r) == MMIPAL_SUCCESS) {
          cJSON_AddNumberToObject(c, "rssi", r.rssi);
          cJSON_AddNumberToObject(c, "noise", r.noise_dbm);
          cJSON_AddNumberToObject(c, "bw", r.bw_mhz);
        }
        cJSON_AddNumberToObject(c, "last_seen_ms", mmwlan_ap_get_sta_last_seen_ms(sta[i].mac_addr));
        addHost(c, LAN_HALOW, sta[i].mac_addr);
        cJSON_AddItemToArray(cl, c);
      }
      bssRelayStatus(hl);
    } else if (cfg.halow.mode == HALOW_STA) {
      cJSON_AddStringToObject(hl, "ssid", cfg.halow.ssid);
      if (HaLow.status() == WL_CONNECTED) {
        uint8_t bssid[6];
        cJSON_AddStringToObject(hl, "bssid", HaLow.BSSIDstr().c_str());
        struct mmipal_sta_rssi r;
        if (HaLow.BSSID(bssid) && mmipal_get_sta_rssi(bssid, &r) == MMIPAL_SUCCESS) {
          cJSON_AddNumberToObject(hl, "rssi", r.rssi);
          cJSON_AddNumberToObject(hl, "noise", r.noise_dbm);
          cJSON_AddNumberToObject(hl, "bw", r.bw_mhz);
          cJSON_AddNumberToObject(hl, "freq_khz", (double)r.freq_100khz * 100);
        } else {
          cJSON_AddNumberToObject(hl, "rssi", HaLow.RSSI());
        }
      }
    } else {  // mesh
      cJSON_AddStringToObject(hl, "ssid", cfg.halow.ssid);
      cJSON *pl = cJSON_AddArrayToObject(hl, "peers");
      struct mmwlan_mesh_link_stats ls[MMWLAN_MESH_LINK_STATS_MAX];
      size_t cnt = HaLow.meshGetLinkStats(ls, MMWLAN_MESH_LINK_STATS_MAX);
      for (size_t i = 0; i < cnt; i++) {
        static const uint8_t zero[6] = {0};
        if (!memcmp(ls[i].peer, zero, 6)) continue;   // unused stats slot
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "mac", macStr(ls[i].peer).c_str());
        cJSON_AddNumberToObject(p, "rssi", ls[i].rssi_avg);
        cJSON_AddNumberToObject(p, "rx_bytes", ls[i].rx_bytes);
        cJSON_AddNumberToObject(p, "tx_ok", ls[i].tx_ok);
        cJSON_AddNumberToObject(p, "tx_fail", ls[i].tx_fail);
        addHost(p, LAN_HALOW, ls[i].peer);
        cJSON_AddItemToArray(pl, p);
      }
      meshgwStatusJson(hl);   // halow.mesh: several gateways on one mesh
    }
#endif
  }
  // Link watchdog, while HaLow is an uplink. Its restart count lives in RTC RAM, which is
  // random after power-on until the watchdog first runs. reboot_in_s is the countdown for a
  // stuck HaLow while a backup uplink carries the traffic, so null with one uplink in use.
  // While the BASE selector runs, stuck_s and reboot_in_s are its own (halowWdSelector).
  if (baseSelConfigured()) baseSelStatusJson(hl);   // halow.base (it reads hl.rssi)
  if (configIsUplink(cfg, WAN_HALOW)) {
    bool sel = baseSelActive();
    uint32_t stuckS = sel ? baseSelStuckS() : halowStuckMs() / 1000;
    cJSON *wd = cJSON_AddObjectToObject(hl, "wd");
    cJSON_AddNumberToObject(wd, "fails", sel ? 0 : s_gwFails);
    cJSON_AddBoolToObject(wd, "reassoc_tried", s_wdReassocTried);
    cJSON_AddNumberToObject(wd, "reassocs", s_wdReassocs);
    cJSON_AddNumberToObject(wd, "stuck_s", stuckS);
    cJSON_AddNumberToObject(wd, "restarts", s_wdMagic == WD_MAGIC ? s_wdRestarts : 0);
    cJSON_AddBoolToObject(wd, "gave_up", s_wdGaveUp);
    int32_t ri = sel ? halowWdSelectorRebootIn(stuckS) : halowWdRebootIn();
    if (ri >= 0) cJSON_AddNumberToObject(wd, "reboot_in_s", ri);
    else cJSON_AddNullToObject(wd, "reboot_in_s");
    // the no-link ladder (halowDownCheck): seconds this station has been without its link (0 = up
    // or not watched), its re-associations since boot, and its restarts in a row (RTC RAM)
    cJSON_AddNumberToObject(wd, "down_s", s_halowDownSince ? (millis() - s_halowDownSince) / 1000 : 0);
    cJSON_AddNumberToObject(wd, "down_reassocs", s_wdDownReassocs);
    cJSON_AddNumberToObject(wd, "down_restarts", s_downMagic == WD_DOWN_MAGIC ? s_downRestarts : 0);
  }

  loraStatusJson(root);   // optional LoRa module
  gpsStatusJson(root);    // optional GPS receiver
  batteryStatusJson(root);   // optional battery monitor
  displayStatusJson(root);   // optional TFT display
  netstatsStatusJson(root);  // traffic and CPU load

  // USB network adapter
  {
    cJSON *u = cJSON_AddObjectToObject(root, "usb");
    UsbNetStatus st;
    usbnetGetStatus(st);
    cJSON_AddStringToObject(u, "mode", usbModeName(cfg.usb.mode));
    cJSON_AddBoolToObject(u, "started", st.started);
    cJSON_AddBoolToObject(u, "mounted", st.mounted);
    cJSON_AddBoolToObject(u, "suspended", st.suspended);
    cJSON_AddBoolToObject(u, "link", st.linkUp);
    addIp(u, "lan_default", configUsbDefaultIp());   // this unit's own subnet (.1), whatever the mode
    if (cfg.usb.mode != USB_OFF) {
      if (!st.paused) {   // the MACs are picked when USB networking starts
        cJSON_AddStringToObject(u, "mac", macStr(st.mac).c_str());
        cJSON_AddStringToObject(u, "host_mac", macStr(st.hostMac).c_str());
      }
      if (cfg.usb.mode == USB_LAN) {
        addIp(u, "ip", cfg.usb.lan.ip);
        cJSON_AddBoolToObject(u, "offer_gateway", cfg.usb.offerGateway);
      } else {   // the uplink: its live address ("0.0.0.0" without one; also in uplinks[])
        uint32_t ip, mask, gw;
        usbnetUplinkAddr(ip, mask, gw);
        addIp(u, "ip", IPAddress(ip));
        addIp(u, "mask", IPAddress(mask));
        addIp(u, "gw", IPAddress(gw));
        cJSON_AddBoolToObject(u, "dhcp", cfg.ul.ifs[wanIdx(WAN_USB)].dhcp);
        cJSON_AddBoolToObject(u, "wan_admin", cfg.usb.wanAdmin);
      }
      if (st.error) cJSON_AddStringToObject(u, "error", st.error);
      if (st.paused) cJSON_AddStringToObject(u, "paused", st.paused);
    }
    cJSON_AddNumberToObject(u, "rx_frames", st.rxFrames);
    cJSON_AddNumberToObject(u, "tx_frames", st.txFrames);
    cJSON_AddNumberToObject(u, "rx_drops", st.rxDrops);
    cJSON_AddNumberToObject(u, "tx_drops", st.txDrops);
    cJSON_AddNumberToObject(u, "stall_resets", st.stallResets);
  }

  // LANs
  cJSON *lans = cJSON_AddArrayToObject(root, "lans");
  for (int i = 0; i < LAN_COUNT; i++) {
    if (!lanActive(i)) continue;
    const LanCfg &l = lanCfg(i);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "iface", kLanName[i]);
    struct netif *n = lanNetif(i);
    cJSON_AddBoolToObject(o, "up", netifIp(n) != 0);
    addIp(o, "ip", l.ip);
    addIp(o, "mask", l.mask);
    cJSON_AddBoolToObject(o, "dhcp", l.dhcp);
    cJSON_AddBoolToObject(o, "nat", l.nat);
    cJSON_AddBoolToObject(o, "nat_active", s_naptIp[i] != 0);
    cJSON_AddBoolToObject(o, "isolate", l.isolate);
    cJSON_AddItemToArray(lans, o);
  }

  // Port-forward listeners / sessions, same order as cfg.pf
  cJSON *pf = cJSON_Parse(portFwdStatusJson().c_str());
  if (pf) cJSON_AddItemToObject(root, "port_forwards", pf);

  // Leases
  cJSON *ls = cJSON_AddArrayToObject(root, "leases");
  Lease copy[MAX_LEASES];
  portENTER_CRITICAL(&s_leaseMux);
  memcpy(copy, s_leases, sizeof(copy));
  portEXIT_CRITICAL(&s_leaseMux);
  for (int i = 0; i < MAX_LEASES; i++) {
    if (!copy[i].used) continue;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "iface", kLanName[copy[i].iface]);
    cJSON_AddStringToObject(o, "mac", macStr(copy[i].mac).c_str());
    addIp(o, "ip", IPAddress(copy[i].ip));
    cJSON_AddNumberToObject(o, "age_s", (millis() - copy[i].seenMs) / 1000);
    addHost(o, copy[i].iface, copy[i].mac);
    cJSON_AddItemToArray(ls, o);
  }
  return root;
}

String netStatusJson() { return printAndFree((cJSON *)netStatusTree()); }

// One scan engine entry: the legacy keys plus bw and freq_khz (the Morse scan's list)
static void addHalowScanEntry(cJSON *arr, const HalowScanEntry &e) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "ssid", e.ssid);
  cJSON_AddStringToObject(o, "bssid", macStr(e.bssid).c_str());
  cJSON_AddNumberToObject(o, "rssi", e.rssi);
  cJSON_AddNumberToObject(o, "noise", e.noise);
  cJSON_AddNumberToObject(o, "channel", e.chan);
  cJSON_AddNumberToObject(o, "bw", e.opBw);
  cJSON_AddNumberToObject(o, "freq_khz", e.freqHz / 1000);
  cJSON_AddStringToObject(o, "security", e.sec);
  cJSON_AddItemToArray(arr, o);
}

static const int HALOW_SCAN_MAXN = 32;   // the engine's buffer

static HalowScanEntry *halowScanAlloc() {
  size_t sz = sizeof(HalowScanEntry) * HALOW_SCAN_MAXN;
  return (HalowScanEntry *)(psramFound() ? ps_malloc(sz) : malloc(sz));
}

// a move between BASEs owns the station: a web scan now would end its association attempt
static String halowScanMoveBusy() { return "{\"results\":[],\"error\":\"a BASE move is in progress, try again\"}"; }

#if HLR_HALOW_MORSE
String netHalowScanJson() {
  if (baseSelBusy()) return halowScanMoveBusy();
  cJSON *root = cJSON_CreateObject();
  if (!s_halowStarted) {
    cJSON_AddStringToObject(root, "error", "HaLow is not running");
    return printAndFree(root);
  }
  HalowScanEntry *res = halowScanAlloc();
  if (!res) {
    cJSON_AddStringToObject(root, "error", "out of memory");
    return printAndFree(root);
  }
  String err;
  int n = HalowM.scan(res, HALOW_SCAN_MAXN, 60000, err);
  cJSON *arr = cJSON_AddArrayToObject(root, "results");
  for (int i = 0; i < n; i++) addHalowScanEntry(arr, res[i]);
  if (n < 0) cJSON_AddStringToObject(root, "error", err.c_str());
  free(res);
  return printAndFree(root);
}
#else
// Heltec's scanNetworks() ignores its `async` argument and gives up after a fixed
// 10 s, but a full scan of a large region (US: 48 channel/bandwidth entries) takes
// longer, so it always reported "failed". These knobs are protected statics; a
// derived class can set them, after which we start the scan and poll ourselves.
static const int16_t HALOW_SCAN_RUNNING = -1;   // private #define in HalowScan.cpp
struct HalowScanKnobs : public HalowScanClass {
  static void set(bool async, uint32_t timeoutMs) { _scanAsync = async; _scanTimeout = timeoutMs; }
};

static String halowScanEngineJson();
static const char *halowScanStateName(HalowScanState st);

String netHalowScanJson() {
  if (baseSelBusy()) return halowScanMoveBusy();
  cJSON *root = cJSON_CreateObject();
  if (!s_halowStarted) {
    cJSON_AddStringToObject(root, "error", "HaLow is not running");
    return printAndFree(root);
  }
  if (cfg.halow.mode == HALOW_AP || cfg.halow.mode == HALOW_MESH_GW) {
    // the MM6108 does not scan while it is running an AP / mesh gateway
    cJSON_AddArrayToObject(root, "results");
    cJSON_AddStringToObject(root, "error", "HaLow scanning works in client (STA) or mesh-point mode only");
    return printAndFree(root);
  }
  if (baseSelActive()) {   // the selector scans through the engine: so does the web scan
    cJSON_Delete(root);
    return halowScanEngineJson();
  }
  if (halowScanBusy()) {
    // a scan engine scan (async API) owns the radio's scan: a library scan now would hit an
    // MMOSAL_ASSERT in HalowScan.cpp
    cJSON_AddArrayToObject(root, "results");
    cJSON_AddStringToObject(root, "error", "a HaLow scan is already running, try again");
    return printAndFree(root);
  }
  HalowScanKnobs::set(true, 60000);
  int16_t n = HaLow.scanNetworks(true, true);
  uint32_t t0 = millis();
  while (n == HALOW_SCAN_RUNNING && millis() - t0 < 60000) {
    delay(200);
    n = HaLow.scanComplete();
  }
  cJSON *arr = cJSON_AddArrayToObject(root, "results");
  for (int i = 0; i < n; i++) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ssid", HaLow.SSID(i).c_str());
    cJSON_AddStringToObject(o, "bssid", HaLow.BSSIDstr(i).c_str());
    cJSON_AddNumberToObject(o, "rssi", HaLow.RSSI(i));
    cJSON_AddNumberToObject(o, "noise", HaLow.noise(i));
    cJSON_AddNumberToObject(o, "channel", HaLow.channel(i));
    cJSON_AddStringToObject(o, "security", HaLow.encryptionTypeStr(i).c_str());
    cJSON_AddItemToArray(arr, o);
  }
  if (n < 0) cJSON_AddStringToObject(root, "error", "scan failed (not supported in this mode?)");
  HaLow.scanDelete();
  return printAndFree(root);
}

// A blocking web scan through the scan engine, for when the engine scans on its own (BASE
// selector): a library scan would then collide with its scans in the driver. Same texts and
// keys as the Morse scan.
static String halowScanEngineJson() {
  cJSON *root = cJSON_CreateObject();
  cJSON *arr = cJSON_AddArrayToObject(root, "results");
  const char *err = nullptr;
  if (halowStaHeld()) {
    err = "HaLow is held off by an uplink test fault, try again later";
  } else if (!halowScanClaim(HSO_WEB)) {
    err = halowScanInfo().owner == HSO_SEL ? "a HaLow scan is already running (BASE selector), try again"
                                           : "a HaLow scan is already running, try again";
  } else {
    enum mmwlan_status st = halowScanStart(HSO_WEB, false, 0);
    HalowScanInfo si = halowScanInfo();
    uint32_t t0 = millis();
    while (si.st == HSS_RUNNING && millis() - t0 < 60000) {
      delay(200);
      halowScanService();
      si = halowScanInfo();
    }
    int n = 0;
    if (si.st == HSS_OK || si.st == HSS_TERMINATED) {
      HalowScanEntry *res = halowScanAlloc();
      if (res) {
        n = halowScanCopy(res, HALOW_SCAN_MAXN);
        for (int i = 0; i < n; i++) addHalowScanEntry(arr, res[i]);
        free(res);
      } else {
        err = "out of memory";
      }
    }
    if (si.st == HSS_RUNNING) err = "scan timed out";   // the engine aborts it at 90 s
    else if (si.st == HSS_FAILED) err = st == MMWLAN_NO_MEM ? "out of memory" : "scan request rejected by the driver";
    else if (si.st == HSS_TERMINATED && !n && !err) err = "scan rejected (radio busy, try again)";
    logf("halow: web scan gen %u start %d, ended %s n %d after %u ms", (unsigned)si.gen, (int)st,
         halowScanStateName(si.st), n, (unsigned)(si.st == HSS_RUNNING ? millis() - t0 : si.endMs - si.startMs));
  }
  if (err) cJSON_AddStringToObject(root, "error", err);
  return printAndFree(root);
}
#endif

// The async API's names: a claim whose start is still queued (Morse) is already "running", as
// the generation it will get
static const char *halowScanStateName(HalowScanState st) {
  static const char *const k[] = {"idle", "running", "running", "ok", "terminated", "failed"};
  return st <= HSS_FAILED ? k[st] : "idle";
}
static uint32_t halowScanShownGen(const HalowScanInfo &si) { return si.st == HSS_CLAIMED ? si.gen + 1 : si.gen; }

String netHalowScanAsyncJson(bool start, int &code) {
  code = 200;
  cJSON *root = cJSON_CreateObject();
  if (start) {
    const char *fail = !s_halowStarted                ? "HaLow is not running"
                       : cfg.halow.mode != HALOW_STA ? "the background HaLow scan works in client (STA) mode only"
                                                     : nullptr;
    if (fail) {
      cJSON_AddStringToObject(root, "state", "failed");
      cJSON_AddArrayToObject(root, "results");
      cJSON_AddStringToObject(root, "error", fail);
      return printAndFree(root);
    }
    const char *refuse = nullptr;   // 409: the caller tries again later
    if (baseSelBusy()) {
      refuse = "a BASE move is in progress, try again";
    } else if (halowStaHeld()) {
      refuse = "HaLow is held off by an uplink test fault, try again later";
    } else if (!halowScanClaim(HSO_WEB)) {
      // a web scan claimed or running already: the reply below reports it
      if (halowScanInfo().owner == HSO_SEL) refuse = "a HaLow scan is already running (BASE selector), try again";
    } else {
#if HLR_HALOW_MORSE
      if (!HalowM.scanStart()) {   // the halow task starts it
        halowScanRelease(HSO_WEB);
        refuse = "HaLow task busy, try again";
      }
#else
      enum mmwlan_status st = halowScanStart(HSO_WEB, false, 0);   // the loop task owns the driver here
      HalowScanInfo s0 = halowScanInfo();
      logf("halow: web scan gen %u start %d, %s (async)", (unsigned)s0.gen, (int)st, halowScanStateName(s0.st));
      if (st != MMWLAN_SUCCESS) fail = st == MMWLAN_NO_MEM ? "out of memory" : "scan request rejected by the driver";
#endif
    }
    if (refuse) {
      code = 409;
      cJSON_AddBoolToObject(root, "ok", false);
      cJSON_AddStringToObject(root, "error", refuse);
      return printAndFree(root);
    }
    HalowScanInfo si = halowScanInfo();
    cJSON_AddStringToObject(root, "state", halowScanStateName(si.st));
    cJSON_AddNumberToObject(root, "gen", halowScanShownGen(si));
    if (fail) {
      cJSON_AddArrayToObject(root, "results");
      cJSON_AddStringToObject(root, "error", fail);
    }
    return printAndFree(root);
  }

  // the latest engine scan (a web or a selector one); results once it ended OK or TERMINATED
  HalowScanInfo si = halowScanInfo();
  HalowScanEntry *res = nullptr;
  int n = 0;
  if (si.st == HSS_OK || si.st == HSS_TERMINATED) {
    res = halowScanAlloc();
    if (res) n = halowScanCopy(res, HALOW_SCAN_MAXN);
    HalowScanInfo cur = halowScanInfo();
    if (cur.gen != si.gen || cur.st != si.st) {   // a new scan started meanwhile: report that one
      si = cur;
      n = 0;
    }
  }
  bool claimed = si.st == HSS_CLAIMED, running = claimed || si.st == HSS_RUNNING;
  static const char *const kOwner[] = {"none", "web", "sel"};
  cJSON_AddStringToObject(root, "state", halowScanStateName(si.st));
  cJSON_AddStringToObject(root, "owner", si.owner <= HSO_SEL ? kOwner[si.owner] : "none");
  cJSON_AddNumberToObject(root, "gen", halowScanShownGen(si));
  cJSON_AddBoolToObject(root, "directed", claimed ? si.owner == HSO_SEL : si.directed);
  if (si.st == HSS_IDLE) cJSON_AddNullToObject(root, "age_s");
  else cJSON_AddNumberToObject(root, "age_s", claimed ? 0 : (millis() - (running ? si.startMs : si.endMs)) / 1000);
  cJSON *arr = cJSON_AddArrayToObject(root, "results");
  for (int i = 0; i < n; i++) addHalowScanEntry(arr, res[i]);
  free(res);
  return printAndFree(root);
}

String netWifiScanJson() {
  cJSON *root = cJSON_CreateObject();
  if (cfg.wifi.mode == WIFI_OFF_M) {
    cJSON_AddStringToObject(root, "error", "Wi-Fi is off");
    return printAndFree(root);
  }
  int n = WiFi.scanNetworks(false, true);
  cJSON *arr = cJSON_AddArrayToObject(root, "results");
  for (int i = 0; i < n; i++) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ssid", WiFi.SSID(i).c_str());
    cJSON_AddStringToObject(o, "bssid", WiFi.BSSIDstr(i).c_str());
    cJSON_AddNumberToObject(o, "rssi", WiFi.RSSI(i));
    cJSON_AddNumberToObject(o, "channel", WiFi.channel(i));
    cJSON_AddBoolToObject(o, "open", WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
    cJSON_AddItemToArray(arr, o);
  }
  if (n < 0) cJSON_AddStringToObject(root, "error", "scan failed");
  WiFi.scanDelete();
  return printAndFree(root);
}

String netChannelsJson(const char *region) {
  cJSON *root = cJSON_CreateObject();
  const struct mmwlan_s1g_channel_list *cl = mmwlan_lookup_regulatory_domain(get_regulatory_db(), region ? region : "US");
  cJSON *arr = cJSON_AddArrayToObject(root, "channels");
  if (cl) {
    for (unsigned i = 0; i < cl->num_channels; i++) {
      const struct mmwlan_s1g_channel &c = cl->channels[i];
      cJSON *o = cJSON_CreateObject();
      cJSON_AddNumberToObject(o, "ch", c.s1g_chan_num);
      cJSON_AddNumberToObject(o, "bw", c.bw_mhz);
      cJSON_AddNumberToObject(o, "freq_khz", c.centre_freq_hz / 1000);
      cJSON_AddNumberToObject(o, "eirp", c.max_tx_eirp_dbm);
      cJSON_AddNumberToObject(o, "duty", c.duty_cycle_sta);
      cJSON_AddItemToArray(arr, o);
    }
  } else {
    cJSON_AddStringToObject(root, "error", "unknown region");
  }
  return printAndFree(root);
}
