// The uplink health probes. See ulprobe.h.
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers.
#include "halow_if.h"
#include "uplinks.h"
#include "ulprobe.h"
#include "netmgr.h"
#include "halow_sta.h"
#include "logbuf.h"
#include <lwip/tcpip.h>
#include <lwip/raw.h>
#include <lwip/ip.h>
#include <lwip/inet_chksum.h>
#include <lwip/prot/icmp.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

// The probes read struct netif fields, so its layout must be the precompiled lwIP's.
static_assert(LWIP_NETIF_LINK_CALLBACK == 1, "struct netif layout must match the precompiled lwIP");

static const uint16_t PROBE_DATA = 16;
enum : uint8_t { K_GW = 0, K_P0 = 1, K_P1 = 2 };   // probe kinds, also their bits in want / got

// tcpip thread only, per uplink (wanIdx)
struct UlT {
  struct netif *nif;      // the open round went out on this netif
  uint32_t dst[3];        // the open round's targets by kind (0 = not asked)
  uint32_t roundAt;       // millis() the open round was sent, 0 = none open
  uint32_t gwOkAt, inOkAt;   // millis() of the last reply from the gateway / an internet host, 0 = never
  uint32_t sent, ok;
  uint16_t round;         // its low 12 bits travel in the ICMP sequence number
  uint16_t id;            // the open round's echo id base: probe kind n goes out with id + n
  uint16_t gwRtt, inRtt;  // ms
  uint8_t want, got;      // kinds asked / answered in the open round
};
struct UlProbe {
  UlT t[WAN_IF_COUNT];
  UlProbeSnap snap[WAN_IF_COUNT];   // s_mux, published by the tick
  uint32_t liveAt[WAN_IF_COUNT];    // s_mux: when the uplink last became able to open rounds (stall reference)
  uint8_t could;                    // tcpip: bit per uplink that could open a round at the last tick
  // HaLow scan pause (s_mux; the tick writes)
  bool scanSeen;                    // the tick saw the scan and has not seen it end
  uint32_t scanEndMs;               // when the tick saw it end, 0 = never
  uint32_t latGwAge, latInAge;      // HaLow's ages when the tick first saw the scan
};

// Allocated (PSRAM first) only with 2+ configured uplinks or BASEs, and kept only while
// something is probed, so any other unit pays a pointer.
static UlProbe *s_p = nullptr;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;   // s_p->snap, liveAt and the scan pause
static struct raw_pcb *s_pcb = nullptr;                     // tcpip: the probes' ICMP socket
static volatile bool s_pcbPending = false;
static volatile uint8_t s_mask = 0;                         // bit per probed uplink (wanIdx)
// uplinks.cpp's test fault per uplink (the authoritative copy is there), and the BASE
// selector's on HaLow (gw / inet only). Written by the loop task, read by the tcpip thread.
static volatile uint8_t s_f2[WAN_IF_COUNT];
static volatile uint8_t s_baseFault = ULF_NONE;

static WanIf ulOf(int k) { return (WanIf)(k + 1); }   // inverse of wanIdx()

static uint32_t quietMs() { return (uint32_t)cfg.ul.probeS * 1000 + 2000; }

// ---------------------------------------------------------------------------
// Probes (tcpip thread)
// ---------------------------------------------------------------------------

static void probeSend(struct netif *n, int k, UlT &t, uint8_t kind, uint32_t dst) {
  t.dst[kind] = dst;
  t.want |= 1 << kind;   // asked, even if it cannot be sent: no answer then
  t.sent++;
  struct pbuf *p = pbuf_alloc(PBUF_IP, sizeof(struct icmp_echo_hdr) + PROBE_DATA, PBUF_RAM);
  if (!p) return;
  struct icmp_echo_hdr *h = (struct icmp_echo_hdr *)p->payload;
  memset(h, 0, p->len);
  ICMPH_TYPE_SET(h, ICMP_ECHO);
  // Each probe gets its own echo id, random per round. esp-lwip's NAPT keeps echo ids: it files
  // a forwarded echo under (source, id), re-aims that entry at the next host the source sends
  // the id to, and hands a reply from (host, id) to the newest matching entry before it checks
  // whether the reply is its own. So behind an upstream unit (a HaLowRouter BASE) a fixed id
  // would lose the first target's reply, and two uplinks (or units) would take each other's. A
  // chance match with another echo (also a LAN host's, through our own NAPT) spoils one round,
  // never fail_n in a row.
  h->id = lwip_htons((uint16_t)(t.id + kind));
  h->seqno = lwip_htons((uint16_t)(k << 14 | kind << 12 | (t.round & 0xFFF)));
  h->chksum = inet_chksum(h, p->len);
  ip_addr_t d;
  ip_addr_set_ip4_u32(&d, dst);
  // out of this uplink with its own address, whatever the routing table says: a standby is
  // probed through itself
  raw_sendto_if_src(s_pcb, p, &d, n, netif_ip_addr4(n));
  pbuf_free(p);
}

// Raw input runs before ip4_input strips the IP header: p starts at it.
static u8_t probeRecv(void *, struct raw_pcb *, struct pbuf *p, const ip_addr_t *src) {
  UlProbe *e = s_p;
  uint8_t vhl;
  if (!e || !IP_IS_V4(src) || pbuf_copy_partial(p, &vhl, 1, 0) != 1) return 0;
  struct icmp_echo_hdr h;
  if (pbuf_copy_partial(p, &h, sizeof(h), (vhl & 0x0F) * 4) != sizeof(h)) return 0;
  if (ICMPH_TYPE(&h) != ICMP_ER) return 0;
  uint16_t seq = lwip_ntohs(h.seqno);
  int k = seq >> 14, kind = seq >> 12 & 3;
  if (k >= WAN_IF_COUNT || kind > K_P1) return 0;
  UlT &t = e->t[k];
  uint8_t bit = 1 << kind;
  // a late answer to an older round, someone else's echo, or not from the host asked over that
  // uplink: lwIP's ICMP code (and any ping socket) gets it as before
  if (!t.roundAt || lwip_ntohs(h.id) != (uint16_t)(t.id + kind) || (seq & 0xFFF) != (t.round & 0xFFF) ||
      !(t.want & bit) || ip_current_input_netif() != t.nif || ip4_addr_get_u32(ip_2_ip4(src)) != t.dst[kind])
    return 0;
  pbuf_free(p);
  // The stronger of the uplink's test fault and the BASE fault on HaLow (gw > inet > none).
  // Explicit: the enum values are not in that order (ULF_GW 2, ULF_INET 3).
  uint8_t f2 = s_f2[k], bf = k == wanIdx(WAN_HALOW) ? s_baseFault : ULF_NONE;
  uint8_t f = (f2 == ULF_GW || bf == ULF_GW) ? ULF_GW : (f2 == ULF_INET || bf == ULF_INET) ? ULF_INET : ULF_NONE;
  if (f == ULF_GW || (f == ULF_INET && kind != K_GW) || (t.got & bit)) return 1;   // a test fault swallows it
  uint32_t now = millis(), rtt = now - t.roundAt;
  uint16_t ms = rtt > 0xFFFF ? 0xFFFF : rtt;
  t.got |= bit;
  t.ok++;
  if (!now) now = 1;
  if (kind == K_GW) {
    t.gwRtt = ms;
    t.gwOkAt = now;
  } else {
    t.inRtt = ms;
    t.inOkAt = now;
  }
  return 1;
}

// tcpip: a reply stamp is never later than the tick reading it (both run in this thread)
static uint32_t ageOf(uint32_t at, uint32_t now) { return at ? now - at : UINT32_MAX; }

static void pcbCb(void *) {
  if (s_pcb) return;
  s_pcb = raw_new_ip_type(IPADDR_TYPE_V4, IP_PROTO_ICMP);
  if (s_pcb) raw_recv(s_pcb, probeRecv, nullptr);
  else logf("uplinks: no raw socket for the health probes; uplinks are judged by their link only");
}

static void pcbPost() { s_pcbPending = tcpip_try_callback(pcbCb, nullptr) != ERR_OK; }

// Every second (posted by ulProbeLoop): close a round that is probe_s old, open the next one
// on every probed uplink that can send, publish the snapshot.
extern "C" void ulProbeTickT(void *) {
  UlProbe *e = s_p;
  uint8_t mask = s_mask;
  if (!e || !mask) return;
  uint32_t now = millis(), per = (uint32_t)cfg.ul.probeS * 1000;
  bool inet = configInetProbeOn(cfg);
  for (int k = 0; k < WAN_IF_COUNT; k++) {
    if (!(mask & 1 << k)) continue;
    WanIf w = ulOf(k);
    UlT &t = e->t[k];
    struct netif *n = netUplinkNetif(w);
    bool up = n && netif_is_up(n);
    uint32_t ip = up ? ip4_addr_get_u32(netif_ip4_addr(n)) : 0;
    // A HaLow scan takes the radio off channel: void the open round (no close, rounds
    // unchanged; late replies fail probeRecv's checks and go to lwIP's ICMP code) and open none.
    bool scan = false, scanStart = false, scanEnd = false, voided = false;
    if (w == WAN_HALOW) {
      if (halowScanBusy()) {
        scan = true;
        scanStart = !e->scanSeen;
      } else {
        scanEnd = e->scanSeen;   // a fresh round opens below, in this tick
      }
    }
    if (scan && t.roundAt) {
      t.roundAt = 0;
      t.want = t.got = 0;
      voided = true;
    }
    bool closed = false;
    int8_t gwOk = -1, inOk = -1;
    if (t.roundAt && now - t.roundAt >= per) {   // what answered within probe_s
      if (t.want & 1 << K_GW) gwOk = (t.got & 1 << K_GW) ? 1 : 0;
      if (t.want & (1 << K_P0 | 1 << K_P1)) inOk = (t.got & (1 << K_P0 | 1 << K_P1)) ? 1 : 0;
      t.roundAt = 0;
      closed = true;
    }
    // a link we parked ourselves is down only to routing: its probes keep going out, so the
    // uplink can show it is back
    bool can = !scan && s_pcb && ip && (netif_is_link_up(n) || netParkedByUs(w)) && s_f2[k] != ULF_LINK;
    bool live = can && !(e->could & 1 << k);
    e->could = can ? e->could | 1 << k : e->could & ~(1 << k);
    if (!t.roundAt && can) {
      t.round++;
      t.id = (uint16_t)esp_random();   // see probeSend
      t.want = t.got = 0;
      t.nif = n;
      memset(t.dst, 0, sizeof(t.dst));
      t.roundAt = now ? now : 1;
      uint32_t gw = ip4_addr_get_u32(netif_ip4_gw(n));
      if (gw) probeSend(n, k, t, K_GW, gw);
      for (int i = 0; inet && i < 2; i++)
        if (cfg.ul.probe[i]) probeSend(n, k, t, K_P0 + i, cfg.ul.probe[i]);
    }
    portENTER_CRITICAL(&s_mux);
    UlProbeSnap &s = e->snap[k];
    s.ip = ip;
    s.mask = up ? ip4_addr_get_u32(netif_ip4_netmask(n)) : 0;
    s.gw = up ? ip4_addr_get_u32(netif_ip4_gw(n)) : 0;
    if (closed) {
      s.gwOk = gwOk;
      s.inOk = inOk;
      s.rounds++;
      s.closedAtMs = now ? now : 1;
    }
    if (voided) s.paused++;
    s.gwRtt = t.gwRtt;
    s.inRtt = t.inRtt;
    s.gwAge = ageOf(t.gwOkAt, now);
    s.inAge = ageOf(t.inOkAt, now);
    s.sent = t.sent;
    s.ok = t.ok;
    if (live) e->liveAt[k] = now ? now : 1;
    if (scanStart) {   // what the HaLow getters return for the quiet window
      e->scanSeen = true;
      e->latGwAge = s.gwAge;
      e->latInAge = s.inAge;
    } else if (scanEnd) {
      e->scanSeen = false;
      e->scanEndMs = now ? now : 1;
    }
    portEXIT_CRITICAL(&s_mux);
  }
}

// ---------------------------------------------------------------------------
// Public (loop task unless noted)
// ---------------------------------------------------------------------------

void ulProbeInit() {
  if (s_p) return;
  s_p = (UlProbe *)(psramFound() ? heap_caps_calloc(1, sizeof(UlProbe), MALLOC_CAP_SPIRAM)
                                 : calloc(1, sizeof(UlProbe)));
  if (!s_p) {
    // uplinksDecide then stays out of multi mode; the BASE selector sees the engine off
    bool multi = configUplinks(cfg) >= 2, bases = cfg.halow.mode == HALOW_STA && configHalowBases(cfg) > 0;
    bool gw = !multi && configMeshGwNumbered(cfg);   // its probe-only mode stays off too
    logf("uplinks: no memory for the health probes;%s%s%s%s", multi ? " only the first uplink will be used" : "",
         multi && bases ? "," : "", bases ? " BASEs are judged by their link only" : "",
         gw ? " the mesh gateway's internet is not probed" : "");
    return;
  }
  for (int k = 0; k < WAN_IF_COUNT; k++) {
    s_p->snap[k].gwOk = s_p->snap[k].inOk = -1;               // no round closed yet
    s_p->snap[k].gwAge = s_p->snap[k].inAge = UINT32_MAX;     // no reply yet
  }
}

bool ulProbeReady() { return s_p != nullptr; }

bool ulProbeBegin(uint8_t mask) {
  mask &= (1 << WAN_IF_COUNT) - 1;
  if (!s_p || !mask) {   // nothing to probe: no state, no socket, no tick
    free(s_p);
    s_p = nullptr;
    s_mask = 0;
    return false;
  }
  s_mask = mask;
  pcbPost();
  return true;
}

void ulProbeLoop(uint32_t) {
  if (!s_p || !s_mask) return;
  if (s_pcbPending) pcbPost();
  if (tcpip_try_callback(ulProbeTickT, nullptr) != ERR_OK) netCountCbFail();
}

static bool probed(WanIf w, int &k) {
  k = wanIdx(w);
  return s_p && k >= 0 && k < WAN_IF_COUNT && (s_mask & 1 << k);
}

bool ulProbeSnap(WanIf w, UlProbeSnap &o) {
  int k;
  if (!probed(w, k)) return false;
  portENTER_CRITICAL(&s_mux);
  o = s_p->snap[k];
  portEXIT_CRITICAL(&s_mux);
  return true;
}

void ulProbeSetFault(WanIf w, UlFault f) {
  int k = wanIdx(w);
  if (k >= 0 && k < WAN_IF_COUNT) s_f2[k] = f;
}

void ulProbeSetHalowBaseFault(UlFault f) { s_baseFault = f == ULF_LINK ? ULF_NONE : f; }   // its link fault is the black-hole pin

// HaLow's quiet window as the tick saw it: the scan began (and has not ended) or ended within
// quietMs(). Caller holds s_mux.
static bool tickQuiet(const UlProbe *e, uint32_t now) {
  return e->scanSeen || (e->scanEndMs && now - e->scanEndMs < quietMs());
}

bool ulProbeHalowQuiet() {
  if (halowScanBusy()) return true;
  int k;
  if (!probed(WAN_HALOW, k)) return false;
  uint32_t now = millis();
  portENTER_CRITICAL(&s_mux);
  bool q = tickQuiet(s_p, now);
  portEXIT_CRITICAL(&s_mux);
  return q;
}

// HaLow's reply ages: while the tick sees a scan or its quiet window, the ones from when the
// pause began (a scan the tick has not seen yet has not aged them). false = HaLow not probed.
static bool halowAges(uint32_t &gw, uint32_t &in) {
  int k;
  if (!probed(WAN_HALOW, k)) return false;
  uint32_t now = millis();
  portENTER_CRITICAL(&s_mux);
  bool lat = tickQuiet(s_p, now);
  gw = lat ? s_p->latGwAge : s_p->snap[k].gwAge;
  in = lat ? s_p->latInAge : s_p->snap[k].inAge;
  portEXIT_CRITICAL(&s_mux);
  return true;
}

// From the snapshot the 1 s tick publishes. A gateway that drops pings while the internet
// probe gets through still counts as passing data.
bool ulProbeHalowDataOk() {
  uint32_t gw, in, lim = quietMs();
  if (!halowAges(gw, in) || !s_pcb) return true;   // no probe socket: uplinks are judged by their link only
  return gw <= lim || (configInetProbeOn(cfg) && in <= lim);
}

bool ulProbeHalowFresh(bool inet) {
  uint32_t gw, in;
  if (!halowAges(gw, in)) return false;
  return (inet ? in : gw) <= quietMs();
}

UlProbeEngine ulProbeEngine(WanIf w) {
  int k;
  if (!probed(w, k)) return ULP_OFF;
  if (!s_pcb) return ULP_NO_SOCKET;
  uint32_t now = millis(), ip, ref;
  portENTER_CRITICAL(&s_mux);
  ip = s_p->snap[k].ip;
  ref = s_p->snap[k].closedAtMs;   // the later of the last close and the moment rounds could open
  if (!ref || (s_p->liveAt[k] && (int32_t)(s_p->liveAt[k] - ref) > 0)) ref = s_p->liveAt[k];
  portEXIT_CRITICAL(&s_mux);
  if (!ip || !netUplinkLinked(w) || (w == WAN_HALOW && ulProbeHalowQuiet())) return ULP_OK;
  if (!ref) return ULP_STALLED;   // linked with an address the tick published, yet no round could open
  return now - ref > 3 * (uint32_t)cfg.ul.probeS * 1000 + 2000 ? ULP_STALLED : ULP_OK;
}
