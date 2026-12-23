#include "halow_if.h"   // keeps struct netif layout consistent (see netmgr.cpp)
#include <lwip/tcpip.h>
#include <lwip/tcp.h>
#include <lwip/pbuf.h>
#include <lwip/timeouts.h>

#include "tcprelay.h"
#include <esp_memory_utils.h>

// The TCP relay of the port forwards (moved here unchanged from portfwd.cpp in 1.10, with the
// idle timeout and the counters as the owner's hooks), shared with the management tunnels.

static RelaySide &peerOf(RelaySide *s) { return s == &s->conn->out ? s->conn->in : s->conn->out; }

void relayDetach(struct tcp_pcb *pcb) {
  tcp_arg(pcb, nullptr);
  tcp_recv(pcb, nullptr);
  tcp_sent(pcb, nullptr);
  tcp_err(pcb, nullptr);
  tcp_poll(pcb, nullptr, 0);
}

static void freePending(RelaySide *s) {
  if (s->pending) { pbuf_free(s->pending); s->pending = nullptr; }
  s->off = 0;
}

// Close one side gracefully once it is finished in both directions.
static void closeIfDone(RelaySide *s) {
  if (!s->pcb || !s->eof || !s->txShut) return;
  relayDetach(s->pcb);
  if (tcp_close(s->pcb) == ERR_OK) {
    s->pcb = nullptr;
  } else {
    // out of memory for the FIN: keep the pcb, reattach and retry on the next poll
    tcp_arg(s->pcb, s);
  }
}

static void maybeFreeConn(RelayConn *c) {
  if (c->used && !c->out.pcb && !c->in.pcb) {
    freePending(&c->out);
    freePending(&c->in);
    c->used = false;
  }
}

void relayAbort(RelayConn *c, struct tcp_pcb *self) {
  for (RelaySide *s : {&c->out, &c->in}) {
    if (s->pcb && s->pcb != self) {
      relayDetach(s->pcb);
      tcp_abort(s->pcb);
    }
    s->pcb = nullptr;
    freePending(s);
  }
  c->used = false;
}

void relayPump(RelaySide *src) {
  RelayConn *c = src->conn;
  if (!c->used) return;
  RelaySide &dst = peerOf(src);
  bool dstReady = dst.pcb && !dst.txShut && (&dst == &c->out || c->inConnected);
  if (dstReady) {
    bool wrote = false;
    // toward `in`: no more than maxQueuedIn unacknowledged (see RELAY_QUEUE_IN); onSent resumes
    uint32_t cap = &dst == &c->in ? c->ops->maxQueuedIn : 0;
    while (src->pending) {
      struct pbuf *q = src->pending;
      uint16_t chunk = q->len - src->off;
      uint32_t avail = tcp_sndbuf(dst.pcb);
      if (cap) {
        uint32_t queued = dst.sndMax > avail ? dst.sndMax - avail : 0;
        uint32_t room = queued < cap ? cap - queued : 0;
        if (avail > room) avail = room;
      }
      if (chunk > avail) chunk = (uint16_t)avail;
      if (!chunk && q->len) break;
      if (chunk && tcp_write(dst.pcb, (uint8_t *)q->payload + src->off, chunk, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
      wrote = wrote || chunk;
      if (src->pcb && chunk) tcp_recved(src->pcb, chunk);
      if (chunk && c->ops->onBytes) c->ops->onBytes(c, src == &c->out, chunk);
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

// What waits here for the other side goes to PSRAM (a PBUF_RAM pbuf: lwIP allocates those from PSRAM
// first). A received pbuf can hold a driver's internal-RAM buffer (USB NCM, Wi-Fi and Ethernet receive
// buffers) for as long as it waits, and a receive window of them (64 KB, ~44 frames) is most of the free
// internal heap: with a slow other side (HaLow) that pushed the RAM guard below its floor (1.10.0).
static struct pbuf *toPsram(struct pbuf *p) {
  bool internal = false;
  for (struct pbuf *q = p; q && !internal; q = q->next) internal = !esp_ptr_external_ram(q->payload);
  if (!internal) return p;
  struct pbuf *c = pbuf_alloc(PBUF_RAW, p->tot_len, PBUF_RAM);
  if (!c) return p;   // no room: keep the original
  if (pbuf_copy(c, p) != ERR_OK) {
    pbuf_free(c);
    return p;
  }
  pbuf_free(p);
  return c;
}

static err_t onRecv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
  RelaySide *s = (RelaySide *)arg;
  if (!s) { if (p) { tcp_recved(pcb, p->tot_len); pbuf_free(p); } return ERR_OK; }
  s->conn->lastActive = sys_now();
  if (!p) {
    s->eof = true;
  } else {
    p = toPsram(p);
    if (s->pending) pbuf_cat(s->pending, p);
    else s->pending = p;
  }
  relayPump(s);
  return ERR_OK;
}

static err_t onSent(void *arg, struct tcp_pcb *, u16_t) {
  RelaySide *s = (RelaySide *)arg;   // room in s's send buffer -> push data waiting on the peer
  if (s && s->conn->used) relayPump(&peerOf(s));
  return ERR_OK;
}

static void onErr(void *arg, err_t err) {
  RelaySide *s = (RelaySide *)arg;   // lwIP has already freed s->pcb
  if (!s || !s->conn->used) return;
  s->pcb = nullptr;
  RelayConn *c = s->conn;
  if (err == ERR_CLSD) {
    // Graceful end (our FIN on this side was ACKed in LAST_ACK): keep delivering
    // whatever this side already sent us to the peer.
    s->eof = true;
    s->txShut = true;
    relayPump(s);
    maybeFreeConn(c);
    return;
  }
  if (c->used && c->ops->onError) c->ops->onError(c);
  relayAbort(c, nullptr);
}

static err_t onPoll(void *arg, struct tcp_pcb *pcb) {
  RelaySide *s = (RelaySide *)arg;
  if (!s || !s->conn->used) return ERR_OK;
  RelayConn *c = s->conn;
  if (sys_now() - c->lastActive > c->ops->idleMs) {
    relayAbort(c, pcb);
    relayDetach(pcb);
    tcp_abort(pcb);
    return ERR_ABRT;
  }
  closeIfDone(s);          // retry a close that previously ran out of memory
  if (c->used) relayPump(s);
  if (c->used) relayPump(&peerOf(s));
  return ERR_OK;
}

void relayInit(RelayConn *c, const RelayOps *ops, int tag) {
  memset(c, 0, sizeof(*c));
  c->used = true;
  c->tag = tag;
  c->ops = ops;
  c->lastActive = sys_now();
}

void relayAttach(RelayConn *c, RelaySide *s, struct tcp_pcb *pcb) {
  memset(s, 0, sizeof(*s));
  s->pcb = pcb;
  s->conn = c;
  s->sndMax = tcp_sndbuf(pcb);   // nothing written yet: the whole buffer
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
  RelaySide *s = (RelaySide *)arg;
  if (!s || !s->conn->used) return ERR_OK;
  s->conn->inConnected = true;
  s->conn->lastActive = sys_now();
  relayPump(&s->conn->out);   // flush anything the client already sent
  return ERR_OK;
}

err_t relayConnectIn(RelayConn *c, const ip_addr_t *dst, u16_t port) {
  return tcp_connect(c->in.pcb, dst, port, onInConnected);
}
