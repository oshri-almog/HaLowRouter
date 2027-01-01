// Client registry and network-wide client list (see clients.h).
//
// Threads and locking (lwIP runs without core locking, so lwIP internals are
// only touched in the tcpip thread):
//  - tcpip thread: DHCP hostname hook, ARP scan, protocol RX (copies datagrams
//    into a ring), protocol TX (sends prepared datagrams), DNS lookups.
//  - Arduino loop task: everything else: association refresh, protocol
//    processing, remote views, the merged view, /api/clients, DNS table build.
//  - esp event task: Wi-Fi AP lease events (clientsNoteLease).
// Shared state is the local registry (s_regMux), the RX ring (s_rxMux) and the
// DNS table (s_dnsMux); each portMUX is held only for short copies/scans and
// nothing is called while holding it. Remote views and the merged view are
// owned by the loop task alone (the web server runs there too).
//
// Sharing protocol (UDP 5356, unauthenticated: display data only):
//  REPORT  unit -> its WAN gateway, every 10 s and at most every 2 s on change:
//          this unit + its devices + the subtrees its downstream units reported.
//          With several uplinks: the active uplink's gateway, sent out of that uplink.
//  NETWORK gateway -> the reporting unit: the gateway's merged view of the
//          whole network (minus what the receiver reported itself).
// Each datagram is a self-contained JSON object of at most 1400 bytes (no IP
// reassembly on either side); a message is split into up to 16 parts:
//  {"v":1,"t":"rep"|"net","s":<sender>,"id":<msg id>,"part":i,["w":s,]
//   "u":[{"n","ip","mac","p","gw","fw","a"[,"lr","lt","ll","lg"]}...],
//   "d":[[mac,ip,iface,host,rssi,unit,flags,age_s[,rtt_ms,loss]]...],"parts":n}
// Link status (linkprobe.h) rides on optional additions that older units ignore, so "v" stays 1:
//  "w"   seconds someone keeps watching the client list (only while > 0; clamped to 60 on
//        receive): the receiver watches (probes) too. After {"nr":0, when that is present.
//  unit  "lr" its RSSI of its parent (-127..-1), "lt" its gateway RTT in ms (0..60000), "ll" the
//        loss over its last probes (0..100), "lg" their age in s (0..255); each only when known.
//  dev   [8] the owning unit's RTT to it in ms, [9] the loss (0..100), -1 = unknown; appended
//        only when one of them is known (old parsers read f[0..7] of >= 8).
// Unit details for the map (optional, older units send none and ignore them):
//  unit  "if" the enabled interfaces, space separated: letter h(alow) w(ifi) e(th) u(sb), role ap sta
//        apsta gate mesh lan wan, then + (up) or - (down): "hap+ wsta- elan+"; "bt" battery % (0..100,
//        only with a cell); "gp" GPS 1 no receiver, 2 no fix, 3 fix and "gs" its satellites (only when
//        GPS is on); "up" uptime in s when the record was made.
// Signed management (docs/MGMT.md §10, optional, "v" stays 1):
//  unit  "fm" the factory MAC (12 upper-case hex digits, the USB serial number) and "mg" 0 not capable, 1 capable,
//        2 paired; "lat"/"lon" the last GPS position (6 decimals) and "fix_s" its age in s when the record was made.
//        "ps":1 (1.11) = that position came from the unit's host, not from a receiver of its own.
#include "halow_if.h"   // must come first: lwIP struct layout (see netmgr.cpp)
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <lwip/tcpip.h>
#include <lwip/udp.h>
#include <lwip/ip.h>
#include <lwip/pbuf.h>
#include <lwip/etharp.h>
#include <lwip/ip4_addr.h>
#include "mmwlan.h"
#include "mmipal.h"
#include "cJSON.h"

#include "clients.h"
#include "config.h"
#include "netmgr.h"
#include "logbuf.h"
#include "usbnet.h"
#include "dhcpkeep.h"
#include "uplinks.h"
#include "uplink_wrap.h"
#include "meshgw.h"
#include "linkprobe.h"
#include "battery.h"
#include "gps.h"
#include "mgmt.h"

static const char *const kIfName[CIF_COUNT] = {"eth", "wifi", "halow", "usb"};
const char *clientIfName(uint8_t iface) { return iface < CIF_COUNT ? kIfName[iface] : "?"; }

static const int REG_MAX = 48;                         // local devices
static const uint32_t STALE_MS = 2UL * 3600 * 1000;    // forget inactive devices after 2 h
static const uint32_t REPORT_MS = 10000, REPORT_MIN_MS = 2000;
static const uint32_t VIEW_TTL_MS = 35000, STAGE_TTL_MS = 3000, REPLY_MIN_MS = 1000, REPLY_BUDGET = 4;
static const size_t DGRAM_MAX = 1400;                  // one frame: no IP reassembly
static const int MAX_PARTS = 16;
static const int MAX_DOWN = 8, DOWN_DEV = 96, UP_DEV = 256, VIEW_UNITS = 16, STAGES = 4;
static const int M_UNITS = 24, M_DEV = 320;            // merged view
static const int RX_SLOTS = 2 * MAX_PARTS;              // > one full message (head == tail is empty)
static const int DNS_MAX = 64;
static const int8_t ROLE_WAN = 100;                    // RX slot role (LAN index otherwise)

static bool s_share = false;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

size_t clientsSanitizeName(const char *in, size_t len, char *out, size_t n) {
  if (!n) return 0;
  size_t cap = n - 1 < CLIENT_HOST_MAX ? n - 1 : CLIENT_HOST_MAX, o = 0;
  for (size_t i = 0; in && i < len && in[i] && in[i] != '.'; i++) {
    char c = in[i];
    if (c == '_' || c == ' ') c = '-';
    else if (!isalnum((unsigned char)c) && c != '-') continue;
    if (c == '-' && o == 0) continue;
    if (o < cap) out[o++] = c;
  }
  while (o && out[o - 1] == '-') o--;
  out[o] = 0;
  return o;
}

// firmware version strings: [A-Za-z0-9.+-], at most 15 characters
static void sanitizeFw(const char *in, char *out, size_t n) {
  size_t o = 0;
  for (; in && *in && o + 1 < n; in++)
    if (isalnum((unsigned char)*in) || *in == '.' || *in == '-' || *in == '+') out[o++] = *in;
  out[o] = 0;
}

static bool validMac(const uint8_t *m) {
  static const uint8_t zero[6] = {0};
  return memcmp(m, zero, 6) && !(m[0] & 1);
}

static void ipStr(uint32_t ip, char *b) {   // network order, b >= 16 bytes
  const uint8_t *o = (const uint8_t *)&ip;
  if (!ip) { b[0] = 0; return; }
  snprintf(b, 16, "%u.%u.%u.%u", o[0], o[1], o[2], o[3]);
}

static void macStr(const uint8_t *m, char *b) {   // b >= 18 bytes
  if (!validMac(m)) { b[0] = 0; return; }
  snprintf(b, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void scpy(char *dst, size_t n, const char *src) {
  strncpy(dst, src ? src : "", n - 1);
  dst[n - 1] = 0;
}

// Append to the string in b (n bytes in all), cut at n - 1. The entries built with it fit with
// room to spare (worst case about 220 of 256 bytes).
static void catf(char *b, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void catf(char *b, size_t n, const char *fmt, ...) {
  size_t l = strlen(b);
  if (l + 1 >= n) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b + l, n - l, fmt, ap);
  va_end(ap);
}

static void *psAlloc(size_t n) {   // PSRAM first: internal RAM is kept for HaLow / lwIP
  void *p = heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : calloc(1, n);
}

static uint32_t leaseMsOf(uint8_t iface) {
  switch (iface) {
    case CIF_ETH: return cfg.eth.lan.leaseMin * 60000UL;
    case CIF_WIFI: return cfg.wifi.lan.leaseMin * 60000UL;
    case CIF_HALOW: return cfg.halow.lan.leaseMin * 60000UL;
    case CIF_USB: return cfg.usb.lan.leaseMin * 60000UL;
    default: return 0;
  }
}

// ---------------------------------------------------------------------------
// Local registry
// ---------------------------------------------------------------------------

enum : uint8_t { F_DHCP = 1, F_ARP = 2, F_ASSOC = 4 };

struct Dev {
  bool used;
  uint8_t iface, flags, state;   // state: 0 -, 1 associated, 2 authorized (HaLow)
  uint8_t mac[6];
  int8_t rssi, noise;            // 0 = unknown
  uint16_t aid;
  uint32_t ip;                   // network order, 0 = unknown
  uint32_t seenMs, leaseMs;      // last activity / last DHCP lease (0 = none)
  char host[CLIENT_HOST_MAX + 1];
};

// In PSRAM (3 KB, 1.10.1: internal RAM is an AP's scarcest), made by a static initialiser, before
// setup() and any task that notes a lease; internal RAM only if PSRAM is not up then
static Dev *const s_reg = (Dev *)psAlloc(sizeof(Dev) * REG_MAX);
static const size_t REG_BYTES = sizeof(Dev) * REG_MAX;
static Dev *s_regSnap;   // loop-task copy (PSRAM)
static portMUX_TYPE s_regMux = portMUX_INITIALIZER_UNLOCKED;

// Find (or create, evicting the oldest device that is not associated) an entry.
// Caller holds s_regMux.
static Dev *regFind(uint8_t iface, const uint8_t mac[6], bool create, uint32_t now) {
  int freeSlot = -1, victim = -1;
  for (int i = 0; i < REG_MAX; i++) {
    Dev &d = s_reg[i];
    if (!d.used) {
      if (freeSlot < 0) freeSlot = i;
      continue;
    }
    if (d.iface == iface && !memcmp(d.mac, mac, 6)) return &d;
    if (victim < 0) { victim = i; continue; }
    bool va = s_reg[victim].flags & F_ASSOC, da = d.flags & F_ASSOC;
    if ((va && !da) || (va == da && (int32_t)(d.seenMs - s_reg[victim].seenMs) < 0)) victim = i;
  }
  if (!create) return nullptr;
  Dev &d = s_reg[freeSlot >= 0 ? freeSlot : victim];
  memset(&d, 0, sizeof(d));
  d.used = true;
  d.iface = iface;
  memcpy(d.mac, mac, 6);
  d.seenMs = now;
  return &d;
}

// An address moved to another device: forget it on the old one. Caller holds s_regMux.
static void regSetIp(Dev *d, uint32_t ip) {
  if (ip)
    for (int i = 0; i < REG_MAX; i++)
      if (&s_reg[i] != d && s_reg[i].used && s_reg[i].iface == d->iface && s_reg[i].ip == ip) s_reg[i].ip = 0;
  d->ip = ip;
}

void clientsNoteLease(uint8_t iface, const uint8_t mac[6], uint32_t ip) {
  if (iface >= CIF_COUNT || !mac || !validMac(mac)) return;
  uint32_t now = millis();
  portENTER_CRITICAL(&s_regMux);
  Dev *d = regFind(iface, mac, true, now);
  regSetIp(d, ip);
  d->flags |= F_DHCP;
  d->seenMs = now;
  d->leaseMs = now ? now : 1;
  portEXIT_CRITICAL(&s_regMux);
}

static void noteHostname(uint8_t iface, const uint8_t mac[6], const char *host) {
  uint32_t now = millis();
  portENTER_CRITICAL(&s_regMux);
  Dev *d = regFind(iface, mac, true, now);
  scpy(d->host, sizeof(d->host), host);
  d->seenMs = now;
  portEXIT_CRITICAL(&s_regMux);
}

bool clientsHostname(uint8_t iface, const uint8_t mac[6], char *out, size_t n) {
  if (!n) return false;
  out[0] = 0;
  portENTER_CRITICAL(&s_regMux);
  Dev *d = regFind(iface, mac, false, 0);
  if (d) scpy(out, n, d->host);
  portEXIT_CRITICAL(&s_regMux);
  return out[0] != 0;
}

// The tcpip thread stamps entries with its own millis(), which can be later than
// the loop task's `now`: a stamp from the future is age 0, not ~49 days.
static uint32_t ageMs(uint32_t now, uint32_t t) {
  int32_t a = (int32_t)(now - t);
  return a > 0 ? (uint32_t)a : 0;
}

static bool devActive(const Dev &d, uint32_t now) {
  if (d.flags & (F_ASSOC | F_ARP)) return true;
  return d.leaseMs && ageMs(now, d.leaseMs) < leaseMsOf(d.iface);
}

static void regExpire(uint32_t now) {
  portENTER_CRITICAL(&s_regMux);
  for (int i = 0; i < REG_MAX; i++)
    if (s_reg[i].used && !devActive(s_reg[i], now) && ageMs(now, s_reg[i].seenMs) > STALE_MS) s_reg[i].used = false;
  portEXIT_CRITICAL(&s_regMux);
}

// Wi-Fi AP stations, HaLow AP stations and HaLow mesh peers (loop task: these
// driver calls are not made from the tcpip thread).
static void refreshAssoc(uint32_t now) {
  struct Assoc {
    uint8_t iface, state;
    uint8_t mac[6];
    int8_t rssi, noise;
    uint16_t aid;
  };
  static Assoc a[ESP_WIFI_MAX_CONN_NUM + HALOW_AP_MAX_STAS + MMWLAN_MESH_LINK_STATS_MAX + 1];
  int n = 0;
  bool did[CIF_COUNT] = {false};

  if (netLanUp(CIF_WIFI)) {
    static wifi_sta_list_t list;
    if (esp_wifi_ap_get_sta_list(&list) == ESP_OK) {
      did[CIF_WIFI] = true;
      for (int i = 0; i < list.num && i < ESP_WIFI_MAX_CONN_NUM; i++) {
        Assoc &x = a[n++];
        memset(&x, 0, sizeof(x));
        x.iface = CIF_WIFI;
        x.state = 1;
        memcpy(x.mac, list.sta[i].mac, 6);
        x.rssi = list.sta[i].rssi;
      }
    }
  }
#if !HLR_HALOW_MORSE   // the Morse backend is a station only: no HaLow LAN
  if (netLanUp(CIF_HALOW) && cfg.halow.mode == HALOW_AP) {
    static struct mmwlan_ap_sta_status sta[HALOW_AP_MAX_STAS];
    uint8_t cnt = HaLow.getStationList(sta, HALOW_AP_MAX_STAS);
    did[CIF_HALOW] = true;
    for (uint8_t i = 0; i < cnt && i < HALOW_AP_MAX_STAS; i++) {
      Assoc &x = a[n++];
      memset(&x, 0, sizeof(x));
      x.iface = CIF_HALOW;
      x.state = sta[i].state == MMWLAN_AP_STA_AUTHORIZED ? 2 : 1;
      memcpy(x.mac, sta[i].mac_addr, 6);
      x.aid = sta[i].aid;
      struct mmipal_sta_rssi r;
      if (mmipal_get_sta_rssi(sta[i].mac_addr, &r) == MMIPAL_SUCCESS) {
        x.rssi = r.rssi;
        x.noise = r.noise_dbm;
      }
    }
  } else if (netLanUp(CIF_HALOW) && cfg.halow.mode == HALOW_MESH_GW) {
    static struct mmwlan_mesh_link_stats ls[MMWLAN_MESH_LINK_STATS_MAX];
    size_t cnt = HaLow.meshGetLinkStats(ls, MMWLAN_MESH_LINK_STATS_MAX);
    did[CIF_HALOW] = true;
    for (size_t i = 0; i < cnt && i < MMWLAN_MESH_LINK_STATS_MAX; i++) {
      if (!validMac(ls[i].peer)) continue;   // unused stats slot
      Assoc &x = a[n++];
      memset(&x, 0, sizeof(x));
      x.iface = CIF_HALOW;
      x.state = 2;
      memcpy(x.mac, ls[i].peer, 6);
      x.rssi = (int8_t)constrain(ls[i].rssi_avg, -127, 0);
    }
  }
#endif

  // USB network: the host counts as associated while its link is up
  if (cfg.usb.mode == USB_LAN) {
    uint8_t hm[6];
    did[CIF_USB] = true;
    if (netLanUp(CIF_USB) && usbnetHostMac(hm)) {
      Assoc &x = a[n++];
      memset(&x, 0, sizeof(x));
      x.iface = CIF_USB;
      x.state = 1;
      memcpy(x.mac, hm, 6);
    }
  }

  portENTER_CRITICAL(&s_regMux);
  for (int i = 0; i < REG_MAX; i++) {
    Dev &d = s_reg[i];
    if (d.used && d.iface < CIF_COUNT && did[d.iface]) {
      d.flags &= ~F_ASSOC;
      d.state = 0;
      d.rssi = d.noise = 0;
      d.aid = 0;
    }
  }
  for (int i = 0; i < n; i++) {
    if (!validMac(a[i].mac)) continue;
    Dev *d = regFind(a[i].iface, a[i].mac, true, now);
    d->flags |= F_ASSOC;
    d->state = a[i].state;
    d->rssi = a[i].rssi;
    d->noise = a[i].noise;
    d->aid = a[i].aid;
    d->seenMs = now;
  }
  portEXIT_CRITICAL(&s_regMux);
}

// ---------------------------------------------------------------------------
// tcpip thread: DHCP hostname capture and ARP scan
//
// Every DHCP server here (our ETH dhcps_new() instance, esp_netif's Wi-Fi AP
// server and the HaLow library's server, which also uses ESP-IDF's dhcps) is an
// lwIP UDP PCB bound to port 67 with recv = dhcpserver.c's handle_dhcp. We wrap
// that callback: read the request, then pass the untouched pbuf on.
// ---------------------------------------------------------------------------

struct Hook {
  struct udp_pcb *pcb;
  udp_recv_fn orig;
};
static Hook s_hooks[6];

struct DhcpReq {
  int type;          // option 53 for dhcpkeep: DISCOVER, REQUEST, DECLINE or INFORM; 0 = not one of those
  uint8_t raw;       // option 53 as sent (0 = none or unusable MAC), for the mesh gateway's filter
  bool boot;         // a BOOTREQUEST (Ethernet, 6-byte address) with the DHCP cookie
  uint8_t mac[6];
  uint32_t reqIp;    // option 50, network order
  uint32_t ciaddr;   // network order
  uint32_t sid;      // option 54 (server identifier), network order
};

static void dhcpParse(struct pbuf *p, int lan, DhcpReq &r) {
  static uint8_t b[640];   // tcpip thread only
  r = DhcpReq{};
  if (!p || p->tot_len < 244) return;
  u16_t len = pbuf_copy_partial(p, b, sizeof(b), 0);
  // BOOTREQUEST, Ethernet, 6-byte hardware address, DHCP magic cookie
  if (len < 244 || b[0] != 1 || b[1] != 1 || b[2] != 6) return;
  if (b[236] != 99 || b[237] != 130 || b[238] != 83 || b[239] != 99) return;
  const uint8_t *mac = b + 28;
  r.boot = true;
  memcpy(r.mac, mac, 6);
  memcpy(&r.ciaddr, b + 12, 4);
  char host[CLIENT_HOST_MAX + 1] = "";
  const uint8_t *fqdn = nullptr;
  uint8_t fqdnLen = 0, fqdnFlags = 0;
  int type = 0;
  uint32_t reqIp = 0, sid = 0;
  size_t off = 240;
  while (off < len) {
    uint8_t code = b[off++];
    if (code == 0) continue;     // pad
    if (code == 255 || off >= len) break;
    uint8_t l = b[off++];
    if (off + l > len) break;
    const uint8_t *v = b + off;
    if (code == 53 && l == 1) type = v[0];
    else if (code == 50 && l == 4) memcpy(&reqIp, v, 4);
    else if (code == 54 && l == 4) memcpy(&sid, v, 4);
    else if (code == 12 && l) clientsSanitizeName((const char *)v, l, host, sizeof(host));
    else if (code == 81 && l > 3) { fqdnFlags = v[0]; fqdn = v + 3; fqdnLen = l - 3; }
    off += l;
  }
  r.raw = (uint8_t)type;
  r.reqIp = reqIp;
  r.sid = sid;
  if (!validMac(mac)) return;   // raw / sid still set: the mesh gateway's filter classifies it
  if (type != 1 && type != 3 && type != 4 && type != 8) return;   // DISCOVER, REQUEST, DECLINE, INFORM
  r.type = type;
  // hostnames: from DISCOVER, REQUEST and INFORM; never from `mesh inject` test MACs
  if (lan < 0 || type == 4 || dhcpKeepTestMac(mac)) return;
  if (!host[0] && fqdn) {
    if (fqdnFlags & 0x04) {   // E bit: DNS wire format, take the first label
      uint8_t ll = fqdn[0];
      if (ll && ll < 64 && 1u + ll <= fqdnLen) clientsSanitizeName((const char *)fqdn + 1, ll, host, sizeof(host));
    } else {
      clientsSanitizeName((const char *)fqdn, fqdnLen, host, sizeof(host));
    }
  }
  if (host[0]) noteHostname((uint8_t)lan, mac, host);
}

// lan is passed in: ip_current_input_netif() is NULL outside packet input (`mesh inject`).
// A numbered mesh gateway's filter sees HaLow requests first (meshgw.h; a no-op otherwise).
static void dhcpHandle(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port, int lan,
                       udp_recv_fn orig) {
  DhcpReq r;
  dhcpParse(p, lan, r);
  MgDhcpMsg m{r.raw, r.boot, {}, r.reqIp, r.ciaddr, r.sid};
  memcpy(m.mac, r.mac, 6);
  if (orig && lan == CIF_HALOW && meshgwDhcpBeforeT(arg, pcb, m) == MG_DROP) {
    pbuf_free(p);
    return;
  }
  if (r.type && orig) dhcpKeepBefore(arg, pcb, r.mac, r.type, r.reqIp, r.ciaddr);
  if (orig) orig(arg, pcb, p, addr, port);   // the server owns and frees p
  else pbuf_free(p);                         // not reachable: hooked PCBs always have an entry
  if (r.type && orig) dhcpKeepAfter(arg, pcb, r.mac, r.type);
  if (orig && lan == CIF_HALOW) meshgwDhcpAfterT(arg, pcb, m);
}

static void dhcpHook(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
  udp_recv_fn orig = nullptr;
  for (const Hook &h : s_hooks)
    if (h.pcb == pcb) { orig = h.orig; break; }
  dhcpHandle(arg, pcb, p, addr, port, netLanOfNetif(ip_current_input_netif()), orig);
}

static bool pcbAlive(const struct udp_pcb *x) {
  for (struct udp_pcb *pcb = udp_pcbs; pcb; pcb = pcb->next)
    if (pcb == x) return true;
  return false;
}

// DHCP servers come and go (stop/start frees the PCB, and a new one can reuse
// the same address): drop entries whose PCB is gone or no longer carries our
// hook, then hook every port-67 PCB that is not hooked yet. The hook looks its
// original up by PCB, so a saved callback is never used for another PCB.
static void hookScan() {
  for (Hook &h : s_hooks)
    if (h.pcb && (!pcbAlive(h.pcb) || h.pcb->recv != dhcpHook)) h.pcb = nullptr;
  for (struct udp_pcb *pcb = udp_pcbs; pcb; pcb = pcb->next) {
    if (pcb->local_port != 67 || !pcb->recv || pcb->recv == dhcpHook) continue;
    Hook *slot = nullptr;
    for (Hook &h : s_hooks)
      if (!h.pcb) { slot = &h; break; }
    if (!slot) return;
    slot->pcb = pcb;
    slot->orig = pcb->recv;
    udp_recv(pcb, dhcpHook, pcb->recv_arg);
    dhcpKeepServerHooked(pcb->recv_arg, pcb);   // reserve the addresses devices had before a restart
  }
}

// The hooked server of LAN lan (its layout recognised), with its original receive function.
static bool dhcpServerOf(int lan, void **arg, struct udp_pcb **pcb, udp_recv_fn *orig) {
  for (const Hook &h : s_hooks) {
    if (!h.pcb || !pcbAlive(h.pcb) || h.pcb->recv != dhcpHook) continue;
    if (dhcpKeepServerLan(h.pcb->recv_arg, h.pcb) != lan) continue;
    *arg = h.pcb->recv_arg;
    *pcb = h.pcb;
    if (orig) *orig = h.orig;
    return true;
  }
  return false;
}

bool clientsDhcpServerT(int lan, void **arg, struct udp_pcb **pcb) { return dhcpServerOf(lan, arg, pcb, nullptr); }

// A hooked, alive DHCP server serving netif n (bound to its address or to n itself) whose layout
// dhcpkeep does not recognise: it runs, but its leases cannot be read or purged.
bool clientsDhcpServerUnrecognisedT(struct netif *n) {
  if (!n) return false;
  uint32_t ip = ip4_addr_get_u32(netif_ip4_addr(n));
  for (const Hook &h : s_hooks) {
    if (!h.pcb || !pcbAlive(h.pcb) || h.pcb->recv != dhcpHook) continue;
    bool ours = (ip && ip4_addr_get_u32(ip_2_ip4(&h.pcb->local_ip)) == ip) ||
                (h.pcb->netif_idx != NETIF_NO_INDEX && h.pcb->netif_idx == netif_get_index(n));
    if (ours && dhcpKeepServerLan(h.pcb->recv_arg, h.pcb) < 0) return true;
  }
  return false;
}

bool clientsDhcpInjectT(int lan, struct pbuf *p) {
  void *arg;
  struct udp_pcb *pcb;
  udp_recv_fn orig;
  if (!dhcpServerOf(lan, &arg, &pcb, &orig)) {
    pbuf_free(p);
    return false;
  }
  dhcpHandle(arg, pcb, p, IP4_ADDR_ANY, 68, lan, orig);   // the server does not read ip_data
  return true;
}

static void hookCb(void *) { hookScan(); }

void clientsDhcpServerStarted() { tcpip_callback(hookCb, nullptr); }
// Never the blocking post from the tcpip thread: once RX has filled its mbox, the thread
// would wait on itself forever.
void clientsDhcpServerStartedT() { hookScan(); }

// ARP: shows LAN devices with static addresses (and anything without a lease).
static void arpScan(uint32_t now) {
  struct Hit {
    uint8_t lan;
    uint8_t mac[6];
    uint32_t ip;
  } hits[ARP_TABLE_SIZE];
  int n = 0;
  for (size_t i = 0; i < ARP_TABLE_SIZE; i++) {
    ip4_addr_t *ip;
    struct netif *nif;
    struct eth_addr *eth;
    if (!etharp_get_entry(i, &ip, &nif, &eth)) continue;
    int lan = netLanOfNetif(nif);   // skips the WAN and unknown netifs
    if (lan < 0 || !validMac(eth->addr)) continue;
    hits[n].lan = (uint8_t)lan;
    memcpy(hits[n].mac, eth->addr, 6);
    hits[n].ip = ip4_addr_get_u32(ip);
    n++;
  }
  portENTER_CRITICAL(&s_regMux);
  for (int i = 0; i < REG_MAX; i++) s_reg[i].flags &= ~F_ARP;
  for (int i = 0; i < n; i++) {
    Dev *d = regFind(hits[i].lan, hits[i].mac, true, now);
    regSetIp(d, hits[i].ip);
    d->flags |= F_ARP;
    d->seenMs = now;
  }
  portEXIT_CRITICAL(&s_regMux);
}

static void scanCb(void *) {
  hookScan();
  arpScan(millis());
}

// ---------------------------------------------------------------------------
// Protocol transport (tcpip thread side)
// ---------------------------------------------------------------------------

struct RxSlot {
  uint32_t src;   // sender IP, network order
  int8_t role;    // LAN index, or ROLE_WAN
  uint16_t len;
  uint8_t data[DGRAM_MAX];
};
static RxSlot *s_rx;   // RX_SLOTS (PSRAM)
static uint8_t s_rxHead = 0, s_rxTail = 0;   // single producer (tcpip), single consumer (loop)
static portMUX_TYPE s_rxMux = portMUX_INITIALIZER_UNLOCKED;
static struct udp_pcb *s_pcb = nullptr;

static void protoRecv(void *, struct udp_pcb *, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
  struct netif *in = ip_current_input_netif();
  uint32_t src = addr && IP_IS_V4(addr) ? ip4_addr_get_u32(ip_2_ip4(addr)) : 0;
  int lan = netLanOfNetif(in);
  int role = lan >= 0 ? lan : netIsWanNetif(in) ? ROLE_WAN : -1;
  if (port == CLIENTS_PORT && src && role >= 0 && p->tot_len >= 16 && p->tot_len <= DGRAM_MAX) {
    portENTER_CRITICAL(&s_rxMux);
    uint8_t h = s_rxHead, next = (h + 1) % RX_SLOTS;
    bool full = next == s_rxTail;
    portEXIT_CRITICAL(&s_rxMux);
    if (!full) {   // the consumer never touches slot h until head moves past it
      RxSlot &s = s_rx[h];
      s.src = src;
      s.role = (int8_t)role;
      s.len = pbuf_copy_partial(p, s.data, DGRAM_MAX, 0);
      portENTER_CRITICAL(&s_rxMux);
      s_rxHead = next;
      portEXIT_CRITICAL(&s_rxMux);
    }
  }
  pbuf_free(p);
}

static void openCb(void *) {
  s_pcb = udp_new_ip_type(IPADDR_TYPE_V4);
  if (!s_pcb || udp_bind(s_pcb, IP4_ADDR_ANY, CLIENTS_PORT) != ERR_OK) {
    if (s_pcb) udp_remove(s_pcb);
    s_pcb = nullptr;
    logf("clients: cannot open udp/%u, client-list sharing off", CLIENTS_PORT);
    return;
  }
  udp_recv(s_pcb, protoRecv, nullptr);
  logf("clients: sharing the client list on udp/%u", CLIENTS_PORT);
}

struct TxBatch {
  uint32_t dst;
  uint8_t n;
  bool viaUplink;   // dst is our WAN gateway (a REPORT)
  // REPORT fan-out (a mesh point following several gateways, meshgw.h): one build, sent to nd
  // destinations; every part starts {"nr":0, and its byte 6 is set to each destination's nr
  uint8_t nd;
  uint32_t dsts[4];
  uint8_t nrs[4];
  bool fan;
  uint16_t len[MAX_PARTS];
  char data[MAX_PARTS][DGRAM_MAX];
};

static void txCb(void *arg) {
  TxBatch *b = (TxBatch *)arg;
  if (s_pcb && b->fan) {
    // Every gateway on the mesh, the selected one included, is inside the HaLow netif's subnet:
    // pinned to that netif (not F2's gw == dst guard, which only the selection passes), else
    // routed as usual.
    struct netif *o = g_ulNif[wanIdx(WAN_HALOW)];
    uint32_t a = o && netif_is_up(o) ? ip4_addr_get_u32(netif_ip4_addr(o)) : 0;
    uint32_t m = a ? ip4_addr_get_u32(netif_ip4_netmask(o)) : 0;
    for (int k = 0; k < b->nd; k++) {
      ip_addr_t dst;
      ip_addr_set_ip4_u32(&dst, b->dsts[k]);
      IP_SET_TYPE(&dst, IPADDR_TYPE_V4);
      bool pin = a && ((b->dsts[k] ^ a) & m) == 0;
      for (int i = 0; i < b->n; i++) {
        b->data[i][6] = (char)('0' + b->nrs[k]);   // each send copies the data: patching between sends is safe
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, b->len[i], PBUF_RAM);
        if (!p) break;
        memcpy(p->payload, b->data[i], b->len[i]);
        if (pin) udp_sendto_if(s_pcb, p, &dst, CLIENTS_PORT, o);
        else udp_sendto(s_pcb, p, &dst, CLIENTS_PORT);
        pbuf_free(p);
      }
    }
  } else if (s_pcb) {
    ip_addr_t dst;
    ip_addr_set_ip4_u32(&dst, b->dst);
    IP_SET_TYPE(&dst, IPADDR_TYPE_V4);
    // With several uplinks a REPORT leaves through the active uplink (as the last routing pass
    // published it), so the parent lists this unit at that uplink's address: routing could pick a
    // standby whose subnet also holds the gateway. Only while the batch is for that uplink (dst is
    // its gateway): when a switch's routing pass could not be posted yet, dst routes as usual.
    struct netif *o = b->viaUplink && uplinksMulti() ? g_ulActive : nullptr;
    if (o && (!netif_is_up(o) || !ip4_addr_get_u32(netif_ip4_addr(o)) || ip4_addr_get_u32(netif_ip4_gw(o)) != b->dst))
      o = nullptr;
    for (int i = 0; i < b->n; i++) {
      struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, b->len[i], PBUF_RAM);
      if (!p) break;
      memcpy(p->payload, b->data[i], b->len[i]);
      if (o) udp_sendto_if(s_pcb, p, &dst, CLIENTS_PORT, o);
      else udp_sendto(s_pcb, p, &dst, CLIENTS_PORT);
      pbuf_free(p);
    }
  }
  free(b);
}

// ---------------------------------------------------------------------------
// Remote views (loop task)
// ---------------------------------------------------------------------------

enum : uint8_t { LK_RSSI = 1, LK_RTT = 2, LK_LOSS = 4 };   // link values known (URec / DRec lHas)

struct URec {
  char name[CLIENT_HOST_MAX + 1];
  char parent[CLIENT_HOST_MAX + 1];
  char fw[16];
  uint8_t mac[6];
  uint32_t ip, gw;   // WAN address / WAN gateway (network order)
  uint32_t ageS;     // age of the unit's own report when this record was made
  // the unit's link to its parent, as the unit measures it (linkprobe.h)
  int8_t lRssi;      // dBm
  uint8_t lHas, lLoss;
  uint16_t lRtt;     // ms
  uint16_t lAgeS;    // age of those values when this record was made
  // details for the map (see the protocol notes): has = the unit sent them (older firmware does not)
  bool has;
  uint8_t ifRole[4];  // per ClientIf: IR_* | IR_UP
  int8_t bat;         // %, -1 = none
  uint8_t gps, gpsSats;
  uint32_t upS;       // uptime when this record was made
  // signed management (optional): factory MAC ("" unknown), capability, last GPS position
  char fm[13];
  uint8_t mg;         // 0 not capable, 1 capable, 2 paired
  bool hasPos, posHost;   // posHost: given to the unit by its host
  int32_t latE7, lonE7;
  uint32_t fixS;      // age of the position when this record was made
};

enum : uint8_t { IR_OFF = 0, IR_AP, IR_STA, IR_APSTA, IR_GATE, IR_MESH, IR_LAN, IR_WAN, IR_COUNT, IR_UP = 0x80 };
static const char *const kRoleName[IR_COUNT] = {"", "ap", "sta", "apsta", "gate", "mesh", "lan", "wan"};
static const char kIfLetter[4] = {'e', 'w', 'h', 'u'};   // by ClientIf

// this unit's interfaces, by ClientIf (CIF_ETH 0, CIF_WIFI 1, CIF_HALOW 2, CIF_USB 3; the same order as netmgr's LANs)
static void ownRoles(uint8_t r[4]) {
  auto lanUp = [](int i) { return netLanUp(i); };
  auto upl = [](WanIf w) { return netUplinkLinked(w); };
  r[CIF_ETH] = cfg.eth.mode == ETH_LAN ? IR_LAN | (lanUp(CIF_ETH) ? IR_UP : 0)
             : cfg.eth.mode == ETH_WAN ? IR_WAN | (upl(WAN_ETH) ? IR_UP : 0) : IR_OFF;
  r[CIF_USB] = cfg.usb.mode == USB_LAN ? IR_LAN | (lanUp(CIF_USB) ? IR_UP : 0)
             : cfg.usb.mode == USB_WAN ? IR_WAN | (upl(WAN_USB) ? IR_UP : 0) : IR_OFF;
  switch (cfg.wifi.mode) {
    case WIFI_AP_M: r[CIF_WIFI] = IR_AP | (lanUp(CIF_WIFI) ? IR_UP : 0); break;
    case WIFI_STA_M: r[CIF_WIFI] = IR_STA | (upl(WAN_WIFI) ? IR_UP : 0); break;
    case WIFI_APSTA_M: r[CIF_WIFI] = IR_APSTA | (lanUp(CIF_WIFI) || upl(WAN_WIFI) ? IR_UP : 0); break;
    default: r[CIF_WIFI] = IR_OFF;
  }
  switch (cfg.halow.mode) {
    case HALOW_AP: r[CIF_HALOW] = IR_AP | (lanUp(CIF_HALOW) ? IR_UP : 0); break;
    case HALOW_MESH_GW: r[CIF_HALOW] = IR_GATE | (lanUp(CIF_HALOW) ? IR_UP : 0); break;
    case HALOW_STA: r[CIF_HALOW] = IR_STA | (upl(WAN_HALOW) ? IR_UP : 0); break;
    case HALOW_MESH_POINT: r[CIF_HALOW] = IR_MESH | (upl(WAN_HALOW) ? IR_UP : 0); break;
    default: r[CIF_HALOW] = IR_OFF;
  }
}

// "hap+ wsta-" <-> ifRole; unknown tokens are skipped
static void rolesStr(const uint8_t r[4], char *b, size_t n) {
  size_t l = 0;
  b[0] = 0;
  static const uint8_t order[4] = {CIF_HALOW, CIF_WIFI, CIF_ETH, CIF_USB};
  for (uint8_t i : order) {
    uint8_t k = r[i] & ~IR_UP;
    if (!k || k >= IR_COUNT) continue;
    int w = snprintf(b + l, n - l, "%s%c%s%c", l ? " " : "", kIfLetter[i], kRoleName[k], r[i] & IR_UP ? '+' : '-');
    if (w < 0 || (size_t)w >= n - l) { b[l] = 0; return; }
    l += w;
  }
}
static void rolesParse(const char *s, uint8_t r[4]) {
  memset(r, 0, 4);
  while (s && *s) {
    while (*s == ' ') s++;
    const char *e = s;
    while (*e && *e != ' ') e++;
    size_t len = e - s;
    if (len >= 3 && (e[-1] == '+' || e[-1] == '-')) {
      int i = -1;
      for (int j = 0; j < 4; j++) if (kIfLetter[j] == s[0]) i = j;
      for (int k = 1; i >= 0 && k < IR_COUNT; k++)
        if (strlen(kRoleName[k]) == len - 2 && !strncmp(s + 1, kRoleName[k], len - 2)) {
          r[i] = k | (e[-1] == '+' ? IR_UP : 0);
          break;
        }
    }
    s = e;
  }
}

enum : uint8_t { WF_DHCP = 1, WF_ACTIVE = 2, WF_ASSOC = 4 };   // wire device flags

struct DRec {
  uint8_t mac[6];
  uint8_t iface, flags, unit;   // unit: index into the owner's unit table
  int8_t rssi;                  // 0 = unknown
  uint8_t lHas, loss;           // the owning unit's probe of it: LK_RTT / LK_LOSS; loss 0..100
  uint32_t ip, ageS;
  char host[CLIENT_HOST_MAX + 1];
  uint16_t rtt;                 // ms (in the padding after host: the views do not grow)
};

struct View {
  uint32_t src;       // sender IP, 0 = unused
  uint32_t rxMs;      // when the last complete message arrived
  uint32_t replyMs;   // downstream: last NETWORK sent back
  uint8_t nr;         // downstream: 1 = the sender reports to us but uses another gateway (no NETWORK back)
  char from[CLIENT_HOST_MAX + 1];
  uint8_t nUnits;
  URec units[VIEW_UNITS];
  uint16_t nDev, cap;
  DRec *dev;
};

struct Stage {   // a message being reassembled
  View v;
  uint8_t type;  // 0 free, 1 rep, 2 net
  uint8_t nr;    // the message's "nr" (0 when absent)
  uint16_t id;
  uint8_t parts;
  uint32_t mask, t0;
};

static View *s_down = nullptr;   // MAX_DOWN downstream subtrees, keyed by sender IP
static View *s_up = nullptr;     // view received from our WAN gateway
static Stage *s_stage = nullptr;
static uint16_t s_msgId = 0;
static uint32_t s_repLastMs = 0;              // last REPORT sent (reportTick), 0 = send now
static bool s_repKick = false;                // a watch began: REPORT soon, so the parent watches too
static volatile bool s_upChanged = false;     // clientsUplinkChanged() -> clientsLoop
// REPORT counters (loop): received with nr 0 / nr 1, NETWORK replies sent; REPORTs sent to an
// nr-0 / nr-1 destination
static uint32_t s_repRx = 0, s_repRxNr = 0, s_netTx = 0, s_repTx = 0, s_repTxNr = 0;

static bool fresh(const View &v, uint32_t now) { return v.src && now - v.rxMs < VIEW_TTL_MS; }

static int viewFind(const View &v, const char *name) {
  for (int i = 0; i < v.nUnits; i++)
    if (!strcasecmp(v.units[i].name, name)) return i;
  return -1;
}

static int viewUnit(View &v, const char *name) {   // find or create
  int k = viewFind(v, name);
  if (k >= 0 || v.nUnits >= VIEW_UNITS) return k;
  URec &u = v.units[v.nUnits];
  memset(&u, 0, sizeof(u));
  scpy(u.name, sizeof(u.name), name);
  return v.nUnits++;
}

static void viewCopy(View &dst, const View &src, uint16_t cap) {
  dst.src = src.src;
  scpy(dst.from, sizeof(dst.from), src.from);
  dst.nUnits = src.nUnits;
  memcpy(dst.units, src.units, sizeof(URec) * src.nUnits);
  dst.nDev = src.nDev < cap ? src.nDev : cap;
  memcpy(dst.dev, src.dev, sizeof(DRec) * dst.nDev);
}

static bool allocViews() {
  s_down = (View *)psAlloc(sizeof(View) * MAX_DOWN);
  s_up = (View *)psAlloc(sizeof(View));
  s_stage = (Stage *)psAlloc(sizeof(Stage) * STAGES);
  s_rx = (RxSlot *)psAlloc(sizeof(RxSlot) * RX_SLOTS);
  if (!s_down || !s_up || !s_stage || !s_rx) return false;
  for (int i = 0; i < MAX_DOWN; i++) {
    s_down[i].cap = DOWN_DEV;
    if (!(s_down[i].dev = (DRec *)psAlloc(sizeof(DRec) * DOWN_DEV))) return false;
  }
  s_up->cap = UP_DEV;
  if (!(s_up->dev = (DRec *)psAlloc(sizeof(DRec) * UP_DEV))) return false;
  for (int i = 0; i < STAGES; i++) {
    s_stage[i].v.cap = UP_DEV;
    if (!(s_stage[i].v.dev = (DRec *)psAlloc(sizeof(DRec) * UP_DEV))) return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Merged view (loop task)
// ---------------------------------------------------------------------------

struct MUnit {
  URec u;
  bool self, sub;   // this unit / part of our subtree (we or a downstream unit reported it)
};
struct MDev {
  DRec d;           // d.unit indexes s_mu
  bool local, router;
  int8_t noise;
  uint8_t state;
  uint16_t aid;
  uint32_t leaseS;  // local: seconds since the last DHCP lease, UINT32_MAX = none
};
static MUnit *s_mu = nullptr;
static MDev *s_md = nullptr;
static int s_mun = 0, s_mdn = 0;

static int mUnitFind(const char *name) {
  for (int i = 0; i < s_mun; i++)
    if (!strcasecmp(s_mu[i].u.name, name)) return i;
  return -1;
}

static int mDevFind(uint8_t unit, uint8_t iface, const uint8_t *mac) {
  for (int i = 0; i < s_mdn; i++)
    if (s_md[i].d.unit == unit && s_md[i].d.iface == iface && !memcmp(s_md[i].d.mac, mac, 6)) return i;
  return -1;
}

static uint16_t sat16(uint32_t v) { return v > 0xFFFF ? 0xFFFF : (uint16_t)v; }

// Merge one remote view. sub: it is a downstream subtree. Units already in our
// subtree are skipped when merging the upstream view: our own data is fresher.
static void mergeView(const View &v, bool sub, uint32_t now) {
  uint32_t dAge = (now - v.rxMs) / 1000;
  int map[VIEW_UNITS];
  for (int j = 0; j < v.nUnits; j++) {
    map[j] = -1;
    const URec &u = v.units[j];
    if (!u.name[0] || !strcasecmp(u.name, cfg.sys.hostname)) continue;   // our own name: never from remote
    int k = mUnitFind(u.name);
    if (k >= 0 && (s_mu[k].self || (!sub && s_mu[k].sub))) continue;
    if (k < 0) {
      if (s_mun >= M_UNITS) continue;
      k = s_mun++;
      s_mu[k].self = false;
      s_mu[k].sub = sub;
      s_mu[k].u = u;
      s_mu[k].u.ageS = u.ageS + dAge;
      s_mu[k].u.lAgeS = sat16(u.lAgeS + dAge);
    } else if (u.ageS + dAge < s_mu[k].u.ageS) {   // two downstream views know it: newest wins
      s_mu[k].u = u;
      s_mu[k].u.ageS = u.ageS + dAge;
      s_mu[k].u.lAgeS = sat16(u.lAgeS + dAge);
    }
    map[j] = k;
  }
  for (int i = 0; i < v.nDev; i++) {
    const DRec &d = v.dev[i];
    int k = d.unit < v.nUnits ? map[d.unit] : -1;
    if (k < 0) continue;
    int e = mDevFind((uint8_t)k, d.iface, d.mac);
    if (e >= 0) {
      if (s_md[e].local || d.ageS + dAge >= s_md[e].d.ageS) continue;
    } else {
      if (s_mdn >= M_DEV) continue;
      e = s_mdn++;
    }
    MDev &m = s_md[e];
    memset(&m, 0, sizeof(m));
    m.d = d;
    m.d.unit = (uint8_t)k;
    m.d.ageS = d.ageS + dAge;
    m.leaseS = UINT32_MAX;
  }
}

static void buildMerged(bool withUp, uint32_t now) {
  s_mun = s_mdn = 0;
  bool upFresh = s_share && s_up && fresh(*s_up, now);

  MUnit &me = s_mu[s_mun++];
  memset(&me, 0, sizeof(me));
  me.self = me.sub = true;
  scpy(me.u.name, sizeof(me.u.name), cfg.sys.hostname);
  // before the selected gateway's first NETWORK, a mesh point names that gateway itself, so every
  // gateway it reports to (nr 1 too) shows the same parent ("" when not following gateways)
  scpy(me.u.parent, sizeof(me.u.parent), upFresh ? s_up->from : meshgwSelectedName());
  sanitizeFw(FW_VERSION, me.u.fw, sizeof(me.u.fw));
  me.u.gw = netWanGateway();
  me.u.ip = me.u.gw ? (uint32_t)netWanIp() : 0;
  if (!netWanMac(me.u.mac)) memset(me.u.mac, 0, 6);
  // our link to the parent while someone watches (linkprobe.h); none of it is in the signature
  LpResult lr;
  if ((me.u.lRssi = linkProbeUplinkRssi())) me.u.lHas |= LK_RSSI;
  if (me.u.gw && linkProbeUplink(lr)) {
    if (lr.hasRtt) { me.u.lRtt = lr.rttMs; me.u.lHas |= LK_RTT; }
    if (lr.hasLoss) { me.u.lLoss = lr.lossPct; me.u.lHas |= LK_LOSS; }
    me.u.lAgeS = sat16(lr.ageS);
  }
  me.u.has = true;
  ownRoles(me.u.ifRole);
  int bp = batteryPercent();
  me.u.bat = (int8_t)bp;
  int sats = 0;
  me.u.gps = (uint8_t)gpsSummary(&sats);
  me.u.gpsSats = (uint8_t)(sats > 99 ? 99 : sats);
  me.u.upS = (uint32_t)(esp_timer_get_time() / 1000000ULL);   // millis() wraps after 49.7 days
  scpy(me.u.fm, sizeof(me.u.fm), mgmtFm());
  me.u.mg = mgmtPaired() ? 2 : 1;
  double la, lo;
  uint32_t fixAge;
  if ((me.u.hasPos = gpsPosition(&la, &lo, &fixAge, &me.u.posHost))) {
    me.u.latE7 = (int32_t)lround(la * 1e7);
    me.u.lonE7 = (int32_t)lround(lo * 1e7);
    me.u.fixS = fixAge;
  }

  // our own devices
  portENTER_CRITICAL(&s_regMux);
  memcpy(s_regSnap, s_reg, REG_BYTES);
  portEXIT_CRITICAL(&s_regMux);
  for (int i = 0; i < REG_MAX && s_mdn < M_DEV; i++) {
    const Dev &r = s_regSnap[i];
    if (!r.used) continue;
    MDev &m = s_md[s_mdn++];
    memset(&m, 0, sizeof(m));
    memcpy(m.d.mac, r.mac, 6);
    m.d.iface = r.iface;
    m.d.unit = 0;
    m.d.rssi = r.rssi;
    m.d.ip = r.ip;
    m.d.ageS = ageMs(now, r.seenMs) / 1000;
    m.d.flags = (r.flags & F_DHCP ? WF_DHCP : 0) | (devActive(r, now) ? WF_ACTIVE : 0) | (r.flags & F_ASSOC ? WF_ASSOC : 0);
    scpy(m.d.host, sizeof(m.d.host), r.host);
    m.local = true;
    m.noise = r.noise;
    m.state = r.state;
    m.aid = r.aid;
    m.leaseS = r.leaseMs ? ageMs(now, r.leaseMs) / 1000 : UINT32_MAX;
    if (r.ip && linkProbeDevice(r.iface, r.mac, r.ip, lr)) {
      if (lr.hasRtt) { m.d.rtt = lr.rttMs; m.d.lHas |= LK_RTT; }
      if (lr.hasLoss) { m.d.loss = lr.lossPct; m.d.lHas |= LK_LOSS; }
    }
  }

  if (s_share && s_down) {
    for (int i = 0; i < MAX_DOWN; i++)
      if (fresh(s_down[i], now)) mergeView(s_down[i], true, now);
    if (withUp && upFresh) mergeView(*s_up, false, now);
  }

  // A unit's WAN MAC shows up as a station / client of its parent: that device is the router.
  for (int i = 0; i < s_mdn; i++) {
    MDev &m = s_md[i];
    for (int k = 0; k < s_mun; k++) {
      if (k == m.d.unit || !validMac(s_mu[k].u.mac) || memcmp(s_mu[k].u.mac, m.d.mac, 6)) continue;
      m.router = true;
      scpy(m.d.host, sizeof(m.d.host), s_mu[k].u.name);
      break;
    }
  }
}

// Cheap fingerprint of what a REPORT would carry, minus RSSI, ages and the link values (they
// change with every probe: in here they would turn the 10 s REPORT into a 2 s one).
static uint32_t mergedSignature() {
  uint32_t h = 2166136261u;
  auto mix = [&h](const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
  };
  for (int i = 0; i < s_mun; i++) {
    const URec &u = s_mu[i].u;
    mix(u.name, strlen(u.name) + 1);
    mix(u.parent, strlen(u.parent) + 1);
    mix(&u.ip, 4);
    mix(u.ifRole, 4);   // an interface going up or down reports soon
  }
  for (int i = 0; i < s_mdn; i++) {
    const DRec &d = s_md[i].d;
    uint8_t f = d.flags & (WF_DHCP | WF_ACTIVE);
    mix(d.mac, 6);
    mix(&d.iface, 1);
    mix(&d.unit, 1);
    mix(&f, 1);
    mix(&d.ip, 4);
    mix(d.host, strlen(d.host) + 1);
  }
  return h;
}

// ---------------------------------------------------------------------------
// Protocol messages (loop task)
// ---------------------------------------------------------------------------

// Packs entries into self-contained JSON datagrams of at most DGRAM_MAX bytes.
// "parts" goes last because the count is only known at the end.
struct PartWriter {
  TxBatch *b;
  const char *type;
  uint16_t id;
  bool fan = false;   // header starts {"nr":0, (the digit, byte 6, is set per destination)
  uint32_t watch = 0; // "w": seconds of watch left, 0 = none (after "nr", which must stay first)
  int cur = -1, cnt = 0;
  bool inD[MAX_PARTS];
  bool overflow = false;
  static const size_t RESERVE = 24;   // `],"d":[` + `],"parts":16}`

  void put(const char *s, size_t n) {
    memcpy(b->data[cur] + b->len[cur], s, n);
    b->len[cur] += n;
  }
  bool open(bool dPhase) {
    if (b->n >= MAX_PARTS) { overflow = true; return false; }
    cur = b->n++;
    char wk[16] = "";
    if (watch) snprintf(wk, sizeof(wk), "\"w\":%u,", (unsigned)watch);
    int l = snprintf(b->data[cur], DGRAM_MAX, "{%s%s\"v\":1,\"t\":\"%s\",\"s\":\"%s\",\"id\":%u,\"part\":%d,\"u\":[%s",
                     fan ? "\"nr\":0," : "", wk, type, cfg.sys.hostname, (unsigned)id, cur, dPhase ? "],\"d\":[" : "");
    b->len[cur] = l > 0 ? l : 0;
    inD[cur] = dPhase;
    cnt = 0;
    return true;
  }
  bool add(const char *e, bool dev) {
    size_t n = strlen(e);
    if (cur < 0 && !open(dev)) return false;
    if (dev && !inD[cur]) { put("],\"d\":[", 7); inD[cur] = true; cnt = 0; }
    if (b->len[cur] + n + 1 + RESERVE > DGRAM_MAX) {
      if (!open(dev)) return false;
    }
    if (cnt++) put(",", 1);
    put(e, n);
    return true;
  }
  void finish() {
    if (cur < 0) open(false);
    char t[24];
    int tl = snprintf(t, sizeof(t), "],\"parts\":%u}", (unsigned)b->n);
    for (int i = 0; i < b->n; i++) {
      cur = i;
      if (!inD[i]) put("],\"d\":[", 7);
      put(t, tl);
    }
  }
};

// Send the merged view (as built) to dst[0..n-1]. skip: a downstream view whose units
// (and their devices) are left out because the receiver reported them itself.
// viaUplink: dst is our WAN gateway, reached over the active uplink (see txCb).
// nr: null for one plain destination; otherwise the REPORT fan-out, each destination with its
// nr (0: the gateway we use, 1: another one). false: nothing was posted.
static bool sendMergedTo(const uint32_t *dst, const uint8_t *nr, int n, const char *type, const View *skip,
                         bool viaUplink) {
  if (n < 1) return false;
  if (n > 4) n = 4;
  TxBatch *b = (TxBatch *)heap_caps_malloc(sizeof(TxBatch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!b) b = (TxBatch *)malloc(sizeof(TxBatch));
  if (!b) return false;
  b->dst = dst[0];
  b->n = 0;
  b->viaUplink = viaUplink;
  b->fan = nr != nullptr;
  b->nd = b->fan ? (uint8_t)n : 0;
  for (int k = 0; k < b->nd; k++) {
    b->dsts[k] = dst[k];
    b->nrs[k] = nr[k] ? 1 : 0;
  }
  PartWriter w;
  w.b = b;
  w.fan = b->fan;
  w.type = type;
  w.id = ++s_msgId;
  w.watch = linkProbeWatchLeftS();
  bool skipU[M_UNITS];
  char e[448], ip[16], gw[16], mac[18];
  for (int k = 0; k < s_mun; k++) {
    const URec &u = s_mu[k].u;
    skipU[k] = skip && viewFind(*skip, u.name) >= 0;
    if (skipU[k]) continue;
    ipStr(u.ip, ip);
    ipStr(u.gw, gw);
    macStr(u.mac, mac);
    snprintf(e, sizeof(e), "{\"n\":\"%s\",\"ip\":\"%s\",\"mac\":\"%s\",\"p\":\"%s\",\"gw\":\"%s\",\"fw\":\"%s\",\"a\":%u",
             u.name, ip, mac, u.parent, gw, u.fw, (unsigned)u.ageS);
    if (u.lHas & LK_RSSI) catf(e, sizeof(e), ",\"lr\":%d", u.lRssi);
    if (u.lHas & LK_RTT) catf(e, sizeof(e), ",\"lt\":%u", (unsigned)u.lRtt);
    if (u.lHas & LK_LOSS) catf(e, sizeof(e), ",\"ll\":%u", (unsigned)u.lLoss);
    if (u.lHas) catf(e, sizeof(e), ",\"lg\":%u", (unsigned)(u.lAgeS > 255 ? 255 : u.lAgeS));
    if (u.has) {
      char rs[40];
      rolesStr(u.ifRole, rs, sizeof(rs));
      catf(e, sizeof(e), ",\"if\":\"%s\",\"up\":%u", rs, (unsigned)u.upS);
      if (u.bat >= 0) catf(e, sizeof(e), ",\"bt\":%d", u.bat);
      if (u.gps) catf(e, sizeof(e), ",\"gp\":%u,\"gs\":%u", (unsigned)u.gps, (unsigned)u.gpsSats);
    }
    if (u.fm[0]) catf(e, sizeof(e), ",\"fm\":\"%s\",\"mg\":%u", u.fm, (unsigned)u.mg);
    if (u.hasPos)
      catf(e, sizeof(e), ",\"lat\":%.6f,\"lon\":%.6f,\"fix_s\":%u%s", u.latE7 / 1e7, u.lonE7 / 1e7, (unsigned)u.fixS,
           u.posHost ? ",\"ps\":1" : "");
    catf(e, sizeof(e), "}");
    if (!w.add(e, false)) break;
  }
  for (int i = 0; i < s_mdn && !w.overflow; i++) {
    const DRec &d = s_md[i].d;
    if (skipU[d.unit]) continue;
    ipStr(d.ip, ip);
    macStr(d.mac, mac);
    snprintf(e, sizeof(e), "[\"%s\",\"%s\",\"%s\",\"%s\",%d,\"%s\",%u,%u", mac, ip, clientIfName(d.iface), d.host,
             d.rssi, s_mu[d.unit].u.name, d.flags, (unsigned)d.ageS);
    if (d.lHas & (LK_RTT | LK_LOSS))
      catf(e, sizeof(e), ",%d,%d", d.lHas & LK_RTT ? (int)d.rtt : -1, d.lHas & LK_LOSS ? (int)d.loss : -1);
    catf(e, sizeof(e), "]");
    if (!w.add(e, true)) break;
  }
  w.finish();
  static uint32_t lastWarn = 0;
  if (w.overflow && millis() - lastWarn > 600000) {
    lastWarn = millis();
    logf("clients: network list larger than %d datagrams, truncated", MAX_PARTS);
  }
  if (tcpip_callback(txCb, b) != ERR_OK) {
    free(b);
    return false;
  }
  return true;
}

static bool sendMerged(uint32_t dst, const char *type, const View *skip, bool viaUplink) {
  return sendMergedTo(&dst, nullptr, 1, type, skip, viaUplink);
}

static uint32_t parseIp(const char *s) {
  ip4_addr_t a;
  if (!s || !*s || strlen(s) > 15 || !ip4addr_aton(s, &a)) return 0;
  return ip4_addr_get_u32(&a);
}

static void parseMac(const char *s, uint8_t out[6]) {
  if (!s || !configParseMac(s, out)) memset(out, 0, 6);
}

static const char *jstr(const cJSON *o, const char *k) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsString(v) ? v->valuestring : nullptr;
}

static bool jint(const cJSON *v, double lo, double hi, long *out) {
  if (!cJSON_IsNumber(v) || v->valuedouble < lo || v->valuedouble > hi) return false;
  *out = (long)v->valuedouble;
  return true;
}

// Add one datagram's units and devices to a stage. Every string is untrusted:
// names are sanitised like DHCP hostnames, all counts are capped.
static void parsePart(const cJSON *root, View &v) {
  char name[CLIENT_HOST_MAX + 1];
  const cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "u");
  const cJSON *it;
  if (cJSON_IsArray(u)) {
    cJSON_ArrayForEach(it, u) {
      const char *n = cJSON_IsObject(it) ? jstr(it, "n") : nullptr;
      if (!n || !clientsSanitizeName(n, strlen(n), name, sizeof(name))) continue;
      int k = viewUnit(v, name);
      if (k < 0) break;
      URec &r = v.units[k];
      r.ip = parseIp(jstr(it, "ip"));
      r.gw = parseIp(jstr(it, "gw"));
      parseMac(jstr(it, "mac"), r.mac);
      const char *p = jstr(it, "p");
      clientsSanitizeName(p, p ? strlen(p) : 0, r.parent, sizeof(r.parent));
      sanitizeFw(jstr(it, "fw"), r.fw, sizeof(r.fw));
      long a = 0;
      r.ageS = jint(cJSON_GetObjectItemCaseSensitive(it, "a"), 0, 864000, &a) ? (uint32_t)a : 0;
      // optional link values (older units send none: unknown)
      r.lHas = 0;
      r.lRssi = 0;
      r.lRtt = 0;
      r.lLoss = 0;
      if (jint(cJSON_GetObjectItemCaseSensitive(it, "lr"), -127, -1, &a)) { r.lRssi = (int8_t)a; r.lHas |= LK_RSSI; }
      if (jint(cJSON_GetObjectItemCaseSensitive(it, "lt"), 0, 60000, &a)) { r.lRtt = (uint16_t)a; r.lHas |= LK_RTT; }
      if (jint(cJSON_GetObjectItemCaseSensitive(it, "ll"), 0, 100, &a)) { r.lLoss = (uint8_t)a; r.lHas |= LK_LOSS; }
      r.lAgeS = r.lHas && jint(cJSON_GetObjectItemCaseSensitive(it, "lg"), 0, 255, &a) ? (uint16_t)a : 0;
      // optional map details: "if" marks a unit that sends them
      const char *rs = jstr(it, "if");
      r.has = rs != nullptr;
      rolesParse(rs, r.ifRole);
      r.upS = r.has && jint(cJSON_GetObjectItemCaseSensitive(it, "up"), 0, 2147483647.0, &a) ? (uint32_t)a : 0;
      r.bat = r.has && jint(cJSON_GetObjectItemCaseSensitive(it, "bt"), 0, 100, &a) ? (int8_t)a : -1;
      r.gps = r.has && jint(cJSON_GetObjectItemCaseSensitive(it, "gp"), 1, 3, &a) ? (uint8_t)a : 0;
      r.gpsSats = r.gps && jint(cJSON_GetObjectItemCaseSensitive(it, "gs"), 0, 99, &a) ? (uint8_t)a : 0;
      // signed management details (optional)
      const char *fm = jstr(it, "fm");
      r.fm[0] = 0;
      r.mg = 0;
      if (fm && strlen(fm) == 12 && strspn(fm, "0123456789ABCDEF") == 12) {
        memcpy(r.fm, fm, 13);
        r.mg = jint(cJSON_GetObjectItemCaseSensitive(it, "mg"), 0, 2, &a) ? (uint8_t)a : 0;
      }
      const cJSON *la = cJSON_GetObjectItemCaseSensitive(it, "lat"), *lo = cJSON_GetObjectItemCaseSensitive(it, "lon");
      r.hasPos = cJSON_IsNumber(la) && cJSON_IsNumber(lo) && fabs(la->valuedouble) <= 90 && fabs(lo->valuedouble) <= 180;
      if (r.hasPos) {
        r.latE7 = (int32_t)lround(la->valuedouble * 1e7);
        r.lonE7 = (int32_t)lround(lo->valuedouble * 1e7);
        r.fixS = jint(cJSON_GetObjectItemCaseSensitive(it, "fix_s"), 0, 2147483647.0, &a) ? (uint32_t)a : 0;
        r.posHost = jint(cJSON_GetObjectItemCaseSensitive(it, "ps"), 1, 1, &a);
      }
    }
  }
  const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "d");
  if (!cJSON_IsArray(d)) return;
  cJSON_ArrayForEach(it, d) {
    if (v.nDev >= v.cap) break;
    if (!cJSON_IsArray(it) || cJSON_GetArraySize(it) < 8) continue;
    const cJSON *f[8];
    for (int i = 0; i < 8; i++) f[i] = cJSON_GetArrayItem(it, i);
    DRec r;
    memset(&r, 0, sizeof(r));
    parseMac(cJSON_IsString(f[0]) ? f[0]->valuestring : nullptr, r.mac);
    if (!validMac(r.mac) || !cJSON_IsString(f[2]) || !cJSON_IsString(f[5])) continue;
    r.iface = CIF_COUNT;
    for (uint8_t i = 0; i < CIF_COUNT; i++)
      if (!strcmp(f[2]->valuestring, kIfName[i])) r.iface = i;
    if (r.iface >= CIF_COUNT) continue;
    if (!clientsSanitizeName(f[5]->valuestring, strlen(f[5]->valuestring), name, sizeof(name))) continue;
    int k = viewUnit(v, name);
    if (k < 0) continue;
    r.unit = (uint8_t)k;
    r.ip = parseIp(cJSON_IsString(f[1]) ? f[1]->valuestring : nullptr);
    if (cJSON_IsString(f[3])) clientsSanitizeName(f[3]->valuestring, strlen(f[3]->valuestring), r.host, sizeof(r.host));
    long x = 0;
    r.rssi = jint(f[4], -127, 0, &x) ? (int8_t)x : 0;
    r.flags = jint(f[6], 0, 255, &x) ? (uint8_t)(x & (WF_DHCP | WF_ACTIVE | WF_ASSOC)) : 0;
    r.ageS = jint(f[7], 0, 864000, &x) ? (uint32_t)x : 0;
    if (cJSON_GetArraySize(it) >= 10) {   // optional link values, -1 = unknown
      if (jint(cJSON_GetArrayItem(it, 8), 0, 60000, &x)) { r.rtt = (uint16_t)x; r.lHas |= LK_RTT; }
      if (jint(cJSON_GetArrayItem(it, 9), 0, 100, &x)) { r.loss = (uint8_t)x; r.lHas |= LK_LOSS; }
    }
    v.dev[v.nDev++] = r;
  }
}

static void commitReport(Stage &st, uint32_t now) {
  View *slot = nullptr;
  for (int i = 0; i < MAX_DOWN; i++)   // same sender, or the same unit under a new address
    if (s_down[i].src == st.v.src || (s_down[i].src && !strcasecmp(s_down[i].from, st.v.from))) {
      if (!slot) slot = &s_down[i];
      else s_down[i].src = 0;
    }
  for (int i = 0; i < MAX_DOWN && !slot; i++)
    if (!fresh(s_down[i], now)) slot = &s_down[i];
  // 8 downstream units already: a unit using us (nr 0) displaces the oldest one that uses
  // another gateway (nr 1); otherwise the report is dropped
  View *old = nullptr;
  for (int i = 0; i < MAX_DOWN && !slot && !st.nr; i++)
    if (s_down[i].nr && (!old || (int32_t)(s_down[i].rxMs - old->rxMs) < 0)) old = &s_down[i];
  if (!slot && old) {   // a different unit: the evicted sender's reply limit does not carry over
    slot = old;
    slot->replyMs = 0;
  }
  if (!slot) return;
  // otherwise replyMs stays with the slot when its sender or address changes: alternating
  // source addresses under one name must not defeat the per-sender reply limit.
  viewCopy(*slot, st.v, DOWN_DEV);
  slot->rxMs = now;
  slot->nr = st.nr;
  if (st.nr) {   // it uses another gateway: listed as it reports itself (its parent), no NETWORK back
    s_repRxNr++;
    return;
  }
  s_repRx++;
  int k = viewFind(*slot, slot->from);   // the sender is attached to us
  if (k >= 0) scpy(slot->units[k].parent, sizeof(slot->units[k].parent), cfg.sys.hostname);
  static uint32_t budgetMs = 0;   // and at most REPLY_BUDGET NETWORK replies per second overall
  static uint32_t budgetN = 0;
  if (now - budgetMs >= 1000) { budgetMs = now; budgetN = 0; }
  if ((!slot->replyMs || now - slot->replyMs >= REPLY_MIN_MS) && budgetN < REPLY_BUDGET) {
    slot->replyMs = now;
    budgetN++;
    buildMerged(true, now);
    if (sendMerged(slot->src, "net", slot, false)) s_netTx++;
  }
}

static void handleDatagram(const RxSlot &rx, uint32_t now) {
  cJSON *root = cJSON_ParseWithLength((const char *)rx.data, rx.len);
  if (!root) return;
  long v = 0, id = 0, part = 0, parts = 0;
  const char *t = jstr(root, "t"), *s = jstr(root, "s");
  char from[CLIENT_HOST_MAX + 1];
  uint8_t type = t && !strcmp(t, "rep") ? 1 : t && !strcmp(t, "net") ? 2 : 0;
  bool ok = cJSON_IsObject(root) && jint(cJSON_GetObjectItemCaseSensitive(root, "v"), 1, 1, &v) && type &&
            jint(cJSON_GetObjectItemCaseSensitive(root, "id"), 0, 65535, &id) &&
            jint(cJSON_GetObjectItemCaseSensitive(root, "parts"), 1, MAX_PARTS, &parts) &&
            jint(cJSON_GetObjectItemCaseSensitive(root, "part"), 0, parts - 1, &part) && s &&
            clientsSanitizeName(s, strlen(s), from, sizeof(from)) && strcasecmp(from, cfg.sys.hostname);
  // REPORTs only from hosts on our LANs, NETWORK only from our WAN gateway on the WAN
  // "nr" (REPORT fan-out): absent means 0; present, it must be 0 or 1
  long nr = 0;
  const cJSON *nrj = cJSON_GetObjectItemCaseSensitive(root, "nr");
  if (ok && nrj && !(jint(nrj, 0, 1, &nr) && nrj->valuedouble == (double)nr)) ok = false;
  if (ok && type == 1) ok = rx.role != ROLE_WAN && netIsLanClient(IPAddress(rx.src));
  if (ok && type == 2) ok = rx.role == ROLE_WAN && rx.src == netWanGateway();
  if (!ok) { cJSON_Delete(root); return; }
  // someone watches the client list on a neighbouring unit: probe our links too (clamped to
  // 60 s; our own watch coming back never extends it, see linkProbeWatchLeftS)
  long wv = 0;
  if (jint(cJSON_GetObjectItemCaseSensitive(root, "w"), 1, 1e9, &wv) && linkProbeWatch(wv > 60 ? 60 : (uint32_t)wv))
    s_repKick = true;

  Stage *st = nullptr;
  for (int i = 0; i < STAGES && !st; i++)
    if (s_stage[i].type == type && s_stage[i].v.src == rx.src) st = &s_stage[i];
  for (int i = 0; i < STAGES && !st; i++)
    if (!s_stage[i].type || now - s_stage[i].t0 > STAGE_TTL_MS) st = &s_stage[i];
  if (!st) {   // all busy: replace the oldest
    st = &s_stage[0];
    for (int i = 1; i < STAGES; i++)
      if ((int32_t)(s_stage[i].t0 - st->t0) < 0) st = &s_stage[i];
  }
  if (st->type != type || st->v.src != rx.src || st->id != id || st->parts != parts || st->nr != nr ||
      now - st->t0 > STAGE_TTL_MS) {
    st->type = type;
    st->nr = (uint8_t)nr;
    st->id = (uint16_t)id;
    st->parts = (uint8_t)parts;
    st->mask = 0;
    st->t0 = now;
    st->v.src = rx.src;
    st->v.nUnits = 0;
    st->v.nDev = 0;
  }
  scpy(st->v.from, sizeof(st->v.from), from);
  uint32_t bit = 1u << part;
  if (!(st->mask & bit)) {
    st->mask |= bit;
    parsePart(root, st->v);
  }
  cJSON_Delete(root);
  if (st->mask != (1u << parts) - 1) return;   // more parts to come

  if (type == 1) {
    commitReport(*st, now);
  } else {
    viewCopy(*s_up, st->v, UP_DEV);
    s_up->rxMs = now;
  }
  st->type = 0;
}

static void reportTick(uint32_t now) {
  static uint32_t lastSig = 0, lastGw = 0, lastDst = 0;
  // A mesh point following announced gateways reports to every usable one: the selection
  // first (nr 0), the others with nr 1 (meshgw.h). Otherwise the WAN gateway only.
  uint32_t d[4];
  uint8_t nr[4];
  int n = meshgwReportTargets(d, nr);
  if (n > 4) n = 4;
  uint32_t gw = n > 0 ? d[0] : netWanGateway();
  if (!gw) { s_repLastMs = 0; return; }
  uint32_t dst = 0;   // destination signature: a new set of gateways hears us at once
  if (n > 0) {
    dst = 2166136261u;
    for (int k = 0; k < n; k++) dst = ((dst ^ d[k]) * 16777619u) ^ nr[k];
    dst |= 1;
  }
  buildMerged(false, now);
  uint32_t sig = mergedSignature();
  bool due = !s_repLastMs || gw != lastGw || dst != lastDst || now - s_repLastMs >= REPORT_MS ||
             ((sig != lastSig || s_repKick) && now - s_repLastMs >= REPORT_MIN_MS);
  if (!due) return;
  if (n > 0 ? sendMergedTo(d, nr, n, "rep", nullptr, true) : sendMerged(gw, "rep", nullptr, true)) {
    if (n <= 0) s_repTx++;
    for (int k = 0; k < n; k++) {
      if (nr[k]) s_repTxNr++;
      else s_repTx++;
    }
  }
  s_repLastMs = now ? now : 1;
  s_repKick = false;
  lastSig = sig;
  lastGw = gw;
  lastDst = dst;
}

// ---------------------------------------------------------------------------
// DNS names
// ---------------------------------------------------------------------------

struct DnsEnt {
  char name[CLIENT_HOST_MAX + 1];
  uint32_t ip, ageS;
  uint8_t prio;   // 1 = router unit name, 0 = device hostname
};
// the two tables (6 KB) in PSRAM, made by clientsBegin (1.10.1: internal RAM is an AP's scarcest)
static DnsEnt *s_dnsA = nullptr, *s_dnsB = nullptr;
static DnsEnt *s_dnsTab = nullptr;   // read by the tcpip thread (s_dnsN entries)
static int s_dnsN = 0;
static portMUX_TYPE s_dnsMux = portMUX_INITIALIZER_UNLOCKED;

static void dnsAdd(DnsEnt *t, int &n, const char *name, uint32_t ip, uint32_t ageS, uint8_t prio) {
  if (!name[0] || !ip || !strcasecmp(name, cfg.sys.hostname) || !strcasecmp(name, "router")) return;
  for (int i = 0; i < n; i++) {
    if (strcasecmp(t[i].name, name)) continue;
    if (prio > t[i].prio || (prio == t[i].prio && ageS < t[i].ageS)) {   // most recently seen wins
      t[i].ip = ip;
      t[i].ageS = ageS;
      t[i].prio = prio;
    }
    return;
  }
  if (n >= DNS_MAX) return;
  scpy(t[n].name, sizeof(t[n].name), name);
  t[n].ip = ip;
  t[n].ageS = ageS;
  t[n].prio = prio;
  n++;
}

// Only names reachable from here: devices on this unit or on one of its
// ancestors (through our WAN / their NAT), the ancestors themselves and our
// direct children. Devices behind a downstream unit's NAT are not answered.
static void rebuildDns(uint32_t now) {
  if (!s_dnsA) return;
  buildMerged(true, now);
  DnsEnt *t = s_dnsTab == s_dnsA ? s_dnsB : s_dnsA;
  int n = 0;
  bool reach[M_UNITS] = {false};
  reach[0] = true;   // self
  uint32_t ip = s_mu[0].u.gw;   // the parent's address, as seen from here
  const char *cur = s_mu[0].u.parent;
  for (int hop = 0; hop < M_UNITS && cur[0]; hop++) {
    int k = mUnitFind(cur);
    if (k < 0 || reach[k]) break;
    reach[k] = true;
    dnsAdd(t, n, s_mu[k].u.name, ip, s_mu[k].u.ageS, 1);
    ip = s_mu[k].u.gw;   // the next ancestor's address, as seen from this one
    cur = s_mu[k].u.parent;
  }
  for (int k = 1; k < s_mun; k++)
    if (s_mu[k].sub && !strcasecmp(s_mu[k].u.parent, cfg.sys.hostname))
      dnsAdd(t, n, s_mu[k].u.name, s_mu[k].u.ip, s_mu[k].u.ageS, 1);
  for (int i = 0; i < s_mdn; i++)
    if (reach[s_md[i].d.unit]) dnsAdd(t, n, s_md[i].d.host, s_md[i].d.ip, s_md[i].d.ageS, 0);
  portENTER_CRITICAL(&s_dnsMux);
  s_dnsTab = t;
  s_dnsN = n;
  portEXIT_CRITICAL(&s_dnsMux);
}

bool clientsDnsLookup(const char *q, uint32_t *ip) {
  size_t l = q ? strlen(q) : 0;
  if (l > 4 && !strcasecmp(q + l - 4, ".lan")) l -= 4;
  if (!l || l > CLIENT_HOST_MAX || memchr(q, '.', l)) return false;
  bool found = false;
  portENTER_CRITICAL(&s_dnsMux);
  for (int i = 0; i < s_dnsN && !found; i++) {
    const DnsEnt &e = s_dnsTab[i];
    if (strlen(e.name) == l && !strncasecmp(e.name, q, l)) {
      *ip = e.ip;
      found = true;
    }
  }
  portEXIT_CRITICAL(&s_dnsMux);
  return found;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

// Written by hand: a cJSON tree for a few hundred devices would take tens of KB
// of small internal-RAM allocations. Every string written here is sanitised
// ([A-Za-z0-9.+:-] only), so none needs escaping.
void clientsUplinkChanged() { s_upChanged = true; }

void clientsReportStats(uint32_t out[5]) {
  out[0] = s_repRx;
  out[1] = s_repRxNr;
  out[2] = s_netTx;
  out[3] = s_repTx;
  out[4] = s_repTxNr;
}

int clientsNetworkCounts(int *devices, char (*names)[24], int maxNames) {
  if (!s_mu) { if (devices) *devices = 0; return 0; }
  buildMerged(false, millis());
  if (devices) *devices = s_mdn;
  for (int k = 0; names && k < s_mun && k < maxNames; k++) scpy(names[k], 24, s_mu[k].u.name);
  return s_mun;
}

int clientsUnitAddrs(uint32_t *out, int max) {
  if (!s_mu) return 0;
  buildMerged(true, millis());
  int n = 0;
  auto add = [&](uint32_t ip) {
    if (!ip || ip == 0xFFFFFFFF) return;
    for (int i = 0; i < n; i++) if (out[i] == ip) return;
    if (n < max) out[n++] = ip;
  };
  for (int k = 0; k < s_mun; k++) {
    const URec &u = s_mu[k].u;
    if (!s_mu[k].self) add(u.ip);
    if (u.parent[0] && mUnitFind(u.parent) >= 0) add(u.gw);   // that unit's parent, as it reaches it
  }
  for (int i = 0; i < s_mdn; i++)
    if (s_md[i].router) add(s_md[i].d.ip);   // a unit as a client of another (or of this) unit
  return n;
}

String clientsJson(bool watch) {
  if (!s_mu) return "{\"self\":\"\",\"share\":false,\"units\":[],\"devices\":[]}";
  // GET /api/clients?watch=1 is a viewer: the link probes run while it is polled (and for 60 s
  // after). Without it the link fields are whatever is still fresh, and nothing is probed.
  if (watch && linkProbeWatch(60)) s_repKick = true;
  uint32_t now = millis();
  buildMerged(true, now);
  String o;
  o.reserve(160 + s_mun * 240 + s_mdn * 290);
  char b[512], ip[16], gw[16], mac[18];
  snprintf(b, sizeof(b), "{\"self\":\"%s\",\"share\":%s,\"units\":[", cfg.sys.hostname, s_share ? "true" : "false");
  o += b;
  for (int k = 0; k < s_mun; k++) {
    const URec &u = s_mu[k].u;
    ipStr(u.ip, ip);
    ipStr(u.gw, gw);
    macStr(u.mac, mac);
    // the unit's link to its parent, as the unit measured it (null: unknown, or an older unit)
    char ur[8] = "null", ut[8] = "null", ul[8] = "null", ug[8] = "null";
    if (u.lHas & LK_RSSI) snprintf(ur, sizeof(ur), "%d", u.lRssi);
    if (u.lHas & LK_RTT) snprintf(ut, sizeof(ut), "%u", (unsigned)u.lRtt);
    if (u.lHas & LK_LOSS) snprintf(ul, sizeof(ul), "%u", (unsigned)u.lLoss);
    if (u.lHas) snprintf(ug, sizeof(ug), "%u", (unsigned)u.lAgeS);
    snprintf(b, sizeof(b),
             "%s{\"name\":\"%s\",\"ip\":\"%s\",\"mac\":\"%s\",\"parent\":\"%s\",\"gw\":\"%s\",\"fw\":\"%s\",\"self\":%s,\"age_s\":%u,"
             "\"up_rssi\":%s,\"up_rtt_ms\":%s,\"up_loss\":%s,\"up_age_s\":%s",
             k ? "," : "", u.name, ip, mac, u.parent, gw, u.fw, s_mu[k].self ? "true" : "false", (unsigned)u.ageS, ur, ut,
             ul, ug);
    o += b;
    // map details (none from older units): "ifs" [[iface, role, up]...], battery %, GPS, uptime now
    if (u.has) {
      o += ",\"ifs\":[";
      static const uint8_t order[4] = {CIF_HALOW, CIF_WIFI, CIF_ETH, CIF_USB};
      bool first = true;
      for (uint8_t i : order) {
        uint8_t r = u.ifRole[i] & ~IR_UP;
        if (!r || r >= IR_COUNT) continue;
        snprintf(b, sizeof(b), "%s[\"%s\",\"%s\",%s]", first ? "" : ",", kIfName[i], kRoleName[r],
                 u.ifRole[i] & IR_UP ? "true" : "false");
        o += b;
        first = false;
      }
      static const char *const gpsName[] = {"off", "no receiver", "no fix", "fix"};
      char bt[8] = "null", gp[48] = "null";
      if (u.bat >= 0) snprintf(bt, sizeof(bt), "%d", u.bat);
      if (u.gps) snprintf(gp, sizeof(gp), "{\"state\":\"%s\",\"sats\":%u}", gpsName[u.gps & 3], (unsigned)u.gpsSats);
      snprintf(b, sizeof(b), "],\"battery\":%s,\"gps\":%s,\"uptime_s\":%lu", bt, gp, (unsigned long)u.upS + u.ageS);
      o += b;
    }
    // signed management (optional): factory MAC, capability (0 none, 1 capable, 2 paired), last position and its age now
    if (u.fm[0]) {
      snprintf(b, sizeof(b), ",\"fm\":\"%s\",\"mg\":%u", u.fm, (unsigned)u.mg);
      o += b;
    }
    if (u.hasPos) {
      snprintf(b, sizeof(b), ",\"lat\":%.6f,\"lon\":%.6f,\"fix_s\":%lu%s", u.latE7 / 1e7, u.lonE7 / 1e7, (unsigned long)u.fixS + u.ageS,
               u.posHost ? ",\"ps\":1" : "");
      o += b;
    }
    o += "}";
  }
  o += "],\"devices\":[";
  for (int i = 0; i < s_mdn; i++) {
    const MDev &m = s_md[i];
    const DRec &d = m.d;
    ipStr(d.ip, ip);
    macStr(d.mac, mac);
    char rssi[8] = "null", noise[8] = "null", aid[8] = "null", lease[12] = "null";
    if (d.rssi) snprintf(rssi, sizeof(rssi), "%d", d.rssi);
    if (m.noise) snprintf(noise, sizeof(noise), "%d", m.noise);
    if (m.aid) snprintf(aid, sizeof(aid), "%u", m.aid);
    if (m.leaseS != UINT32_MAX) snprintf(lease, sizeof(lease), "%u", (unsigned)m.leaseS);
    const char *state = m.state == 2 ? "\"authorized\"" : m.state == 1 ? "\"associated\"" : "null";
    char rtt[8] = "null", loss[8] = "null";   // the owning unit's probe of it
    if (d.lHas & LK_RTT) snprintf(rtt, sizeof(rtt), "%u", (unsigned)d.rtt);
    if (d.lHas & LK_LOSS) snprintf(loss, sizeof(loss), "%u", (unsigned)d.loss);
    snprintf(b, sizeof(b),
             "%s{\"mac\":\"%s\",\"ip\":\"%s\",\"iface\":\"%s\",\"host\":\"%s\",\"rssi\":%s,\"noise\":%s,\"state\":%s,"
             "\"aid\":%s,\"unit\":\"%s\",\"kind\":\"%s\",\"dhcp\":%s,\"active\":%s,\"last_seen_s\":%u,\"lease_s\":%s,"
             "\"local\":%s,\"rtt_ms\":%s,\"loss\":%s}",
             i ? "," : "", mac, ip, clientIfName(d.iface), d.host, rssi, noise, state, aid, s_mu[d.unit].u.name,
             m.router ? "router" : "client", d.flags & WF_DHCP ? "true" : "false", d.flags & WF_ACTIVE ? "true" : "false",
             (unsigned)d.ageS, lease, m.local ? "true" : "false", rtt, loss);
    o += b;
  }
  o += "]}";
  return o;
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

void clientsBegin() {
  s_regSnap = (Dev *)psAlloc(REG_BYTES);
  s_dnsA = (DnsEnt *)psAlloc(sizeof(DnsEnt) * DNS_MAX * 2);   // no table: no <name>.lan answers
  s_dnsB = s_dnsA ? s_dnsA + DNS_MAX : nullptr;
  s_mu = (MUnit *)psAlloc(sizeof(MUnit) * M_UNITS);
  s_md = (MDev *)psAlloc(sizeof(MDev) * M_DEV);
  if (!s_regSnap || !s_mu || !s_md) {
    logf("clients: out of memory, client list disabled");
    s_mu = nullptr;
    return;
  }
  s_share = cfg.sys.shareClients;
  if (s_share && !allocViews()) {
    logf("clients: out of memory, client-list sharing off");
    s_share = false;
  }
  if (s_share) tcpip_callback(openCb, nullptr);
}

void clientsLoop() {
  if (!s_mu) return;
  uint32_t now = millis();

  // protocol input: drain the ring (bounded by its size; the producer may keep adding)
  for (int i = 0; s_share && i < RX_SLOTS; i++) {
    portENTER_CRITICAL(&s_rxMux);
    uint8_t t = s_rxTail;
    bool avail = t != s_rxHead;
    portEXIT_CRITICAL(&s_rxMux);
    if (!avail) break;
    handleDatagram(s_rx[t], now);
    portENTER_CRITICAL(&s_rxMux);
    s_rxTail = (t + 1) % RX_SLOTS;
    portEXIT_CRITICAL(&s_rxMux);
  }

  // after the drain, so a NETWORK from the old parent still in the ring cannot refill s_up
  // (every BASE uses the same gateway IP, so its source address cannot tell them apart)
  if (s_upChanged) {
    s_upChanged = false;
    if (s_up) {
      s_up->src = 0;
      s_up->rxMs = 0;
      s_up->nUnits = 0;
      s_up->nDev = 0;
    }
    for (int i = 0; s_stage && i < STAGES; i++)
      if (s_stage[i].type == 2) s_stage[i].type = 0;   // half-reassembled NETWORK from the old parent
    s_repLastMs = 0;   // REPORT to the new parent on the next tick; it answers with its NETWORK
    rebuildDns(now);   // drop the old parent's .lan names now
  }

  static uint32_t lastTick = 0;
  static uint8_t tick = 0;
  if (now - lastTick < 1000) return;
  lastTick = now;
  tick++;
  regExpire(now);
  if (tick % 2 == 0) refreshAssoc(now);
  if (tick % 5 == 0 || tick == 2) tcpip_callback(scanCb, nullptr);   // DHCP hooks + ARP
  // link probes while watched: the live local devices with an address (child routers and the
  // USB host among them); before the REPORT, so it carries this second's results
  if (linkProbeWant(now)) {
    portENTER_CRITICAL(&s_regMux);
    memcpy(s_regSnap, s_reg, REG_BYTES);
    portEXIT_CRITICAL(&s_regMux);
    for (int i = 0; i < REG_MAX; i++) {
      const Dev &d = s_regSnap[i];
      if (d.used && d.ip && devActive(d, now)) linkProbeTarget(d.iface, d.mac, d.ip);
    }
  }
  linkProbeLoop(now);
  if (s_share) reportTick(now);
  if (tick % 2 == 1) rebuildDns(now);
}
