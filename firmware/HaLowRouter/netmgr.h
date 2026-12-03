// Brings up Ethernet (W5500/W5100), 2.4 GHz Wi-Fi, HaLow and the optional USB
// network adapter (usbnet.cpp) according to cfg, and
// does the router work between them: default route, NAPT, DHCP servers,
// port forwards, lease tracking and status reporting.
#pragma once
#include <Arduino.h>
#include "config.h"

void netBegin();
void netLoop();

bool netWanUp();
IPAddress netWanIp();
IPAddress netUpstreamDns(uint8_t idx);   // upstream DNS the router forwards to

// Address classification (used by the DNS proxy and the admin access check)
bool netIsLanAddress(IPAddress addr);
bool netIsWanAddress(IPAddress addr);
bool netIsLanClient(IPAddress peer);   // peer is a host in one of our LAN subnets

// Interface lookups for the client registry (clients.cpp)
struct netif;
int netLanOfNetif(const struct netif *n);   // LAN index (ClientIf) of an active LAN netif, -1 otherwise
bool netIsWanNetif(const struct netif *n);
bool netLanUp(int lan);                     // LAN interface configured, started and addressed
uint32_t netWanGateway();                   // WAN gateway (network order), 0 while the WAN is down
bool netWanMac(uint8_t mac[6]);             // MAC address of the WAN interface

// USB network adapter (usbnet.cpp): host attached / gone
void netUsbLinkChanged(bool up);

String netStatusJson();     // live status for the dashboard
String netHalowScanJson();  // blocking HaLow scan
String netWifiScanJson();   // blocking 2.4 GHz scan
String netChannelsJson(const char *region);  // S1G channels from the regulatory DB
