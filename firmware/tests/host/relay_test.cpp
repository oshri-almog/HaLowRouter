// Host test of the TCP relay (HaLowRouter/tcprelay.cpp) on a fake lwIP: a fast sender on the `out` side
// (USB), a slow link on the `in` side (HaLow), 2.8 MB through, then a reply back and the closes.
// Build and run: python tests/host/run_host_tests.py
//
// The slow link is a deliberately simple model of what 1.10.0 hit on the bench: every segment queued
// toward HaLow costs a driver packet in internal RAM, and above LINK_LIMIT bytes queued the RAM guard
// drops bulk frames, so the sender only recovers through retransmission timeouts that double (1 s, 2 s,
// 4 s, ...). Received frames are "driver buffers" (internal RAM) until freed. The checks: everything
// arrives in order, nothing is aborted, at most RELAY_QUEUE_IN is queued toward `in`, and the relay
// holds almost no driver buffers. Without the cap (1.10.0's relay) the same model stalls past the
// 30 s idle timeout, as the bench did.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include "tcprelay.h"

uint32_t g_now = 0;
uint32_t sys_now() { return g_now; }

// ---- pbufs ----------------------------------------------------------------------------------------
static std::map<const void *, bool> s_psram;   // payload -> PBUF_RAM (PSRAM on a unit)
static long s_driverBytes = 0, s_driverMax = 0;  // "driver" (internal-RAM) receive buffers still held
static bool s_noCopy = false;   // test: every buffer counts as PSRAM, so the relay keeps the driver buffers (1.10.0)
bool esp_ptr_external_ram(const void *p) {
  if (s_noCopy) return true;
  auto it = s_psram.find(p);
  return it != s_psram.end() && it->second;
}

static struct pbuf *mk(u16_t len, bool psram) {
  struct pbuf *p = new pbuf();
  p->payload = malloc(len ? len : 1);
  p->len = p->tot_len = len;
  p->ref = 1;
  p->psram = psram;
  s_psram[p->payload] = psram;
  if (!psram) { s_driverBytes += len; if (s_driverBytes > s_driverMax) s_driverMax = s_driverBytes; }
  return p;
}
struct pbuf *pbuf_alloc(pbuf_layer, u16_t len, pbuf_type) { return mk(len, true); }
u8_t pbuf_free(struct pbuf *p) {
  u8_t n = 0;
  while (p) {
    if (--p->ref) break;
    struct pbuf *next = p->next;
    if (!p->psram) s_driverBytes -= p->len;
    s_psram.erase(p->payload);
    free(p->payload);
    delete p;
    n++;
    p = next;
  }
  return n;
}
void pbuf_ref(struct pbuf *p) { p->ref++; }
void pbuf_cat(struct pbuf *h, struct pbuf *t) {
  struct pbuf *q = h;
  for (; q->next; q = q->next) q->tot_len += t->tot_len;
  q->tot_len += t->tot_len;
  q->next = t;
}
err_t pbuf_copy(struct pbuf *to, const struct pbuf *from) {
  if (to->tot_len < from->tot_len) return ERR_VAL;
  size_t off = 0;
  for (const struct pbuf *q = from; q; q = q->next) { memcpy((char *)to->payload + off, q->payload, q->len); off += q->len; }
  return ERR_OK;
}

// ---- pcbs ----------------------------------------------------------------------------------------
struct TestSide {
  std::string written;     // what the relay wrote to this pcb (toward its peer endpoint), not yet taken
  bool txShut = false, closed = false, aborted = false;
  u32_t recved = 0;        // tcp_recved total
  u8_t pollCount = 0;
  int writeFailPct = 0;    // inject ERR_MEM into tcp_write
};
static u32_t s_maxQueuedIn = 0;
static struct tcp_pcb *s_in = nullptr;

void tcp_arg(struct tcp_pcb *p, void *a) { p->arg = a; }
void tcp_recv(struct tcp_pcb *p, tcp_recv_fn f) { p->recv = f; }
void tcp_sent(struct tcp_pcb *p, tcp_sent_fn f) { p->sent = f; }
void tcp_err(struct tcp_pcb *p, tcp_err_fn f) { p->errf = f; }
void tcp_poll(struct tcp_pcb *p, tcp_poll_fn f, u8_t i) { p->poll = f; p->pollinterval = i; }
err_t tcp_write(struct tcp_pcb *p, const void *d, u16_t len, u8_t) {
  if (len > p->snd_buf || (p->t->writeFailPct && rand() % 100 < p->t->writeFailPct)) return ERR_MEM;
  p->t->written.append((const char *)d, len);
  p->snd_buf -= len;
  if (p == s_in && TCP_SND_BUF - p->snd_buf > s_maxQueuedIn) s_maxQueuedIn = TCP_SND_BUF - p->snd_buf;
  return ERR_OK;
}
err_t tcp_output(struct tcp_pcb *) { return ERR_OK; }
void tcp_recved(struct tcp_pcb *p, u16_t len) { p->t->recved += len; }
err_t tcp_shutdown(struct tcp_pcb *p, int, int tx) { if (tx) p->t->txShut = true; return ERR_OK; }
err_t tcp_close(struct tcp_pcb *p) { p->t->closed = true; return ERR_OK; }
void tcp_abort(struct tcp_pcb *p) {
  p->t->aborted = true;
  if (p->errf) p->errf(p->arg, ERR_ABRT);
}
err_t tcp_connect(struct tcp_pcb *, const ip_addr_t *, u16_t, tcp_connected_fn) { return ERR_OK; }

// ---- the run ------------------------------------------------------------------------------------
struct Result { bool done, aborted; uint32_t ms; u32_t maxQueuedIn; long driverMax; std::string why; };

static Result run(uint32_t queueCap, size_t total, uint32_t linkBytesPerMs, uint32_t linkLimit, int writeFailPct) {
  g_now = 0;
  s_maxQueuedIn = 0;
  s_driverBytes = s_driverMax = 0;
  srand(1);
  TestSide to, ti;
  tcp_pcb out = {}, in = {};
  out.t = &to; in.t = &ti;
  out.snd_buf = in.snd_buf = TCP_SND_BUF;
  out.name = "out"; in.name = "in";
  ti.writeFailPct = writeFailPct;
  s_in = &in;
  static RelayOps ops;
  ops = {30000, nullptr, nullptr, queueCap};
  static RelayConn c;
  relayInit(&c, &ops, 0);
  relayAttach(&c, &c.out, &out);
  relayAttach(&c, &c.in, &in);
  c.inConnected = true;

  size_t sent = 0, got = 0;      // opener -> destination
  u32_t delivered = 0;           // bytes handed to out's recv (the opener's window: TCP_WND - (delivered - recved))
  uint32_t rto = 1000, nextTry = 0;
  bool replySent = false, finSent = false;
  std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", replyGot;
  for (; g_now < 600000; g_now++) {
    // the opener (fast): fills the window in MSS frames, each a driver buffer
    for (int k = 0; k < 16 && sent < total && out.recv; k++) {
      u32_t window = TCP_WND - (delivered - to.recved);
      u16_t n = (u16_t)std::min<size_t>({(size_t)TCP_MSS, total - sent, (size_t)window});
      if (!n) break;
      struct pbuf *p = mk(n, false);
      for (u16_t i = 0; i < n; i++) ((char *)p->payload)[i] = (char)((sent + i) * 31 % 251);
      sent += n;
      delivered += n;
      out.recv(out.arg, &out, p, ERR_OK);
    }
    // the slow link toward the destination, with the RAM guard's drops and the doubling timeouts
    u32_t queued = TCP_SND_BUF - in.snd_buf;
    if (queued && g_now >= nextTry) {
      if (queued > linkLimit) {
        nextTry = g_now + rto;       // dropped: only a retransmission timeout tries again
        rto = rto < 64000 ? rto * 2 : rto;
      } else {
        rto = 1000;
        u32_t n = std::min<u32_t>(queued, linkBytesPerMs);
        for (u32_t i = 0; i < n; i++)
          if (ti.written[i] != (char)((got + i) * 31 % 251)) return {false, false, g_now, s_maxQueuedIn, s_driverMax, "data out of order"};
        ti.written.erase(0, n);
        got += n;
        in.snd_buf += n;
        if (in.sent) in.sent(in.arg, &in, (u16_t)n);
      }
    }
    // the destination answers once it has everything, then closes; the opener reads it and closes
    if (got == total && !replySent && in.recv) {
      replySent = true;
      struct pbuf *p = mk((u16_t)reply.size(), false);
      memcpy(p->payload, reply.data(), reply.size());
      in.recv(in.arg, &in, p, ERR_OK);
      in.recv(in.arg, &in, nullptr, ERR_OK);   // FIN
    }
    if (!to.written.empty()) {   // the fast side takes and acknowledges what the relay wrote to it
      u16_t n = (u16_t)to.written.size();
      replyGot += to.written;
      to.written.clear();
      out.snd_buf += n;
      if (out.sent) out.sent(out.arg, &out, n);
    }
    if (replyGot == reply && !finSent && out.recv) {
      finSent = true;
      out.recv(out.arg, &out, nullptr, ERR_OK);   // the opener closes too
    }
    // lwIP's poll timer: every 500 ms per pcb
    if (g_now % 500 == 0) {
      for (tcp_pcb *p : {&out, &in})
        if (p->poll && !p->t->aborted && !p->t->closed && ++p->t->pollCount >= p->pollinterval) {
          p->t->pollCount = 0;
          p->poll(p->arg, p);
        }
    }
    if (to.aborted || ti.aborted) return {false, true, g_now, s_maxQueuedIn, s_driverMax, "aborted (idle timeout)"};
    if (finSent && !c.used) break;
  }
  bool ok = got == total && replyGot == reply && !c.used && to.closed && ti.closed;
  return {ok, false, g_now, s_maxQueuedIn, s_driverMax, ok ? "" : "did not finish"};
}

static int s_pass = 0, s_fail = 0;
static void check(const char *name, bool ok, const std::string &d) {
  printf("[%s] %s  -- %s\n", ok ? "PASS" : "FAIL", name, d.c_str());
  (ok ? s_pass : s_fail)++;
}
static std::string describe(const Result &r) {
  char b[200];
  snprintf(b, sizeof(b), "%s%s%.1f s, max queued toward in %u B, driver buffers held at most %ld B", r.why.c_str(),
           r.why.empty() ? "" : ", ", r.ms / 1000.0, (unsigned)r.maxQueuedIn, r.driverMax);
  return b;
}

int main() {
  const size_t image = 2844672;
  // 1.10.1: capped, over a ~45 KB/s link whose queue limit is 24 KB
  Result r = run(RELAY_QUEUE_IN, image, 45, 24 * 1024, 0);
  check("2.8 MB from a fast side to a slow HaLow-like link: all of it, in order, reply back, both closed", r.done, describe(r));
  check("... at most RELAY_QUEUE_IN queued toward the slow side", r.maxQueuedIn <= RELAY_QUEUE_IN, std::to_string(r.maxQueuedIn));
  check("... and the relay holds no window of driver buffers (copied to PSRAM)", r.driverMax <= 2 * TCP_MSS, std::to_string(r.driverMax));
  Result r2 = run(RELAY_QUEUE_IN, image, 45, 24 * 1024, 25);
  check("the same with a quarter of tcp_write calls refused (ERR_MEM): resumes and finishes", r2.done, describe(r2));
  Result r3 = run(RELAY_QUEUE_IN, 300000, 3, 24 * 1024, 0);
  check("a very slow link (3 KB/s, 300 KB): never idle for 30 s, finishes", r3.done, describe(r3));
  // the 1.10.0 relay in the same model: no copy to PSRAM, no cap
  s_noCopy = true;
  Result rc = run(RELAY_QUEUE_IN, image, 45, 24 * 1024, 0);
  printf("[INFO] without the copy to PSRAM (1.10.0) the relay holds a window of driver buffers: %ld B\n", rc.driverMax);
  check("the model shows 1.10.0 holding a receive window of driver buffers without the copy", rc.driverMax > 60000, std::to_string(rc.driverMax));
  Result r0 = run(0, image, 45, 24 * 1024, 0);
  s_noCopy = false;
  printf("[INFO] 1.10.0's relay (no cap) in the same model: %s\n", describe(r0).c_str());
  check("the model reproduces 1.10.0's failure without the cap (aborted by the idle timeout)", r0.aborted, describe(r0));
  printf("%d passed, %d failed\n", s_pass, s_fail);
  return s_fail ? 1 : 0;
}
