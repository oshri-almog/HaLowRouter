// Port forwarding implemented as a TCP/UDP relay on the lwIP raw API.
//
// The lwIP build inside the Heltec core has NAPT but not its port-mapping
// table (ip_portmap_*), so inbound forwards are proxied instead: the router
// listens on the external port and opens its own connection to the LAN host.
// Effect for clients is the same, except the LAN host sees the router's LAN
// address as the source.
#pragma once
#include <Arduino.h>

void portFwdBegin();
String portFwdStatusJson();   // per-rule listening state + active sessions
