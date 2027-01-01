// Persistent router configuration (stored as JSON in NVS).
#pragma once

#include <Arduino.h>
#include <IPAddress.h>

#define FW_NAME    "HaLowRouter"
#define FW_VERSION "1.11.0"

#define MAX_PORT_FORWARDS 16
#define MAX_REMOTE_FROM 8   // sys.remote_admin_from entries
#define MAX_WIFI_BLOCKED 32 // wifi.blocked entries
#define HLR_BASES 4                        // BASEs a HaLow client can list (halow.bases)
#define HALOW_DEFAULT_SSID "HaLowRouter"   // the factory HaLow network
#define HALOW_DEFAULT_PASS "halowrouter"

// ---- Interface modes ---------------------------------------------------------

enum EthMode : uint8_t { ETH_OFF = 0, ETH_WAN, ETH_LAN };
enum EthChip : uint8_t { ETH_CHIP_AUTO = 0, ETH_CHIP_W5500, ETH_CHIP_W5100 };
enum WifiMode : uint8_t { WIFI_OFF_M = 0, WIFI_AP_M, WIFI_STA_M, WIFI_APSTA_M };
enum HalowMode : uint8_t { HALOW_OFF = 0, HALOW_AP, HALOW_STA, HALOW_MESH_GW, HALOW_MESH_POINT };
enum WanIf : uint8_t { WAN_NONE = 0, WAN_ETH, WAN_WIFI, WAN_HALOW, WAN_USB };
// USB networking on the ESP32-S3 OTG port (CDC-NCM + CDC-ACM console). "off" keeps the stock
// USB-Serial/JTAG port (console + flashing) exactly as before. "lan": this unit is the USB host's
// router (a LAN with a DHCP server). "wan": the USB host (a phone running SegAP, a PC sharing its
// connection) is this unit's router, so USB is an uplink like the others (wan.ifs.usb holds its
// addressing); Heltec HaLow backend only (configUsbModeAllowed).
enum UsbMode : uint8_t { USB_OFF = 0, USB_LAN, USB_WAN };

// A routed LAN segment that this device serves (static IP + optional DHCP server).
struct LanCfg {
  IPAddress ip;
  IPAddress mask;
  bool dhcp;            // run a DHCP server on this segment
  IPAddress dhcpStart;
  IPAddress dhcpEnd;
  uint16_t leaseMin;    // lease time in minutes
  bool nat;             // NAPT this segment out of the WAN (off = plain routing)
  bool isolate;         // kept apart from the other LANs; of this router only DHCP, DNS and ping (lanfilter.h)
};

// Legacy mirror of the PRIMARY uplink's addressing (old tools, downgrades): DHCP client or static.
struct WanCfg {
  bool dhcp;
  IPAddress ip, mask, gw, dns1, dns2;
};

// ---- Uplinks: every interface in a client role is one ----------------------------

// 4 is the hard maximum: the health probes carry the uplink index in 2 bits of the ICMP
// sequence number (ulprobe.cpp)
#define WAN_IF_COUNT 4
static inline int wanIdx(WanIf w) { return (int)w - 1; }   // eth 0, wifi 1, halow 2, usb 3 (WAN_NONE -> -1)

enum InetProbe : uint8_t { INET_PROBE_AUTO = 0, INET_PROBE_ON, INET_PROBE_OFF };
// Compact addressing of one uplink (lwIP byte order, as (uint32_t)IPAddress): 24 B instead
// of a WanCfg's ~144 B, because cfg lives in internal RAM.
struct UlAddr { bool dhcp; uint32_t ip, mask, gw, dns1, dns2; };
struct UplinkCfg {
  UlAddr ifs[WAN_IF_COUNT];    // index wanIdx()
  WanIf order[WAN_IF_COUNT];   // always a permutation of ETH, HALOW, WIFI, USB
  InetProbe inetProbe;         // AUTO = on when 2+ uplinks are configured
  uint32_t probe[2];           // internet probe targets, 0 = unused
  uint8_t probeS, failN, okN;  // probe period (s); failed / ok rounds to change state
  uint16_t failbackS;          // 0 = never fail back automatically
  bool wifiCold;               // Wi-Fi standby: false hot, true cold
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
  uint8_t speed;   // 0 = autonegotiate, 100 or 10 = forced (half duplex), W5500 only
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
  // devices the AP refuses; applies without a restart. Unused entries are zero
  uint8_t blockedN;
  uint8_t blocked[MAX_WIFI_BLOCKED][6];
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
  bool apIsolate;       // AP: stations cannot reach each other (no station relay); applies without a restart
  LanCfg lan;           // AP / mesh gateway
  char meshPeers[4][18];// optional mesh peer whitelist (MAC strings)
  // Several BASEs (HaLow client): the BASE selector keeps the station pinned to one of them
  uint8_t bases[HLR_BASES][6];   // BSSIDs in order of preference, all-zero = empty
  char baseNames[HLR_BASES][16]; // labels, <= 15 bytes
  bool basesOnly;       // never join another AP with the same SSID, only a listed BASE
  bool failback;        // move back to an earlier listed BASE once it is healthy again
  uint16_t failS;       // a BASE that stays bad this long is left (s)
  // Several gateways on one mesh
  uint8_t meshGwId;     // 0 = the only gateway (1.2 behaviour); 1-4 = gateway number when several share the mesh
  uint8_t meshPrio;     // 1-9, lower preferred by points (numbered gateway; announced)
  uint8_t meshSelect;   // MESH_SEL_AUTO 0, 1-4 = prefer that gateway, MESH_SEL_OFF 255 (mesh point)
  uint16_t meshFailbackS;   // 0-3600; 0 = never move back automatically (mesh point)
};

struct UsbCfg {
  UsbMode mode;
  bool offerGateway;    // DHCP hands out the router as default gateway (off = USB host keeps its own internet)
  LanCfg lan;
  // "wan" mode: the USB host itself (the uplink's gateway, from our own uplink address) may open
  // the web UI and the API, without sys.remote_admin (webui.cpp allowedSource)
  bool wanAdmin;
};

// Optional LoRa module (lora.cpp, Waveshare Core2021-HF-M / Semtech LR2021). Off by default.
// One radio, one job at a time (lora.mode):
//   ping      LoRa, HaLowRouter's own packets: detection and a range test between two units
//   link      FLRC backup link: authenticated beacons and remote commands between HaLowRouters
//   meshcore  a MeshCore repeater (lora_mesh.cpp), optionally bridged to other units over the network
enum LoraMode : uint8_t { LORA_PING = 0, LORA_LINK, LORA_MESHCORE };
// lora.link.modem: auto = FLRC on a chip that has it (LR2021), else LoRa. Every unit of one link must end up on the same one.
enum LoraLinkModem : uint8_t { LINK_MODEM_AUTO = 0, LINK_MODEM_FLRC, LINK_MODEM_LORA };
struct LoraCfg {
  bool enabled;
  LoraMode mode;
  uint32_t freqKhz;     // ping / link: 0 = auto (from the HaLow region, away from the HaLow channel)
  int8_t txDbm;         // -9..22, capped by the region
  uint8_t sf;           // ping: 5-12
  uint16_t bwKhz;       // ping: 125 / 250 / 500
  uint8_t cr;           // ping: 5-8 (4/5 .. 4/8)
  uint8_t syncWord;     // ping: 0x12 private (default), 0x34 is LoRaWAN public
  uint8_t spiMhz;       // 1-16
  uint8_t irqDio;       // LR2021 DIO used as IRQ: 7, 8 or 11 (module default 11); SX1262: always DIO1
  int8_t pinNss, pinRst, pinBusy, pinIrq, pinSck, pinMosi, pinMiso;   // RC32: SCK/MOSI/MISO = Ethernet's while Ethernet is on
                                                                      // XIAO: = the HaLow module's SPI bus (7/9/8)
  int8_t pinRxen;       // RF switch RX enable (SX1262 modules such as the Wio-SX1262), -1 = none
  // link
  uint8_t linkModem;    // LoraLinkModem: FLRC (LR2021 only) or LoRa (lora.sf / bw_khz / cr)
  uint16_t flrcKbps;    // 260, 325, 520, 650, 1040, 1300, 2080, 2600
  char linkKey[33];     // shared secret; empty = derived from the HaLow SSID and password
  uint16_t beaconS;     // beacon interval, 5-600 s
  bool linkCmds;        // carry out authenticated commands from other units (reboot, HaLow reconnect)
  // meshcore (0 = the region's MeshCore preset for that field)
  uint32_t mcFreqKhz;
  uint32_t mcBwHz;      // 62500, 125000, 250000, 500000
  uint8_t mcSf;         // 5-12
  uint8_t mcCr;         // 5-8
  bool mcBridge;        // also carry MeshCore packets to / from other HaLowRouters over the network (UDP)
  uint8_t mcAdvertH;    // flood advert interval in hours, 0 = only at boot
  char mcName[24];      // advertised name, empty = hostname
};

// Optional GPS / GNSS receiver (gps.cpp): NMEA over UART1. On by default on the RC32: the Heltec
// GPS hat (receiver TX on GPIO 44, power switch GPIO 45 high, as Meshtastic's heltec_rc32 variant);
// off on the XIAO.
struct GpsCfg {
  bool enabled;
  int8_t pinRx;         // the receiver's TX goes to this GPIO; -1 = find it among the free header pins
  int8_t pinTx;         // this GPIO goes to the receiver's RX (needs a fixed pinRx), -1 = none: receive only
  int8_t pinEn;         // the receiver's power switch, -1 = none (always powered)
  bool enHigh;          // pinEn level that powers the receiver
  uint32_t baud;        // 0 = find it; else 4800-460800
  bool setClock;        // set the clock from GPS time while NTP has not set it
};

// Optional battery monitor (battery.cpp): a single Li-ion cell through a divider on an ADC pin.
struct BatteryCfg {
  int8_t pin;           // ADC GPIO, -1 = none
  uint16_t dividerX100; // battery voltage / pin voltage x 100 (200 = two equal resistors)
  int8_t ctrlPin;       // switches the divider on while measuring, -1 = none (always on)
  bool ctrlHigh;        // ctrlPin level that switches it on
};

// Optional TFT status display (display.cpp): the Heltec RS-T108 (1.08" 128x220 NV3001B, SPI) on the
// RC32 header. Its pins overlap the W5500 hat's and the LoRa module's, so it runs only while those are off.
static const int MAX_DISPLAY_PAGES = 8;
static const int MAX_DISPLAY_ITEMS = 16;
struct DisplayPage {
  char title[16];       // shown in the title bar ("" = the hostname)
  uint8_t size;         // text size 1-3 (1 = 36 x 13 characters, 2 = 18 x 6, 3 = 12 x 4)
  bool labels;          // a short label in front of each value
  uint8_t n;            // items on this page
  uint8_t items[MAX_DISPLAY_ITEMS];   // display.cpp's item catalog (saved by name)
};
struct DisplayCfg {
  bool enabled;
  bool flip;            // turn the picture 180 degrees (header on the other side)
  uint8_t brightness;   // backlight 1-100 %
  uint16_t sleepS;      // backlight off after this many seconds without a BOOT-button press, 0 = always on
  uint8_t pageS;        // turn to the next page every N seconds, 0 = only with the BOOT button
  uint8_t refreshS;     // redraw the page every N seconds (2-60)
  uint8_t spiMhz;       // 1-40
  int8_t pinSck, pinMosi, pinCs, pinDc, pinRst, pinEn, pinBl;   // pinEn (panel power, active low) / pinRst may be -1
  uint8_t pageCount;    // 1-MAX_DISPLAY_PAGES
  DisplayPage pages[MAX_DISPLAY_PAGES];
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
  bool autoUpdate;      // install new stable releases from GitHub by itself (fwupdate.cpp)
  uint8_t updateHour;   // ... at a random minute of this local hour (0-23)
  bool mgmtParentPair;  // signed management: the parent may pair this unit from the uplink side (mgmt.h)
  // sys.remote_admin_from (1.10): remote admin only from these CIDRs; none = from everywhere
  uint8_t raFromN;
  uint32_t raFromNet[MAX_REMOTE_FROM];   // network order, host bits clear
  uint8_t raFromBits[MAX_REMOTE_FROM];   // prefix length 0-32
};

struct RouterConfig {
  SysCfg sys;
  WanCfg wan;
  UplinkCfg ul;
  EthCfg eth;
  WifiCfg wifi;
  HalowCfg halow;
  UsbCfg usb;
  LoraCfg lora;
  GpsCfg gps;
  BatteryCfg battery;
  DisplayCfg display;
  PortForward pf[MAX_PORT_FORWARDS];
  uint8_t pfCount;
};

extern RouterConfig cfg;

void configDefaults(RouterConfig &c);
// This unit's default USB LAN subnet 192.168.N.0/24: N = 170 + FNV-1a-32(factory MAC) % 80 (170..249)
uint8_t configUsbThirdForMac(const uint8_t mac[6]);
uint8_t configUsbDefaultThird();         // N for this unit's factory MAC (ESP_MAC_WIFI_STA)
IPAddress configUsbDefaultIp();          // 192.168.N.1
bool configLoad();                       // load from NVS (defaults if absent/corrupt)
bool configSave();                       // write the running cfg to NVS
void configErase();                      // factory reset
// includeSecrets false (GET /api/config, the console's `config`): every secret is "" and
// halow.pass_set, wifi.ap_pass_set, wifi.sta_pass_set and lora.link.key_set say whether one is set;
// halow.open, wifi.ap_open and wifi.sta_open are in both forms. true: the stored form (NVS, exports).
String configToJson(bool includeSecrets);
String configToJson(const RouterConfig &c, bool includeSecrets);
// Parse JSON on top of `base`, validate, and on success store it in `out`. posted: a user's
// change on top of the running config (web POST, serial `config set`), not a stored config. In a
// posted document a secret given as "" is unchanged; open networks are halow.open / wifi.ap_open /
// wifi.sta_open true, and lora.link.key_clear true clears the LoRa link key.
bool configParse(const char *json, const RouterConfig &base, RouterConfig &out, String &err, bool posted = false);
// Parse + validate on top of the saved config (the running one unless a restart is pending) and
// save to flash WITHOUT touching the running cfg (applied at the next boot). Exception: when the
// only change is one that applies without a restart (halow.ap_isolate, wifi.blocked,
// sys.auto_update, sys.update_hour), it is copied into the running cfg too and *live is set (callers then skip the
// reboot). prevBlob: the saved blob this write replaced ("" = none: factory defaults). A save that
// would not fit in NVS is refused before anything is written.
bool configSaveJson(const char *json, String &err, bool *live = nullptr, String *prevBlob = nullptr);
// The same parse and validation as configSaveJson, but nothing is saved or changed (serial
// `config check`, POST /api/config/check). warnings: notes on a valid config.
bool configCheckJson(const char *json, String &err, String *warnings = nullptr);
// ---- the saved config (signed management, docs/MGMT.md §8) ----
const char *configSavedRev();               // rev: 16 hex digits naming the saved config
bool configReadBlob(String &out);           // the saved NVS blob (false and "" when none)
bool configWriteBlob(const String &blob);   // a blob back to NVS as is ("" removes it: defaults)
bool configLoadSaved(RouterConfig &out, String &err);   // the saved config, parsed like at boot
bool configRestartPending();                // saved != running (apply=0, or the reboot is due)
void configCopyLive(RouterConfig &to, const RouterConfig &from);   // the settings that apply without a restart
void configNoteRunning();                   // the running config is the saved one now (a live change)
// Parse into the running cfg (boot time only, before anything reads it).
bool configFromJson(const char *json, String &err);
// The configured primary: the first configured uplink in wan.order (WAN_NONE if none).
// Which uplink is active or present at runtime is netmgr's business.
WanIf configWanIf(const RouterConfig &c);
bool configIsUplink(const RouterConfig &c, WanIf w);       // interface is in a client role
int configUplinks(const RouterConfig &c, WanIf *out = nullptr);   // configured uplinks in wan.order (out[WAN_IF_COUNT])
int configMaxUplinks();                                    // 1 on the Morse backend, else WAN_IF_COUNT
bool configInetProbeOn(const RouterConfig &c);             // wan.inet_probe with AUTO resolved
WanCfg configUplinkWan(const RouterConfig &c, WanIf w);    // IPAddress view of ul.ifs[wanIdx(w)]
void ulFromWan(UlAddr &a, const WanCfg &w);
void ulToWan(WanCfg &w, const UlAddr &a);
const char *wanIfName(WanIf w);                            // "eth" / "wifi" / "halow" / "usb" / "none"
bool wanIfFrom(const char *s, WanIf &out);                 // case-insensitive
const char *wanIfLabel(WanIf w);                           // "Ethernet" / "Wi-Fi client" / "HaLow client" / "USB host (phone)"
bool configParseMac(const char *s, uint8_t out[6]);   // strict "AA:BB:CC:DD:EE:FF", unicast
int configHalowBases(const RouterConfig &c);          // BSSIDs listed in halow.bases
bool configHalowDefaultCreds(const RouterConfig &c);  // the HaLow SSID or password is the factory one
// peer (network order) may use remote admin: sys.remote_admin_from is empty or lists a CIDR holding it
bool configRemoteAdminFrom(const RouterConfig &c, uint32_t peer);
// The shortest WAN watchdog (minutes) other than off that a HaLow client with BASEs listed may
// use: max(5, ceil((fail_s + 110) / 60)), because a move between BASEs can take that long
int configBaseWdMinMinutes(const RouterConfig &c);
// Several gateways on one mesh (F3): their announcements go to UDP MESHGW_PORT
#define MESHGW_PORT 5357
enum : uint8_t { MESH_SEL_AUTO = 0, MESH_SEL_OFF = 255 };
int configMeshGwMax();                               // gateways one mesh may number: 0 on the Morse backend, else 4
bool configMeshGwNumbered(const RouterConfig &c);    // a mesh gateway with a number (halow.mesh_gw_id 1-4)
bool configMeshPointFollows(const RouterConfig &c);  // a mesh point that follows the numbered gateways (mesh_select not off)
bool configMeshUses5357(const RouterConfig &c);      // numbered gateway or following point: UDP 5357 is the router's
void configMeshSlice(uint8_t k, uint8_t &lo, uint8_t &hi);   // gateway k's DHCP pool share: .lo-.hi, lo = 100+25(k-1)
// Non-empty when the saved config could not be used as-is at boot (shown in the UI)
extern String configWarning;

const char *halowModeName(HalowMode m);
const char *wifiModeName(WifiMode m);
const char *ethModeName(EthMode m);
const char *ethChipName(EthChip c);
const char *usbModeName(UsbMode m);
const char *loraModeName(LoraMode m);

// What this firmware / board supports (board.h): validation, defaults and the
// "caps" object in /api/status all use these.
bool configHalowModeAllowed(HalowMode m);          // Morse backend: off / sta only
bool configUsbModeAllowed(UsbMode m);              // Morse backend (XIAO, rc32-morse): no "wan" (one uplink only)
const char *const *configBoardRegions(int &n);     // XIAO: US/CA/AU; nullptr = any region
bool configBoardHasWifi();                         // false on the XIAO (2.4 GHz radio kept off)
bool configBoardHasEth();                          // false on the XIAO
