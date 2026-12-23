#include "halow_if.h"   // keeps struct netif layout consistent (see netmgr.cpp)
#include <lwip/tcpip.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <lwip/ip.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/timeouts.h>

#include "portfwd.h"
#include "config.h"
#include "logbuf.h"
#include "netmgr.h"
#include "uplinks.h"
#include "tcprelay.h"
#include <esp_heap_caps.h>

// Everything below runs in the lwIP tcpip thread (lwIP callbacks, startCb,
// the sweep timer). The only cross-thread access is portFwdStatusJson(),
// which reads plain counters/flags (a torn read only affects the display).

static const int MAX_TCP_CONNS = 16;
static const int MAX_UDP_SESSIONS = 16;
static const uint32_t UDP_IDLE_MS = 60000;
static const uint32_t TCP_IDLE_MS = 30UL * 60 * 1000;   // backstop if keepalive never fires
static const uint32_t SWEEP_MS = 5000;

// Rules are snapshotted when the listeners start, so a config saved later
// (applied only at the next boot) can never change what a running listener does.
struct ActiveRule {
  bool udp;
  uint16_t extPort;
  uint32_t dstIp;
  uint16_t dstPort;
};
static ActiveRule s_rules[MAX_PORT_FORWARDS];
static uint8_t s_ruleCount = 0;

struct FwdStats { uint32_t in, out, back, conns, errs; };
static FwdStats s_stats[MAX_PORT_FORWARDS];

// ---------------------------------------------------------------------------
// TCP relay (tcprelay.h): `out` is the client that connected to the router, `in` our
// connection to the LAN host.
// ---------------------------------------------------------------------------

// The connection and session tables live in PSRAM, made by portFwdBegin only when there are rules
// (1.10.1: internal RAM is an AP's scarcest; most units have no forwards)
static RelayConn *s_conns = nullptr;   // [MAX_TCP_CONNS]
static struct tcp_pcb *s_tcpListen[MAX_PORT_FORWARDS];
static struct udp_pcb *s_udpListen[MAX_PORT_FORWARDS];

static void onRelayErr(RelayConn *c) { s_stats[c->tag].errs++; }
// toward the LAN host capped (RELAY_QUEUE_IN): a HaLow LAN must not take a whole send buffer at once
static const RelayOps kRelayOps = {TCP_IDLE_MS, nullptr, onRelayErr, RELAY_QUEUE_IN};

static err_t onAccept(void *arg, struct tcp_pcb *newpcb, err_t err) {
  int rule = (int)(intptr_t)arg;
  if (err != ERR_OK || !newpcb) return ERR_VAL;
  RelayConn *c = nullptr;
  for (int i = 0; i < MAX_TCP_CONNS; i++) if (!s_conns[i].used) { c = &s_conns[i]; break; }
  struct tcp_pcb *in = c ? tcp_new_ip_type(IPADDR_TYPE_V4) : nullptr;
  if (!in) {
    s_stats[rule].errs++;
    tcp_abort(newpcb);
    return ERR_ABRT;
  }
  relayInit(c, &kRelayOps, rule);
  s_stats[rule].conns++;
  relayAttach(c, &c->out, newpcb);
  relayAttach(c, &c->in, in);
  ip_addr_t dst;
  ip_addr_set_ip4_u32(&dst, s_rules[rule].dstIp);
  IP_SET_TYPE(&dst, IPADDR_TYPE_V4);
  if (relayConnectIn(c, &dst, s_rules[rule].dstPort) != ERR_OK) {
    s_stats[rule].errs++;
    relayAbort(c, newpcb);   // aborts `in`
    relayDetach(newpcb);
    tcp_abort(newpcb);
    return ERR_ABRT;
  }
  return ERR_OK;
}

// ---------------------------------------------------------------------------
// UDP relay: one session (with its own ephemeral socket toward the LAN host)
// per client address/port and the interface it came in on. The session socket
// is connected to the rule's destination, so only that host can send replies
// back through it.
// ---------------------------------------------------------------------------

struct UdpSess {
  bool used;
  int rule;
  ip_addr_t client;
  u16_t clientPort;
  uint8_t inIdx;    // netif_get_index() of the interface the client's datagrams come in on
  struct udp_pcb *in;
  uint32_t last;
  uint32_t local;   // our address they are sent to (network order)
};
static UdpSess *s_udp = nullptr;       // [MAX_UDP_SESSIONS]

static void udpEnd(UdpSess &s) {
  if (s.in) udp_remove(s.in);
  s.in = nullptr;
  s.used = false;
}

static void udpFromInside(void *arg, struct udp_pcb *, struct pbuf *p, const ip_addr_t *, u16_t) {
  UdpSess *s = (UdpSess *)arg;
  if (s && s->used) {
    s->last = sys_now();
    // With several uplinks the client may have come in over a standby uplink. Routing would send
    // the reply out of the active one, from an address the client never talked to (its NAT drops
    // that), so it goes back the way the client came, from the address the client used. TCP needs
    // nothing of the kind: a connection's pcb keeps that address and lwIP routes by it
    // (ip4_route_src_hook).
    struct netif *n = uplinksMulti() ? netif_get_by_index(s->inIdx) : nullptr;
    err_t err;
    if (n && s->local && netIsUplinkNetifT(n) && netif_is_up(n) && netif_is_link_up(n)) {
      ip_addr_t src;
      ip_addr_set_ip4_u32(&src, s->local);
      IP_SET_TYPE(&src, IPADDR_TYPE_V4);
      err = udp_sendto_if_src(s_udpListen[s->rule], p, &s->client, s->clientPort, n, &src);
    } else {
      err = udp_sendto(s_udpListen[s->rule], p, &s->client, s->clientPort);
    }
    if (err == ERR_OK) s_stats[s->rule].back++;
    else s_stats[s->rule].errs++;
  }
  pbuf_free(p);
}

static void udpFromOutside(void *arg, struct udp_pcb *, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
  int rule = (int)(intptr_t)arg;
  uint32_t now = sys_now();
  s_stats[rule].in++;
  struct netif *inp = ip_current_input_netif();   // set: lwIP calls this inside IP input
  uint8_t inIdx = netif_get_index(inp);
  UdpSess *s = nullptr, *freeS = nullptr, *oldest = nullptr;
  for (int xi = 0; xi < MAX_UDP_SESSIONS; xi++) {
    UdpSess &x = s_udp[xi];
    if (x.used && now - x.last > UDP_IDLE_MS) udpEnd(x);
    if (x.used && x.rule == rule && x.clientPort == port && x.inIdx == inIdx && ip_addr_cmp(&x.client, addr)) s = &x;
    if (!x.used && !freeS) freeS = &x;
    if (x.used && (!oldest || x.last < oldest->last)) oldest = &x;
  }
  ip_addr_t dst;
  ip_addr_set_ip4_u32(&dst, s_rules[rule].dstIp);
  IP_SET_TYPE(&dst, IPADDR_TYPE_V4);
  if (!s) {
    s = freeS;
    if (!s) { udpEnd(*oldest); s = oldest; }
    s->in = udp_new_ip_type(IPADDR_TYPE_V4);
    if (!s->in || udp_bind(s->in, IP4_ADDR_ANY, 0) != ERR_OK ||
        udp_connect(s->in, &dst, s_rules[rule].dstPort) != ERR_OK) {
      if (s->in) udp_remove(s->in);
      s->in = nullptr;
      s_stats[rule].errs++;
      pbuf_free(p);
      return;
    }
    udp_recv(s->in, udpFromInside, s);
    s->used = true;
    s->rule = rule;
    ip_addr_copy(s->client, *addr);
    s->clientPort = port;
    s->inIdx = inIdx;
    // a broadcast or multicast was sent to no address of ours: replies come from the receiving
    // interface's own (a broadcast is judged by the accepting interface, as udp_input does)
    const ip4_addr_t *d = ip4_current_dest_addr();
    bool bcast = ip4_addr_ismulticast(d) || ip4_addr_isbroadcast(d, ip_current_netif());
    s->local = ip4_addr_get_u32(bcast ? netif_ip4_addr(inp) : d);
  }
  s->last = now;
  if (udp_send(s->in, p) == ERR_OK) s_stats[rule].out++;
  else s_stats[rule].errs++;
  pbuf_free(p);
}

// Expire idle UDP sessions even when no new traffic arrives
static void sweepCb(void *) {
  uint32_t now = sys_now();
  for (int xi = 0; xi < MAX_UDP_SESSIONS; xi++) {
    UdpSess &x = s_udp[xi];
    if (x.used && now - x.last > UDP_IDLE_MS) udpEnd(x);
  }
  sys_timeout(SWEEP_MS, sweepCb, nullptr);
}

// ---------------------------------------------------------------------------

static void startCb(void *) {
  s_ruleCount = cfg.pfCount;
  for (int i = 0; i < s_ruleCount; i++) {
    const PortForward &r = cfg.pf[i];
    s_rules[i] = {r.udp, r.extPort, (uint32_t)r.dstIp, r.dstPort};
    if (!r.enabled) continue;
    bool ok = false;
    if (r.udp) {
      struct udp_pcb *u = udp_new_ip_type(IPADDR_TYPE_V4);
      if (u && udp_bind(u, IP4_ADDR_ANY, r.extPort) == ERR_OK) {
        udp_recv(u, udpFromOutside, (void *)(intptr_t)i);
        s_udpListen[i] = u;
        ok = true;
      } else if (u) udp_remove(u);
    } else {
      struct tcp_pcb *t = tcp_new_ip_type(IPADDR_TYPE_V4);
      if (t && tcp_bind(t, IP4_ADDR_ANY, r.extPort) == ERR_OK) {
        struct tcp_pcb *l = tcp_listen_with_backlog(t, 4);
        if (l) {
          tcp_arg(l, (void *)(intptr_t)i);
          tcp_accept(l, onAccept);
          s_tcpListen[i] = l;
          ok = true;
        } else tcp_close(t);
      } else if (t) tcp_close(t);
    }
    logf("fw: %s :%u -> %s:%u %s", r.udp ? "udp" : "tcp", r.extPort, r.dstIp.toString().c_str(), r.dstPort,
         ok ? "listening" : "FAILED (port in use?)");
  }
  sys_timeout(SWEEP_MS, sweepCb, nullptr);
}

void portFwdBegin() {
  if (cfg.pfCount && !s_conns) {
    s_conns = (RelayConn *)heap_caps_calloc(MAX_TCP_CONNS, sizeof(RelayConn), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_udp = (UdpSess *)heap_caps_calloc(MAX_UDP_SESSIONS, sizeof(UdpSess), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_conns) s_conns = (RelayConn *)calloc(MAX_TCP_CONNS, sizeof(RelayConn));   // no PSRAM
    if (!s_udp) s_udp = (UdpSess *)calloc(MAX_UDP_SESSIONS, sizeof(UdpSess));
  }
  memset(s_tcpListen, 0, sizeof(s_tcpListen));
  memset(s_udpListen, 0, sizeof(s_udpListen));
  memset(s_stats, 0, sizeof(s_stats));
  if (cfg.pfCount && (!s_conns || !s_udp)) {
    logf("fw: out of memory, port forwards off");
    return;
  }
  if (cfg.pfCount) tcpip_callback(startCb, nullptr);
}

String portFwdStatusJson() {
  String out = "[";
  for (int i = 0; i < s_ruleCount; i++) {
    int active = 0;
    for (int k = 0; s_conns && k < MAX_TCP_CONNS; k++) if (s_conns[k].used && s_conns[k].tag == i) active++;
    for (int k = 0; s_udp && k < MAX_UDP_SESSIONS; k++) if (s_udp[k].used && s_udp[k].rule == i) active++;
    bool listening = s_rules[i].udp ? s_udpListen[i] != nullptr : s_tcpListen[i] != nullptr;
    const FwdStats &st = s_stats[i];
    if (i) out += ',';
    out += "{\"listening\":" + String(listening ? "true" : "false") + ",\"sessions\":" + String(active) +
           ",\"conns\":" + String(st.conns) + ",\"pkts_in\":" + String(st.in) + ",\"pkts_out\":" + String(st.out) +
           ",\"pkts_back\":" + String(st.back) + ",\"errors\":" + String(st.errs) + "}";
  }
  return out + "]";
}
