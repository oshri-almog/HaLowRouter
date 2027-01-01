// Networks kept apart (*.lan.isolate): what a packet that came in on a LAN may do. Plain C++ without
// lwIP, tested on the PC (tests/host/lanfilter_test.cpp); netmgr.cpp netIsolateDrop feeds it.
//
// An isolated LAN reaches the uplink and nothing else: a packet to another LAN of this router is
// dropped, one from another LAN into it too, and of the router itself it gets DHCP, DNS and ping.
// What answers the router still passes: a port forward's TCP relay, the management tunnel and the link
// probes open connections into the LAN. Devices of the same LAN are not kept from each other here
// (their frames do not pass the IP layer): that is halow.ap_isolate, and not possible on Wi-Fi.
#pragma once
#include <stddef.h>
#include <stdint.h>

struct LanNet {
  bool active, isolate;
  uint32_t ip, mask;   // network order
};

// The router's own sockets use local ports from here (lwIP's UDP_LOCAL_PORT_RANGE_START)
#define LANFILTER_EPHEMERAL 0xC000

// Is src the address of a device of a LAN (the router's address and the mask there)? The NAT (udpnat.cpp) takes packets
// with such a source only. With any other one, a device could open a port of a device in another LAN, or of the router,
// to an outside host: the NAT makes the way back for the source address that the packet names. The router has no routes into
// a LAN but its own subnet, so an answer to another source could not come back anyway (but for a device that is in two LANs
// and sends with one's address over the other).
static inline bool lanSourceOk(uint32_t src, uint32_t ip, uint32_t mask) {
  return ((src ^ ip) & mask) == 0 && src != ip && (src & ~mask) != 0 && (src | mask) != 0xFFFFFFFFu;   // not the network, the broadcast
}

// A packet from an isolated LAN to the router itself: h = the IPv4 header and what follows, n bytes of it.
// keepUdp: one more UDP port the router needs there (the mesh gateways' announcements), 0 = none
static inline bool lanFilterOwnOk(const uint8_t *h, size_t n, uint16_t keepUdp) {
  size_t hl = (size_t)(h[0] & 15) * 4;
  if (((h[6] & 0x1F) << 8 | h[7]) != 0) return false;   // a later fragment: lwIP could not use it
  if (h[9] == 1) return true;                          // ICMP: ping, and the answers to our own
  if (n < hl + 4) return false;
  uint16_t port = (uint16_t)(h[hl + 2] << 8 | h[hl + 3]);
  if (h[9] == 17) return port == 53 || port == 67 || port >= LANFILTER_EPHEMERAL || (keepUdp && port == keepUdp);
  if (h[9] == 6) return port == 53 || (n >= hl + 14 && (h[hl + 13] & 0x12) != 0x02);   // no new connection (SYN without ACK)
  return false;
}

// true: drop it. in: the LAN it came in on. own: addressed to the router (one of its addresses, a broadcast or multicast)
static inline bool lanFilterDrop(const LanNet *l, int lans, int in, bool own, uint32_t dst, const uint8_t *h, size_t n,
                                 uint16_t keepUdp) {
  if (own) return l[in].isolate && !lanFilterOwnOk(h, n, keepUdp);
  for (int i = 0; i < lans; i++)
    if (i != in && l[i].active && ((dst ^ l[i].ip) & l[i].mask) == 0) return l[in].isolate || l[i].isolate;
  return false;
}
