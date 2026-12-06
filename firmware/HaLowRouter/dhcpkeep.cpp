// Stable DHCP addresses across restarts (see dhcpkeep.h).
//
// Threads: the table is changed in the tcpip thread (DHCP hook) and copied out by
// the loop task to be saved; s_mux is held only for those short copies.
#include "halow_if.h"   // must come first: lwIP struct layout (see netmgr.cpp)
#include <Preferences.h>
#include <esp_idf_version.h>
#include <esp_memory_utils.h>
#include <lwip/mem.h>
#include <lwip/netif.h>
#include <lwip/udp.h>
#include <dhcpserver/dhcpserver.h>
#include <dhcpserver/dhcpserver_options.h>

#include "dhcpkeep.h"
#include "clients.h"
#include "netmgr.h"
#include "logbuf.h"

#if ESP_IDF_VERSION_MAJOR != 5 || ESP_IDF_VERSION_MINOR != 1
#error "dhcpkeep.cpp mirrors ESP-IDF 5.1's struct dhcps_t: check components/lwip/apps/dhcpserver/dhcpserver.c"
#endif

// --- mirror of ESP-IDF 5.1.7 dhcpserver.c internals ------------------------
// Checked at runtime for every server: dhcps_pcb must be the PCB the hook is on,
// the server started, and its addresses must match its netif.
struct KeepListNode {
  void *pnode;   // struct dhcps_pool *
  KeepListNode *pnext;
};
struct DhcpsMirror {
  struct netif *dhcps_netif;
  ip4_addr_t broadcast_dhcps;
  ip4_addr_t server_address;
  ip4_addr_t dns_server[DNS_TYPE_MAX];
  ip4_addr_t client_address;
  ip4_addr_t client_address_plus;
  ip4_addr_t dhcps_mask;
  KeepListNode *plist;
  bool renew;
  dhcps_lease_t dhcps_poll;
  dhcps_time_t dhcps_lease_time;
  dhcps_offer_t dhcps_offer;
  dhcps_offer_t dhcps_dns;
  dhcps_cb_t dhcps_cb;
  void *dhcps_cb_arg;
  struct udp_pcb *dhcps_pcb;
  int state;   // dhcps_handle_state: 1 = DHCPS_HANDLE_STARTED
  bool has_declined_ip;
};
static const int DHCPS_STARTED = 1;

// --- table ------------------------------------------------------------------
static const char *NVS_NS = "router";   // same namespace as the config: configErase() clears it
static const char *NVS_KEY = "leases";
static const uint8_t TABLE_VER = 1;
static const int TABLE_MAX = 64;     // 4 LANs x CONFIG_LWIP_DHCPS_MAX_STATION_NUM (16) leases at a time
static const int RESERVE_MAX = 8;    // per server at start, and at most half its pool / station limit
static const uint32_t DECLINE_MS = 10 * 60 * 1000UL;   // a declined address is not handed out for this long
static const int SAVES_PER_HOUR = 10;                  // flash wear limit, whatever the device churn

struct Entry {
  uint8_t used;
  uint8_t lan;
  uint8_t mac[6];
  uint32_t ip;    // network order
  uint32_t seq;   // last time it was handed out (higher = more recent)
};
struct Table {
  uint8_t ver;
  uint8_t pad[3];
  uint32_t seq;
  Entry e[TABLE_MAX];
};
static Table s_t;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_dirty = false;   // an address changed: save soon
static volatile bool s_touched = false; // only the order changed: save with the next change, or hourly
static volatile bool s_frozen = false;  // factory reset done: never write again before the restart
static bool s_loaded = false;

// Addresses a device declined (DHCPDECLINE: in use by another host). tcpip thread only.
struct Declined {
  uint8_t lan;
  uint32_t ip;
  uint32_t atMs;
};
static Declined s_declined[8];

// Servers whose layout check failed (logged once each).
static void *s_bad[6];

static void macStr(const uint8_t *m, char *b) {
  snprintf(b, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static DhcpsMirror *server(void *arg, struct udp_pcb *pcb, int *lan) {
  DhcpsMirror *d = (DhcpsMirror *)arg;
  if (!d || !s_loaded) return nullptr;
  if (!esp_ptr_in_dram(arg) && !esp_ptr_external_ram(arg)) return nullptr;   // dhcps_new() is heap memory
  for (void *b : s_bad)
    if (b == arg) return nullptr;
  bool ok = d->dhcps_pcb == pcb && d->state == DHCPS_STARTED && d->dhcps_netif &&
            d->server_address.addr == ip4_addr_get_u32(netif_ip4_addr(d->dhcps_netif)) && d->dhcps_poll.start_ip.addr &&
            d->dhcps_poll.end_ip.addr;
  if (!ok) {
    for (void *&b : s_bad)
      if (!b) { b = arg; break; }
    logf("dhcp: server %p does not match the expected ESP-IDF layout; its addresses are not kept", arg);
    return nullptr;
  }
  int l = netLanOfNetif(d->dhcps_netif);
  if (l < 0) return nullptr;
  if (lan) *lan = l;
  return d;
}

static struct dhcps_pool *poolOf(KeepListNode *n) { return (struct dhcps_pool *)n->pnode; }

static bool hasMac(DhcpsMirror *d, const uint8_t *mac) {
  for (KeepListNode *n = d->plist; n; n = n->pnext)
    if (!memcmp(poolOf(n)->mac, mac, 6)) return true;
  return false;
}

static int poolCount(DhcpsMirror *d) {
  int c = 0;
  for (KeepListNode *n = d->plist; n; n = n->pnext) c++;
  return c;
}

static bool recentlyDeclined(int lan, uint32_t ip) {
  uint32_t now = millis();
  for (const Declined &x : s_declined)
    if (x.ip == ip && x.lan == lan && now - x.atMs < DECLINE_MS) return true;
  return false;
}

// In this server's pool (checked both ways the server compares), not its own
// address, not recently declined, and not leased to another device.
static bool usable(DhcpsMirror *d, int lan, uint32_t ip, const uint8_t *mac) {
  if (!ip || ip == d->server_address.addr || recentlyDeclined(lan, ip)) return false;
  uint32_t h = ntohl(ip), s = ntohl(d->dhcps_poll.start_ip.addr), e = ntohl(d->dhcps_poll.end_ip.addr);
  if (h < s || h > e) return false;
  if (ip > d->dhcps_poll.end_ip.addr) return false;   // parse_msg() compares in network order
  for (KeepListNode *n = d->plist; n; n = n->pnext)
    if (poolOf(n)->ip.addr == ip && memcmp(poolOf(n)->mac, mac, 6)) return false;
  return true;
}

// Same order as dhcpserver.c's node_insert_to_list() (ascending, raw compare);
// allocated the way the server allocates, since it frees these nodes itself.
static bool insertLease(DhcpsMirror *d, uint32_t ip, const uint8_t *mac) {
  struct dhcps_pool *p = (struct dhcps_pool *)mem_calloc(1, sizeof(struct dhcps_pool));
  KeepListNode *node = (KeepListNode *)mem_calloc(1, sizeof(KeepListNode));
  if (!p || !node) {
    if (p) free(p);
    if (node) free(node);
    return false;
  }
  p->ip.addr = ip;
  memcpy(p->mac, mac, 6);
  p->lease_timer = (d->dhcps_lease_time * DHCPS_LEASE_UNIT) / DHCPS_COARSE_TIMER_SECS;
  node->pnode = p;
  KeepListNode **pp = &d->plist;
  while (*pp && poolOf(*pp)->ip.addr <= ip) pp = &(*pp)->pnext;
  node->pnext = *pp;
  *pp = node;
  return true;
}

static int findEntry(int lan, const uint8_t *mac) {
  for (int i = 0; i < TABLE_MAX; i++)
    if (s_t.e[i].used && s_t.e[i].lan == lan && !memcmp(s_t.e[i].mac, mac, 6)) return i;
  return -1;
}

// Another device of this LAN is remembered with ip (caller holds s_mux).
static bool rememberedForOther(int lan, uint32_t ip, const uint8_t *mac) {
  for (const Entry &e : s_t.e)
    if (e.used && e.lan == lan && e.ip == ip && memcmp(e.mac, mac, 6)) return true;
  return false;
}

// --- tcpip thread -----------------------------------------------------------

void dhcpKeepServerHooked(void *arg, struct udp_pcb *pcb) {
  int lan;
  DhcpsMirror *d = server(arg, pcb, &lan);
  if (!d) return;
  // the most recent devices of this LAN first
  Entry pick[RESERVE_MAX];
  int n = 0;
  portENTER_CRITICAL(&s_mux);
  for (int k = 0; k < RESERVE_MAX; k++) {
    int best = -1;
    for (int i = 0; i < TABLE_MAX; i++) {
      const Entry &e = s_t.e[i];
      if (!e.used || e.lan != lan) continue;
      bool taken = false;
      for (int j = 0; j < n; j++)
        if (!memcmp(pick[j].mac, e.mac, 6)) taken = true;
      if (!taken && (best < 0 || e.seq > s_t.e[best].seq)) best = i;
    }
    if (best < 0) break;
    pick[n++] = s_t.e[best];
  }
  portEXIT_CRITICAL(&s_mux);
  // leave at least half the pool (and of the server's station limit) to devices it does not know
  int poolSize = (int)(ntohl(d->dhcps_poll.end_ip.addr) - ntohl(d->dhcps_poll.start_ip.addr)) + 1;
  int limit = CONFIG_LWIP_DHCPS_MAX_STATION_NUM / 2;
  if (poolSize / 2 < limit) limit = poolSize / 2;
  int kept = 0;
  for (int i = 0; i < n; i++) {
    if (poolCount(d) >= limit) break;
    if (hasMac(d, pick[i].mac) || !usable(d, lan, pick[i].ip, pick[i].mac)) continue;
    if (insertLease(d, pick[i].ip, pick[i].mac)) kept++;
  }
  if (kept) logf("dhcp: %s: reserved %d address%s from before the restart", clientIfName((uint8_t)lan), kept, kept == 1 ? "" : "es");
}

void dhcpKeepBefore(void *arg, struct udp_pcb *pcb, const uint8_t mac[6], int type, uint32_t reqIp, uint32_t ciaddr) {
  if (type != 1 && type != 3 && type != 4) return;   // DISCOVER, REQUEST, DECLINE
  int lan;
  DhcpsMirror *d = server(arg, pcb, &lan);
  if (!d) return;
  char m[18];
  ip4_addr_t a;
  if (type == 4) {
    // the device found its address in use (option 50): do not offer it again for a while,
    // and forget it if it is the one remembered for this device (a test MAC changes nothing)
    if (!reqIp || dhcpKeepTestMac(mac)) return;
    Declined *slot = &s_declined[0];
    for (Declined &x : s_declined)
      if (x.atMs < slot->atMs || !x.ip) slot = &x;
    slot->lan = (uint8_t)lan;
    slot->ip = reqIp;
    slot->atMs = millis();
    if (!slot->atMs) slot->atMs = 1;
    portENTER_CRITICAL(&s_mux);
    int i = findEntry(lan, mac);
    if (i >= 0 && s_t.e[i].ip == reqIp) {
      s_t.e[i].used = 0;
      s_dirty = true;
    }
    portEXIT_CRITICAL(&s_mux);
    macStr(mac, m);
    a.addr = reqIp;
    logf("dhcp: %s: %s declined %s (in use by another host)", clientIfName((uint8_t)lan), m, ip4addr_ntoa(&a));
    return;
  }
  if (hasMac(d, mac)) return;   // the server already knows this device
  // 1. the address remembered for this device; 2. the address it asks for (it had it
  // before this unit restarted), unless another device is remembered with it
  uint32_t asked = reqIp ? reqIp : ciaddr;
  portENTER_CRITICAL(&s_mux);
  int i = findEntry(lan, mac);
  uint32_t rem = i >= 0 ? s_t.e[i].ip : 0;
  bool askedOther = asked && rememberedForOther(lan, asked, mac);
  portEXIT_CRITICAL(&s_mux);
  uint32_t want = 0;
  const char *why = "";
  if (rem && usable(d, lan, rem, mac)) {
    want = rem;
    why = "remembered";
  } else if (asked && !askedOther && usable(d, lan, asked, mac)) {
    want = asked;
    why = "requested";
  }
  if (!want || !insertLease(d, want, mac)) return;
  macStr(mac, m);
  a.addr = want;
  logf("dhcp: %s: %s keeps %s (%s)", clientIfName((uint8_t)lan), m, ip4addr_ntoa(&a), why);
}

void dhcpKeepAfter(void *arg, struct udp_pcb *pcb, const uint8_t mac[6], int type) {
  if (type != 3 || dhcpKeepTestMac(mac)) return;   // REQUEST: still listed = ACKed (a NAK removes the entry)
  int lan;
  DhcpsMirror *d = server(arg, pcb, &lan);
  if (!d) return;
  ip4_addr_t ip;
  if (!dhcp_search_ip_on_mac((dhcps_t *)d, (u8_t *)mac, &ip) || !ip.addr) return;
  portENTER_CRITICAL(&s_mux);
  int i = findEntry(lan, mac);
  if (i < 0) {
    for (int k = 0; k < TABLE_MAX; k++)
      if (!s_t.e[k].used) { i = k; break; }
    if (i < 0) {   // full: replace the device not seen for the longest time
      i = 0;
      for (int k = 1; k < TABLE_MAX; k++)
        if (s_t.e[k].seq < s_t.e[i].seq) i = k;
    }
    s_t.e[i].used = 1;
    s_t.e[i].lan = (uint8_t)lan;
    memcpy(s_t.e[i].mac, mac, 6);
    s_t.e[i].ip = 0;
  }
  Entry &e = s_t.e[i];
  if (e.ip != ip.addr) {
    e.ip = ip.addr;
    s_dirty = true;
  } else {
    s_touched = true;
  }
  e.seq = ++s_t.seq;
  portEXIT_CRITICAL(&s_mux);
}

// --- several gateways on one mesh (meshgw.cpp), tcpip thread ---------------------

bool dhcpKeepTestMac(const uint8_t mac[6]) {
  return mac[0] == 0x02 && mac[1] == 0x48 && mac[2] == 0x4C && mac[3] == 0x52;
}

int dhcpKeepServerLan(void *arg, struct udp_pcb *pcb) {
  int lan;
  return server(arg, pcb, &lan) ? lan : -1;
}

int dhcpKeepNode(void *arg, struct udp_pcb *pcb, const uint8_t mac[6], uint32_t *ip) {
  DhcpsMirror *d = server(arg, pcb, nullptr);
  if (!d) return -1;
  for (KeepListNode *n = d->plist; n; n = n->pnext)
    if (!memcmp(poolOf(n)->mac, mac, 6)) {
      if (ip) *ip = poolOf(n)->ip.addr;
      return 1;
    }
  return 0;
}

// Unlinks the node the way dhcpserver.c's node_remove_from_list() does and frees both parts
// as the server frees them (MEM_LIBC_MALLOC: mem_free is free).
bool dhcpKeepPurge(void *arg, struct udp_pcb *pcb, const uint8_t mac[6]) {
  DhcpsMirror *d = server(arg, pcb, nullptr);
  if (!d) return false;
  for (KeepListNode **pp = &d->plist; *pp; pp = &(*pp)->pnext) {
    KeepListNode *n = *pp;
    if (memcmp(poolOf(n)->mac, mac, 6)) continue;
    *pp = n->pnext;
    free(n->pnode);
    free(n);
    return true;
  }
  return false;
}

int dhcpKeepNodes(void *arg, struct udp_pcb *pcb) {
  DhcpsMirror *d = server(arg, pcb, nullptr);
  return d ? poolCount(d) : -1;
}

int dhcpKeepEachNode(void *arg, struct udp_pcb *pcb, void (*fn)(const uint8_t *mac, uint32_t ip, void *ctx), void *ctx) {
  DhcpsMirror *d = server(arg, pcb, nullptr);
  if (!d) return -1;
  int c = 0;
  for (KeepListNode *n = d->plist; n; n = n->pnext, c++) fn(poolOf(n)->mac, poolOf(n)->ip.addr, ctx);
  return c;
}

void dhcpKeepForgetMacT(int lan, const uint8_t mac[6]) {
  portENTER_CRITICAL(&s_mux);
  int i = findEntry(lan, mac);
  if (i >= 0) {
    s_t.e[i].used = 0;
    s_dirty = true;
  }
  portEXIT_CRITICAL(&s_mux);
}

// --- loop task ----------------------------------------------------------------

void dhcpKeepBegin() {
  s_frozen = false;   // a factory reset at boot (BOOT button) erased the table already; carry on
  memset(&s_t, 0, sizeof(s_t));
  Preferences p;
  if (p.begin(NVS_NS, true)) {
    if (p.getBytesLength(NVS_KEY) == sizeof(s_t)) {
      p.getBytes(NVS_KEY, &s_t, sizeof(s_t));
      if (s_t.ver != TABLE_VER) memset(&s_t, 0, sizeof(s_t));
    }
    p.end();
  }
  s_t.ver = TABLE_VER;
  int n = 0;
  for (const Entry &e : s_t.e) n += e.used ? 1 : 0;
  if (n) logf("dhcp: %d remembered address%s", n, n == 1 ? "" : "es");
  s_loaded = true;
}

void dhcpKeepForget() {
  s_frozen = true;
  portENTER_CRITICAL(&s_mux);
  memset(s_t.e, 0, sizeof(s_t.e));
  s_dirty = false;
  s_touched = false;
  portEXIT_CRITICAL(&s_mux);
}

void dhcpKeepLoop() {
  static uint32_t lastSave = 0, firstDirty = 0, hourStart = 0;
  static int savesThisHour = 0;
  uint32_t now = millis();
  if (s_frozen || (!s_dirty && !s_touched)) return;
  if (s_dirty) {
    // a few seconds' delay groups the leases handed out right after a restart
    if (!firstDirty) firstDirty = now ? now : 1;
    if (now - firstDirty < 5000) return;
  } else if (now - lastSave < 3600000UL) {
    return;
  }
  if (now - hourStart >= 3600000UL) {
    hourStart = now;
    savesThisHour = 0;
  }
  if (savesThisHour >= SAVES_PER_HOUR) return;   // heavy churn: wait for the next hour
  static Table copy;   // loop task only
  portENTER_CRITICAL(&s_mux);
  memcpy(&copy, &s_t, sizeof(copy));
  bool wasDirty = s_dirty, wasTouched = s_touched;
  s_dirty = false;
  s_touched = false;
  portEXIT_CRITICAL(&s_mux);
  firstDirty = 0;
  lastSave = now;
  savesThisHour++;
  Preferences p;
  bool ok = p.begin(NVS_NS, false);
  if (ok) {
    ok = p.putBytes(NVS_KEY, &copy, sizeof(copy)) == sizeof(copy);
    p.end();
  }
  if (!ok) {
    logf("dhcp: saving remembered addresses failed");
    if (wasDirty) s_dirty = true;   // retried after the usual delay, within the hourly limit
    if (wasTouched) s_touched = true;
  }
}
