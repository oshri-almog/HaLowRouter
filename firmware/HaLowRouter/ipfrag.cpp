// IPv4 fragment reassembly in front of lwIP. See ipfrag.h.
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include "ipfrag.h"
#include "netmgr.h"
#include <string.h>
#include <esp_heap_caps.h>
#include <lwip/pbuf.h>
#include <lwip/netif.h>
#include <lwip/ip4.h>
#include <lwip/prot/ip4.h>
#include <lwip/inet_chksum.h>
#include <lwip/sys.h>
#include "cJSON.h"

// Largest datagram rebuilt. Covers big UDP (DNS/EDNS, games, NFS-style 8 KB
// blocks) and pings up to ~16 KB; the fragments of a larger one go to lwIP untouched, as before 1.8.0.
#ifndef HLR_IPFRAG_MAX
#define HLR_IPFRAG_MAX 16384
#endif
#define IPFRAG_SLOTS 4                 // datagrams being collected at once
#define IPFRAG_TIMEOUT_MS 5000         // a datagram must be complete within this (RFC 791 suggests 15 s; keep memory short-lived)
// The rebuilt datagram is a PBUF_RAM pbuf: with this SDK's MEM_LIBC_MALLOC and
// CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP, lwIP's heap prefers PSRAM, so it needs PSRAM
// room. Sending it on (re-fragmenting, NAT, ARP) takes only small internal
// allocations; below this much free internal RAM (memguard.cpp's small-frame TX
// floor) the datagram is dropped instead, so reassembly never deepens a shortage.
#define IPFRAG_INTERNAL_FLOOR 24576
#define IPFRAG_PSRAM_MARGIN 4096

namespace {

struct Slot {
  bool used;
  bool passing;                        // too big to rebuild: its remaining fragments go to lwIP untouched
  uint32_t src, dst;
  uint16_t id;
  uint8_t proto;
  uint8_t hlen;                        // header length of the first fragment (0 = not seen yet)
  uint32_t total;                      // payload bytes (0 = last fragment not seen yet)
  uint32_t t0;
  uint8_t hdr[60];
  uint8_t *buf;                        // HLR_IPFRAG_MAX bytes, PSRAM
  uint8_t have[HLR_IPFRAG_MAX / 8 / 8];   // one bit per 8-byte unit received
};

Slot s_slot[IPFRAG_SLOTS];
volatile bool s_active = false;
volatile uint32_t s_frags, s_done, s_timeouts, s_oversize, s_nomem, s_bad, s_evicted;

void slotFree(Slot &s) { s.used = false; }

void expire(uint32_t now) {
  for (Slot &s : s_slot)
    if (s.used && now - s.t0 > IPFRAG_TIMEOUT_MS) { if (!s.passing) s_timeouts++; slotFree(s); }
}

Slot *slotFor(const ip_hdr *ih, uint32_t now) {
  uint32_t src = ih->src.addr, dst = ih->dest.addr;
  uint16_t id = IPH_ID(ih);
  uint8_t proto = IPH_PROTO(ih);
  Slot *freeS = nullptr, *oldest = nullptr;
  for (Slot &s : s_slot) {
    if (s.used && s.src == src && s.dst == dst && s.id == id && s.proto == proto) return &s;
    if (!s.used && !freeS) freeS = &s;
    if (s.used && (!oldest || (int32_t)(s.t0 - oldest->t0) < 0)) oldest = &s;
  }
  Slot *s = freeS;
  if (!s) { s = oldest; s_evicted++; }   // all busy: the oldest incomplete datagram gives way
  if (!s->buf) {
    s->buf = (uint8_t *)heap_caps_malloc(HLR_IPFRAG_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s->buf) return nullptr;
  }
  s->used = true; s->src = src; s->dst = dst; s->id = id; s->proto = proto;
  s->passing = false; s->hlen = 0; s->total = 0; s->t0 = now;
  memset(s->have, 0, sizeof(s->have));
  return s;
}

bool complete(const Slot &s) {
  if (!s.hlen || !s.total) return false;
  uint32_t units = (s.total + 7) / 8;
  for (uint32_t u = 0; u < units; u++)
    if (!(s.have[u >> 3] & (1u << (u & 7)))) return false;
  return true;
}

// Takes one fragment. Returns the whole datagram once complete; else NULL with p
// consumed (*pass false), or NULL with p untouched (*pass true): a fragment that
// cannot be kept (no buffer, or past the size limit) goes to lwIP as before 1.8.0,
// which still routes it on a LAN without NAT.
pbuf *reass(pbuf *p, bool *pass) {
  *pass = false;
  s_frags++;
  uint32_t now = sys_now();
  expire(now);
  const ip_hdr *ih = (const ip_hdr *)p->payload;
  uint32_t hlen = IPH_HL_BYTES(ih), iplen = lwip_ntohs(IPH_LEN(ih));
  uint16_t off = lwip_ntohs(IPH_OFFSET(ih));
  bool mf = off & IP_MF;
  uint32_t offset = (uint32_t)(off & IP_OFFMASK) * 8;
  if (hlen < IP_HLEN || iplen < hlen || iplen > p->tot_len || p->len < hlen ||
      inet_chksum(p->payload, hlen) != 0) { s_bad++; pbuf_free(p); return nullptr; }
  uint32_t dlen = iplen - hlen;
  if ((mf && (dlen == 0 || (dlen & 7))) || (!mf && dlen == 0 && offset == 0)) { s_bad++; pbuf_free(p); return nullptr; }

  Slot *s = slotFor(ih, now);
  if (!s) { s_nomem++; *pass = true; return nullptr; }
  if (s->passing) { *pass = true; return nullptr; }
  if (offset + dlen > HLR_IPFRAG_MAX) { s_oversize++; s->passing = true; *pass = true; return nullptr; }   // until it times out
  pbuf_copy_partial(p, s->buf + offset, (u16_t)dlen, (u16_t)hlen);
  if (offset == 0) { memcpy(s->hdr, p->payload, hlen); s->hlen = (uint8_t)hlen; }
  if (!mf) {
    if (s->total && s->total != offset + dlen) { s_bad++; slotFree(*s); pbuf_free(p); return nullptr; }
    s->total = offset + dlen;
  }
  for (uint32_t u = offset / 8, e = (offset + dlen + 7) / 8; u < e; u++) s->have[u >> 3] |= (uint8_t)(1u << (u & 7));
  pbuf_free(p);
  if (!complete(*s)) return nullptr;

  uint32_t len = s->hlen + s->total;
  if (len > 0xFFFF || heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < IPFRAG_INTERNAL_FLOOR ||
      heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < len + IPFRAG_PSRAM_MARGIN) {
    s_nomem++; slotFree(*s); return nullptr;
  }
  // PBUF_LINK leaves room for the Ethernet header if the datagram is forwarded unfragmented
  pbuf *q = pbuf_alloc(PBUF_LINK, (u16_t)len, PBUF_RAM);
  if (!q) { s_nomem++; slotFree(*s); return nullptr; }
  ip_hdr *h = (ip_hdr *)s->hdr;
  IPH_LEN_SET(h, lwip_htons((u16_t)len));
  IPH_OFFSET_SET(h, 0);
  IPH_CHKSUM_SET(h, 0);
  IPH_CHKSUM_SET(h, inet_chksum(h, s->hlen));
  pbuf_take(q, s->hdr, s->hlen);
  pbuf_take_at(q, s->buf, (u16_t)s->total, s->hlen);
  slotFree(*s);
  s_done++;
  return q;
}

}  // namespace

extern "C" err_t __real_ip4_input(struct pbuf *p, struct netif *inp);

// Runs in the lwIP thread (tcpip_input -> ethernet_input / ip_input).
extern "C" err_t __wrap_ip4_input(struct pbuf *p, struct netif *inp) {
  s_active = true;
  if (p && p->len >= IP_HLEN) {
    const ip_hdr *ih = (const ip_hdr *)p->payload;
    if (IPH_V(ih) == 4 && (IPH_OFFSET(ih) & PP_HTONS(IP_OFFMASK | IP_MF))) {
      bool pass;
      pbuf *q = reass(p, &pass);
      if (!q && !pass) return ERR_OK;   // kept, or dropped and counted
      if (q) p = q;                     // the whole datagram; else the fragment as it came
    }
    ih = (const ip_hdr *)p->payload;
    if (IPH_V(ih) == 4 && netIsolateDrop(inp, p)) {   // networks kept apart (*.lan.isolate)
      pbuf_free(p);
      return ERR_OK;
    }
  }
  return __real_ip4_input(p, inp);
}

bool ipfragActive() { return s_active; }

void ipfragJson(cJSON *o) {
  if (!o) return;
  int pending = 0;
  for (const Slot &s : s_slot) pending += s.used;
  cJSON_AddBoolToObject(o, "active", s_active);
  cJSON_AddNumberToObject(o, "max_bytes", HLR_IPFRAG_MAX);
  cJSON_AddNumberToObject(o, "fragments", s_frags);
  cJSON_AddNumberToObject(o, "reassembled", s_done);
  cJSON_AddNumberToObject(o, "pending", pending);
  cJSON_AddNumberToObject(o, "timeouts", s_timeouts);
  cJSON_AddNumberToObject(o, "evicted", s_evicted);
  cJSON_AddNumberToObject(o, "drop_oversize", s_oversize);
  cJSON_AddNumberToObject(o, "drop_nomem", s_nomem);
  cJSON_AddNumberToObject(o, "drop_bad", s_bad);
}
