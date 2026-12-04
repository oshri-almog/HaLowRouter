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
// TCP relay
//
// Each relayed connection has two sides: `out` (the client that connected to
// the router) and `in` (our connection to the LAN host). Data received on one
// side is queued in that side's `pending` chain and acknowledged (tcp_recved)
// only once it has been handed to the other side's send buffer.
//
// Close handling: when a side's FIN arrives (eof) and everything it sent has
// been forwarded, the other side's TX is shut (tcp_shutdown). Once a side has
// both received FIN and had its TX shut, its pcb is closed and forgotten
// immediately, so we never hold a pointer to a pcb lwIP may later free on its
// own (TIME_WAIT reaping). The connection slot is freed when both pcbs are gone.
// ---------------------------------------------------------------------------

struct TcpConn;
struct Side {
  struct tcp_pcb *pcb;
  struct pbuf *pending;   // received on this side, not yet written to the peer
  uint16_t off;           // bytes of pending->payload already written
  bool eof;               // FIN received on this side
  bool txShut;            // we shut our TX toward this side
  TcpConn *conn;
};
struct TcpConn {
  bool used;
  int rule;
  bool inConnected;
  uint32_t lastActive;
  Side out;
  Side in;
};

static TcpConn s_conns[MAX_TCP_CONNS];
static struct tcp_pcb *s_tcpListen[MAX_PORT_FORWARDS];
static struct udp_pcb *s_udpListen[MAX_PORT_FORWARDS];

static Side &peerOf(Side *s) { return s == &s->conn->out ? s->conn->in : s->conn->out; }

static void detach(struct tcp_pcb *pcb) {
  tcp_arg(pcb, nullptr);
  tcp_recv(pcb, nullptr);
  tcp_sent(pcb, nullptr);
  tcp_err(pcb, nullptr);
  tcp_poll(pcb, nullptr, 0);
}

static void freePending(Side *s) {
  if (s->pending) { pbuf_free(s->pending); s->pending = nullptr; }
  s->off = 0;
}

// Close one side gracefully once it is finished in both directions.
static void closeIfDone(Side *s) {
  if (!s->pcb || !s->eof || !s->txShut) return;
  detach(s->pcb);
  if (tcp_close(s->pcb) == ERR_OK) {
    s->pcb = nullptr;
  } else {
    // out of memory for the FIN: keep the pcb, reattach and retry on the next poll
    tcp_arg(s->pcb, s);
  }
}

static void maybeFreeConn(TcpConn *c) {
  if (c->used && !c->out.pcb && !c->in.pcb) {
    freePending(&c->out);
    freePending(&c->in);
    c->used = false;
  }
}

// Hard teardown of every pcb except `self` (which the caller aborts or which
// lwIP has already freed).
static void connAbort(TcpConn *c, struct tcp_pcb *self) {
  for (Side *s : {&c->out, &c->in}) {
    if (s->pcb && s->pcb != self) {
      detach(s->pcb);
      tcp_abort(s->pcb);
    }
    s->pcb = nullptr;
    freePending(s);
  }
  c->used = false;
}

static void pump(Side *src) {
  TcpConn *c = src->conn;
  if (!c->used) return;
  Side &dst = peerOf(src);
  bool dstReady = dst.pcb && !dst.txShut && (&dst == &c->out || c->inConnected);
  if (dstReady) {
    bool wrote = false;
    while (src->pending) {
      struct pbuf *q = src->pending;
      uint16_t chunk = q->len - src->off;
      uint16_t avail = tcp_sndbuf(dst.pcb);
      if (chunk > avail) chunk = avail;
      if (!chunk && q->len) break;
      if (chunk && tcp_write(dst.pcb, (uint8_t *)q->payload + src->off, chunk, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
      wrote = wrote || chunk;
      if (src->pcb && chunk) tcp_recved(src->pcb, chunk);
      src->off += chunk;
      if (src->off >= q->len) {
        src->pending = q->next;
        if (q->next) pbuf_ref(q->next);
        pbuf_free(q);
        src->off = 0;
      }
      c->lastActive = sys_now();
    }
    if (wrote) tcp_output(dst.pcb);
  }
  // Propagate a half-close once everything from src has been forwarded
  if (src->eof && !src->pending && dst.pcb && !dst.txShut && (&dst == &c->out || c->inConnected)) {
    tcp_shutdown(dst.pcb, 0, 1);
    dst.txShut = true;
  }
  // A side whose peer is gone can never deliver what it still holds
  if (!dst.pcb && src->pending) freePending(src);
  if (!dst.pcb && !dst.pending && src->pcb && !src->txShut) {
    tcp_shutdown(src->pcb, 0, 1);
    src->txShut = true;
  }
  closeIfDone(&dst);
  closeIfDone(src);
  maybeFreeConn(c);
}

static err_t onRecv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
  Side *s = (Side *)arg;
  if (!s) { if (p) { tcp_recved(pcb, p->tot_len); pbuf_free(p); } return ERR_OK; }
  s->conn->lastActive = sys_now();
  if (!p) {
    s->eof = true;
  } else {
    if (s->pending) pbuf_cat(s->pending, p);
    else s->pending = p;
  }
  pump(s);
  return ERR_OK;
}

static err_t onSent(void *arg, struct tcp_pcb *, u16_t) {
  Side *s = (Side *)arg;   // room in s's send buffer -> push data waiting on the peer
  if (s && s->conn->used) pump(&peerOf(s));
  return ERR_OK;
}

static void onErr(void *arg, err_t err) {
  Side *s = (Side *)arg;   // lwIP has already freed s->pcb
  if (!s || !s->conn->used) return;
  s->pcb = nullptr;
  TcpConn *c = s->conn;
  if (err == ERR_CLSD) {
    // Graceful end (our FIN on this side was ACKed in LAST_ACK): keep delivering
    // whatever this side already sent us to the peer.
    s->eof = true;
    s->txShut = true;
    pump(s);
    maybeFreeConn(c);
    return;
  }
  if (c->used) s_stats[c->rule].errs++;
  connAbort(c, nullptr);
}

static err_t onPoll(void *arg, struct tcp_pcb *pcb) {
  Side *s = (Side *)arg;
  if (!s || !s->conn->used) return ERR_OK;
  TcpConn *c = s->conn;
  if (sys_now() - c->lastActive > TCP_IDLE_MS) {
    connAbort(c, pcb);
    detach(pcb);
    tcp_abort(pcb);
    return ERR_ABRT;
  }
  closeIfDone(s);          // retry a close that previously ran out of memory
  if (c->used) pump(s);
  if (c->used) pump(&peerOf(s));
  return ERR_OK;
}

static void setupSide(Side *s, TcpConn *c, struct tcp_pcb *pcb) {
  memset(s, 0, sizeof(*s));
  s->pcb = pcb;
  s->conn = c;
  tcp_arg(pcb, s);
  tcp_recv(pcb, onRecv);
  tcp_sent(pcb, onSent);
  tcp_err(pcb, onErr);
  tcp_poll(pcb, onPoll, 4);   // every 2 s
#if LWIP_TCP_KEEPALIVE
  // Detect peers that vanished on the lossy radio link
  ip_set_option(pcb, SOF_KEEPALIVE);
  pcb->keep_idle = 120000;
  pcb->keep_intvl = 15000;
  pcb->keep_cnt = 4;
#endif
}

static err_t onInConnected(void *arg, struct tcp_pcb *, err_t err) {
  Side *s = (Side *)arg;
  if (!s || !s->conn->used) return ERR_OK;
  s->conn->inConnected = true;
  s->conn->lastActive = sys_now();
  pump(&s->conn->out);   // flush anything the client already sent
  return ERR_OK;
}

static err_t onAccept(void *arg, struct tcp_pcb *newpcb, err_t err) {
  int rule = (int)(intptr_t)arg;
  if (err != ERR_OK || !newpcb) return ERR_VAL;
  TcpConn *c = nullptr;
  for (auto &x : s_conns) if (!x.used) { c = &x; break; }
  struct tcp_pcb *in = c ? tcp_new_ip_type(IPADDR_TYPE_V4) : nullptr;
  if (!in) {
    s_stats[rule].errs++;
    tcp_abort(newpcb);
    return ERR_ABRT;
  }
  memset(c, 0, sizeof(*c));
  c->used = true;
  c->rule = rule;
  c->lastActive = sys_now();
  s_stats[rule].conns++;
  setupSide(&c->out, c, newpcb);
  setupSide(&c->in, c, in);
  ip_addr_t dst;
  ip_addr_set_ip4_u32(&dst, s_rules[rule].dstIp);
  IP_SET_TYPE(&dst, IPADDR_TYPE_V4);
  if (tcp_connect(in, &dst, s_rules[rule].dstPort, onInConnected) != ERR_OK) {
    s_stats[rule].errs++;
    connAbort(c, newpcb);   // aborts `in`
    detach(newpcb);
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
static UdpSess s_udp[MAX_UDP_SESSIONS];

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
  for (auto &x : s_udp) {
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
  for (auto &x : s_udp)
    if (x.used && now - x.last > UDP_IDLE_MS) udpEnd(x);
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
  memset(s_conns, 0, sizeof(s_conns));
  memset(s_udp, 0, sizeof(s_udp));
  memset(s_tcpListen, 0, sizeof(s_tcpListen));
  memset(s_udpListen, 0, sizeof(s_udpListen));
  memset(s_stats, 0, sizeof(s_stats));
  if (cfg.pfCount) tcpip_callback(startCb, nullptr);
}

String portFwdStatusJson() {
  String out = "[";
  for (int i = 0; i < s_ruleCount; i++) {
    int active = 0;
    for (auto &c : s_conns) if (c.used && c.rule == i) active++;
    for (auto &u : s_udp) if (u.used && u.rule == i) active++;
    bool listening = s_rules[i].udp ? s_udpListen[i] != nullptr : s_tcpListen[i] != nullptr;
    const FwdStats &st = s_stats[i];
    if (i) out += ',';
    out += "{\"listening\":" + String(listening ? "true" : "false") + ",\"sessions\":" + String(active) +
           ",\"conns\":" + String(st.conns) + ",\"pkts_in\":" + String(st.in) + ",\"pkts_out\":" + String(st.out) +
           ",\"pkts_back\":" + String(st.back) + ",\"errors\":" + String(st.errs) + "}";
  }
  return out + "]";
}
