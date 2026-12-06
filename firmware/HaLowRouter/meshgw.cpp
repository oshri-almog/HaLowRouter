// Several gateways on one 802.11s HaLow mesh (F3). See meshgw.h.
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers (struct netif
// layout, see netmgr.cpp).
#include "halow_if.h"
#include "meshgw.h"

#if !HLR_HALOW_MORSE
#include <lwip/tcpip.h>
#include <lwip/udp.h>
#include <lwip/pbuf.h>
#include <lwip/netif.h>
#include <lwip/ip4_addr.h>
#include <lwip/def.h>
#include <lwip/dhcp.h>
#include <lwip/timeouts.h>
#include <lwip/ip.h>
#include <lwip/dns.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include "cJSON.h"
#include "netmgr.h"
#include "clients.h"
#include "dhcpkeep.h"
#include "logbuf.h"
#include "uplink_wrap.h"
#include "uplinks.h"

enum MgRole : uint8_t { MG_NONE, MG_GW, MG_POINT };
// Want bits, set by the loop before it posts meshgwTickT, handled by the tick in this order.
enum : uint32_t {
  W_OPEN = 0x01, W_ANNOUNCE = 0x02, W_SWEEP = 0x04, W_COUNT = 0x08, W_INJECT = 0x10,
  W_LEASES = 0x20, W_POKE_GW = 0x40, W_RENEW = 0x80, W_APPLY = 0x100
};
enum : uint8_t { V_PASS, V_DROP_SID, V_DROP_SLICE, V_DROP_OTHER };
static const char *const kVerdict[] = {"pass", "drop_sid", "drop_slice", "drop_other"};
enum : uint8_t { TR_FREE, TR_OFFER, TR_ACK };   // tracking state of a lease

static const int TRACK_MAX = 24, LEASES_MAX = 24;
static const uint32_t OFFER_SWEEP_MS = 60000;    // an OFFER nobody took is purged after this
static const uint32_t FOREIGN_WIN_MS = 600000;   // foreign DHCP: 3 events within; cleared this long after the last
static const uint32_t INJ_WAIT_MS = 1000;        // the console waits this long for the tcpip thread
static const uint32_t INJ_WINDOW_MS = 60000;
static const int INJ_PER_MIN = 32;
static const uint32_t POST_RETRY_MS = 100;
// announcements (UDP MESHGW_PORT)
static const int RX_RING = 8, ANN_MAX = 300, ANN_MIN = 16, GW_MAX = 6;
static const uint32_t ANN_GAP_MS = 5000, ANN_JITTER_MS = 501, ANN_NOW_GAP_MS = 1000;
// A change goes out at once and twice more 1 s apart: announcements are mesh broadcasts (no ACK, no
// retry), and one lost frame would otherwise delay the change by a whole 5 s period.
static const uint8_t ANN_BURST = 3;
static const uint32_t EVICT_MS = 600000;      // a gateway not heard this long leaves the table
static const uint32_t LOSS_WIN_MS = 300000;   // loss_pct window
static const uint32_t PCB_ERR_MS = 60000;     // no PCB this long after begin: status error and log
static const uint32_t BAD_LOG_MS = 60000;     // at most one "malformed announcement" log per this
static const uint32_t FAULT_DEF_S = 300, FAULT_MAX_S = 3600;

static const char *const kNotUnit =
    "ERR not a several-gateway mesh unit (halow.mode mesh_gw with mesh_gw_id 1-4, or mesh_point with mesh_select not off)";
static const char *const kUsage =
    "ERR usage: mesh [use <1-4|auto>|set failback <0-3600|cfg>|fault <mode> [args] [secs]|leases|inject ...|poke gw <ip>|renew]";

// --- PSRAM state (MG_GW / MG_POINT only) ---------------------------------------
struct MgTrack {
  uint8_t mac[6];
  uint8_t st;       // TR_*
  uint32_t atMs;
};
enum InjKind : uint8_t { IK_DISCOVER, IK_REQUEST, IK_RENEW, IK_REBIND, IK_REBOOT, IK_DECLINE, IK_RELEASE, IK_INFORM, IK_COUNT };
static const char *const kInjKind[IK_COUNT] = {"discover", "request", "renew", "rebind", "reboot", "decline", "release", "inform"};
static const uint8_t kInjOpt53[IK_COUNT] = {1, 3, 3, 3, 3, 4, 7, 8};
struct MgInj {
  // request (loop, written before s_injBusy)
  uint8_t kind;
  uint8_t mac[6];
  uint32_t ip, sid;   // lwIP order, 0 = not given
  // result (tcpip, written before s_injDone)
  uint8_t err;        // 0 ok, 1 no HaLow DHCP server, 2 no pbuf
  uint8_t verdict;
  bool purged, ack, nak;
  uint32_t before, after;   // the device's lease before / after (0 = none)
  int nodes;
};
struct MgLease {
  uint8_t mac[6];
  uint8_t st;       // TR_*; TR_FREE = untracked ("lease")
  uint32_t ip;
  int32_t ageS;     // -1 = untracked
};
struct MgRx {         // one received announcement (tcpip fills, loop parses)
  uint32_t src;       // sender, lwIP order
  uint16_t len;
  uint8_t data[ANN_MAX];
};
enum : uint8_t { CK_ID, CK_IP, CK_SUBNET, CK_SLICE, CK_N };   // conflict kinds of a table entry, most severe first
static const char *const kConfKind[CK_N] = {"id", "ip", "subnet", "slice"};
struct MgGw {         // a gateway heard (loop only)
  bool used;
  uint8_t id, prio, inet;                 // inet: 0, 1, 2 = unknown (JSON null)
  uint8_t mac[6];
  uint32_t ip, src;                       // announced address and the datagram's source, lwIP order
  uint8_t poolLo, poolHi, n;
  char name[33];                          // sanitised (clientsSanitizeName)
  uint32_t upS;
  uint16_t lastQ;
  bool haveQ, haveUp;
  uint32_t rx, lost, winRx, winLost, winStartMs;
  uint8_t lossPct, reboots;
  uint32_t seenMs, firstMs;
  uint32_t tierSinceMs, unreachUntil;     // point: when the tier last changed; unreachable until (0 = no)
  uint8_t tier;                           // point: 0 not usable, 1 no internet, 2 internet unknown, 3 internet
  bool staleLogged;
  uint8_t conf;                           // bit per CK_* kind: active
  uint32_t confEvidMs[CK_N], confSinceMs[CK_N];   // evidence 0 = none
};
struct MgPs {
  MgTrack track[TRACK_MAX];    // tcpip only
  MgInj inj;                    // s_injBusy / s_injDone
  MgLease leases[LEASES_MAX];   // s_lsBusy / s_lsDone
  int nLeases;                  // -1: no HaLow DHCP server
  MgRx rx[RX_RING];             // s_rxHead / s_rxTail under s_mgRxMux
  char tx[ANN_MAX + 1];         // the loop writes it only while !s_txBusy
  uint16_t txLen;
  MgGw gws[GW_MAX];             // loop only
};

// --- role and configuration (written once in meshgwBegin) --------------------------
static MgRole s_role = MG_NONE;
static MgPs *s_p = nullptr;
static bool s_oom = false;
static uint8_t s_shareLo = 0, s_shareHi = 0;   // our pool share (last octets)

// --- posting -------------------------------------------------------------------
static volatile uint32_t s_want = 0;   // loop sets (fetch_or), tcpip clears (exchange)
static volatile bool s_posted = false; // loop sets, tcpip clears first thing
static bool s_retry = false;           // loop only
static uint32_t s_retryAtMs = 0, s_secMs = 0;
static uint8_t s_sec5 = 0;
static volatile uint32_t s_cbFail = 0;

// --- refreshed by every tick (tcpip writes, loop reads) ----------------------------
static struct netif *volatile s_nif = nullptr;
static volatile uint32_t s_curIp = 0, s_curMask = 0;   // lwIP order
static volatile uint32_t s_udpPcbs = 0;
static volatile bool s_udpCounted = false;

// --- DHCP filter, tracking, sweep (tcpip writes; loop reads for status) ------------
static volatile bool s_layoutOk = false, s_layoutSeen = false;
static volatile int32_t s_nodes = -1, s_offers = 0;
static volatile uint32_t s_passed = 0, s_acks = 0, s_naks = 0, s_dropSid = 0, s_dropSlice = 0, s_dropOther = 0,
                         s_purged = 0, s_swept = 0;
static volatile uint32_t s_foreignIp = 0, s_foreignAtMs = 0;   // a foreign DHCP server (lwIP order) and its last event
static volatile uint32_t s_knownIp[4] = {0, 0, 0, 0};          // announced gateway IPs (the gateway table fills it)
static volatile uint32_t s_fgnGen = 0;                         // loop bumps it: tcpip drops its foreign evidence
// tcpip only
static uint32_t s_fgnIp = 0, s_fgnT[3] = {0, 0, 0}, s_fgnGenSeen = 0;
static uint8_t s_fgnN = 0;
static bool s_layoutLogged = false;
static uint8_t s_lastVerdict = V_PASS;   // the last filter run, read by the injection right after it
static bool s_lastPurged = false, s_lastAck = false, s_lastNak = false;

// --- injection and leases (loop <-> tcpip) ------------------------------------------
static volatile bool s_injBusy = false, s_injDone = false, s_lsBusy = false, s_lsDone = false;
static uint32_t s_injTimes[INJ_PER_MIN];   // loop: the last 32 injections (ring, 0 = free)
static uint8_t s_injNext = 0;

// --- foreign DHCP conflict (loop) -------------------------------------------------
static uint32_t s_fgnClearedAt = 0;   // `mesh fault none` cleared the evidence up to this event
static bool s_fgnActive = false;
static uint32_t s_fgnSinceMs = 0, s_fgnShownIp = 0;

// --- announcements: PCB, ring, send (tcpip / loop as marked) ----------------------
static struct udp_pcb *s_pcb = nullptr;          // tcpip only
static volatile bool s_pcbOpen = false;          // tcpip writes
static volatile uint32_t s_openFails = 0;        // tcpip
static uint8_t s_mac[6];                         // the HaLow netif hwaddr (tcpip writes before s_haveMac)
static volatile bool s_haveMac = false;
static volatile uint32_t s_curGw = 0, s_leaseFrom = 0;   // the HaLow netif gateway; the DHCP server of its lease (point)
static portMUX_TYPE s_mgRxMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_rxHead = 0, s_rxTail = 0;       // single producer (tcpip), single consumer (loop)
static volatile bool s_txBusy = false;           // loop sets after filling tx; tcpip clears after sending
static volatile uint32_t s_tx = 0, s_txErr = 0, s_badT = 0, s_self = 0, s_rxDrop = 0;   // tcpip
// loop only
static uint32_t s_rxOk = 0, s_badL = 0, s_badLogMs = 0;
static bool s_badLogged = false;
static uint32_t s_beginMs = 0, s_lastTxMs = 0, s_gapMs = 0, s_firstAnnMs = 0;
static bool s_annNow = false, s_pcbErrLogged = false;
static uint8_t s_annBurst = 0;   // announcements of the current change still to send (ANN_BURST)

// A field of the announcement changed: send it soon, as a fresh burst.
static void annSoon() {
  s_annNow = true;
  s_annBurst = 0;
}
static uint16_t s_seq = 0;
static uint8_t s_inet = 2;                       // our announced internet flag: 0, 1, 2 = unknown (JSON null)
static const char *s_inetBasis = "starting";     // why: fault | link | off | probe | starting (mgInetEval)

// --- conflicts not tied to one table entry (loop) ---------------------------------
static uint32_t s_unaEvidMs = 0, s_unaSinceMs = 0, s_unaIp = 0;   // unannounced (point)
static bool s_unaActive = false;

// --- test faults (loop) -------------------------------------------------------------
enum MgFault : uint8_t { MF_NONE, MF_SILENT, MF_ID, MF_IP, MF_SLICE, MF_IGNORE, MF_INET, MF_UNREACH };
static const char *const kFault[] = {"none", "silent", "id", "ip", "slice", "ignore", "inet", "unreach"};
static uint8_t s_fMode = MF_NONE;
static uint32_t s_fA = 0, s_fB = 0, s_fUntilMs = 0;   // arguments (id / ip lwIP order / slice lo, hi / ignored id)
static char s_fArg[24] = "";

// --- point: the gateway selection (loop writes; tcpip and other tasks read the published words) ---
static const uint32_t SETTLE_MS = 6000, SETTLE_MAX_MS = 30000;   // first selection after boot
static const uint32_t BOOT_NOHOLD_MS = 90000, ANTIFLAP_MS = 10000, RELEASE_MS = 300000;
static volatile uint32_t s_dnsIp[2] = {0, 0};   // mesh DNS: the selection, then the next best (tier >= 2)
static volatile uint32_t s_selIp = 0;           // the selected gateway (lwIP order); 0 = inert (legacy)
static volatile uint32_t s_selGen = 0;          // bumped after s_selIp (and s_dnsIp) change
static uint8_t s_selId = 0, s_selMac[6];
static char s_selName[33] = "";
static bool s_settled = false, s_everSelected = false, s_noneRun = false, s_haveLast = false;
static uint8_t s_pin = 0;                        // `mesh use k` / POST /api/mesh/use; 0 = automatic
static int32_t s_failbackOv = -1;                // `mesh set failback`; -1 = halow.mesh_failback_s
static int32_t s_failbackIn = -1;                // status failback_in_s; -1 = null
static uint32_t s_lastSwitchMs = 0, s_noneSince = 0, s_switches = 0, s_keysErased = 0;
// point: the gateway watchdog ladder (halowGwResult: 4 failed checks reselect, then one PREQ,
// then the usual restart path)
static const uint32_t UNREACH_HOLD_MS = 120000;
static bool s_preqTried = false;                 // a PREQ was sent this episode (cleared by an answer, a switch)
static uint32_t s_wdReselects = 0, s_wdPreqs = 0;
struct MgSwitch {
  uint32_t from, to, atMs;   // lwIP order; millis
  char reason[72];
};
static MgSwitch s_last;

// --- point: applying the selection (tcpip) ------------------------------------------
static netif_ext_callback_t s_extCb;             // static storage: registered once, never removed
static bool s_extAdded = false, s_ownSet = false, s_overriding = false;
static uint32_t s_preGw = 0, s_appliedGen = 0, s_selGenSeenT = 0;
static uint32_t s_staticGw = 0;                  // halow uplink's static gateway (written in begin)
static volatile uint32_t s_reasserts = 0, s_gwOverwrites = 0, s_addrChanges = 0, s_dnsReasserts = 0;
static volatile bool s_applyDirty = false;       // the ext callback ran off tcpip: the loop schedules a pass
// console `mesh poke gw` / `mesh renew` (loop request, tcpip result)
static volatile uint32_t s_pokeIp = 0;
static volatile bool s_cmdBusy = false, s_cmdDone = false;
static volatile uint8_t s_cmdRes = 0;   // 0 ok, 1 HaLow not up, 2 static address, 3 renew failed, 4 pending, 5 already pending
// A renew the HaLow layer refused (no mesh path to the gateway yet): retried from a tcpip timer
static const uint32_t RENEW_RETRY_MS = 500, RENEW_TRIES = 40;   // 20 s
static volatile bool s_renewPending = false;
static uint8_t s_renewTry = 0;                   // tcpip only
static volatile int8_t s_renewErr = 0;           // the last dhcp_renew() result (lwIP err_t)
static volatile uint32_t s_renewRetried = 0, s_renewGaveUp = 0;

// --- point: refreshing the mesh path to the selected gateway (the loop sends the PREQ) ---
// Unicast to a mesh station needs a peer link and an HWMP path. After the gateway restarts the
// point keeps hearing its group-addressed announcements (it stays "selected") while the HaLow
// layer refuses unicast to it until the path is found again: a PREQ then shortens the wait.
enum MgPathWhy : uint8_t { PW_NONE, PW_RESTART, PW_HEARD, PW_SWITCH, PW_RENEW };
static const char *const kPathWhy[] = {"", "gateway restarted", "gateway heard again", "gateway switch",
                                       "renew not sent"};
static const uint32_t PATH_PREQ_GAP_MS = 3000;
static volatile uint8_t s_pathWant = PW_NONE;    // set by the loop (announcements, switch) or tcpip (renew)
static uint8_t s_pathWhy = PW_NONE, s_pathLeft = 0;   // loop only
static uint32_t s_pathPreqs = 0, s_pathLastMs = 0;
// A restarted gateway has no peer link with us while we may keep our old one (it never told us):
// 802.11s then drops our frames at the gateway and the HaLow layer refuses our unicast to it, and
// no PREQ repairs that. The driver cannot close one peer link, so re-peering means restarting:
// REPEER_FAILS failed gateway checks in a row within REPEER_WINDOW_MS after we saw the selected gateway
// restart take the watchdog's capped restart at once (netmgr halowGwResult), instead of the
// whole ladder (~60 s).
static const uint32_t REPEER_WINDOW_MS = 90000;
static const uint8_t REPEER_FAILS = 2;
static const uint32_t REPEER_FRESH_MS = 11000;   // > the 10 s check period
static uint32_t s_gwRestartMs = 0;               // loop: millis() the restart was seen, 0 = none
static uint8_t s_repeerFails = 0;                // loop: failed checks since then

// ---------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------

static void ipStr(uint32_t ip, char *b) {   // lwIP order, b >= 16 bytes
  const uint8_t *o = (const uint8_t *)&ip;
  snprintf(b, 16, "%u.%u.%u.%u", o[0], o[1], o[2], o[3]);
}

static void macStr(const uint8_t *m, char *b) {   // b >= 18 bytes
  snprintf(b, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void mgWant(uint32_t w) { __atomic_fetch_or(&s_want, w, __ATOMIC_SEQ_CST); }

// The want bits are set before this, so a bit is never stranded: either this post or the one
// still outstanding runs the tick after they were set.
static void mgPost(uint32_t now) {
  if (__atomic_load_n(&s_posted, __ATOMIC_SEQ_CST)) return;
  __atomic_store_n(&s_posted, true, __ATOMIC_SEQ_CST);
  if (tcpip_try_callback(meshgwTickT, nullptr) != ERR_OK) {
    __atomic_store_n(&s_posted, false, __ATOMIC_SEQ_CST);
    s_cbFail++;
    s_retry = true;   // retried on the first pass at or after this time; no backlog
    s_retryAtMs = now + POST_RETRY_MS;
  }
}

// Loop: post the tick for bit and wait for *done (console requests), up to INJ_WAIT_MS.
static bool mgWait(volatile bool *done, uint32_t bit) {
  mgWant(bit);
  mgPost(millis());
  uint32_t t0 = millis();
  while (!*done) {
    if (millis() - t0 >= INJ_WAIT_MS) return false;
    delay(2);
    if (__atomic_load_n(&s_want, __ATOMIC_SEQ_CST) & bit) mgPost(millis());   // a failed post
  }
  return true;
}

static const char *selectName(uint8_t s, char *b) {   // b >= 4 bytes
  if (s == MESH_SEL_OFF) return "off";
  if (s == MESH_SEL_AUTO) return "auto";
  snprintf(b, 4, "%u", (unsigned)s);
  return b;
}

// ---------------------------------------------------------------------------------
// tcpip thread: tracking, filter, sweep, injection, leases
// ---------------------------------------------------------------------------------

static MgTrack *trFind(const uint8_t *mac) {
  if (!s_p) return nullptr;
  for (MgTrack &t : s_p->track)
    if (t.st && !memcmp(t.mac, mac, 6)) return &t;
  return nullptr;
}

// Full: the oldest ACK makes room; with none, the MAC is not tracked (never swept).
static void trSet(const uint8_t *mac, uint8_t st) {
  if (!s_p) return;
  MgTrack *t = trFind(mac);
  if (!t)
    for (MgTrack &x : s_p->track)
      if (!x.st) { t = &x; break; }
  if (!t)
    for (MgTrack &x : s_p->track)
      if (x.st == TR_ACK && (!t || (int32_t)(x.atMs - t->atMs) < 0)) t = &x;
  if (!t) return;
  memcpy(t->mac, mac, 6);
  t->st = st;
  t->atMs = millis();
}

static void trDrop(const uint8_t *mac) {
  MgTrack *t = trFind(mac);
  if (t) t->st = TR_FREE;
}

// PURGE + forget: the request created a lease the point must not keep here
static void mgPurgeT(void *arg, struct udp_pcb *pcb, const uint8_t *mac, bool layoutOk) {
  if (layoutOk) {
    if (dhcpKeepPurge(arg, pcb, mac)) {
      s_purged++;
      s_lastPurged = true;
    }
    trDrop(mac);
  } else if (!s_layoutLogged) {
    s_layoutLogged = true;
    logf("mesh: DHCP server layout not recognised; foreign requests are dropped but not purged");
  }
  dhcpKeepForgetMacT(CIF_HALOW, mac);
}

// A request naming another server inside our /24 that does not announce itself. sid in lwIP
// order, sidH / net / g in host order.
static void mgForeignT(uint32_t sid, uint32_t sidH, uint32_t net, uint32_t g) {
  if ((sidH & 0xFFFFFF00) != net || sidH == g) return;
  for (int k = 0; k < 4; k++)
    if (s_knownIp[k] == sid) return;
  uint32_t gen = s_fgnGen;
  if (gen != s_fgnGenSeen) {   // `mesh fault none` cleared the evidence
    s_fgnGenSeen = gen;
    s_fgnN = 0;
  }
  uint32_t now = millis();
  if (sid != s_fgnIp) {
    s_fgnIp = sid;
    s_fgnN = 0;
  }
  s_fgnT[0] = s_fgnT[1];
  s_fgnT[1] = s_fgnT[2];
  s_fgnT[2] = now;
  if (s_fgnN < 3) s_fgnN++;
  if (s_fgnN >= 3 && now - s_fgnT[0] <= FOREIGN_WIN_MS) {
    s_foreignAtMs = now ? now : 1;   // the time first: the loop reads the IP, then the time
    s_foreignIp = sid;
  }
}

MgVerdictCode meshgwDhcpBeforeT(void *arg, struct udp_pcb *pcb, const MgDhcpMsg &m) {
  s_lastVerdict = V_PASS;
  if (s_role != MG_GW) return MG_PASS;
  struct netif *n = netUplinkNetif(WAN_HALOW);
  uint32_t g = n ? lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(n))) : 0;
  if (!g) return MG_PASS;   // no address yet: the server is not running
  bool lay = dhcpKeepServerLan(arg, pcb) >= 0;
  s_layoutOk = lay;
  s_layoutSeen = true;
  uint32_t net = g & 0xFFFFFF00;
  uint32_t sid = lwip_ntohl(m.sid), req = lwip_ntohl(m.reqIp), ci = lwip_ntohl(m.ciaddr);
  auto in24 = [net](uint32_t a) { return (a & 0xFFFFFF00) == net; };
  auto inS = [&](uint32_t a) { return in24(a) && (a & 0xFF) >= s_shareLo && (a & 0xFF) <= s_shareHi; };
  bool foreignSid = sid && sid != g;
  uint8_t v = V_PASS;
  bool purge = false;
  if (!m.boot || (m.raw != 1 && m.raw != 3 && m.raw != 4 && m.raw != 7 && m.raw != 8)) {
    v = V_DROP_OTHER;
  } else if (m.raw == 1) {   // DISCOVER
    v = V_PASS;
  } else if (m.raw == 3) {   // REQUEST
    uint32_t a = req ? req : ci;
    if (sid == g) v = V_PASS;
    else if (foreignSid) { v = V_DROP_SID; purge = true; }
    else if (!a) v = V_DROP_OTHER;
    else if (!in24(a)) v = V_PASS;   // INIT-REBOOT from another network: the server NAKs it, as in 1.2
    else if (inS(a)) v = V_PASS;
    else { v = V_DROP_SLICE; purge = true; }   // bound to another gateway of this mesh
  } else if (m.raw == 4) {   // DECLINE
    if (foreignSid) { v = V_DROP_SID; purge = true; }
    else if (req && in24(req) && !inS(req)) { v = V_DROP_SLICE; purge = true; }
    else if (req && !in24(req)) v = V_DROP_OTHER;
    else v = V_PASS;
  } else if (m.raw == 7) {   // RELEASE
    if (foreignSid) { v = V_DROP_SID; purge = true; }
    else if (lay && dhcpKeepNode(arg, pcb, m.mac, nullptr) == 0) v = V_DROP_OTHER;
    else v = V_PASS;
  } else {                   // INFORM: the hostname was already captured
    v = V_DROP_OTHER;
  }
  if (purge) mgPurgeT(arg, pcb, m.mac, lay);
  if (v == V_DROP_SID) mgForeignT(m.sid, sid, net, g);
  s_lastVerdict = v;
  switch (v) {
    case V_PASS: s_passed++; return MG_PASS;
    case V_DROP_SID: s_dropSid++; break;
    case V_DROP_SLICE: s_dropSlice++; break;
    default: s_dropOther++; break;
  }
  return MG_DROP;
}

void meshgwDhcpAfterT(void *arg, struct udp_pcb *pcb, const MgDhcpMsg &m) {
  if (s_role != MG_GW) return;
  int nd = dhcpKeepNode(arg, pcb, m.mac, nullptr);
  switch (m.raw) {
    case 1:   // DISCOVER: the server made an offer
      if (nd == 1) trSet(m.mac, TR_OFFER);
      break;
    case 3:   // REQUEST: still listed = ACKed; a NAK frees the node
      if (nd == 1) {
        s_acks++;
        s_lastAck = true;
        trSet(m.mac, TR_ACK);
      } else if (nd == 0) {
        s_naks++;
        s_lastNak = true;
        trDrop(m.mac);
      }
      break;
    case 4:
    case 7: trDrop(m.mac); break;
    default: break;
  }
}

// SWEEP (every 5 s): OFFERs nobody took for 60 s are purged; gone nodes are untracked.
static void mgSweepT() {
  void *arg;
  struct udp_pcb *pcb;
  if (!clientsDhcpServerT(CIF_HALOW, &arg, &pcb)) {
    s_nodes = -1;
    if (s_role == MG_GW && clientsDhcpServerUnrecognisedT(netUplinkNetif(WAN_HALOW))) {   // spec 9.5
      s_layoutOk = false;
      s_layoutSeen = true;
    }
    return;
  }
  s_layoutOk = true;
  s_layoutSeen = true;
  uint32_t now = millis();
  int offers = 0;
  if (s_p)
    for (MgTrack &t : s_p->track) {
      if (!t.st) continue;
      int nd = dhcpKeepNode(arg, pcb, t.mac, nullptr);
      if (nd == 0) {
        t.st = TR_FREE;
        continue;
      }
      if (nd == 1 && t.st == TR_OFFER && now - t.atMs >= OFFER_SWEEP_MS) {
        if (dhcpKeepPurge(arg, pcb, t.mac)) s_swept++;
        t.st = TR_FREE;
        continue;
      }
      if (t.st == TR_OFFER) offers++;
    }
  s_offers = offers;
  s_nodes = dhcpKeepNodes(arg, pcb);
}

static void mgCountT() {
  uint32_t c = 0;
  for (struct udp_pcb *p = udp_pcbs; p; p = p->next) c++;
  s_udpPcbs = c;
  s_udpCounted = true;
}

// A 300 B BOOTREQUEST as a client would send it, for `mesh inject`.
static struct pbuf *mgBuildT(const MgInj &j) {
  struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, 300, PBUF_RAM);   // PBUF_RAM: one contiguous buffer
  if (!p) return nullptr;
  uint8_t *b = (uint8_t *)p->payload;
  memset(b, 0, 300);
  b[0] = 1;   // BOOTREQUEST
  b[1] = 1;   // Ethernet
  b[2] = 6;
  uint32_t xid = esp_random();
  memcpy(b + 4, &xid, 4);
  b[10] = 0x80;   // flags: broadcast
  uint8_t k = j.kind;
  if (k == IK_RENEW || k == IK_REBIND || k == IK_RELEASE || k == IK_INFORM) memcpy(b + 12, &j.ip, 4);   // ciaddr
  memcpy(b + 28, j.mac, 6);
  b[236] = 99;
  b[237] = 130;
  b[238] = 83;
  b[239] = 99;
  size_t o = 240;
  b[o++] = 53;
  b[o++] = 1;
  b[o++] = kInjOpt53[k];
  if ((k == IK_DISCOVER && j.ip) || k == IK_REQUEST || k == IK_REBOOT || k == IK_DECLINE) {
    b[o++] = 50;
    b[o++] = 4;
    memcpy(b + o, &j.ip, 4);
    o += 4;
  }
  if (j.sid && (k == IK_DISCOVER || k == IK_REQUEST || k == IK_DECLINE || k == IK_RELEASE)) {
    b[o++] = 54;
    b[o++] = 4;
    memcpy(b + o, &j.sid, 4);
    o += 4;
  }
  b[o] = 255;
  return p;
}

static void mgInjectT() {
  if (!s_p || !s_injBusy || s_injDone) return;
  MgInj &j = s_p->inj;
  j.err = 0;
  j.verdict = V_PASS;
  j.purged = j.ack = j.nak = false;
  j.before = j.after = 0;
  j.nodes = -1;
  void *arg;
  struct udp_pcb *pcb;
  if (!clientsDhcpServerT(CIF_HALOW, &arg, &pcb)) {
    j.err = 1;
  } else {
    uint32_t ip = 0;
    if (dhcpKeepNode(arg, pcb, j.mac, &ip) == 1) j.before = ip;
    struct pbuf *p = mgBuildT(j);
    if (!p) {
      j.err = 2;
    } else {
      s_lastVerdict = V_PASS;
      s_lastPurged = s_lastAck = s_lastNak = false;
      if (!clientsDhcpInjectT(CIF_HALOW, p)) {   // frees p
        j.err = 1;
      } else {
        j.verdict = s_lastVerdict;
        j.purged = s_lastPurged;
        j.ack = s_lastAck;
        j.nak = s_lastNak;
        ip = 0;
        if (dhcpKeepNode(arg, pcb, j.mac, &ip) == 1) j.after = ip;
        j.nodes = dhcpKeepNodes(arg, pcb);
      }
    }
  }
  s_injDone = true;
}

static void lsAdd(const uint8_t *mac, uint32_t ip, void *ctx) {
  MgPs *p = (MgPs *)ctx;
  if (p->nLeases >= LEASES_MAX) return;
  MgLease &l = p->leases[p->nLeases++];
  memcpy(l.mac, mac, 6);
  l.ip = ip;
  MgTrack *t = trFind(mac);
  l.st = t ? t->st : (uint8_t)TR_FREE;
  l.ageS = t ? (int32_t)((millis() - t->atMs) / 1000) : -1;
}

static void mgLeasesT() {
  if (!s_p || !s_lsBusy || s_lsDone) return;
  s_p->nLeases = 0;
  void *arg;
  struct udp_pcb *pcb;
  if (!clientsDhcpServerT(CIF_HALOW, &arg, &pcb) || dhcpKeepEachNode(arg, pcb, lsAdd, s_p) < 0) s_p->nLeases = -1;
  s_lsDone = true;
}

// Announcement input: from our HaLow netif and port only, 16-300 B; our own echo is counted
// and dropped; the rest is copied into the ring for the loop to parse.
static void mgRecvT(void *, struct udp_pcb *, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
  struct netif *in = ip_current_input_netif();
  struct netif *n = s_nif;
  uint32_t src = addr && IP_IS_V4(addr) ? ip4_addr_get_u32(ip_2_ip4(addr)) : 0;
  if (!s_p || !n || in != n || port != MESHGW_PORT || !src || p->tot_len < ANN_MIN || p->tot_len > ANN_MAX) {
    s_badT++;
  } else if (src == ip4_addr_get_u32(netif_ip4_addr(n))) {
    s_self++;
  } else {
    portENTER_CRITICAL(&s_mgRxMux);
    uint8_t h = s_rxHead, next = (uint8_t)((h + 1) % RX_RING);
    bool full = next == s_rxTail;
    portEXIT_CRITICAL(&s_mgRxMux);
    if (full) {
      s_rxDrop++;
    } else {   // the consumer never touches slot h until head moves past it
      MgRx &r = s_p->rx[h];
      r.src = src;
      r.len = pbuf_copy_partial(p, r.data, ANN_MAX, 0);
      portENTER_CRITICAL(&s_mgRxMux);
      s_rxHead = next;
      portEXIT_CRITICAL(&s_mgRxMux);
    }
  }
  pbuf_free(p);
}

// OPEN: the UDP MESHGW_PORT PCB on the HaLow netif; retried on every OPEN until it works.
static void mgOpenT() {
  struct netif *n = s_nif;
  if (!n || s_pcb || !s_p) return;
  struct udp_pcb *pcb = udp_new_ip_type(IPADDR_TYPE_V4);
  if (!pcb) {
    s_openFails++;
    return;
  }
  if (udp_bind(pcb, IP4_ADDR_ANY, MESHGW_PORT) != ERR_OK) {
    udp_remove(pcb);
    s_openFails++;
    return;
  }
  udp_bind_netif(pcb, n);   // input from this netif only
  udp_recv(pcb, mgRecvT, nullptr);
  s_pcb = pcb;
  s_pcbOpen = true;
}

// ANNOUNCE: broadcast the datagram the loop built (gateway).
static void mgSendT() {
  if (!s_txBusy) return;
  struct netif *n = s_nif;
  if (!s_pcb || !n || !s_p || !s_p->txLen) {
    s_txErr++;
    s_txBusy = false;
    return;
  }
  struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, s_p->txLen, PBUF_RAM);
  if (!p) {
    s_txErr++;
    s_txBusy = false;
    return;
  }
  memcpy(p->payload, s_p->tx, s_p->txLen);
  err_t e = udp_sendto_if(s_pcb, p, IP_ADDR_BROADCAST, MESHGW_PORT, n);   // IP_SOF_BROADCAST is 0
  pbuf_free(p);
  if (e == ERR_OK) s_tx++;
  else s_txErr++;
  s_txBusy = false;
}

// ---------------------------------------------------------------------------------
// tcpip thread: applying the selection (point)
// ---------------------------------------------------------------------------------

static_assert(LWIP_NETIF_EXT_STATUS_CALLBACK == 1, "the point needs lwIP's netif ext callback");

// dhcp_handle_ack has just installed the leasing gateway's DNS (with one uplink the dns_setserver
// wrap passes it): put the mesh servers back (netUpstreamDnsT includes the mesh step).
static void mgDnsReassertT() {
  for (uint8_t i = 0; i < 2; i++) {
    uint32_t want = (uint32_t)netUpstreamDnsT(i);
    const ip_addr_t *cur = dns_getserver(i);
    uint32_t have = cur && IP_IS_V4(cur) ? ip4_addr_get_u32(ip_2_ip4(cur)) : 0;
    if (!want || want == have) continue;
    ip_addr_t v;
    ip_addr_set_ip4_u32(&v, want);
    IP_SET_TYPE(&v, IPADDR_TYPE_V4);
    g_ulOwn = true;   // our own call in tcpip: the wrap passes it unrecorded
    dns_setserver(i, &v);
    g_ulOwn = false;
    s_dnsReasserts++;
  }
}

static void mgExtCbT(struct netif *n, netif_nsc_reason_t r, const netif_ext_callback_args_t *a);

// applyRoutingCb step 0, the ext callback and the APPLY bit. While a gateway is selected the
// HaLow netif's gateway is that gateway (never an off-link next hop); after a release the DHCP
// gateway (else the static one, else the one seen before the override) comes back once. An
// inert point never touches the gateway.
void meshgwApplyGwT() {
  if (s_role != MG_POINT) return;
  struct netif *n = netUplinkNetif(WAN_HALOW);
  if (!n) return;
  s_nif = n;
  if (!s_extAdded) {
    netif_add_ext_callback(&s_extCb, mgExtCbT);
    s_extAdded = true;
  }
  struct dhcp *d = netif_dhcp_data(n);
  bool leased = d && dhcp_supplied_address(n);
  s_leaseFrom = leased && IP_IS_V4(&d->server_ip_addr) ? ip4_addr_get_u32(ip_2_ip4(&d->server_ip_addr)) : 0;
  uint32_t me = netif_is_up(n) ? ip4_addr_get_u32(netif_ip4_addr(n)) : 0;
  uint32_t m = ip4_addr_get_u32(netif_ip4_netmask(n));
  uint32_t gw = ip4_addr_get_u32(netif_ip4_gw(n));
  s_curMask = me ? m : 0;
  s_curIp = me;
  s_curGw = me ? gw : 0;
  if (!me) return;
  if (!s_overriding) s_preGw = gw;
  uint32_t sel = s_selIp, want;
  if (sel && sel != me && (sel & m) == (me & m)) {
    want = sel;
  } else if (s_overriding) {   // released (or the selection went off-link): restore once
    want = leased ? ip4_addr_get_u32(&d->offered_gw_addr) : 0;
    if (!want) want = s_staticGw ? s_staticGw : s_preGw;
  } else {
    return;   // inert: never touch the gateway
  }
  if (want && want != gw) {
    if (sel && s_appliedGen == s_selGen) s_reasserts++;   // same selection, moved by someone else
    ip4_addr_t a;
    ip4_addr_set_u32(&a, want);
    s_ownSet = true;
    netif_set_gw(n, &a);
    s_ownSet = false;
    s_curGw = want;
  }
  s_overriding = sel && want == sel;
  s_appliedGen = s_selGen;
}

// The HaLow netif's address, netmask or gateway changed (dhcp_bind after every ACK, a foreign
// netif_set_gw, the link). Re-applies at once in tcpip; from another task the loop schedules a
// routing pass instead.
static void mgExtCbT(struct netif *n, netif_nsc_reason_t r, const netif_ext_callback_args_t *a) {
  if (!n || n != s_nif || s_ownSet || s_role != MG_POINT) return;
  if (!(r & (LWIP_NSC_IPV4_ADDRESS_CHANGED | LWIP_NSC_IPV4_GATEWAY_CHANGED | LWIP_NSC_IPV4_SETTINGS_CHANGED))) return;
  if ((r & LWIP_NSC_IPV4_ADDRESS_CHANGED) && a && a->ipv4_changed.old_address &&
      !ip_addr_isany(a->ipv4_changed.old_address))
    s_addrChanges++;   // old_address is valid only with ADDRESS_CHANGED
  uint32_t sel = s_selIp;
  if (sel && ip4_addr_get_u32(netif_ip4_gw(n)) != sel) s_gwOverwrites++;
  if (!ulInTcpip()) {
    s_applyDirty = true;
    return;
  }
  meshgwApplyGwT();
  if (sel && g_ulActiveIdx == wanIdx(WAN_HALOW)) mgDnsReassertT();
}

bool meshgwSelChangedT() {
  uint32_t g = s_selGen;
  if (g == s_selGenSeenT) return false;
  s_selGenSeenT = g;
  return true;
}

uint32_t meshgwDns(uint8_t idx) {
  if (s_role != MG_POINT || !s_selIp || idx > 1) return 0;
  return s_dnsIp[idx];
}

bool meshgwPointActive() { return s_role == MG_POINT && s_selIp != 0; }

const char *meshgwSelectedName() { return s_role == MG_POINT && s_selIp ? s_selName : ""; }

// POKE_GW: a foreign gateway write (without s_ownSet), as another component would make it.
static void mgPokeT() {
  struct netif *n = s_nif;
  uint32_t ip = s_pokeIp;
  if (!n || !ip || !netif_is_up(n)) {
    s_cmdRes = 1;
  } else {
    ip4_addr_t a;
    ip4_addr_set_u32(&a, ip);
    netif_set_gw(n, &a);   // the ext callback undoes it while a gateway is selected
    s_cmdRes = 0;
  }
  s_cmdDone = true;
}

// dhcp_renew() failed below lwIP (the HaLow driver refused the frame or had no buffer): with
// ARP queueing an unresolved address queues instead, so this is the mesh path, not the server.
static bool renewRefused(err_t e) { return e == ERR_BUF || e == ERR_MEM || e == ERR_IF || e == ERR_WOULDBLOCK; }

// tcpip timer: try the refused renew again, every RENEW_RETRY_MS up to RENEW_TRIES times; another
// PREQ every 3 s meanwhile (the loop rate-limits them).
static void mgRenewRetryT(void *) {
  if (!s_renewPending) return;
  struct netif *n = s_nif;
  if (!n || !netif_is_up(n) || !dhcp_supplied_address(n)) {   // the lease went another way meanwhile
    s_renewPending = false;
    return;
  }
  err_t e = dhcp_renew(n);
  s_renewErr = (int8_t)e;
  if (e == ERR_OK) {
    s_renewPending = false;
    s_renewRetried++;
    return;
  }
  if (!renewRefused(e) || ++s_renewTry >= RENEW_TRIES) {
    s_renewPending = false;
    s_renewGaveUp++;
    return;
  }
  if (s_renewTry % 6 == 0) s_pathWant = PW_RENEW;
  sys_timeout(RENEW_RETRY_MS, mgRenewRetryT, nullptr);
}

// RENEW: a DHCP renew of the HaLow lease (unicast to the leasing server).
static void mgRenewT() {
  struct netif *n = s_nif;
  if (!n || !netif_is_up(n)) {
    s_cmdRes = 1;
  } else if (!dhcp_supplied_address(n)) {
    s_cmdRes = 2;
  } else if (s_renewPending) {
    s_cmdRes = 5;
  } else {
    err_t e = dhcp_renew(n);
    s_renewErr = (int8_t)e;
    if (e == ERR_OK) {
      s_cmdRes = 0;
    } else if (renewRefused(e)) {
      s_renewPending = true;
      s_renewTry = 0;
      s_pathWant = PW_RENEW;
      sys_timeout(RENEW_RETRY_MS, mgRenewRetryT, nullptr);
      s_cmdRes = 4;
    } else {
      s_cmdRes = 3;
    }
  }
  s_cmdDone = true;
}

extern "C" void meshgwTickT(void *) {
  __atomic_store_n(&s_posted, false, __ATOMIC_SEQ_CST);
  uint32_t w = __atomic_exchange_n(&s_want, 0, __ATOMIC_SEQ_CST);
  if (!g_tcpipTask) g_tcpipTask = xTaskGetCurrentTaskHandle();   // as applyRoutingCb does
  struct netif *n = netUplinkNetif(WAN_HALOW);                  // the HaLow netif in every role
  uint32_t ip = 0, m = 0, gw = 0, from = 0;
  if (n && netif_is_up(n)) {
    ip = ip4_addr_get_u32(netif_ip4_addr(n));
    m = ip4_addr_get_u32(netif_ip4_netmask(n));
    gw = ip4_addr_get_u32(netif_ip4_gw(n));
    struct dhcp *d = netif_dhcp_data(n);
    if (s_role == MG_POINT && d && dhcp_supplied_address(n) && IP_IS_V4(&d->server_ip_addr))
      from = ip4_addr_get_u32(ip_2_ip4(&d->server_ip_addr));
  }
  if (n && !s_haveMac && n->hwaddr_len == 6) {
    memcpy(s_mac, n->hwaddr, 6);
    s_haveMac = true;   // after the bytes
  }
  s_nif = n;   // both roles, every tick
  s_curMask = ip ? m : 0;
  s_curIp = ip;
  s_curGw = ip ? gw : 0;
  s_leaseFrom = from;
  if (w & W_OPEN) mgOpenT();
  if (w & W_ANNOUNCE) mgSendT();
  if (w & W_SWEEP) mgSweepT();
  if (w & W_COUNT) mgCountT();
  if (w & W_INJECT) mgInjectT();
  if (w & W_LEASES) mgLeasesT();
  if (w & W_POKE_GW) mgPokeT();
  if (w & W_RENEW) mgRenewT();
  if (w & W_APPLY) meshgwApplyGwT();
}

// ---------------------------------------------------------------------------------
// Loop task
// ---------------------------------------------------------------------------------

void meshgwBegin(bool halowStarted) {
  s_secMs = millis() - 1000;   // the first 1 s run on the first pass
  bool gw = configMeshGwNumbered(cfg), pt = configMeshPointFollows(cfg);
  if (!gw && !pt) return;
  if (!halowStarted) {
    logf("mesh: HaLow did not start; several-gateway features off");
    return;
  }
  s_role = gw ? MG_GW : MG_POINT;
  s_beginMs = millis();
  s_gapMs = 0;   // the first announcement as soon as the PCB is open and the address is known
  if (gw) configMeshSlice(cfg.halow.meshGwId, s_shareLo, s_shareHi);
  const UlAddr &ua = cfg.ul.ifs[wanIdx(WAN_HALOW)];
  s_staticGw = !gw && !ua.dhcp ? ua.gw : 0;   // the restore target of a point with a static address
  // PSRAM first, as the uplink engine; no internal fallback when PSRAM exists but is full
  s_p = (MgPs *)(psramFound() ? heap_caps_calloc(1, sizeof(MgPs), MALLOC_CAP_SPIRAM) : calloc(1, sizeof(MgPs)));
  if (!s_p) {
    s_oom = true;
    logf("mesh: out of memory; announcements and gateway choice off");
  }
  if (gw)
    logf("mesh: numbered gateway %u, pool share .%u-.%u, DHCP filter on", (unsigned)cfg.halow.meshGwId,
         (unsigned)s_shareLo, (unsigned)s_shareHi);
  else
    logf("mesh: mesh point following the numbered gateways (selection %s)",
         cfg.halow.meshSelect == MESH_SEL_AUTO ? "auto" : ("prefers gateway " + String(cfg.halow.meshSelect)).c_str());
}

static void foreignText(uint32_t ip, char *b, size_t n) {
  char a[16];
  ipStr(ip, a);
  snprintf(b, n,
           "a DHCP server at %s answers on the mesh but does not announce itself (a gateway without a number, "
           "older firmware or another router)",
           a);
}

static void mgForeignEval(uint32_t now) {
  uint32_t fip = s_foreignIp, fat = s_foreignAtMs;
  bool act = fip && fat != s_fgnClearedAt && now - fat < FOREIGN_WIN_MS;
  if (act && (!s_fgnActive || fip != s_fgnShownIp)) {
    s_fgnActive = true;
    s_fgnSinceMs = now;
    s_fgnShownIp = fip;
    char t[200];
    foreignText(fip, t, sizeof(t));
    logf("mesh: conflict: %s", t);
  } else if (!act && s_fgnActive) {
    s_fgnActive = false;
    logf("mesh: conflict cleared (foreign_dhcp)");
  }
}

// ---------------------------------------------------------------------------------
// Loop task: announcements, the gateway table, conflicts, test faults
// ---------------------------------------------------------------------------------

static uint32_t failMs() { return (uint32_t)cfg.halow.failS * 1000; }
static bool mgFresh(const MgGw &e, uint32_t now) { return now - e.seenMs < failMs(); }
static const char *inetWord(uint8_t v) { return v == 1 ? "yes" : v == 0 ? "no" : "unknown"; }
static uint8_t prefixLen(uint32_t maskLwip) { return (uint8_t)__builtin_popcount(maskLwip); }

// An entry leaves the table (eviction, or the stalest makes room): its active conflicts end
// with their "cleared" line, so every raise log has its clear log.
static void gwDrop(MgGw &e) {
  for (int k = 0; k < CK_N; k++)
    if (e.conf & (1 << k)) logf("mesh: conflict cleared (%s)", kConfKind[k]);
  e.conf = 0;
  e.used = false;
}

static bool jInt(const cJSON *v, long lo, long hi, long &out) {   // a whole JSON number inside [lo, hi]
  if (!cJSON_IsNumber(v)) return false;
  double d = v->valuedouble;
  if (!(d >= lo && d <= hi)) return false;   // range first: a huge double does not fit a long
  if (d != (double)(long)d) return false;
  out = (long)d;
  return true;
}

// The datagram to announce (gateway). The `id`, `ip` and `slice` faults change only those fields.
static void mgBuild(uint32_t now) {
  uint8_t id = s_fMode == MF_ID ? (uint8_t)s_fA : cfg.halow.meshGwId;
  uint32_t ip = s_fMode == MF_IP ? s_fA : s_curIp;
  unsigned lo = s_fMode == MF_SLICE ? s_fA : cfg.halow.lan.dhcpStart[3];
  unsigned hi = s_fMode == MF_SLICE ? s_fB : cfg.halow.lan.dhcpEnd[3];
  char ib[16], mb[18];
  ipStr(ip, ib);
  macStr(s_mac, mb);
  const char *in = s_inet == 1 ? "1" : s_inet == 0 ? "0" : "null";
  // the hostname is [A-Za-z0-9-], at most 31 characters (validation): no escaping needed
  int len = snprintf(s_p->tx, sizeof(s_p->tx),
                     "{\"v\":1,\"t\":\"gw\",\"s\":\"%s\",\"id\":%u,\"ip\":\"%s\",\"mac\":\"%s\",\"n\":%u,\"sl\":[%u,%u],"
                     "\"pr\":%u,\"in\":%s,\"up\":%lu,\"q\":%u}",
                     cfg.sys.hostname, (unsigned)id, ib, mb, (unsigned)prefixLen(s_curMask), lo, hi,
                     (unsigned)cfg.halow.meshPrio, in, (unsigned long)(now / 1000), (unsigned)s_seq);
  s_p->txLen = len > 0 && len <= ANN_MAX ? (uint16_t)len : 0;
}

// Send timing (gateway, every pass): every 5-5.5 s, or at once (>= 1 s apart) after a change, then
// twice more 1 s apart (ANN_BURST); a newer change restarts the burst.
static void mgAnnounce(uint32_t now) {
  if (s_role != MG_GW || !s_p || !s_pcbOpen || !s_haveMac || s_txBusy || s_fMode == MF_SILENT) return;
  if (!s_curIp) return;
  uint32_t since = now - s_lastTxMs;
  if (since < s_gapMs && !(s_annNow && since >= ANN_NOW_GAP_MS)) return;
  mgBuild(now);
  if (!s_p->txLen) return;
  s_seq++;
  s_gapMs = ANN_GAP_MS + esp_random() % ANN_JITTER_MS;
  if (s_annNow) {
    if (!s_annBurst) s_annBurst = ANN_BURST;
    s_annNow = --s_annBurst > 0;   // the next one of the burst 1 s from now
  }
  s_lastTxMs = now;
  s_txBusy = true;   // after the buffer
  mgWant(W_ANNOUNCE);
  mgPost(now);
}

static MgGw *gwFind(const uint8_t *mac) {
  for (MgGw &e : s_p->gws)
    if (e.used && !memcmp(e.mac, mac, 6)) return &e;
  return nullptr;
}

static void badAnn(uint32_t src, uint32_t now) {
  s_badL++;
  if (s_badLogged && now - s_badLogMs < BAD_LOG_MS) return;
  s_badLogged = true;
  s_badLogMs = now;
  char a[16];
  ipStr(src, a);
  logf("mesh: ignored a malformed announcement from %s", a);
}

// One datagram from the ring: accepted announcements update the table (keyed by MAC).
static void mgParse(const MgRx &r, uint32_t now) {
  cJSON *j = cJSON_ParseWithLength((const char *)r.data, r.len);
  if (!j) {
    badAnn(r.src, now);
    return;
  }
  const cJSON *t = cJSON_GetObjectItemCaseSensitive(j, "t");
  if (cJSON_IsString(t) && !strcmp(t->valuestring, "sol")) {   // reserved: ignored, not bad
    cJSON_Delete(j);
    return;
  }
  long v = 0, id = 0, n = 0, lo = 0, hi = 0, pr = 0, in = 2, q = -1;
  uint8_t mac[6];
  IPAddress ip;
  char name[33] = "";
  const cJSON *ipj = cJSON_GetObjectItemCaseSensitive(j, "ip"), *macj = cJSON_GetObjectItemCaseSensitive(j, "mac");
  const cJSON *sl = cJSON_GetObjectItemCaseSensitive(j, "sl"), *inj = cJSON_GetObjectItemCaseSensitive(j, "in");
  const cJSON *up = cJSON_GetObjectItemCaseSensitive(j, "up"), *qj = cJSON_GetObjectItemCaseSensitive(j, "q");
  const cJSON *s = cJSON_GetObjectItemCaseSensitive(j, "s");
  bool ok = jInt(cJSON_GetObjectItemCaseSensitive(j, "v"), 1, 1, v) && cJSON_IsString(t) && !strcmp(t->valuestring, "gw") &&
            jInt(cJSON_GetObjectItemCaseSensitive(j, "id"), 1, 4, id) && cJSON_IsString(ipj) &&
            ip.fromString(ipj->valuestring) && (uint32_t)ip != 0 && cJSON_IsString(macj) &&
            configParseMac(macj->valuestring, mac) && jInt(cJSON_GetObjectItemCaseSensitive(j, "n"), 0, 32, n) &&
            cJSON_IsArray(sl) && cJSON_GetArraySize(sl) == 2 && jInt(cJSON_GetArrayItem(sl, 0), 1, 254, lo) &&
            jInt(cJSON_GetArrayItem(sl, 1), 1, 254, hi) && lo <= hi &&
            jInt(cJSON_GetObjectItemCaseSensitive(j, "pr"), 1, 9, pr) &&
            (!inj || cJSON_IsNull(inj) || jInt(inj, 0, 1, in)) && cJSON_IsNumber(up) && up->valuedouble >= 0 &&
            (!qj || jInt(qj, 0, 65535, q)) && cJSON_IsString(s) &&
            clientsSanitizeName(s->valuestring, strlen(s->valuestring), name, sizeof(name)) > 0;
  double upD = ok ? up->valuedouble : 0;
  cJSON_Delete(j);
  if (!ok) {
    badAnn(r.src, now);
    return;
  }
  if (s_fMode == MF_IGNORE && (long)s_fA == id) return;   // as if never heard
  s_rxOk++;
  if (!s_firstAnnMs) s_firstAnnMs = now ? now : 1;
  MgGw *e = gwFind(mac);
  bool isNew = !e;
  if (!e)
    for (MgGw &x : s_p->gws)
      if (!x.used) { e = &x; break; }
  if (!e) {   // full: the stalest makes room
    for (MgGw &x : s_p->gws)
      if (!e || (int32_t)(x.seenMs - e->seenMs) < 0) e = &x;
  }
  if (isNew) {
    if (e->used) gwDrop(*e);
    memset(e, 0, sizeof(*e));
    e->used = true;
    memcpy(e->mac, mac, 6);
    e->firstMs = now;
    e->winStartMs = now;
  }
  // the selected gateway: a restart or a return after silence lost its mesh path to us
  bool selE = s_role == MG_POINT && s_selIp && !memcmp(e->mac, s_selMac, 6);
  uint32_t upS = upD > 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)upD;
  if (e->haveUp && (uint64_t)upS + 10 < e->upS) {
    e->reboots++;
    if (selE) {
      s_pathWant = PW_RESTART;
      s_gwRestartMs = now ? now : 1;
      s_repeerFails = 0;   // checks that failed while it was down do not count
    }
  }
  e->upS = upS;
  e->haveUp = true;
  if (now - e->winStartMs >= LOSS_WIN_MS) {   // a new loss window
    e->winStartMs = now;
    e->winRx = e->winLost = 0;
  }
  if (q >= 0) {
    if (e->haveQ) {
      uint16_t gap = (uint16_t)((uint16_t)q - e->lastQ);
      if (gap > 0 && gap < 100) {
        e->lost += gap - 1u;
        e->winLost += gap - 1u;
      }   // gap >= 100: resync
    }
    e->lastQ = (uint16_t)q;
    e->haveQ = true;
  }
  e->rx++;
  e->winRx++;
  e->lossPct = (uint8_t)(e->winLost * 100 / (e->winRx + e->winLost));
  e->id = (uint8_t)id;
  e->prio = (uint8_t)pr;
  e->inet = (uint8_t)in;
  e->ip = (uint32_t)ip;
  e->src = r.src;
  e->poolLo = (uint8_t)lo;
  e->poolHi = (uint8_t)hi;
  e->n = (uint8_t)n;
  strlcpy(e->name, name, sizeof(e->name));
  e->seenMs = now;
  char ib[16];
  ipStr(e->ip, ib);
  if (isNew) {
    logf("mesh: gateway %u (%s, %s) heard, internet %s", (unsigned)e->id, e->name, ib, inetWord(e->inet));
  } else if (e->staleLogged) {
    e->staleLogged = false;
    logf("mesh: gateway %u (%s) heard again", (unsigned)e->id, e->name);
    if (selE && s_pathWant == PW_NONE) s_pathWant = PW_HEARD;
  }
}

static int mgDrain(uint32_t now) {   // the number of datagrams parsed
  int i = 0;
  for (; i < RX_RING; i++) {   // bounded by the ring size; the producer may keep adding
    portENTER_CRITICAL(&s_mgRxMux);
    uint8_t t = s_rxTail;
    bool avail = t != s_rxHead;
    portEXIT_CRITICAL(&s_mgRxMux);
    if (!avail) break;
    mgParse(s_p->rx[t], now);
    portENTER_CRITICAL(&s_mgRxMux);
    s_rxTail = (uint8_t)((t + 1) % RX_RING);
    portEXIT_CRITICAL(&s_mgRxMux);
  }
  return i;
}

// Freshness logs and eviction (every 1 s run). The stale log comes first, and eviction waits
// until every conflict of the entry has run its course (last evidence at seenMs + fail_s,
// cleared fail_s later), so a large halow.fail_s keeps both the log and the conflict lifetime.
static void mgAge(uint32_t now) {
  uint32_t ev = 2 * failMs() + 1000;
  if (ev < EVICT_MS) ev = EVICT_MS;
  for (MgGw &e : s_p->gws) {
    if (!e.used) continue;
    if (!mgFresh(e, now) && !e.staleLogged) {
      e.staleLogged = true;
      logf("mesh: gateway %u (%s) not heard for %u s", (unsigned)e.id, e.name, (unsigned)((now - e.seenMs) / 1000));
    }
    if (now - e.seenMs >= ev) gwDrop(e);
  }
}

// Own /24 (host order): the configured HaLow LAN on a gateway, the current address on a point.
static bool ownNet(uint32_t &ipL, uint32_t &netH) {
  ipL = s_role == MG_GW ? (uint32_t)cfg.halow.lan.ip : s_curIp;
  netH = lwip_ntohl(ipL) & 0xFFFFFF00;
  return ipL != 0;
}

static void confText(const MgGw &e, uint8_t k, char *b, size_t n) {
  char ib[16];
  ipStr(e.ip, ib);
  switch (k) {
    case CK_ID:
      snprintf(b, n, "gateway number %u is also announced by %s (%s); give every gateway its own number", (unsigned)e.id,
               e.name, ib);
      break;
    case CK_IP:
      snprintf(b, n, "gateway %u (%s) announces %s, which does not match its number or is used by another unit",
               (unsigned)e.id, e.name, ib);
      break;
    case CK_SUBNET: {
      uint32_t ipL, netH;
      if (!ownNet(ipL, netH)) netH = lwip_ntohl(e.src) & 0xFFFFFF00;
      char nb[16];
      ipStr(lwip_htonl(netH), nb);
      snprintf(b, n, "gateway %u (%s, %s) is not in this mesh's subnet %s/24", (unsigned)e.id, e.name, ib, nb);
      break;
    }
    default:
      snprintf(b, n,
               "gateway %u (%s) hands out .%u-.%u, which overlaps another gateway's pool or lies outside gateway %u's share",
               (unsigned)e.id, e.name, (unsigned)e.poolLo, (unsigned)e.poolHi, (unsigned)e.id);
      break;
  }
}

static void unannouncedText(uint32_t ip, char *b, size_t n) {
  char a[16];
  ipStr(ip, a);
  snprintf(b, n, "leased from %s, which does not announce itself (gateway number 0 or older firmware)", a);
}

// The conflict rules over the fresh entries and our own config (every 1 s run). Evidence is
// refreshed while a rule holds; a conflict stays active until fail_s after its last evidence.
static void mgConflicts(uint32_t now) {
  uint32_t ownIp, ownNetH;
  bool haveOwn = ownNet(ownIp, ownNetH);
  bool gw = s_role == MG_GW;
  unsigned pLo = cfg.halow.lan.dhcpStart[3], pHi = cfg.halow.lan.dhcpEnd[3];
  uint32_t ev = now ? now : 1;
  for (int i = 0; i < GW_MAX; i++) {
    MgGw &e = s_p->gws[i];
    if (!e.used || !mgFresh(e, now)) continue;
    uint8_t bits = 0;
    if (gw && e.id == cfg.halow.meshGwId) bits |= 1 << CK_ID;
    if (e.ip != e.src || (haveOwn && e.ip == ownIp) || (lwip_ntohl(e.ip) & 0xFF) != e.id) bits |= 1 << CK_IP;
    if (e.n != 24 || (haveOwn && (lwip_ntohl(e.ip) & 0xFFFFFF00) != ownNetH)) bits |= 1 << CK_SUBNET;
    uint8_t sLo, sHi;
    configMeshSlice(e.id, sLo, sHi);
    if (e.poolLo < sLo || e.poolHi > sHi || (gw && e.poolLo <= pHi && pLo <= e.poolHi)) bits |= 1 << CK_SLICE;
    for (int k = 0; k < GW_MAX; k++) {
      const MgGw &o = s_p->gws[k];
      if (k == i || !o.used || !mgFresh(o, now)) continue;
      if (o.id == e.id) bits |= 1 << CK_ID;   // different MACs: the table is keyed by MAC
      if (o.ip == e.ip) bits |= 1 << CK_IP;
      if (e.poolLo <= o.poolHi && o.poolLo <= e.poolHi) bits |= 1 << CK_SLICE;
    }
    for (int k = 0; k < CK_N; k++)
      if (bits & (1 << k)) e.confEvidMs[k] = ev;
  }
  uint32_t fm = failMs();
  for (MgGw &e : s_p->gws) {
    if (!e.used) continue;
    for (int k = 0; k < CK_N; k++) {
      bool act = e.confEvidMs[k] && now - e.confEvidMs[k] < fm;
      uint8_t bit = 1 << k;
      if (act && !(e.conf & bit)) {
        e.conf |= bit;
        e.confSinceMs[k] = now;
        char t[200];
        confText(e, k, t, sizeof(t));
        logf("mesh: conflict: %s", t);
      } else if (!act && (e.conf & bit)) {
        e.conf &= ~bit;
        e.confEvidMs[k] = 0;
        logf("mesh: conflict cleared (%s)", kConfKind[k]);
      }
    }
  }
  if (gw) {   // the announced addresses the DHCP filter does not count as foreign
    int n = 0;
    for (const MgGw &e : s_p->gws)
      if (e.used && mgFresh(e, now) && n < 4) s_knownIp[n++] = e.ip;
    while (n < 4) s_knownIp[n++] = 0;
    return;
  }
  // point: leased from a server no fresh gateway announces (the announced ip, not the source)
  uint32_t lf = s_leaseFrom;
  bool anyFresh = false, match = false;
  for (const MgGw &e : s_p->gws) {
    if (!e.used || !mgFresh(e, now)) continue;
    anyFresh = true;
    if (e.ip == lf) match = true;
  }
  if (lf && anyFresh && !match) {
    s_unaEvidMs = ev;
    s_unaIp = lf;
  }
  bool act = s_unaEvidMs && now - s_unaEvidMs < fm;
  if (act && !s_unaActive) {
    s_unaActive = true;
    s_unaSinceMs = now;
    char t[200];
    unannouncedText(s_unaIp, t, sizeof(t));
    logf("mesh: conflict: %s", t);
  } else if (!act && s_unaActive) {
    s_unaActive = false;
    s_unaEvidMs = 0;
    logf("mesh: conflict cleared (unannounced)");
  }
}

static bool annField(uint8_t f) { return f == MF_ID || f == MF_IP || f == MF_SLICE || f == MF_SILENT; }

// The gateway's internet flag (gateway, loop, every 1 s run; also right after a fault changes).
// First match: the `inet` fault; no WAN link; the internet probe not running (off, or no probe
// round can run); then F2's verdict over every present uplink (any healthy one is enough, so a
// failover between uplinks does not announce a transient "no"; still checking = unknown).
static void mgInetEval() {
  if (s_role != MG_GW) return;
  uint8_t v;
  const char *why;
  if (s_fMode == MF_INET) { v = 0; why = "fault"; }
  else if (!netWanUp()) { v = 0; why = "link"; }
  else if (!uplinksProbeActive()) { v = 2; why = "off"; }
  else {
    int8_t a = uplinksInetAny();
    v = a > 0 ? 1 : a == 0 ? 0 : 2;
    why = a < 0 ? "starting" : "probe";
  }
  s_inetBasis = why;
  if (v == s_inet) return;
  s_inet = v;
  annSoon();   // the changed flag goes out within about 1 s (and twice more)
  logf("mesh: announcing internet %s (%s)", inetWord(v), why);
}

static void faultEnd(bool expired) {
  if (s_fMode == MF_NONE) return;
  if (expired) logf("mesh: test fault %s expired", kFault[s_fMode]);
  if (annField(s_fMode)) annSoon();   // the true fields again, soon
  s_fMode = MF_NONE;
  s_fArg[0] = 0;
}

// ---------------------------------------------------------------------------------
// Loop task: the point's gateway selection
// ---------------------------------------------------------------------------------

static const uint8_t CONF_HARD = (1 << CK_ID) | (1 << CK_IP) | (1 << CK_SUBNET);   // not selectable

static uint32_t failbackS() { return s_failbackOv >= 0 ? (uint32_t)s_failbackOv : cfg.halow.meshFailbackS; }
static bool mgIgnored(const MgGw &e) { return s_fMode == MF_IGNORE && e.id == s_fA; }
static bool mgUnreach(const MgGw &e, uint32_t now) { return e.unreachUntil && (int32_t)(e.unreachUntil - now) > 0; }

// 0 not usable (stale, id/ip/subnet conflict, ignored, unreachable), 1 no internet, 2 internet
// unknown, 3 internet.
static uint8_t mgTierOf(const MgGw &e, uint32_t now) {
  if (!mgFresh(e, now) || (e.conf & CONF_HARD) || mgIgnored(e) || mgUnreach(e, now)) return 0;
  return e.inet == 1 ? 3 : e.inet == 0 ? 1 : 2;
}

// Recomputes every entry's tier; true when one changed.
static bool mgTiers(uint32_t now) {
  bool ch = false;
  for (MgGw &e : s_p->gws) {
    if (!e.used) continue;
    uint8_t t = mgTierOf(e, now);
    if (t != e.tier || !e.tierSinceMs) {
      if (t != e.tier) ch = true;
      e.tier = t;
      e.tierSinceMs = now ? now : 1;
    }
  }
  return ch;
}

// a ranks above b: tier, then the configured preference (mesh_select 1-4), then prio (lower
// first), then the number.
static bool mgBetter(const MgGw *a, const MgGw *b) {
  if (!b) return true;
  if (a->tier != b->tier) return a->tier > b->tier;
  uint8_t pref = cfg.halow.meshSelect >= 1 && cfg.halow.meshSelect <= 4 ? cfg.halow.meshSelect : 0;
  bool pa = pref && a->id == pref, pb = pref && b->id == pref;
  if (pa != pb) return pa;
  if (a->prio != b->prio) return a->prio < b->prio;
  return a->id < b->id;
}

static MgGw *mgBest(const MgGw *except = nullptr, uint32_t exceptIp = 0) {
  MgGw *b = nullptr;
  for (MgGw &e : s_p->gws)
    if (e.used && &e != except && !(exceptIp && e.ip == exceptIp) && mgBetter(&e, b)) b = &e;
  return b;
}

static MgGw *mgByIp(uint32_t ip) {
  if (!ip) return nullptr;
  MgGw *r = nullptr;
  for (MgGw &e : s_p->gws)
    if (e.used && e.ip == ip && (!r || e.tier > r->tier)) r = &e;
  return r;
}

static MgGw *mgById(uint8_t id) {
  MgGw *r = nullptr;
  for (MgGw &e : s_p->gws)
    if (e.used && e.id == id && (!r || e.tier > r->tier)) r = &e;
  return r;
}

// Why a gateway may not be chosen by hand now (tier < 2).
static const char *mgUnusableWord(const MgGw &e, uint32_t now) {
  if (mgIgnored(e) || !mgFresh(e, now)) return "not heard";
  if (e.conf & CONF_HARD) return "conflict";
  if (mgUnreach(e, now)) return "unreachable";
  return "no internet";
}

// Why the current gateway is worse (first that applies).
static void mgWorse(const MgGw &c, uint32_t now, char *b, size_t n) {
  if (mgUnreach(c, now)) snprintf(b, n, "gw%u unreachable (gateway ping failed 4x)", (unsigned)c.id);
  else if (!mgFresh(c, now)) snprintf(b, n, "gw%u not heard for %u s", (unsigned)c.id, (unsigned)((now - c.seenMs) / 1000));
  else if (c.conf & CONF_HARD) snprintf(b, n, "gw%u in conflict", (unsigned)c.id);
  else if (mgIgnored(c)) snprintf(b, n, "gw%u ignored (test fault)", (unsigned)c.id);
  else if (c.inet == 0) snprintf(b, n, "gw%u lost internet", (unsigned)c.id);
  else if (c.inet == 2) snprintf(b, n, "gw%u internet unknown", (unsigned)c.id);
  else snprintf(b, n, "gw%u ranked lower", (unsigned)c.id);
}

// The second DNS server: the best usable gateway other than the selection with internet (or
// unknown), else none.
static uint32_t mgSecondDns() {
  if (!s_selIp) return 0;
  MgGw *b = mgBest(nullptr, s_selIp);
  return b && b->tier >= 2 ? b->ip : 0;
}

// First selection since boot: an address another interface stored under the HaLow netif's
// number would make every later boot start with INIT-REBOOT (lwIP restores it); remove it.
static void mgEraseStaleDhcpKey() {
  struct netif *n = s_nif;
  if (!n) return;
  char key[8];
  snprintf(key, sizeof(key), "%u", (unsigned)n->num);   // as lwip_itoa
  nvs_handle_t h;
  uint32_t v;
  if (nvs_open("dhcp_state", NVS_READONLY, &h) != ESP_OK) return;   // no namespace: nothing stored
  esp_err_t e = nvs_get_u32(h, key, &v);
  nvs_close(h);
  if (e != ESP_OK || nvs_open("dhcp_state", NVS_READWRITE, &h) != ESP_OK) return;
  if (nvs_erase_key(h, key) == ESP_OK && nvs_commit(h) == ESP_OK) {
    s_keysErased++;
    logf("mesh: removed a DHCP address another interface had stored for netif %u; the HaLow client starts with "
         "DISCOVER from the next boot",
         (unsigned)n->num);
  }
  nvs_close(h);
}

// The switch actions, in order (spec 10.3).
static void mgSwitch(const MgGw &to, const char *why, uint32_t now) {
  uint32_t from = s_selIp;
  bool first = !s_everSelected;
  s_selId = to.id;
  memcpy(s_selMac, to.mac, 6);
  strlcpy(s_selName, to.name, sizeof(s_selName));
  // The argument words before the selection and the generation that publish them (spec 5.1):
  // the second server is computed against the new selection, then written first.
  MgGw *d2 = mgBest(nullptr, to.ip);
  s_dnsIp[1] = d2 && d2->tier >= 2 ? d2->ip : 0;
  s_dnsIp[0] = to.ip;
  s_selIp = to.ip;
  s_selGen = s_selGen + 1;
  s_preqTried = false;   // a PREQ episode belongs to one gateway
  s_pathWant = PW_SWITCH;
  s_gwRestartMs = 0;     // a restart seen on the gateway we leave says nothing about the new one
  s_repeerFails = 0;
  netScheduleRouting();
  mgWant(W_APPLY);
  mgPost(now);
  if (!uplinksMulti() || netActiveWan() == WAN_HALOW) clientsUplinkChanged();
  uplinksKick();
  s_switches++;
  s_last.from = from;
  s_last.to = to.ip;
  s_last.atMs = now;
  strlcpy(s_last.reason, why, sizeof(s_last.reason));
  s_haveLast = true;
  s_lastSwitchMs = now;
  char a[16], b[16];
  ipStr(to.ip, b);
  if (!from) {
    logf("mesh: using gateway %u (%s, %s) (%s)", (unsigned)to.id, to.name, b, why);
  } else {
    ipStr(from, a);
    logf("mesh: gateway %s -> %s (%s)", a, b, why);
  }
  s_everSelected = true;
  if (first) mgEraseStaleDhcpKey();
}

// No usable gateway for RELEASE_MS: back to the DHCP gateway (inert, legacy behaviour).
static void mgRelease() {
  s_selIp = 0;
  s_dnsIp[0] = s_dnsIp[1] = 0;
  s_selId = 0;
  s_selName[0] = 0;
  s_selGen = s_selGen + 1;
  netScheduleRouting();
  logf("mesh: no usable gateway for %u s; back to the DHCP gateway", (unsigned)(RELEASE_MS / 1000));
}

// The selector (every 1 s run, after a tier change, after `mesh use` / `mesh set failback`).
static void mgSelect(uint32_t now) {
  if (s_role != MG_POINT || !s_p) return;
  s_failbackIn = -1;
  MgGw *b = mgBest();
  uint8_t tb = b ? b->tier : 0;
  if (tb == 0) {   // release timer: runs while nothing is usable
    if (!s_noneRun) {
      s_noneRun = true;
      s_noneSince = now;
    }
  } else {
    s_noneRun = false;
  }
  if (s_selIp && s_noneRun && now - s_noneSince >= RELEASE_MS) mgRelease();
  if (!s_firstAnnMs) return;   // inert until the first valid announcement
  if (!s_selIp && !s_settled) {   // settle: the first selection after boot only
    if (now - s_firstAnnMs < SETTLE_MS) return;
    bool unknown = false;
    for (const MgGw &e : s_p->gws)
      if (e.used && mgFresh(e, now) && e.inet == 2) unknown = true;
    if (now - s_firstAnnMs < SETTLE_MAX_MS && unknown) return;
    s_settled = true;
  }
  MgGw *cur = mgByIp(s_selIp);
  uint8_t tc = cur ? cur->tier : 0;
  if (cur && strcmp(cur->name, s_selName)) strlcpy(s_selName, cur->name, sizeof(s_selName));
  const MgGw *want = nullptr;
  char why[72] = "";
  bool manual = false;
  if (s_pin) {
    MgGw *p = mgById(s_pin);
    if (p && p->tier >= 2) {
      want = p;
      manual = true;
      snprintf(why, sizeof(why), "manual choice of gw%u", (unsigned)s_pin);
    } else {
      logf("mesh: manual choice gateway %u dropped (%s)", (unsigned)s_pin, p ? mgUnusableWord(*p, now) : "not heard");
      s_pin = 0;
    }
  }
  if (!manual && tb > 0) {
    if (!cur || tc == 0) {
      want = b;
      if (cur) mgWorse(*cur, now, why, sizeof(why));
      else strlcpy(why, s_selIp ? "the gateway in use left the table" : "first selection", sizeof(why));
    } else if (tc < tb) {
      want = b;
      mgWorse(*cur, now, why, sizeof(why));
    } else if (tc == tb && b != cur && mgBetter(b, cur)) {
      if (tb == 3) {
        bool boot = now - s_beginMs < BOOT_NOHOLD_MS;
        uint32_t fb = failbackS(), hold = boot ? 0 : fb * 1000, had = now - b->tierSinceMs;
        if ((fb > 0 || boot) && had >= hold) {
          want = b;
          if (hold) snprintf(why, sizeof(why), "failback: gw%u has had internet for %u s", (unsigned)b->id, (unsigned)(had / 1000));
          else snprintf(why, sizeof(why), "priority: gw%u preferred", (unsigned)b->id);
        } else if (fb > 0) {
          s_failbackIn = (int32_t)((hold - had + 999) / 1000);
        }
      } else if (tb == 2) {
        want = b;
        snprintf(why, sizeof(why), "priority: gw%u preferred", (unsigned)b->id);
      }   // tb == 1: keep
    }
  }
  if (want && want != cur) {
    if (manual || tc == 0 || now - s_lastSwitchMs >= ANTIFLAP_MS) mgSwitch(*want, why, now);
    // else anti-flap: deferred to a later run
  }
  uint32_t d2 = mgSecondDns();
  if (d2 != s_dnsIp[1]) {
    s_dnsIp[1] = d2;
    netScheduleRouting();
  }
}

// Fresh tiers, then the selector (after `mesh use auto` / `mesh set failback`): no decision on
// tiers up to 1 s old.
static void mgReselect(uint32_t now) {
  if (s_role != MG_POINT || !s_p) return;
  mgTiers(now);
  mgSelect(now);
}

// `mesh use` (console) and POST /api/mesh/use (web): 200 / 400 / 409 with the text in msg.
static bool parseNum(const char *s, long lo, long hi, long &out);
static int mgUse(const char *arg, String &msg, bool console) {
  long k = 0;
  bool autoSel = arg && !strcasecmp(arg, "auto");
  if (!autoSel && !parseNum(arg, 1, 4, k)) {
    msg = "gw must be 1-4 or auto";
    return 400;
  }
  if (s_role != MG_POINT) {
    msg = "this unit is not a mesh point with gateway selection";
    return 409;
  }
  if (!s_p) {
    msg = "out of memory: no gateway choice on this unit";
    return 409;
  }
  uint32_t now = millis();
  if (autoSel) {
    if (s_pin) logf("mesh: automatic gateway choice");
    s_pin = 0;
    mgReselect(now);
    msg = "automatic gateway choice";
    return 200;
  }
  mgTiers(now);
  MgGw *e = mgById((uint8_t)k);
  if (!e) {
    msg = "unknown gateway " + String(k);
    return 409;
  }
  if (e->tier < 2) {
    msg = "gateway " + String(k) + " is not usable now (" + mgUnusableWord(*e, now) + ")";
    return 409;
  }
  if (s_pin != k) logf("mesh: manual choice gateway %ld", k);
  s_pin = (uint8_t)k;
  mgSelect(now);
  char ib[16];
  ipStr(e->ip, ib);
  msg = "using gateway " + String(k) + " (" + ib + ") until " + (console ? "\"mesh use auto\"" : "auto") + " or a restart";
  return 200;
}

int meshgwUse(const char *arg, String &msg) { return mgUse(arg, msg, false); }

// ---------------------------------------------------------------------------------
// Loop task: the point's REPORT fan-out (clients.cpp reportTick)
// ---------------------------------------------------------------------------------

int meshgwReportTargets(uint32_t dst[4], uint8_t nr[4]) {
  if (s_role != MG_POINT || !s_p || !s_selIp || netActiveWan() != WAN_HALOW || !cfg.sys.shareClients) return 0;
  uint32_t now = millis();
  int n = 0;
  dst[n] = s_selIp;
  nr[n++] = 0;
  while (n < 4) {   // the other fresh gateways without an id / address / subnet conflict, best first
    const MgGw *b = nullptr;
    for (const MgGw &e : s_p->gws) {
      if (!e.used || !e.ip || !mgFresh(e, now) || (e.conf & CONF_HARD) || mgIgnored(e)) continue;
      bool dup = false;
      for (int k = 0; k < n && !dup; k++) dup = dst[k] == e.ip;
      if (!dup && mgBetter(&e, b)) b = &e;
    }
    if (!b) break;
    dst[n] = b->ip;
    nr[n++] = 1;
  }
  return n;
}

// ---------------------------------------------------------------------------------
// Loop task: the point's gateway watchdog ladder (netmgr.cpp halowGwResult, halowLinkCheck)
// ---------------------------------------------------------------------------------

// The address the 10 s gateway check pings: the selected gateway on a point that has one, so a
// check never goes to a gateway the selection has left; otherwise the netif's gateway (1.2).
uint32_t meshgwPingTarget(uint32_t netifGw) {
  uint32_t sel = s_selIp;
  return s_role == MG_POINT && sel ? sel : netifGw;
}

// `mesh fault unreach`: every gateway check fails (the data plane is untouched).
bool meshgwFaultUnreach() { return s_role == MG_POINT && s_fMode == MF_UNREACH; }

// The gateway answered a check: the episode is over.
void meshgwGwOk() {
  if (s_role != MG_POINT || !s_p) return;
  s_preqTried = false;
  // The gateway answers, but right after its restart that can be the last answer before the
  // stale peer link drops our frames (seen on the bench: one check passed, then every check
  // failed and only the ladder restarted, ~60 s later). So an answer only resets the count:
  // the restart stays armed for its whole window, and no longer (an arm left over would come
  // back when millis() wraps, ~49.7 days later).
  s_repeerFails = 0;
  if (s_gwRestartMs && millis() - s_gwRestartMs > REPEER_WINDOW_MS) s_gwRestartMs = 0;
  MgGw *e = mgByIp(s_selIp);
  if (e && e->unreachUntil) {
    e->unreachUntil = 0;
    mgTiers(millis());   // usable again at once (the 1 s run reselects if it matters)
  }
}

// A failed gateway check (every one, before the ladder below). True: the selected gateway
// restarted and still does not answer after REPEER_FAILS checks: restart now to re-peer.
bool meshgwRepeerDue() {
  if (s_role != MG_POINT || !s_p || !s_selIp || !s_gwRestartMs) return false;
  uint32_t since = millis() - s_gwRestartMs;
  if (since > REPEER_WINDOW_MS) {   // too late to blame the restart: the ladder decides
    s_gwRestartMs = 0;
    s_repeerFails = 0;
    return false;
  }
  // A result judged now belongs to a check started up to one 10 s period earlier (the ping, or
  // the probe ages): only checks started after the restart was seen count.
  if (since < REPEER_FRESH_MS) return false;
  // another usable gateway: the ladder moves there (meshgwOnGwDead) instead of restarting
  MgGw *alt = mgBest(nullptr, s_selIp);
  if (alt && alt->tier >= 1) return false;
  if (++s_repeerFails < REPEER_FAILS) return false;
  s_gwRestartMs = 0;
  s_repeerFails = 0;
  return true;
}

// The 4th failed check in a row. 1: moved to another gateway (a new episode); 2: PREQ sent
// (two more failed checks before the next step); 0: the usual path (halowWdEscalate).
int meshgwOnGwDead() {
  if (s_role != MG_POINT || !s_p || !s_selIp) return 0;   // inert: exactly 1.2
  uint32_t now = millis(), from = s_selIp;
  MgGw *e = mgByIp(from);
  if (e) {
    uint32_t u = now + UNREACH_HOLD_MS;
    e->unreachUntil = u ? u : 1;
  }
  mgReselect(now);
  // a release (nothing usable for RELEASE_MS) clears the selection without choosing another
  // gateway: not a reselect, the usual path runs (exactly 1.2)
  if (!s_selIp) return 0;
  if (s_selIp != from) {
    s_wdReselects++;
    return 1;
  }
  if (!s_preqTried) {
    uint8_t mac[6];
    memcpy(mac, e ? e->mac : s_selMac, 6);
    HLR_HALOW.meshTriggerPreq(mac);
    s_wdPreqs++;
    s_preqTried = true;
    logf("mesh: gateway %u not answering; refreshing the mesh path (PREQ)", (unsigned)s_selId);
    return 2;
  }
  return 0;
}

// Loop: send the PREQs s_pathWant asked for (a restarted gateway gets 3, PATH_PREQ_GAP_MS apart:
// the first may go out before its peer link is back). Not the watchdog's PREQ (wd.preqs).
static void mgPathRefresh(uint32_t now) {
  uint8_t w = __atomic_exchange_n(&s_pathWant, (uint8_t)PW_NONE, __ATOMIC_SEQ_CST);
  if (s_role != MG_POINT || !s_selIp) {   // no gateway chosen (a classic mesh): nothing to refresh
    s_pathLeft = 0;
    return;
  }
  if (w != PW_NONE) {
    if (s_pathLeft == 0) {   // a new episode
      char ib[16];
      ipStr(s_selIp, ib);
      logf("mesh: refreshing the mesh path to gateway %u (%s): %s", (unsigned)s_selId, ib, kPathWhy[w]);
    }
    s_pathWhy = w;
    uint8_t n = w == PW_RESTART ? 3 : 1;
    if (s_pathLeft < n) s_pathLeft = n;
  }
  if (!s_pathLeft) return;
  if (s_pathLastMs && now - s_pathLastMs < PATH_PREQ_GAP_MS) return;
  HLR_HALOW.meshTriggerPreq(s_selMac);
  s_pathPreqs++;
  s_pathLastMs = now ? now : 1;
  s_pathLeft--;
}

void meshgwLoop(uint32_t now) {
  if (s_role == MG_NONE) return;
  if (s_retry && (int32_t)(now - s_retryAtMs) >= 0) {
    s_retry = false;
    mgPost(now);
  }
  if (s_p) {
    // a point re-runs the selector at once when a datagram changed a tier
    if (mgDrain(now) && s_role == MG_POINT && mgTiers(now)) mgSelect(now);
    mgAnnounce(now);
  }
  mgPathRefresh(now);
  if (now - s_secMs < 1000) return;
  s_secMs = now;
  if (s_fMode != MF_NONE && (int32_t)(now - s_fUntilMs) >= 0) faultEnd(true);
  mgInetEval();
  if (s_role == MG_GW) mgForeignEval(now);
  if (s_p) {
    mgAge(now);
    mgConflicts(now);
    if (s_role == MG_POINT) {
      mgTiers(now);
      mgSelect(now);
    }
  }
  if (s_applyDirty) {   // the ext callback ran outside tcpip: the routing pass re-applies
    s_applyDirty = false;
    netScheduleRouting();
  }
  if (!s_pcbOpen && s_p && now - s_beginMs >= PCB_ERR_MS && !s_pcbErrLogged) {
    s_pcbErrLogged = true;
    logf("mesh: no UDP PCB for announcements (lwIP UDP PCBs exhausted); several-gateway features wait");
  }
  uint32_t w = 0;
  if (!s_pcbOpen && s_p) w |= W_OPEN;
  if (++s_sec5 >= 5) {
    s_sec5 = 0;
    w |= W_COUNT;
    if (s_role == MG_GW) w |= W_SWEEP;
  }
  mgWant(w);   // nothing extra most seconds: the tick still refreshes the HaLow address
  mgPost(now);
}

// ---------------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------------

static String mgError(uint32_t now) {
  if (s_oom) return "out of memory: announcements and gateway choice off";
  if (!s_pcbOpen && now - s_beginMs >= PCB_ERR_MS) return "no UDP PCB for mesh announcements (lwIP pool full)";
  if (s_role == MG_GW && s_layoutSeen && !s_layoutOk) return "DHCP server layout not recognised: capacity reduced";
  return "";
}

static void addPair(cJSON *o, const char *k, int a, int b) {
  cJSON *arr = cJSON_AddArrayToObject(o, k);
  cJSON_AddItemToArray(arr, cJSON_CreateNumber(a));
  cJSON_AddItemToArray(arr, cJSON_CreateNumber(b));
}

static void addIpOrEmpty(cJSON *o, const char *k, uint32_t ip) {
  char b[16] = "";
  if (ip) ipStr(ip, b);
  cJSON_AddStringToObject(o, k, b);
}

static void addInet(cJSON *o, const char *k, uint8_t v) {
  if (v > 1) cJSON_AddNullToObject(o, k);
  else cJSON_AddBoolToObject(o, k, v == 1);
}

// The most severe active conflict kind of an entry, or CK_N.
static uint8_t topKind(const MgGw &e) {
  for (uint8_t k = 0; k < CK_N; k++)
    if (e.conf & (1 << k)) return k;
  return CK_N;
}

static const char *gwState(const MgGw &e, uint32_t now) {
  if (s_fMode == MF_IGNORE && e.id == s_fA) return "ignored";
  if (e.conf & ((1 << CK_ID) | (1 << CK_IP) | (1 << CK_SUBNET))) return "conflict";
  if (!mgFresh(e, now)) return "stale";
  if (s_role == MG_GW) return "fresh";
  if (mgUnreach(e, now)) return "unreachable";
  return s_selIp && e.ip == s_selIp ? "selected" : "standby";
}

static void addConflict(cJSON *arr, const char *kind, const char *text, uint32_t sinceMs, uint32_t now) {
  cJSON *c = cJSON_CreateObject();
  cJSON_AddStringToObject(c, "kind", kind);
  cJSON_AddStringToObject(c, "text", text);
  cJSON_AddNumberToObject(c, "since_s", (now - sinceMs) / 1000);
  cJSON_AddItemToArray(arr, c);
}

// gws[], conflict, conflicts[] and fault (both roles).
static void mgFillTable(cJSON *m, uint32_t now) {
  cJSON *ga = cJSON_AddArrayToObject(m, "gws");
  if (s_p)
    for (const MgGw &e : s_p->gws) {
      if (!e.used) continue;
      char ib[16], mb[18], t[200] = "";
      ipStr(e.ip, ib);
      macStr(e.mac, mb);
      cJSON *g = cJSON_CreateObject();
      cJSON_AddNumberToObject(g, "id", e.id);
      cJSON_AddStringToObject(g, "name", e.name);
      cJSON_AddStringToObject(g, "ip", ib);
      cJSON_AddStringToObject(g, "mac", mb);
      cJSON_AddNumberToObject(g, "prio", e.prio);
      addInet(g, "inet", e.inet);
      addPair(g, "pool", e.poolLo, e.poolHi);
      cJSON_AddNumberToObject(g, "age_s", (now - e.seenMs) / 1000);
      cJSON_AddNumberToObject(g, "up_s", e.upS);
      cJSON_AddNumberToObject(g, "rx", e.rx);
      cJSON_AddNumberToObject(g, "loss_pct", e.lossPct);
      cJSON_AddNumberToObject(g, "reboots", e.reboots);
      if (s_role == MG_POINT) cJSON_AddNumberToObject(g, "tier", mgTierOf(e, now));
      cJSON_AddStringToObject(g, "state", gwState(e, now));
      uint8_t k = topKind(e);
      if (k < CK_N) confText(e, k, t, sizeof(t));
      cJSON_AddStringToObject(g, "conflict", t);
      cJSON_AddItemToArray(ga, g);
    }
  // conflicts, most severe kind first: id, ip, subnet, slice (table), foreign_dhcp, unannounced
  cJSON *cs = cJSON_CreateArray();
  char top[200] = "";
  for (uint8_t k = 0; s_p && k < CK_N; k++)
    for (const MgGw &e : s_p->gws) {
      if (!e.used || !(e.conf & (1 << k))) continue;
      char t[200];
      confText(e, k, t, sizeof(t));
      if (!top[0]) strlcpy(top, t, sizeof(top));
      addConflict(cs, kConfKind[k], t, e.confSinceMs[k], now);
    }
  if (s_role == MG_GW && s_fgnActive) {
    char t[200];
    foreignText(s_fgnShownIp, t, sizeof(t));
    if (!top[0]) strlcpy(top, t, sizeof(top));
    addConflict(cs, "foreign_dhcp", t, s_fgnSinceMs, now);
  }
  if (s_role == MG_POINT && s_unaActive) {
    char t[200];
    unannouncedText(s_unaIp, t, sizeof(t));
    if (!top[0]) strlcpy(top, t, sizeof(top));
    addConflict(cs, "unannounced", t, s_unaSinceMs, now);
  }
  cJSON_AddStringToObject(m, "conflict", top);
  cJSON_AddItemToObject(m, "conflicts", cs);
  cJSON *f = cJSON_AddObjectToObject(m, "fault");
  cJSON_AddStringToObject(f, "mode", kFault[s_fMode]);
  cJSON_AddStringToObject(f, "arg", s_fArg);
  int32_t left = (int32_t)(s_fUntilMs - now);
  cJSON_AddNumberToObject(f, "left_s", s_fMode == MF_NONE || left <= 0 ? 0 : ((uint32_t)left + 999) / 1000);
}

static void mgFill(cJSON *m, uint32_t now) {
  bool gw = cfg.halow.mode == HALOW_MESH_GW;
  char sb[4];
  cJSON_AddStringToObject(m, "role", gw ? "gw" : "point");
  if (s_role == MG_NONE) {
    cJSON_AddBoolToObject(m, "multi", false);
    if (!gw) cJSON_AddStringToObject(m, "select", selectName(cfg.halow.meshSelect, sb));
    return;
  }
  if (s_role == MG_POINT) {   // multi == active == a gateway is selected (inert, legacy, otherwise)
    uint32_t sel = s_selIp;
    char ib[16];
    cJSON_AddBoolToObject(m, "multi", sel != 0);
    cJSON_AddStringToObject(m, "select", selectName(cfg.halow.meshSelect, sb));
    cJSON_AddBoolToObject(m, "listening", s_pcbOpen);
    cJSON_AddBoolToObject(m, "active", sel != 0);
    cJSON_AddStringToObject(m, "error", mgError(now).c_str());
    cJSON_AddNumberToObject(m, "failback_s", failbackS());
    cJSON_AddNumberToObject(m, "fail_s", cfg.halow.failS);
    if (sel) {
      ipStr(sel, ib);
      cJSON_AddStringToObject(m, "selected", ib);
    } else {
      cJSON_AddNullToObject(m, "selected");
    }
    cJSON_AddNumberToObject(m, "selected_id", sel ? s_selId : 0);
    cJSON_AddStringToObject(m, "selected_name", sel ? s_selName : "");
    cJSON_AddNumberToObject(m, "pinned", s_pin);
    addIpOrEmpty(m, "applied_gw", s_curGw);
    addIpOrEmpty(m, "lease_from", s_leaseFrom);
    if (s_failbackIn < 0) cJSON_AddNullToObject(m, "failback_in_s");
    else cJSON_AddNumberToObject(m, "failback_in_s", s_failbackIn);
    cJSON_AddNumberToObject(m, "switches", s_switches);
    if (s_haveLast) {
      cJSON *ls = cJSON_AddObjectToObject(m, "last_switch");
      addIpOrEmpty(ls, "from", s_last.from);
      addIpOrEmpty(ls, "to", s_last.to);
      cJSON_AddStringToObject(ls, "reason", s_last.reason);
      cJSON_AddNumberToObject(ls, "at_s", s_last.atMs / 1000);
    } else {
      cJSON_AddNullToObject(m, "last_switch");
    }
    cJSON_AddNumberToObject(m, "reasserts", s_reasserts);
    cJSON_AddNumberToObject(m, "gw_overwrites", s_gwOverwrites);
    cJSON_AddNumberToObject(m, "addr_changes", s_addrChanges);
    cJSON_AddNumberToObject(m, "dns_reasserts", s_dnsReasserts);
    cJSON_AddNumberToObject(m, "dhcp_keys_erased", s_keysErased);
    cJSON *wd = cJSON_AddObjectToObject(m, "wd");
    cJSON_AddNumberToObject(wd, "reselects", s_wdReselects);
    cJSON_AddNumberToObject(wd, "preqs", s_wdPreqs);
    cJSON *pa = cJSON_AddObjectToObject(m, "path");
    cJSON_AddNumberToObject(pa, "preqs", s_pathPreqs);
    cJSON_AddStringToObject(pa, "last_why", kPathWhy[s_pathWhy]);
    cJSON_AddBoolToObject(pa, "repeer_armed", s_gwRestartMs != 0 && millis() - s_gwRestartMs <= REPEER_WINDOW_MS);   // the selected gateway restarted, no answer yet
    cJSON_AddNumberToObject(pa, "repeer_fails", s_repeerFails);
    cJSON *rn = cJSON_AddObjectToObject(m, "renew");
    cJSON_AddBoolToObject(rn, "pending", s_renewPending);
    cJSON_AddNumberToObject(rn, "last_err", s_renewErr);
    cJSON_AddNumberToObject(rn, "retried", s_renewRetried);
    cJSON_AddNumberToObject(rn, "gave_up", s_renewGaveUp);
    cJSON *a = cJSON_AddObjectToObject(m, "announce");
    cJSON_AddNumberToObject(a, "rx", s_rxOk);
    cJSON_AddNumberToObject(a, "bad", s_badT + s_badL);
    cJSON_AddNumberToObject(a, "self", s_self);
    cJSON_AddNumberToObject(a, "rx_drop", s_rxDrop);
    cJSON_AddNumberToObject(a, "cb_fail", s_cbFail);
    uint32_t rs[5];
    clientsReportStats(rs);
    cJSON *rp = cJSON_AddObjectToObject(m, "report");
    cJSON_AddNumberToObject(rp, "tx", rs[3]);
    cJSON_AddNumberToObject(rp, "tx_nr", rs[4]);
    mgFillTable(m, now);
    return;
  }
  cJSON_AddBoolToObject(m, "multi", true);
  cJSON_AddNumberToObject(m, "gw_id", cfg.halow.meshGwId);
  cJSON_AddNumberToObject(m, "prio", cfg.halow.meshPrio);
  addPair(m, "share", s_shareLo, s_shareHi);
  addPair(m, "pool", cfg.halow.lan.dhcpStart[3], cfg.halow.lan.dhcpEnd[3]);
  addInet(m, "inet", s_inet);
  cJSON_AddStringToObject(m, "inet_basis", s_inetBasis);
  cJSON_AddBoolToObject(m, "listening", s_pcbOpen);
  cJSON_AddStringToObject(m, "error", mgError(now).c_str());
  cJSON *a = cJSON_AddObjectToObject(m, "announce");
  cJSON_AddNumberToObject(a, "tx", s_tx);
  cJSON_AddNumberToObject(a, "tx_err", s_txErr);
  cJSON_AddNumberToObject(a, "rx", s_rxOk);
  cJSON_AddNumberToObject(a, "bad", s_badT + s_badL);
  cJSON_AddNumberToObject(a, "self", s_self);
  cJSON_AddNumberToObject(a, "rx_drop", s_rxDrop);
  cJSON_AddNumberToObject(a, "cb_fail", s_cbFail);
  mgFillTable(m, now);
  cJSON *d = cJSON_AddObjectToObject(m, "dhcp");
  cJSON_AddBoolToObject(d, "filter", true);
  cJSON_AddBoolToObject(d, "layout_ok", s_layoutOk);
  int32_t nodes = s_nodes;
  if (nodes < 0) cJSON_AddNullToObject(d, "nodes");
  else cJSON_AddNumberToObject(d, "nodes", nodes);
  cJSON_AddNumberToObject(d, "offers", s_offers);
  cJSON_AddNumberToObject(d, "passed", s_passed);
  cJSON_AddNumberToObject(d, "acks", s_acks);
  cJSON_AddNumberToObject(d, "naks", s_naks);
  cJSON_AddNumberToObject(d, "drop_sid", s_dropSid);
  cJSON_AddNumberToObject(d, "drop_slice", s_dropSlice);
  cJSON_AddNumberToObject(d, "drop_other", s_dropOther);
  cJSON_AddNumberToObject(d, "purged", s_purged);
  cJSON_AddNumberToObject(d, "swept", s_swept);
  char fs[16] = "";
  if (s_fgnActive) ipStr(s_fgnShownIp, fs);
  cJSON_AddStringToObject(d, "foreign", fs);
  uint32_t rs[5];
  clientsReportStats(rs);
  cJSON *rp = cJSON_AddObjectToObject(m, "report");
  cJSON_AddNumberToObject(rp, "rx", rs[0]);
  cJSON_AddNumberToObject(rp, "rx_nr", rs[1]);
  cJSON_AddNumberToObject(rp, "net_tx", rs[2]);
}

void meshgwStatusJson(cJSON *halow) {
  if (!halow || (cfg.halow.mode != HALOW_MESH_GW && cfg.halow.mode != HALOW_MESH_POINT)) return;
  mgFill(cJSON_AddObjectToObject(halow, "mesh"), millis());
}

static String printFree(cJSON *o) {
  char *s = cJSON_PrintUnformatted(o);
  String r = s ? s : "{}";
  if (s) cJSON_free(s);
  cJSON_Delete(o);
  return r;
}

// ---------------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------------

static String mgConsoleStatus() {
  cJSON *m = cJSON_CreateObject();
  mgFill(m, millis());
  struct mmwlan_mesh_fwd_stats st;
  memset(&st, 0, sizeof(st));
  if (netUplinkNetif(WAN_HALOW) && HLR_HALOW.meshGetStats(&st)) {
    cJSON *f = cJSON_AddObjectToObject(m, "fwd");
    cJSON_AddNumberToObject(f, "rx_unicast", st.rx_unicast);
    cJSON_AddNumberToObject(f, "rx_broadcast", st.rx_broadcast);
    cJSON_AddNumberToObject(f, "forwarded_unicast", st.forwarded_unicast);
    cJSON_AddNumberToObject(f, "forwarded_broadcast", st.forwarded_broadcast);
    cJSON_AddNumberToObject(f, "drop_no_path", st.drop_no_path);
    cJSON_AddNumberToObject(f, "drop_ttl", st.drop_ttl);
    cJSON_AddNumberToObject(f, "drop_broadcast_dup", st.drop_broadcast_dup);
    cJSON_AddNumberToObject(f, "tx_ok", st.tx_ok);
    cJSON_AddNumberToObject(f, "tx_fail", st.tx_fail);
    cJSON_AddNumberToObject(f, "preq_tx", st.preq_tx);
    cJSON_AddNumberToObject(f, "preq_rx", st.preq_rx);
    cJSON_AddNumberToObject(f, "prep_tx", st.prep_tx);
    cJSON_AddNumberToObject(f, "prep_rx", st.prep_rx);
    cJSON_AddNumberToObject(f, "path_install", st.path_install);
  } else {
    cJSON_AddNullToObject(m, "fwd");
  }
  if (s_role != MG_NONE && s_udpCounted) cJSON_AddNumberToObject(m, "udp_pcbs", s_udpPcbs);
  else cJSON_AddNullToObject(m, "udp_pcbs");
  return "OK " + printFree(m);
}

static String mgLeasesCmd() {
  if (!s_p) return "ERR out of memory: no lease tracking on this unit";
  if (s_lsBusy && !s_lsDone) return "ERR tcpip busy, try again";
  s_lsDone = false;
  s_lsBusy = true;
  if (!mgWait(&s_lsDone, W_LEASES)) return "ERR tcpip busy, try again";
  s_lsBusy = false;
  if (s_p->nLeases < 0) return "ERR HaLow DHCP server not running";
  static const char *const kSt[] = {"lease", "offer", "ack"};
  cJSON *arr = cJSON_CreateArray();
  for (int i = 0; i < s_p->nLeases; i++) {
    const MgLease &l = s_p->leases[i];
    char mb[18], ib[16];
    macStr(l.mac, mb);
    ipStr(l.ip, ib);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "mac", mb);
    cJSON_AddStringToObject(o, "ip", ib);
    cJSON_AddStringToObject(o, "st", kSt[l.st <= TR_ACK ? l.st : 0]);
    if (l.ageS < 0) cJSON_AddNullToObject(o, "age_s");
    else cJSON_AddNumberToObject(o, "age_s", l.ageS);
    cJSON_AddItemToArray(arr, o);
  }
  return "OK " + printFree(arr);
}

static bool parseIpArg(const char *s, uint32_t &out) {   // "-" or absent = 0
  out = 0;
  if (!s || !strcmp(s, "-")) return true;
  IPAddress a;
  if (!a.fromString(s)) return false;
  out = (uint32_t)a;   // lwIP order
  return true;
}

static String mgInjectCmd(char **t) {   // t[0] "inject", t[1] kind, t[2] mac, t[3] ip, t[4] sid, t[5] must be absent
  if (!t[1] || !t[2] || t[5]) return kUsage;
  int kind = -1;
  for (int k = 0; k < IK_COUNT; k++)
    if (!strcmp(t[1], kInjKind[k])) kind = k;
  if (kind < 0) return kUsage;
  uint8_t mac[6];
  if (!configParseMac(t[2], mac) || !dhcpKeepTestMac(mac)) return "ERR test MACs must start with 02:48:4C:52";
  uint32_t ip, sid;
  if (!parseIpArg(t[3], ip) || !parseIpArg(t[4], sid)) return kUsage;
  if (kind != IK_DISCOVER && !ip) return String("ERR ") + kInjKind[kind] + " needs an ip";
  if (!s_p) return "ERR out of memory: no test messages on this unit";
  if (s_injBusy && !s_injDone) return "ERR tcpip busy, try again";   // the last one never ran
  uint32_t now = millis();
  uint32_t oldest = s_injTimes[s_injNext];
  if (oldest && now - oldest < INJ_WINDOW_MS) return "ERR rate limit: at most 32 test messages per minute";
  s_injTimes[s_injNext] = now | 1;
  s_injNext = (uint8_t)((s_injNext + 1) % INJ_PER_MIN);
  MgInj &j = s_p->inj;
  j.kind = (uint8_t)kind;
  memcpy(j.mac, mac, 6);
  j.ip = ip;
  j.sid = sid;
  s_injDone = false;
  s_injBusy = true;   // the request words above are written first
  if (!mgWait(&s_injDone, W_INJECT)) return "ERR tcpip busy, try again";
  s_injBusy = false;
  if (j.err == 1) return "ERR HaLow DHCP server not running";
  if (j.err == 2) return "ERR out of packet buffers, try again";
  char b[16], a[16];
  if (j.before) ipStr(j.before, b);
  if (j.after) ipStr(j.after, a);
  char out[200];
  snprintf(out, sizeof(out),
           "OK {\"verdict\":\"%s\",\"purged\":%s,\"before\":%s%s%s,\"after\":%s%s%s,\"ack\":%s,\"nak\":%s,\"nodes\":%d}",
           kVerdict[j.verdict <= V_DROP_OTHER ? j.verdict : V_DROP_OTHER], j.purged ? "true" : "false",
           j.before ? "\"" : "", j.before ? b : "null", j.before ? "\"" : "", j.after ? "\"" : "",
           j.after ? a : "null", j.after ? "\"" : "", j.ack ? "true" : "false", j.nak ? "true" : "false", j.nodes);
  return out;
}

static bool parseNum(const char *s, long lo, long hi, long &out) {   // a whole decimal number inside [lo, hi]
  if (!s || !*s) return false;
  char *end = nullptr;
  long v = strtol(s, &end, 10);
  if (*end || v < lo || v > hi) return false;
  out = v;
  return true;
}

// Test faults (announcement and selection level; the data plane is untouched). One at a time:
//   gateway: inet | silent | id <1-4> | ip <a.b.c.d> | slice <lo> <hi> | ignore <1-4>
//   point:   ignore <1-4> | unreach (every gateway check fails: the watchdog ladder)
//   any:     none (also clears latched conflict evidence)
static String mgFaultCmd(char **t) {
  if (!t[1]) return kUsage;
  const char *md = t[1];
  uint32_t now = millis();
  if (!strcmp(md, "none")) {
    if (t[2]) return kUsage;
    faultEnd(false);
    s_fgnClearedAt = s_foreignAtMs;
    s_fgnGen++;
    mgForeignEval(now);
    if (s_p)
      for (MgGw &e : s_p->gws) memset(e.confEvidMs, 0, sizeof(e.confEvidMs));
    s_unaEvidMs = 0;
    mgInetEval();                // an ended `inet` fault: the real flag at once
    if (s_p) mgConflicts(now);   // re-raises only what still holds, logs what cleared
    return "OK faults cleared";
  }
  int mode = -1, nargs = 0;
  bool gwOnly = true, pointOnly = false;
  if (!strcmp(md, "silent")) mode = MF_SILENT;
  else if (!strcmp(md, "inet")) mode = MF_INET;
  else if (!strcmp(md, "id")) { mode = MF_ID; nargs = 1; }
  else if (!strcmp(md, "ip")) { mode = MF_IP; nargs = 1; }
  else if (!strcmp(md, "slice")) { mode = MF_SLICE; nargs = 2; }
  else if (!strcmp(md, "ignore")) { mode = MF_IGNORE; nargs = 1; gwOnly = false; }
  else if (!strcmp(md, "unreach")) { mode = MF_UNREACH; gwOnly = false; pointOnly = true; }
  if (mode < 0) return kUsage;
  if (gwOnly && s_role != MG_GW) return String("ERR fault ") + md + " is for a numbered mesh gateway";
  if (pointOnly && s_role != MG_POINT) return String("ERR fault ") + md + " is for a mesh point";
  for (int i = 0; i < nargs; i++)
    if (!t[2 + i]) return kUsage;
  const char *secsArg = t[2 + nargs];
  if (secsArg && t[3 + nargs]) return kUsage;
  long a = 0, b = 0, secs = FAULT_DEF_S;
  uint32_t ipA = 0;
  char arg[24] = "";
  switch (mode) {
    case MF_ID:
    case MF_IGNORE:
      if (!parseNum(t[2], 1, 4, a)) return kUsage;
      snprintf(arg, sizeof(arg), "%ld", a);
      break;
    case MF_IP: {
      IPAddress x;
      if (!x.fromString(t[2]) || (uint32_t)x == 0) return kUsage;
      ipA = (uint32_t)x;
      ipStr(ipA, arg);
      break;
    }
    case MF_SLICE:
      if (!parseNum(t[2], 1, 254, a) || !parseNum(t[3], 1, 254, b) || a > b) return kUsage;
      snprintf(arg, sizeof(arg), "%ld %ld", a, b);
      break;
    default: break;
  }
  if (secsArg && !parseNum(secsArg, 1, FAULT_MAX_S, secs)) return "ERR secs must be 1-3600";
  faultEnd(false);   // one fault at a time
  s_fMode = (uint8_t)mode;
  s_fA = mode == MF_IP ? ipA : (uint32_t)a;
  s_fB = (uint32_t)b;
  s_fUntilMs = now + (uint32_t)secs * 1000;
  strlcpy(s_fArg, arg, sizeof(s_fArg));
  if (mode == MF_ID || mode == MF_IP || mode == MF_SLICE) annSoon();   // announce the changed field soon
  logf("mesh: test fault %s for %ld s", md, secs);
  mgInetEval();   // `inet`: announced as "no" within about 1 s (a replaced `inet` fault: the real flag again)
  return String("OK fault ") + md + " for " + String(secs) + " s";
}

// `mesh set failback <0-3600|cfg>` (point, runtime only)
static String mgSetCmd(char **t) {
  if (!t[1] || strcmp(t[1], "failback") || !t[2] || t[3]) return kUsage;
  if (!strcmp(t[2], "cfg")) {
    s_failbackOv = -1;
    mgReselect(millis());
    return "OK failback " + String(cfg.halow.meshFailbackS) + " s (from the config)";
  }
  long v;
  if (!parseNum(t[2], 0, 3600, v)) return "ERR failback must be 0-3600 or cfg";
  s_failbackOv = (int32_t)v;
  logf("mesh: failback %ld s until \"mesh set failback cfg\" or a restart", v);
  mgReselect(millis());
  return "OK failback " + String(v) + " s until \"mesh set failback cfg\" or a restart";
}

// `mesh poke gw <a.b.c.d>` and `mesh renew` (point): run in tcpip, the console waits for them.
static String mgTcpipCmd(char **t, bool poke) {
  uint32_t ip = 0;
  if (poke) {
    if (!t[1] || strcmp(t[1], "gw") || !t[2] || t[3]) return kUsage;
    IPAddress a;
    if (!a.fromString(t[2]) || !(uint32_t)a) return kUsage;
    ip = (uint32_t)a;
  } else if (t[1]) {
    return kUsage;
  }
  if (s_cmdBusy && !s_cmdDone) return "ERR tcpip busy, try again";   // the last one never ran
  s_pokeIp = ip;
  s_cmdDone = false;
  s_cmdBusy = true;   // the request word above is written first
  if (!mgWait(&s_cmdDone, poke ? W_POKE_GW : W_RENEW)) return "ERR tcpip busy, try again";
  s_cmdBusy = false;
  uint8_t r = s_cmdRes;
  if (r == 1) return "ERR HaLow is not up with an address";
  if (poke) {
    char b[16];
    ipStr(ip, b);
    return String("OK gateway set to ") + b + " (foreign)";
  }
  if (r == 2) return "ERR the HaLow address is static (no DHCP lease to renew)";
  if (r == 3) return String("ERR DHCP renew failed (lwIP error ") + (int)s_renewErr + ")";
  if (r == 4)
    return String("OK renew pending: the HaLow layer refused the request (lwIP error ") + (int)s_renewErr +
           ", no mesh path to the gateway yet); " + (s_selIp ? "PREQ sent, " : "") + "retrying for 20 s";
  if (r == 5) return "OK a renew is already pending (retrying)";
  return "OK renewing the HaLow DHCP lease";
}

String meshgwConsole(const String &args) {
  String a = args;
  a.trim();
  char buf[160];
  strlcpy(buf, a.c_str(), sizeof(buf));
  char *save = nullptr, *t[7];
  for (int i = 0; i < 7; i++) t[i] = strtok_r(i ? nullptr : buf, " ", &save);
  bool meshMode = cfg.halow.mode == HALOW_MESH_GW || cfg.halow.mode == HALOW_MESH_POINT;
  if (!t[0]) return meshMode ? mgConsoleStatus() : String(kNotUnit);
  if (s_role == MG_NONE) return kNotUnit;
  const char *c = t[0];
  if (!strcmp(c, "leases")) {
    if (t[1]) return kUsage;
    if (s_role != MG_GW) return "ERR leases is for a numbered mesh gateway";
    return mgLeasesCmd();
  }
  if (!strcmp(c, "inject")) {
    if (s_role != MG_GW) return "ERR inject is for a numbered mesh gateway";
    return mgInjectCmd(t);
  }
  if (!strcmp(c, "fault")) return mgFaultCmd(t);
  if (!strcmp(c, "use")) {
    if (!t[1] || t[2]) return kUsage;
    String msg;
    int code = mgUse(t[1], msg, true);
    return (code == 200 ? "OK " : "ERR ") + msg;
  }
  if (!strcmp(c, "set") || !strcmp(c, "poke") || !strcmp(c, "renew")) {
    if (s_role != MG_POINT) return String("ERR ") + c + " is for a mesh point";
    if (!strcmp(c, "set")) return mgSetCmd(t);
    return mgTcpipCmd(t, !strcmp(c, "poke"));
  }
  return kUsage;
}

#endif   // !HLR_HALOW_MORSE
