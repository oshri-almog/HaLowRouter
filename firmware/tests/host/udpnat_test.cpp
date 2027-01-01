// The NAT for UDP (HaLowRouter/udpnat.h). Addresses are from the documentation ranges (RFC 5737) and 10.0.0.0/8.
#include "udpnat.h"
#include "lanfilter.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <set>
#include <tuple>
#include <vector>

static int bad = 0, count = 0;
static void want(const char *what, bool ok) {
  count++;
  if (ok) return;
  bad++;
  printf("FAIL %s\n", what);
}

static uint32_t ip(int a, int b, int c, int d) { return (uint32_t)a | b << 8 | c << 16 | (uint32_t)d << 24; }
static const uint32_t A = ip(10, 1, 0, 20), B = ip(10, 1, 0, 21), WAN = ip(192, 0, 2, 7), WAN2 = ip(198, 51, 100, 9);
static uint32_t host(int n) { return ip(203, 0, 113, n); }

static std::set<uint16_t> local;   // ports of the router's own sockets and port forwards
static bool busy(uint16_t p) { return local.count(p) != 0; }
static std::mt19937 rng(1);
static uint32_t rnd() { return rng(); }

// ---- packets, with checksums made from scratch
static uint16_t sumAll(const uint8_t *b, size_t n, uint32_t s) {
  for (size_t i = 0; i < n; i += 2) s += (uint32_t)b[i] << 8 | (i + 1 < n ? b[i + 1] : 0);
  while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
  return (uint16_t)~s;
}
struct Pkt {
  std::vector<uint8_t> b;
  size_t hl;
  uint32_t src() const { uint32_t v; memcpy(&v, &b[12], 4); return v; }
  uint32_t dst() const { uint32_t v; memcpy(&v, &b[16], 4); return v; }
  uint16_t sport() const { return udpNatGet(&b[hl]); }
  uint16_t dport() const { return udpNatGet(&b[hl + 2]); }
  uint16_t ipSum() const {
    std::vector<uint8_t> h(b.begin(), b.begin() + hl);
    h[10] = h[11] = 0;
    return sumAll(h.data(), hl, 0);
  }
  uint16_t udpSum() const {
    std::vector<uint8_t> u(b.begin() + hl, b.end());
    u[6] = u[7] = 0;
    uint32_t s = 17 + (uint32_t)u.size();
    for (int i = 12; i < 20; i += 2) s += udpNatGet(&b[i]);
    uint16_t c = sumAll(u.data(), u.size(), s);
    return c ? c : 0xFFFF;
  }
  void seal(bool sum = true) {
    udpNatPut(&b[10], ipSum());
    udpNatPut(&b[hl + 6], sum ? udpSum() : 0);
  }
  bool sumsOk(bool sum = true) const {
    return udpNatGet(&b[10]) == ipSum() && udpNatGet(&b[hl + 6]) == (sum ? udpSum() : 0);
  }
};
static Pkt udp(uint32_t src, uint16_t sp, uint32_t dst, uint16_t dp, size_t data = 20, int words = 5, bool sum = true) {
  Pkt p;
  p.hl = words * 4;
  p.b.resize(p.hl + 8 + data);
  for (size_t i = 20; i < p.b.size(); i++) p.b[i] = (uint8_t)rnd();
  p.b[0] = (uint8_t)(0x40 | words);
  p.b[1] = 0;
  udpNatPut(&p.b[2], (uint16_t)p.b.size());
  udpNatPut(&p.b[4], (uint16_t)rnd());
  p.b[6] = p.b[7] = 0;
  p.b[8] = 63;
  p.b[9] = 17;
  memcpy(&p.b[12], &src, 4);
  memcpy(&p.b[16], &dst, 4);
  udpNatPut(&p.b[p.hl], sp);
  udpNatPut(&p.b[p.hl + 2], dp);
  udpNatPut(&p.b[p.hl + 4], (uint16_t)(8 + data));
  p.seal(sum);
  return p;
}

static UdpNat *t;
static void fresh() { udpNatInit(*t, rnd()); local.clear(); }
static UdpNatResult out(Pkt &p, uint32_t now, uint32_t wan = WAN) { return udpNatOut(*t, p.b.data(), p.b.size(), wan, now, busy, rnd); }
static UdpNatResult in(Pkt &p, uint32_t now) { return udpNatIn(*t, p.b.data(), p.b.size(), now); }
// sends one and returns the outer port, 0 = dropped
static uint16_t send(uint32_t src, uint16_t sp, uint32_t dst, uint16_t dp, uint32_t now, uint32_t wan = WAN) {
  Pkt p = udp(src, sp, dst, dp);
  return out(p, now, wan) == UDPNAT_DONE ? p.sport() : 0;
}
// an answer to outer port `op` gets in, to inner address and port
static bool gets(uint32_t from, uint16_t fp, uint16_t op, uint32_t toIp, uint16_t toPort, uint32_t now, uint32_t wan = WAN) {
  Pkt p = udp(from, fp, wan, op);
  return in(p, now) == UDPNAT_DONE && p.dst() == toIp && p.dport() == toPort && p.src() == from && p.sport() == fp && p.sumsOk();
}
static bool stays(uint32_t from, uint16_t fp, uint16_t op, uint32_t now) {   // it is left exactly as it came
  Pkt p = udp(from, fp, WAN, op), q = p;
  return in(p, now) == UDPNAT_PASS && p.b == q.b;
}

// Every list and chain agrees with every other
static bool sound() {
  const UdpNat &n = *t;
  int maps = 0, peers = 0, mFree = 0, pFree = 0, inH = 0, outH = 0, pH = 0, byMap = 0;
  int shareMaps = 0, sharePeers = 0;
  for (int l = 0; l < 2 * UDPNAT_SHARES; l++) {
    int s = l / 2, c = l % 2;
    if (!c) { shareMaps = maps; sharePeers = byMap; }
    uint16_t prev = UDPNAT_NIL;
    for (uint16_t i = n.mapNew[s][c]; i != UDPNAT_NIL; prev = i, i = n.map[i].older) {
      if (++maps > UDPNAT_MAPS || n.map[i].newer != prev || n.map[i].dns != c) return false;
      if (n.map[i].share != s || udpNatShare(n.map[i].inIp) != s) return false;
      if (prev != UDPNAT_NIL && (int32_t)(n.map[prev].last - n.map[i].last) < 0) return false;   // in order of use
      int k = 0;
      uint16_t pp = UDPNAT_NIL;
      for (uint16_t j = n.map[i].peer; j != UDPNAT_NIL; pp = j, j = n.peer[j].mOlder, k++)
        if (k > UDPNAT_MAP_PEERS || n.peer[j].map != i || n.peer[j].mNewer != pp) return false;
      if (k != n.map[i].peers || n.map[i].peerEnd != pp) return false;
      byMap += k;
    }
    if (n.mapOld[s][c] != prev) return false;
    if (c && (n.mapsOf[s] != maps - shareMaps || n.peersOf[s] != byMap - sharePeers)) return false;
  }
  for (int s = 0; s < UDPNAT_SHARES; s++) {
    uint16_t prev = UDPNAT_NIL;
    for (uint16_t i = n.peerNew[s]; i != UDPNAT_NIL; prev = i, i = n.peer[i].older) {
      if (++peers > UDPNAT_PEERS || n.peer[i].newer != prev || n.map[n.peer[i].map].share != s) return false;
      if (prev != UDPNAT_NIL && (int32_t)(n.peer[prev].last - n.peer[i].last) < 0) return false;
    }
    if (n.peerOld[s] != prev) return false;
  }
  for (uint16_t i = n.mapFree; i != UDPNAT_NIL; i = n.map[i].older) if (++mFree > UDPNAT_MAPS) return false;
  for (uint16_t i = n.peerFree; i != UDPNAT_NIL; i = n.peer[i].next) if (++pFree > UDPNAT_PEERS) return false;
  std::set<uint16_t> ports;
  for (uint16_t h : n.inHash) for (uint16_t i = h; i != UDPNAT_NIL; i = n.map[i].inNext) if (++inH > UDPNAT_MAPS) return false;
  for (uint16_t h : n.outHash)
    for (uint16_t i = h; i != UDPNAT_NIL; i = n.map[i].outNext)
      if (++outH > UDPNAT_MAPS || !ports.insert(n.map[i].outPort).second) return false;   // an outer port once
  for (uint16_t h : n.peerHash) for (uint16_t i = h; i != UDPNAT_NIL; i = n.peer[i].next) if (++pH > UDPNAT_PEERS) return false;
  return maps == n.maps && inH == maps && outH == maps && maps + mFree == UDPNAT_MAPS &&
         peers == n.peers && pH == peers && byMap == peers && peers + pFree == UDPNAT_PEERS;
}

static void mapping() {
  fresh();
  uint16_t p = send(A, 41641, host(1), 3478, 1000);
  want("the source port is kept", p == 41641);
  want("the same one to another host", send(A, 41641, host(2), 3478, 1001) == p);
  want("the same one to another port", send(A, 41641, host(2), 9999, 1002) == p);
  want("one mapping", t->maps == 1 && t->created == 1 && t->peers == 2);
  want("another device with the same port gets another one", [&] { uint16_t q = send(B, 41641, host(1), 3478, 1003); return q && q != p; }());
  want("counted", t->moved == 1);
  want("another port of the device is another mapping", send(A, 41642, host(1), 3478, 1004) == 41642 && t->maps == 3);
  Pkt k = udp(A, 41641, host(1), 3478);
  out(k, 1005);
  want("the packet out", k.src() == WAN && k.dst() == host(1) && k.dport() == 3478 && k.sumsOk());
  want("source port 123 and 500 (the library drops them)", send(A, 123, host(3), 123, 1006) == 123 && send(A, 500, host(3), 500, 1006) == 500);
  want("source port 0", send(A, 0, host(3), 9, 1006) >= UDPNAT_PORT_FIRST);
  want("sound", sound());

  // the fault this is for: 27 STUN servers at once out of one socket
  fresh();
  for (int i = 1; i <= 27; i++) send(A, 41641, host(i), 3478, 2000 + i);
  int got = 0;
  for (int i = 1; i <= 27; i++) got += gets(host(i), 3478, 41641, A, 41641, 2100 + i);
  want("27 of 27 answers come back", got == 27 && t->in == 27);
  for (int i = 1; i <= UDPNAT_MAP_PEERS; i++) send(B, 5000, host(i), 3478, 3000 + i);
  got = 0;
  for (int i = 1; i <= UDPNAT_MAP_PEERS; i++) got += gets(host(i), 3478, 5000, B, 5000, 4000);
  want("128 of 128 too", got == UDPNAT_MAP_PEERS);
  send(B, 5000, host(200), 3478, 5000);
  want("the 129th takes the place of the one longest unused",
       t->map[udpNatFindOut(*t, 5000)].peers == UDPNAT_MAP_PEERS && gets(host(200), 1, 5000, B, 5000, 5001) &&
       stays(host(1), 3478, 5000, 5001) && gets(host(2), 3478, 5000, B, 5000, 5001));
  want("the other mapping's stay", gets(host(1), 3478, 41641, A, 41641, 5002));
  want("sound", sound());
}

static void filtering() {
  fresh();
  send(A, 41641, host(1), 3478, 1000);
  want("a stranger is refused", stays(host(9), 3478, 41641, 1001) && t->refused == 1);
  want("the host's other port gets in (a peer behind a symmetric NAT)", gets(host(1), 60001, 41641, A, 41641, 1002));
  want("a port without a mapping stays the router's", stays(host(1), 3478, 5356, 1003) && t->refused == 1);
  want("nothing was learned from inbound packets", t->maps == 1 && t->peers == 1);
  // hole punching: both sides know the other's outer address from a third host and send at about the same time
  want("the peer's packet before ours is dropped", stays(host(50), 12345, 41641, 1010));
  send(A, 41641, host(50), 12345, 1011);
  want("after ours it gets in", gets(host(50), 12345, 41641, A, 41641, 1012));
  // the same host known to two devices: each mapping has its own peers
  send(B, 7000, host(60), 1, 1013);
  want("a peer of one mapping is a stranger to the other", stays(host(60), 1, 41641, 1014) && gets(host(60), 1, 7000, B, 7000, 1014));
}

static void ports() {
  fresh();
  local = {5000, 51820, 8123};   // the router's socket, its tunnel, a UDP port forward
  for (uint16_t p : {5000, 51820, 8123}) {
    uint16_t q = send(A, p, host(1), 1, 10);
    want("a local socket's or port forward's port is not handed out", q && q != p && !local.count(q) && q >= UDPNAT_PORT_FIRST && q < UDPNAT_PORT_FIRST + UDPNAT_PORT_COUNT);
    want("what comes for it stays the router's", stays(host(1), 1, p, 11));
  }
  for (int i = 0; i < UDPNAT_PORT_COUNT; i++) local.insert((uint16_t)(UDPNAT_PORT_FIRST + i));
  want("no free port: dropped and counted", send(A, 5000 + 1, host(1), 1, 12) == 5001 && send(B, 5001, host(1), 1, 12) == 0 && t->noport == 1);
  want("and no mapping left behind", udpNatFindIn(*t, B, 5001) == UDPNAT_NIL && sound());
}

static void timeouts(uint32_t base) {
  fresh();
  const uint32_t T = UDPNAT_IDLE_MS, D = UDPNAT_DNS_IDLE_MS;
  want("RFC 4787: 2 minutes at least", T >= 120000);
  send(A, 1000, host(1), 443, base);
  send(A, 1001, host(2), 53, base);
  send(A, 1002, host(2), 53, base);
  send(A, 1002, host(3), 443, base + 1);   // not only DNS
  want("a DNS answer", gets(host(2), 53, 1001, A, 1001, base + 50));
  want("after 29 s of silence still", gets(host(2), 53, 1001, A, 1001, base + 50 + D - 1));
  udpNatSweep(*t, base + 50 + D - 1 + D);
  want("the DNS mapping goes after 30 s, the others stay", t->maps == 2 && t->expired == 1 && sound());
  want("just before 5 minutes", gets(host(1), 443, 1000, A, 1000, base + T - 1));
  want("another one just after", stays(host(3), 443, 1002, base + 1 + T));
  udpNatSweep(*t, base + 1 + T);
  want("and it is gone", t->maps == 1 && udpNatFindOut(*t, 1002) == UDPNAT_NIL);
  want("what comes in keeps it, too", gets(host(1), 443, 1000, A, 1000, base + 2 * T - 2));
  // an old peer of a mapping that is still in use
  send(A, 1000, host(4), 443, base + 2 * T);
  send(A, 1000, host(4), 443, base + 3 * T - 2);
  want("a host not heard of for 5 minutes is a stranger again", stays(host(1), 443, 1000, base + 3 * T - 2));
  udpNatSweep(*t, base + 3 * T - 2);
  want("also in the table", t->maps == 1 && t->peers == 1 && sound());
  // a packet out after the time-out but before the sweep
  want("a new mapping after the time-out, the same port", send(A, 1000, host(5), 443, base + 5 * T) == 1000 && t->maps == 1 && t->peers == 1);
  want("without the old one's peers", stays(host(4), 443, 1000, base + 5 * T));
  udpNatSweep(*t, base + 7 * T);
  want("empty in the end", t->maps == 0 && t->peers == 0 && sound());
}

static void full() {
  fresh();
  send(A, 41641, host(1), 1, 1000);
  for (int i = 0; i < UDPNAT_MAPS - 1; i++) send(B, (uint16_t)(2000 + i), host(2), 443, 1001 + i);
  want("full", t->maps == UDPNAT_MAPS && t->mapFree == UDPNAT_NIL && t->evicted == 0);
  gets(host(1), 1, 41641, A, 41641, 3000);   // used just now
  send(B, 9000, host(2), 443, 3001);
  want("the oldest goes", t->maps == UDPNAT_MAPS && t->evicted == 1 && udpNatFindOut(*t, 2000) == UDPNAT_NIL &&
       udpNatFindOut(*t, 2001) != UDPNAT_NIL && udpNatFindOut(*t, 41641) != UDPNAT_NIL);
  send(B, 9001, host(2), 53, 4000);          // takes 2001's place
  want("a younger DNS question before an older tunnel", (send(B, 9002, host(2), 443, 20000), udpNatFindOut(*t, 9001) == UDPNAT_NIL) &&
       udpNatFindOut(*t, 2002) != UDPNAT_NIL);
  want("sound", sound());

  // all peers in use: the least recently used of all mappings gives way
  fresh();
  const int M = UDPNAT_PEERS / 100;
  for (int m = 0; m <= M; m++)
    for (int i = 0; i < 100; i++) send(A, (uint16_t)(3000 + m), ip(203, 0, 113, i), 1, (uint32_t)(m * 100 + i));
  want("peers full", t->peers == UDPNAT_PEERS && t->peerFree == UDPNAT_NIL && sound());
  want("the first ones are strangers again, the last ones not", stays(host(0), 1, 3000, 9000) && gets(host(99), 1, (uint16_t)(3000 + M), A, (uint16_t)(3000 + M), 9000));
  want("a mapping without peers works on", send(A, 3000, host(0), 1, 9001) == 3000 && gets(host(0), 1, 3000, A, 3000, 9002) && sound());
}

// A busy device does not push out the others' mappings and hosts
static void shares() {
  const uint32_t C = ip(10, 1, 0, 22);
  // A has a tunnel with a packet every 25 s, B opens `rate` sockets a second, C one now and then
  for (int rate : {21, 100, 500}) {
    fresh();
    uint32_t now = 1000;
    uint16_t sp = 0;
    int lost = 0, lostC = 0;
    for (int k = 0; k < 20; k++) {
      send(A, 41641, host(1), 41641, now);
      send(C, (uint16_t)(6000 + k), host(3), 443, now);
      for (int i = 1; i <= 25 * rate; i++) send(B, (uint16_t)(1024 + sp++ % 60000), host(2), 443, now + (uint32_t)(i * 1000 / rate));
      now += 25000;
      lost += !gets(host(1), 41641, 41641, A, 41641, now);
      uint16_t c = udpNatFindIn(*t, C, (uint16_t)(6000 + k));
      lostC += c == UDPNAT_NIL || !gets(host(3), 443, t->map[c].outPort, C, (uint16_t)(6000 + k), now);
      udpNatSweep(*t, now);
    }
    want("a silent tunnel stays beside a device that opens many sockets", lost == 0 && lostC == 0 && t->evicted > 1000);
    want("sound", sound());
  }
  // hosts: 17 sockets of B with 128 each
  fresh();
  send(A, 41641, host(1), 1, 1);
  for (int s = 0; s < 17; s++)
    for (int i = 0; i < 128; i++) send(B, (uint16_t)(7000 + s), ip(198, 51, 100, i), 1, (uint32_t)(2 + s * 128 + i));
  want("nor its hosts", t->peers == UDPNAT_PEERS && gets(host(1), 1, 41641, A, 41641, 5000) && stays(ip(198, 51, 100, 0), 1, 7000, 5000) && sound());
  want("a new device gets in beside it", send(C, 6000, host(2), 1, 5001) == 6000 && gets(host(2), 1, 6000, C, 6000, 5002) && t->peers == UDPNAT_PEERS && sound());
  // one address alone (a router behind this one) may use the whole table
  fresh();
  for (int i = 0; i < UDPNAT_MAPS; i++) send(A, (uint16_t)(2000 + i), host(i % 200), 443, 10);
  want("a device on its own gets all of it", t->maps == UDPNAT_MAPS && t->evicted == 0);
  // a second one that wants as much gets half
  for (int i = 0; i < 2 * UDPNAT_MAPS; i++) send(B, (uint16_t)(2000 + i), host(1), 443, 20u + i);
  want("two that want all of it share", t->mapsOf[udpNatShare(A)] >= UDPNAT_MAPS / 2 - 1 && t->mapsOf[udpNatShare(B)] >= UDPNAT_MAPS / 2 - 1 && sound());
  std::set<uint8_t> in24;
  for (int i = 0; i < UDPNAT_SHARES; i++) in24.insert(udpNatShare(ip(10, 1, 0, 100 + i)));
  want("neighbours have shares of their own", in24.size() == UDPNAT_SHARES);
}

// The two filters as udpnat.cpp uses them: a device in an isolated LAN names the address of a device in another LAN as
// its source, to open that one's port to an outside host
static void forged() {
  fresh();
  const uint32_t home = ip(10, 1, 0, 1), guests = ip(10, 1, 1, 1), M = ip(255, 255, 255, 0), G = ip(10, 1, 1, 50);
  LanNet l[2] = {{true, false, home, M}, {true, true, guests, M}};
  auto lan = [&](uint32_t src, uint16_t sp) {   // from the guests' LAN to host(9): the outer port, 0 = dropped
    Pkt p = udp(src, sp, host(9), 4444);
    if (lanFilterDrop(l, 2, 1, false, p.dst(), p.b.data(), p.b.size(), 0) || !lanSourceOk(p.src(), guests, M)) return (uint16_t)0;
    return out(p, 1000) == UDPNAT_DONE ? p.sport() : (uint16_t)0;
  };
  want("a forged source makes no mapping", lan(A, 161) == 0 && t->maps == 0 && stays(host(9), 5555, 161, 1001));
  want("nor the router's own address", lan(guests, 5356) == 0 && lan(home, 5356) == 0 && t->maps == 0);
  want("the device's own one does", lan(G, 161) == 161 && gets(host(9), 5555, 161, G, 161, 1002));
}

static void uplinks() {
  fresh();
  send(A, 41641, host(1), 1, 1000);
  Pkt p = udp(A, 41641, host(1), 1);
  out(p, 1001, WAN2);
  want("another uplink: its address, the same port, no new mapping", p.src() == WAN2 && p.sport() == 41641 && t->created == 1 && p.sumsOk());
  want("answers over either one", gets(host(1), 1, 41641, A, 41641, 1002, WAN2) && gets(host(1), 1, 41641, A, 41641, 1003, WAN));
}

static void checksums() {
  fresh();
  int wrong = 0, ones = 0;
  for (int i = 0; i < 200000; i++) {
    bool sum = i % 16 != 0;
    Pkt p = udp(rnd() | 1, (uint16_t)rnd(), rnd() | 1, (uint16_t)rnd(), i % 7, 5 + i % 11, sum);
    if (i % 3 == 0) {   // aim at the corner: a UDP checksum that comes out as 0 after the change is sent as 0xFFFF
      Pkt q = p;
      uint16_t c;
      memcpy(&q.b[12], &WAN, 4);
      c = (uint16_t)(q.udpSum() == 0xFFFF ? 0 : q.udpSum());
      if (p.b.size() >= p.hl + 10 && sum) {   // the source port stays: put the rest into the data
        uint32_t s = (uint32_t)udpNatGet(&p.b[p.hl + 8]) + c;
        udpNatPut(&p.b[p.hl + 8], (uint16_t)((s & 0xFFFF) + (s >> 16)));
        p.seal(true);
      }
    }
    uint16_t sp = p.sport(), dp = p.dport();
    uint32_t src = p.src(), dst = p.dst();
    if (out(p, 1000) != UDPNAT_DONE || !p.sumsOk(sum)) { wrong++; continue; }
    ones += sum && udpNatGet(&p.b[p.hl + 6]) == 0xFFFF;
    Pkt r = udp(dst, dp, WAN, p.sport(), i % 5, 5 + i % 3, sum);
    if (in(r, 1000) != UDPNAT_DONE || r.dst() != src || r.dport() != sp || !r.sumsOk(sum)) wrong++;
  }
  want("checksums as made from scratch, 0 stays 0", wrong == 0);
  want("the 0xFFFF corner was met", ones > 1000);
  // every 16-bit word against a few others
  wrong = 0;
  for (uint32_t w = 0; w < 0x10000; w++)
    for (uint32_t v : {0u, 1u, 0x7FFFu, 0x8000u, 0xFFFEu, 0xFFFFu}) {
      uint8_t b[6] = {0x12, 0x34, (uint8_t)(w >> 8), (uint8_t)w, 0x00, 0x01}, n[2] = {(uint8_t)(v >> 8), (uint8_t)v};
      uint16_t c = udpNatSum(sumAll(b, 6, 0), b + 2, n, 2);
      memcpy(b + 2, n, 2);
      wrong += c != sumAll(b, 6, 0);
    }
  want("single words", wrong == 0);
}

static void odd() {
  fresh();
  Pkt p = udp(A, 1000, host(1), 1), q = p;
  p.b.resize(p.hl + 7);
  want("a cut UDP header is dropped", out(p, 1) == UDPNAT_DROP && t->maps == 0);
  p = udp(host(1), 1, WAN, 1000);
  p.b.resize(25);
  want("and not touched inbound", in(p, 1) == UDPNAT_PASS);
  q.b[9] = 6;
  Pkt r = q;
  want("TCP is not ours", in(q, 1) == UDPNAT_PASS && q.b == r.b);
  // a datagram over 16 KB in pieces: the first has the ports, the later ones get the address only
  p = udp(A, 1000, host(1), 1, 1000);
  p.b[6] = 0x20; p.seal();
  want("the first piece", out(p, 2) == UDPNAT_DONE && p.src() == WAN && p.sport() == 1000 && p.sumsOk());
  p = udp(A, 7777, host(1), 1, 1000);
  p.b[6] = 0x20; p.b[7] = 126; p.seal();
  q = p;
  want("a later piece: its data stays as it is", out(p, 3) == UDPNAT_DONE && p.src() == WAN && udpNatGet(&p.b[10]) == p.ipSum() &&
       std::vector<uint8_t>(p.b.begin() + 20, p.b.end()) == std::vector<uint8_t>(q.b.begin() + 20, q.b.end()) && t->maps == 1);
  p = udp(host(1), 1, WAN, 1000);
  p.b[7] = 126; p.seal();
  q = p;
  want("a later piece inbound is left alone", in(p, 4) == UDPNAT_PASS && p.b == q.b);
}

// Random traffic against a plain model, over the wrap of the millisecond clock
static void model() {
  struct M { uint16_t port; uint64_t last; bool dns; std::map<uint32_t, uint64_t> peers; };
  std::map<std::pair<uint32_t, uint16_t>, M> mod;
  fresh();
  local = {2003, 2007};
  uint64_t now = 0xFFFFFFFFull - 3000000;   // the clock wraps on the way
  int wrong = 0, hits = 0;
  auto idle = [](const M &m) { return m.dns ? (uint64_t)UDPNAT_DNS_IDLE_MS : (uint64_t)UDPNAT_IDLE_MS; };
  for (int i = 0; i < 400000 && !wrong; i++) {
    now += rnd() % 40 == 0 ? rnd() % 20000 : rnd() % 20;
    if (rnd() % 50 == 0) {
      udpNatSweep(*t, (uint32_t)now);
      for (auto it = mod.begin(); it != mod.end();) it = now - it->second.last >= idle(it->second) ? mod.erase(it) : std::next(it);
      if ((int)mod.size() != t->maps) wrong++;
    }
    uint32_t dev = ip(10, 1, 0, 1 + rnd() % 8), h = ip(203, 0, 113, rnd() % 30);   // few enough that nothing is evicted
    uint16_t sp = (uint16_t)(2000 + rnd() % 20), dp = rnd() % 3 ? 443 : 53;
    if (rnd() % 2) {
      auto key = std::make_pair(dev, sp);
      auto it = mod.find(key);
      if (it != mod.end() && now - it->second.last >= idle(it->second)) { mod.erase(it); it = mod.end(); }
      uint16_t p = send(dev, sp, h, dp, (uint32_t)now);
      if (it == mod.end()) {
        if (!p || local.count(p)) wrong++;
        for (auto &x : mod) if (x.second.port == p && now - x.second.last < idle(x.second)) wrong++;
        it = mod.emplace(key, M{p, now, dp == 53, {}}).first;
      }
      M &m = it->second;
      if (m.port != p) wrong++;
      m.dns = m.dns && dp == 53;
      m.last = now;
      m.peers[h] = now;
    } else if (!mod.empty()) {
      auto it = std::next(mod.begin(), rnd() % mod.size());
      M &m = it->second;
      auto pe = m.peers.find(h);
      bool ok = now - m.last < idle(m) && pe != m.peers.end() && now - pe->second < UDPNAT_IDLE_MS;
      bool got = gets(h, (uint16_t)rnd(), m.port, it->first.first, it->first.second, (uint32_t)now);
      if (ok != got) wrong++;
      if (ok) { m.last = pe->second = now; hits++; }
    }
    if (i % 1000 == 0 && !sound()) wrong++;
  }
  want("400000 random packets as the model says", wrong == 0);
  want("over the wrap of the clock, with answers", now > 0xFFFFFFFFull + 3000000 && hits > 10000);
  want("nothing was evicted in it", t->evicted == 0);
  want("sound", sound());
}

// Random traffic with more devices than there is room for
static void crowd() {
  fresh();
  bool ok = true;
  uint32_t now = 0xFFFFFFF0u;
  for (int i = 0; i < 300000; i++) {
    now += rnd() % 5;
    uint16_t sp = (uint16_t)(1024 + rnd() % 900);
    uint32_t h = ip(198, 51, 100, rnd() % 250);
    uint16_t p = send(rnd() % 2 ? A : B, sp, h, rnd() % 4 ? 443 : 53, now);
    ok = ok && p && udpNatFindOut(*t, p) != UDPNAT_NIL;
    if (rnd() % 4 == 0) { Pkt q = udp(h, 1, WAN, p); ok = ok && in(q, now) == UDPNAT_DONE; }
    if (rnd() % 500 == 0) udpNatSweep(*t, now);
    if (i % 1000 == 0) ok = ok && sound();
  }
  want("a crowd", ok && t->evicted > 1000 && sound());
}

int main() {
  // at the end of its memory block's own guard: a write past the table shows
  std::vector<uint8_t> mem(sizeof(UdpNat) + 128, 0xA5);
  t = (UdpNat *)(mem.data() + 64);
  mapping();
  filtering();
  ports();
  timeouts(1000);
  timeouts(0xFFFFFFFFu - 1000);                 // the clock wraps within the first second
  timeouts(0u - UDPNAT_IDLE_MS);                // and at the time-out
  full();
  shares();
  forged();
  uplinks();
  checksums();
  odd();
  model();
  crowd();
  bool guard = true;
  for (int i = 0; i < 64; i++) guard = guard && mem[i] == 0xA5 && mem[sizeof(UdpNat) + 64 + i] == 0xA5;
  want("nothing written beside the table", guard);
  printf("%s: %d/%d checks, table %u bytes\n", bad ? "FAILED" : "ok", count - bad, count, (unsigned)sizeof(UdpNat));
  return bad != 0;
}
