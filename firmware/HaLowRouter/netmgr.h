// Brings up Ethernet (W5500), 2.4 GHz Wi-Fi and HaLow according to cfg, and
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

String netStatusJson();     // live status for the dashboard
String netHalowScanJson();  // blocking HaLow scan
String netWifiScanJson();   // blocking 2.4 GHz scan
String netChannelsJson(const char *region);  // S1G channels from the regulatory DB
