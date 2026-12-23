// A TCP splice on the lwIP raw API: two connected pcbs, bytes copied both ways.
//
// Used by the port forwards (portfwd.cpp: a client that connected to the router and the router's
// own connection to the LAN host) and the management tunnels (tunnel.cpp: the agent's connection
// and the via unit's connection to the destination unit). Everything runs in the lwIP tcpip
// thread (lwIP callbacks and the callers' own tcpip-thread code).
//
// Each relayed connection has two sides: `out` (the connection that came in) and `in` (our
// connection onward). Data received on one side is queued in that side's `pending` chain and
// acknowledged (tcp_recved) only once it has been handed to the other side's send buffer, so a
// slow side holds back the fast one (backpressure) instead of piling data up in RAM. What waits in
// `pending` is kept in PSRAM, and toward `in` at most maxQueuedIn is written and unacknowledged
// (1.10.1: both protect the internal RAM a HaLow link needs, see RELAY_QUEUE_IN).
//
// Close handling: when a side's FIN arrives (eof) and everything it sent has been forwarded, the
// other side's TX is shut (tcp_shutdown). Once a side has both received FIN and had its TX shut,
// its pcb is closed and forgotten immediately, so we never hold a pointer to a pcb lwIP may later
// free on its own (TIME_WAIT reaping). The connection is free again (used false) when both pcbs
// are gone.
#pragma once
#include <lwip/tcp.h>

// At most this much written to the `in` side and not yet acknowledged by its peer (RelayOps.maxQueuedIn).
// Every segment lwIP sends over HaLow becomes a driver packet in internal RAM until it is on the air;
// with lwIP's 64 KB send buffer a fast sender (USB, Ethernet) on the `out` side let one connection push
// ~40 of them (~70 KB) into the HaLow queue at once, below the RAM guard's floor (memguard.h): bulk
// frames were dropped, lwIP's retransmission timer backed off past the 30 s idle timeout, and a firmware
// upload through a tunnel died after ~100 KB (1.10.0). 8 segments keep a HaLow link busy (~10 KB in
// flight) without that.
#define RELAY_QUEUE_IN (8 * TCP_MSS)

struct RelayConn;
struct RelayOps {
  uint32_t idleMs;                                          // aborted after this long without data
  void (*onBytes)(RelayConn *c, bool outToIn, uint16_t n);  // optional: n bytes handed to the other side
  void (*onError)(RelayConn *c);                            // optional: a side failed (reset, timeout)
  uint32_t maxQueuedIn;                                     // 0: lwIP's send buffer; else a cap (RELAY_QUEUE_IN)
};
struct RelaySide {
  struct tcp_pcb *pcb;
  struct pbuf *pending;   // received on this side, not yet written to the peer
  uint16_t off;           // bytes of pending->payload already written
  bool eof;               // FIN received on this side
  bool txShut;            // we shut our TX toward this side
  uint32_t sndMax;        // the pcb's send buffer when attached (empty): sndMax - tcp_sndbuf() = queued
  RelayConn *conn;
};
struct RelayConn {
  bool used;
  bool inConnected;
  int tag;                // the owner's (portfwd: the rule; tunnel: the slot)
  uint32_t lastActive;    // sys_now()
  const RelayOps *ops;
  RelaySide out;
  RelaySide in;
};

// A fresh connection (used, nothing attached yet)
void relayInit(RelayConn *c, const RelayOps *ops, int tag);
// pcb becomes side s of c: its callbacks are the relay's from now on (keepalive on)
void relayAttach(RelayConn *c, RelaySide *s, struct tcp_pcb *pcb);
// connect c->in (attached) to dst:port; data from `out` waits until it is connected
err_t relayConnectIn(RelayConn *c, const ip_addr_t *dst, u16_t port);
// forward what side src holds (also after attaching data received before: src->pending)
void relayPump(RelaySide *src);
// no relay callbacks on pcb any more (before the caller aborts or closes it itself)
void relayDetach(struct tcp_pcb *pcb);
// hard teardown of every pcb except `self` (which the caller aborts or lwIP has already freed)
void relayAbort(RelayConn *c, struct tcp_pcb *self);
