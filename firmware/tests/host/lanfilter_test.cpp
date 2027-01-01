// Networks kept apart (HaLowRouter/lanfilter.h): what an isolated LAN reaches.
#include "lanfilter.h"
#include <cstdio>
#include <cstring>

static int bad = 0, count = 0;
static uint32_t ip(int a, int b, int c, int d) { return (uint32_t)a | b << 8 | c << 16 | (uint32_t)d << 24; }

// A packet: proto, destination port, TCP flags, fragment offset (8-byte units), header words, bytes there
struct Pkt { uint8_t b[76]; size_t n; };
static Pkt pkt(int proto, int dport = 0, int flags = 0, int off = 0, int words = 5, size_t n = 76) {
  Pkt p{};
  p.n = n;
  p.b[0] = (uint8_t)(0x40 | words);
  p.b[6] = (uint8_t)(off >> 8 & 0x1F);
  p.b[7] = (uint8_t)off;
  p.b[9] = (uint8_t)proto;
  p.b[words * 4 + 2] = (uint8_t)(dport >> 8);
  p.b[words * 4 + 3] = (uint8_t)dport;
  if (words * 4 + 13 < 76) p.b[words * 4 + 13] = (uint8_t)flags;
  return p;
}
static void want(const char *what, bool got, bool exp) {
  count++;
  if (got == exp) return;
  bad++;
  printf("FAIL %s: %s\n", what, got ? "dropped" : "passed");
}

int main() {
  enum { UDP = 17, TCP = 6, ICMP = 1, IGMP = 2, SYN = 2, ACK = 16, RST = 4 };
  // eth off (the same subnet as wifi: must not matter), wifi isolated, halow open, usb open
  LanNet l[4] = {{false, true, ip(10, 192, 10, 1), ip(255, 255, 255, 0)}, {true, true, ip(10, 192, 10, 1), ip(255, 255, 255, 192)},
                 {true, false, ip(10, 192, 9, 1), ip(255, 255, 255, 0)}, {true, false, ip(192, 168, 200, 1), ip(255, 255, 255, 0)}};
  auto fwd = [&](int in, uint32_t dst) { Pkt p = pkt(TCP, 80, SYN); return lanFilterDrop(l, 4, in, false, dst, p.b, p.n, 0); };
  want("isolated -> internet", fwd(1, ip(1, 1, 1, 1)), false);
  want("isolated -> the uplink's own net (the P4)", fwd(1, ip(10, 48, 1, 1)), false);
  want("isolated -> HaLow LAN", fwd(1, ip(10, 192, 9, 20)), true);
  want("isolated -> USB LAN", fwd(1, ip(192, 168, 200, 2)), true);
  want("isolated -> a neighbour's /26 outside its own", fwd(1, ip(10, 192, 10, 70)), false);
  want("isolated -> its own LAN", fwd(1, ip(10, 192, 10, 20)), false);
  want("HaLow -> isolated", fwd(2, ip(10, 192, 10, 20)), true);
  want("HaLow -> USB LAN", fwd(2, ip(192, 168, 200, 2)), false);
  want("HaLow -> internet", fwd(2, ip(1, 1, 1, 1)), false);

  auto own = [&](int in, Pkt p, int keep = 0) { return lanFilterDrop(l, 4, in, true, 0, p.b, p.n, (uint16_t)keep); };
  want("DHCP", own(1, pkt(UDP, 67)), false);
  want("DNS", own(1, pkt(UDP, 53)), false);
  want("DNS over TCP", own(1, pkt(TCP, 53, SYN)), false);
  want("ping", own(1, pkt(ICMP)), false);
  want("web page", own(1, pkt(TCP, 80, SYN)), true);
  want("web page, header with options", own(1, pkt(TCP, 80, SYN, 0, 15)), true);
  want("DNS, header with options", own(1, pkt(UDP, 53, 0, 0, 15)), false);
  want("odd SYN flags", own(1, pkt(TCP, 80, SYN | 0x08)), true);
  want("the answer to a connection of ours", own(1, pkt(TCP, 50000, SYN | ACK)), false);
  want("data on a connection of ours", own(1, pkt(TCP, 50000, ACK)), false);
  want("reset", own(1, pkt(TCP, 50000, RST)), false);
  want("the answer to a UDP socket of ours", own(1, pkt(UDP, 0xC001)), false);
  want("client sharing", own(1, pkt(UDP, 5356)), true);
  want("mDNS", own(1, pkt(UDP, 5353)), true);
  want("IGMP", own(1, pkt(IGMP)), true);
  want("mesh announcement, not a mesh gateway", own(1, pkt(UDP, 5357)), true);
  want("mesh announcement on a mesh gateway", own(1, pkt(UDP, 5357), 5357), false);
  want("a later fragment", own(1, pkt(UDP, 53, 0, 185)), true);
  want("a cut header", own(1, pkt(UDP, 53, 0, 0, 5, 22)), true);
  want("a cut TCP header", own(1, pkt(TCP, 80, SYN, 0, 5, 30)), true);
  want("web page from a LAN that is not isolated", own(2, pkt(TCP, 80, SYN)), false);

  // what the NAT takes from a LAN: the sources of that LAN only
  auto src = [&](uint32_t s, uint32_t r, uint32_t m) { return !lanSourceOk(s, r, m); };
  const uint32_t R = ip(10, 192, 10, 1), M26 = ip(255, 255, 255, 192);
  want("a device of the LAN", src(ip(10, 192, 10, 20), R, M26), false);
  want("the first and the last address", src(ip(10, 192, 10, 2), R, M26) || src(ip(10, 192, 10, 62), R, M26), false);
  want("the source of a device in another LAN", src(ip(10, 192, 9, 20), R, M26), true);
  want("just outside the mask", src(ip(10, 192, 10, 64), R, M26), true);
  want("an outside address", src(ip(203, 0, 113, 9), R, M26), true);
  want("the router's own address", src(R, R, M26), true);
  want("the network's address", src(ip(10, 192, 10, 0), R, M26), true);
  want("the broadcast address", src(ip(10, 192, 10, 63), R, M26), true);
  want("0.0.0.0", src(0, R, M26), true);
  want("a big LAN", src(ip(172, 16, 255, 0), ip(172, 16, 0, 1), ip(255, 240, 0, 0)), false);
  printf("%s: %d/%d checks\n", bad ? "FAILED" : "ok", count - bad, count);
  return bad != 0;
}
