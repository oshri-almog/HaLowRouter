// Management tunnels, see tunnel.h and docs/MGMT.md §12.
#include "halow_if.h"   // keeps struct netif layout consistent (see netmgr.cpp)
#include <lwip/tcpip.h>
#include <lwip/priv/tcpip_priv.h>
#include <lwip/tcp.h>
#include <lwip/priv/tcp_priv.h>   // tcp_alloc
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/timeouts.h>
#include "cJSON.h"
#include <esp_heap_caps.h>

#include "tunnel.h"
#include "tcprelay.h"
#include "clients.h"
#include "config.h"
#include "logbuf.h"
#include "memguard.h"
#include "mgmt.h"
#include "netmgr.h"

static const uint16_t PORT_FIRST = 8080, PORT_LAST = 8089;   // the first one free is the listener's
static const uint32_t LINE_MS = 5000;        // the request line must be complete within this
static const uint32_t CONNECT_MS = 4500;     // the destination must accept within this ("within 5 s": the
                                             // agent waits 5 s for the answer line, so ERR connect still reaches it)
static const uint32_t IDLE_MS = 30000;       // a spliced connection without data either way
static const uint32_t SWEEP_MS = 500;
static const int TUN_LINE_MAX = 128;             // the request line with its CRLF
static const int ALLOW_MAX = 48;

// ---- state (tcpip thread; the loop task only reads it for the status) ----------------------------

struct Lease {
  bool used;
  uint32_t opener;       // network order
  uint8_t token[16];
  uint32_t expMs;        // sys_now() at which it ends
  uint16_t ttlS;
};
// The tables live in PSRAM, made by the first listen or lease (tablesT): internal RAM is what an AP's
// HaLow and Wi-Fi data paths run short of, and most units never open a tunnel.
static Lease *s_lease = nullptr;   // [TUNNEL_MAX_LEASES]

enum : uint8_t { T_FREE, T_LINE, T_CONNECTING, T_SPLICE };
struct TConn {
  uint8_t state;
  uint32_t peer;          // the opener's address (network order)
  uint32_t t0;            // sys_now(): accepted (T_LINE) / connect started (T_CONNECTING)
  struct tcp_pcb *out;    // T_LINE / T_CONNECTING: the opener's connection
  struct tcp_pcb *in;     // T_CONNECTING: ours to the destination
  struct pbuf *hold;      // bytes after the request line, not acknowledged until relayed
  uint8_t lineLen;
  char line[TUN_LINE_MAX + 1];
  RelayConn r;            // T_SPLICE (free again once r.used is false)
};
static TConn *s_conn = nullptr;    // [TUNNEL_MAX_ALL]
static struct tcp_pcb *s_listen = nullptr;
static bool s_wantListen = false;          // paired: the listener stays up without a lease
static volatile uint16_t s_port = 0;
static volatile uint32_t s_refused = 0, s_opened = 0;
static const char *const kCodes[] = {"token", "dest", "busy", "memory", "connect"};   // the HLRT1 ERR codes
static volatile uint32_t s_refusedBy[5];                                              // per code (1.10.1)
static volatile uint64_t s_bytesIn = 0, s_bytesOut = 0;   // opener -> destination / destination -> opener

// allowed destinations: written by the loop task, read by the tcpip thread
static uint32_t *s_allow = nullptr;   // [ALLOW_MAX]
static int s_allowN = 0;
static portMUX_TYPE s_allowMux = portMUX_INITIALIZER_UNLOCKED;

// A table as a range (empty before tablesT made it)
template <typename T> struct Span {
  T *p;
  int n;
  T *begin() const { return p; }
  T *end() const { return p ? p + n : p; }
};
static Span<TConn> conns() { return {s_conn, TUNNEL_MAX_ALL}; }
static Span<Lease> leases() { return {s_lease, TUNNEL_MAX_LEASES}; }

static void sweepOn();   // the 500 ms sweep, while a lease or a connection exists

// tcpip thread (listenT, the lease calls): the tables, once
static bool tablesT() {
  if (s_conn && s_lease && s_allow) return true;
  if (!s_allow) s_allow = (uint32_t *)heap_caps_calloc(ALLOW_MAX, sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_lease) s_lease = (Lease *)heap_caps_calloc(TUNNEL_MAX_LEASES, sizeof(Lease), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_conn) s_conn = (TConn *)heap_caps_calloc(TUNNEL_MAX_ALL, sizeof(TConn), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return s_conn && s_lease && s_allow;
}

static bool busy(const TConn &t) { return t.state != T_FREE && !(t.state == T_SPLICE && !t.r.used); }
static bool live(const Lease &l, uint32_t now) { return l.used && (int32_t)(l.expMs - now) > 0; }

static void onBytes(RelayConn *, bool outToIn, uint16_t n) {
  if (outToIn) s_bytesIn = s_bytesIn + n;
  else s_bytesOut = s_bytesOut + n;
}
static const RelayOps kOps = {IDLE_MS, onBytes, nullptr, RELAY_QUEUE_IN};

static int leaseOf(uint32_t peer, uint32_t now) {
  for (int i = 0; s_lease && i < TUNNEL_MAX_LEASES; i++)
    if (live(s_lease[i], now) && s_lease[i].opener == peer) return i;
  return -1;
}

static bool destAllowed(uint32_t ip) {
  bool ok = false;
  portENTER_CRITICAL(&s_allowMux);
  for (int i = 0; s_allow && i < s_allowN && !ok; i++) ok = s_allow[i] == ip;
  portEXIT_CRITICAL(&s_allowMux);
  return ok;
}

// ---- refusals: the answer line, then FIN; whatever the opener still sends is read and dropped -----

static err_t drainRecv(void *, struct tcp_pcb *pcb, struct pbuf *p, err_t) {
  if (p) {
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
  }
  if (tcp_close(pcb) != ERR_OK) {
    tcp_abort(pcb);
    return ERR_ABRT;
  }
  return ERR_OK;
}

static err_t drainPoll(void *, struct tcp_pcb *pcb) {   // the opener never closed: 5 s after the answer
  tcp_abort(pcb);
  return ERR_ABRT;
}

// true: pcb was aborted (the caller returns ERR_ABRT from a callback of that pcb)
static bool refusePcb(struct tcp_pcb *pcb, const char *code, const char *text) {
  s_refused = s_refused + 1;
  for (int i = 0; i < 5; i++)
    if (!strcmp(code, kCodes[i])) s_refusedBy[i] = s_refusedBy[i] + 1;
  char b[128];
  int n = snprintf(b, sizeof(b), "HLRT1 ERR %s %s\r\n", code, text);
  tcp_arg(pcb, nullptr);
  tcp_recv(pcb, drainRecv);
  tcp_sent(pcb, nullptr);
  tcp_err(pcb, nullptr);
  tcp_poll(pcb, drainPoll, 10);
  pcb->polltmr = 0;
  if (tcp_write(pcb, b, n, TCP_WRITE_FLAG_COPY) != ERR_OK || tcp_shutdown(pcb, 0, 1) != ERR_OK) {
    tcp_abort(pcb);
    return true;
  }
  tcp_output(pcb);
  return false;
}

static void abortIn(TConn &t) {
  if (!t.in) return;
  relayDetach(t.in);
  tcp_abort(t.in);
  t.in = nullptr;
}

static void dropHold(TConn &t) {
  if (!t.hold) return;
  if (t.out) tcp_recved(t.out, t.hold->tot_len);
  pbuf_free(t.hold);
  t.hold = nullptr;
}

// A connection still in its handshake answered and closed; true: t.out was aborted
static bool refuseConn(TConn &t, const char *code, const char *text) {
  abortIn(t);
  dropHold(t);
  bool aborted = t.out ? refusePcb(t.out, code, text) : false;
  t.out = nullptr;
  t.state = T_FREE;
  return aborted;
}

// Hard teardown of a connection in any state (its lease was replaced or closed)
static void killConn(TConn &t) {
  if (t.state == T_SPLICE) {
    if (t.r.used) relayAbort(&t.r, nullptr);
  } else if (t.state != T_FREE) {
    abortIn(t);
    if (t.hold) { pbuf_free(t.hold); t.hold = nullptr; }
    if (t.out) {
      relayDetach(t.out);
      tcp_abort(t.out);
      t.out = nullptr;
    }
  }
  t.state = T_FREE;
}

static int killPeer(uint32_t peer) {
  int n = 0;
  for (TConn &t : conns())
    if (busy(t) && t.peer == peer) { killConn(t); n++; }
  return n;
}

// ---- the handshake -----------------------------------------------------------------------------

static err_t onInConnected(void *arg, struct tcp_pcb *pcb, err_t) {
  TConn *t = (TConn *)arg;
  if (!t || t->state != T_CONNECTING || t->in != pcb) return ERR_OK;
  static const char ok[] = "HLRT1 OK\r\n";
  if (tcp_write(t->out, ok, sizeof(ok) - 1, TCP_WRITE_FLAG_COPY) != ERR_OK) {
    t->in = nullptr;   // aborted below by returning ERR_ABRT
    relayDetach(pcb);
    tcp_abort(pcb);
    refuseConn(*t, "memory", "no room for the answer");
    return ERR_ABRT;
  }
  tcp_output(t->out);
  // the relay takes both pcbs over; what the opener sent after its line goes first
  struct tcp_pcb *out = t->out;
  struct pbuf *hold = t->hold;
  t->out = t->in = nullptr;
  t->hold = nullptr;
  relayInit(&t->r, &kOps, (int)(t - s_conn));
  relayAttach(&t->r, &t->r.out, out);
  relayAttach(&t->r, &t->r.in, pcb);
  t->r.inConnected = true;
  t->r.out.pending = hold;
  t->state = T_SPLICE;
  s_opened = s_opened + 1;
  relayPump(&t->r.out);
  return ERR_OK;
}

static void onInErr(void *arg, err_t err) {   // lwIP has freed the pcb
  TConn *t = (TConn *)arg;
  if (!t || t->state != T_CONNECTING) return;
  t->in = nullptr;
  refuseConn(*t, "connect", err == ERR_RST ? "the destination refused the connection" : "the destination cannot be reached");
}

static void onOutErr(void *arg, err_t) {   // the opener's pcb is gone (reset)
  TConn *t = (TConn *)arg;
  if (!t || t->state == T_FREE || t->state == T_SPLICE) return;
  t->out = nullptr;
  abortIn(*t);
  if (t->hold) { pbuf_free(t->hold); t->hold = nullptr; }
  t->state = T_FREE;
}

// "a.b.c.d" (decimal, 0-255, no leading zeros beyond one digit) -> network order; false if malformed
static bool parseIp(const char *s, size_t n, uint32_t &out) {
  uint8_t b[4];
  size_t i = 0;
  for (int k = 0; k < 4; k++) {
    if (k) { if (i >= n || s[i] != '.') return false; i++; }
    size_t d0 = i;
    unsigned v = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9' && i - d0 < 3) v = v * 10 + (s[i++] - '0');
    if (i == d0 || v > 255 || (i - d0 > 1 && s[d0] == '0')) return false;
    b[k] = (uint8_t)v;
  }
  if (i != n) return false;
  out = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
  return true;
}

static int lowerHex(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

// The complete request line (CRLF stripped) of t; true: t.out was aborted
static bool lineDone(TConn &t) {
  char *s = t.line;
  size_t n = t.lineLen;
  if (n && s[n - 1] == '\n') n--;
  if (n && s[n - 1] == '\r') n--;
  s[n] = 0;
  // HLRT1 <32 hex> <a.b.c.d> <port>
  uint8_t tok[16];
  bool tokOk = n >= 6 + 32 + 1 && !memcmp(s, "HLRT1 ", 6) && s[38] == ' ';
  for (int i = 0; tokOk && i < 16; i++) {
    int a = lowerHex(s[6 + 2 * i]), b = lowerHex(s[7 + 2 * i]);
    tokOk = a >= 0 && b >= 0;
    tok[i] = (uint8_t)(a << 4 | b);
  }
  if (!tokOk) return refuseConn(t, "token", "malformed request line (HLRT1 <token> <dest-ip> <dest-port>)");
  const char *d = s + 39, *sp = strchr(d, ' ');
  uint32_t ip = 0;
  long port = 0;
  char *end = nullptr;
  if (sp) port = strtol(sp + 1, &end, 10);
  if (!sp || !parseIp(d, sp - d, ip) || !end || *end || sp[1] < '0' || sp[1] > '9' || port < 1 || port > 65535)
    return refuseConn(t, "dest", "malformed destination (<a.b.c.d> <port>)");
  uint32_t now = sys_now();
  int L = leaseOf(t.peer, now);
  if (L < 0) return refuseConn(t, "token", "no tunnel lease for this address (expired?)");
  if (!mgmtCtEq(tok, s_lease[L].token, 16)) return refuseConn(t, "token", "wrong token");
  if (port != 80 || !destAllowed(ip)) return refuseConn(t, "dest", "not a unit this unit tunnels to (port 80 of a unit in its clients tree or of its uplink gateway)");
  int mine = 0;
  for (const TConn &x : conns())
    if (&x != &t && busy(x) && x.state != T_LINE && x.peer == t.peer) mine++;
  if (mine >= TUNNEL_MAX_CONNS) return refuseConn(t, "busy", "this lease has 4 connections open");
  if (!memguardTunnelRoom()) return refuseConn(t, "memory", "low on memory");
  // At the lowest priority: with lwIP's pcbs all in use, tcp_new() would abort the oldest
  // lower-priority pcb to make room, and that can be t.out itself, inside its own callback. At
  // TCP_PRIO_MIN nothing active is taken: the allocation fails instead. The web server's
  // connections (normal priority) still come first.
  struct tcp_pcb *in = tcp_alloc(TCP_PRIO_MIN);
  if (!in) return refuseConn(t, "memory", "no connection free");
  IP_SET_TYPE_VAL(in->local_ip, IPADDR_TYPE_V4);
  IP_SET_TYPE_VAL(in->remote_ip, IPADDR_TYPE_V4);
  tcp_arg(in, &t);
  tcp_err(in, onInErr);
  ip_addr_t dst;
  ip_addr_set_ip4_u32(&dst, ip);
  IP_SET_TYPE(&dst, IPADDR_TYPE_V4);
  if (tcp_connect(in, &dst, (u16_t)port, onInConnected) != ERR_OK) {
    relayDetach(in);
    if (tcp_close(in) != ERR_OK) tcp_abort(in);
    return refuseConn(t, "connect", "cannot connect (no route?)");
  }
  t.in = in;
  t.state = T_CONNECTING;
  t.t0 = now;
  return false;
}

static err_t onLineRecv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t) {
  TConn *t = (TConn *)arg;
  if (!t || t->out != pcb) return drainRecv(nullptr, pcb, p, ERR_OK);
  if (!p) {   // the opener closed before the splice: nothing to answer
    abortIn(*t);
    dropHold(*t);
    t->out = nullptr;
    t->state = T_FREE;
    relayDetach(pcb);
    if (tcp_close(pcb) != ERR_OK) {
      tcp_abort(pcb);
      return ERR_ABRT;
    }
    return ERR_OK;
  }
  if (t->state == T_CONNECTING) {   // early data: relayed once connected, acknowledged then
    if (t->hold) pbuf_cat(t->hold, p);
    else t->hold = p;
    return ERR_OK;
  }
  // T_LINE: up to the first LF
  uint16_t used = 0;
  bool nl = false;
  for (struct pbuf *q = p; q && !nl; q = q->next) {
    const char *b = (const char *)q->payload;
    for (uint16_t i = 0; i < q->len && !nl && t->lineLen < TUN_LINE_MAX; i++) {
      t->line[t->lineLen++] = b[i];
      used++;
      nl = b[i] == '\n';
    }
  }
  if (!nl) {
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    if (t->lineLen >= TUN_LINE_MAX) return refuseConn(*t, "token", "request line longer than 128 bytes") ? ERR_ABRT : ERR_OK;
    return ERR_OK;
  }
  if (used < p->tot_len) {   // what follows the line (an HTTP request sent without waiting)
    struct pbuf *rest = pbuf_alloc(PBUF_RAW, p->tot_len - used, PBUF_RAM);
    if (!rest) {
      tcp_recved(pcb, p->tot_len);
      pbuf_free(p);
      return refuseConn(*t, "memory", "low on memory") ? ERR_ABRT : ERR_OK;
    }
    pbuf_copy_partial(p, rest->payload, p->tot_len - used, used);
    t->hold = rest;
  }
  tcp_recved(pcb, used);
  pbuf_free(p);
  return lineDone(*t) ? ERR_ABRT : ERR_OK;
}

static err_t onAccept(void *, struct tcp_pcb *pcb, err_t err) {
  if (err != ERR_OK || !pcb) return ERR_VAL;
  tcp_setprio(pcb, TCP_PRIO_MIN);
  uint32_t peer = ip4_addr_get_u32(ip_2_ip4(&pcb->remote_ip));
  if (leaseOf(peer, sys_now()) < 0) return refusePcb(pcb, "token", "no tunnel lease for this address") ? ERR_ABRT : ERR_OK;
  TConn *t = nullptr;
  for (TConn &x : conns()) if (!busy(x)) { t = &x; break; }
  if (!t) return refusePcb(pcb, "busy", "8 tunnelled connections are open") ? ERR_ABRT : ERR_OK;
  memset(t, 0, sizeof(*t));
  t->state = T_LINE;
  t->peer = peer;
  t->t0 = sys_now();
  t->out = pcb;
  tcp_arg(pcb, t);
  tcp_recv(pcb, onLineRecv);
  tcp_err(pcb, onOutErr);
  sweepOn();   // the 5 s line timeout
  return ERR_OK;
}

// ---- listener, expiry, timeouts ----------------------------------------------------------------

static bool s_sweeping = false;

static void sweep(void *);
// tcpip thread: the 500 ms sweep runs while a lease or a connection exists (not for a bare listener)
static void sweepOn() {
  if (s_sweeping) return;
  s_sweeping = true;
  sys_timeout(SWEEP_MS, sweep, nullptr);
}

static void sweep(void *) {
  s_sweeping = false;
  uint32_t now = sys_now();
  bool any = false;
  for (Lease &l : leases()) {
    if (l.used && !live(l, now)) l.used = false;   // expired: its open connections stay until they end
    any = any || l.used;
  }
  for (TConn &t : conns()) {
    if (t.state == T_LINE && now - t.t0 > LINE_MS) refuseConn(t, "token", "no request line within 5 s");
    else if (t.state == T_CONNECTING && now - t.t0 > CONNECT_MS) refuseConn(t, "connect", "the destination did not accept within 5 s");
    any = any || busy(t);
  }
  if (!any && s_listen && !s_wantListen) {
    tcp_accept(s_listen, nullptr);
    if (tcp_close(s_listen) != ERR_OK) tcp_abort(s_listen);
    s_listen = nullptr;
    s_port = 0;
    return;
  }
  if (any) sweepOn();   // idle while only listening: an accept or a lease starts it again
}

static bool listenT() {
  if (s_listen) return true;
  if (!tablesT()) return false;
  for (uint16_t port = PORT_FIRST; port <= PORT_LAST; port++) {
    struct tcp_pcb *p = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!p) return false;
    tcp_setprio(p, TCP_PRIO_MIN);   // inherited by the connections it accepts
    if (tcp_bind(p, IP4_ADDR_ANY, port) != ERR_OK) {   // a TCP port forward has it
      tcp_close(p);
      continue;
    }
    struct tcp_pcb *l = tcp_listen_with_backlog(p, 4);
    if (!l) {
      tcp_close(p);
      return false;
    }
    tcp_accept(l, onAccept);
    s_listen = l;
    s_port = port;
    sweepOn();   // runs once; it stays on only while there is something to watch
    return true;
  }
  return false;
}

// ---- the loop task's calls (tcpip_api_call runs them in the tcpip thread) ----------------------

struct ApiCall {
  struct tcpip_api_call_data call;   // first: tcpip_api_call hands this back
  uint8_t op;                        // 0 open, 1 close, 2 close all, 3 listen on / off (n)
  uint32_t opener;
  uint16_t ttlS;
  const uint8_t *token;
  uint8_t result;
  uint16_t port;
  int n;
};

static err_t apiT(struct tcpip_api_call_data *d) {
  ApiCall *a = (ApiCall *)d;
  uint32_t now = sys_now();
  if (a->op == 3) {
    s_wantListen = a->n;
    a->result = !a->n || listenT() ? TO_OK : TO_LISTEN;
    a->port = s_port;
    if (a->n) return ERR_OK;
    // off: every lease and connection now; the listener closes at the next sweep
  }
  if (a->op == 2 || a->op == 3) {
    a->n = 0;
    for (Lease &l : leases()) {
      if (live(l, now)) a->n++;
      l.used = false;
    }
    for (TConn &t : conns()) if (busy(t)) killConn(t);
    if (a->op == 3 && s_listen) sweepOn();   // unpaired: the next sweep closes the listener
    return ERR_OK;
  }
  if (!tablesT()) {
    a->result = TO_MEMORY;
    a->n = 0;
    return ERR_OK;
  }
  int L = -1;
  for (int i = 0; i < TUNNEL_MAX_LEASES; i++)
    if (s_lease[i].used && s_lease[i].opener == a->opener) L = i;
  if (a->op == 1) {
    a->n = L >= 0 && live(s_lease[L], now);
    if (L >= 0) s_lease[L].used = false;
    killPeer(a->opener);
    return ERR_OK;
  }
  // open: the opener's own lease is replaced (its connections closed, also those of a lease that
  // ran out), else a free or expired slot
  killPeer(a->opener);
  for (int i = 0; L < 0 && i < TUNNEL_MAX_LEASES; i++)
    if (!live(s_lease[i], now)) L = i;
  if (L < 0) { a->result = TO_BUSY; return ERR_OK; }
  Lease &l = s_lease[L];
  l.used = true;
  l.opener = a->opener;
  memcpy(l.token, a->token, 16);
  l.ttlS = a->ttlS;
  l.expMs = now + (uint32_t)a->ttlS * 1000;
  if (!listenT()) {
    l.used = false;
    a->result = TO_LISTEN;
    return ERR_OK;
  }
  a->port = s_port;
  a->result = TO_OK;
  sweepOn();   // the lease's expiry
  return ERR_OK;
}

static void refreshAllowed() {
  uint32_t buf[ALLOW_MAX];
  int n = clientsUnitAddrs(buf, ALLOW_MAX - 1);
  // the HaLow uplink's gateway: the unit above a station or mesh point (also without client sharing)
  struct netif *h = netUplinkLinked(WAN_HALOW) ? netUplinkNetif(WAN_HALOW) : nullptr;
  uint32_t gw = h ? ip4_addr_get_u32(netif_ip4_gw(h)) : 0;
  if (gw) {
    bool dup = false;
    for (int i = 0; i < n; i++) dup = dup || buf[i] == gw;
    if (!dup) buf[n++] = gw;
  }
  int k = 0;   // never one of our own addresses
  for (int i = 0; i < n; i++)
    if (!netIsLanAddress(IPAddress(buf[i])) && !netIsWanAddress(IPAddress(buf[i]))) buf[k++] = buf[i];
  if (!s_allow) return;   // no table yet (made with the first listen or lease)
  portENTER_CRITICAL(&s_allowMux);
  memcpy(s_allow, buf, sizeof(uint32_t) * k);
  s_allowN = k;
  portEXIT_CRITICAL(&s_allowMux);
}

TunnelOpenResult tunnelOpen(uint32_t opener, uint16_t ttlS, uint8_t token[16], uint16_t &port) {
  if (!memguardTunnelRoom()) return TO_MEMORY;
  mgmtRandom(token, 16);
  refreshAllowed();
  ApiCall a = {};
  a.op = 0;
  a.opener = opener;
  a.ttlS = ttlS;
  a.token = token;
  a.result = TO_LISTEN;
  tcpip_api_call(apiT, &a.call);
  port = a.port;
  if (a.result == TO_OK) logf("mgmt: tunnel lease for %s, %u s, port %u", IPAddress(opener).toString().c_str(), (unsigned)ttlS, (unsigned)port);
  else if (a.result == TO_LISTEN) logf("mgmt: tunnel lease refused: no port free in %u-%u", (unsigned)PORT_FIRST, (unsigned)PORT_LAST);
  return (TunnelOpenResult)a.result;
}

bool tunnelClose(uint32_t opener) {
  if (!s_port) return false;   // no listener: no lease and no connection (nor, at boot, the tcpip thread)
  ApiCall a = {};
  a.op = 1;
  a.opener = opener;
  tcpip_api_call(apiT, &a.call);
  if (a.n) logf("mgmt: tunnel lease of %s closed", IPAddress(opener).toString().c_str());
  return a.n > 0;
}

int tunnelCloseAll() {
  if (!s_port) return 0;
  ApiCall a = {};
  a.op = 2;
  tcpip_api_call(apiT, &a.call);
  if (a.n) logf("mgmt: %d tunnel lease%s closed", a.n, a.n == 1 ? "" : "s");
  return a.n;
}

void tunnelListen(bool on) {
  ApiCall a = {};
  a.op = 3;
  a.n = on;
  tcpip_api_call(apiT, &a.call);
  if (on && a.result == TO_OK) logf("mgmt: tunnel listener on port %u", (unsigned)a.port);
  else if (on) logf("mgmt: no port free for the tunnel listener in %u-%u", (unsigned)PORT_FIRST, (unsigned)PORT_LAST);
  else if (a.n) logf("mgmt: %d tunnel lease%s closed", a.n, a.n == 1 ? "" : "s");
}

void tunnelLoop() {
  static uint32_t last = 0;
  if (millis() - last < 2000) return;
  last = millis();
  uint32_t now = sys_now();
  for (const Lease &l : leases())
    if (live(l, now)) { refreshAllowed(); return; }
}

static uint64_t readU64(volatile uint64_t &v) {   // written by the tcpip thread: read until two reads agree
  uint64_t a, b;
  do { a = v; b = v; } while (a != b);
  return a;
}

void tunnelStatusJson(void *mgmtObj) {
  cJSON *o = cJSON_AddObjectToObject((cJSON *)mgmtObj, "tunnel");
  uint32_t now = sys_now();
  int nLeases = 0, nConns = 0;
  for (const TConn &t : conns()) nConns += busy(t);
  cJSON *list = cJSON_CreateArray();
  for (const Lease &l : leases()) {
    if (!live(l, now)) continue;
    nLeases++;
    int mine = 0;
    for (const TConn &t : conns()) mine += busy(t) && t.peer == l.opener;
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "from", IPAddress(l.opener).toString().c_str());
    cJSON_AddNumberToObject(e, "expires_s", (l.expMs - now + 999) / 1000);
    cJSON_AddNumberToObject(e, "conns", mine);
    cJSON_AddItemToArray(list, e);
  }
  cJSON_AddNumberToObject(o, "leases", nLeases);
  cJSON_AddNumberToObject(o, "conns", nConns);
  cJSON_AddNumberToObject(o, "refused", s_refused);
  cJSON *rb = cJSON_AddObjectToObject(o, "refused_by");   // 1.10.1: the same per HLRT1 ERR code
  for (int i = 0; i < 5; i++) cJSON_AddNumberToObject(rb, kCodes[i], s_refusedBy[i]);
  cJSON_AddNumberToObject(o, "bytes_in", (double)readU64(s_bytesIn));
  cJSON_AddNumberToObject(o, "bytes_out", (double)readU64(s_bytesOut));
  cJSON_AddNumberToObject(o, "opened", s_opened);
  cJSON_AddNumberToObject(o, "port", s_port);
  cJSON_AddItemToObject(o, "list", list);
}
