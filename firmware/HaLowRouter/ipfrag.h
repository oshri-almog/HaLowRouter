// IPv4 fragment reassembly in front of lwIP.
//
// The prebuilt ESP-IDF lwIP is built without IP_REASSEMBLY, so it drops every
// fragment addressed to the router, and its NAPT cannot translate fragments
// (only the first one carries the ports). Fragmented IPv4 datagrams (UDP larger
// than one frame, big pings) therefore died at the router on every LAN.
//
// The link flag -Wl,--wrap=ip4_input puts __wrap_ip4_input (ipfrag.cpp) between
// lwIP's ethernet_input / ip_input and the real ip4_input: fragments are
// collected per (src, dst, id, protocol) and the whole datagram is handed on,
// like Linux defragments before NAT. NAPT then sees ports on one datagram, and
// lwIP's own IP_FRAG splits it again when it leaves through a smaller MTU.
#pragma once
#include <stdint.h>

struct cJSON;

void ipfragJson(cJSON *obj);   // fills the status "ipfrag" object
bool ipfragActive();           // the wrap ran at least once (link flag in effect)
