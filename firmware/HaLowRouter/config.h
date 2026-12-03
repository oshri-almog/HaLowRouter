// Persistent router configuration (stored as JSON in NVS).
#pragma once

#include <Arduino.h>
#include <IPAddress.h>

#define FW_NAME    "HaLowRouter"
#define FW_VERSION "1.2.0"

#define MAX_PORT_FORWARDS 16

// ---- Interface modes ---------------------------------------------------------

enum EthMode : uint8_t { ETH_OFF = 0, ETH_WAN, ETH_LAN };
enum EthChip : uint8_t { ETH_CHIP_AUTO = 0, ETH_CHIP_W5500, ETH_CHIP_W5100 };
enum WifiMode : uint8_t { WIFI_OFF_M = 0, WIFI_AP_M, WIFI_STA_M, WIFI_APSTA_M };
enum HalowMode : uint8_t { HALOW_OFF = 0, HALOW_AP, HALOW_STA, HALOW_MESH_GW, HALOW_MESH_POINT };
enum WanIf : uint8_t { WAN_NONE = 0, WAN_ETH, WAN_WIFI, WAN_HALOW };
// USB networking on the ESP32-S3 OTG port (CDC-NCM + CDC-ACM console). LAN only:
// "off" keeps the stock USB-Serial/JTAG port (console + flashing) exactly as before.
enum UsbMode : uint8_t { USB_OFF = 0, USB_LAN };

// A routed LAN segment that this device serves (static IP + optional DHCP server).
struct LanCfg {
  IPAddress ip;
  IPAddress mask;
  bool dhcp;            // run a DHCP server on this segment
  IPAddress dhcpStart;
  IPAddress dhcpEnd;
  uint16_t leaseMin;    // lease time in minutes
  bool nat;             // NAPT this segment out of the WAN (off = plain routing)
};

// The single upstream (WAN) interface: DHCP client or static.
struct WanCfg {
  bool dhcp;
  IPAddress ip, mask, gw, dns1, dns2;
};

struct PortForward {
  bool enabled;
  bool udp;             // false = TCP
  uint16_t extPort;
  IPAddress dstIp;
  uint16_t dstPort;
  char name[24];
};

struct EthCfg {
  EthMode mode;
  EthChip chip;   // auto = probe W5500, then W5100
  LanCfg lan;
  int8_t pinCs, pinSck, pinMosi, pinMiso, pinRst, pinInt;
  uint8_t spiMhz;
};

struct WifiCfg {
  WifiMode mode;
  // AP side
  char apSsid[33];
  char apPass[65];      // empty = open
  uint8_t apChannel;
  bool apHidden;
  uint8_t apMaxClients;
  LanCfg lan;
  // STA side (WAN)
  char staSsid[33];
  char staPass[65];
  int8_t txPowerQdBm;   // 0 = default, else quarter-dBm (e.g. 78 = 19.5 dBm)
};

struct HalowCfg {
  HalowMode mode;
  char region[8];       // US, EU, AU, CA, GB, IN, JP, KR, NZ
  char ssid[33];        // SSID (AP/STA) or mesh ID
  char pass[65];        // empty = open (SAE otherwise)
  uint16_t channel;     // S1G channel number (AP / mesh)
  uint8_t bwMhz;        // 1/2/4/8 (AP / mesh)
  uint8_t maxStas;
  uint8_t txPowerDbm;   // max TX power override in dBm, 0 = regulatory maximum
  uint16_t beaconTU;    // 0 = default
  uint8_t dtim;         // 0 = default
  LanCfg lan;           // AP / mesh gateway
  char meshPeers[4][18];// optional mesh peer whitelist (MAC strings)
};

struct UsbCfg {
  UsbMode mode;
  bool offerGateway;    // DHCP hands out the router as default gateway (off = USB host keeps its own internet)
  LanCfg lan;
};

struct SysCfg {
  char hostname[32];
  char adminUser[32];
  char adminPass[64];
  char ntpServer[64];
  char tz[48];          // POSIX TZ string
  bool remoteAdmin;     // allow web UI from the WAN side
  bool dnsProxy;        // run DNS forwarder on LAN IPs and hand out router IP as DNS
  IPAddress dns1, dns2; // upstream DNS override (0.0.0.0 = use WAN-provided)
  uint16_t wanWatchdogMin; // reboot if WAN has no IP for N minutes (0 = off)
  bool mdns;
  bool shareClients;    // exchange client lists with the other units (UDP 5356)
};

struct RouterConfig {
  SysCfg sys;
  WanCfg wan;
  EthCfg eth;
  WifiCfg wifi;
  HalowCfg halow;
  UsbCfg usb;
  PortForward pf[MAX_PORT_FORWARDS];
  uint8_t pfCount;
};

extern RouterConfig cfg;

void configDefaults(RouterConfig &c);
bool configLoad();                       // load from NVS (defaults if absent/corrupt)
bool configSave();                       // write the running cfg to NVS
void configErase();                      // factory reset
String configToJson(bool includeSecrets);
String configToJson(const RouterConfig &c, bool includeSecrets);
// Parse JSON on top of `base`, validate, and on success store it in `out`.
bool configParse(const char *json, const RouterConfig &base, RouterConfig &out, String &err);
// Parse + validate on top of the running cfg and save to flash WITHOUT touching
// the running cfg (applied at the next boot).
bool configSaveJson(const char *json, String &err);
// Parse into the running cfg (boot time only, before anything reads it).
bool configFromJson(const char *json, String &err);
WanIf configWanIf(const RouterConfig &c);
bool configParseMac(const char *s, uint8_t out[6]);   // strict "AA:BB:CC:DD:EE:FF", unicast
// Non-empty when the saved config could not be used as-is at boot (shown in the UI)
extern String configWarning;

const char *halowModeName(HalowMode m);
const char *wifiModeName(WifiMode m);
const char *ethModeName(EthMode m);
const char *ethChipName(EthChip c);
const char *usbModeName(UsbMode m);

// What this firmware / board supports (board.h): validation, defaults and the
// "caps" object in /api/status all use these.
bool configHalowModeAllowed(HalowMode m);          // Morse backend: off / sta only
const char *const *configBoardRegions(int &n);     // XIAO: US/CA/AU; nullptr = any region
bool configBoardHasWifi();                         // false on the XIAO (2.4 GHz radio kept off)
bool configBoardHasEth();                          // false on the XIAO
