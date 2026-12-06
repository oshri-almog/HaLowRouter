// Station-to-station relay on the HaLow AP. See halow_relay.h.
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers.
#include "halow_if.h"
#include "halow_relay.h"

#if !HLR_HALOW_MORSE
#include <lwip/tcpip.h>
#include <lwip/pbuf.h>
#include <lwip/netif.h>
#include "cJSON.h"
#include "config.h"
#include "logbuf.h"

static_assert(LWIP_NETIF_LINK_CALLBACK == 1, "struct netif layout must match the precompiled lwIP");

static const int MAX_INFLIGHT = 16;   // relay messages queued for the tcpip thread at most

// Written by the loop task, read lock-free by the radio's data-path task.
static struct netif *volatile s_apNif = nullptr;
static uint8_t s_apMac[6];
static volatile bool s_on = false;
// Authorized stations: double buffer, the loop task fills the one not in use and flips the
// index. It rewrites only when the list changed (an association event), so a reader never
// sees a buffer being filled.
static uint8_t s_sta[2][HALOW_AP_MAX_STAS][6];
static volatile uint8_t s_staN[2];
static volatile uint8_t s_staIdx = 0;

static int s_inflight = 0;   // __atomic: data-path task adds, tcpip thread (or a failed post) takes off

// Data-path task
static volatile uint32_t s_dropPost, s_dropNoMem, s_dropBusy, s_unknownDa, s_skipped;
// tcpip thread
static volatile uint32_t s_ucast, s_bcast, s_txErr, s_dropOff;

static bool isSta(const uint8_t *mac) {
  uint8_t k = s_staIdx;
  uint8_t n = s_staN[k];
  for (uint8_t i = 0; i < n && i < HALOW_AP_MAX_STAS; i++)
    if (!memcmp(s_sta[k][i], mac, 6)) return true;
  return false;
}

static bool reserve() {
  if (__atomic_add_fetch(&s_inflight, 1, __ATOMIC_RELAXED) > MAX_INFLIGHT) {
    __atomic_sub_fetch(&s_inflight, 1, __ATOMIC_RELAXED);
    return false;
  }
  return true;
}
static void release() { __atomic_sub_fetch(&s_inflight, 1, __ATOMIC_RELAXED); }

// Frames that are never relayed, by content (et = ethertype of the 14-byte header).
static bool neverRelay(struct pbuf *p, uint16_t et) {
  if (et == 0x888E) return true;   // EAPOL: between a station and the AP only
  if (et == 0x0800) {              // DHCP to the server port: only the BASE serves DHCP
    uint8_t ip[20], udp[4];
    if (pbuf_copy_partial(p, ip, sizeof(ip), 14) != sizeof(ip) || ip[0] >> 4 != 4 || ip[9] != 17) return false;
    if ((ip[6] & 0x1F) || ip[7]) return false;   // a later fragment has no UDP header
    uint16_t off = 14 + (ip[0] & 0x0F) * 4;
    return pbuf_copy_partial(p, udp, sizeof(udp), off) == sizeof(udp) && udp[2] == 0 && udp[3] == 67;
  }
  if (et == 0x86DD) {              // IPv6 duplicate-address check: neighbour solicitation from ::
    uint8_t ip6[40], icmp;
    if (pbuf_copy_partial(p, ip6, sizeof(ip6), 14) != sizeof(ip6) || ip6[6] != 58) return false;
    for (int i = 8; i < 24; i++)
      if (ip6[i]) return false;
    return pbuf_copy_partial(p, &icmp, 1, 54) == 1 && icmp == 135;
  }
  return false;
}

// tcpip thread: send one relayed frame back into the BSS and free it (linkoutput copies it).
static void relayTx(void *arg) {
  struct pbuf *p = (struct pbuf *)arg;
  release();
  struct netif *n = s_apNif;
  if (!s_on || !n) {   // isolation turned on (or the AP left) since it was queued
    s_dropOff = s_dropOff + 1;
    pbuf_free(p);
    return;
  }
  bool grp = ((const uint8_t *)p->payload)[0] & 1;
  // lwIP's own output path checks these; linkoutput (mmnetif_tx) does not, and asserts
  // without its driver state
  if (!netif_is_up(n) || !netif_is_link_up(n) || !n->state || !n->linkoutput) {
    s_txErr = s_txErr + 1;
    pbuf_free(p);
    return;
  }
  err_t e = n->linkoutput(n, p);
  pbuf_free(p);
  if (e != ERR_OK) s_txErr = s_txErr + 1;
  else if (grp) s_bcast = s_bcast + 1;
  else s_ucast = s_ucast + 1;
}

// The radio's data-path task (mmnetif_rx -> tcpip_input wrap). Never blocks, never sends.
extern "C" bool bssRelayInput(struct pbuf *p, struct netif *inp) {
  if (!s_on || !p || inp != s_apNif) return false;
  uint8_t h[14];
  if (pbuf_copy_partial(p, h, sizeof(h), 0) != sizeof(h)) return false;
  const uint8_t *da = h, *sa = h + 6;
  uint16_t et = (uint16_t)(h[12] << 8 | h[13]);
  if ((sa[0] & 1) || !memcmp(sa, s_apMac, 6)) return false;   // not from a station
  if (!(da[0] & 1)) {   // to a single host
    if (!memcmp(da, s_apMac, 6)) return false;   // to the BASE: lwIP as usual
    if (!isSta(da)) {
      s_unknownDa = s_unknownDa + 1;   // neither the BASE nor an authorized station: lwIP drops it
      return false;
    }
    if (!isSta(sa) || !memcmp(da, sa, 6) || neverRelay(p, et)) {
      s_skipped = s_skipped + 1;
      return false;
    }
    if (!reserve()) {
      s_dropBusy = s_dropBusy + 1;
      pbuf_free(p);
      return true;
    }
    // the frame itself goes to the tcpip thread: no copy here (linkoutput copies it anyway)
    if (tcpip_try_callback(relayTx, p) != ERR_OK) {
      release();
      s_dropPost = s_dropPost + 1;
      pbuf_free(p);
    }
    return true;
  }
  // broadcast / multicast: a copy goes back into the BSS, the original to the BASE's lwIP
  if (da[0] == 0x01 && da[1] == 0x80 && da[2] == 0xC2 && !da[3] && !da[4] && !(da[5] & 0xF0)) return false;
  if (!isSta(sa) || neverRelay(p, et)) {
    s_skipped = s_skipped + 1;
    return false;
  }
  if (!reserve()) {
    s_dropBusy = s_dropBusy + 1;
    return false;
  }
  // a copy, not pbuf_ref: lwIP moves p->payload while it handles the original
  struct pbuf *q = pbuf_clone(PBUF_RAW, PBUF_RAM, p);
  if (!q) {
    release();
    s_dropNoMem = s_dropNoMem + 1;
    return false;
  }
  if (tcpip_try_callback(relayTx, q) != ERR_OK) {
    release();
    s_dropPost = s_dropPost + 1;
    pbuf_free(q);
  }
  return false;
}

// Loop task, every netLoop pass
void bssRelayLoop(struct netif *apNif) {
  bool want = apNif && cfg.halow.mode == HALOW_AP && !cfg.halow.apIsolate && apNif->hwaddr_len == 6;
  if (want) {
    // the station snapshot first, so the relay never starts on an empty or stale one
    struct mmwlan_ap_sta_status st[HALOW_AP_MAX_STAS];
    uint8_t cnt = HaLow.getStationList(st, HALOW_AP_MAX_STAS), n = 0;
    uint8_t cur = s_staIdx, nxt = cur ^ 1, tmp[HALOW_AP_MAX_STAS][6];
    for (uint8_t i = 0; i < cnt && i < HALOW_AP_MAX_STAS; i++)
      if (st[i].state == MMWLAN_AP_STA_AUTHORIZED) memcpy(tmp[n++], st[i].mac_addr, 6);
    if (n != s_staN[cur] || memcmp(tmp, s_sta[cur], (size_t)n * 6)) {
      memcpy(s_sta[nxt], tmp, (size_t)n * 6);
      s_staN[nxt] = n;
      __sync_synchronize();
      s_staIdx = nxt;
    }
    // the radio stack rewrites hwaddr when the VIF comes up (the AP's BSSID): compared every
    // pass, not only when the interface changes
    if (s_apNif != apNif || memcmp(s_apMac, apNif->hwaddr, 6)) {
      bool was = s_on && s_apNif == apNif;
      s_on = false;
      __sync_synchronize();
      memcpy(s_apMac, apNif->hwaddr, 6);
      s_apNif = apNif;
      __sync_synchronize();
      s_on = was;   // back on at once (no new log line) if it was on for this interface
    }
  }
  if (want != s_on) {
    s_on = want;
    logf("halow: station relay %s", want ? "on (stations reach each other)"
                                         : cfg.halow.apIsolate && cfg.halow.mode == HALOW_AP
                                               ? "off (stations isolated)" : "off");
  }
}

void bssRelayStatus(cJSON *hl) {
  cJSON *r = cJSON_AddObjectToObject(hl, "relay");
  cJSON_AddBoolToObject(r, "on", s_on);
  cJSON_AddBoolToObject(r, "isolate", cfg.halow.apIsolate);
  cJSON_AddNumberToObject(r, "stas", s_on ? s_staN[s_staIdx] : 0);
  cJSON_AddNumberToObject(r, "ucast", s_ucast);
  cJSON_AddNumberToObject(r, "bcast", s_bcast);
  cJSON_AddNumberToObject(r, "tx_err", s_txErr);
  cJSON_AddNumberToObject(r, "drop_post", s_dropPost);
  cJSON_AddNumberToObject(r, "drop_nomem", s_dropNoMem);
  cJSON_AddNumberToObject(r, "drop_busy", s_dropBusy);
  cJSON_AddNumberToObject(r, "drop_off", s_dropOff);
  cJSON_AddNumberToObject(r, "unknown_da", s_unknownDa);
  cJSON_AddNumberToObject(r, "skipped", s_skipped);
}
#endif
