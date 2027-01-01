// The NAT for UDP. Plain C++ without lwIP, tested on the PC (tests/host/udpnat_test.cpp); udpnat.cpp puts it in
// the place of the library's (linker wraps). TCP and ping stay with the library's NAT.
//
// Why: lwIP's ip4_napt.c keeps one destination per inner address and port, and each packet overwrites it. A device
// that talks from one socket to several hosts (Tailscale, WireGuard, WebRTC calls, games, STUN) then gets the
// answers of the last one only. It also forgets a UDP flow after 2 s of silence, and it drops what comes from a
// source port below 1024 (Windows' time service, old IPsec).
//
// Mapping (RFC 4787, endpoint-independent): an inner address and port has one outer port, the same for every
// destination and on every uplink. The source port is kept when it is free; it is never one that the router itself
// listens on, or that another mapping has (the caller's `busy`).
//
// Filtering (RFC 4787, address-dependent): an outside host gets in on a mapping only after the inner device has sent
// something to that address from it. Its port does not matter: a peer behind a NAT that gives every destination
// another port is known by its address only, and could not be reached otherwise. Endpoint-independent filtering would
// let every stranger on the uplink in, which the library never did; hole punching does not need it, as both sides send.
//
// Full tables: the inner device that holds the most gives way, with its own oldest entry. So one device that opens
// hundreds of sockets (a scanner, file sharing) does not push out the silent tunnel of another one. A device on its own,
// or a whole network behind one address, may use all of it.
//
// Every step is a hash lookup or the end of a list; only a full table adds one look at the 128 counts of the devices. The
// lists are in order of use, so the oldest entry is always the last one. Used by one task only (tcpip): no locks.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define UDPNAT_MAPS 512            // mappings (inner address and port)
#define UDPNAT_PEERS 2048          // outside addresses, all mappings together
#define UDPNAT_MAP_PEERS 128       // outside addresses of one mapping: the least recently used one gives way
#define UDPNAT_SHARES 128          // inner devices are counted by address in so many shares (a power of 2)
#define UDPNAT_IDLE_MS 300000u     // without traffic (RFC 4787: 2 minutes at least, 5 recommended)
#define UDPNAT_DNS_IDLE_MS 30000u  // a mapping that only ever asked port 53
#define UDPNAT_PORT_FIRST 49152    // outer ports when the source port is taken: the library's range
#define UDPNAT_PORT_COUNT 12288
#define UDPNAT_PORT_TRIES 64       // at most 1 port in 20 is taken by mappings: 64 misses in a row do not happen
#define UDPNAT_NIL 0xFFFFu
#define UDPNAT_MAP_HASH 1024       // powers of 2
#define UDPNAT_PEER_HASH 2048

enum UdpNatResult : uint8_t { UDPNAT_PASS, UDPNAT_DONE, UDPNAT_DROP };   // not ours / translated / cannot be sent

struct UdpNatMap {
  uint32_t inIp;             // addresses in network order, ports in host order
  uint32_t last;
  uint16_t inPort, outPort;
  uint16_t inNext, outNext;  // hash chains
  uint16_t newer, older;     // the list of its share and class; `older` also links the free ones
  uint16_t peer, peerEnd;    // its peers, last used first
  uint8_t peers;
  uint8_t dns;               // class: 1 = only port 53 so far
  uint8_t share;             // of the inner address
};

struct UdpNatPeer {
  uint32_t ip;
  uint32_t last;
  uint16_t map;
  uint16_t next;             // hash chain; also links the free ones
  uint16_t newer, older;     // the share's peers
  uint16_t mNewer, mOlder;   // the mapping's peers
};

struct UdpNat {
  UdpNatMap map[UDPNAT_MAPS];
  UdpNatPeer peer[UDPNAT_PEERS];
  uint16_t inHash[UDPNAT_MAP_HASH], outHash[UDPNAT_MAP_HASH], peerHash[UDPNAT_PEER_HASH];
  uint16_t mapNew[UDPNAT_SHARES][2], mapOld[UDPNAT_SHARES][2], mapFree;   // [0] = normal, [1] = DNS
  uint16_t peerNew[UDPNAT_SHARES], peerOld[UDPNAT_SHARES], peerFree;
  uint16_t mapsOf[UDPNAT_SHARES], peersOf[UDPNAT_SHARES];
  uint16_t maps, peers;
  uint32_t seed;             // so that nobody can aim at one hash chain
  // counters
  uint32_t out, in, created, moved, refused, expired, evicted, noport;
};

static_assert(UDPNAT_MAP_PEERS < 256 && UDPNAT_SHARES <= 256 && UDPNAT_PEERS < UDPNAT_NIL && UDPNAT_MAPS < UDPNAT_NIL, "index types");

// ---------------------------------------------------------------- bytes and checksums

static inline uint16_t udpNatGet(const uint8_t *b) { return (uint16_t)(b[0] << 8 | b[1]); }
static inline void udpNatPut(uint8_t *b, uint16_t v) { b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)v; }

// An Internet checksum after n bytes (even) changed from `was` to `is` (RFC 1624, equation 3)
static inline uint16_t udpNatSum(uint16_t sum, const uint8_t *was, const uint8_t *is, int n) {
  uint32_t s = (uint16_t)~sum;
  for (int i = 0; i < n; i += 2) s += (uint32_t)(uint16_t)~udpNatGet(was + i) + udpNatGet(is + i);
  while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
  return (uint16_t)~s;
}

// Rewrites an address (at = 12 source, 16 destination) and, with u, the UDP header's port of the same side
static inline void udpNatRewrite(uint8_t *h, int at, uint32_t ip, uint8_t *u, uint16_t port) {
  uint8_t is[4], p[2];
  memcpy(is, &ip, 4);
  udpNatPut(h + 10, udpNatSum(udpNatGet(h + 10), h + at, is, 4));
  if (u) {
    uint8_t *up = u + (at == 12 ? 0 : 2);
    udpNatPut(p, port);
    uint16_t c = udpNatGet(u + 6);
    if (c) {   // 0 = sent without a checksum, stays so
      c = udpNatSum(udpNatSum(c, h + at, is, 4), up, p, 2);
      udpNatPut(u + 6, c ? c : 0xFFFF);
    }
    memcpy(up, p, 2);
  }
  memcpy(h + at, is, 4);
}

// ---------------------------------------------------------------- tables

static inline uint32_t udpNatMix(const UdpNat &t, uint32_t a, uint32_t b) {
  uint32_t x = (a ^ t.seed) * 0x9E3779B1u;
  x = (x ^ (x >> 15) ^ b) * 0x85EBCA6Bu;
  return x ^ (x >> 13);
}
static inline uint16_t *udpNatInHead(UdpNat &t, uint32_t ip, uint16_t port) { return &t.inHash[udpNatMix(t, ip, port) & (UDPNAT_MAP_HASH - 1)]; }
static inline uint16_t *udpNatOutHead(UdpNat &t, uint16_t port) { return &t.outHash[udpNatMix(t, port, 0) & (UDPNAT_MAP_HASH - 1)]; }
static inline uint16_t *udpNatPeerHead(UdpNat &t, uint16_t m, uint32_t ip) { return &t.peerHash[udpNatMix(t, ip, m) & (UDPNAT_PEER_HASH - 1)]; }

// Neighbours in a subnet (a DHCP pool) get different shares
static inline uint8_t udpNatShare(uint32_t ip) {
  uint8_t b[4];
  memcpy(b, &ip, 4);
  return (uint8_t)((b[3] + b[2] * 37u) & (UDPNAT_SHARES - 1));
}
static inline int udpNatMost(const uint16_t *of) {
  int s = 0;
  for (int i = 1; i < UDPNAT_SHARES; i++) if (of[i] > of[s]) s = i;
  return s;
}

static inline void udpNatInit(UdpNat &t, uint32_t seed) {
  memset(&t, 0, sizeof(t));
  memset(t.inHash, 0xFF, sizeof(t.inHash));
  memset(t.outHash, 0xFF, sizeof(t.outHash));
  memset(t.peerHash, 0xFF, sizeof(t.peerHash));
  for (int i = 0; i < UDPNAT_MAPS; i++) t.map[i].older = (uint16_t)(i + 1 < UDPNAT_MAPS ? i + 1 : UDPNAT_NIL);
  for (int i = 0; i < UDPNAT_PEERS; i++) t.peer[i].next = (uint16_t)(i + 1 < UDPNAT_PEERS ? i + 1 : UDPNAT_NIL);
  memset(t.mapNew, 0xFF, sizeof(t.mapNew));
  memset(t.mapOld, 0xFF, sizeof(t.mapOld));
  memset(t.peerNew, 0xFF, sizeof(t.peerNew));
  memset(t.peerOld, 0xFF, sizeof(t.peerOld));
  t.seed = seed;
}

static inline void udpNatMapOut(UdpNat &t, uint16_t i) {   // out of its list
  UdpNatMap &m = t.map[i];
  if (m.newer != UDPNAT_NIL) t.map[m.newer].older = m.older; else t.mapNew[m.share][m.dns] = m.older;
  if (m.older != UDPNAT_NIL) t.map[m.older].newer = m.newer; else t.mapOld[m.share][m.dns] = m.newer;
}
static inline void udpNatMapFront(UdpNat &t, uint16_t i) {   // into its list, as the newest
  UdpNatMap &m = t.map[i];
  m.newer = UDPNAT_NIL;
  m.older = t.mapNew[m.share][m.dns];
  if (m.older != UDPNAT_NIL) t.map[m.older].newer = i; else t.mapOld[m.share][m.dns] = i;
  t.mapNew[m.share][m.dns] = i;
}

static inline void udpNatPeerListOut(UdpNat &t, uint16_t i) {
  UdpNatPeer &p = t.peer[i];
  UdpNatMap &m = t.map[p.map];
  if (p.newer != UDPNAT_NIL) t.peer[p.newer].older = p.older; else t.peerNew[m.share] = p.older;
  if (p.older != UDPNAT_NIL) t.peer[p.older].newer = p.newer; else t.peerOld[m.share] = p.newer;
  if (p.mNewer != UDPNAT_NIL) t.peer[p.mNewer].mOlder = p.mOlder; else m.peer = p.mOlder;
  if (p.mOlder != UDPNAT_NIL) t.peer[p.mOlder].mNewer = p.mNewer; else m.peerEnd = p.mNewer;
}
static inline void udpNatPeerListFront(UdpNat &t, uint16_t i) {
  UdpNatPeer &p = t.peer[i];
  UdpNatMap &m = t.map[p.map];
  p.newer = p.mNewer = UDPNAT_NIL;
  p.older = t.peerNew[m.share];
  if (p.older != UDPNAT_NIL) t.peer[p.older].newer = i; else t.peerOld[m.share] = i;
  t.peerNew[m.share] = i;
  p.mOlder = m.peer;
  if (p.mOlder != UDPNAT_NIL) t.peer[p.mOlder].mNewer = i; else m.peerEnd = i;
  m.peer = i;
}

static inline void udpNatPeerFree(UdpNat &t, uint16_t i) {
  UdpNatPeer &p = t.peer[i];
  udpNatPeerListOut(t, i);
  uint16_t *l = udpNatPeerHead(t, p.map, p.ip);
  while (*l != i) l = &t.peer[*l].next;
  *l = p.next;
  t.map[p.map].peers--;
  t.peersOf[t.map[p.map].share]--;
  p.next = t.peerFree;
  t.peerFree = i;
  t.peers--;
}

static inline void udpNatMapFree(UdpNat &t, uint16_t i) {
  UdpNatMap &m = t.map[i];
  while (m.peer != UDPNAT_NIL) udpNatPeerFree(t, m.peer);   // at most UDPNAT_MAP_PEERS
  udpNatMapOut(t, i);
  uint16_t *l = udpNatInHead(t, m.inIp, m.inPort);
  while (*l != i) l = &t.map[*l].inNext;
  *l = m.inNext;
  l = udpNatOutHead(t, m.outPort);
  while (*l != i) l = &t.map[*l].outNext;
  *l = m.outNext;
  t.mapsOf[m.share]--;
  m.older = t.mapFree;
  t.mapFree = i;
  t.maps--;
}

static inline uint32_t udpNatIdleMs(const UdpNatMap &m) { return m.dns ? UDPNAT_DNS_IDLE_MS : UDPNAT_IDLE_MS; }

// Lets go what timed out. Every few seconds (an entry must not get older than the clock's 49 days). The lists are in
// order of use, so this looks at the ends only.
static inline void udpNatSweep(UdpNat &t, uint32_t now) {
  for (int s = 0; s < UDPNAT_SHARES; s++) {
    for (int c = 0; c < 2; c++)
      for (uint16_t i; (i = t.mapOld[s][c]) != UDPNAT_NIL && now - t.map[i].last >= udpNatIdleMs(t.map[i]); t.expired++)
        udpNatMapFree(t, i);
    for (uint16_t i; (i = t.peerOld[s]) != UDPNAT_NIL && now - t.peer[i].last >= UDPNAT_IDLE_MS;) udpNatPeerFree(t, i);
  }
}

static inline uint16_t udpNatFindIn(UdpNat &t, uint32_t ip, uint16_t port) {
  uint16_t i = *udpNatInHead(t, ip, port);
  while (i != UDPNAT_NIL && !(t.map[i].inIp == ip && t.map[i].inPort == port)) i = t.map[i].inNext;
  return i;
}
static inline uint16_t udpNatFindOut(UdpNat &t, uint16_t port) {
  uint16_t i = *udpNatOutHead(t, port);
  while (i != UDPNAT_NIL && t.map[i].outPort != port) i = t.map[i].outNext;
  return i;
}
static inline uint16_t udpNatFindPeer(UdpNat &t, uint16_t m, uint32_t ip) {
  uint16_t i = *udpNatPeerHead(t, m, ip);
  while (i != UDPNAT_NIL && !(t.peer[i].map == m && t.peer[i].ip == ip)) i = t.peer[i].next;
  return i;
}

static inline void udpNatUse(UdpNat &t, uint16_t m, uint16_t p, uint32_t now) {
  uint8_t s = t.map[m].share;
  if (t.mapNew[s][t.map[m].dns] != m) { udpNatMapOut(t, m); udpNatMapFront(t, m); }
  t.map[m].last = now;
  if (t.peerNew[s] != p) { udpNatPeerListOut(t, p); udpNatPeerListFront(t, p); }
  t.peer[p].last = now;
}

// A free outer port, the source port if possible; 0 = none. Busy(port): the router itself uses it.
template <class Busy, class Rnd> static inline uint16_t udpNatPort(UdpNat &t, uint16_t want, Busy busy, Rnd rnd) {
  if (want && udpNatFindOut(t, want) == UDPNAT_NIL && !busy(want)) return want;
  for (int i = 0; i < UDPNAT_PORT_TRIES; i++) {
    uint16_t p = (uint16_t)(UDPNAT_PORT_FIRST + (uint32_t)rnd() % UDPNAT_PORT_COUNT);
    if (udpNatFindOut(t, p) == UDPNAT_NIL && !busy(p)) return p;
  }
  return 0;
}

// ---------------------------------------------------------------- packets

// h = the IPv4 header and what follows, n bytes of it in one piece. The UDP header, or nullptr (not UDP, a later
// fragment or cut short: `frag` tells a later fragment apart)
static inline uint8_t *udpNatHdr(uint8_t *h, size_t n, bool &frag) {
  frag = false;
  if (n < 20 || h[0] >> 4 != 4 || h[9] != 17) return nullptr;
  frag = (udpNatGet(h + 6) & 0x1FFF) != 0;
  size_t hl = (size_t)(h[0] & 15) * 4;
  return frag || hl < 20 || n < hl + 8 ? nullptr : h + hl;
}

// A packet from a NAT'd LAN that leaves over an uplink with the address outIp
template <class Busy, class Rnd>
static inline UdpNatResult udpNatOut(UdpNat &t, uint8_t *h, size_t n, uint32_t outIp, uint32_t now, Busy busy, Rnd rnd) {
  bool frag;
  uint8_t *u = udpNatHdr(h, n, frag);
  if (frag) {
    // Only datagrams over 16 KB get here in pieces (ipfrag.h). A later piece has no ports; with the new address it
    // joins the first one again at the receiver.
    udpNatRewrite(h, 12, outIp, nullptr, 0);
    return UDPNAT_DONE;
  }
  if (!u) return UDPNAT_DROP;
  uint32_t src, dst;
  memcpy(&src, h + 12, 4);
  memcpy(&dst, h + 16, 4);
  uint16_t sport = udpNatGet(u);
  bool dns = udpNatGet(u + 2) == 53;

  uint16_t i = udpNatFindIn(t, src, sport);
  if (i != UDPNAT_NIL && now - t.map[i].last >= udpNatIdleMs(t.map[i])) {   // the sweep comes later
    udpNatMapFree(t, i);
    t.expired++;
    i = UDPNAT_NIL;
  }
  if (i == UDPNAT_NIL) {
    if (t.mapFree == UDPNAT_NIL) {
      // full: of the device with the most, the one that would time out first, so an old DNS question before a silent tunnel
      int s = udpNatMost(t.mapsOf);
      uint16_t a = t.mapOld[s][0], b = t.mapOld[s][1];
      if (a == UDPNAT_NIL ||
          (b != UDPNAT_NIL && (int32_t)(t.map[b].last + UDPNAT_DNS_IDLE_MS - (t.map[a].last + UDPNAT_IDLE_MS)) < 0)) a = b;
      udpNatMapFree(t, a);
      t.evicted++;
    }
    uint16_t port = udpNatPort(t, sport, busy, rnd);
    if (!port) { t.noport++; return UDPNAT_DROP; }
    i = t.mapFree;
    UdpNatMap &m = t.map[i];
    t.mapFree = m.older;
    m.inIp = src;
    m.inPort = sport;
    m.outPort = port;
    m.peer = m.peerEnd = UDPNAT_NIL;
    m.peers = 0;
    m.dns = dns;
    m.share = udpNatShare(src);
    uint16_t *l = udpNatInHead(t, src, sport);
    m.inNext = *l; *l = i;
    l = udpNatOutHead(t, port);
    m.outNext = *l; *l = i;
    udpNatMapFront(t, i);
    t.mapsOf[m.share]++;
    t.maps++;
    t.created++;
    if (port != sport) t.moved++;
  } else if (t.map[i].dns && !dns) {
    udpNatMapOut(t, i);
    t.map[i].dns = 0;
    udpNatMapFront(t, i);
  }

  UdpNatMap &m = t.map[i];
  uint16_t p = udpNatFindPeer(t, i, dst);
  if (p == UDPNAT_NIL) {
    if (m.peers >= UDPNAT_MAP_PEERS) udpNatPeerFree(t, m.peerEnd);
    else if (t.peerFree == UDPNAT_NIL) udpNatPeerFree(t, t.peerOld[udpNatMost(t.peersOf)]);
    p = t.peerFree;
    UdpNatPeer &q = t.peer[p];
    t.peerFree = q.next;
    q.ip = dst;
    q.map = i;
    uint16_t *l = udpNatPeerHead(t, i, dst);
    q.next = *l; *l = p;
    udpNatPeerListFront(t, p);
    m.peers++;
    t.peersOf[m.share]++;
    t.peers++;
  }
  udpNatUse(t, i, p, now);
  udpNatRewrite(h, 12, outIp, u, m.outPort);
  t.out++;
  return UDPNAT_DONE;
}

// A packet to the router's own address on an interface without NAT. PASS: it stays the router's own (its sockets, or nobody's)
static inline UdpNatResult udpNatIn(UdpNat &t, uint8_t *h, size_t n, uint32_t now) {
  bool frag;
  uint8_t *u = udpNatHdr(h, n, frag);
  if (!u) return UDPNAT_PASS;
  uint16_t i = udpNatFindOut(t, udpNatGet(u + 2));
  if (i == UDPNAT_NIL || now - t.map[i].last >= udpNatIdleMs(t.map[i])) return UDPNAT_PASS;
  uint32_t src;
  memcpy(&src, h + 12, 4);
  uint16_t p = udpNatFindPeer(t, i, src);
  if (p == UDPNAT_NIL || now - t.peer[p].last >= UDPNAT_IDLE_MS) { t.refused++; return UDPNAT_PASS; }
  udpNatUse(t, i, p, now);
  udpNatRewrite(h, 16, t.map[i].inIp, u, t.map[i].inPort);
  t.in++;
  return UDPNAT_DONE;
}

// ---------------------------------------------------------------- the router's side (udpnat.cpp)

struct cJSON;
void udpnatJson(cJSON *obj);   // fills the status "udpnat" object
