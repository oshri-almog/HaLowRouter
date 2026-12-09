// Link status probes. See linkprobe.h.
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers.
#include "halow_if.h"
#include "linkprobe.h"
#include "ulprobe.h"
#include "netmgr.h"
#include "config.h"
#include "halow_sta.h"
#include "logbuf.h"
#include <lwip/tcpip.h>
#include <lwip/raw.h>
#include <lwip/ip.h>
#include <lwip/etharp.h>
#include <lwip/inet_chksum.h>
#include <lwip/prot/icmp.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

// The probes read struct netif fields, so its layout must be the precompiled lwIP's.
static_assert(LWIP_NETIF_LINK_CALLBACK == 1, "struct netif layout must match the precompiled lwIP");

static const uint16_t PROBE_DATA = 16;
static const uint32_t PERIOD_MS = 5000;     // one echo per target
static const uint32_t EXPIRE_MS = 30000;    // results live this long after the last probe
static const uint32_t SKEW_MS = 5000;       // a stamp this far ahead of `now` is age 0
static const uint32_t WATCH_MAX_S = 60;
static const int LP_PER_TICK = 10;          // echoes per 1 s tick: 48 devices + the gateway fit in 5 s
static const int UP = LP_DEV_MAX;           // the uplink gateway's slot
static const int SLOTS = LP_DEV_MAX + 1;
static const uint16_t SEQ_MAGIC = 0x4C00;   // echo sequence number: magic | slot
static const uint8_t LAN_UPLINK = 0x80;     // the gateway slot's lan: this | wanIdx

struct LpTgt {
  uint8_t lan;
  uint8_t mac[6];
  uint32_t ip;   // network order
};

// tcpip thread only, per slot
struct LpT {
  bool used;
  bool got;              // the open echo was answered
  uint8_t lan;           // ClientIf, or LAN_UPLINK | wanIdx
  uint8_t mac[6];        // all zero for the gateway
  uint8_t hist, cnt;     // closed echoes, newest in bit 0 (1 = answered); cnt <= 8
  uint16_t id;           // the open echo's id (random)
  uint16_t rtt;          // ms, of the latest reply
  uint32_t ip;           // network order
  struct netif *nif;     // the open echo went out on it
  uint32_t sentAt;       // millis() of the open echo, 0 = none open
  uint32_t nextAt;       // the next echo is due, 0 = now
  uint32_t measAt;       // the values last changed (a reply or a close), 0 = never
  uint32_t replyAt;      // millis() of the latest reply, 0 = none
};

struct LpSnapE {
  bool used, hasRtt, hasLoss;
  uint8_t lan, loss;
  uint8_t mac[6];
  uint16_t rtt;
  uint32_t ip;
  uint32_t measAt;       // the newest measurement (millis()), 0 = never measured
  uint32_t rttAt;        // rtt's reply (millis()), 0 = none
};

struct LpState {
  // loop task
  LpTgt tgtL[LP_DEV_MAX];
  int tgtLn;
  LpSnapE view[SLOTS];   // this second's copy of snap
  uint8_t viewGwMac[6];
  bool viewGwMacOk;
  // s_mux: loop -> tcpip
  LpTgt tgt[LP_DEV_MAX];
  int tgtN;
  bool useUl;            // ulprobe probes the active uplink: no echo of ours to its gateway
  bool stop;             // the watch ended: remove the PCB, forget the slots
  // s_mux: tcpip -> loop
  LpSnapE snap[SLOTS];
  uint8_t gwMac[6];      // the active uplink gateway's ARP entry (a mesh point's peer)
  bool gwMacOk;
  // tcpip thread
  LpTgt work[LP_DEV_MAX];
  LpT t[SLOTS];
  LpSnapE pub[SLOTS];
  uint8_t rr;            // where the next tick starts sending (fair under LP_PER_TICK)
};

// Allocated (PSRAM first) at the first watch and kept: a unit nobody watches pays a pointer.
static LpState *s_s = nullptr;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static struct raw_pcb *s_pcb = nullptr;   // tcpip: the probes' ICMP socket, only while watched
static bool s_pcbWarned = false;          // tcpip

// loop task
static uint32_t s_until = 0;              // the watch ends (millis())
static bool s_watching = false;
static bool s_posted = false;             // a watched tick went out since the last stop
static uint32_t s_watchedAt = 0;          // the last watched second
static int8_t s_rssi = 0;
// the uplink from ulprobe's rounds (loop task)
static struct {
  bool on;
  WanIf w;
  uint32_t rounds;
  uint8_t hist, cnt;
  uint32_t measAt;
} s_ul;

static void *psAlloc(size_t n) {   // PSRAM first: internal RAM is kept for HaLow / lwIP
  void *p = heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : calloc(1, n);
}

// a tcpip stamp can be a little later than the loop task's `now`: that is age 0, not ~49 days.
// Anything else reads as old, however old (a stale stamp never comes back as fresh).
static uint32_t ageMs(uint32_t now, uint32_t t) {
  uint32_t a = now - t;
  return a > 0xFFFFFFFFu - SKEW_MS ? 0 : a;
}

static uint8_t lossOf(uint8_t hist, uint8_t cnt, bool &has) {
  has = cnt > 0;
  if (!cnt) return 0;
  uint8_t m = cnt >= 8 ? 0xFF : (uint8_t)((1u << cnt) - 1);
  return (uint8_t)((cnt - __builtin_popcount(hist & m)) * 100 / cnt);
}

// ---------------------------------------------------------------------------
// Probes (tcpip thread)
// ---------------------------------------------------------------------------

static void slotInit(LpT &t, uint8_t lan, const uint8_t *mac, uint32_t ip) {
  memset(&t, 0, sizeof(t));
  t.used = true;
  t.lan = lan;
  if (mac) memcpy(t.mac, mac, 6);
  t.ip = ip;
}

// The open echo's outcome goes into the history.
static void slotClose(LpT &t, uint32_t now) {
  if (!t.sentAt) return;
  t.hist = (uint8_t)(t.hist << 1 | (t.got ? 1 : 0));
  if (t.cnt < 8) t.cnt++;
  t.sentAt = 0;
  t.got = false;
  t.measAt = now;
}

static void lpSend(LpT &t, int k, struct netif *n, uint32_t now) {
  struct pbuf *p = pbuf_alloc(PBUF_IP, sizeof(struct icmp_echo_hdr) + PROBE_DATA, PBUF_RAM);
  if (!p) return;   // no echo open: says nothing about the link
  struct icmp_echo_hdr *h = (struct icmp_echo_hdr *)p->payload;
  memset(h, 0, p->len);
  ICMPH_TYPE_SET(h, ICMP_ECHO);
  // a random id for every echo: esp-lwip's NAPT files echoes by id (see ulprobe.cpp probeSend)
  t.id = (uint16_t)esp_random();
  h->id = lwip_htons(t.id);
  h->seqno = lwip_htons((uint16_t)(SEQ_MAGIC | k));
  h->chksum = inet_chksum(h, p->len);
  t.nif = n;
  t.sentAt = now;
  t.got = false;
  ip_addr_t d;
  ip_addr_set_ip4_u32(&d, t.ip);
  // out of that interface with its own address: a device on one LAN is never probed through
  // another, and the gateway through the active uplink
  raw_sendto_if_src(s_pcb, p, &d, n, netif_ip_addr4(n));   // a failed send is a lost echo
  pbuf_free(p);
}

// Raw input runs before ip4_input strips the IP header: p starts at it. Only a reply to a slot's
// open echo (its id, from its address, on its netif) is eaten; anything else returns 0 and goes
// on to the other raw PCBs and lwIP's ICMP code.
static u8_t lpRecv(void *, struct raw_pcb *, struct pbuf *p, const ip_addr_t *src) {
  LpState *s = s_s;
  uint8_t vhl;
  if (!s || !IP_IS_V4(src) || pbuf_copy_partial(p, &vhl, 1, 0) != 1) return 0;
  struct icmp_echo_hdr h;
  if (pbuf_copy_partial(p, &h, sizeof(h), (vhl & 0x0F) * 4) != sizeof(h)) return 0;
  if (ICMPH_TYPE(&h) != ICMP_ER) return 0;
  uint16_t seq = lwip_ntohs(h.seqno);
  int k = seq & 0xFF;
  if ((seq & 0xFF00) != SEQ_MAGIC || k >= SLOTS) return 0;
  LpT &t = s->t[k];
  if (!t.used || !t.sentAt || t.got || lwip_ntohs(h.id) != t.id || ip_current_input_netif() != t.nif ||
      ip4_addr_get_u32(ip_2_ip4(src)) != t.ip)
    return 0;
  pbuf_free(p);
  uint32_t now = millis(), rtt = now - t.sentAt;
  t.rtt = rtt > 60000 ? 60000 : (uint16_t)rtt;
  t.got = true;
  t.measAt = t.replyAt = now ? now : 1;
  return 1;
}

// Every second while watched (posted by linkProbeLoop): match the targets to slots, send the
// echoes that are due, publish the snapshot.
extern "C" void linkProbeTickT(void *) {
  LpState *s = s_s;
  if (!s) return;
  portENTER_CRITICAL(&s_mux);
  bool stop = s->stop, useUl = s->useUl;
  int n = s->tgtN;
  memcpy(s->work, s->tgt, sizeof(LpTgt) * n);
  portEXIT_CRITICAL(&s_mux);
  if (stop) {   // the snapshot stays: its values expire by age
    if (s_pcb) raw_remove(s_pcb);
    s_pcb = nullptr;
    memset(s->t, 0, sizeof(s->t));
    return;
  }
  if (!s_pcb) {
    s_pcb = raw_new_ip_type(IPADDR_TYPE_V4, IP_PROTO_ICMP);
    if (s_pcb) {
      raw_recv(s_pcb, lpRecv, nullptr);
    } else if (!s_pcbWarned) {
      s_pcbWarned = true;
      logf("clients: no raw socket for the link probes; link status unknown");
    }
  }
  uint32_t now = millis();
  if (!now) now = 1;

  // targets -> slots by (LAN, MAC); a new address starts its slot over
  bool keep[LP_DEV_MAX] = {false};
  for (int i = 0; i < n; i++) {
    const LpTgt &g = s->work[i];
    int k = -1, fr = -1;
    for (int j = 0; j < LP_DEV_MAX && k < 0; j++) {
      const LpT &t = s->t[j];
      if (!t.used) {
        if (fr < 0) fr = j;
      } else if (t.lan == g.lan && !memcmp(t.mac, g.mac, 6)) {
        k = j;
      }
    }
    if (k < 0 && fr < 0) continue;
    if (k < 0) slotInit(s->t[k = fr], g.lan, g.mac, g.ip);
    else if (s->t[k].ip != g.ip) slotInit(s->t[k], g.lan, g.mac, g.ip);
    keep[k] = true;
  }
  for (int j = 0; j < LP_DEV_MAX; j++)
    if (s->t[j].used && !keep[j]) memset(&s->t[j], 0, sizeof(LpT));

  // the active uplink's gateway
  WanIf w = netActiveWan();
  struct netif *un = netUplinkNetif(w);
  bool unUp = un && netif_is_up(un) && netif_is_link_up(un) && ip4_addr_get_u32(netif_ip4_addr(un));
  uint32_t gw = unUp ? ip4_addr_get_u32(netif_ip4_gw(un)) : 0;
  uint8_t gwMac[6] = {0};
  bool gwMacOk = false;
  if (gw) {
    ip4_addr_t a;
    ip4_addr_set_u32(&a, gw);
    struct eth_addr *ea = nullptr;
    const ip4_addr_t *ia = nullptr;
    if (etharp_find_addr(un, &a, &ea, &ia) >= 0 && ea) {
      memcpy(gwMac, ea->addr, 6);
      gwMacOk = true;
    }
  }
  LpT &u = s->t[UP];
  uint8_t ulan = (uint8_t)(LAN_UPLINK | (wanIdx(w) & 0x7F));
  if (!gw || useUl) memset(&u, 0, sizeof(u));
  else if (!u.used || u.ip != gw || u.lan != ulan) slotInit(u, ulan, nullptr, gw);
  // A HaLow scan takes the station off channel: void the open echo (no close; a late reply
  // fails lpRecv's checks) and send none.
  bool scan = w == WAN_HALOW && halowScanBusy();
  if (scan && u.used && u.sentAt) {
    u.sentAt = 0;
    u.got = false;
  }

  int sent = 0, start = s->rr % SLOTS;
  for (int i = 0; i < SLOTS; i++) {
    int k = (start + i) % SLOTS;
    LpT &t = s->t[k];
    if (!t.used || (t.nextAt && (int32_t)(now - t.nextAt) < 0) || (k == UP && scan)) continue;
    if (sent >= LP_PER_TICK) {   // the rest go first in the next tick
      s->rr = (uint8_t)k;
      break;
    }
    slotClose(t, now);
    uint32_t nx = now + PERIOD_MS;
    t.nextAt = nx ? nx : 1;
    struct netif *nif = k == UP ? un : netLanNetif(t.lan);
    if (!s_pcb || !nif || !netif_is_up(nif) || !ip4_addr_get_u32(netif_ip4_addr(nif))) continue;
    lpSend(t, k, nif, now);
    sent++;
  }

  // publish: computed here, copied under the lock
  for (int k = 0; k < SLOTS; k++) {
    const LpT &t = s->t[k];
    LpSnapE &e = s->pub[k];
    memset(&e, 0, sizeof(e));
    if (!t.used) continue;
    e.used = true;
    e.lan = t.lan;
    memcpy(e.mac, t.mac, 6);
    e.ip = t.ip;
    // an answered open echo counts at once (the first reply shows 0% without waiting 5 s)
    uint8_t h = t.hist, c = t.cnt;
    if (t.sentAt && t.got) {
      h = (uint8_t)(h << 1 | 1);
      if (c < 8) c++;
    }
    e.loss = lossOf(h, c, e.hasLoss);
    uint8_t m = c >= 8 ? 0xFF : (uint8_t)((1u << c) - 1);
    e.hasRtt = (h & m) != 0;   // a reply within the window: its RTT is the latest one
    e.rtt = t.rtt;
    e.rttAt = t.replyAt;
    e.measAt = t.measAt;
  }
  portENTER_CRITICAL(&s_mux);
  memcpy(s->snap, s->pub, sizeof(s->snap));
  memcpy(s->gwMac, gwMac, 6);
  s->gwMacOk = gwMacOk;
  portEXIT_CRITICAL(&s_mux);
}

// ---------------------------------------------------------------------------
// Public (loop task)
// ---------------------------------------------------------------------------

// An expired watch is cleared at the first look (every caller is on the loop task), so s_until is
// never compared again once now has moved 2^31 ms past it and the difference reads positive.
static bool watchingAt(uint32_t now) {
  if (s_watching && (int32_t)(s_until - now) <= 0) s_watching = false;
  return s_watching;
}

bool linkProbeWatch(uint32_t secs) {
  if (!secs) return false;
  if (secs > WATCH_MAX_S) secs = WATCH_MAX_S;
  uint32_t now = millis(), u = now + secs * 1000;
  bool began = !watchingAt(now);
  if (began || (int32_t)(u - s_until) > 0) s_until = u;
  s_watching = true;
  return began;
}

// Whole seconds, rounded down: a unit that hears its own watch back from a neighbour (now + w)
// never moves the end later, as the transit time only adds to what was cut off.
uint32_t linkProbeWatchLeftS() {
  uint32_t now = millis();
  return watchingAt(now) ? (s_until - now) / 1000 : 0;
}

bool linkProbeWant(uint32_t now) {
  if (!watchingAt(now)) return false;
  if (!s_s) {
    static bool warned = false;
    s_s = (LpState *)psAlloc(sizeof(LpState));
    if (!s_s) {
      if (!warned) logf("clients: no memory for the link probes; link status unknown");
      warned = true;
      return false;
    }
  }
  s_s->tgtLn = 0;
  return true;
}

void linkProbeTarget(uint8_t lan, const uint8_t mac[6], uint32_t ip) {
  LpState *s = s_s;
  if (!s || !ip || s->tgtLn >= LP_DEV_MAX) return;
  LpTgt &g = s->tgtL[s->tgtLn++];
  g.lan = lan;
  memcpy(g.mac, mac, 6);
  g.ip = ip;
}

// The uplink's gateway as ulprobe measures it: its gateway RTT (a reply within the last 8 rounds,
// and never older than the expiry), and the loss over its last 8 closed rounds that asked the
// gateway. Written into view[UP] (empty then: the tick leaves the gateway to ulprobe).
static void ulFold(LpState *s, WanIf w, const UlProbeSnap &sn, uint32_t now) {
  if (!s_ul.on || s_ul.w != w) {
    memset(&s_ul, 0, sizeof(s_ul));
    s_ul.on = true;
    s_ul.w = w;
    s_ul.rounds = sn.rounds;   // a round closed before now is not this watch's
  } else if (sn.rounds != s_ul.rounds) {
    s_ul.rounds = sn.rounds;
    if (sn.gwOk >= 0) {
      s_ul.hist = (uint8_t)(s_ul.hist << 1 | (sn.gwOk == 1 ? 1 : 0));
      if (s_ul.cnt < 8) s_ul.cnt++;
      s_ul.measAt = now ? now : 1;
    }
  }
  LpSnapE &e = s->view[UP];
  memset(&e, 0, sizeof(e));
  uint32_t win = 8 * (uint32_t)cfg.ul.probeS * 1000 + 2000;
  if (win > EXPIRE_MS) win = EXPIRE_MS;
  e.hasRtt = sn.gwAge <= win;
  e.rtt = sn.gwRtt;
  if (e.hasRtt) e.rttAt = now - sn.gwAge ? now - sn.gwAge : 1;
  e.loss = lossOf(s_ul.hist, s_ul.cnt, e.hasLoss);
  // the age is the newest measurement's: the last reply or the last closed round (a gateway that
  // stopped answering keeps showing its rising loss, not unknown)
  e.measAt = e.rttAt;
  if (e.hasLoss && (!e.measAt || (int32_t)(s_ul.measAt - e.measAt) > 0)) e.measAt = s_ul.measAt;
  e.used = e.hasRtt || e.hasLoss;
}

void linkProbeLoop(uint32_t now) {
  bool watched = watchingAt(now);
  if (!watched) s_rssi = 0;
  LpState *s = s_s;
  if (!s) return;   // the state never came (no memory): watchingAt has still ended the watch
  WanIf w = netActiveWan();
  UlProbeSnap sn;
  bool useUl = ulProbeSnap(w, sn) && ulProbeEngine(w) != ULP_NO_SOCKET;
  if (watched) {
    s_watchedAt = now ? now : 1;
    portENTER_CRITICAL(&s_mux);
    memcpy(s->tgt, s->tgtL, sizeof(LpTgt) * s->tgtLn);
    s->tgtN = s->tgtLn;
    s->useUl = useUl;
    s->stop = false;
    portEXIT_CRITICAL(&s_mux);
    if (tcpip_try_callback(linkProbeTickT, nullptr) == ERR_OK) s_posted = true;
    else netCountCbFail();
  }
  if (!watched && s_posted) {
    portENTER_CRITICAL(&s_mux);
    s->stop = true;
    portEXIT_CRITICAL(&s_mux);
    if (tcpip_try_callback(linkProbeTickT, nullptr) == ERR_OK) s_posted = false;
    else netCountCbFail();
  }
  // The watch has been over for longer than the expiry: drop what is left, so an old stamp
  // never looks fresh again once millis() wraps. The stop tick went out and never writes snap;
  // the 2 s let a watched tick still queued finish first.
  if (!watched && !s_posted && s_watchedAt && now - s_watchedAt > EXPIRE_MS + 2000) {
    portENTER_CRITICAL(&s_mux);
    memset(s->snap, 0, sizeof(s->snap));
    s->gwMacOk = false;
    portEXIT_CRITICAL(&s_mux);
    s_watchedAt = 0;
  }
  // this second's results
  portENTER_CRITICAL(&s_mux);
  memcpy(s->view, s->snap, sizeof(s->view));
  memcpy(s->viewGwMac, s->gwMac, 6);
  s->viewGwMacOk = s->gwMacOk;
  portEXIT_CRITICAL(&s_mux);
  if (useUl && s_watchedAt && now - s_watchedAt <= EXPIRE_MS) ulFold(s, w, sn, now);
  else s_ul.on = false;
  // our own reading of the parent (loop task: the HaLow station's driver calls belong here on
  // Heltec; Morse reads the halow task's snapshot)
  if (watched) s_rssi = netUplinkRssi(s->viewGwMacOk ? s->viewGwMac : nullptr);
}

static bool resultOf(const LpSnapE &e, LpResult &r) {
  if (!e.used || !e.measAt) return false;
  uint32_t now = millis(), age = ageMs(now, e.measAt);
  // an RTT older than the expiry is never shown, even next to a fresh loss
  bool rtt = e.hasRtt && e.rttAt && ageMs(now, e.rttAt) <= EXPIRE_MS;
  if (age > EXPIRE_MS || !(rtt || e.hasLoss)) return false;
  r.hasRtt = rtt;
  r.hasLoss = e.hasLoss;
  r.rttMs = e.rtt;
  r.lossPct = e.loss;
  r.ageS = age / 1000;
  return true;
}

bool linkProbeDevice(uint8_t lan, const uint8_t mac[6], uint32_t ip, LpResult &r) {
  const LpState *s = s_s;
  if (!s || !ip) return false;
  for (int k = 0; k < LP_DEV_MAX; k++) {
    const LpSnapE &e = s->view[k];
    if (e.used && e.lan == lan && e.ip == ip && !memcmp(e.mac, mac, 6)) return resultOf(e, r);
  }
  return false;
}

bool linkProbeUplink(LpResult &r) { return s_s && resultOf(s_s->view[UP], r); }

int8_t linkProbeUplinkRssi() { return s_rssi; }
