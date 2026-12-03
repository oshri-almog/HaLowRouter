// Stable DHCP addresses across restarts.
//
// ESP-IDF's DHCP server (used by every LAN here: ETH/USB dhcps_new(), the Wi-Fi AP's
// esp_netif server and the HaLow library's server) keeps its leases in RAM only and
// hands out addresses in order. After a restart a device usually gets a different
// address, which breaks port forwards to it. This module remembers the last address
// each device was given (NVS, namespace "router", key "leases"; cleared by a factory
// reset) and gives it back:
//  - when a server starts, the remembered addresses of its LAN are reserved (at most
//    half its pool);
//  - a device the server does not know gets its remembered address, if free; otherwise
//    the address it asks for (INIT-REBOOT / renewal, or a DISCOVER with option 50), if it
//    is in the pool, free and not remembered for another device;
//  - an address a device declines (DHCPDECLINE) is forgotten and not handed out for 10 min.
// It works through the DHCP receive hook in clients.cpp and edits the server's lease
// list directly (layout checked at runtime against the PCB; a server that does not
// match is left alone).
#pragma once
#include <stdint.h>

struct udp_pcb;

void dhcpKeepBegin();   // setup(), after configLoad(): load the saved table
void dhcpKeepLoop();    // loop(): write changes to flash (rate-limited)
void dhcpKeepForget();  // factory reset (configErase()): drop the table and stop saving until the restart

// tcpip thread only (the DHCP hook in clients.cpp):
void dhcpKeepServerHooked(void *arg, struct udp_pcb *pcb);   // a server PCB was just hooked
// Before the server sees a DISCOVER (1), REQUEST (3) or DECLINE (4); reqIp / ciaddr in network order (0 = none).
void dhcpKeepBefore(void *arg, struct udp_pcb *pcb, const uint8_t mac[6], int type, uint32_t reqIp, uint32_t ciaddr);
// After the server handled a REQUEST: remember what it gave.
void dhcpKeepAfter(void *arg, struct udp_pcb *pcb, const uint8_t mac[6], int type);
