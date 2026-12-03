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
#include <lwip/tcpip.h>
#include <lwip/netif.h>
#include <lwip/udp.h>
#include <lwip/dns.h>
#include <lwip/lwip_napt.h>
#include <lwip/prot/ip.h>
#include <dhcpserver/dhcpserver.h>
#include <dhcpserver/dhcpserver_options.h>

#include <ping/ping_sock.h>
#include "mmwlan.h"
#include "mmipal.h"
#include "mmregdb.h"
#include "cJSON.h"

#include "netmgr.h"
#include "logbuf.h"
#include "portfwd.h"
#include "clients.h"
#include "usbnet.h"
#include "imgtag.h"
#include "memguard.h"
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
static bool s_ethStarted = false;
static bool s_ethLinkUp = false;
static EthChip s_ethChip = ETH_CHIP_AUTO;   // chip actually started (AUTO = none)
static bool s_ethWanRx = true;   // W5100 WAN: frames seen recently (see ethW5100WanCheck)
static bool s_wifiStarted = false;
// Wi-Fi client reconnect with exponential backoff (see onNetEvent / netLoop)
static uint32_t s_staRetryAt = 0;      // millis() of the next attempt (0 = none pending)
static uint32_t s_staBackoffMs = 5000;
static uint8_t s_staLastReason = 0;
static bool s_halowStarted = false;
static bool s_halowDhcpOn = false;
static uint32_t s_wanLostSince = 0;   // millis() when WAN went down (0 = up)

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

static struct netif *wanNetif() {
  switch (configWanIf(cfg)) {
    case WAN_ETH: return s_ethStarted ? implOf(ETH.netif()) : nullptr;
    case WAN_WIFI: return s_wifiStarted ? implOf(WiFi.STA.netif()) : nullptr;
    case WAN_HALOW: return s_halowStarted ? HLR_HALOW.netif() : nullptr;
    default: return nullptr;
  }
}

static uint32_t netifIp(struct netif *n) {
  if (!n || !netif_is_up(n)) return 0;
  return ip4_addr_get_u32(netif_ip4_addr(n));
}

static const char *wanName() {
  switch (configWanIf(cfg)) {
    case WAN_ETH: return "eth";
    case WAN_WIFI: return "wifi";
    case WAN_HALOW: return "halow";
    default: return "none";
  }
}

// WAN address only while the uplink is really connected. A static address stays
// on the netif when the link drops, so the address alone is not enough.
static uint32_t wanIpIfLinked() {
  struct netif *n = wanNetif();
  uint32_t ip = netifIp(n);
  if (!ip || !netif_is_link_up(n)) return 0;
  switch (configWanIf(cfg)) {
    case WAN_HALOW: return HLR_HALOW.status() == WL_CONNECTED ? ip : 0;
    case WAN_WIFI: return WiFi.STA.connected() ? ip : 0;
    case WAN_ETH: return ETH.linkUp() && s_ethWanRx ? ip : 0;   // W5100: linkUp() is not cable state
    default: return 0;
  }
}

bool netWanUp() { return wanIpIfLinked() != 0; }
IPAddress netWanIp() { return IPAddress(netifIp(wanNetif())); }

IPAddress netUpstreamDns(uint8_t idx) {
  IPAddress over = idx == 0 ? cfg.sys.dns1 : cfg.sys.dns2;
  if ((uint32_t)over) return over;
  if (configWanIf(cfg) != WAN_NONE && !cfg.wan.dhcp) {
    IPAddress st = idx == 0 ? cfg.wan.dns1 : cfg.wan.dns2;
    if ((uint32_t)st) return st;
  }
  if ((uint32_t)s_wanDns[idx]) return s_wanDns[idx];
  return idx == 0 ? IPAddress(1, 1, 1, 1) : IPAddress(8, 8, 8, 8);
}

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
  for (int i = 0; i < LAN_COUNT; i++) {
    if (!lanActive(i)) continue;
    uint32_t ip = (uint32_t)lanCfg(i).ip, m = (uint32_t)lanCfg(i).mask;
    if ((p & m) == (ip & m)) return true;
  }
  return false;
}

bool netIsWanAddress(IPAddress addr) {
  uint32_t w = netifIp(wanNetif());
  return w && w == (uint32_t)addr;
}

int netLanOfNetif(const struct netif *n) {
  if (!n) return -1;
  for (int i = 0; i < LAN_COUNT; i++)
    if (lanNetif(i) == n) return i;
  return -1;
}

bool netIsWanNetif(const struct netif *n) { return n && n == wanNetif(); }

bool netLanUp(int lan) { return lan >= 0 && lan < LAN_COUNT && netifIp(lanNetif(lan)) != 0; }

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

// DNS server handed out to DHCP clients on a LAN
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

static void applyRoutingCb(void *) {
  // 1) default route -> WAN. esp_netif re-picks the default whenever one of
  //    its interfaces changes state and it does not know about the HaLow
  //    netif, so this is re-asserted periodically.
  struct netif *wan = wanNetif();
  uint32_t wanIp = netifIp(wan);
  if (wan && wanIp && netif_default != wan) netif_set_default(wan);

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

  // 3) the router's own resolver uses the upstream DNS
  //    (port forwards are handled by portfwd.cpp: this lwIP build has no ip_portmap)
  uint32_t up = (uint32_t)netUpstreamDns(0);
  const ip_addr_t *cur0 = dns_getserver(0), *cur1 = dns_getserver(1);
  uint32_t up1 = (uint32_t)netUpstreamDns(1);
  bool same = IP_IS_V4(cur0) && ip4_addr_get_u32(ip_2_ip4(cur0)) == up && IP_IS_V4(cur1) &&
              ip4_addr_get_u32(ip_2_ip4(cur1)) == up1;
  if (wanIp && !same) {
    ip_addr_t d1, d2;
    IP_ADDR4(&d1, 0, 0, 0, 0);
    ip_addr_set_ip4_u32(&d1, up);
    ip_addr_set_ip4_u32(&d2, (uint32_t)netUpstreamDns(1));
    IP_SET_TYPE(&d1, IPADDR_TYPE_V4);
    IP_SET_TYPE(&d2, IPADDR_TYPE_V4);
    dns_setserver(0, &d1);
    dns_setserver(1, &d2);
    s_upstreamApplied = up;
  }
}

static void scheduleRouting() { tcpip_callback(applyRoutingCb, nullptr); }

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
  clientsDhcpServerStarted();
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
  ETH.setHostname(cfg.sys.hostname);
  if (e.mode == ETH_LAN) {
    ETH.config(e.lan.ip, e.lan.ip, e.lan.mask, lanDnsFor(LAN_ETH));
    logf("eth: LAN %s/%s", e.lan.ip.toString().c_str(), e.lan.mask.toString().c_str());
  } else if (!cfg.wan.dhcp) {
    ETH.config(cfg.wan.ip, cfg.wan.gw, cfg.wan.mask, cfg.wan.dns1, cfg.wan.dns2);
    logf("eth: WAN static %s gw %s", cfg.wan.ip.toString().c_str(), cfg.wan.gw.toString().c_str());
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
  const WifiCfg &w = cfg.wifi;
  // AP+client share one radio and the AP follows the uplink's channel; searching
  // only on the AP channel keeps the AP on-air while (re)connecting.
  int32_t ch = w.mode == WIFI_APSTA_M ? w.apChannel : 0;
  WiFi.begin(w.staSsid, w.staPass[0] ? w.staPass : nullptr, ch);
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
    if (!cfg.wan.dhcp) WiFi.config(cfg.wan.ip, cfg.wan.gw, cfg.wan.mask, cfg.wan.dns1, cfg.wan.dns2);
    // Our own backoff instead of Arduino's immediate retries: in AP+client mode every
    // connect attempt scans away from the AP's channel, so a failing uplink retried
    // every few seconds makes the AP unusable for its clients.
    WiFi.setAutoReconnect(false);
    staConnect();
    logf("wifi: connecting to '%s' (%s)", w.staSsid, cfg.wan.dhcp ? "DHCP" : "static");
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

#ifdef HT_RC3268
  pinMode(HALOW_LDO_CTRL, OUTPUT);
  digitalWrite(HALOW_LDO_CTRL, HALOW_LDO_ENABLE);
  delay(20);
#endif

  // validation allows only "off" and "sta" on Morse builds
  HalowMorseParams p{};
  strlcpy(p.region, h.region, sizeof(p.region));
  strlcpy(p.ssid, h.ssid, sizeof(p.ssid));
  strlcpy(p.pass, h.pass, sizeof(p.pass));
  p.dhcp = cfg.wan.dhcp;
  p.ip = cfg.wan.ip;
  p.mask = cfg.wan.mask;
  p.gw = cfg.wan.gw;
  p.dns1 = cfg.wan.dns1;
  p.dns2 = cfg.wan.dns2;
  p.txPowerDbm = h.txPowerDbm;
  HalowM.beginSta(p, halowEvent, 10000);   // <= 10 s, then setup() continues regardless
  memset(p.pass, 0, sizeof(p.pass));
  logf("halow: STA '%s' region %s (%s), Morse backend %s", h.ssid, h.region, cfg.wan.dhcp ? "DHCP" : "static",
       HalowM.stateName());
  // s_halowStarted is set by netLoop() once the backend is running
}
#else
static void halowLeaseCb(IPAddress ip, const uint8_t mac[6]) {
  leaseRecord(LAN_HALOW, mac, (uint32_t)ip);
}

static void halowEvent(HaLowEvent_t ev) {
  logf("halow: %s", HaLow.eventName(ev));
  if (ev == ARDUINO_HALOW_EVENT_GOT_IP && configWanIf(cfg) == WAN_HALOW) {
    learnWanDns(HaLow.dnsIP(0), HaLow.dnsIP(1));
  }
}

static void halowBegin() {
  HalowCfg &h = cfg.halow;
  if (h.mode == HALOW_OFF) return;

#ifdef HT_RC3268
  pinMode(HALOW_LDO_CTRL, OUTPUT);
  digitalWrite(HALOW_LDO_CTRL, HALOW_LDO_ENABLE);
  delay(20);
#endif

  HaLow.onEvent(halowEvent);
  const char *pass = h.pass[0] ? h.pass : nullptr;
  bool isLan = h.mode == HALOW_AP || h.mode == HALOW_MESH_GW;

  if (isLan) {
    IPAddress dns = lanDnsFor(LAN_HALOW);
    HaLow.config(h.lan.ip, h.lan.ip, h.lan.mask, dns, netUpstreamDns(1));
  } else if (!cfg.wan.dhcp) {
    HaLow.config(cfg.wan.ip, cfg.wan.gw, cfg.wan.mask, cfg.wan.dns1, cfg.wan.dns2);
  }
  if (h.mode == HALOW_AP) {
    if (h.beaconTU) HaLow.setBeaconIntervalTUs(h.beaconTU);
    if (h.dtim) HaLow.setDtimPeriod(h.dtim);
    HaLow.setMaxStas(h.maxStas);
  }

  HaLow.init(h.region);
  memguardHalowUp();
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
    case HALOW_STA:
      // begin() copies the passphrase with strncpy: pass "" (never NULL) for open networks
      HaLow.begin(h.ssid, h.pass, h.pass[0] ? MMWLAN_SAE : MMWLAN_OPEN, h.region);
      ok = true;
      logf("halow: STA connecting to '%s' region %s (%s)", h.ssid, h.region, cfg.wan.dhcp ? "DHCP" : "static");
      break;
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
      if (cfg.eth.mode == ETH_WAN) learnWanDns(ETH.dnsIP(0), ETH.dnsIP(1));
      tcpip_callback(lanDhcpStartCb, (void *)(uintptr_t)LAN_ETH);
      break;
    case ARDUINO_EVENT_ETH_LOST_IP: logf("eth: lost IP"); break;
    case ARDUINO_EVENT_WIFI_STA_CONNECTED: logf("wifi: connected to '%s'", cfg.wifi.staSsid); break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      uint8_t r = info.wifi_sta_disconnected.reason;
      if (r != s_staLastReason) logf("wifi: disconnected (reason %u), retrying with backoff", r);
      s_staLastReason = r;
      if (cfg.wifi.mode == WIFI_STA_M || cfg.wifi.mode == WIFI_APSTA_M) {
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
      learnWanDns(WiFi.dnsIP(0), WiFi.dnsIP(1));
      break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      logf("wifi: AP client %s joined", macStr(info.wifi_ap_staconnected.mac).c_str());
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      logf("wifi: AP client %s left", macStr(info.wifi_ap_stadisconnected.mac).c_str());
      break;
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED:
      leaseRecord(LAN_WIFI, info.wifi_ap_staipassigned.mac, info.wifi_ap_staipassigned.ip.addr);
      break;
    default: break;
  }
  scheduleRouting();
}

// ---------------------------------------------------------------------------
// HaLow link-health watchdog (HaLow client / mesh point as WAN)
//
// Seen on hardware: after the AP restarts, the station sometimes re-associates
// into a state where it reports "connected" and keeps its IP, but no data passes
// in either direction until the station side is restarted. While HaLow is the
// uplink and claims to be connected, ping the gateway every 10 s; after 4
// consecutive failures (~40 s) restart, which reliably clears the condition.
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
static uint8_t s_gwFails = 0;

static void gwPingOk(esp_ping_handle_t, void *) { s_gwPingOk = true; }
static void gwPingEnd(esp_ping_handle_t, void *) { s_gwPingDone = true; }

static void halowLinkCheck() {
  bool watching = configWanIf(cfg) == WAN_HALOW && s_halowStarted && HLR_HALOW.status() == WL_CONNECTED;
  if (s_gwPing) {
    if (!s_gwPingDone) return;              // previous probe still running
    esp_ping_delete_session(s_gwPing);
    s_gwPing = nullptr;
    if (watching) {
      if (s_wdMagic != WD_MAGIC) { s_wdMagic = WD_MAGIC; s_wdRestarts = 0; }   // power-on: RTC RAM is random
      if (s_gwPingOk) {
        if (s_gwFails >= 2) logf("halow: gateway reachable again");
        s_gwFails = 0;
        s_wdRestarts = 0;
        s_wdGaveUp = false;
      } else if (++s_gwFails >= 4) {
        if (s_wdRestarts < WD_MAX_RESTARTS) {
          s_wdRestarts++;
          logf("halow: associated but the gateway has not answered for ~40 s; restarting to recover the link (%u/%u)",
               (unsigned)s_wdRestarts, (unsigned)WD_MAX_RESTARTS);
          delay(200);
          ESP.restart();
        } else if (!s_wdGaveUp) {
          s_wdGaveUp = true;
          logf("halow: gateway still unreachable after %u restarts; link watchdog paused (check the WAN gateway setting)",
               (unsigned)WD_MAX_RESTARTS);
        }
      } else if (s_gwFails == 2) {
        logf("halow: gateway not answering (link check %u/4)", s_gwFails);
      }
    }
  }
  if (!watching) { s_gwFails = 0; return; }
  struct netif *w = wanNetif();
  uint32_t gw = w ? ip4_addr_get_u32(netif_ip4_gw(w)) : 0;
  if (!gw) return;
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

// W5100 as WAN: the chip has no link-status register, so ETH.linkUp() only means
// "the chip answers on SPI" and an unplugged cable would look like a live uplink.
// Count the uplink as up only while frames arrive. After 10 s of silence, ping the
// gateway so its ARP / ICMP replies show up as traffic; after 30 s without any
// frame netWanUp() goes false, which the status page and the WAN watchdog see.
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
  if (!s_ethStarted || s_ethChip != ETH_CHIP_W5100 || configWanIf(cfg) != WAN_ETH) {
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
    logf(rx ? "eth: WAN frames arriving again"
            : "eth: no frames from the WAN for 30 s (cable or upstream down?); WAN counted as down");
  }
  if (quiet < ETH_WAN_PING_AFTER_MS || s_ethPing) return;
  struct netif *w = wanNetif();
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
  memset(s_leases, 0, sizeof(s_leases));
  Network.onEvent(onNetEvent);
  logf("net: WAN=%s eth=%s wifi=%s halow=%s usb=%s", wanName(), ethModeName(cfg.eth.mode), wifiModeName(cfg.wifi.mode),
       halowModeName(cfg.halow.mode), usbModeName(cfg.usb.mode));
  // HaLow first: it needs the most contiguous internal RAM for its buffers.
  // USB last: it takes the USB port over from USB-Serial/JTAG (console moves).
#if HLR_HALOW_MORSE
  // esp_netif / lwIP tcpip thread + default event loop, without touching the Wi-Fi
  // radio. Must exist before mmipal_init (it would otherwise start its own tcpip
  // thread) and for the USB LAN when HaLow is off and Wi-Fi is never started (XIAO).
  if (!Network.begin()) logf("net: esp_netif init FAILED");
  entropyBegin();   // before the HaLow driver seeds its DRBG (see entropyBegin)
#endif
  HEAPWATCH("netBegin start");
  halowBegin();
  HEAPWATCH("after halowBegin");
  wifiBegin();
  HEAPWATCH("after wifiBegin");
  ethBegin();
  HEAPWATCH("after ethBegin");
  usbnetBegin();
  HEAPWATCH("after usbnetBegin");
  scheduleRouting();
}

// usbnetLoop(): the USB host attached (NCM data interface selected) or left
void netUsbLinkChanged(bool up) {
  if (up) tcpip_callback(lanDhcpStartCb, (void *)(uintptr_t)LAN_USB);
  scheduleRouting();
}

void netLoop() {
  static uint32_t lastTick = 0;
  uint32_t now = millis();
  if (now - lastTick < 1000) return;
  lastTick = now;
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

  // HaLow uplink health (every 10 s)
  static uint8_t linkTick = 0;
  if (++linkTick >= 10) { linkTick = 0; halowLinkCheck(); }

  // W5100 Ethernet uplink health (no link-status register)
  ethW5100WanCheck(now);

  // Re-assert routes / NAPT / port forwards every 2 s (all idempotent)
  static uint8_t n = 0;
  if (++n >= 2) { n = 0; scheduleRouting(); }

  // WAN watchdog
  if (configWanIf(cfg) != WAN_NONE) {
    if (netWanUp()) {
      if (s_wanLostSince) logf("wan: up (%s)", netWanIp().toString().c_str());
      s_wanLostSince = 0;
    } else {
      if (!s_wanLostSince) s_wanLostSince = now ? now : 1;
      if (cfg.sys.wanWatchdogMin && now - s_wanLostSince > (uint32_t)cfg.sys.wanWatchdogMin * 60000UL) {
        logf("wan: down for %u min, rebooting (watchdog)", cfg.sys.wanWatchdogMin);
        delay(200);
        ESP.restart();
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

String netStatusJson() {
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
  cJSON_AddNumberToObject(sys, "cpu_mhz", ESP.getCpuFreqMHz());
  cJSON_AddStringToObject(sys, "reset_reason", resetReasonStr());
  if (configWarning.length()) cJSON_AddStringToObject(sys, "config_warning", configWarning.c_str());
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
  }

  // WAN
  cJSON *wan = cJSON_AddObjectToObject(root, "wan");
  cJSON_AddStringToObject(wan, "iface", wanName());
  cJSON_AddBoolToObject(wan, "up", netWanUp());
  cJSON_AddStringToObject(wan, "proto", cfg.wan.dhcp ? "dhcp" : "static");
  addIp(wan, "ip", netWanIp());
  {
    struct netif *w = wanNetif();
    addIp(wan, "mask", IPAddress(w ? ip4_addr_get_u32(netif_ip4_netmask(w)) : 0));
    addIp(wan, "gw", IPAddress(w ? ip4_addr_get_u32(netif_ip4_gw(w)) : 0));
  }
  addIp(wan, "dns1", netUpstreamDns(0));
  addIp(wan, "dns2", netUpstreamDns(1));
  cJSON_AddNumberToObject(wan, "down_s", s_wanLostSince ? (millis() - s_wanLostSince) / 1000 : 0);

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
    if (configWanIf(cfg) == WAN_HALOW) cJSON_AddNumberToObject(hl, "link_check_fails", s_gwFails);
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
    }
#endif
  }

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
    if (cfg.usb.mode == USB_LAN) {
      if (!st.paused) {   // the MACs are picked when USB networking starts
        cJSON_AddStringToObject(u, "mac", macStr(st.mac).c_str());
        cJSON_AddStringToObject(u, "host_mac", macStr(st.hostMac).c_str());
      }
      addIp(u, "ip", cfg.usb.lan.ip);
      cJSON_AddBoolToObject(u, "offer_gateway", cfg.usb.offerGateway);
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
  return printAndFree(root);
}

#if HLR_HALOW_MORSE
String netHalowScanJson() {
  cJSON *root = cJSON_CreateObject();
  if (!s_halowStarted) {
    cJSON_AddStringToObject(root, "error", "HaLow is not running");
    return printAndFree(root);
  }
  static const int MAXN = 32;
  HalowScanEntry *res = (HalowScanEntry *)(psramFound() ? ps_malloc(sizeof(HalowScanEntry) * MAXN)
                                                        : malloc(sizeof(HalowScanEntry) * MAXN));
  if (!res) {
    cJSON_AddStringToObject(root, "error", "out of memory");
    return printAndFree(root);
  }
  String err;
  int n = HalowM.scan(res, MAXN, 60000, err);
  cJSON *arr = cJSON_AddArrayToObject(root, "results");
  for (int i = 0; i < n; i++) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ssid", res[i].ssid);
    cJSON_AddStringToObject(o, "bssid", macStr(res[i].bssid).c_str());
    cJSON_AddNumberToObject(o, "rssi", res[i].rssi);
    cJSON_AddNumberToObject(o, "noise", res[i].noise);
    cJSON_AddNumberToObject(o, "channel", res[i].chan);
    cJSON_AddNumberToObject(o, "bw", res[i].opBw);
    cJSON_AddNumberToObject(o, "freq_khz", res[i].freqHz / 1000);
    cJSON_AddStringToObject(o, "security", res[i].sec);
    cJSON_AddItemToArray(arr, o);
  }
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

String netHalowScanJson() {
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
#endif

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
