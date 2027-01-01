// Brings up Ethernet (W5500/W5100), 2.4 GHz Wi-Fi, HaLow and the optional USB
// network adapter (usbnet.cpp) according to cfg, and
// does the router work between them: default route, NAPT, DHCP servers,
// port forwards, lease tracking and status reporting.
#pragma once
#include <Arduino.h>
#include "config.h"

void netBegin();
void netLoop();
class SPIClass;
SPIClass &netEthSpi();   // the SPI3 bus (Ethernet chip, and the optional LoRa module beside it)
bool netEthW5100();      // Ethernet runs a W5100 (it never releases MISO: nothing else can share SPI3)

bool netWanUp();
IPAddress netWanIp();
IPAddress netUpstreamDns(uint8_t idx);   // upstream DNS the router forwards to (the active uplink's)
// Upstream DNS of uplink u (wanIdx(), -1 none). While one uplink is in use, u must be the
// active one: the DHCP servers learned then are that uplink's only.
IPAddress netUpstreamDnsFor(int u, uint8_t idx);
IPAddress netUpstreamDnsT(uint8_t idx);  // tcpip: of g_ulActive, the active uplink of the last routing pass

// Address classification (used by the DNS proxy and the admin access check)
bool netIsLanAddress(IPAddress addr);
bool netIsWanAddress(IPAddress addr);
bool netIsHalowUplinkAddress(IPAddress addr);   // the HaLow uplink's own address (station / mesh point)
bool netIsLanClient(IPAddress peer);   // peer is a host in one of our LAN subnets
// usb.mode "wan" with usb.wan_admin: local is our USB uplink address and peer its gateway (the
// USB host itself), so admin is allowed without sys.remote_admin (webui.cpp)
bool netUsbWanAdminPeer(IPAddress local, IPAddress peer);
bool netInLanSubnet(uint32_t addr);    // addr (network order) is inside an active LAN's subnet

// Interface lookups for the client registry (clients.cpp)
struct netif;
int netLanOfNetif(const struct netif *n);   // LAN index (ClientIf) of an active LAN netif, -1 otherwise
bool netIsWanNetif(const struct netif *n);
bool netLanUp(int lan);                     // LAN interface configured, started and addressed
struct netif *netLanNetif(int lan);         // tcpip (link probes): that active LAN's netif, nullptr if none
uint32_t netWanGateway();                   // WAN gateway (network order), 0 while the WAN is down
bool netWanMac(uint8_t mac[6]);             // MAC address of the WAN interface

// Networks kept apart and refused devices, tcpip thread, for every packet / frame
struct pbuf;
bool netIsolateDrop(const struct netif *inp, const struct pbuf *p);       // *.lan.isolate (lanfilter.h); p = an IPv4 packet
bool netWifiBlockedFrame(const struct netif *inp, const struct pbuf *p);  // wifi.blocked; p = an Ethernet frame
void netWifiKickBlocked();                  // any task: disconnect the blocked devices that are connected

// Uplinks (uplinks.cpp, uplink_wrap.cpp). The WAN functions above follow the active uplink.
struct netif *netUplinkNetif(WanIf w);      // that interface's uplink netif, nullptr if not started
bool netUplinkPresent(WanIf w);             // that interface started (no Ethernet chip: false;
                                            // USB: "wan" mode and USB networking not paused / failed)
bool netUplinkLinked(WanIf w);              // connected with an address (netWanUp() per uplink)
bool netIsUplinkNetifT(const struct netif *n);   // tcpip: n is a configured uplink's netif (g_ulNif)
void netSetActiveWan(WanIf w);              // loop task: the uplink routing and the WAN functions use
WanIf netActiveWan();
// loop task: this unit's own reading of its parent over the active uplink, in dBm (-127..-1):
// the HaLow station's RSSI of its AP, a mesh point's RSSI of gwMac (the gateway's ARP entry, a
// direct peer only; nullptr = unknown), the Wi-Fi client's RSSI. 0 = unknown, or a wired uplink.
int8_t netUplinkRssi(const uint8_t *gwMac);
void netApplyRoutingCbThunk(void *);        // tcpip: one routing pass (default route, NAPT, DNS)
void netScheduleRouting();                  // any task but tcpip: a routing pass soon (never blocks)
void netCountCbFail();                      // a tcpip post that failed and is retried (routing.cb_fail)
String netUplinkStatusJson();               // the status's wan, uplinks and routing (serial `uplink`)

// Several uplinks (uplinks.cpp, loop task). A parked Wi-Fi client stays disconnected and is
// not retried while any reason is set (the AP keeps running in apsta); a parked Ethernet
// uplink keeps its address but its lwIP link is held down, so no route uses it.
enum : uint8_t { BLOCK_COLD = 1, BLOCK_FAULT = 2, BLOCK_REFUSED = 4 };
void netWifiBlock(uint8_t reason, bool on);
uint8_t netWifiBlocked();                   // any task: the BLOCK_* reasons set
String netWifiStaReason();                  // why the Wi-Fi client is not connected ("" if not known)
enum : uint8_t { PARK_DEAD = 1, PARK_FAULT = 2 };   // a W5100 without frames, a link test fault
void netEthPark(uint8_t reason, bool on);
void netUsbPark(bool on);                   // the USB uplink's lwIP link held down (a link test fault)
bool netParkedByUs(WanIf w);                // any task: its link is down only because we parked it
void netHalowHold(bool hold);               // Heltec backend: the HaLow station off for a link test fault
// The LAN (LanIdx, -1 none) whose subnet overlaps ip/mask (network order), and its label
// ("Wi-Fi AP LAN", "" for -1)
int netLanOverlap(uint32_t ip, uint32_t mask);
const char *netLanLabel(int lan);

// USB network adapter (usbnet.cpp): host attached / gone ("lan": our DHCP server; "wan": the uplink)
void netUsbLinkChanged(bool up);

// Restart the router, recording why (status sys.last_restart after the restart)
enum RestartCause : uint8_t { RST_NONE, RST_HALOW_WD, RST_WAN_WD, RST_CONFIG, RST_REBOOT, RST_FACTORY, RST_OTA, RST_DFU, RST_MESH_REPEER,
                              RST_HALOW_DOWN, RST_CONFIG_REVERT, RST_FW_ROLLBACK, RST_LOOP_STUCK, RST_HALOW_ASSERT,
                              RST_UNRECORDED, RST_COUNT };
void netRestart(uint8_t cause);
void netRestartRecord(uint8_t cause);   // the record only, right before a restart made elsewhere (usbnet)
// the same with where it happened (the loop watchdog's module, loopwd.h: sys.last_restart.where)
void netRestartRecordWhere(uint8_t cause, uint8_t where);
uint8_t netLastRestartCause();          // the record this boot started from (RST_NONE: none)

// HaLow station driver calls for the BASE selector (basesel.cpp), loop task: made directly on
// Heltec, queued to the halow task on Morse. true = accepted (applied or queued).
bool netHalowRunning();                          // the station runs (Morse: the backend is RUNNING)
bool netHalowApServing();                        // a HaLow AP / mesh gateway is up (firmware verify)
bool netHalowRetarget(const uint8_t b[6]);       // pin the station to b (false: nothing changed)
bool netHalowSelScan();                          // claim and start (or queue) a directed selector scan
bool netHalowReassociate(const char *why, bool fromSelector);   // counted in halow.wd.reassocs
uint32_t netHalowQueueDrops();                   // Morse event queue drops (0 on Heltec)

String netStatusJson();     // live status for the dashboard
void *netStatusTree();      // the same as a cJSON tree (the caller frees it with cJSON_Delete)
String netHalowScanJson();  // blocking HaLow scan
// Non-blocking HaLow scan (GET /api/scan/halow?async=1): start = claim and start a web scan
// (STA mode), else the latest scan's state and results. code: the HTTP status (409 = refused
// for now, with "error")
String netHalowScanAsyncJson(bool start, int &code);
String netWifiScanJson();   // blocking 2.4 GHz scan
String netChannelsJson(const char *region);  // S1G channels from the regulatory DB
