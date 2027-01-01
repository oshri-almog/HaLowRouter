#include "config.h"
#include "logbuf.h"
#include "board.h"

#include <Preferences.h>
#include <nvs.h>
#include "dhcpkeep.h"
#include "mgmt.h"
#include "cfgsafe.h"
#include "netmgr.h"
#include <esp_mac.h>
#include "cJSON.h"
#include "lora.h"
#include "gps.h"
#include "battery.h"
#include "display.h"
#include "mmwlan.h"
#include "mmregdb.h"
#include <math.h>

RouterConfig cfg;
String configWarning;
static char s_rev[17] = "";      // rev of the saved config (NVS blob)
static char s_runRev[17] = "";   // rev of the config the unit runs (the boot blob, or the last live save)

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

const char *usbModeName(UsbMode m) { return m == USB_LAN ? "lan" : m == USB_WAN ? "wan" : "off"; }
const char *loraModeName(LoraMode m) { return m == LORA_LINK ? "link" : m == LORA_MESHCORE ? "meshcore" : "ping"; }

// ---- board / HaLow backend capabilities (validation, defaults and /api/status caps) ----

bool configHalowModeAllowed(HalowMode m) {
#if HLR_HALOW_MORSE
  return m == HALOW_OFF || m == HALOW_STA;   // the Morse backend is a station only
#else
  return m <= HALOW_MESH_POINT;
#endif
}

// USB as an uplink needs the multi-uplink engine and its per-uplink DNS (uplinks.cpp,
// uplink_wrap.cpp), which the Morse backend does not run: there HaLow is the one uplink, and
// on the XIAO "wan" would leave no LAN at all (no Wi-Fi, no Ethernet, no HaLow AP).
bool configUsbModeAllowed(UsbMode m) {
#if HLR_HALOW_MORSE
  return m == USB_OFF || m == USB_LAN;
#else
  return m <= USB_WAN;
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
  else if (!strcasecmp(s, "wan")) out = USB_WAN;
  else return false;
  return true;
}
static bool loraModeFrom(const char *s, LoraMode &out) {
  if (!strcasecmp(s, "ping")) out = LORA_PING;
  else if (!strcasecmp(s, "link")) out = LORA_LINK;
  else if (!strcasecmp(s, "meshcore")) out = LORA_MESHCORE;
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

// ---- uplinks -------------------------------------------------------------------

const char *wanIfName(WanIf w) {
  switch (w) {
    case WAN_ETH: return "eth";
    case WAN_WIFI: return "wifi";
    case WAN_HALOW: return "halow";
    case WAN_USB: return "usb";
    default: return "none";
  }
}
bool wanIfFrom(const char *s, WanIf &out) {
  if (!s) return false;
  if (!strcasecmp(s, "eth")) out = WAN_ETH;
  else if (!strcasecmp(s, "wifi")) out = WAN_WIFI;
  else if (!strcasecmp(s, "halow")) out = WAN_HALOW;
  else if (!strcasecmp(s, "usb")) out = WAN_USB;
  else return false;
  return true;
}
const char *wanIfLabel(WanIf w) {
  switch (w) {
    case WAN_ETH: return "Ethernet";
    case WAN_WIFI: return "Wi-Fi client";
    case WAN_HALOW: return "HaLow client";
    case WAN_USB: return "USB host (phone)";
    default: return "none";
  }
}

bool configIsUplink(const RouterConfig &c, WanIf w) {
  switch (w) {
    case WAN_ETH: return c.eth.mode == ETH_WAN;
    case WAN_WIFI: return c.wifi.mode == WIFI_STA_M || c.wifi.mode == WIFI_APSTA_M;
    case WAN_HALOW: return c.halow.mode == HALOW_STA || c.halow.mode == HALOW_MESH_POINT;
    case WAN_USB: return c.usb.mode == USB_WAN;
    default: return false;
  }
}

int configUplinks(const RouterConfig &c, WanIf *out) {
  int n = 0;
  for (int i = 0; i < WAN_IF_COUNT; i++)
    if (configIsUplink(c, c.ul.order[i])) {
      if (out) out[n] = c.ul.order[i];
      n++;
    }
  return n;
}

// The Morse backend's netif cannot be told apart from another uplink by the routing
// engine, so those images keep the one-WAN rule.
int configMaxUplinks() {
#if HLR_HALOW_MORSE
  return 1;
#else
  return WAN_IF_COUNT;
#endif
}

bool configInetProbeOn(const RouterConfig &c) {
  if (c.ul.inetProbe == INET_PROBE_ON) return true;
  if (c.ul.inetProbe == INET_PROBE_OFF) return false;
  return configUplinks(c) >= 2 || configMeshGwNumbered(c);   // a numbered mesh gateway announces its internet
}

int configMeshGwMax() {
#if HLR_HALOW_MORSE
  return 0;
#else
  return 4;
#endif
}

bool configMeshGwNumbered(const RouterConfig &c) {
  return configMeshGwMax() && c.halow.mode == HALOW_MESH_GW && c.halow.meshGwId >= 1;
}

bool configMeshPointFollows(const RouterConfig &c) {
  return configMeshGwMax() && c.halow.mode == HALOW_MESH_POINT && c.halow.meshSelect != MESH_SEL_OFF;
}

bool configMeshUses5357(const RouterConfig &c) { return configMeshGwNumbered(c) || configMeshPointFollows(c); }

void configMeshSlice(uint8_t k, uint8_t &lo, uint8_t &hi) {
  lo = 100 + 25 * (k - 1);
  hi = lo + 24;
}

WanIf configWanIf(const RouterConfig &c) {
  for (int i = 0; i < WAN_IF_COUNT; i++)
    if (configIsUplink(c, c.ul.order[i])) return c.ul.order[i];
  return WAN_NONE;
}

void ulFromWan(UlAddr &a, const WanCfg &w) {
  a.dhcp = w.dhcp;
  a.ip = (uint32_t)w.ip;
  a.mask = (uint32_t)w.mask;
  a.gw = (uint32_t)w.gw;
  a.dns1 = (uint32_t)w.dns1;
  a.dns2 = (uint32_t)w.dns2;
}
void ulToWan(WanCfg &w, const UlAddr &a) {
  w.dhcp = a.dhcp;
  w.ip = IPAddress(a.ip);
  w.mask = IPAddress(a.mask);
  w.gw = IPAddress(a.gw);
  w.dns1 = IPAddress(a.dns1);
  w.dns2 = IPAddress(a.dns2);
}
WanCfg configUplinkWan(const RouterConfig &c, WanIf w) {
  WanCfg v;
  ulToWan(v, c.ul.ifs[wanIdx(w)]);
  return v;
}

static bool ulSame(const UlAddr &a, const UlAddr &b) {
  return a.dhcp == b.dhcp && a.ip == b.ip && a.mask == b.mask && a.gw == b.gw && a.dns1 == b.dns1 && a.dns2 == b.dns2;
}

// The factory WAN block: the legacy keys' default and the block every uplink starts from (a DHCP
// client, with a static template filled in for the UI)
static void wanTemplate(WanCfg &w) {
  w.dhcp = true;
  w.ip = IPAddress(192, 168, 1, 2);
  w.mask = IPAddress(255, 255, 255, 0);
  w.gw = IPAddress(192, 168, 1, 1);
  w.dns1 = IPAddress(1, 1, 1, 1);
  w.dns2 = IPAddress(8, 8, 8, 8);
}

// Downgrade safety: firmware up to 1.5.0 knows three uplinks and refuses a config naming "usb" in
// wan.order or wan.ifs (its boot repair would then reset port forwards, Ethernet and every LAN
// and WAN address). A unit that never used the USB uplink therefore saves none of it: USB not
// in "wan" mode, still last in wan.order and its block still the factory one. Parsing appends a
// missing name and keeps the default block, so nothing is lost by leaving them out.
static bool usbUplinkUnused(const RouterConfig &c) {
  WanCfg t;
  wanTemplate(t);
  UlAddr a;
  ulFromWan(a, t);
  return c.usb.mode != USB_WAN && c.ul.order[WAN_IF_COUNT - 1] == WAN_USB && ulSame(c.ul.ifs[wanIdx(WAN_USB)], a);
}

// The legacy wan block of [b] is the USB uplink's: USB is the primary, or it was the last one before the unit
// had no uplink (the block stays then).
static bool wanBlockIsUsb(const RouterConfig &b) {
  WanIf p = configWanIf(b);
  if (p != WAN_NONE) return p == WAN_USB;
  UlAddr a;
  ulFromWan(a, b.wan);
  return !b.wan.dhcp && ulSame(a, b.ul.ifs[wanIdx(WAN_USB)]);
}

// ---- several BASEs (a HaLow client pinned to one of the BASEs it lists) ----------

static bool macIsZero(const uint8_t m[6]) { return !(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]); }
static void macToStr(char out[18], const uint8_t m[6]) {
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

int configHalowBases(const RouterConfig &c) {
  int n = 0;
  for (int i = 0; i < HLR_BASES; i++) n += !macIsZero(c.halow.bases[i]);
  return n;
}

// Any AP with these could capture a remote that does not keep to its listed BASEs.
bool configHalowDefaultCreds(const RouterConfig &c) {
  return !strcmp(c.halow.ssid, HALOW_DEFAULT_SSID) || !strcmp(c.halow.pass, HALOW_DEFAULT_PASS);
}

// A move takes at most fail_s, the pin wait (50 s) and 60 s of association slack. The WAN
// watchdog (WAN down for N minutes) must not restart a remote in the middle of one.
int configBaseWdMinMinutes(const RouterConfig &c) {
  int m = (c.halow.failS + 110 + 59) / 60;
  return m < 5 ? 5 : m;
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

// The USB LAN's default subnet, 192.168.N.0/24, differs per unit so that USB hosts of different
// units (and a host plugged into two at once) do not all see 192.168.170.0/24:
// N = 170 + (FNV-1a 32 of the 6 factory MAC bytes) % 80, i.e. 170..249, clear of the other
// default LANs (Ethernet 110, Wi-Fi AP 4, HaLow 150). 178 becomes 179 (no default anywhere):
// 192.168.178.0/24 is the factory LAN of AVM Fritz!Box routers, so an uplink lease may well be on
// it. Mirrored in docs/demo/hlr-config.js (usbDefaultThird) and tools/mock_server.py
// (usb_default_third); expected values, also asserted by tools/check_validate_parity.js:
//   2A:84:85:9D:DD:C4 -> 222, 2A:84:85:6A:5E:10 -> 200, 02:00:00:00:00:01 -> 198, AA:BB:CC:DD:EE:FF -> 228,
//   02:00:00:00:00:3D -> 179 (hashes to 178)
uint8_t configUsbThirdForMac(const uint8_t mac[6]) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < 6; i++) {
    h ^= mac[i];
    h *= 16777619u;
  }
  uint8_t n = (uint8_t)(170 + h % 80);
  return n == 178 ? 179 : n;   // keep clear of the Fritz!Box LAN 192.168.178.0/24
}

uint8_t configUsbDefaultThird() {
  static uint8_t n = 0;   // the factory MAC never changes
  if (!n) {
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    n = configUsbThirdForMac(mac);
  }
  return n;
}

IPAddress configUsbDefaultIp() { return IPAddress(192, 168, configUsbDefaultThird(), 1); }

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

  // System: the default name says the hardware (rc32-ddc4, xiao-3f10, xiao-elecrow-0720)
#if defined(HLR_BOARD_XIAO) && defined(HLR_XIAO_ELECROW)
  static const char *const kNamePrefix = "xiao-elecrow";
#elif defined(HLR_BOARD_XIAO)
  static const char *const kNamePrefix = "xiao";
#else
  static const char *const kNamePrefix = "rc32";
#endif
  snprintf(c.sys.hostname, sizeof(c.sys.hostname), "%s-%s", kNamePrefix, suffix);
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
  c.sys.autoUpdate = false;
  c.sys.updateHour = 4;
  c.sys.mgmtParentPair = true;   // the parent may pair a unit it reaches over HaLow (30 min after boot, docs/MGMT.md)
  c.sys.raFromN = 0;             // remote admin (when on) from everywhere

  // WAN: the legacy mirror of the primary uplink, and the template of every uplink below
  wanTemplate(c.wan);

  // Uplinks: each starts from the same template; Ethernet first, then HaLow, then Wi-Fi, then
  // USB (last: older firmware has no "usb" uplink, see usbUplinkUnused)
  for (int i = 0; i < WAN_IF_COUNT; i++) ulFromWan(c.ul.ifs[i], c.wan);
  c.ul.order[0] = WAN_ETH;
  c.ul.order[1] = WAN_HALOW;
  c.ul.order[2] = WAN_WIFI;
  c.ul.order[3] = WAN_USB;
  c.ul.inetProbe = INET_PROBE_AUTO;
  c.ul.probe[0] = (uint32_t)IPAddress(1, 1, 1, 1);
  c.ul.probe[1] = (uint32_t)IPAddress(8, 8, 8, 8);
  c.ul.probeS = 5;
  c.ul.failN = 3;
  c.ul.okN = 3;
  c.ul.failbackS = 60;
  c.ul.wifiCold = false;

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
  c.eth.speed = 0;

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
  scpy(c.halow.ssid, sizeof(c.halow.ssid), HALOW_DEFAULT_SSID);
  scpy(c.halow.pass, sizeof(c.halow.pass), HALOW_DEFAULT_PASS);
  c.halow.channel = 28;
  c.halow.bwMhz = 8;
  c.halow.maxStas = 8;
  c.halow.beaconTU = 0;
  c.halow.dtim = 0;
  c.halow.apIsolate = false;   // stations reach each other, as on a normal Wi-Fi AP
  lanDefaults(c.halow.lan, 150);
  // no BASEs listed (bases / baseNames all zero): the BASE selector stays off
  c.halow.basesOnly = false;
  c.halow.failback = false;
  c.halow.failS = 40;
  // several gateways on one mesh: the only gateway (1.2 behaviour); a mesh point follows them when
  // several announce themselves
  c.halow.meshGwId = 0;
  c.halow.meshPrio = 5;
  c.halow.meshSelect = MESH_SEL_AUTO;
  c.halow.meshFailbackS = 60;

  // USB networking: off (the USB port stays the stock serial/JTAG console). Its LAN: this unit's
  // own subnet (configUsbDefaultThird). A stored config keeps its usb.lan; a config without
  // usb.lan and the repair steps that drop it (they parse on top of these defaults) get this one.
  c.usb.mode = USB_OFF;
  c.usb.offerGateway = true;
  lanDefaults(c.usb.lan, configUsbDefaultThird());
  c.usb.wanAdmin = true;   // "wan" mode: the USB host may open the web UI (a phone app manages the unit)

  // LoRa (Core2021-HF-M on the SPI3 bus beside the W5500 hat): off. Pins: see docs/SETUP.md
  c.lora.enabled = false;
  c.lora.mode = LORA_PING;
  c.lora.freqKhz = 0;
  c.lora.txDbm = 14;
  c.lora.sf = 9;
  c.lora.bwKhz = 125;
  c.lora.cr = 5;
  c.lora.syncWord = 0x12;
  c.lora.spiMhz = 8;
  c.lora.irqDio = 11;
  c.lora.pinNss = 5;
  c.lora.pinRst = 6;
  c.lora.pinBusy = 16;
  c.lora.pinIrq = 17;
  c.lora.pinSck = 41;
  c.lora.pinMosi = 40;
  c.lora.pinMiso = 38;
  c.lora.pinRxen = -1;
  c.lora.linkModem = LINK_MODEM_AUTO;
  c.lora.flrcKbps = 260;
  c.lora.linkKey[0] = 0;
  c.lora.beaconS = 10;
  c.lora.linkCmds = true;
  c.lora.mcFreqKhz = 0;
  c.lora.mcBwHz = 0;
  c.lora.mcSf = 0;
  c.lora.mcCr = 0;
  c.lora.mcBridge = true;
  c.lora.mcAdvertH = 12;
  c.lora.mcName[0] = 0;

  // GPS: the Heltec GPS hat on the header (bit rate measured)
  c.gps.enabled = true;
  c.gps.pinRx = 44;
  c.gps.pinTx = -1;
  c.gps.pinEn = 45;
  c.gps.enHigh = true;
  c.gps.baud = 0;
  c.gps.setClock = true;

  // battery: the RC32's own VBAT divider (GPIO 7, 390k/100k, switched on by GPIO 15 high)
  c.battery.pin = 7;
  c.battery.dividerX100 = 490;
  c.battery.ctrlPin = 15;
  c.battery.ctrlHigh = true;

  // display: the Heltec RS-T108 TFT pins (Heltec RadioCore_Library, boards/heltec_rc32.h); off by
  // default, since the W5500 hat and the LoRa module use the same header pins
  c.display.enabled = false;
  c.display.flip = false;
  c.display.brightness = 80;
  c.display.sleepS = 0;
  c.display.pageS = 8;
  c.display.refreshS = 5;
  c.display.spiMhz = 8;
  c.display.pinSck = 17;
  c.display.pinMosi = 38;
  c.display.pinCs = 39;
  c.display.pinDc = 16;
  c.display.pinRst = 4;
  c.display.pinEn = 6;
  c.display.pinBl = 5;
  displayDefaultPages(c.display);

  c.pfCount = 0;

#if HLR_HALOW_MORSE
  // The Morse backend has no HaLow AP: start as a HaLow client (the "remote" role),
  // with Ethernet as a LAN so there is only one WAN.
  c.halow.mode = HALOW_STA;
  c.eth.mode = ETH_LAN;
#endif
#ifdef HLR_BOARD_XIAO
  // XIAO: HaLow client uplink -> USB network LAN. No Ethernet, 2.4 GHz radio off.
  c.eth.mode = ETH_OFF;
  c.eth.pinCs = c.eth.pinSck = c.eth.pinMosi = c.eth.pinMiso = c.eth.pinRst = c.eth.pinInt = -1;
  c.wifi.mode = WIFI_OFF_M;
  // Seeed Wio-SX1262 for XIAO on the B2B connector; its SPI is the HaLow module's bus (D8/D9/D10)
  c.lora.pinNss = 41;
  c.lora.pinRst = 42;
  c.lora.pinBusy = 40;
  c.lora.pinIrq = 39;   // DIO1
  c.lora.pinSck = 7;
  c.lora.pinMosi = 9;
  c.lora.pinMiso = 8;
  c.lora.pinRxen = 38;
  c.lora.spiMhz = 8;
  c.gps.enabled = false;   // Seeed's L76K GNSS module for XIAO: RX 44 (D7), always powered
  c.gps.pinEn = -1;
  c.battery.pin = -1;      // no battery divider
  c.battery.ctrlPin = -1;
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
  cJSON_AddBoolToObject(o, "isolate", l.isolate);
  return o;
}

static void wanToJson(cJSON *o, const WanCfg &w) {
  cJSON_AddBoolToObject(o, "dhcp", w.dhcp);
  addIp(o, "ip", w.ip);
  addIp(o, "mask", w.mask);
  addIp(o, "gw", w.gw);
  addIp(o, "dns1", w.dns1);
  addIp(o, "dns2", w.dns2);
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
  cJSON_AddBoolToObject(sys, "auto_update", c.sys.autoUpdate);
  cJSON_AddNumberToObject(sys, "update_hour", c.sys.updateHour);
  cJSON_AddBoolToObject(sys, "mgmt_parent_pair", c.sys.mgmtParentPair);
  cJSON *raf = cJSON_AddArrayToObject(sys, "remote_admin_from");
  for (int i = 0; i < c.sys.raFromN; i++) {
    char b[24];
    uint32_t n = c.sys.raFromNet[i];
    snprintf(b, sizeof(b), "%u.%u.%u.%u/%u", (unsigned)(n & 255), (unsigned)(n >> 8 & 255), (unsigned)(n >> 16 & 255),
             (unsigned)(n >> 24), (unsigned)c.sys.raFromBits[i]);
    cJSON_AddItemToArray(raf, cJSON_CreateString(b));
  }

  // The legacy keys keep addressing the primary uplink, for older tools and firmware.
  cJSON *wan = cJSON_AddObjectToObject(root, "wan");
  WanIf prim = configWanIf(c);
  wanToJson(wan, prim != WAN_NONE ? configUplinkWan(c, prim) : c.wan);
  bool noUsb = usbUplinkUnused(c);   // left out, so that older firmware still reads the config
  cJSON *order = cJSON_AddArrayToObject(wan, "order");
  for (int i = 0; i < WAN_IF_COUNT; i++)
    if (!(noUsb && c.ul.order[i] == WAN_USB)) cJSON_AddItemToArray(order, cJSON_CreateString(wanIfName(c.ul.order[i])));
  cJSON *ifs = cJSON_AddObjectToObject(wan, "ifs");
  for (WanIf w : {WAN_ETH, WAN_WIFI, WAN_HALOW, WAN_USB})
    if (!(noUsb && w == WAN_USB)) wanToJson(cJSON_AddObjectToObject(ifs, wanIfName(w)), configUplinkWan(c, w));
  static const char *const probeNames[] = {"auto", "on", "off"};
  cJSON_AddStringToObject(wan, "inet_probe", probeNames[c.ul.inetProbe]);
  cJSON *probe = cJSON_AddArrayToObject(wan, "probe");
  for (uint32_t p : c.ul.probe) cJSON_AddItemToArray(probe, cJSON_CreateString(IPAddress(p).toString().c_str()));
  cJSON_AddNumberToObject(wan, "probe_s", c.ul.probeS);
  cJSON_AddNumberToObject(wan, "fail_n", c.ul.failN);
  cJSON_AddNumberToObject(wan, "ok_n", c.ul.okN);
  cJSON_AddNumberToObject(wan, "failback_s", c.ul.failbackS);
  cJSON_AddStringToObject(wan, "wifi_standby", c.ul.wifiCold ? "cold" : "hot");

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
  cJSON_AddStringToObject(eth, "speed", c.eth.speed == 10 ? "10" : c.eth.speed == 100 ? "100" : "auto");

  cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
  cJSON_AddStringToObject(wifi, "mode", wifiModeName(c.wifi.mode));
  cJSON_AddStringToObject(wifi, "ap_ssid", c.wifi.apSsid);
  // secrets: "" plus <key>_set unless includeSecrets; the open-network flags are always there
  cJSON_AddStringToObject(wifi, "ap_pass", includeSecrets ? c.wifi.apPass : "");
  if (!includeSecrets) cJSON_AddBoolToObject(wifi, "ap_pass_set", c.wifi.apPass[0] != 0);
  cJSON_AddBoolToObject(wifi, "ap_open", !c.wifi.apPass[0]);
  cJSON_AddNumberToObject(wifi, "ap_channel", c.wifi.apChannel);
  cJSON_AddBoolToObject(wifi, "ap_hidden", c.wifi.apHidden);
  cJSON_AddNumberToObject(wifi, "ap_max_clients", c.wifi.apMaxClients);
  cJSON_AddItemToObject(wifi, "lan", lanToJson(c.wifi.lan));
  cJSON_AddStringToObject(wifi, "sta_ssid", c.wifi.staSsid);
  cJSON_AddStringToObject(wifi, "sta_pass", includeSecrets ? c.wifi.staPass : "");
  if (!includeSecrets) cJSON_AddBoolToObject(wifi, "sta_pass_set", c.wifi.staPass[0] != 0);
  cJSON_AddBoolToObject(wifi, "sta_open", !c.wifi.staPass[0]);
  cJSON_AddNumberToObject(wifi, "tx_power_qdbm", c.wifi.txPowerQdBm);
  cJSON *blk = cJSON_AddArrayToObject(wifi, "blocked");
  for (int i = 0; i < c.wifi.blockedN; i++) {
    char m[18];
    macToStr(m, c.wifi.blocked[i]);
    cJSON_AddItemToArray(blk, cJSON_CreateString(m));
  }

  cJSON *hl = cJSON_AddObjectToObject(root, "halow");
  cJSON_AddStringToObject(hl, "mode", halowModeName(c.halow.mode));
  cJSON_AddStringToObject(hl, "region", c.halow.region);
  cJSON_AddStringToObject(hl, "ssid", c.halow.ssid);
  cJSON_AddStringToObject(hl, "pass", includeSecrets ? c.halow.pass : "");
  if (!includeSecrets) cJSON_AddBoolToObject(hl, "pass_set", c.halow.pass[0] != 0);
  cJSON_AddBoolToObject(hl, "open", !c.halow.pass[0]);
  cJSON_AddNumberToObject(hl, "channel", c.halow.channel);
  cJSON_AddNumberToObject(hl, "bw", c.halow.bwMhz);
  cJSON_AddNumberToObject(hl, "max_stas", c.halow.maxStas);
  cJSON_AddNumberToObject(hl, "tx_power_dbm", c.halow.txPowerDbm);
  cJSON_AddNumberToObject(hl, "beacon_tu", c.halow.beaconTU);
  cJSON_AddNumberToObject(hl, "dtim", c.halow.dtim);
  cJSON_AddBoolToObject(hl, "ap_isolate", c.halow.apIsolate);
  cJSON_AddItemToObject(hl, "lan", lanToJson(c.halow.lan));
  cJSON *peers = cJSON_AddArrayToObject(hl, "mesh_peers");
  for (int i = 0; i < 4; i++) cJSON_AddItemToArray(peers, cJSON_CreateString(c.halow.meshPeers[i]));
  cJSON *bases = cJSON_AddArrayToObject(hl, "bases");
  for (int i = 0; i < HLR_BASES; i++) {
    char m[18] = "";
    if (!macIsZero(c.halow.bases[i])) macToStr(m, c.halow.bases[i]);
    cJSON_AddItemToArray(bases, cJSON_CreateString(m));
  }
  cJSON *names = cJSON_AddArrayToObject(hl, "base_names");
  for (int i = 0; i < HLR_BASES; i++) cJSON_AddItemToArray(names, cJSON_CreateString(c.halow.baseNames[i]));
  cJSON_AddBoolToObject(hl, "bases_only", c.halow.basesOnly);
  cJSON_AddBoolToObject(hl, "failback", c.halow.failback);
  cJSON_AddNumberToObject(hl, "fail_s", c.halow.failS);
  cJSON_AddNumberToObject(hl, "mesh_gw_id", c.halow.meshGwId);
  cJSON_AddNumberToObject(hl, "mesh_prio", c.halow.meshPrio);
  {
    char ms[5] = "auto";
    if (c.halow.meshSelect == MESH_SEL_OFF) strcpy(ms, "off");
    else if (c.halow.meshSelect) snprintf(ms, sizeof(ms), "%u", (unsigned)c.halow.meshSelect);
    cJSON_AddStringToObject(hl, "mesh_select", ms);
  }
  cJSON_AddNumberToObject(hl, "mesh_failback_s", c.halow.meshFailbackS);

  cJSON *usb = cJSON_AddObjectToObject(root, "usb");
  cJSON_AddStringToObject(usb, "mode", usbModeName(c.usb.mode));
  cJSON_AddBoolToObject(usb, "offer_gateway", c.usb.offerGateway);
  cJSON_AddItemToObject(usb, "lan", lanToJson(c.usb.lan));
  cJSON_AddBoolToObject(usb, "wan_admin", c.usb.wanAdmin);   // older firmware ignores the key

  cJSON *lo = cJSON_AddObjectToObject(root, "lora");
  cJSON_AddBoolToObject(lo, "enabled", c.lora.enabled);
  cJSON_AddStringToObject(lo, "mode", loraModeName(c.lora.mode));
  cJSON_AddNumberToObject(lo, "freq_khz", c.lora.freqKhz);
  cJSON_AddNumberToObject(lo, "tx_dbm", c.lora.txDbm);
  cJSON_AddNumberToObject(lo, "sf", c.lora.sf);
  cJSON_AddNumberToObject(lo, "bw_khz", c.lora.bwKhz);
  cJSON_AddNumberToObject(lo, "cr", c.lora.cr);
  cJSON_AddNumberToObject(lo, "sync_word", c.lora.syncWord);
  cJSON_AddNumberToObject(lo, "spi_mhz", c.lora.spiMhz);
  cJSON_AddNumberToObject(lo, "irq_dio", c.lora.irqDio);
  cJSON *lp = cJSON_AddObjectToObject(lo, "pins");
  cJSON_AddNumberToObject(lp, "nss", c.lora.pinNss);
  cJSON_AddNumberToObject(lp, "rst", c.lora.pinRst);
  cJSON_AddNumberToObject(lp, "busy", c.lora.pinBusy);
  cJSON_AddNumberToObject(lp, "irq", c.lora.pinIrq);
  cJSON_AddNumberToObject(lp, "sck", c.lora.pinSck);
  cJSON_AddNumberToObject(lp, "mosi", c.lora.pinMosi);
  cJSON_AddNumberToObject(lp, "miso", c.lora.pinMiso);
  cJSON_AddNumberToObject(lp, "rxen", c.lora.pinRxen);
  cJSON *ll = cJSON_AddObjectToObject(lo, "link");
  cJSON_AddStringToObject(ll, "modem", c.lora.linkModem == LINK_MODEM_FLRC ? "flrc" : c.lora.linkModem == LINK_MODEM_LORA ? "lora" : "auto");
  cJSON_AddNumberToObject(ll, "flrc_kbps", c.lora.flrcKbps);
  cJSON_AddStringToObject(ll, "key", includeSecrets ? c.lora.linkKey : "");
  if (!includeSecrets) cJSON_AddBoolToObject(ll, "key_set", c.lora.linkKey[0] != 0);
  cJSON_AddNumberToObject(ll, "beacon_s", c.lora.beaconS);
  cJSON_AddBoolToObject(ll, "remote_cmds", c.lora.linkCmds);
  cJSON *lm = cJSON_AddObjectToObject(lo, "meshcore");
  cJSON_AddNumberToObject(lm, "freq_khz", c.lora.mcFreqKhz);
  cJSON_AddNumberToObject(lm, "bw_khz", c.lora.mcBwHz / 1000.0);
  cJSON_AddNumberToObject(lm, "sf", c.lora.mcSf);
  cJSON_AddNumberToObject(lm, "cr", c.lora.mcCr);
  cJSON_AddBoolToObject(lm, "bridge", c.lora.mcBridge);
  cJSON_AddNumberToObject(lm, "advert_h", c.lora.mcAdvertH);
  cJSON_AddStringToObject(lm, "name", c.lora.mcName);
  cJSON *gp = cJSON_AddObjectToObject(root, "gps");
  cJSON_AddBoolToObject(gp, "enabled", c.gps.enabled);
  cJSON *gpp = cJSON_AddObjectToObject(gp, "pins");
  cJSON_AddNumberToObject(gpp, "rx", c.gps.pinRx);
  cJSON_AddNumberToObject(gpp, "tx", c.gps.pinTx);
  cJSON_AddNumberToObject(gpp, "en", c.gps.pinEn);
  cJSON_AddBoolToObject(gp, "en_high", c.gps.enHigh);
  cJSON_AddNumberToObject(gp, "baud", c.gps.baud);
  cJSON_AddBoolToObject(gp, "set_clock", c.gps.setClock);
  cJSON *bt = cJSON_AddObjectToObject(root, "battery");
  cJSON_AddNumberToObject(bt, "pin", c.battery.pin);
  cJSON_AddNumberToObject(bt, "divider", c.battery.dividerX100 / 100.0);
  cJSON_AddNumberToObject(bt, "ctrl_pin", c.battery.ctrlPin);
  cJSON_AddBoolToObject(bt, "ctrl_high", c.battery.ctrlHigh);
  cJSON *dp = cJSON_AddObjectToObject(root, "display");
  cJSON_AddBoolToObject(dp, "enabled", c.display.enabled);
  cJSON_AddBoolToObject(dp, "flip", c.display.flip);
  cJSON_AddNumberToObject(dp, "brightness", c.display.brightness);
  cJSON_AddNumberToObject(dp, "sleep_s", c.display.sleepS);
  cJSON_AddNumberToObject(dp, "page_s", c.display.pageS);
  cJSON_AddNumberToObject(dp, "refresh_s", c.display.refreshS);
  cJSON_AddNumberToObject(dp, "spi_mhz", c.display.spiMhz);
  cJSON *dpp = cJSON_AddObjectToObject(dp, "pins");
  cJSON_AddNumberToObject(dpp, "sck", c.display.pinSck);
  cJSON_AddNumberToObject(dpp, "mosi", c.display.pinMosi);
  cJSON_AddNumberToObject(dpp, "cs", c.display.pinCs);
  cJSON_AddNumberToObject(dpp, "dc", c.display.pinDc);
  cJSON_AddNumberToObject(dpp, "rst", c.display.pinRst);
  cJSON_AddNumberToObject(dpp, "en", c.display.pinEn);
  cJSON_AddNumberToObject(dpp, "bl", c.display.pinBl);
  cJSON *pgs = cJSON_AddArrayToObject(dp, "pages");
  for (int i = 0; i < c.display.pageCount; i++) {
    const DisplayPage &pg = c.display.pages[i];
    cJSON *po = cJSON_CreateObject();
    cJSON_AddStringToObject(po, "title", pg.title);
    cJSON_AddNumberToObject(po, "size", pg.size);
    cJSON_AddBoolToObject(po, "labels", pg.labels);
    cJSON *it = cJSON_AddArrayToObject(po, "items");
    for (int j = 0; j < pg.n; j++) cJSON_AddItemToArray(it, cJSON_CreateString(displayItemName(pg.items[j])));
    cJSON_AddItemToArray(pgs, po);
  }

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

// network-order mask of a prefix length (the ESP32 is little-endian)
static uint32_t prefixMask(uint8_t bits) { return bits ? __builtin_bswap32(0xFFFFFFFFu << (32 - bits)) : 0; }

// sys.remote_admin_from: a list of at most MAX_REMOTE_FROM "a.b.c.d/n" (n 0-32) or "a.b.c.d" (/32);
// the host bits are dropped. The list given replaces the saved one.
static bool getRemoteFrom(cJSON *o, SysCfg &s, String &err) {
  cJSON *a = cJSON_GetObjectItemCaseSensitive(o, "remote_admin_from");
  if (!a) return true;
  if (!cJSON_IsArray(a)) { err = "sys.remote_admin_from must be a list of CIDRs (\"a.b.c.d/n\")"; return false; }
  if (cJSON_GetArraySize(a) > MAX_REMOTE_FROM) { err = "sys.remote_admin_from: at most " + String(MAX_REMOTE_FROM) + " entries"; return false; }
  uint8_t n = 0;
  cJSON *e;
  cJSON_ArrayForEach(e, a) {
    const char *v = cJSON_IsString(e) ? e->valuestring : nullptr;
    char ip[16];
    const char *slash = v ? strchr(v, '/') : nullptr;
    size_t len = v ? (slash ? (size_t)(slash - v) : strlen(v)) : 0;
    long bits = 32;
    char *end = nullptr;
    if (slash) bits = strtol(slash + 1, &end, 10);
    IPAddress addr;
    bool ok = v && len && len < sizeof(ip) && (!slash || (slash[1] >= '0' && slash[1] <= '9' && end && !*end && bits >= 0 && bits <= 32));
    if (ok) {
      memcpy(ip, v, len);
      ip[len] = 0;
      ok = addr.fromString(ip) && addr.type() == IPv4;
    }
    if (!ok) {
      err = v ? String("sys.remote_admin_from: \"") + v + "\" is not a CIDR (a.b.c.d/n)"
              : String("sys.remote_admin_from: entries are strings (\"a.b.c.d/n\")");
      return false;
    }
    s.raFromBits[n] = (uint8_t)bits;
    s.raFromNet[n] = (uint32_t)addr & prefixMask((uint8_t)bits);
    n++;
  }
  s.raFromN = n;
  return true;
}

bool configRemoteAdminFrom(const RouterConfig &c, uint32_t peer) {
  if (!c.sys.raFromN) return true;
  for (int i = 0; i < c.sys.raFromN; i++)
    if ((peer & prefixMask(c.sys.raFromBits[i])) == c.sys.raFromNet[i]) return true;
  return false;
}

static bool lanFromJson(cJSON *o, LanCfg &l, String &err) {
  if (!cJSON_IsObject(o)) return true;
  if (!getIp(o, "ip", l.ip, err) || !getIp(o, "mask", l.mask, err) ||
      !getIp(o, "dhcp_start", l.dhcpStart, err) || !getIp(o, "dhcp_end", l.dhcpEnd, err) ||
      !getNum(o, "lease_min", l.leaseMin, 1, 10080, err))
    return false;
  getBool(o, "dhcp", l.dhcp);
  getBool(o, "nat", l.nat);
  getBool(o, "isolate", l.isolate);
  return true;
}

// halow.bases / halow.base_names: an array of at most HLR_BASES strings
static bool baseList(cJSON *a) {
  if (!cJSON_IsArray(a) || cJSON_GetArraySize(a) > HLR_BASES) return false;
  cJSON *v;
  cJSON_ArrayForEach(v, a) if (!cJSON_IsString(v)) return false;
  return true;
}

// A BASE label (logs, status, the UI): control characters dropped, then cut to 15 bytes
// without splitting a UTF-8 character.
static void baseNameCpy(char dst[16], const char *s) {
  char b[16];
  size_t n = 0;
  for (; *s && n < sizeof(b); s++)
    if ((unsigned char)*s >= 0x20 && *s != 0x7F) b[n++] = *s;
  if (n == sizeof(b)) {   // over 15 bytes: cut at 15, moved back so that no character is split
    n = 15;
    while (n && ((unsigned char)b[n] & 0xC0) == 0x80) n--;
  }
  memcpy(dst, b, n);
  dst[n] = 0;
}

// halow.mesh_select: "auto", "off" or "1"-"4" (any case), or the number 1-4
static bool meshSelectFrom(cJSON *v, uint8_t &out) {
  if (cJSON_IsNumber(v)) {
    double d = v->valuedouble;
    if (d != floor(d) || d < 1 || d > 4) return false;
    out = (uint8_t)d;
    return true;
  }
  if (!cJSON_IsString(v)) return false;
  const char *s = v->valuestring;
  if (!strcasecmp(s, "auto")) out = MESH_SEL_AUTO;
  else if (!strcasecmp(s, "off")) out = MESH_SEL_OFF;
  else if (s[0] >= '1' && s[0] <= '4' && !s[1]) out = (uint8_t)(s[0] - '0');
  else return false;
  return true;
}

// A JSON value as an error message quotes it: a string's text, a number as %g, else the JSON text
// cut to 20 characters
static String jsonValText(cJSON *v) {
  if (cJSON_IsString(v)) return String(v->valuestring);
  char b[32];
  if (cJSON_IsNumber(v)) {
    snprintf(b, sizeof(b), "%g", v->valuedouble);
    return String(b);
  }
  char *p = cJSON_PrintUnformatted(v);
  scpy(b, 21, p ? p : "");
  if (p) cJSON_free(p);
  return String(b);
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

// wifi.blocked: a list of at most MAX_WIFI_BLOCKED MAC addresses; the list given replaces the saved one
static bool getBlocked(cJSON *o, WifiCfg &w, String &err) {
  cJSON *a = cJSON_GetObjectItemCaseSensitive(o, "blocked");
  if (!a) return true;
  if (!cJSON_IsArray(a)) { err = "wifi.blocked must be a list of MAC addresses"; return false; }
  if (cJSON_GetArraySize(a) > MAX_WIFI_BLOCKED) { err = "wifi.blocked: at most " + String(MAX_WIFI_BLOCKED) + " devices"; return false; }
  memset(w.blocked, 0, sizeof(w.blocked));
  w.blockedN = 0;
  cJSON *e;
  cJSON_ArrayForEach(e, a) {
    uint8_t m[6];
    if (!configParseMac(cJSON_IsString(e) ? e->valuestring : nullptr, m) || macIsZero(m)) {
      err = "wifi.blocked: " + jsonValText(e) + " is not a device's MAC address (AA:BB:CC:DD:EE:FF)";
      return false;
    }
    bool dup = false;
    for (int i = 0; i < w.blockedN; i++) dup |= !memcmp(w.blocked[i], m, 6);
    if (!dup) memcpy(w.blocked[w.blockedN++], m, 6);
  }
  return true;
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
static uint32_t ulU32(uint32_t lwip) { return ipU32(IPAddress(lwip)); }   // UlAddr field -> host order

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

// A numbered mesh gateway's HaLow LAN: a /24 where it is .k, its DHCP server on with the pool inside
// its share .lo-.hi, and NAT on. False with the reason in err.
static bool meshGwLanOk(const RouterConfig &c, String &err) {
  uint8_t k = c.halow.meshGwId, lo, hi;
  configMeshSlice(k, lo, hi);
  const LanCfg &l = c.halow.lan;
  String pre = "Mesh gateway " + String(k) + ": ";
  uint32_t ip = ipU32(l.ip), s = ipU32(l.dhcpStart), e = ipU32(l.dhcpEnd);
  if (ipU32(l.mask) != 0xFFFFFF00) { err = pre + "the HaLow LAN must be a /24 (netmask 255.255.255.0)"; return false; }
  if ((ip & 0xFF) != k) { err = pre + "the router IP must end in ." + String(k); return false; }
  if (!l.dhcp) { err = pre + "the HaLow DHCP server must be on"; return false; }
  if ((s & 0xFF) < lo || (e & 0xFF) > hi) {
    err = pre + "the DHCP pool must lie inside ." + String(lo) + "-." + String(hi) + ", this gateway's share of the mesh subnet";
    return false;
  }
  if (!l.nat) { err = pre + "NAT must be on (mesh points reach the internet through this gateway)"; return false; }
  return true;
}

static bool validate(const RouterConfig &c, String &err) {
  if (!configHalowModeAllowed(c.halow.mode)) {
    err = "This firmware's HaLow backend (Morse) supports only Disabled or Client / station";
    return false;
  }
  if (!configUsbModeAllowed(c.usb.mode)) { err = "USB uplink needs the Heltec HaLow backend"; return false; }
  if (c.halow.mode != HALOW_OFF && !regionAllowed(c.halow.region)) {
    err = "HaLow region must be US, CA or AU on the XIAO (its module is certified for 902-928 MHz only)";
    return false;
  }
  if (!configBoardHasWifi() && c.wifi.mode != WIFI_OFF_M) { err = "The XIAO build keeps the 2.4 GHz Wi-Fi radio off"; return false; }
  if (!configBoardHasEth() && c.eth.mode != ETH_OFF) { err = "Ethernet is not available on the XIAO build"; return false; }
  WanIf ul[WAN_IF_COUNT];
  int wans = configUplinks(c, ul);
  if (wans > configMaxUplinks()) {
    err = configMaxUplinks() == 1
              ? String("Only one interface can be the WAN (uplink): Ethernet WAN, Wi-Fi client, or HaLow client/mesh point")
              : "At most " + String(configMaxUplinks()) + " uplinks";
    return false;
  }
  if (wans > 1 && !c.sys.dnsProxy) {
    err = "Several uplinks need the DNS proxy (sys.dns_proxy): LAN devices must ask the router, because the upstream DNS changes with the active uplink";
    return false;
  }
  // "WAN: ..." as before with one uplink; with several, each message names its uplink
  auto wanPrefix = [&](WanIf w) { return wans == 1 ? String("WAN: ") : String("WAN (") + wanIfLabel(w) + "): "; };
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
    for (int u = 0; u < wans; u++) {
      const UlAddr &a = c.ul.ifs[wanIdx(ul[u])];
      if (!a.dhcp && overlaps(ipU32(lans[i]->ip), ipU32(lans[i]->mask), ulU32(a.ip), ulU32(a.mask))) {
        err = String(names[i]) + (wans == 1 ? String(" overlaps the WAN subnet") : String(" overlaps the ") + wanIfLabel(ul[u]) + " uplink subnet");
        return false;
      }
    }
  }
  // Keep the web UI reachable: a LAN, or a WAN with remote admin on, or the USB uplink with admin
  // from the USB host (usb.wan_admin: the phone that is this unit's router manages it)
  // An isolated LAN does not count: its devices do not reach the router's page.
  bool open = false;
  for (int i = 0; i < n; i++) open |= !lans[i]->isolate;
  if (!open && !(wans && c.sys.remoteAdmin) && !(c.usb.mode == USB_WAN && c.usb.wanAdmin)) {
    err = n ? "Every LAN is isolated and remote admin is off: the web UI would be unreachable"
            : "No LAN interface (Ethernet LAN, Wi-Fi AP, HaLow AP/mesh gateway or USB LAN) and remote admin is off: the web UI would be unreachable";
    return false;
  }
  for (int u = 0; u < wans; u++) {
    const UlAddr &a = c.ul.ifs[wanIdx(ul[u])];
    if (a.dhcp) continue;
    uint32_t ip = ulU32(a.ip), m = ulU32(a.mask), gw = ulU32(a.gw);
    if (!validMask(IPAddress(a.mask))) { err = wanPrefix(ul[u]) + "invalid netmask"; return false; }
    if (!ip || (ip & ~m) == 0 || (ip | m) == 0xFFFFFFFF) { err = wanPrefix(ul[u]) + "a valid static IP is required"; return false; }
    if (!gw || gw == ip || (gw & m) != (ip & m)) { err = wanPrefix(ul[u]) + "gateway must be another host in the WAN subnet"; return false; }
    for (int v = 0; v < u; v++) {   // the same subnet is fine (warned at runtime), the same address is not
      const UlAddr &b = c.ul.ifs[wanIdx(ul[v])];
      if (!b.dhcp && b.ip == a.ip) {
        err = String("WAN (") + wanIfLabel(ul[v]) + ") and WAN (" + wanIfLabel(ul[u]) + ") use the same static IP " + IPAddress(a.ip).toString();
        return false;
      }
    }
  }
  if (configInetProbeOn(c)) {
    if (!c.ul.probe[0] && !c.ul.probe[1]) { err = "Internet probe needs at least one address (or set wan.inet_probe to off)"; return false; }
    for (uint32_t p : c.ul.probe) {
      if (!p) continue;
      uint32_t d = ulU32(p);
      bool bad = (d >> 24) == 0 || (d >> 24) == 127 || (d >> 28) >= 0xE;   // 0/8, loopback, multicast/reserved, broadcast
      for (int k = 0; k < n && !bad; k++) bad = (d & ipU32(lans[k]->mask)) == (ipU32(lans[k]->ip) & ipU32(lans[k]->mask));
      if (bad) { err = "wan.probe: " + IPAddress(p).toString() + " is not a public host outside the LANs"; return false; }
    }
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
    // Several BASEs: no BSSID twice in any HaLow mode, but only a station uses the list (an AP or
    // a mesh node ignores it), so the BASE selector's own rules apply to a station only
    for (int i = 0; i < HLR_BASES; i++)
      for (int j = 0; j < i; j++)
        if (!macIsZero(c.halow.bases[i]) && !memcmp(c.halow.bases[i], c.halow.bases[j], 6)) {
          err = "HaLow BASE " + String(j + 1) + " and BASE " + String(i + 1) + " have the same BSSID"; return false;
        }
    if (c.halow.mode == HALOW_STA) {
      int nb = configHalowBases(c), wdMin = configBaseWdMinMinutes(c);
      if (c.halow.basesOnly && !nb) { err = "Listed BASEs only needs at least one BASE BSSID (halow.bases)"; return false; }
      if (nb && !c.sys.dnsProxy) {
        err = "Several BASEs need the DNS proxy (sys.dns_proxy): LAN devices must ask the router, because the upstream DNS can change with the BASE";
        return false;
      }
      if (nb && c.sys.wanWatchdogMin && c.sys.wanWatchdogMin < wdMin) {
        err = "WAN watchdog (sys.wan_watchdog_min) must be off or at least " + String(wdMin) +
              " minutes with BASEs listed: a move between BASEs can take fail_s + 110 s";
        return false;
      }
    }
  }
  // Several gateways on one mesh
  if (configMeshGwNumbered(c)) {
    if (!meshGwLanOk(c, err)) return false;
    if (!c.sys.dnsProxy) {
      err = "Several mesh gateways need the DNS proxy (sys.dns_proxy): mesh points send their DNS queries to the gateway they use";
      return false;
    }
  }
  if (configMeshPointFollows(c) && !c.sys.dnsProxy) {
    err = "A mesh point that follows several gateways needs the DNS proxy (sys.dns_proxy), or set halow.mesh_select to off";
    return false;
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
  if (!loraValidate(c, err)) return false;
  if (!gpsValidate(c, err)) return false;
  if (!batteryValidate(c, err)) return false;
  if (!displayValidate(c, err)) return false;
  for (int i = 0; i < c.pfCount; i++) {
    const PortForward &p = c.pf[i];
    if (!p.extPort || !p.dstPort) { err = "port forward: ports must be 1-65535"; return false; }
    if (!p.enabled) continue;
    if ((!p.udp && p.extPort == 80) || (p.udp && (p.extPort == 53 || p.extPort == 67 || p.extPort == 5353)) ||
        (p.udp && p.extPort == 5356 && c.sys.shareClients) || (p.udp && p.extPort == MESHGW_PORT && configMeshUses5357(c))) {
      err = "port forward: external port " + String(p.extPort) + "/" + (p.udp ? "udp" : "tcp") +
            " is used by the router itself (web UI, DNS, DHCP, mDNS, client-list sharing or mesh gateway announcements)";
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
    for (int u = 0; u < wans; u++) {
      const UlAddr &a = c.ul.ifs[wanIdx(ul[u])];
      if (!a.dhcp && d == ulU32(a.ip)) bad = true;
    }
    if (bad) { err = "port forward: destination " + p.dstIp.toString() + " is not a valid host (it is the router itself, a network/broadcast or reserved address)"; return false; }
    if (!inLan) { err = "port forward: destination " + p.dstIp.toString() + " is not inside any LAN subnet"; return false; }
    for (int j = 0; j < i; j++)
      if (c.pf[j].enabled && c.pf[i].udp == c.pf[j].udp && c.pf[i].extPort == c.pf[j].extPort) {
        err = "port forward: duplicate external port " + String(c.pf[i].extPort); return false;
      }
  }
  return true;
}

// The uplink part of the "wan" object (everything but the legacy keys).
static bool uplinksFromJson(cJSON *o, UplinkCfg &u, bool ifsGiven[WAN_IF_COUNT], String &err) {
  cJSON *ifs = cJSON_GetObjectItemCaseSensitive(o, "ifs"), *m;
  if (ifs && !cJSON_IsObject(ifs)) { err = "wan.ifs must be an object"; return false; }
  cJSON_ArrayForEach(m, ifs) {
    WanIf w;
    if (!wanIfFrom(m->string, w)) { err = String("wan.ifs: unknown interface '") + m->string + "'"; return false; }
    if (!cJSON_IsObject(m)) { err = String("wan.ifs.") + m->string + " must be an object"; return false; }
    int k = wanIdx(w);
    WanCfg t;   // partial members merge into what is there
    ulToWan(t, u.ifs[k]);
    getBool(m, "dhcp", t.dhcp);
    if (!getIp(m, "ip", t.ip, err) || !getIp(m, "mask", t.mask, err) || !getIp(m, "gw", t.gw, err) ||
        !getIp(m, "dns1", t.dns1, err) || !getIp(m, "dns2", t.dns2, err))
      return false;
    ulFromWan(u.ifs[k], t);
    ifsGiven[k] = true;
  }

  cJSON *ord = cJSON_GetObjectItemCaseSensitive(o, "order");
  if (ord) {
    static const char *const listErr = "wan.order must be a list of interface names (eth, halow, wifi, usb)";
    if (!cJSON_IsArray(ord)) { err = listErr; return false; }
    WanIf seq[WAN_IF_COUNT];
    int n = 0;
    cJSON_ArrayForEach(m, ord) {
      WanIf w;
      if (!cJSON_IsString(m)) { err = listErr; return false; }
      if (!wanIfFrom(m->valuestring, w)) { err = String("wan.order: unknown interface '") + m->valuestring + "'"; return false; }
      for (int i = 0; i < n; i++)
        if (seq[i] == w) { err = String("wan.order: '") + m->valuestring + "' listed twice"; return false; }
      seq[n++] = w;   // known names, no repeats: n never passes WAN_IF_COUNT
    }
    // the ones left out, in the default order (an order saved by older firmware, or by this one
    // for a unit that never used the USB uplink, has no "usb": it goes last)
    for (WanIf w : {WAN_ETH, WAN_HALOW, WAN_WIFI, WAN_USB}) {
      bool listed = false;
      for (int i = 0; i < n; i++) listed |= seq[i] == w;
      if (!listed) seq[n++] = w;
    }
    memcpy(u.order, seq, sizeof(seq));
  }

  const char *s;
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "inet_probe");
  if (v) {
    s = cJSON_IsString(v) ? v->valuestring : "";
    if (!strcasecmp(s, "auto")) u.inetProbe = INET_PROBE_AUTO;
    else if (!strcasecmp(s, "on")) u.inetProbe = INET_PROBE_ON;
    else if (!strcasecmp(s, "off")) u.inetProbe = INET_PROBE_OFF;
    else { err = String("wan.inet_probe: unknown value '") + s + "' (auto, on or off)"; return false; }
  }
  cJSON *pr = cJSON_GetObjectItemCaseSensitive(o, "probe");
  if (pr) {
    uint32_t p[2] = {0, 0};
    int n = 0;
    bool good = cJSON_IsArray(pr) && cJSON_GetArraySize(pr) <= 2;
    if (good) cJSON_ArrayForEach(m, pr) {
      IPAddress ip;
      if (!cJSON_IsString(m) || (*m->valuestring && (!ip.fromString(m->valuestring) || ip.type() != IPv4))) good = false;
      else p[n++] = *m->valuestring ? (uint32_t)ip : 0;   // "" = unused
    }
    if (!good) { err = "wan.probe must be a list of up to 2 IPv4 addresses"; return false; }
    memcpy(u.probe, p, sizeof(p));
  }
  if (!getNum(o, "probe_s", u.probeS, 2, 10, err) || !getNum(o, "fail_n", u.failN, 1, 10, err) ||
      !getNum(o, "ok_n", u.okN, 1, 10, err) || !getNum(o, "failback_s", u.failbackS, 0, 3600, err))
    return false;
  v = cJSON_GetObjectItemCaseSensitive(o, "wifi_standby");
  if (v) {
    s = cJSON_IsString(v) ? v->valuestring : "";
    if (!strcasecmp(s, "hot")) u.wifiCold = false;
    else if (!strcasecmp(s, "cold")) u.wifiCold = true;
    else { err = String("wan.wifi_standby: unknown value '") + s + "' (hot or cold)"; return false; }
  }
  return true;
}

// One addressing field given both as a legacy wan key and in wan.ifs.<primary>, each compared
// with the running config: a change made in one place only is kept (in prim). False when both
// places were changed to different values.
template <typename T> static bool mergeLegacyField(T legacy, T legacyWas, T &prim, T primWas) {
  if (legacy == legacyWas || legacy == prim) return true;   // the copy is unchanged, or agrees
  if (prim != primWas) return false;
  prim = legacy;
  return true;
}

// A whole exported document (GET /api/config?export=1) from firmware without F3: the four sections,
// the HaLow keys every version exports, and none of the F3-only keys (not fail_s: F1 ships it too)
static bool configPreF3Doc(cJSON *root) {
  for (const char *k : {"sys", "wan", "wifi", "halow"})
    if (!cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(root, k))) return false;
  cJSON *h = cJSON_GetObjectItemCaseSensitive(root, "halow");
  for (const char *k : {"mode", "lan", "mesh_peers"})
    if (!cJSON_GetObjectItemCaseSensitive(h, k)) return false;
  for (const char *k : {"mesh_gw_id", "mesh_prio", "mesh_select", "mesh_failback_s"})
    if (cJSON_GetObjectItemCaseSensitive(h, k)) return false;
  return true;
}

static bool hasEnabledUdpForward(const RouterConfig &c, uint16_t port) {
  for (int i = 0; i < c.pfCount; i++)
    if (c.pf[i].enabled && c.pf[i].udp && c.pf[i].extPort == port) return true;
  return false;
}

// ---- secrets (signed management, docs/MGMT.md §7) ----
// A secret is a string or absent: anything else (an encrypted {"enc":...} value that reached the
// parser, i.e. one sent without a signature) is an error rather than silently ignored.
static bool secretIn(cJSON *o, const char *k, const char *path, const char *&val, String &err) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  val = nullptr;
  if (!v) return true;
  if (!cJSON_IsString(v)) { err = String(path) + " must be a string (an encrypted value needs a signed request)"; return false; }
  val = v->valuestring;
  return true;
}
static int triBool(cJSON *o, const char *k) {   // -1 absent / not a bool, 0 false, 1 true
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsBool(v) ? (cJSON_IsTrue(v) ? 1 : 0) : -1;
}
// A network password with an explicit open flag (halow.pass + halow.open, wifi.ap_pass +
// wifi.ap_open, wifi.sta_pass + wifi.sta_open: the uplink network). Posted: a non-empty password sets it, "" keeps it, the flag true opens the network
// (and may not come with a password), false needs a password. Stored: "" is an open network, as
// in every earlier version (the flag only confirms it).
static bool netPassIn(cJSON *o, const char *k, const char *openKey, const char *path, const char *openPath, char *dst,
                      size_t n, bool posted, String &err) {
  const char *v;
  if (!secretIn(o, k, path, v, err)) return false;
  int open = triBool(o, openKey);
  if (!posted) {
    if (v) scpy(dst, n, v);
    if (open == 1) dst[0] = 0;
    return true;
  }
  if (v && *v) {
    if (open == 1) { err = String(openPath) + " is true but " + path + " is set: send one of them"; return false; }
    scpy(dst, n, v);
  } else if (open == 1) {
    dst[0] = 0;
  } else if (open == 0 && !dst[0]) {
    err = String(path) + " is required: the network is open now (send a password, or " + openPath + " true)";
    return false;
  }
  return true;
}
// lora.link.key: posted, "" keeps it and lora.link.key_clear true clears it (back to "derived from
// the HaLow network"; a key beside it is refused); stored, the value as it is.
static bool clearSecretIn(cJSON *o, const char *k, const char *clearKey, const char *path, const char *clearPath, char *dst,
                          size_t n, bool posted, String &err) {
  const char *v;
  if (!secretIn(o, k, path, v, err)) return false;
  if (!posted) {
    if (v) scpy(dst, n, v);
    return true;
  }
  bool clear = triBool(o, clearKey) == 1;
  if (v && *v) {
    if (clear) { err = String(clearPath) + " is true but " + path + " is set: send one of them"; return false; }
    scpy(dst, n, v);
  } else if (clear) {
    dst[0] = 0;
  }
  return true;
}

// Every section of `root` on top of `c` (a copy of `base`): type and range checks only,
// the cross-field rules are in validate(). posted: see configParse.
static bool parseInto(cJSON *root, const RouterConfig &base, RouterConfig *c, String &err, bool posted) {
  bool ok = true;
  cJSON *o;
  const char *s;
  bool legacyGiven = false, ifsGiven[WAN_IF_COUNT] = {};
  bool msGiven = false, failSGiven = false;   // halow.mesh_select / halow.fail_s in this document

  if ((o = cJSON_GetObjectItem(root, "sys"))) {
    getStr(o, "hostname", c->sys.hostname, sizeof(c->sys.hostname));
    getStr(o, "admin_user", c->sys.adminUser, sizeof(c->sys.adminUser));
    const char *ap = nullptr;
    ok = secretIn(o, "admin_pass", "sys.admin_pass", ap, err);
    if (ap && *ap) scpy(c->sys.adminPass, sizeof(c->sys.adminPass), ap);   // empty = unchanged (stored or posted)
    getBool(o, "mgmt_parent_pair", c->sys.mgmtParentPair);
    getStr(o, "ntp", c->sys.ntpServer, sizeof(c->sys.ntpServer));
    getStr(o, "tz", c->sys.tz, sizeof(c->sys.tz));
    getBool(o, "remote_admin", c->sys.remoteAdmin);
    getBool(o, "dns_proxy", c->sys.dnsProxy);
    getBool(o, "mdns", c->sys.mdns);
    getBool(o, "share_clients", c->sys.shareClients);
    getBool(o, "auto_update", c->sys.autoUpdate);
    ok = ok && getIp(o, "dns1", c->sys.dns1, err) && getIp(o, "dns2", c->sys.dns2, err) &&
         getNum(o, "wan_watchdog_min", c->sys.wanWatchdogMin, 0, 1440, err) &&
         getNum(o, "update_hour", c->sys.updateHour, 0, 23, err) && getRemoteFrom(o, c->sys, err);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "wan"))) {
    for (const char *k : {"dhcp", "ip", "mask", "gw", "dns1", "dns2"})
      legacyGiven |= cJSON_GetObjectItemCaseSensitive(o, k) != nullptr;
    getBool(o, "dhcp", c->wan.dhcp);
    ok = getIp(o, "ip", c->wan.ip, err) && getIp(o, "mask", c->wan.mask, err) && getIp(o, "gw", c->wan.gw, err) &&
         getIp(o, "dns1", c->wan.dns1, err) && getIp(o, "dns2", c->wan.dns2, err) &&
         uplinksFromJson(o, c->ul, ifsGiven, err);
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
    cJSON *sp = cJSON_GetObjectItem(o, "speed");
    if (ok && sp) {   // "auto", "100", "10" (numbers 0/100/10 accepted too)
      if (cJSON_IsString(sp) && !strcasecmp(sp->valuestring, "auto")) c->eth.speed = 0;
      else if (cJSON_IsString(sp) && (!strcmp(sp->valuestring, "100") || !strcmp(sp->valuestring, "10"))) c->eth.speed = (uint8_t)atoi(sp->valuestring);
      else if (cJSON_IsNumber(sp) && (sp->valueint == 0 || sp->valueint == 10 || sp->valueint == 100)) c->eth.speed = (uint8_t)sp->valueint;
      else { err = "eth.speed: use auto, 100 or 10"; ok = false; }
    }
  }
  if (ok && (o = cJSON_GetObjectItem(root, "wifi"))) {
    if ((s = jstr(o, "mode")) && !wifiModeFrom(s, c->wifi.mode)) { err = String("wifi.mode: unknown value '") + s + "'"; ok = false; }
    getStr(o, "ap_ssid", c->wifi.apSsid, sizeof(c->wifi.apSsid));
    ok = ok && netPassIn(o, "ap_pass", "ap_open", "wifi.ap_pass", "wifi.ap_open", c->wifi.apPass, sizeof(c->wifi.apPass), posted, err);
    getBool(o, "ap_hidden", c->wifi.apHidden);
    getStr(o, "sta_ssid", c->wifi.staSsid, sizeof(c->wifi.staSsid));
    ok = ok && netPassIn(o, "sta_pass", "sta_open", "wifi.sta_pass", "wifi.sta_open", c->wifi.staPass, sizeof(c->wifi.staPass), posted, err);
    ok = ok && getNum(o, "ap_channel", c->wifi.apChannel, 1, WIFI_MAX_CHANNEL, err) &&
         getNum(o, "ap_max_clients", c->wifi.apMaxClients, 1, 10, err) &&
         getNum(o, "tx_power_qdbm", c->wifi.txPowerQdBm, 0, 84, err) &&
         lanFromJson(cJSON_GetObjectItem(o, "lan"), c->wifi.lan, err) && getBlocked(o, c->wifi, err);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "halow"))) {
    if ((s = jstr(o, "mode")) && !halowModeFrom(s, c->halow.mode)) { err = String("halow.mode: unknown value '") + s + "'"; ok = false; }
    getStr(o, "region", c->halow.region, sizeof(c->halow.region));
    for (char *r = c->halow.region; *r; r++) *r = toupper(*r);
    getStr(o, "ssid", c->halow.ssid, sizeof(c->halow.ssid));
    ok = ok && netPassIn(o, "pass", "open", "halow.pass", "halow.open", c->halow.pass, sizeof(c->halow.pass), posted, err);
    getBool(o, "ap_isolate", c->halow.apIsolate);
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
    // Several BASEs: a list replaces all its entries, the missing ones become empty
    cJSON *bl = cJSON_GetObjectItem(o, "bases"), *nl = cJSON_GetObjectItem(o, "base_names");
    if (ok && bl) {
      if (!baseList(bl)) { err = "halow.bases must be an array of up to " + String(HLR_BASES) + " BSSID strings"; ok = false; }
      for (int i = 0; ok && i < HLR_BASES; i++) {
        cJSON *v = cJSON_GetArrayItem(bl, i);
        uint8_t *m = c->halow.bases[i];
        memset(m, 0, 6);
        if (v && v->valuestring[0] && (!configParseMac(v->valuestring, m) || macIsZero(m))) {
          err = "HaLow BASE " + String(i + 1) + ": BSSID must look like AA:BB:CC:DD:EE:FF (unicast, not all zero)";
          ok = false;
        }
      }
    }
    if (ok && nl) {
      if (!baseList(nl)) { err = "halow.base_names must be an array of up to " + String(HLR_BASES) + " strings"; ok = false; }
      for (int i = 0; ok && i < HLR_BASES; i++) {
        cJSON *v = cJSON_GetArrayItem(nl, i);
        baseNameCpy(c->halow.baseNames[i], v ? v->valuestring : "");
      }
    }
    getBool(o, "bases_only", c->halow.basesOnly);
    getBool(o, "failback", c->halow.failback);
    ok = ok && getNum(o, "fail_s", c->halow.failS, 20, 600, err);
    failSGiven = cJSON_GetObjectItemCaseSensitive(o, "fail_s") != nullptr;
    // Several gateways on one mesh (parsed and range-checked on every backend, inert on Morse)
    ok = ok && getNum(o, "mesh_gw_id", c->halow.meshGwId, 0, 4, err) && getNum(o, "mesh_prio", c->halow.meshPrio, 1, 9, err) &&
         getNum(o, "mesh_failback_s", c->halow.meshFailbackS, 0, 3600, err);
    cJSON *ms = cJSON_GetObjectItemCaseSensitive(o, "mesh_select");
    msGiven = ms != nullptr;
    if (ok && ms && !meshSelectFrom(ms, c->halow.meshSelect)) {
      err = String("halow.mesh_select: unknown value '") + jsonValText(ms) + "' (auto, off or a gateway number 1-4)";
      ok = false;
    }
  }
  if (ok && (o = cJSON_GetObjectItem(root, "usb"))) {
    if (!cJSON_IsObject(o)) { err = "usb must be an object"; ok = false; }
    if (ok && cJSON_GetObjectItem(o, "mode") && !jstr(o, "mode")) { err = "usb.mode must be a string"; ok = false; }
    if (ok && (s = jstr(o, "mode")) && !usbModeFrom(s, c->usb.mode)) { err = String("usb.mode: unknown value '") + s + "' (off, lan or wan)"; ok = false; }
    if (ok) getBool(o, "offer_gateway", c->usb.offerGateway);
    if (ok) getBool(o, "wan_admin", c->usb.wanAdmin);
    ok = ok && lanFromJson(cJSON_GetObjectItem(o, "lan"), c->usb.lan, err);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "lora"))) {
    if (!cJSON_IsObject(o)) { err = "lora must be an object"; ok = false; }
    if (ok) getBool(o, "enabled", c->lora.enabled);
    if (ok && cJSON_GetObjectItem(o, "mode") && !jstr(o, "mode")) { err = "lora.mode must be a string"; ok = false; }
    if (ok && (s = jstr(o, "mode")) && !loraModeFrom(s, c->lora.mode)) { err = String("lora.mode: unknown value '") + s + "' (ping, link or meshcore)"; ok = false; }
    ok = ok && getNum(o, "freq_khz", c->lora.freqKhz, 0, 960000, err) && getNum(o, "tx_dbm", c->lora.txDbm, -9, 22, err) &&
         getNum(o, "sf", c->lora.sf, 5, 12, err) && getNum(o, "bw_khz", c->lora.bwKhz, 125, 500, err) &&
         getNum(o, "cr", c->lora.cr, 5, 8, err) && getNum(o, "sync_word", c->lora.syncWord, 0, 255, err) &&
         getNum(o, "spi_mhz", c->lora.spiMhz, 1, 16, err) && getNum(o, "irq_dio", c->lora.irqDio, 5, 11, err);
    if (ok && c->lora.freqKhz && c->lora.freqKhz < 150000) { err = "lora.freq_khz must be 0 (auto) or a frequency in kHz"; ok = false; }
    cJSON *p = cJSON_GetObjectItem(o, "pins");
    if (ok && cJSON_IsObject(p)) {
      ok = getNum(p, "nss", c->lora.pinNss, -1, 48, err) && getNum(p, "rst", c->lora.pinRst, -1, 48, err) &&
           getNum(p, "busy", c->lora.pinBusy, -1, 48, err) && getNum(p, "irq", c->lora.pinIrq, -1, 48, err) &&
           getNum(p, "sck", c->lora.pinSck, -1, 48, err) && getNum(p, "mosi", c->lora.pinMosi, -1, 48, err) &&
           getNum(p, "miso", c->lora.pinMiso, -1, 48, err) && getNum(p, "rxen", c->lora.pinRxen, -1, 48, err);
    }
    cJSON *l = cJSON_GetObjectItem(o, "link");
    if (ok && l && !cJSON_IsObject(l)) { err = "lora.link must be an object"; ok = false; }
    if (ok && l) {
      ok = getNum(l, "flrc_kbps", c->lora.flrcKbps, 260, 2600, err) && getNum(l, "beacon_s", c->lora.beaconS, 5, 600, err);
      ok = ok && clearSecretIn(l, "key", "key_clear", "lora.link.key", "lora.link.key_clear", c->lora.linkKey, sizeof(c->lora.linkKey),
                               posted, err);
      if (ok && cJSON_GetObjectItem(l, "modem")) {
        const char *mv = jstr(l, "modem");
        if (mv && !strcmp(mv, "auto")) c->lora.linkModem = LINK_MODEM_AUTO;
        else if (mv && !strcmp(mv, "flrc")) c->lora.linkModem = LINK_MODEM_FLRC;
        else if (mv && !strcmp(mv, "lora")) c->lora.linkModem = LINK_MODEM_LORA;
        else { err = "lora.link.modem must be auto, flrc or lora"; ok = false; }
      }
      getBool(l, "remote_cmds", c->lora.linkCmds);
    }
    cJSON *m = cJSON_GetObjectItem(o, "meshcore");
    if (ok && m && !cJSON_IsObject(m)) { err = "lora.meshcore must be an object"; ok = false; }
    if (ok && m) {
      ok = getNum(m, "freq_khz", c->lora.mcFreqKhz, 0, 960000, err) && getNum(m, "sf", c->lora.mcSf, 0, 12, err) &&
           getNum(m, "cr", c->lora.mcCr, 0, 8, err) && getNum(m, "advert_h", c->lora.mcAdvertH, 0, 168, err);
      cJSON *bw = cJSON_GetObjectItemCaseSensitive(m, "bw_khz");
      if (ok && bw) {
        double v = cJSON_IsNumber(bw) ? bw->valuedouble : -1;
        if (v != 0 && v != 62.5 && v != 125 && v != 250 && v != 500) { err = "lora.meshcore.bw_khz must be 0 (preset), 62.5, 125, 250 or 500"; ok = false; }
        else c->lora.mcBwHz = (uint32_t)(v * 1000);
      }
      if (ok && c->lora.mcFreqKhz && c->lora.mcFreqKhz < 150000) { err = "lora.meshcore.freq_khz must be 0 (preset) or a frequency in kHz"; ok = false; }
      if (ok && ((c->lora.mcSf && c->lora.mcSf < 5) || (c->lora.mcCr && c->lora.mcCr < 5))) { err = "lora.meshcore: sf must be 0 (preset) or 5-12, cr 0 (preset) or 5-8"; ok = false; }
      getBool(m, "bridge", c->lora.mcBridge);
      getStr(m, "name", c->lora.mcName, sizeof(c->lora.mcName));
    }
  }
  if (ok && (o = cJSON_GetObjectItem(root, "gps"))) {
    if (!cJSON_IsObject(o)) { err = "gps must be an object"; ok = false; }
    if (ok) getBool(o, "enabled", c->gps.enabled);
    ok = ok && getNum(o, "baud", c->gps.baud, 0, 460800, err);
    if (ok) getBool(o, "set_clock", c->gps.setClock);
    cJSON *p = cJSON_GetObjectItem(o, "pins");
    if (ok && p && !cJSON_IsObject(p)) { err = "gps.pins must be an object"; ok = false; }
    if (ok && p) ok = getNum(p, "rx", c->gps.pinRx, -1, 48, err) && getNum(p, "tx", c->gps.pinTx, -1, 48, err) &&
                      getNum(p, "en", c->gps.pinEn, -1, 48, err);
    if (ok) getBool(o, "en_high", c->gps.enHigh);
  }
  if (ok && (o = cJSON_GetObjectItem(root, "battery"))) {
    if (!cJSON_IsObject(o)) { err = "battery must be an object"; ok = false; }
    ok = ok && getNum(o, "pin", c->battery.pin, -1, 48, err) && getNum(o, "ctrl_pin", c->battery.ctrlPin, -1, 48, err);
    if (ok) getBool(o, "ctrl_high", c->battery.ctrlHigh);
    cJSON *dv = cJSON_GetObjectItemCaseSensitive(o, "divider");
    if (ok && dv) {
      double v = cJSON_IsNumber(dv) ? dv->valuedouble : -1;
      if (v < 1 || v > 20) { err = "battery.divider must be 1.00-20.00"; ok = false; }
      else c->battery.dividerX100 = (uint16_t)lround(v * 100);
    }
  }
  if (ok && (o = cJSON_GetObjectItem(root, "display"))) {
    if (!cJSON_IsObject(o)) { err = "display must be an object"; ok = false; }
    if (ok) { getBool(o, "enabled", c->display.enabled); getBool(o, "flip", c->display.flip); }
    ok = ok && getNum(o, "brightness", c->display.brightness, 1, 100, err) && getNum(o, "sleep_s", c->display.sleepS, 0, 3600, err) &&
         getNum(o, "page_s", c->display.pageS, 0, 60, err) && getNum(o, "refresh_s", c->display.refreshS, 2, 60, err) && getNum(o, "spi_mhz", c->display.spiMhz, 1, 40, err);
    cJSON *p = cJSON_GetObjectItem(o, "pins");
    if (ok && p && !cJSON_IsObject(p)) { err = "display.pins must be an object"; ok = false; }
    if (ok && p) ok = getNum(p, "sck", c->display.pinSck, -1, 48, err) && getNum(p, "mosi", c->display.pinMosi, -1, 48, err) &&
                      getNum(p, "cs", c->display.pinCs, -1, 48, err) && getNum(p, "dc", c->display.pinDc, -1, 48, err) &&
                      getNum(p, "rst", c->display.pinRst, -1, 48, err) && getNum(p, "en", c->display.pinEn, -1, 48, err) &&
                      getNum(p, "bl", c->display.pinBl, -1, 48, err);
    cJSON *pgs = cJSON_GetObjectItem(o, "pages");
    if (ok && pgs) {
      int n = cJSON_IsArray(pgs) ? cJSON_GetArraySize(pgs) : -1;
      if (n < 1 || n > MAX_DISPLAY_PAGES) { err = "display.pages must be a list of 1-" + String(MAX_DISPLAY_PAGES) + " pages"; ok = false; }
      for (int i = 0; ok && i < n; i++) {
        cJSON *po = cJSON_GetArrayItem(pgs, i);
        DisplayPage &pg = c->display.pages[i];
        String where = "display.pages[" + String(i + 1) + "]";
        if (!cJSON_IsObject(po)) { err = where + " must be an object"; ok = false; break; }
        memset(&pg, 0, sizeof(pg));
        pg.size = 1;
        pg.labels = true;
        cJSON *t = cJSON_GetObjectItem(po, "title");
        if (t && (!cJSON_IsString(t) || strlen(t->valuestring) > sizeof(pg.title) - 1)) { err = where + ".title must be text of up to " + String((int)sizeof(pg.title) - 1) + " characters"; ok = false; break; }
        if (t) scpy(pg.title, sizeof(pg.title), t->valuestring);
        String e2;
        if (!getNum(po, "size", pg.size, 1, 3, e2)) { err = where + ": " + e2; ok = false; break; }
        getBool(po, "labels", pg.labels);
        cJSON *it = cJSON_GetObjectItem(po, "items");
        int m = cJSON_IsArray(it) ? cJSON_GetArraySize(it) : -1;
        if (m < 0 || m > MAX_DISPLAY_ITEMS) { err = where + ".items must be a list of up to " + String(MAX_DISPLAY_ITEMS) + " items"; ok = false; break; }
        for (int j = 0; j < m; j++) {
          cJSON *v = cJSON_GetArrayItem(it, j);
          int id = cJSON_IsString(v) ? displayItemId(v->valuestring) : -1;
          if (id < 0) { err = where + ".items: unknown item '" + String(cJSON_IsString(v) ? v->valuestring : "?") + "'"; ok = false; break; }
          pg.items[pg.n++] = (uint8_t)id;
        }
      }
      if (ok) c->display.pageCount = (uint8_t)n;
    }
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

  // Which uplink block the legacy wan keys address, now that the modes and order are final.
  // Old tools send only the legacy keys, meaning the primary.
  WanIf p = configWanIf(*c);
  if (ok && p != WAN_NONE && !ifsGiven[wanIdx(p)]) {
    UlAddr l, lw;
    ulFromWan(l, c->wan);
    ulFromWan(lw, base.wan);
    if (legacyGiven) {   // unless they are only the USB link's block handed back: that one stays USB's, see below
      if (p == WAN_USB || !wanBlockIsUsb(base) || !ulSame(l, lw)) ulFromWan(c->ul.ifs[wanIdx(p)], c->wan);
    }
    // a single-WAN config moved to another interface: its one address block moves along (not
    // when the old WAN stays on as a second uplink: it keeps that block, and two uplinks with
    // the same static address would be refused). Never onto the USB uplink: its network is the
    // USB host's own (a phone's link subnet), never the one an Ethernet / Wi-Fi / HaLow WAN was
    // on, so an old static block would only keep it off the air. Nor from it, for the same reason:
    // a HaLow station with a phone link's fixed address never got online (1.10.2). A tool that makes USB the
    // uplink (SegAP) sends wan.ifs.usb along; without it USB keeps its own block.
    else if (p != configWanIf(base) && configUplinks(base) <= 1 && configUplinks(*c) == 1 && p != WAN_USB &&
             !wanBlockIsUsb(base))
      ulFromWan(c->ul.ifs[wanIdx(p)], base.wan);
  } else if (ok && p != WAN_NONE && legacyGiven && posted) {
    // Both given: a whole document (GET /api/config, a backup, the `config` output) carries the
    // legacy keys as a copy of wan.ifs.<primary>, and a tool that knows only the legacy keys edits
    // that copy. Compared with the running config: a changed copy beside an unchanged
    // wan.ifs.<primary> is the primary's new block, also when the document moves the WAN. Such a
    // tool (the 1.2.0 page after an OTA, a read-modify-write script) that moves a single WAN
    // without editing either copy leaves the old WAN's block in the legacy keys: it moves along,
    // as it does without wan.ifs. With both changed, each field is taken from where it changed,
    // and one changed differently in both is refused instead of one change being dropped
    // silently. (At boot wan.ifs wins: when a repair moved the primary, the stored legacy keys
    // still copy the old one.)
    UlAddr l, lw;   // the legacy keys as posted, and as the running config has them
    ulFromWan(l, c->wan);
    ulFromWan(lw, base.wan);
    UlAddr &u = c->ul.ifs[wanIdx(p)];
    const UlAddr &uw = base.ul.ifs[wanIdx(p)];
    if (p != configWanIf(base) && configUplinks(base) <= 1 && configUplinks(*c) == 1 && ulSame(l, lw) &&
        ulSame(u, uw)) {
      if (p != WAN_USB && !wanBlockIsUsb(base)) u = lw;   // the one WAN moved, neither copy changed (USB's block stays USB's, as above)
    } else if (!ulSame(l, lw) && ulSame(u, uw)) {
      u = l;   // only the copy changed
    } else if (!ulSame(l, lw)) {   // both changed
      const char *clash = !mergeLegacyField(l.dhcp, lw.dhcp, u.dhcp, uw.dhcp) ? "dhcp" :
                          !mergeLegacyField(l.ip, lw.ip, u.ip, uw.ip) ? "ip" :
                          !mergeLegacyField(l.mask, lw.mask, u.mask, uw.mask) ? "mask" :
                          !mergeLegacyField(l.gw, lw.gw, u.gw, uw.gw) ? "gw" :
                          !mergeLegacyField(l.dns1, lw.dns1, u.dns1, uw.dns1) ? "dns1" :
                          !mergeLegacyField(l.dns2, lw.dns2, u.dns2, uw.dns2) ? "dns2" : nullptr;
      if (clash) {
        err = String("wan.") + clash + " and wan.ifs." + wanIfName(p) + "." + clash +
              " disagree (the top-level wan keys are a copy of the primary uplink's): change only one of them";
        ok = false;
      }
    }
  }
  bool anyIfs = false;
  for (bool g : ifsGiven) anyIfs |= g;
  if (ok && p == WAN_NONE && legacyGiven && !anyIfs)   // no uplink yet: keep the block for later
    for (int k = 0; k < WAN_IF_COUNT; k++)
      if (k != wanIdx(WAN_USB)) ulFromWan(c->ul.ifs[k], c->wan);   // not for USB, as the move-along above
  if (ok && p != WAN_NONE) ulToWan(c->wan, c->ul.ifs[wanIdx(p)]);
  // A whole document from firmware without F3 (a 1.2 backup posted to /api/config, or a 1.2 NVS blob):
  // every F3 key it lacks takes its default, as a factory unit would have
  if (ok && configPreF3Doc(root)) {
    c->halow.meshGwId = 0;
    c->halow.meshPrio = 5;
    c->halow.meshFailbackS = 60;
    c->halow.meshSelect = MESH_SEL_AUTO;
    if (!failSGiven) c->halow.failS = 40;
  }
  // Demote: a document that keeps or makes a mesh point and does not mention mesh_select is never
  // rejected for it (1.2 accepted it); posted or not, judged on the resulting config
  if (ok && !msGiven && c->halow.mode == HALOW_MESH_POINT && (!c->sys.dnsProxy || hasEnabledUdpForward(*c, MESHGW_PORT)))
    c->halow.meshSelect = MESH_SEL_OFF;
  return ok;
}

bool configParse(const char *json, const RouterConfig &base, RouterConfig &out, String &err, bool posted) {
  cJSON *root = cJSON_Parse(json);
  if (!root) { err = "malformed JSON"; return false; }
  if (!cJSON_IsObject(root)) { cJSON_Delete(root); err = "config must be a JSON object"; return false; }
  RouterConfig *c = new RouterConfig(base);
  bool ok = parseInto(root, base, c, err, posted);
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

// Section `name` of a config tree (case-insensitive, like configParse), created or
// replaced when it is missing or not an object.
static cJSON *jsonSection(cJSON *root, const char *name) {
  cJSON *o = cJSON_GetObjectItem(root, name);
  if (!cJSON_IsObject(o)) {
    cJSON_DeleteItemFromObject(root, name);
    o = cJSON_AddObjectToObject(root, name);
  }
  return o;
}
static void jsonSet(cJSON *o, const char *key, cJSON *v) {
  cJSON_DeleteItemFromObjectCaseSensitive(o, key);
  cJSON_AddItemToObject(o, key, v);
}

// The gateway number of a config tree that makes a numbered mesh gateway (Heltec only), else 0
static int jsonMeshGwId(cJSON *root) {
  cJSON *h = cJSON_GetObjectItem(root, "halow");
  const char *m = cJSON_IsObject(h) ? jstr(h, "mode") : nullptr;
  HalowMode hm;
  cJSON *id = cJSON_IsObject(h) ? cJSON_GetObjectItemCaseSensitive(h, "mesh_gw_id") : nullptr;
  if (!configMeshGwMax() || !m || !halowModeFrom(m, hm) || hm != HALOW_MESH_GW || !cJSON_IsNumber(id)) return 0;
  double k = id->valuedouble;
  return k == floor(k) && k >= 1 && k <= 4 ? (int)k : 0;
}

// Fill(k): halow.lan becomes mesh gateway k's: a.b.c.k/24, DHCP on with the pool .lo-.hi, NAT on. a.b.c
// comes from the stored halow.lan.ip if it parses, else 192.168.150; the other lan keys stay.
static void meshFill(cJSON *root, int k) {
  cJSON *l = jsonSection(jsonSection(root, "halow"), "lan");
  const char *ip = jstr(l, "ip");
  IPAddress a(192, 168, 150, 0), t;
  if (ip && t.fromString(ip) && t.type() == IPv4) a = t;
  uint8_t lo, hi;
  configMeshSlice(k, lo, hi);
  char b[16];
  auto host = [&](uint8_t d) {
    snprintf(b, sizeof(b), "%u.%u.%u.%u", a[0], a[1], a[2], d);
    return cJSON_CreateString(b);
  };
  jsonSet(l, "ip", host(k));
  jsonSet(l, "mask", cJSON_CreateString("255.255.255.0"));
  jsonSet(l, "dhcp", cJSON_CreateTrue());
  jsonSet(l, "dhcp_start", host(lo));
  jsonSet(l, "dhcp_end", host(hi));
  jsonSet(l, "nat", cJSON_CreateTrue());
}

// Turns off every enabled UDP port forward of `port` in a config tree
static void disableUdpForward(cJSON *root, uint16_t port) {
  cJSON *pf = cJSON_GetObjectItem(root, "port_forwards"), *r;
  if (!cJSON_IsArray(pf)) return;
  cJSON_ArrayForEach(r, pf) {
    cJSON *en = cJSON_GetObjectItemCaseSensitive(r, "enabled"), *ext = cJSON_GetObjectItemCaseSensitive(r, "ext_port");
    const char *proto = jstr(r, "proto");
    if (!cJSON_IsFalse(en) && proto && !strcasecmp(proto, "udp") && cJSON_IsNumber(ext) && ext->valuedouble == port)
      jsonSet(r, "enabled", cJSON_CreateFalse());
  }
}

static void addFix(String &fixed, const char *what) {
  if (fixed.length()) fixed += ", ";
  fixed += what;
}

// Boot-time repair of a saved config that no longer validates. Each step keeps
// as much as possible and re-validates:
//   0) targeted fixes, only where they apply: turn client-list sharing off if UDP 5356
//      is port-forwarded; move a Wi-Fi AP channel of 12 or 13 to 11; put a USB uplink this
//      firmware cannot run back to the board's default USB mode; keep one uplink
//      on one-uplink firmware; turn the DNS proxy on when there are several uplinks or
//      BASEs; raise a WAN watchdog that is too short for a move between BASEs; give a numbered
//      mesh gateway its address, pool and the DNS proxy and disable a UDP 5357 forward on it;
//      turn gateway selection off on a mesh point that cannot follow; turn LoRa off when its
//      settings no longer validate,
//   1) drop the port-forward rules,
//   2) turn off Ethernet (pins / LAN settings),
//   3) reset each LAN segment's addressing to its default (a numbered mesh gateway's HaLow LAN
//      to its own address and pool),
//   4) factory defaults, but keep the HaLow radio settings, the BASE list, the mesh gateway keys,
//      the Wi-Fi AP name/password and the admin credentials, so the unit stays reachable and on
//      the same HaLow network.
static bool configRepair(const char *json, const RouterConfig &def, String &err) {
  cJSON *root = cJSON_Parse(json);
  if (!root) { err = "malformed JSON"; return false; }
  bool ok = false;
  String fixed;   // what step 0 changed; steps 1-3 build on it (step 4 starts over)
  int gk4 = 0;    // step 4: the gateway number of a numbered mesh gateway
  for (int step = 0; step <= 4 && !ok; step++) {
    if (step == 0) {
      if (hasSharePortForward(root)) {
        jsonSet(jsonSection(root, "sys"), "share_clients", cJSON_CreateFalse());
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
      // A USB uplink this firmware does not run (a Heltec build's config on a Morse build): USB
      // goes back to this board's default mode, the XIAO's USB LAN (its management path), else off
      cJSON *us = cJSON_GetObjectItem(root, "usb");
      const char *um = cJSON_IsObject(us) ? jstr(us, "mode") : nullptr;
      UsbMode umv;
      if (um && usbModeFrom(um, umv) && !configUsbModeAllowed(umv)) {
        jsonSet(us, "mode", cJSON_CreateString(usbModeName(def.usb.mode)));
        addFix(fixed, (String("USB set to ") + usbModeName(def.usb.mode) + " (the USB uplink needs the Heltec HaLow backend)").c_str());
      }
      // Uplink rules, judged on the parsed modes (a missing key means the default one)
      RouterConfig *t = new RouterConfig(def);
      String e0;
      if (parseInto(root, def, t, e0, false)) {
        WanIf ul[WAN_IF_COUNT];
        int wans = configUplinks(*t, ul);
        // More uplinks than this firmware runs, e.g. a multi-uplink config after a switch to
        // the Morse backend. Only one-uplink (Morse) firmware gets here, as there are four
        // interfaces: keep HaLow, the reason to run that backend, else the first in wan.order.
        // Wi-Fi stays an AP, USB goes to this board's default (the XIAO's USB LAN), the rest off.
        if (wans > configMaxUplinks()) {
          WanIf keep = configIsUplink(*t, WAN_HALOW) ? WAN_HALOW : ul[0];
          for (int u = 0; u < wans; u++) {
            if (ul[u] != keep)   // the interface names are the section names
              jsonSet(jsonSection(root, wanIfName(ul[u])), "mode",
                      cJSON_CreateString(ul[u] == WAN_WIFI ? "ap" : ul[u] == WAN_USB ? usbModeName(def.usb.mode) : "off"));
          }
          wans = 1;
          if (fixed.length()) fixed += ", ";
          fixed += String("kept only the ") + wanIfLabel(keep) + " uplink (this firmware supports one)";
        }
        if (wans > 1 && !t->sys.dnsProxy) {
          jsonSet(jsonSection(root, "sys"), "dns_proxy", cJSON_CreateTrue());
          if (fixed.length()) fixed += ", ";
          fixed += "DNS proxy turned on (needed with several uplinks)";
        }
        // A HaLow client with BASEs listed: the DNS proxy (unless the rule above already turned it
        // on) and a WAN watchdog long enough for a move between BASEs
        if (t->halow.mode == HALOW_STA && configHalowBases(*t)) {
          int wdMin = configBaseWdMinMinutes(*t);
          if (!t->sys.dnsProxy && wans <= 1) {
            jsonSet(jsonSection(root, "sys"), "dns_proxy", cJSON_CreateTrue());
            if (fixed.length()) fixed += ", ";
            fixed += "DNS proxy turned on (needed with several BASEs)";
          }
          if (t->sys.wanWatchdogMin && t->sys.wanWatchdogMin < wdMin) {
            jsonSet(jsonSection(root, "sys"), "wan_watchdog_min", cJSON_CreateNumber(wdMin));
            if (fixed.length()) fixed += ", ";
            fixed += "WAN watchdog raised to " + String(wdMin) + " min (needed with several BASEs)";
          }
        }
        // Several gateways on one mesh (Heltec only: configMeshGwMax() is 0 on Morse)
        bool f2Proxy = wans > 1 && !t->sys.dnsProxy;   // the uplink rule above turned the proxy on
        if (configMeshGwNumbered(*t)) {
          int k = t->halow.meshGwId;
          String e1;
          if (!meshGwLanOk(*t, e1)) {
            meshFill(root, k);
            addFix(fixed, ("HaLow LAN set to mesh gateway " + String(k) + "'s address and pool").c_str());
          }
          if (!t->sys.dnsProxy && !f2Proxy) {
            jsonSet(jsonSection(root, "sys"), "dns_proxy", cJSON_CreateTrue());
            addFix(fixed, "DNS proxy turned on (needed by several mesh gateways)");
          }
          if (hasEnabledUdpForward(*t, MESHGW_PORT)) {
            disableUdpForward(root, MESHGW_PORT);
            addFix(fixed, "port forward on UDP 5357 disabled (mesh gateway announcements)");
          }
        }
        // A following point with an explicit mesh_select (a blob without it is demoted by the parse)
        if (configMeshPointFollows(*t)) {
          bool fwd = hasEnabledUdpForward(*t, MESHGW_PORT), noProxy = !t->sys.dnsProxy && !f2Proxy;
          if (fwd || noProxy) {
            jsonSet(jsonSection(root, "halow"), "mesh_select", cJSON_CreateString("off"));
            addFix(fixed, fwd ? "gateway selection turned off on this mesh point (UDP 5357 is port-forwarded)"
                              : "gateway selection turned off on this mesh point (it needs the DNS proxy)");
          }
        }
      }
      // LoRa: a stored setting that does not validate (another HaLow region, Ethernet pins moved,
      // a board without LoRa) turns LoRa off instead of costing other settings in steps 1-4
      {
        String el;
        if (t->lora.enabled && !loraValidate(*t, el)) {
          jsonSet(jsonSection(root, "lora"), "enabled", cJSON_CreateFalse());
          addFix(fixed, ("LoRa turned off (" + el + ")").c_str());
        }
      }
      delete t;
      if (!fixed.length()) continue;
    }
    if (step == 1) cJSON_DeleteItemFromObject(root, "port_forwards");
    if (step == 2) {
      cJSON *e = cJSON_GetObjectItem(root, "eth");
      if (e) { cJSON_DeleteItemFromObject(e, "pins"); cJSON_DeleteItemFromObject(e, "lan");
               cJSON_ReplaceItemInObject(e, "mode", cJSON_CreateString("off")); }
    }
    if (step == 3) {
      int gk = jsonMeshGwId(root);   // a numbered mesh gateway gets its own address and pool instead
      for (const char *k : {"eth", "wifi", "halow", "usb"}) {
        cJSON *o = cJSON_GetObjectItem(root, k);
        if (o && !(gk && !strcmp(k, "halow"))) cJSON_DeleteItemFromObject(o, "lan");
      }
      if (gk) meshFill(root, gk);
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
        // the BASE list too, so a remote keeps to its BASEs: an invalid, zero or repeated entry
        // becomes empty (the names, bases_only, failback and fail_s go back to their defaults)
        cJSON *bl = cJSON_GetObjectItem(h, "bases");
        if (cJSON_IsArray(bl)) {
          uint8_t kept[HLR_BASES][6] = {};
          cJSON *bk = cJSON_AddArrayToObject(hk, "bases");
          for (int i = 0; i < HLR_BASES; i++) {
            cJSON *v = cJSON_GetArrayItem(bl, i);
            uint8_t m[6];
            char s[18] = "";
            bool good = cJSON_IsString(v) && configParseMac(v->valuestring, m) && !macIsZero(m);
            for (int j = 0; good && j < i; j++) good = memcmp(kept[j], m, 6) != 0;
            if (good) {
              memcpy(kept[i], m, 6);
              macToStr(s, m);
            }
            cJSON_AddItemToArray(bk, cJSON_CreateString(s));
          }
        }
        // the mesh gateway keys, each only with a valid type and range (fail_s goes back to its default)
        struct { const char *k; double lo, hi; } nums[] = {{"mesh_gw_id", 0, 4}, {"mesh_prio", 1, 9}, {"mesh_failback_s", 0, 3600}};
        for (auto &n : nums) {
          cJSON *v = cJSON_GetObjectItemCaseSensitive(h, n.k);
          if (cJSON_IsNumber(v) && v->valuedouble == floor(v->valuedouble) && v->valuedouble >= n.lo && v->valuedouble <= n.hi)
            cJSON_AddItemToObject(hk, n.k, cJSON_Duplicate(v, 1));
        }
        cJSON *ms = cJSON_GetObjectItemCaseSensitive(h, "mesh_select");
        uint8_t msv;
        if (ms && meshSelectFrom(ms, msv)) cJSON_AddItemToObject(hk, "mesh_select", cJSON_Duplicate(ms, 1));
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
      // a numbered mesh gateway: its address and pool on the stored HaLow subnet (192.168.150 if
      // that one does not validate, see below), and the DNS proxy (0 on Morse)
      gk4 = jsonMeshGwId(keep);
      if (gk4) {
        cJSON *hl = h ? cJSON_GetObjectItem(h, "lan") : nullptr;
        const char *sip = cJSON_IsObject(hl) ? jstr(hl, "ip") : nullptr;
        if (sip) jsonSet(jsonSection(jsonSection(keep, "halow"), "lan"), "ip", cJSON_CreateString(sip));
        meshFill(keep, gk4);
        jsonSet(jsonSection(keep, "sys"), "dns_proxy", cJSON_CreateTrue());
      }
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
    if (!ok && step == 4 && gk4) {
      // the stored HaLow subnet clashes with the defaults: mesh gateway gk4's address on 192.168.150
      cJSON_DeleteItemFromObject(jsonSection(jsonSection(root, "halow"), "lan"), "ip");
      meshFill(root, gk4);
      txt = cJSON_PrintUnformatted(root);
      ok = txt && configParse(txt, def, cfg, e2);
      if (txt) cJSON_free(txt);
    }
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

// The saved blob as stored (configLoad's limits)
bool configReadBlob(String &out) {
  out = "";
  Preferences p;
  if (!p.begin(NVS_NS, true)) return false;
  // Stored as a blob: NVS strings are limited to 4000 bytes.
  size_t len = p.getBytesLength(NVS_KEY);
  if (len > 0 && len < 16384) {
    char *buf = (char *)malloc(len + 1);
    if (buf) {
      p.getBytes(NVS_KEY, buf, len);
      buf[len] = 0;
      out = buf;
      free(buf);
    }
  }
  p.end();
  return out.length() > 0;
}

static void noteRev(const String &blob) { cfgsafeRev(blob.c_str(), blob.length(), s_rev); }

const char *configSavedRev() { return s_rev; }
bool configRestartPending() { return strcmp(s_rev, s_runRev) != 0; }
void configNoteRunning() { memcpy(s_runRev, s_rev, sizeof(s_rev)); }

bool configLoad() {
  configDefaults(cfg);
  String s;
  configReadBlob(s);
  noteRev(s);
  configNoteRunning();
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
  logf("config: loaded (%u bytes, rev %s)%s", (unsigned)s.length(), s_rev, configWarning.length() ? " after repair" : "");
  return true;
}

bool configLoadSaved(RouterConfig &out, String &err) {
  String s;
  configDefaults(out);
  if (!configReadBlob(s)) return true;   // nothing saved: the factory defaults
  RouterConfig *def = new RouterConfig();
  configDefaults(*def);
  bool ok = configParse(s.c_str(), *def, out, err);
  delete def;
  if (!ok) err = "the saved config does not validate (" + err + ")";
  return ok;
}

// Room for a new blob of len bytes: NVS writes the new blob before it frees the old one, a blob
// takes one 32-byte entry per 32 bytes plus an index entry and a header entry per chunk (a chunk
// fills at most one 4 KB page), and one page (126 entries) always stays free for its garbage
// collection. The partition (0x5000) is shared with the DHCP leases, fwup and MeshCore.
static bool nvsRoomFor(size_t len, String &err) {
  nvs_stats_t st;
  if (nvs_get_stats(nullptr, &st) != ESP_OK) return true;   // cannot tell: let the write decide
  size_t need = (len + 31) / 32 + 2 * ((len + 3999) / 4000) + 2;
  size_t avail = st.free_entries > 126 ? st.free_entries - 126 : 0;
  if (need <= avail) return true;
  err = "saving to flash refused: the config needs " + String((unsigned)need) + " NVS entries, " + String((unsigned)avail) +
        " are free (NVS is shared with the DHCP lease table and MeshCore)";
  return false;
}

static bool writeBlob(const String &s, String &err) {
  if (s.length() && !nvsRoomFor(s.length(), err)) return false;
  Preferences p;
  if (!p.begin(NVS_NS, false)) { err = "saving to flash failed (NVS)"; return false; }
  bool ok = s.length() ? p.putBytes(NVS_KEY, s.c_str(), s.length()) == s.length() : (p.remove(NVS_KEY), true);
  p.end();
  if (!ok) err = "saving to flash failed";
  if (ok) noteRev(s);
  return ok;
}

bool configWriteBlob(const String &blob) {
  String err;
  bool ok = writeBlob(blob, err);
  logf("config: %s written back (%s, rev %s)", blob.length() ? "saved config" : "factory defaults", ok ? "ok" : err.c_str(), s_rev);
  return ok;
}

static bool saveConfig(const RouterConfig &c, String &err) {
  String s = configToJson(c, true);
  if (s.length() < 20) { err = "saving to flash failed (serialization)"; logf("config: serialization failed, not saved"); return false; }
  bool ok = writeBlob(s, err);
  logf("config: saved (%s)", ok ? "ok" : err.c_str());
  return ok;
}

bool configSave() {
  String err;
  return saveConfig(cfg, err);
}

// The base a posted change goes on: the running config, or the saved one while a restart is
// pending (an apply=0 save, or a save whose reboot is due), so that change is not lost.
static RouterConfig *postBase(String &err) {
  RouterConfig *b = new RouterConfig(cfg);
  if (configRestartPending() && !configLoadSaved(*b, err)) {
    logf("config: %s; changes go on the running config", err.c_str());
    *b = cfg;
    err = "";
  }
  return b;
}

static bool blockedSame(const WifiCfg &a, const WifiCfg &b) {
  return a.blockedN == b.blockedN && !memcmp(a.blocked, b.blocked, sizeof(a.blocked));
}

void configCopyLive(RouterConfig &to, const RouterConfig &from) {
  to.halow.apIsolate = from.halow.apIsolate;
  to.sys.autoUpdate = from.sys.autoUpdate;
  to.sys.updateHour = from.sys.updateHour;
  if (blockedSame(to.wifi, from.wifi)) return;
  to.wifi.blockedN = 0;   // the network tasks read the list while it changes: empty, then the new one
  memcpy(to.wifi.blocked, from.wifi.blocked, sizeof(to.wifi.blocked));
  to.wifi.blockedN = from.wifi.blockedN;
  if (&to == &cfg) netWifiKickBlocked();
}

// Validate `json` on top of the saved config and write the result to flash.
// The running config is NOT modified: the new settings take effect at the next
// boot (callers reboot right away), so tasks reading cfg never see a half-copied
// struct and a "save without reboot" cannot leave the device in a mixed state.
bool configSaveJson(const char *json, String &err, bool *live, String *prevBlob) {
  if (live) *live = false;
  RouterConfig *b = postBase(err);
  RouterConfig *n = new RouterConfig();
  bool ok = configParse(json, *b, *n, err, true);
  bool wasPending = configRestartPending();
  delete b;
  if (ok && prevBlob) configReadBlob(*prevBlob);
  if (ok && !saveConfig(*n, err)) ok = false;
  bool liveChange = n->halow.apIsolate != cfg.halow.apIsolate || n->sys.autoUpdate != cfg.sys.autoUpdate ||
                    n->sys.updateHour != cfg.sys.updateHour || !blockedSame(n->wifi, cfg.wifi);
  if (ok && live && liveChange && !wasPending) {
    // Only live settings changed: halow.ap_isolate (the station relay reads it on every loop
    // pass), wifi.blocked (looked up for every frame), sys.auto_update and sys.update_hour (the
    // update scheduler reads them on every pass). The running config takes them now. Anything
    // else changed too, or nothing at all: applied at the reboot, as always.
    RouterConfig *t = new RouterConfig(cfg);
    configCopyLive(*t, *n);
    if (configToJson(*t, true) == configToJson(*n, true)) {
      *live = true;
      if (cfg.halow.apIsolate != n->halow.apIsolate)
        logf("config: halow.ap_isolate=%s applied without a restart", n->halow.apIsolate ? "true" : "false");
      if (cfg.sys.autoUpdate != n->sys.autoUpdate || cfg.sys.updateHour != n->sys.updateHour)
        logf("config: sys.auto_update=%s, sys.update_hour=%u applied without a restart",
             n->sys.autoUpdate ? "true" : "false", (unsigned)n->sys.updateHour);
      if (!blockedSame(cfg.wifi, n->wifi))
        logf("config: wifi.blocked (%u devices) applied without a restart", (unsigned)n->wifi.blockedN);
      configCopyLive(cfg, *n);
      configNoteRunning();
    }
    delete t;
  }
  // a save that changed nothing the unit runs (the same settings again, or the first save after an
  // update re-writing an older blob with the new keys) leaves no restart pending
  if (ok && !(live && *live) && !wasPending && configToJson(*n, true) == configToJson(cfg, true)) configNoteRunning();
  delete n;
  return ok;
}

// A dry run of configSaveJson (the same parse on top of the same base, the same validation), so a
// test or the management server can try a config that must not end up in flash.
bool configCheckJson(const char *json, String &err, String *warnings) {
  RouterConfig *b = postBase(err);
  RouterConfig *n = new RouterConfig();
  bool ok = configParse(json, *b, *n, err, true);
  if (ok && warnings) {
    String w;
    auto add = [&](const char *t) { w += String(w.length() ? "\n" : "") + t; };
    if (!strcmp(n->sys.adminPass, "admin")) add("the admin password is the default one");
    if (n->halow.mode != HALOW_OFF && configHalowDefaultCreds(*n)) add("the HaLow SSID or password is the factory one");
    if (n->halow.mode != HALOW_OFF && !n->halow.pass[0]) add("the HaLow network is open (no password)");
    if ((n->wifi.mode == WIFI_AP_M || n->wifi.mode == WIFI_APSTA_M) && !n->wifi.apPass[0]) add("the Wi-Fi AP is open (no password)");
    if (n->sys.remoteAdmin)
      add(n->sys.raFromN ? "remote admin is on: the web UI answers on the uplinks to the sys.remote_admin_from networks"
                         : "remote admin is on: the web UI answers on the uplinks too");
    *warnings = w;
  }
  delete b;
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
  mgmtFactoryErase();   // the management key, the rev salt and any pending change (spiffs records)
}
