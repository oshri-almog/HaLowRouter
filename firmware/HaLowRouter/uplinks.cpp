// Several uplinks on one unit. See uplinks.h.
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers.
#include "halow_if.h"
#include "uplinks.h"
#include "uplink_wrap.h"
#include "netmgr.h"
#include "logbuf.h"

// The engine reads struct netif fields and replaces netif->input, so its layout must be the
// precompiled lwIP's.
static_assert(LWIP_NETIF_LINK_CALLBACK == 1, "struct netif layout must match the precompiled lwIP");

#if !HLR_HALOW_MORSE
#include <lwip/tcpip.h>
#include <lwip/raw.h>
#include <lwip/ip.h>
#include <lwip/inet_chksum.h>
#include <lwip/prot/icmp.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include "cJSON.h"
#include "clients.h"

static const uint16_t PROBE_DATA = 16;
static const uint32_t ANTIFLAP_MS = 10000;        // at most one automatic switch per 10 s
static const uint32_t BOOT_FAILBACK_MS = 90000;   // failback without a hold this long after the start
static const uint32_t COLD_BOOT_MS = 30000;       // cold Wi-Fi: not wanted while the uplinks ahead still start
static const uint32_t COLD_PARK_MS = 10000;       // cold Wi-Fi: parked once not wanted for this long
static const uint32_t REFUSE_MS = 600000;         // a refused Wi-Fi uplink stays parked this long
static const uint32_t FAULT_DEFAULT_S = 300, FAULT_MAX_S = 3600;
enum : uint8_t { K_GW = 0, K_P0 = 1, K_P1 = 2 };   // probe kinds, also their bits in want / got
static const char *const kFaultName[] = {"none", "link", "gw", "inet"};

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
// published by the tcpip tick every second (s_mux)
struct UlSnap {
  uint32_t ip, mask, gw;
  uint32_t rounds;        // closed rounds
  uint32_t sent, ok;
  uint32_t gwAge, inAge;  // ms since the last gateway / internet reply as of the tick, UINT32_MAX = never
  uint16_t gwRtt, inRtt;
  int8_t gwOk, inOk;      // the last closed round: -1 not asked, 0 no reply, 1 reply
};
// loop task only
struct UlS {
  uint32_t sinceMs;       // in this state since
  uint32_t healthySince;  // 0 = not healthy
  uint32_t rounds;        // last round counted
  uint32_t faultUntil, faultSetMs;
  uint32_t refusedUntil;  // Wi-Fi parked for overlapping a LAN until then, 0 = not
  uint32_t refusedIp;     // the lease that was refused (logged once per lease)
  int32_t failbackIn;     // s until failback onto this uplink, -1 none
  uint8_t st, fails, oks;
  int8_t overlap;         // LAN its subnet overlaps (netLanOverlap), -1 none
};
struct UlEngine {
  UlT t[WAN_IF_COUNT];
  UlSnap snap[WAN_IF_COUNT];
  UlS s[WAN_IF_COUNT];
  uint32_t switches, lastSwitchMs, bootMs, lastTick, unwantSince;
  struct { uint32_t atMs; WanIf from, to; char reason[48]; } last;   // atMs 0 = no switch yet
  WanIf pin;              // WAN_NONE = automatic
  bool booting;           // within BOOT_FAILBACK_MS of the start
};

// Allocated (PSRAM first) only with 2+ configured uplinks and kept only in multi mode, so a
// single-uplink unit pays a pointer.
static UlEngine *s_eng = nullptr;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;   // s_eng->snap
static struct raw_pcb *s_pcb = nullptr;                     // tcpip: the probes' ICMP socket
static volatile bool s_pcbPending = false, s_filterPending = false, s_kick = false;
// Per uplink (wanIdx). The test fault is read by the tcpip thread (probes) and by the
// interface drivers' threads (__wrap_tcpip_input), which also count the frames they drop.
static volatile uint8_t s_fault[WAN_IF_COUNT];
static volatile uint32_t s_drops[WAN_IF_COUNT];
static volatile uint8_t s_filterWant = 0;                   // bit per uplink that had a gw / inet fault
static struct netif *volatile s_filterNif[WAN_IF_COUNT];    // that uplink's netif, for the input wrap

static WanIf ulOf(int k) { return (WanIf)(k + 1); }   // inverse of wanIdx()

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
  UlEngine *e = s_eng;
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
  uint8_t f = s_fault[k];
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

// Every second (posted by uplinksLoop): close a round that is probe_s old, open the next one
// on every uplink that can send, publish the snapshot.
extern "C" void uplinksTickT(void *) {
  UlEngine *e = s_eng;
  if (!e) return;
  uint32_t now = millis(), per = (uint32_t)cfg.ul.probeS * 1000;
  bool inet = configInetProbeOn(cfg);
  for (int k = 0; k < WAN_IF_COUNT; k++) {
    WanIf w = ulOf(k);
    if (!uplinksPresent(w)) continue;
    UlT &t = e->t[k];
    struct netif *n = netUplinkNetif(w);
    bool up = n && netif_is_up(n);
    uint32_t ip = up ? ip4_addr_get_u32(netif_ip4_addr(n)) : 0;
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
    if (!t.roundAt && s_pcb && ip && (netif_is_link_up(n) || netParkedByUs(w)) && s_fault[k] != ULF_LINK) {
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
    UlSnap &s = e->snap[k];
    s.ip = ip;
    s.mask = up ? ip4_addr_get_u32(netif_ip4_netmask(n)) : 0;
    s.gw = up ? ip4_addr_get_u32(netif_ip4_gw(n)) : 0;
    if (closed) {
      s.gwOk = gwOk;
      s.inOk = inOk;
      s.rounds++;
    }
    s.gwRtt = t.gwRtt;
    s.inRtt = t.inRtt;
    s.gwAge = ageOf(t.gwOkAt, now);
    s.inAge = ageOf(t.inOkAt, now);
    s.sent = t.sent;
    s.ok = t.ok;
    portEXIT_CRITICAL(&s_mux);
  }
}

// ---------------------------------------------------------------------------
// Data-plane filter for the gw / inet test faults
// ---------------------------------------------------------------------------

static bool dropForFault(struct pbuf *p, struct netif *n, uint8_t f) {
  uint16_t off = 0;
  if (n->flags & NETIF_FLAG_ETHARP) {   // Ethernet framing: ARP and anything else but IPv4 passes
    uint8_t et[2];
    if (pbuf_copy_partial(p, et, 2, 12) != 2 || et[0] != 0x08 || et[1] != 0x00) return false;
    off = 14;
  }
  uint8_t ip[20];
  if (pbuf_copy_partial(p, ip, sizeof(ip), off) != sizeof(ip) || ip[0] >> 4 != 4) return false;
  if (f == ULF_GW) {   // nothing answers any more, but DHCP keeps the lease: the link itself is up
    uint8_t sp[2];
    return !(ip[9] == IP_PROTO_UDP && pbuf_copy_partial(p, sp, 2, off + (ip[0] & 0x0F) * 4) == 2 && sp[0] == 0 && sp[1] == 67);
  }
  uint32_t src, a = ip4_addr_get_u32(netif_ip4_addr(n)), m = ip4_addr_get_u32(netif_ip4_netmask(n));
  memcpy(&src, ip + 12, 4);
  return (src & m) != (a & m);   // inet: only the uplink's own subnet still answers
}

// Every received frame of every interface passes here, in its driver's thread, on its way
// into lwIP (linked with -Wl,--wrap=tcpip_input, Heltec builds): esp_netif gives the Wi-Fi
// and Ethernet netifs tcpip_input as their input function, and the HaLow driver (mmnetif)
// calls tcpip_input directly, so swapping netif->input never saw HaLow frames. A
// pass-through unless a gw / inet test fault is set on the uplink the frame came in on.
extern "C" err_t __real_tcpip_input(struct pbuf *p, struct netif *inp);
extern "C" err_t __wrap_tcpip_input(struct pbuf *p, struct netif *inp) {
  if (s_filterWant) {
    for (int k = 0; k < WAN_IF_COUNT; k++) {
      if (s_filterNif[k] != inp) continue;
      uint8_t f = s_fault[k];
      if ((f == ULF_GW || f == ULF_INET) && dropForFault(p, inp, f)) {
        pbuf_free(p);   // ERR_OK: the frame is ours, the driver must not free it again
        s_drops[k] = s_drops[k] + 1;
        return ERR_OK;
      }
      break;
    }
  }
  return __real_tcpip_input(p, inp);
}

// tcpip: note the netif of every uplink that had a gw / inet fault, for the input wrap. Kept
// until the reboot (a pass-through without a fault); looked up again on each new fault, in
// case the netif was re-added.
static void filterCb(void *) {
  for (int k = 0; k < WAN_IF_COUNT; k++)
    if (s_filterWant & 1 << k) s_filterNif[k] = netUplinkNetif(ulOf(k));
}

static void filterPost() {
  s_filterPending = tcpip_try_callback(filterCb, nullptr) != ERR_OK;
  if (s_filterPending) netCountCbFail();
}

// ---------------------------------------------------------------------------
// State, selection, standby (loop task)
// ---------------------------------------------------------------------------

static const char *stateName(uint8_t st) {
  static const char *const n[] = {"off", "absent", "cold", "down", "checking", "healthy", "failed", "refused"};
  return st < sizeof(n) / sizeof(n[0]) ? n[st] : "?";
}

static uint8_t tierOf(const UlEngine *e, WanIf w) {
  if (w == WAN_NONE) return 0;
  switch (e->s[wanIdx(w)].st) {
    case ULS_HEALTHY: return 3;
    case ULS_CHECKING: return 2;
    case ULS_FAILED: return 1;   // still linked
    default: return 0;
  }
}

static WanIf firstPresent() {
  WanIf o[WAN_IF_COUNT];
  int n = configUplinks(cfg, o);
  for (int i = 0; i < n; i++)
    if (netUplinkPresent(o[i])) return o[i];
  return WAN_NONE;
}

// A cold standby needs an uplink ahead of Wi-Fi to stand by for.
static bool coldEffective() { return cfg.ul.wifiCold && uplinksPresent(WAN_WIFI) && firstPresent() != WAN_WIFI; }

static void linkHold(WanIf w, bool on) {
  if (w == WAN_HALOW) netHalowHold(on);
  else if (w == WAN_WIFI) netWifiBlock(BLOCK_FAULT, on);
  else netEthPark(PARK_FAULT, on);
}

static void faultApply(int k, UlFault f) {
  UlFault was = (UlFault)s_fault[k];
  s_fault[k] = f;
  if ((was == ULF_LINK) != (f == ULF_LINK)) linkHold(ulOf(k), f == ULF_LINK);
  if (f == ULF_GW || f == ULF_INET) {   // the probes only see the fault; the data needs the filter
    s_filterWant = s_filterWant | 1 << k;
    filterPost();
  }
}

static void stateStep(UlEngine *e, int k, const UlSnap &sn, uint32_t now) {
  WanIf w = ulOf(k);
  UlS &s = e->s[k];
  uint8_t st = s.st;
  if (!configIsUplink(cfg, w)) {
    st = ULS_OFF;
  } else if (!netUplinkPresent(w)) {
    st = ULS_ABSENT;
  } else {
    bool linked = netUplinkLinked(w) && sn.ip;
    // A lease inside a LAN's subnet would shadow that LAN (and its hosts would pass as LAN
    // clients): never use it. A Wi-Fi client is also parked, then looks again after 10 min.
    int lan = linked ? netLanOverlap(sn.ip, sn.mask) : -1;
    if (lan >= 0) {
      if (sn.ip != s.refusedIp) {
        s.refusedIp = sn.ip;
        logf("uplink: %s refused: its subnet %s/%d overlaps the %s", wanIfName(w),
             IPAddress(sn.ip & sn.mask).toString().c_str(), __builtin_popcount(sn.mask), netLanLabel(lan));
      }
      s.overlap = lan;
      if (w == WAN_WIFI) {
        s.refusedUntil = now + REFUSE_MS;
        if (!s.refusedUntil) s.refusedUntil = 1;
        netWifiBlock(BLOCK_REFUSED, true);
      }
    } else if (s.refusedUntil) {
      if ((int32_t)(now - s.refusedUntil) >= 0) {
        s.refusedUntil = 0;
        logf("uplink: wifi refusal over, reconnecting to look at its subnet again");
        netWifiBlock(BLOCK_REFUSED, false);
      }
    } else {
      s.overlap = -1;
      if (linked) s.refusedIp = 0;
    }

    if (s.refusedUntil || lan >= 0) {
      st = ULS_REFUSED;
    } else if (w == WAN_WIFI && (netWifiBlocked() & BLOCK_COLD)) {
      st = ULS_COLD;
    } else if (!linked) {
      st = ULS_DOWN;
    } else {
      if (st < ULS_CHECKING || st == ULS_REFUSED) {   // (re)linked: only rounds from now on count
        st = ULS_CHECKING;
        s.rounds = sn.rounds;
      }
      if (sn.rounds != s.rounds) {
        s.rounds = sn.rounds;
        bool inet = configInetProbeOn(cfg);
        bool ok = inet ? sn.inOk == 1 : sn.gwOk != 0;   // no gateway to ask: the link is all there is
        if (ok) {
          s.fails = 0;
          if (s.oks < 255) s.oks++;
        } else {
          s.oks = 0;
          if (s.fails < 255) s.fails++;
        }
        if (st != ULS_HEALTHY && s.oks >= cfg.ul.okN) {
          st = ULS_HEALTHY;
        } else if (st != ULS_FAILED && s.fails >= cfg.ul.failN) {
          st = ULS_FAILED;
          logf("uplink: %s failed (%s probe %ux)", wanIfName(w), inet ? "internet" : "gateway", (unsigned)s.fails);
        }
      }
    }
  }
  if (st < ULS_CHECKING || st == ULS_REFUSED) s.fails = s.oks = 0;
  if (st != s.st) {
    s.st = st;
    s.sinceMs = now;
    s.healthySince = st == ULS_HEALTHY ? (now ? now : 1) : 0;
  }
}

static void switchReason(const UlEngine *e, WanIf cur, WanIf want, char *r, size_t n) {
  const char *c = wanIfName(cur);
  if (tierOf(e, cur) == tierOf(e, want)) {   // neither proven yet: the order decides
    snprintf(r, n, "%s is ahead in wan.order", wanIfName(want));
    return;
  }
  switch (cur == WAN_NONE ? ULS_OFF : e->s[wanIdx(cur)].st) {
    case ULS_FAILED:
      snprintf(r, n, "%s failed: %s probe %ux", c, configInetProbeOn(cfg) ? "internet" : "gateway", (unsigned)cfg.ul.failN);
      break;
    case ULS_DOWN: snprintf(r, n, "%s link down", c); break;
    case ULS_REFUSED: snprintf(r, n, "%s refused: subnet overlaps a LAN", c); break;
    case ULS_CHECKING: snprintf(r, n, "%s not healthy yet", c); break;
    default: snprintf(r, n, "%s unavailable", c); break;
  }
}

static void selectActive(UlEngine *e, uint32_t now) {
  WanIf ord[WAN_IF_COUNT];
  int n = configUplinks(cfg, ord), pc = n, pb = n;
  WanIf cur = netActiveWan(), want = cur, b = WAN_NONE;
  uint8_t tc = tierOf(e, cur), tb = 0;
  for (int k = 0; k < WAN_IF_COUNT; k++) e->s[k].failbackIn = -1;
  for (int i = 0; i < n; i++) {   // the best present uplink, the earlier one on a tie
    if (!netUplinkPresent(ord[i])) continue;
    if (ord[i] == cur) pc = i;
    uint8_t t = tierOf(e, ord[i]);
    if (t > tb) {
      b = ord[i];
      tb = t;
      pb = i;
    }
  }
  bool manual = false, failback = false;
  if (e->pin != WAN_NONE) {
    if (tierOf(e, e->pin) >= 2) {
      want = e->pin;
      manual = true;
    } else {
      logf("uplink: manual choice %s dropped (%s)", wanIfName(e->pin), stateName(e->s[wanIdx(e->pin)].st));
      e->pin = WAN_NONE;
    }
  }
  if (!manual && tb) {   // nothing usable: keep the current one
    if (tc < tb) {
      want = b;   // failover, or a better uplink: at once
    } else if (tc == tb && pb < pc) {
      if (tb == 3) {
        // Failback onto an earlier healthy uplink once it has been healthy for failback_s (no
        // hold right after the start, so the first usable uplink is left for the preferred
        // one at once), never onto one that just failed a round. failback_s 0: never later.
        UlS &bs = e->s[wanIdx(b)];
        uint32_t hold = e->booting ? 0 : (uint32_t)cfg.ul.failbackS * 1000, up = now - bs.healthySince;
        if ((e->booting || cfg.ul.failbackS) && !bs.fails) {
          if (up >= hold) {
            want = b;
            failback = true;
          } else {
            bs.failbackIn = (int32_t)((hold - up + 999) / 1000);
          }
        }
      } else if (tb == 2) {
        want = b;   // neither proven yet: the order decides
      }
    }
  }
  if (want == cur) return;
  // anti-flap: automatic switches at least 10 s apart (unless the current uplink is unusable)
  if (!manual && tc && e->lastSwitchMs && now - e->lastSwitchMs < ANTIFLAP_MS) return;
  char why[sizeof(e->last.reason)];
  if (manual) strlcpy(why, "manual", sizeof(why));
  else if (failback) snprintf(why, sizeof(why), "failback: %s healthy for %u s", wanIfName(want), (unsigned)((now - e->s[wanIdx(want)].healthySince) / 1000));
  else switchReason(e, cur, want, why, sizeof(why));
  netSetActiveWan(want);
  netScheduleRouting();   // moves the default route and the DNS, and flushes the DNS proxy (applyRoutingCb)
  clientsUplinkChanged();
  e->switches++;
  e->lastSwitchMs = now ? now : 1;
  e->last.atMs = e->lastSwitchMs;
  e->last.from = cur;
  e->last.to = want;
  strlcpy(e->last.reason, why, sizeof(e->last.reason));
  logf("wan: switched %s -> %s (%s)", wanIfName(cur), wanIfName(want), why);
}

// Cold Wi-Fi standby: the client connects only while it may be needed, which is when Wi-Fi
// is in use or chosen, or no other uplink is healthy (not during the first 30 s, while the
// uplinks ahead of it are still coming up). Parked again once not needed for 10 s.
static void coldStandby(UlEngine *e, uint32_t now) {
  if (!coldEffective()) {
    netWifiBlock(BLOCK_COLD, false);
    e->unwantSince = 0;
    return;
  }
  bool otherHealthy = uplinksOtherHealthy(WAN_WIFI) != WAN_NONE;
  bool starting = e->booting && now - e->bootMs < COLD_BOOT_MS;
  bool wanted = netActiveWan() == WAN_WIFI || e->pin == WAN_WIFI || (!otherHealthy && !starting);
  if (wanted) {
    e->unwantSince = 0;
    netWifiBlock(BLOCK_COLD, false);
    return;
  }
  if (!e->unwantSince) e->unwantSince = now ? now : 1;
  if (now - e->unwantSince >= COLD_PARK_MS) netWifiBlock(BLOCK_COLD, true);
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

// Before any interface starts: a DHCP lease can arrive on any of them from then on, and
// the dns_setserver wrap must know which servers came from which uplink.
void uplinksInit() {
  g_ulRecord = configUplinks(cfg) >= 2;
  if (!g_ulRecord) return;
  s_eng = (UlEngine *)(psramFound() ? heap_caps_calloc(1, sizeof(UlEngine), MALLOC_CAP_SPIRAM)
                                    : calloc(1, sizeof(UlEngine)));
  if (!s_eng) {
    logf("uplinks: no memory for the uplink engine; only the first uplink will be used");
    return;
  }
  for (int k = 0; k < WAN_IF_COUNT; k++) {
    s_eng->snap[k].gwOk = s_eng->snap[k].inOk = -1;   // no round closed yet
    s_eng->snap[k].gwAge = s_eng->snap[k].inAge = UINT32_MAX;   // no reply yet
    s_eng->s[k].overlap = -1;
    s_eng->s[k].failbackIn = -1;
  }
  s_eng->pin = WAN_NONE;
}

// All three interfaces have started (or failed to) by now. The first configured uplink in
// wan.order whose interface started is the active one; with two or more present, the engine
// switches between them from now on.
void uplinksDecide() {
  WanIf conf[WAN_IF_COUNT], pres[WAN_IF_COUNT];
  int nc = configUplinks(cfg, conf), np = 0;
  for (int i = 0; i < nc; i++)
    if (netUplinkPresent(conf[i])) pres[np++] = conf[i];
  netSetActiveWan(np ? pres[0] : configWanIf(cfg));
  g_ulMulti = s_eng && np >= 2;
  if (g_ulMulti) {
    uint32_t now = millis();
    s_eng->bootMs = now;
    s_eng->booting = true;
    s_eng->lastTick = now - 1000;   // first tick on the first netLoop pass
    char order[20] = "";            // "eth>halow>wifi" at most
    for (int i = 0; i < np; i++) {
      if (i) strlcat(order, ">", sizeof(order));
      strlcat(order, wanIfName(pres[i]), sizeof(order));
    }
    char fb[16];
    if (cfg.ul.failbackS) snprintf(fb, sizeof(fb), "%u s", (unsigned)cfg.ul.failbackS);
    else strlcpy(fb, "off", sizeof(fb));
    logf("net: uplinks=%s (%d present, internet probe %s, failback %s%s)", order, np, configInetProbeOn(cfg) ? "on" : "off",
         fb, !uplinksPresent(WAN_WIFI) || pres[0] == WAN_WIFI ? "" : coldEffective() ? ", Wi-Fi backup cold" : ", Wi-Fi backup hot");
  } else if (s_eng) {
    free(s_eng);
    s_eng = nullptr;
  }
  // wifiBegin parked a cold standby by the configuration; it stays parked only where a cold
  // standby applies (Ethernet ahead of Wi-Fi may not have started)
  if (!g_ulMulti || !coldEffective()) netWifiBlock(BLOCK_COLD, false);
  if (nc < 2) return;   // one uplink: its interface logged why it did not start
  for (int i = 0; i < nc; i++) {
    if (netUplinkPresent(conf[i])) continue;
    if (np == 1)
      logf("uplinks: %s is set as an uplink but its interface did not start; running on %s only",
           wanIfLabel(conf[i]), wanIfName(pres[0]));
    else
      logf("uplinks: %s is set as an uplink but its interface did not start; ignored", wanIfLabel(conf[i]));
  }
}

void uplinksBegin() {
  if (g_ulMulti) s_pcbPending = tcpip_try_callback(pcbCb, nullptr) != ERR_OK;
}

bool uplinksMulti() { return g_ulMulti; }

bool uplinksPresent(WanIf w) { return configIsUplink(cfg, w) && netUplinkPresent(w); }

void uplinksKick() { s_kick = true; }

// Wi-Fi starts before Ethernet, so this goes by the configuration: a cold standby with an
// uplink ahead of Wi-Fi in wan.order waits (uplinksDecide releases it if that one did not start).
bool uplinksWifiWantedAtBoot() { return !(cfg.ul.wifiCold && configUplinks(cfg) >= 2 && configWanIf(cfg) != WAN_WIFI); }

UlFault uplinksFaultOf(WanIf w) {
  int k = wanIdx(w);
  return k >= 0 && k < WAN_IF_COUNT ? (UlFault)s_fault[k] : ULF_NONE;
}

WanIf uplinksOtherHealthy(WanIf w) {
  UlEngine *e = s_eng;
  if (!e) return WAN_NONE;
  WanIf a = netActiveWan();
  if (a != w && tierOf(e, a) == 3) return a;
  for (int k = 0; k < WAN_IF_COUNT; k++)
    if (ulOf(k) != w && e->s[k].st == ULS_HEALTHY) return ulOf(k);
  return WAN_NONE;
}

// "HaLow is effectively top": an uplink ahead of it that is down, failed, refused, cold or
// absent (tiers 0-1) does not count, so HaLow is then the uplink the unit should be using.
bool uplinksHalowIsTop() {
  UlEngine *e = s_eng;
  if (!e) return true;
  for (int i = 0; i < WAN_IF_COUNT && cfg.ul.order[i] != WAN_HALOW; i++)
    if (tierOf(e, cfg.ul.order[i]) >= 2) return false;
  return true;
}

// From the snapshot the 1 s tick publishes. A gateway that drops pings while the internet
// probe gets through still counts as passing data.
bool uplinksHalowDataOk() {
  UlEngine *e = s_eng;
  if (!e || !s_pcb) return true;   // no probe socket: uplinks are judged by their link only
  uint32_t lim = (uint32_t)cfg.ul.probeS * 1000 + 2000, gw, in;
  portENTER_CRITICAL(&s_mux);
  gw = e->snap[wanIdx(WAN_HALOW)].gwAge;
  in = e->snap[wanIdx(WAN_HALOW)].inAge;
  portEXIT_CRITICAL(&s_mux);
  return gw <= lim || (configInetProbeOn(cfg) && in <= lim);
}

void uplinksLoop(uint32_t now) {
  UlEngine *e = s_eng;
  if (!e) return;
  bool tick = now - e->lastTick >= 1000;
  if (!tick && !s_kick) return;
  s_kick = false;
  if (tick) e->lastTick = now;
  if (e->booting && now - e->bootMs >= BOOT_FAILBACK_MS) e->booting = false;
  if (s_pcbPending) uplinksBegin();
  if (s_filterPending) filterPost();
  for (int k = 0; k < WAN_IF_COUNT; k++) {   // test faults are RAM-only and expire
    if (!s_fault[k] || (int32_t)(now - e->s[k].faultUntil) < 0) continue;
    logf("uplink: test fault %s on %s ended", kFaultName[s_fault[k]], wanIfName(ulOf(k)));
    faultApply(k, ULF_NONE);
  }
  UlSnap sn[WAN_IF_COUNT];
  portENTER_CRITICAL(&s_mux);
  memcpy(sn, e->snap, sizeof(sn));
  portEXIT_CRITICAL(&s_mux);
  for (int k = 0; k < WAN_IF_COUNT; k++) stateStep(e, k, sn[k], now);
  selectActive(e, now);
  coldStandby(e, now);
  if (tick && tcpip_try_callback(uplinksTickT, nullptr) != ERR_OK) netCountCbFail();
}

static bool parseUplink(const char *s, WanIf &w, String &err) {
  if (!wanIfFrom(s, w)) {
    err = String("unknown interface '") + s + "' (eth, halow or wifi)";
    return false;
  }
  if (!configIsUplink(cfg, w)) {
    err = String(wanIfName(w)) + " is not a configured uplink";
    return false;
  }
  return true;
}

static const char *notMulti() {
  return configUplinks(cfg) >= 2 ? "only one of the configured uplinks started" : "only one uplink is configured";
}

bool uplinksUse(const char *iface, String &err) {
  UlEngine *e = s_eng;
  if (!g_ulMulti || !e) {
    err = notMulti();
    return false;
  }
  WanIf w = WAN_NONE;
  if (strcasecmp(iface, "auto") && !parseUplink(iface, w, err)) return false;
  if (w != WAN_NONE && tierOf(e, w) < 2) {
    err = String(wanIfName(w)) + " is not usable now (state " + stateName(e->s[wanIdx(w)].st) + ")";
    return false;
  }
  if (w != e->pin) {
    e->pin = w;
    if (w == WAN_NONE) logf("uplink: back to automatic selection");
    else logf("uplink: manual choice %s", wanIfName(w));
  }
  s_kick = true;
  return true;
}

bool uplinksFault(const char *iface, const char *mode, uint32_t secs, String &err) {
  UlEngine *e = s_eng;
  if (!g_ulMulti || !e) {
    err = notMulti();
    return false;
  }
  WanIf w;
  if (!parseUplink(iface, w, err)) return false;
  if (!netUplinkPresent(w)) {
    err = String(wanIfName(w)) + " is absent (its interface did not start)";
    return false;
  }
  int f = 0;
  while (f <= ULF_INET && strcasecmp(mode, kFaultName[f])) f++;
  if (f > ULF_INET) {
    err = String("unknown fault '") + mode + "' (none, link, gw or inet)";
    return false;
  }
  if (f == ULF_LINK && w == WAN_HALOW && cfg.halow.mode != HALOW_STA) {
    err = "link fault not supported for a mesh point";
    return false;
  }
  if (!secs || secs > FAULT_MAX_S) {
    err = "secs must be a whole number between 1 and 3600";
    return false;
  }
  int k = wanIdx(w);
  uint8_t was = s_fault[k];
  faultApply(k, (UlFault)f);
  if (f) {
    uint32_t now = millis();
    e->s[k].faultSetMs = now ? now : 1;
    e->s[k].faultUntil = now + secs * 1000;
    logf("uplink: test fault %s on %s for %u s", kFaultName[f], wanIfName(w), (unsigned)secs);
  } else if (was) {
    logf("uplink: test fault %s on %s cleared", kFaultName[was], wanIfName(w));
  }
  s_kick = true;
  return true;
}

String uplinksCommand(const char *args) {
  if (!g_ulMulti) return String("ERR ") + notMulti();
  char buf[64];
  strlcpy(buf, args, sizeof(buf));
  char *save = nullptr, *a[5];
  for (int i = 0; i < 5; i++) a[i] = strtok_r(i ? nullptr : buf, " ", &save);
  String err;
  if (!a[0]) return "OK " + netUplinkStatusJson();
  if (!strcmp(a[0], "use") && a[1] && !a[2]) {
    if (!uplinksUse(a[1], err)) return "ERR " + err;
    return String("OK {\"pinned\":\"") + (s_eng->pin == WAN_NONE ? "" : wanIfName(s_eng->pin)) + "\"}";
  }
  if (!strcmp(a[0], "fault") && a[1] && a[2] && !a[4]) {
    uint32_t secs = FAULT_DEFAULT_S;
    if (a[3]) {
      char *end;
      unsigned long v = strtoul(a[3], &end, 10);
      secs = *end ? 0 : v > FAULT_MAX_S ? FAULT_MAX_S + 1 : (uint32_t)v;
    }
    if (!uplinksFault(a[1], a[2], secs, err)) return "ERR " + err;
    WanIf w;
    wanIfFrom(a[1], w);
    return String("OK {\"iface\":\"") + wanIfName(w) + "\",\"fault\":\"" + kFaultName[uplinksFaultOf(w)] + "\",\"secs\":" + secs + "}";
  }
  return "ERR usage: uplink [use <eth|halow|wifi|auto> | fault <eth|halow|wifi> <none|link|gw|inet> [secs]]";
}

static void addIp(cJSON *o, const char *k, uint32_t ip) { cJSON_AddStringToObject(o, k, IPAddress(ip).toString().c_str()); }

static void addNum(cJSON *o, const char *k, bool has, double v) {
  if (has) cJSON_AddNumberToObject(o, k, v);
  else cJSON_AddNullToObject(o, k);
}

static void addOk(cJSON *o, const char *k, int8_t ok) {
  if (ok < 0) cJSON_AddNullToObject(o, k);
  else cJSON_AddBoolToObject(o, k, ok == 1);
}

void uplinksStatusJson(cJSON *wan, cJSON *ups) {
  UlEngine *e = s_eng;
  if (!e) return;
  uint32_t now = millis();
  UlSnap sn[WAN_IF_COUNT];
  portENTER_CRITICAL(&s_mux);
  memcpy(sn, e->snap, sizeof(sn));
  portEXIT_CRITICAL(&s_mux);
  WanIf act = netActiveWan();
  uint8_t ast = act == WAN_NONE ? ULS_OFF : e->s[wanIdx(act)].st;
  cJSON_AddStringToObject(wan, "primary", wanIfName(firstPresent()));
  cJSON_AddStringToObject(wan, "health", ast == ULS_HEALTHY    ? "ok"
                                         : ast == ULS_CHECKING ? "checking"
                                         : ast == ULS_FAILED   ? "failed"
                                                               : "down");
  cJSON_AddStringToObject(wan, "pinned", e->pin == WAN_NONE ? "" : wanIfName(e->pin));
  cJSON_AddBoolToObject(wan, "inet_probe", configInetProbeOn(cfg));
  cJSON_AddNumberToObject(wan, "switches", e->switches);
  if (e->last.atMs) {
    cJSON *ls = cJSON_AddObjectToObject(wan, "last_switch");
    cJSON_AddStringToObject(ls, "from", wanIfName(e->last.from));
    cJSON_AddStringToObject(ls, "to", wanIfName(e->last.to));
    cJSON_AddStringToObject(ls, "reason", e->last.reason);
    cJSON_AddNumberToObject(ls, "at_s", e->last.atMs / 1000);
  } else {
    cJSON_AddNullToObject(wan, "last_switch");
  }
  int32_t fb = -1;
  for (int k = 0; k < WAN_IF_COUNT; k++)
    if (e->s[k].failbackIn >= 0) fb = e->s[k].failbackIn;
  addNum(wan, "failback_in_s", fb >= 0, fb);

  WanIf ord[WAN_IF_COUNT];
  int n = configUplinks(cfg, ord);
  bool cold = coldEffective();
  for (int i = 0; i < n; i++) {
    WanIf w = ord[i];
    int k = wanIdx(w);
    const UlS &s = e->s[k];
    const UlSnap &p = sn[k];
    bool probing = s.st == ULS_CHECKING || s.st == ULS_HEALTHY || s.st == ULS_FAILED;   // linked, results current
    uint8_t f = s_fault[k];
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "iface", wanIfName(w));
    cJSON_AddNumberToObject(o, "prio", i + 1);
    cJSON_AddBoolToObject(o, "active", w == act);
    cJSON_AddStringToObject(o, "state", stateName(s.st));
    cJSON_AddBoolToObject(o, "link", netUplinkLinked(w));
    cJSON_AddStringToObject(o, "proto", cfg.ul.ifs[k].dhcp ? "dhcp" : "static");
    addIp(o, "ip", p.ip);
    addIp(o, "mask", p.mask);
    addIp(o, "gw", p.gw);
    addIp(o, "dns1", (uint32_t)netUpstreamDnsFor(k, 0));
    addIp(o, "dns2", (uint32_t)netUpstreamDnsFor(k, 1));
    addOk(o, "gw_ok", probing ? p.gwOk : -1);
    addNum(o, "gw_rtt_ms", probing && p.gwOk == 1, p.gwRtt);
    addOk(o, "inet_ok", probing ? p.inOk : -1);
    addNum(o, "inet_rtt_ms", probing && p.inOk == 1, p.inRtt);
    cJSON_AddNumberToObject(o, "fails", s.fails);
    cJSON_AddNumberToObject(o, "oks", s.oks);
    cJSON_AddNumberToObject(o, "since_s", (now - s.sinceMs) / 1000);
    addNum(o, "healthy_s", s.healthySince, (now - s.healthySince) / 1000);
    addNum(o, "failback_in_s", s.failbackIn >= 0, s.failbackIn);
    cJSON_AddNumberToObject(o, "probes_sent", p.sent);
    cJSON_AddNumberToObject(o, "probes_ok", p.ok);
    cJSON_AddStringToObject(o, "standby", w == WAN_WIFI && cold ? "cold" : "hot");
    cJSON_AddStringToObject(o, "reason", w == WAN_WIFI && s.st == ULS_DOWN ? netWifiStaReason().c_str() : "");
    cJSON_AddStringToObject(o, "fault", kFaultName[f]);
    cJSON_AddNumberToObject(o, "fault_left_s", f && (int32_t)(s.faultUntil - now) > 0 ? (s.faultUntil - now) / 1000 : 0);
    cJSON_AddNumberToObject(o, "fault_set_s", f ? s.faultSetMs / 1000 : 0);
    cJSON_AddNumberToObject(o, "fault_drops", s_drops[k]);
    cJSON_AddStringToObject(o, "overlap", netLanLabel(s.overlap));
    bool same = false;   // allowed, but then both uplinks claim the same on-link subnet
    for (int j = 0; j < WAN_IF_COUNT; j++)
      if (j != k && p.ip && sn[j].ip && p.mask == sn[j].mask && (p.ip & p.mask) == (sn[j].ip & sn[j].mask)) same = true;
    cJSON_AddBoolToObject(o, "same_subnet", same);
    cJSON_AddItemToArray(ups, o);
  }
}

#endif
