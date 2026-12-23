#include "halow_if.h"   // keeps struct netif layout consistent (see netmgr.cpp)
#include <lwip/tcpip.h>
#include <lwip/udp.h>
#include <lwip/ip.h>
#include <lwip/pbuf.h>

#include "dnsproxy.h"
#include <esp_heap_caps.h>
#include "netmgr.h"
#include "config.h"
#include "logbuf.h"
#include "clients.h"
#include "uplinks.h"
#include "uplink_wrap.h"
#include <esp_random.h>

// Everything below runs in the lwIP tcpip thread, so no locking is needed.

static const int SLOTS = 32;
static const uint32_t SLOT_TIMEOUT_MS = 6000;
static const size_t MAX_MSG = 1500;

struct Pending {
  bool used;
  uint16_t clientId;
  uint16_t upId;
  ip_addr_t client;
  u16_t clientPort;
  uint32_t t;
  uint32_t ups[2];   // upstream servers this query went to (replies only accepted from them)
};

static struct udp_pcb *s_srv = nullptr;   // :53 for clients
static struct udp_pcb *s_up = nullptr;    // ephemeral port toward upstream
// in PSRAM (3 KB), made by dnsProxyBegin before the listener starts (1.10.1: internal RAM is an AP's scarcest)
static Pending *s_slots = nullptr;   // [SLOTS]
static uint8_t *s_buf = nullptr;     // [MAX_MSG]

static bool nameMatches(const char *q) {
  const char *h = cfg.sys.hostname;
  size_t hl = strlen(h);
  if (!strcasecmp(q, h) || !strcasecmp(q, "router.lan") || !strcasecmp(q, "router")) return true;
  if (!strncasecmp(q, h, hl) && (!strcasecmp(q + hl, ".lan") || !strcasecmp(q + hl, ".local"))) return true;
  return false;
}

// Parse the first question name into dotted form. Returns offset after QTYPE/QCLASS, or 0.
static size_t parseQuestion(const uint8_t *m, size_t len, char *name, size_t nlen, uint16_t *qtype) {
  size_t off = 12, o = 0;
  while (off < len) {
    uint8_t l = m[off++];
    if (l == 0) break;
    if (l & 0xC0 || off + l > len || o + l + 2 > nlen) return 0;
    if (o) name[o++] = '.';
    memcpy(name + o, m + off, l);
    o += l;
    off += l;
  }
  name[o] = 0;
  if (off + 4 > len) return 0;
  *qtype = (m[off] << 8) | m[off + 1];
  return off + 4;
}

static void sendLocalAnswer(const ip_addr_t *dst, u16_t port, size_t qend, uint16_t qtype, uint32_t ip) {
  // Reuse the query: set response flags, ANCOUNT, append one A record.
  bool isA = qtype == 1;
  size_t len = qend + (isA ? 16 : 0);
  s_buf[2] = 0x84 | (s_buf[2] & 0x01);   // QR, AA, keep RD
  s_buf[3] = 0x80;                        // RA, NOERROR
  s_buf[6] = 0; s_buf[7] = isA ? 1 : 0;   // ANCOUNT
  s_buf[8] = s_buf[9] = s_buf[10] = s_buf[11] = 0;
  if (isA) {
    uint8_t *a = s_buf + qend;
    a[0] = 0xC0; a[1] = 12;               // pointer to the question name
    a[2] = 0; a[3] = 1;                   // TYPE A
    a[4] = 0; a[5] = 1;                   // CLASS IN
    a[6] = 0; a[7] = 0; a[8] = 0; a[9] = 60;  // TTL 60 s
    a[10] = 0; a[11] = 4;
    memcpy(a + 12, &ip, 4);               // already network order
  }
  struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
  if (!p) return;
  memcpy(p->payload, s_buf, len);
  udp_sendto(s_srv, p, dst, port);
  pbuf_free(p);
}

static void onClientQuery(void *, struct udp_pcb *, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
  // Only serve clients that reached us on a LAN address (not the WAN)
  const ip_addr_t *dst = ip_current_dest_addr();
  uint32_t dstIp = dst ? ip4_addr_get_u32(ip_2_ip4(dst)) : 0;
  // Only serve hosts inside a LAN subnet that asked one of our LAN addresses. With several
  // uplinks, also never a query that came in over an uplink: a host on an uplink network
  // whose subnet overlaps a LAN would pass the subnet test.
  uint32_t srcIp = IP_IS_V4(addr) ? ip4_addr_get_u32(ip_2_ip4(addr)) : 0;
  bool multi = uplinksMulti();
  if (!cfg.sys.dnsProxy || !netIsLanAddress(IPAddress(dstIp)) || !netIsLanClient(IPAddress(srcIp)) ||
      (multi && netIsUplinkNetifT(ip_current_input_netif())) || p->tot_len < 17 || p->tot_len > MAX_MSG) {
    pbuf_free(p);
    return;
  }
  size_t len = pbuf_copy_partial(p, s_buf, MAX_MSG, 0);
  pbuf_free(p);
  if (s_buf[2] & 0x80) return;  // not a query

  char name[128];
  uint16_t qtype = 0;
  size_t qend = parseQuestion(s_buf, len, name, sizeof(name), &qtype);
  if (qend && nameMatches(name)) {   // the router's own names always win
    sendLocalAnswer(addr, port, qend, qtype, dstIp);
    return;
  }
  // <device>.lan / <unit>.lan from the client list (only names reachable from here)
  uint32_t devIp = 0;
  if (qend && clientsDnsLookup(name, &devIp)) {
    sendLocalAnswer(addr, port, qend, qtype, devIp);
    return;
  }

  // EDNS: a query is normally QD=1 and AR=1 (the OPT record) right after the question.
  // Clamp its advertised UDP payload size to 1232 so large answers are truncated
  // (TC=1, client retries) instead of arriving as fragments we cannot reassemble.
  uint16_t arcount = (s_buf[10] << 8) | s_buf[11];
  if (qend && arcount && s_buf[4] == 0 && s_buf[5] == 1 && s_buf[6] == 0 && s_buf[7] == 0 && s_buf[8] == 0 &&
      s_buf[9] == 0 && qend + 11 <= len && s_buf[qend] == 0 && s_buf[qend + 1] == 0 && s_buf[qend + 2] == 41) {
    uint16_t sz = (s_buf[qend + 3] << 8) | s_buf[qend + 4];
    if (sz > 1232) { s_buf[qend + 3] = 1232 >> 8; s_buf[qend + 4] = 1232 & 0xFF; }
  }

  uint32_t now = sys_now();
  int slot = -1;
  for (int i = 0; i < SLOTS; i++) {
    if (s_slots[i].used && now - s_slots[i].t > SLOT_TIMEOUT_MS) s_slots[i].used = false;
    if (!s_slots[i].used && slot < 0) slot = i;
  }
  if (slot < 0) return;  // overloaded; client will retry

  Pending &s = s_slots[slot];
  s.used = true;
  s.clientId = (s_buf[0] << 8) | s_buf[1];
  // Random transaction ID (not in use by another pending query) against spoofing
  bool clash;
  do {
    s.upId = (uint16_t)esp_random();
    clash = false;
    for (int i = 0; i < SLOTS; i++)
      if (i != slot && s_slots[i].used && s_slots[i].upId == s.upId) clash = true;
  } while (clash);
  ip_addr_copy(s.client, *addr);
  s.clientPort = port;
  s.t = now;
  s_buf[0] = s.upId >> 8;
  s_buf[1] = s.upId & 0xFF;

  // Send to both upstream servers; the first reply wins. With several uplinks they are the
  // active uplink's, as the last routing pass published it, and the query leaves through
  // that uplink: routing would send it over a standby uplink whose subnet holds the server
  // (on-link there), even while that standby passes no data. A server inside a LAN (a
  // Pi-hole) is routed as usual.
  uint32_t ups[2];
  for (int i = 0; i < 2; i++) ups[i] = (uint32_t)(multi ? netUpstreamDnsT(i) : netUpstreamDns(i));
  struct netif *o = multi ? g_ulActive : nullptr;
  if (o && (!netif_is_up(o) || !ip4_addr_get_u32(netif_ip4_addr(o)))) o = nullptr;
  s.ups[0] = ups[0];
  s.ups[1] = ups[1];
  for (int i = 0; i < 2; i++) {
    if (!ups[i] || (i == 1 && ups[1] == ups[0])) continue;
    struct pbuf *q = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
    if (!q) break;
    memcpy(q->payload, s_buf, len);
    ip_addr_t up;
    ip_addr_set_ip4_u32(&up, ups[i]);
    IP_SET_TYPE(&up, IPADDR_TYPE_V4);
    if (o && !netInLanSubnet(ups[i])) udp_sendto_if(s_up, q, &up, 53, o);
    else udp_sendto(s_up, q, &up, 53);
    pbuf_free(q);
  }
}

static void onUpstreamReply(void *, struct udp_pcb *, struct pbuf *p, const ip_addr_t *from, u16_t port) {
  if (port != 53 || p->tot_len < 12 || p->tot_len > MAX_MSG) { pbuf_free(p); return; }
  size_t len = pbuf_copy_partial(p, s_buf, MAX_MSG, 0);
  pbuf_free(p);
  uint16_t id = (s_buf[0] << 8) | s_buf[1];
  for (int i = 0; i < SLOTS; i++) {
    Pending &s = s_slots[i];
    if (!s.used || s.upId != id) continue;
    uint32_t src = IP_IS_V4(from) ? ip4_addr_get_u32(ip_2_ip4(from)) : 0;
    if (!src || (src != s.ups[0] && src != s.ups[1])) return;   // not from the server we asked
    s.used = false;
    s_buf[0] = s.clientId >> 8;
    s_buf[1] = s.clientId & 0xFF;
    struct pbuf *r = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
    if (!r) return;
    memcpy(r->payload, s_buf, len);
    udp_sendto(s_srv, r, &s.client, s.clientPort);
    pbuf_free(r);
    return;
  }
}

static void startCb(void *) {
  s_srv = udp_new_ip_type(IPADDR_TYPE_V4);
  s_up = udp_new_ip_type(IPADDR_TYPE_V4);
  if (!s_srv || !s_up) { logf("dns: pcb alloc failed"); return; }
  if (udp_bind(s_srv, IP4_ADDR_ANY, 53) != ERR_OK) { logf("dns: bind :53 failed"); return; }
  udp_bind(s_up, IP4_ADDR_ANY, 0);
  udp_recv(s_srv, onClientQuery, nullptr);
  udp_recv(s_up, onUpstreamReply, nullptr);
  logf("dns: proxy listening on LAN addresses, port 53");
}

// every flush (any cause, proxy on or off), written only here in the tcpip thread
static volatile uint32_t s_dnsFlushes = 0;

void dnsProxyFlushT() {
  for (int i = 0; i < SLOTS; i++) s_slots[i].used = false;
  s_dnsFlushes = s_dnsFlushes + 1;
}

uint32_t dnsProxyFlushCount() { return s_dnsFlushes; }

static void flushCb(void *) { dnsProxyFlushT(); }

void dnsProxyFlush() {
  if (cfg.sys.dnsProxy) tcpip_callback(flushCb, nullptr);
}

void dnsProxyBegin() {
  if (!cfg.sys.dnsProxy) return;
  s_slots = (Pending *)heap_caps_calloc(SLOTS, sizeof(Pending), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_buf = (uint8_t *)heap_caps_malloc(MAX_MSG, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_slots) s_slots = (Pending *)calloc(SLOTS, sizeof(Pending));   // no PSRAM
  if (!s_buf) s_buf = (uint8_t *)malloc(MAX_MSG);
  if (!s_slots || !s_buf) {
    logf("dns: out of memory, DNS proxy off");
    return;
  }
  tcpip_callback(startCb, nullptr);
}
