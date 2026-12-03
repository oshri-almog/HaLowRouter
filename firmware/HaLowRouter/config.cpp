#include "config.h"
#include "logbuf.h"
#include "board.h"

#include <Preferences.h>
#include "dhcpkeep.h"
#include <esp_mac.h>
#include "cJSON.h"
#include "mmwlan.h"
#include "mmregdb.h"
#include <math.h>

RouterConfig cfg;
String configWarning;

static const char *NVS_NS = "router";
static const char *NVS_KEY = "cfg";
// No Wi-Fi country is set, so the 2.4 GHz driver uses its world-safe default, which
// allows AP channels 1-11 only (on 12 or 13 the AP does not start).
static const int WIFI_MAX_CHANNEL = 11;

// ---- helpers -----------------------------------------------------------------

const char *halowModeName(HalowMode m) {
  switch (m) {
    case HALOW_AP: return "ap";
    case HALOW_STA: return "sta";
    case HALOW_MESH_GW: return "mesh_gw";
    case HALOW_MESH_POINT: return "mesh_point";
    default: return "off";
  }
}
const char *wifiModeName(WifiMode m) {
  switch (m) {
    case WIFI_AP_M: return "ap";
    case WIFI_STA_M: return "sta";
    case WIFI_APSTA_M: return "apsta";
    default: return "off";
  }
}
const char *ethModeName(EthMode m) {
  switch (m) {
    case ETH_WAN: return "wan";
    case ETH_LAN: return "lan";
    default: return "off";
  }
}
const char *ethChipName(EthChip c) {
  switch (c) {
    case ETH_CHIP_W5500: return "w5500";
    case ETH_CHIP_W5100: return "w5100";
    default: return "auto";
  }
}

const char *usbModeName(UsbMode m) { return m == USB_LAN ? "lan" : "off"; }

// ---- board / HaLow backend capabilities (validation, defaults and /api/status caps) ----

bool configHalowModeAllowed(HalowMode m) {
#if HLR_HALOW_MORSE
  return m == HALOW_OFF || m == HALOW_STA;   // the Morse backend is a station only
#else
  return m <= HALOW_MESH_POINT;
#endif
}

#ifdef HLR_BOARD_XIAO
// regulatory domains of the module's BCF (bcf_mf16858: 902-928 MHz, US/CA certified, AU compliant)
static const char *const kBoardRegions[] = {"US", "CA", "AU"};
#endif

const char *const *configBoardRegions(int &n) {
#ifdef HLR_BOARD_XIAO
  n = sizeof(kBoardRegions) / sizeof(kBoardRegions[0]);
  return kBoardRegions;
#else
  n = 0;
  return nullptr;   // any region in the regulatory database
#endif
}

bool configBoardHasWifi() {
#ifdef HLR_BOARD_XIAO
  return false;
#else
  return true;
#endif
}

bool configBoardHasEth() { return configBoardHasWifi(); }   // both absent on the XIAO only

static bool regionAllowed(const char *r) {
  int n;
  const char *const *list = configBoardRegions(n);
  if (!list) return true;
  for (int i = 0; i < n; i++)
    if (!strcmp(r, list[i])) return true;
  return false;
}

// Mode strings are matched case-insensitively; anything unknown is an error
// (silently mapping it to "off" could disable the only management interface).
static bool halowModeFrom(const char *s, HalowMode &out) {
  if (!strcasecmp(s, "off")) out = HALOW_OFF;
  else if (!strcasecmp(s, "ap")) out = HALOW_AP;
  else if (!strcasecmp(s, "sta")) out = HALOW_STA;
  else if (!strcasecmp(s, "mesh_gw")) out = HALOW_MESH_GW;
  else if (!strcasecmp(s, "mesh_point")) out = HALOW_MESH_POINT;
  else return false;
  return true;
}
static bool wifiModeFrom(const char *s, WifiMode &out) {
  if (!strcasecmp(s, "off")) out = WIFI_OFF_M;
  else if (!strcasecmp(s, "ap")) out = WIFI_AP_M;
  else if (!strcasecmp(s, "sta")) out = WIFI_STA_M;
  else if (!strcasecmp(s, "apsta")) out = WIFI_APSTA_M;
  else return false;
  return true;
}
static bool ethModeFrom(const char *s, EthMode &out) {
  if (!strcasecmp(s, "off")) out = ETH_OFF;
  else if (!strcasecmp(s, "wan")) out = ETH_WAN;
  else if (!strcasecmp(s, "lan")) out = ETH_LAN;
  else return false;
  return true;
}
static bool usbModeFrom(const char *s, UsbMode &out) {
  if (!strcasecmp(s, "off")) out = USB_OFF;
  else if (!strcasecmp(s, "lan")) out = USB_LAN;
  else return false;
  return true;
}
static bool ethChipFrom(const char *s, EthChip &out) {
  if (!strcasecmp(s, "auto")) out = ETH_CHIP_AUTO;
  else if (!strcasecmp(s, "w5500")) out = ETH_CHIP_W5500;
  else if (!strcasecmp(s, "w5100")) out = ETH_CHIP_W5100;
  else return false;
  return true;
}

WanIf configWanIf(const RouterConfig &c) {
  if (c.eth.mode == ETH_WAN) return WAN_ETH;
  if (c.halow.mode == HALOW_STA || c.halow.mode == HALOW_MESH_POINT) return WAN_HALOW;
  if (c.wifi.mode == WIFI_STA_M || c.wifi.mode == WIFI_APSTA_M) return WAN_WIFI;
  return WAN_NONE;
}

static void lanDefaults(LanCfg &l, uint8_t third) {
  l.ip = IPAddress(192, 168, third, 1);
  l.mask = IPAddress(255, 255, 255, 0);
  l.dhcp = true;
  l.dhcpStart = IPAddress(192, 168, third, 100);
  l.dhcpEnd = IPAddress(192, 168, third, 199);
  l.leaseMin = 120;
  l.nat = true;
}

static void scpy(char *dst, size_t n, const char *src) {
  if (!src) src = "";
  strncpy(dst, src, n - 1);
  dst[n - 1] = 0;
}

void configDefaults(RouterConfig &c) {
  memset(&c, 0, sizeof(c));
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char suffix[8];
  snprintf(suffix, sizeof(suffix), "%02X%02X", mac[4], mac[5]);

  // System
  snprintf(c.sys.hostname, sizeof(c.sys.hostname), "halow-router-%s", suffix);
  for (char *p = c.sys.hostname; *p; p++) *p = tolower(*p);
  scpy(c.sys.adminUser, sizeof(c.sys.adminUser), "admin");
  scpy(c.sys.adminPass, sizeof(c.sys.adminPass), "admin");
  scpy(c.sys.ntpServer, sizeof(c.sys.ntpServer), "pool.ntp.org");
  scpy(c.sys.tz, sizeof(c.sys.tz), "UTC0");
  c.sys.remoteAdmin = false;
  c.sys.dnsProxy = true;
  c.sys.dns1 = IPAddress(0, 0, 0, 0);
  c.sys.dns2 = IPAddress(0, 0, 0, 0);
  c.sys.wanWatchdogMin = 0;
  c.sys.mdns = true;
  c.sys.shareClients = true;

  // WAN (used by whichever interface is in a client role)
  c.wan.dhcp = true;
  c.wan.ip = IPAddress(192, 168, 1, 2);
  c.wan.mask = IPAddress(255, 255, 255, 0);
  c.wan.gw = IPAddress(192, 168, 1, 1);
  c.wan.dns1 = IPAddress(1, 1, 1, 1);
  c.wan.dns2 = IPAddress(8, 8, 8, 8);

  // Ethernet: W5500 hat pinout (see hardware/README.md)
  c.eth.mode = ETH_WAN;
  c.eth.chip = ETH_CHIP_AUTO;
  lanDefaults(c.eth.lan, 110);
  c.eth.pinCs = 42;
  c.eth.pinSck = 41;
  c.eth.pinMosi = 40;
  c.eth.pinMiso = 38;
  c.eth.pinRst = 39;
  c.eth.pinInt = 4;
  c.eth.spiMhz = 20;

  // 2.4 GHz Wi-Fi: rescue/management AP on by default
  c.wifi.mode = WIFI_AP_M;
  snprintf(c.wifi.apSsid, sizeof(c.wifi.apSsid), "HaLowRouter-%s", suffix);
  scpy(c.wifi.apPass, sizeof(c.wifi.apPass), "halowsetup");
  c.wifi.apChannel = 6;
  c.wifi.apHidden = false;
  c.wifi.apMaxClients = 8;
  lanDefaults(c.wifi.lan, 4);
  c.wifi.txPowerQdBm = 0;

  // HaLow: access point by default
  c.halow.mode = HALOW_AP;
  scpy(c.halow.region, sizeof(c.halow.region), "US");
  scpy(c.halow.ssid, sizeof(c.halow.ssid), "HaLowRouter");
  scpy(c.halow.pass, sizeof(c.halow.pass), "halowrouter");
  c.halow.channel = 28;
  c.halow.bwMhz = 8;
  c.halow.maxStas = 8;
  c.halow.beaconTU = 0;
  c.halow.dtim = 0;
  lanDefaults(c.halow.lan, 150);

  // USB networking: off (the USB port stays the stock serial/JTAG console)
  c.usb.mode = USB_OFF;
  c.usb.offerGateway = true;
  lanDefaults(c.usb.lan, 170);

  c.pfCount = 0;

#if HLR_HALOW_MORSE
  // The Morse backend has no HaLow AP: start as a HaLow client (the "remote" role),
  // with Ethernet as a LAN so there is only one WAN.
  c.halow.mode = HALOW_STA;
  c.eth.mode = ETH_LAN;
#endif
#ifdef HLR_BOARD_XIAO
  // XIAO: HaLow client uplink -> USB network LAN. No Ethernet, 2.4 GHz radio off.
  snprintf(c.sys.hostname, sizeof(c.sys.hostname), "halow-xiao-%s", suffix);
  for (char *p = c.sys.hostname; *p; p++) *p = tolower(*p);
  c.eth.mode = ETH_OFF;
  c.eth.pinCs = c.eth.pinSck = c.eth.pinMosi = c.eth.pinMiso = c.eth.pinRst = c.eth.pinInt = -1;
  c.wifi.mode = WIFI_OFF_M;
  c.halow.mode = HALOW_STA;   // client of a HaLowRouter base with its default SSID / password
#if HLR_XIAO_STAGING
  // first flash only: keep USB-Serial/JTAG (console + esptool) until HaLow is proven;
  // the web UI is reachable through the HaLow uplink meanwhile
  c.usb.mode = USB_OFF;
  c.sys.remoteAdmin = true;
#else
  c.usb.mode = USB_LAN;
#endif
  c.usb.offerGateway = true;
#endif
}

// ---- JSON serialization ------------------------------------------------------

static void addIp(cJSON *o, const char *k, const IPAddress &ip) {
  cJSON_AddStringToObject(o, k, ip.toString().c_str());
}

static cJSON *lanToJson(const LanCfg &l) {
  cJSON *o = cJSON_CreateObject();
  addIp(o, "ip", l.ip);
  addIp(o, "mask", l.mask);
  cJSON_AddBoolToObject(o, "dhcp", l.dhcp);
  addIp(o, "dhcp_start", l.dhcpStart);
  addIp(o, "dhcp_end", l.dhcpEnd);
  cJSON_AddNumberToObject(o, "lease_min", l.leaseMin);
  cJSON_AddBoolToObject(o, "nat", l.nat);
  return o;
}

String configToJson(bool includeSecrets) { return configToJson(cfg, includeSecrets); }

String configToJson(const RouterConfig &c, bool includeSecrets) {
  cJSON *root = cJSON_CreateObject();

  cJSON *sys = cJSON_AddObjectToObject(root, "sys");
  cJSON_AddStringToObject(sys, "hostname", c.sys.hostname);
  cJSON_AddStringToObject(sys, "admin_user", c.sys.adminUser);
  cJSON_AddStringToObject(sys, "admin_pass", includeSecrets ? c.sys.adminPass : "");
  cJSON_AddStringToObject(sys, "ntp", c.sys.ntpServer);
  cJSON_AddStringToObject(sys, "tz", c.sys.tz);
  cJSON_AddBoolToObject(sys, "remote_admin", c.sys.remoteAdmin);
  cJSON_AddBoolToObject(sys, "dns_proxy", c.sys.dnsProxy);
  addIp(sys, "dns1", c.sys.dns1);
  addIp(sys, "dns2", c.sys.dns2);
  cJSON_AddNumberToObject(sys, "wan_watchdog_min", c.sys.wanWatchdogMin);
  cJSON_AddBoolToObject(sys, "mdns", c.sys.mdns);
  cJSON_AddBoolToObject(sys, "share_clients", c.sys.shareClients);

  cJSON *wan = cJSON_AddObjectToObject(root, "wan");
  cJSON_AddBoolToObject(wan, "dhcp", c.wan.dhcp);
  addIp(wan, "ip", c.wan.ip);
  addIp(wan, "mask", c.wan.mask);
  addIp(wan, "gw", c.wan.gw);
  addIp(wan, "dns1", c.wan.dns1);
  addIp(wan, "dns2", c.wan.dns2);

  cJSON *eth = cJSON_AddObjectToObject(root, "eth");
  cJSON_AddStringToObject(eth, "mode", ethModeName(c.eth.mode));
  cJSON_AddStringToObject(eth, "chip", ethChipName(c.eth.chip));
  cJSON_AddItemToObject(eth, "lan", lanToJson(c.eth.lan));
  cJSON *pins = cJSON_AddObjectToObject(eth, "pins");
  cJSON_AddNumberToObject(pins, "cs", c.eth.pinCs);
  cJSON_AddNumberToObject(pins, "sck", c.eth.pinSck);
  cJSON_AddNumberToObject(pins, "mosi", c.eth.pinMosi);
  cJSON_AddNumberToObject(pins, "miso", c.eth.pinMiso);
  cJSON_AddNumberToObject(pins, "rst", c.eth.pinRst);
  cJSON_AddNumberToObject(pins, "int", c.eth.pinInt);
  cJSON_AddNumberToObject(eth, "spi_mhz", c.eth.spiMhz);

  cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
  cJSON_AddStringToObject(wifi, "mode", wifiModeName(c.wifi.mode));
  cJSON_AddStringToObject(wifi, "ap_ssid", c.wifi.apSsid);
  cJSON_AddStringToObject(wifi, "ap_pass", c.wifi.apPass);
  cJSON_AddNumberToObject(wifi, "ap_channel", c.wifi.apChannel);
  cJSON_AddBoolToObject(wifi, "ap_hidden", c.wifi.apHidden);
  cJSON_AddNumberToObject(wifi, "ap_max_clients", c.wifi.apMaxClients);
  cJSON_AddItemToObject(wifi, "lan", lanToJson(c.wifi.lan));
  cJSON_AddStringToObject(wifi, "sta_ssid", c.wifi.staSsid);
  cJSON_AddStringToObject(wifi, "sta_pass", c.wifi.staPass);
  cJSON_AddNumberToObject(wifi, "tx_power_qdbm", c.wifi.txPowerQdBm);

  cJSON *hl = cJSON_AddObjectToObject(root, "halow");
  cJSON_AddStringToObject(hl, "mode", halowModeName(c.halow.mode));
  cJSON_AddStringToObject(hl, "region", c.halow.region);
  cJSON_AddStringToObject(hl, "ssid", c.halow.ssid);
  cJSON_AddStringToObject(hl, "pass", c.halow.pass);
  cJSON_AddNumberToObject(hl, "channel", c.halow.channel);
  cJSON_AddNumberToObject(hl, "bw", c.halow.bwMhz);
  cJSON_AddNumberToObject(hl, "max_stas", c.halow.maxStas);
  cJSON_AddNumberToObject(hl, "tx_power_dbm", c.halow.txPowerDbm);
  cJSON_AddNumberToObject(hl, "beacon_tu", c.halow.beaconTU);
  cJSON_AddNumberToObject(hl, "dtim", c.halow.dtim);
  cJSON_AddItemToObject(hl, "lan", lanToJson(c.halow.lan));
  cJSON *peers = cJSON_AddArrayToObject(hl, "mesh_peers");
  for (int i = 0; i < 4; i++) cJSON_AddItemToArray(peers, cJSON_CreateString(c.halow.meshPeers[i]));

  cJSON *usb = cJSON_AddObjectToObject(root, "usb");
  cJSON_AddStringToObject(usb, "mode", usbModeName(c.usb.mode));
  cJSON_AddBoolToObject(usb, "offer_gateway", c.usb.offerGateway);
  cJSON_AddItemToObject(usb, "lan", lanToJson(c.usb.lan));

  cJSON *pf = cJSON_AddArrayToObject(root, "port_forwards");
  for (int i = 0; i < c.pfCount; i++) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "enabled", c.pf[i].enabled);
    cJSON_AddStringToObject(r, "name", c.pf[i].name);
    cJSON_AddStringToObject(r, "proto", c.pf[i].udp ? "udp" : "tcp");
    cJSON_AddNumberToObject(r, "ext_port", c.pf[i].extPort);
    addIp(r, "ip", c.pf[i].dstIp);
    cJSON_AddNumberToObject(r, "port", c.pf[i].dstPort);
    cJSON_AddItemToArray(pf, r);
  }

  char *s = cJSON_PrintUnformatted(root);
  String out(s ? s : "{}");
  if (s) cJSON_free(s);
  cJSON_Delete(root);
  return out;
}

// ---- JSON parsing ------------------------------------------------------------
// Missing keys keep the base value, so partial updates are fine. Every value is
// type- and range-checked here; cross-field rules are in validate().

static const char *jstr(cJSON *o, const char *k) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsString(v) ? v->valuestring : nullptr;
}
static void getStr(cJSON *o, const char *k, char *dst, size_t n) {
  const char *s = jstr(o, k);
  if (s) scpy(dst, n, s);
}
// Integer field with an inclusive range; out-of-range or non-integer is an error
// (a plain cast would wrap e.g. ap_channel 257 to 1 and pass validation).
template <typename T> static bool getNum(cJSON *o, const char *k, T &dst, double lo, double hi, String &err) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (!v) return true;
  if (!cJSON_IsNumber(v) || v->valuedouble != floor(v->valuedouble) || v->valuedouble < lo || v->valuedouble > hi) {
    err = String(k) + " must be a whole number between " + String((long)lo) + " and " + String((long)hi);
    return false;
  }
  dst = (T)v->valuedouble;
  return true;
}
static void getBool(cJSON *o, const char *k, bool &dst) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (cJSON_IsBool(v)) dst = cJSON_IsTrue(v);
}
static bool getIp(cJSON *o, const char *k, IPAddress &dst, String &err) {
  const char *s = jstr(o, k);
  if (!s) return true;
  IPAddress ip;
  if (*s == 0) { dst = IPAddress(0, 0, 0, 0); return true; }
  if (!ip.fromString(s) || ip.type() != IPv4) { err = String("invalid IPv4 address for ") + k + ": " + s; return false; }
  dst = ip;
  return true;
}

static bool lanFromJson(cJSON *o, LanCfg &l, String &err) {
  if (!cJSON_IsObject(o)) return true;
  if (!getIp(o, "ip", l.ip, err) || !getIp(o, "mask", l.mask, err) ||
      !getIp(o, "dhcp_start", l.dhcpStart, err) || !getIp(o, "dhcp_end", l.dhcpEnd, err) ||
      !getNum(o, "lease_min", l.leaseMin, 1, 10080, err))
    return false;
  getBool(o, "dhcp", l.dhcp);
  getBool(o, "nat", l.nat);
  return true;
}

// Strict MAC parser shared by validation and runtime: exactly "XX:XX:XX:XX:XX:XX",
// hex digits only, unicast (group bit clear).
bool configParseMac(const char *s, uint8_t out[6]) {
  if (!s || strlen(s) != 17) return false;
  for (int i = 0; i < 6; i++) {
    const char *p = s + i * 3;
    if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1])) return false;
    if (i < 5 && p[2] != ':') return false;
    char hex[3] = {p[0], p[1], 0};
    out[i] = (uint8_t)strtoul(hex, nullptr, 16);
  }
  return !(out[0] & 1);
}

static bool validMask(IPAddress m) {
  uint32_t v = ((uint32_t)m[0] << 24) | ((uint32_t)m[1] << 16) | ((uint32_t)m[2] << 8) | m[3];
  if (v == 0) return false;
  uint32_t inv = ~v;
  return (inv & (inv + 1)) == 0;  // contiguous ones
}
static uint32_t ipU32(IPAddress a) {
  return ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) | ((uint32_t)a[2] << 8) | a[3];
}

static bool validateLan(const char *name, const LanCfg &l, String &err) {
  if (!validMask(l.mask)) { err = String(name) + ": invalid netmask"; return false; }
  uint32_t ip = ipU32(l.ip), m = ipU32(l.mask), net = ip & m;
  if ((ip & ~m) == 0 || (ip | m) == 0xFFFFFFFF) { err = String(name) + ": router IP is network/broadcast address"; return false; }
  if (l.dhcp) {
    uint32_t s = ipU32(l.dhcpStart), e = ipU32(l.dhcpEnd);
    if ((s & m) != net || (e & m) != net) { err = String(name) + ": DHCP range not inside the subnet"; return false; }
    if (s >= e) { err = String(name) + ": DHCP start must be below the end address"; return false; }
    if (ip >= s && ip <= e) { err = String(name) + ": DHCP range includes the router IP"; return false; }
    if ((s & ~m) == 0 || (e | m) == 0xFFFFFFFF) { err = String(name) + ": DHCP range includes the network/broadcast address"; return false; }
    // ESP-IDF's DHCP server silently replaces pools it cannot serve:
    // at most 100 addresses, all in the router address's /24.
    if (e - s + 1 > 100) { err = String(name) + ": DHCP pool can hold at most 100 addresses"; return false; }
    if ((s >> 8) != (ip >> 8) || (e >> 8) != (ip >> 8)) { err = String(name) + ": DHCP pool must be in the same /24 as the router IP"; return false; }
  }
  return true;
}

static bool overlaps(uint32_t aIp, uint32_t aMask, uint32_t bIp, uint32_t bMask) {
  uint32_t m = aMask & bMask;  // shorter prefix wins
  return (aIp & m) == (bIp & m);
}

// GPIOs the W5500/W5100 must not use on the HT-RC3268: HaLow SPI/control (1,3,8-14),
// BOOT/reset button (0), USB (19,20), flash/PSRAM (26-32), and invalid numbers.
// (XIAO: Ethernet is rejected outright. Its reserved set would be 0 BOOT, 1-5 and 7-9
// MM6108, 19/20 USB, 21 LED, 26-37 flash + octal PSRAM; free are only 6, 43 and 44.)
static bool badEthPin(int p, bool optional) {
  if (optional && p == -1) return false;
  if (p < 0 || p > 48 || !GPIO_IS_VALID_GPIO(p)) return true;
  static const int8_t reserved[] = {0, 1, 3, 8, 9, 10, 11, 12, 13, 14, 19, 20, 26, 27, 28, 29, 30, 31, 32,
                                    33, 34, 35, 36, 37};   // 33-37: octal PSRAM on the RC32
  for (int8_t r : reserved) if (p == r) return true;
  return false;
}

static bool validate(const RouterConfig &c, String &err) {
  if (!configHalowModeAllowed(c.halow.mode)) {
    err = "This firmware's HaLow backend (Morse) supports only Disabled or Client / station";
    return false;
  }
  if (c.halow.mode != HALOW_OFF && !regionAllowed(c.halow.region)) {
    err = "HaLow region must be US, CA or AU on the XIAO (its module is certified for 902-928 MHz only)";
    return false;
  }
  if (!configBoardHasWifi() && c.wifi.mode != WIFI_OFF_M) { err = "The XIAO build keeps the 2.4 GHz Wi-Fi radio off"; return false; }
  if (!configBoardHasEth() && c.eth.mode != ETH_OFF) { err = "Ethernet is not available on the XIAO build"; return false; }
  // At most one WAN
  int wans = 0;
  if (c.eth.mode == ETH_WAN) wans++;
  if (c.halow.mode == HALOW_STA || c.halow.mode == HALOW_MESH_POINT) wans++;
  if (c.wifi.mode == WIFI_STA_M || c.wifi.mode == WIFI_APSTA_M) wans++;
  if (wans > 1) {
    err = "Only one interface can be the WAN (uplink): Ethernet WAN, Wi-Fi client, or HaLow client/mesh point";
    return false;
  }
  if (!c.sys.hostname[0]) { err = "hostname required"; return false; }
  for (const char *h = c.sys.hostname; *h; h++)
    if (!isalnum((unsigned char)*h) && *h != '-') { err = "hostname may only contain letters, digits and '-'"; return false; }
  if (!c.sys.adminUser[0] || strlen(c.sys.adminPass) < 4) { err = "admin user and a password of at least 4 characters are required"; return false; }

  const LanCfg *lans[4] = {};   // = {}: GCC's -Wmaybe-uninitialized false positive on the XIAO build
  const char *names[4];
  int n = 0;
  if (c.eth.mode == ETH_LAN) { lans[n] = &c.eth.lan; names[n++] = "Ethernet LAN"; }
  if (c.wifi.mode == WIFI_AP_M || c.wifi.mode == WIFI_APSTA_M) { lans[n] = &c.wifi.lan; names[n++] = "Wi-Fi AP LAN"; }
  if (c.halow.mode == HALOW_AP || c.halow.mode == HALOW_MESH_GW) { lans[n] = &c.halow.lan; names[n++] = "HaLow LAN"; }
  if (c.usb.mode == USB_LAN) { lans[n] = &c.usb.lan; names[n++] = "USB LAN"; }
  for (int i = 0; i < n; i++) {
    if (!validateLan(names[i], *lans[i], err)) return false;
    for (int j = 0; j < i; j++)
      if (overlaps(ipU32(lans[i]->ip), ipU32(lans[i]->mask), ipU32(lans[j]->ip), ipU32(lans[j]->mask))) {
        err = String(names[i]) + " overlaps " + names[j]; return false;
      }
    if (!c.wan.dhcp && wans && overlaps(ipU32(lans[i]->ip), ipU32(lans[i]->mask), ipU32(c.wan.ip), ipU32(c.wan.mask))) {
      err = String(names[i]) + " overlaps the WAN subnet"; return false;
    }
  }
  // Keep the web UI reachable: a LAN, or a WAN with remote admin on
  if (n == 0 && !(wans && c.sys.remoteAdmin)) {
    err = "No LAN interface (Ethernet LAN, Wi-Fi AP, HaLow AP/mesh gateway or USB LAN) and remote admin is off: the web UI would be unreachable";
    return false;
  }
  if (wans && !c.wan.dhcp) {
    uint32_t ip = ipU32(c.wan.ip), m = ipU32(c.wan.mask), gw = ipU32(c.wan.gw);
    if (!validMask(c.wan.mask)) { err = "WAN: invalid netmask"; return false; }
    if (!ip || (ip & ~m) == 0 || (ip | m) == 0xFFFFFFFF) { err = "WAN: a valid static IP is required"; return false; }
    if (!gw || gw == ip || (gw & m) != (ip & m)) { err = "WAN: gateway must be another host in the WAN subnet"; return false; }
  }

  if (c.wifi.mode != WIFI_OFF_M) {
    if ((c.wifi.mode == WIFI_AP_M || c.wifi.mode == WIFI_APSTA_M)) {
      if (!c.wifi.apSsid[0]) { err = "Wi-Fi AP SSID required"; return false; }
      size_t pl = strlen(c.wifi.apPass);
      if (pl && (pl < 8 || pl > 63)) { err = "Wi-Fi AP password must be 8-63 characters (or empty for open)"; return false; }
      if (c.wifi.apChannel < 1 || c.wifi.apChannel > WIFI_MAX_CHANNEL) {
        err = "Wi-Fi AP channel must be 1-" + String(WIFI_MAX_CHANNEL); return false;
      }
      if (c.wifi.apMaxClients < 1 || c.wifi.apMaxClients > 10) { err = "Wi-Fi AP max clients must be 1-10"; return false; }
    }
    if ((c.wifi.mode == WIFI_STA_M || c.wifi.mode == WIFI_APSTA_M) && !c.wifi.staSsid[0]) {
      err = "Wi-Fi client SSID required"; return false;
    }
  }
  if (c.halow.mode != HALOW_OFF) {
    if (!c.halow.ssid[0]) { err = "HaLow SSID / mesh ID required"; return false; }
    size_t pl = strlen(c.halow.pass);
    if (pl && pl < 8) { err = "HaLow password must be at least 8 characters (or empty for open)"; return false; }
    if (c.halow.bwMhz && c.halow.bwMhz != 1 && c.halow.bwMhz != 2 && c.halow.bwMhz != 4 && c.halow.bwMhz != 8) {
      err = "HaLow bandwidth must be 1, 2, 4 or 8 MHz"; return false;
    }
    if (c.halow.maxStas < 1 || c.halow.maxStas > 8) { err = "HaLow max stations must be 1-8"; return false; }
    // DTIM > 1 made the Morse AP lose most traffic forwarded to stations in testing
    if (c.halow.dtim > 1) { err = "HaLow DTIM period above 1 is not supported (causes heavy packet loss)"; return false; }
    const struct mmwlan_s1g_channel_list *cl = mmwlan_lookup_regulatory_domain(get_regulatory_db(), c.halow.region);
    if (!cl || strlen(c.halow.region) != 2) { err = String("HaLow region '") + c.halow.region + "' is not in the regulatory database"; return false; }
    if (c.halow.mode != HALOW_STA) {   // the channel is chosen by the AP side
      bool found = false;
      for (unsigned i = 0; i < cl->num_channels && !found; i++)
        found = cl->channels[i].s1g_chan_num == c.halow.channel && (!c.halow.bwMhz || cl->channels[i].bw_mhz == c.halow.bwMhz);
      if (!found) {
        err = "HaLow channel " + String(c.halow.channel) + " / " + String(c.halow.bwMhz) + " MHz does not exist in region " + c.halow.region;
        return false;
      }
    }
    for (int i = 0; i < 4; i++) {
      uint8_t mac[6];
      const char *m = c.halow.meshPeers[i];
      if (m[0] && !configParseMac(m, mac)) {
        err = String("mesh peer ") + (i + 1) + ": MAC must look like AA:BB:CC:DD:EE:FF (unicast)"; return false;
      }
    }
  }
  if (c.eth.mode != ETH_OFF) {
    if (c.eth.spiMhz < 1 || c.eth.spiMhz > 40) { err = "Ethernet SPI clock must be 1-40 MHz (the W5100 is capped at 13 MHz)"; return false; }
    int8_t pins[6] = {c.eth.pinCs, c.eth.pinSck, c.eth.pinMosi, c.eth.pinMiso, c.eth.pinRst, c.eth.pinInt};
    const char *pn[6] = {"CS", "SCK", "MOSI", "MISO", "RST", "INT"};
    for (int i = 0; i < 6; i++) {
      if (badEthPin(pins[i], i >= 4)) {
        err = String("Ethernet ") + pn[i] + " pin " + pins[i] + " is reserved (HaLow 1,3,8-14, BOOT 0, USB 19/20, flash/PSRAM 26-37) or invalid";
        return false;
      }
      for (int j = 0; j < i; j++)
        if (pins[i] >= 0 && pins[i] == pins[j]) { err = String("Ethernet ") + pn[i] + " and " + pn[j] + " use the same GPIO"; return false; }
    }
  }
  for (int i = 0; i < c.pfCount; i++) {
    const PortForward &p = c.pf[i];
    if (!p.extPort || !p.dstPort) { err = "port forward: ports must be 1-65535"; return false; }
    if (!p.enabled) continue;
    if ((!p.udp && p.extPort == 80) || (p.udp && (p.extPort == 53 || p.extPort == 67 || p.extPort == 5353)) ||
        (p.udp && p.extPort == 5356 && c.sys.shareClients)) {
      err = "port forward: external port " + String(p.extPort) + "/" + (p.udp ? "udp" : "tcp") +
            " is used by the router itself (web UI, DNS, DHCP, mDNS or client-list sharing)";
      return false;
    }
    uint32_t d = ipU32(p.dstIp);
    bool bad = !d || d == 0xFFFFFFFF || (d >> 24) == 127 || (d >> 28) == 0xE;
    bool inLan = false;
    for (int k = 0; k < n; k++) {
      uint32_t lip = ipU32(lans[k]->ip), lm = ipU32(lans[k]->mask);
      bool sameNet = (d & lm) == (lip & lm);
      if (d == lip || (sameNet && ((d & ~lm) == 0 || (d | lm) == 0xFFFFFFFF))) bad = true;
      if ((d & lm) == (lip & lm)) inLan = true;
    }
    if (!c.wan.dhcp && d == ipU32(c.wan.ip)) bad = true;
    if (bad) { err = "port forward: destination " + p.dstIp.toString() + " is not a valid host (it is the router itself, a network/broadcast or reserved address)"; return false; }
    if (!inLan) { err = "port forward: destination " + p.dstIp.toString() + " is not inside any LAN subnet"; return false; }
    for (int j = 0; j < i; j++)
      if (c.pf[j].enabled && c.pf[i].udp == c.pf[j].udp && c.pf[i].extPort == c.pf[j].extPort) {
        err = "port forward: duplicate external port " + String(c.pf[i].extPort); return false;
      }
  }
  return true;
}

bool configParse(const char *json, const RouterConfig &base, RouterConfig &out, String &err) {
  cJSON *root = cJSON_Parse(json);
  if (!root) { err = "malformed JSON"; return false; }
  if (!cJSON_IsObject(root)) { cJSON_Delete(root); err = "config must be a JSON object"; return false; }
  RouterConfig *c = new RouterConfig(base);
  bool ok = true;
  cJSON *o;
  const char *s;

  if ((o = cJSON_GetObjectItem(root, "sys"))) {
    char oldPass[64];
    scpy(oldPass, sizeof(oldPass), c->sys.adminPass);
    getStr(o, "hostname", c->sys.hostname, sizeof(c->sys.hostname));
    getStr(o, "admin_user", c->sys.adminUser, sizeof(c->sys.adminUser));
    getStr(o, "admin_pass", c->sys.adminPass, sizeof(c->sys.adminPass));
    if (!c->sys.adminPass[0]) scpy(c->sys.adminPass, sizeof(c->sys.adminPass), oldPass);  // empty = unchanged
    getStr(o, "ntp", c->sys.ntpServer, sizeof(c->sys.ntpServer));
    getStr(o, "tz", c->sys.tz, sizeof(c->sys.tz));
    getBool(o, "remote_admin", c->sys.remoteAdmin);
    getBool(o, "dns_proxy", c->sys.dnsProxy);
    getBool(o, "mdns", c->sys.mdns);
    getBool(o, "share_clients", c->sys.shareClients);
    ok = getIp(o, "dns1", c->sys.dns1, err) && getIp(o, "dns2", c->sys.dns2, err) &&
         getNum(o, "wan_watchdog_min", c->sys.wanWatchdogMin, 0, 1440, err);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "wan"))) {
    getBool(o, "dhcp", c->wan.dhcp);
    ok = getIp(o, "ip", c->wan.ip, err) && getIp(o, "mask", c->wan.mask, err) && getIp(o, "gw", c->wan.gw, err) &&
         getIp(o, "dns1", c->wan.dns1, err) && getIp(o, "dns2", c->wan.dns2, err);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "eth"))) {
    if ((s = jstr(o, "mode")) && !ethModeFrom(s, c->eth.mode)) { err = String("eth.mode: unknown value '") + s + "'"; ok = false; }
    if (ok && cJSON_GetObjectItem(o, "chip") && !jstr(o, "chip")) { err = "eth.chip must be a string"; ok = false; }
    if (ok && (s = jstr(o, "chip")) && !ethChipFrom(s, c->eth.chip)) { err = String("eth.chip: unknown value '") + s + "' (auto, w5500 or w5100)"; ok = false; }
    ok = ok && lanFromJson(cJSON_GetObjectItem(o, "lan"), c->eth.lan, err);
    cJSON *p = cJSON_GetObjectItem(o, "pins");
    if (ok && cJSON_IsObject(p)) {
      ok = getNum(p, "cs", c->eth.pinCs, -1, 48, err) && getNum(p, "sck", c->eth.pinSck, -1, 48, err) &&
           getNum(p, "mosi", c->eth.pinMosi, -1, 48, err) && getNum(p, "miso", c->eth.pinMiso, -1, 48, err) &&
           getNum(p, "rst", c->eth.pinRst, -1, 48, err) && getNum(p, "int", c->eth.pinInt, -1, 48, err);
    }
    ok = ok && getNum(o, "spi_mhz", c->eth.spiMhz, 1, 40, err);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "wifi"))) {
    if ((s = jstr(o, "mode")) && !wifiModeFrom(s, c->wifi.mode)) { err = String("wifi.mode: unknown value '") + s + "'"; ok = false; }
    getStr(o, "ap_ssid", c->wifi.apSsid, sizeof(c->wifi.apSsid));
    getStr(o, "ap_pass", c->wifi.apPass, sizeof(c->wifi.apPass));
    getBool(o, "ap_hidden", c->wifi.apHidden);
    getStr(o, "sta_ssid", c->wifi.staSsid, sizeof(c->wifi.staSsid));
    getStr(o, "sta_pass", c->wifi.staPass, sizeof(c->wifi.staPass));
    ok = ok && getNum(o, "ap_channel", c->wifi.apChannel, 1, WIFI_MAX_CHANNEL, err) &&
         getNum(o, "ap_max_clients", c->wifi.apMaxClients, 1, 10, err) &&
         getNum(o, "tx_power_qdbm", c->wifi.txPowerQdBm, 0, 84, err) &&
         lanFromJson(cJSON_GetObjectItem(o, "lan"), c->wifi.lan, err);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "halow"))) {
    if ((s = jstr(o, "mode")) && !halowModeFrom(s, c->halow.mode)) { err = String("halow.mode: unknown value '") + s + "'"; ok = false; }
    getStr(o, "region", c->halow.region, sizeof(c->halow.region));
    for (char *r = c->halow.region; *r; r++) *r = toupper(*r);
    getStr(o, "ssid", c->halow.ssid, sizeof(c->halow.ssid));
    getStr(o, "pass", c->halow.pass, sizeof(c->halow.pass));
    ok = ok && getNum(o, "channel", c->halow.channel, 0, 255, err) && getNum(o, "bw", c->halow.bwMhz, 0, 8, err) &&
         getNum(o, "max_stas", c->halow.maxStas, 1, 8, err) && getNum(o, "tx_power_dbm", c->halow.txPowerDbm, 0, 36, err) &&
         getNum(o, "beacon_tu", c->halow.beaconTU, 0, 10000, err) &&
         getNum(o, "dtim", c->halow.dtim, 0, 1, err) && lanFromJson(cJSON_GetObjectItem(o, "lan"), c->halow.lan, err);
    cJSON *peers = cJSON_GetObjectItem(o, "mesh_peers");
    if (ok && cJSON_IsArray(peers)) {
      for (int i = 0; i < 4; i++) {
        cJSON *v = cJSON_GetArrayItem(peers, i);
        scpy(c->halow.meshPeers[i], sizeof(c->halow.meshPeers[i]), cJSON_IsString(v) ? v->valuestring : "");
      }
    }
  }
  if (ok && (o = cJSON_GetObjectItem(root, "usb"))) {
    if (!cJSON_IsObject(o)) { err = "usb must be an object"; ok = false; }
    if (ok && cJSON_GetObjectItem(o, "mode") && !jstr(o, "mode")) { err = "usb.mode must be a string"; ok = false; }
    if (ok && (s = jstr(o, "mode")) && !usbModeFrom(s, c->usb.mode)) { err = String("usb.mode: unknown value '") + s + "' (off or lan)"; ok = false; }
    if (ok) getBool(o, "offer_gateway", c->usb.offerGateway);
    ok = ok && lanFromJson(cJSON_GetObjectItem(o, "lan"), c->usb.lan, err);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "port_forwards")) && cJSON_IsArray(o)) {
    int n = cJSON_GetArraySize(o);
    if (n > MAX_PORT_FORWARDS) { err = "too many port forwards (max " + String(MAX_PORT_FORWARDS) + ")"; ok = false; }
    c->pfCount = 0;
    for (int i = 0; ok && i < n; i++) {
      cJSON *r = cJSON_GetArrayItem(o, i);
      PortForward &p = c->pf[c->pfCount];
      memset(&p, 0, sizeof(p));
      p.enabled = true;
      getBool(r, "enabled", p.enabled);
      getStr(r, "name", p.name, sizeof(p.name));
      const char *proto = jstr(r, "proto");
      if (proto && strcasecmp(proto, "tcp") && strcasecmp(proto, "udp")) { err = "port forward: proto must be tcp or udp"; ok = false; break; }
      p.udp = proto && !strcasecmp(proto, "udp");
      ok = getNum(r, "ext_port", p.extPort, 0, 65535, err) && getNum(r, "port", p.dstPort, 0, 65535, err) &&
           getIp(r, "ip", p.dstIp, err);
      c->pfCount++;
    }
  }
  cJSON_Delete(root);

  if (ok) ok = validate(*c, err);
  if (ok) out = *c;
  delete c;
  return ok;
}

bool configFromJson(const char *json, String &err) { return configParse(json, cfg, cfg, err); }

// An enabled UDP forward of the client-list port (5356). Saved configs from before
// v1.2.0 have no sys.share_clients, so sharing defaults to on and such a rule no
// longer validates.
static bool hasSharePortForward(cJSON *root) {
  cJSON *pf = cJSON_GetObjectItem(root, "port_forwards"), *r;
  if (!cJSON_IsArray(pf)) return false;
  cJSON_ArrayForEach(r, pf) {
    cJSON *en = cJSON_GetObjectItemCaseSensitive(r, "enabled"), *ext = cJSON_GetObjectItemCaseSensitive(r, "ext_port");
    const char *proto = jstr(r, "proto");
    if (!cJSON_IsFalse(en) && proto && !strcasecmp(proto, "udp") && cJSON_IsNumber(ext) && ext->valuedouble == 5356)
      return true;
  }
  return false;
}

// Boot-time repair of a saved config that no longer validates. Each step keeps
// as much as possible and re-validates:
//   0) targeted fixes, only where they apply: turn client-list sharing off if UDP 5356
//      is port-forwarded; move a Wi-Fi AP channel of 12 or 13 to 11,
//   1) drop the port-forward rules,
//   2) turn off Ethernet (pins / LAN settings),
//   3) reset each LAN segment's addressing to its default,
//   4) factory defaults, but keep the HaLow radio settings, the Wi-Fi AP name/password
//      and the admin credentials, so the unit stays reachable and on the same HaLow network.
static bool configRepair(const char *json, const RouterConfig &def, String &err) {
  cJSON *root = cJSON_Parse(json);
  if (!root) { err = "malformed JSON"; return false; }
  bool ok = false;
  String fixed;   // what step 0 changed; steps 1-3 build on it (step 4 starts over)
  for (int step = 0; step <= 4 && !ok; step++) {
    if (step == 0) {
      if (hasSharePortForward(root)) {
        cJSON *sy = cJSON_GetObjectItem(root, "sys");
        if (!cJSON_IsObject(sy)) {
          cJSON_DeleteItemFromObject(root, "sys");
          sy = cJSON_AddObjectToObject(root, "sys");
        }
        cJSON_DeleteItemFromObjectCaseSensitive(sy, "share_clients");
        cJSON_AddBoolToObject(sy, "share_clients", false);
        fixed = "client-list sharing turned off (UDP 5356 is port-forwarded)";
      }
      // channels 12-13 were accepted before, but the AP never started on them
      cJSON *w = cJSON_GetObjectItem(root, "wifi");
      cJSON *ch = cJSON_IsObject(w) ? cJSON_GetObjectItemCaseSensitive(w, "ap_channel") : nullptr;
      if (cJSON_IsNumber(ch) && ch->valuedouble > WIFI_MAX_CHANNEL && ch->valuedouble <= 13) {
        if (fixed.length()) fixed += ", ";
        fixed += "Wi-Fi AP channel " + String((int)ch->valuedouble) + " changed to " + String(WIFI_MAX_CHANNEL);
        cJSON_ReplaceItemInObjectCaseSensitive(w, "ap_channel", cJSON_CreateNumber(WIFI_MAX_CHANNEL));
      }
      if (!fixed.length()) continue;
    }
    if (step == 1) cJSON_DeleteItemFromObject(root, "port_forwards");
    if (step == 2) {
      cJSON *e = cJSON_GetObjectItem(root, "eth");
      if (e) { cJSON_DeleteItemFromObject(e, "pins"); cJSON_DeleteItemFromObject(e, "lan");
               cJSON_ReplaceItemInObject(e, "mode", cJSON_CreateString("off")); }
    }
    if (step == 3) {
      for (const char *k : {"eth", "wifi", "halow", "usb"}) {
        cJSON *o = cJSON_GetObjectItem(root, k);
        if (o) cJSON_DeleteItemFromObject(o, "lan");
      }
      cJSON_DeleteItemFromObject(root, "wan");
    }
    if (step == 4) {
      cJSON *keep = cJSON_CreateObject();
      cJSON *h = cJSON_GetObjectItem(root, "halow"), *w = cJSON_GetObjectItem(root, "wifi"), *sy = cJSON_GetObjectItem(root, "sys");
      if (h) {
        cJSON *hk = cJSON_AddObjectToObject(keep, "halow");
        for (const char *k : {"mode", "region", "ssid", "pass", "channel", "bw"}) {
          cJSON *v = cJSON_GetObjectItem(h, k);
          if (v) cJSON_AddItemToObject(hk, k, cJSON_Duplicate(v, 1));
        }
      }
      if (w) {
        cJSON *wk = cJSON_AddObjectToObject(keep, "wifi");
        cJSON_AddStringToObject(wk, "mode", "ap");
        for (const char *k : {"ap_ssid", "ap_pass"}) {
          cJSON *v = cJSON_GetObjectItem(w, k);
          if (v) cJSON_AddItemToObject(wk, k, cJSON_Duplicate(v, 1));
        }
      }
      if (sy) {
        cJSON *sk = cJSON_AddObjectToObject(keep, "sys");
        for (const char *k : {"hostname", "admin_user", "admin_pass"}) {
          cJSON *v = cJSON_GetObjectItem(sy, k);
          if (v) cJSON_AddItemToObject(sk, k, cJSON_Duplicate(v, 1));
        }
      }
      // a HaLow client/mesh point is the WAN: make sure no other interface competes
      cJSON *ek = cJSON_AddObjectToObject(keep, "eth");
      const char *hm = h && cJSON_IsString(cJSON_GetObjectItem(h, "mode")) ? cJSON_GetObjectItem(h, "mode")->valuestring : "";
#if HLR_HALOW_MORSE
      // the Morse backend is a station only: an AP / mesh role becomes a client of the same network
      if (strcmp(hm, "off")) {
        cJSON *hk = cJSON_GetObjectItem(keep, "halow");
        if (!hk) hk = cJSON_AddObjectToObject(keep, "halow");
        cJSON_DeleteItemFromObject(hk, "mode");
        cJSON_AddStringToObject(hk, "mode", "sta");
        hm = "sta";
      }
#endif
      cJSON_AddStringToObject(ek, "mode", (!strcmp(hm, "sta") || !strcmp(hm, "mesh_point")) ? "off" : "wan");
#ifdef HLR_BOARD_XIAO
      {
        cJSON *hk = cJSON_GetObjectItem(keep, "halow");
        cJSON *rg = hk ? cJSON_GetObjectItem(hk, "region") : nullptr;
        if (rg && (!cJSON_IsString(rg) || !regionAllowed(rg->valuestring))) cJSON_DeleteItemFromObject(hk, "region");
        cJSON_DeleteItemFromObject(keep, "wifi");
        cJSON_AddObjectToObject(keep, "wifi");
        cJSON_AddStringToObject(cJSON_GetObjectItem(keep, "wifi"), "mode", "off");
        cJSON *uk = cJSON_AddObjectToObject(keep, "usb");
#if HLR_XIAO_STAGING
        cJSON_AddStringToObject(uk, "mode", "off");
#else
        cJSON_AddStringToObject(uk, "mode", "lan");
#endif
      }
#endif
      cJSON_Delete(root);
      root = keep;
    }
    char *txt = cJSON_PrintUnformatted(root);
    String e2;
    ok = txt && configParse(txt, def, cfg, e2);
    if (txt) cJSON_free(txt);
    if (ok) {
      static const char *const what[] = {"", "port forwards removed", "Ethernet turned off",
                                         "LAN/WAN addressing reset to defaults",
                                         "reset to defaults, HaLow/Wi-Fi AP/admin settings kept"};
      String done = step == 0 ? fixed : String(what[step]);
      if (step >= 1 && step <= 3 && fixed.length()) done += ", " + fixed;
      configWarning += "; repaired: " + done;
      logf("config: repair step %d ok (%s)", step, done.c_str());
    } else {
      err = e2;
    }
  }
  cJSON_Delete(root);
  return ok;
}

// ---- NVS ---------------------------------------------------------------------

bool configLoad() {
  configDefaults(cfg);
  Preferences p;
  if (!p.begin(NVS_NS, true)) {
    logf("config: no saved config, using defaults");
    return false;
  }
  // Stored as a blob: NVS strings are limited to 4000 bytes.
  size_t len = p.getBytesLength(NVS_KEY);
  String s;
  if (len > 0 && len < 16384) {
    char *buf = (char *)malloc(len + 1);
    if (buf) {
      p.getBytes(NVS_KEY, buf, len);
      buf[len] = 0;
      s = buf;
      free(buf);
    }
  }
  p.end();
  if (s.isEmpty()) {
    logf("config: no saved config, using defaults");
    return false;
  }
  String err;
  RouterConfig *def = new RouterConfig();
  configDefaults(*def);
  bool ok = configParse(s.c_str(), *def, cfg, err);
  if (!ok) {
    // A config saved by an older firmware can fail newer validation rules. Never
    // fall back to bare factory defaults (that could cut a remote unit off its
    // HaLow link after an OTA update): repair it step by step instead.
    configWarning = "Saved settings failed validation (" + err + ")";
    logf("config: %s, repairing", configWarning.c_str());
    ok = configRepair(s.c_str(), *def, err);
  }
  delete def;
  if (!ok) {
    logf("config: could not repair (%s), using defaults", err.c_str());
    configWarning += "; could not be repaired, factory defaults are in use";
    configDefaults(cfg);
    return false;
  }
  logf("config: loaded (%u bytes)%s", (unsigned)s.length(), configWarning.length() ? " after repair" : "");
  return true;
}

static bool saveConfig(const RouterConfig &c) {
  String s = configToJson(c, true);
  if (s.length() < 20) { logf("config: serialization failed, not saved"); return false; }
  Preferences p;
  if (!p.begin(NVS_NS, false)) return false;
  bool ok = p.putBytes(NVS_KEY, s.c_str(), s.length()) == s.length();
  p.end();
  logf("config: saved (%s)", ok ? "ok" : "FAILED");
  return ok;
}

bool configSave() { return saveConfig(cfg); }

// Validate `json` on top of the running config and write the result to flash.
// The running config is NOT modified: the new settings take effect at the next
// boot (callers reboot right away), so tasks reading cfg never see a half-copied
// struct and a "save without reboot" cannot leave the device in a mixed state.
bool configSaveJson(const char *json, String &err) {
  RouterConfig *n = new RouterConfig();
  bool ok = configParse(json, cfg, *n, err);
  if (ok && !saveConfig(*n)) { err = "saving to flash failed"; ok = false; }
  delete n;
  return ok;
}

void configErase() {
  dhcpKeepForget();   // its table lives in the same namespace: keep it from being written back
  Preferences p;
  if (p.begin(NVS_NS, false)) {
    p.clear();
    p.end();
  }
}
