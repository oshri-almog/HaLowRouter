// MeshCore repeater on the LoRa radio (lora.mode = meshcore). See lora_mesh.h and docs/LORA.md.
//
// The radio side is MeshCore's own core (libraries/MeshCore: packet format, Ed25519 identities,
// flood and direct routing, duplicate suppression) on a small mesh::Radio adapter for RadioLib 8
// (LR2021 on the RC32, SX1262 on the XIAO, through RadioLib's common PhysicalLayer interface).
// On top of plain forwarding this unit:
//   - advertises itself as a repeater (name = lora.meshcore.name or the hostname), at start and
//     every lora.meshcore.advert_h hours, so it shows up in the MeshCore apps;
//   - lists the nodes whose adverts it heard (status, `lora mesh neighbours`);
//   - with lora.meshcore.bridge on, carries MeshCore packets to and from the MeshCore radios of
//     other HaLowRouters over the network (UDP 5357): two LoRa meshes out of radio range of each
//     other become one, joined over HaLow.
// It does not do logins, the repeater CLI, room servers or companion (phone) links: settings come
// from the router's own config.
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include "lora_mesh.h"

#if HLR_HAS_LORA
#include <MeshCore.h>   // libraries/MeshCore (named first so the library is found)
#include <Mesh.h>
#include <helpers/StaticPoolPacketManager.h>
#include <helpers/SimpleMeshTables.h>
#include <helpers/AdvertDataHelpers.h>
#include <RadioLib.h>
#include <Preferences.h>
#include <esp_random.h>
#include <sys/time.h>
#include "lwip/udp.h"
#include "lwip/tcpip.h"
#include "lwip/ip4_addr.h"
#include "cJSON.h"
#include "logbuf.h"
#include "netmgr.h"

static const uint16_t BRIDGE_PORT = 5357;
static const uint32_t BRIDGE_PEER_TTL_MS = 600000;   // a unit we heard from in the last 10 min gets our packets
static const uint32_t BRIDGE_DELAY_MS = 300;         // a bridged packet waits this long before it is processed

// ---- mesh::Radio on RadioLib 8 --------------------------------------------------------------------
// Mirrors MeshCore's RadioLibWrapper + CustomLR2021 / CustomSX1262 (which target RadioLib 7's float
// API): one IRQ line for RX done and TX done, the chip stays in RX after readData, and "receiving" is
// a preamble or a valid header seen within the time a packet can take. IRQ bits come from RadioLib's
// generic map, so the same code runs on both chips.
static volatile bool s_flag = false;
static void IRAM_ATTR onMeshIrq() { s_flag = true; }

class HlrRadio : public mesh::Radio {
public:
  HlrRadio(PhysicalLayer *r, uint32_t rxTimeoutInf, const LoraRf &rf) : r_(r), rf_(rf), rxInf_(rxTimeoutInf) {
    irqPre_ = r->getIrqMapped(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
    irqHdr_ = r->getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_VALID);
    irqHdrErr_ = r->getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_ERR);
    // longest preamble (+ header) and payload times, for isReceiving()
    float tsymMs = (float)(1u << rf.sf) / (rf.bwHz / 1000.0f);
    preambleMs_ = (uint32_t)((rf.sf <= 8 ? 32 : 16) * tsymMs * 1.5f) + 20;
    payloadMs_ = r_->getTimeOnAir(MAX_TRANS_UNIT) / 1000 + 100;
  }
  void begin() override {
    r_->setIrqAction(onMeshIrq);
    state_ = ST_IDLE;
    startRecv();
  }
  int recvRaw(uint8_t *bytes, int sz) override {
    int len = 0;
    if (s_flag && state_ == ST_RX) {
      s_flag = false;
      len = r_->getPacketLength();
      if (len > 0) {
        if (len > sz) len = sz;
        int err = r_->readData(bytes, len);
        if (err != RADIOLIB_ERR_NONE) {
          len = 0;
          nRecvErr++;
        } else {
          nRecv++;
          lastRssi_ = r_->getRSSI();
          lastSnr_ = r_->getSNR();
        }
      }
      activityAt_ = 0;
      headerSeen_ = false;
      // the LR2021 stays in RX after readData (startReceive while in RX fails with -706)
    }
    if (state_ != ST_RX) startRecv();
    return len;
  }
  uint32_t getEstAirtimeFor(int len) override { return r_->getTimeOnAir(len) / 1000; }
  float packetScore(float snr, int len) override {
    static const float thr[] = {-7.5f, -10, -12.5f, -15, -17.5f, -20};   // SF7..SF12 (MeshCore)
    int sf = rf_.sf < 7 ? 7 : rf_.sf;
    if (snr < thr[sf - 7]) return 0;
    float s = (snr - thr[sf - 7]) / 10.0f * (1 - len / 256.0f);
    return s < 0 ? 0 : s > 1 ? 1 : s;
  }
  bool startSendRaw(const uint8_t *bytes, int len) override {
    s_flag = false;
    int err = r_->startTransmit((uint8_t *)bytes, len);
    if (err == RADIOLIB_ERR_NONE) {
      state_ = ST_TX;
      return true;
    }
    txErr++;
    state_ = ST_IDLE;
    return false;
  }
  bool isSendComplete() override {
    if (state_ == ST_TX && s_flag) {
      s_flag = false;
      nSent++;
      return true;
    }
    return false;
  }
  void onSendFinished() override {
    r_->finishTransmit();
    state_ = ST_IDLE;
  }
  bool isInRecvMode() const override { return state_ == ST_RX; }
  bool isReceiving() override {
    if (state_ != ST_RX) return false;
    uint32_t irq = r_->getIrqFlags();
    const uint32_t all = irqPre_ | irqHdr_ | irqHdrErr_;
    uint32_t now = millis();
    if (irq & irqHdrErr_) {
      r_->clearIrqFlags(all);
      activityAt_ = 0;
      headerSeen_ = false;
      return false;
    }
    if (irq & irqHdr_) {
      if (!headerSeen_) { headerSeen_ = true; activityAt_ = now; }
      if (now - activityAt_ > payloadMs_) {   // RX done never came
        r_->clearIrqFlags(all);
        activityAt_ = 0;
        headerSeen_ = false;
        return false;
      }
      return true;
    }
    if (irq & irqPre_) {
      if (!activityAt_) activityAt_ = now;
      if (now - activityAt_ > preambleMs_) {   // a false preamble detection, or a header we missed
        r_->clearIrqFlags(irqPre_);
        activityAt_ = 0;
        return false;
      }
      return true;
    }
    return false;
  }
  float getLastRSSI() const override { return lastRssi_; }
  float getLastSNR() const override { return lastSnr_; }

  uint32_t nRecv = 0, nRecvErr = 0, nSent = 0, txErr = 0, rxStartErr = 0;

private:
  enum { ST_IDLE, ST_RX, ST_TX };
  void startRecv() {
    r_->standby();
    int err = r_->startReceive(rxInf_, RADIOLIB_IRQ_RX_DEFAULT_FLAGS | (1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED),
                               RADIOLIB_IRQ_RX_DEFAULT_MASK, 0);
    if (err == RADIOLIB_ERR_NONE) {
      state_ = ST_RX;
      s_flag = false;
    } else {
      rxStartErr++;
    }
    activityAt_ = 0;
    headerSeen_ = false;
  }
  PhysicalLayer *r_;
  LoraRf rf_;
  uint32_t rxInf_, irqPre_, irqHdr_, irqHdrErr_;
  uint8_t state_ = ST_IDLE;
  uint32_t preambleMs_, payloadMs_, activityAt_ = 0;
  bool headerSeen_ = false;
  float lastRssi_ = 0, lastSnr_ = 0;
};

class HlrClock : public mesh::MillisecondClock {
public:
  unsigned long getMillis() override { return millis(); }
};

class HlrRng : public mesh::RNG {
public:
  void random(uint8_t *dest, size_t sz) override { esp_fill_random(dest, sz); }
};

// MeshCore timestamps adverts and other nodes ignore an advert older than one they already have, so
// the clock must not go back across reboots: NTP time once the router has it, else a floor kept in
// NVS (raised every 30 min) plus the uptime.
class HlrRtc : public mesh::RTCClock {
public:
  void begin() {
    Preferences p;
    if (p.begin("meshcore", true)) {
      floor_ = p.getULong("tfloor", 0);
      p.end();
    }
    if (floor_ < 1735689600) floor_ = 1735689600;   // 2025-01-01
    floor_ += 1800;   // we may have run up to 30 min past the stored floor
  }
  uint32_t getCurrentTime() override {
    time_t t = time(nullptr);
    uint32_t est = floor_ + millis() / 1000;
    return t > 1735689600 && (uint32_t)t > est ? (uint32_t)t : est;
  }
  void setCurrentTime(uint32_t) override {}   // the router keeps its own time (NTP)
  void tick() override {
    uint32_t now = getCurrentTime();
    if (now - stored_ < 1800) return;
    stored_ = now;
    Preferences p;
    if (p.begin("meshcore", false)) {
      p.putULong("tfloor", now);
      p.end();
    }
  }

private:
  uint32_t floor_ = 0, stored_ = 0;
};

// ---- Neighbours (nodes whose adverts we heard) ----------------------------------------------------
struct Neighbour {
  bool used;
  uint8_t pub[6];       // public key prefix
  char name[24];
  uint8_t type;         // ADV_TYPE_*
  uint8_t hops;         // path length of the advert (0 = heard directly)
  bool viaBridge;
  float rssi, snr;      // of the advert (only meaningful for hops 0, not via the bridge)
  uint32_t lastMs;
  uint32_t adverts;
};
static const int MAX_NEIGH = 24;
static Neighbour s_neigh[MAX_NEIGH];

static const char *advTypeName(uint8_t t) {
  switch (t) {
    case ADV_TYPE_CHAT: return "companion";
    case ADV_TYPE_REPEATER: return "repeater";
    case ADV_TYPE_ROOM: return "room";
    case ADV_TYPE_SENSOR: return "sensor";
    default: return "unknown";
  }
}

// ---- UDP bridge -------------------------------------------------------------------------------------
// Datagram: "HLMC" ver(1) + one MeshCore packet as Packet::writeTo() makes it. Sent to our HaLow
// gateway (on a HaLow client) and to every unit we heard a bridge datagram from lately; accepted only
// from hosts in our LAN subnets or from our WAN gateway. Each packet crosses the bridge once per unit
// (a table of packet hashes), so units relay for each other (a BASE between remotes) without loops.
static const size_t BR_HDR = 5, BR_MAX = BR_HDR + MAX_TRANS_UNIT + 8;
struct BrRx { uint32_t src; uint16_t len; uint8_t data[BR_MAX]; };
static const int BR_RX_SLOTS = 8;
static BrRx *s_brRx = nullptr;
static uint8_t s_brHead = 0, s_brTail = 0;   // producer tcpip, consumer loop
static portMUX_TYPE s_brMux = portMUX_INITIALIZER_UNLOCKED;
static struct udp_pcb *s_brPcb = nullptr;
struct BrPeer { uint32_t ip; uint32_t lastMs; uint32_t rx; };
static const int MAX_BR_PEERS = 8;
static BrPeer s_brPeers[MAX_BR_PEERS];
static uint32_t s_brTx = 0, s_brRxN = 0, s_brDrop = 0, s_brDup = 0;

static void brRecv(void *, struct udp_pcb *, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
  uint32_t src = addr && IP_IS_V4(addr) ? ip4_addr_get_u32(ip_2_ip4(addr)) : 0;
  bool ok = src && port == BRIDGE_PORT && p->tot_len > BR_HDR && p->tot_len <= BR_MAX &&
            (netInLanSubnet(src) || src == netWanGateway());
  if (ok) {
    portENTER_CRITICAL(&s_brMux);
    uint8_t h = s_brHead, next = (h + 1) % BR_RX_SLOTS;
    bool full = next == s_brTail;
    portEXIT_CRITICAL(&s_brMux);
    if (!full) {
      BrRx &s = s_brRx[h];
      s.src = src;
      s.len = pbuf_copy_partial(p, s.data, BR_MAX, 0);
      portENTER_CRITICAL(&s_brMux);
      s_brHead = next;
      portEXIT_CRITICAL(&s_brMux);
    } else {
      s_brDrop++;
    }
  }
  pbuf_free(p);
}

static void brOpenCb(void *) {
  s_brPcb = udp_new_ip_type(IPADDR_TYPE_V4);
  if (!s_brPcb || udp_bind(s_brPcb, IP4_ADDR_ANY, BRIDGE_PORT) != ERR_OK) {
    if (s_brPcb) udp_remove(s_brPcb);
    s_brPcb = nullptr;
    logf("meshcore: cannot open udp/%u, bridge off", BRIDGE_PORT);
    return;
  }
  udp_recv(s_brPcb, brRecv, nullptr);
}

struct BrTx { uint8_t n; uint32_t dst[MAX_BR_PEERS + 1]; uint16_t len; uint8_t data[BR_MAX]; };
static void brTxCb(void *arg) {
  BrTx *t = (BrTx *)arg;
  if (s_brPcb)
    for (int i = 0; i < t->n; i++) {
      struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, t->len, PBUF_RAM);
      if (!p) break;
      pbuf_take(p, t->data, t->len);
      ip_addr_t dst;
      ip_addr_set_ip4_u32_val(dst, t->dst[i]);
      udp_sendto(s_brPcb, p, &dst, BRIDGE_PORT);
      pbuf_free(p);
    }
  free(t);
}

// ---- The repeater -----------------------------------------------------------------------------------
class HlrMesh : public mesh::Mesh {
public:
  HlrMesh(HlrRadio &radio, HlrClock &ms, HlrRng &rng, HlrRtc &rtc, StaticPoolPacketManager &mgr, SimpleMeshTables &tables)
      : mesh::Mesh(radio, ms, rng, rtc, mgr, tables), radio_(&radio), mgr_(&mgr) {}

  float airtimeFactor = 1.0f;   // off-air time per unit of TX time (1 = 50 % duty cycle)
  uint32_t nFwd = 0, nAdverts = 0;
  bool bridgeOn = false;
  SimpleMeshTables brSeen;      // packets that already crossed the bridge here

  void sendSelfAdvert(bool flood) {
    uint8_t app[MAX_ADVERT_DATA_SIZE];
    AdvertDataBuilder b(ADV_TYPE_REPEATER, name());
    uint8_t n = b.encodeTo(app);
    mesh::Packet *pkt = createAdvert(self_id, app, n);
    if (!pkt) return;
    nAdverts++;
    if (flood) sendFlood(pkt);
    else sendZeroHop(pkt);
  }
  const char *name() const { return cfg.lora.mcName[0] ? cfg.lora.mcName : cfg.sys.hostname; }

  // a bridged packet from another unit (loop task)
  void bridgeIn(uint32_t src, const uint8_t *d, size_t len) {
    if (len <= BR_HDR || len - BR_HDR > MAX_TRANS_UNIT || memcmp(d, "HLMC", 4) || d[4] != 1) { s_brDrop++; return; }
    BrPeer *bp = brPeer(src);
    if (bp) bp->rx++;
    mesh::Packet *pkt = mgr_->allocNew();
    if (!pkt) { s_brDrop++; return; }
    if (!pkt->readFrom(d + BR_HDR, len - BR_HDR)) { mgr_->free(pkt); s_brDrop++; return; }
    if (brSeen.wasSeen(pkt)) { mgr_->free(pkt); s_brDup++; return; }
    brSeen.markSeen(pkt);
    s_brRxN++;
    bridgeOut(pkt, src);   // relay to the other units first (a BASE between remotes)
    for (const mesh::Packet *&q : bridged_)
      if (!q) { q = pkt; break; }
    mgr_->queueInbound(pkt, futureMillis(BRIDGE_DELAY_MS));
  }

protected:
  bool allowPacketForward(const mesh::Packet *p) override {
    if (p->isRouteFlood() && p->getPathHashCount() >= 64 - 1) return false;   // MeshCore's flood_max 64
    nFwd++;
    return true;
  }
  int calcRxDelay(float, uint32_t) const override { return 0; }   // MeshCore repeater default (rx_delay_base 0)
  uint32_t getRetransmitDelay(const mesh::Packet *p) override {
    uint32_t t = radio_->getEstAirtimeFor(p->getPathByteLen() + p->payload_len + 2) / 2;   // tx_delay_factor 0.5
    return getRNG()->nextInt(0, 5 * t + 1);
  }
  uint32_t getDirectRetransmitDelay(const mesh::Packet *p) override {
    uint32_t t = radio_->getEstAirtimeFor(p->getPathByteLen() + p->payload_len + 2) * 3 / 10;   // 0.3
    return getRNG()->nextInt(0, 5 * t + 1);
  }
  float getAirtimeBudgetFactor() const override { return airtimeFactor; }
  void logTx(mesh::Packet *pkt, int) override {   // MeshCore's bridge default: what we transmit
    if (bridgeOn && !brSeen.wasSeen(pkt)) {
      brSeen.markSeen(pkt);
      bridgeOut(pkt, 0);
    }
  }
  void onAdvertRecv(mesh::Packet *pkt, const mesh::Identity &id, uint32_t, const uint8_t *app, size_t appLen) override {
    if (id.matches(self_id)) return;
    AdvertDataParser ad(app, appLen);
    Neighbour *n = nullptr, *freeSlot = nullptr, *oldest = nullptr;
    for (Neighbour &x : s_neigh) {
      if (x.used && !memcmp(x.pub, id.pub_key, 6)) { n = &x; break; }
      if (!x.used && !freeSlot) freeSlot = &x;
      if (x.used && (!oldest || (int32_t)(x.lastMs - oldest->lastMs) < 0)) oldest = &x;
    }
    bool isNew = !n;
    if (!n) {
      n = freeSlot ? freeSlot : oldest;
      memset(n, 0, sizeof(*n));
      n->used = true;
      memcpy(n->pub, id.pub_key, 6);
    }
    if (ad.isValid()) {
      snprintf(n->name, sizeof(n->name), "%s", ad.hasName() ? ad.getName() : "");
      n->type = ad.getType();
    }
    n->hops = pkt->getPathHashCount();
    n->viaBridge = fromBridgeNow_;
    n->rssi = radio_->getLastRSSI();
    n->snr = pkt->getSNR();
    n->lastMs = millis() | 1;
    n->adverts++;
    if (isNew)
      logf("meshcore: heard %s '%s' (%02X%02X%02X), %u hops%s", advTypeName(n->type), n->name, n->pub[0], n->pub[1], n->pub[2],
           n->hops, n->viaBridge ? ", via bridge" : "");
  }
  mesh::DispatcherAction onRecvPacket(mesh::Packet *pkt) override {
    fromBridgeNow_ = false;   // queued by bridgeIn (not heard on the radio)?
    for (const mesh::Packet *&q : bridged_)
      if (q == pkt) { q = nullptr; fromBridgeNow_ = true; }
    mesh::DispatcherAction a = mesh::Mesh::onRecvPacket(pkt);
    fromBridgeNow_ = false;
    return a;
  }

private:
  BrPeer *brPeer(uint32_t ip) {
    BrPeer *freeSlot = nullptr, *oldest = nullptr;
    for (BrPeer &p : s_brPeers) {
      if (p.ip == ip) { p.lastMs = millis() | 1; return &p; }
      if (!p.ip && !freeSlot) freeSlot = &p;
      if (p.ip && (!oldest || (int32_t)(p.lastMs - oldest->lastMs) < 0)) oldest = &p;
    }
    BrPeer *p = freeSlot ? freeSlot : oldest;
    if (!p) return nullptr;
    if (p->ip != ip) logf("meshcore: bridge peer %s", IPAddress(ip).toString().c_str());
    *p = BrPeer{ip, millis() | 1, 0};
    return p;
  }
  void bridgeOut(const mesh::Packet *pkt, uint32_t except) {
    BrTx *t = (BrTx *)malloc(sizeof(BrTx));
    if (!t) return;
    t->n = 0;
    uint32_t gw = netActiveWan() == WAN_HALOW && netWanUp() ? netWanGateway() : 0;
    if (gw && gw != except) t->dst[t->n++] = gw;
    uint32_t now = millis();
    for (const BrPeer &p : s_brPeers)
      if (p.ip && p.ip != except && p.ip != gw && now - p.lastMs < BRIDGE_PEER_TTL_MS) t->dst[t->n++] = p.ip;
    if (!t->n) { free(t); return; }
    memcpy(t->data, "HLMC", 4);
    t->data[4] = 1;
    t->len = BR_HDR + pkt->writeTo(t->data + BR_HDR);
    if (tcpip_callback(brTxCb, t) != ERR_OK) { free(t); return; }
    s_brTx++;
  }
  HlrRadio *radio_;
  StaticPoolPacketManager *mgr_;
  const mesh::Packet *bridged_[8] = {};   // queued by bridgeIn, not yet routed
  bool fromBridgeNow_ = false;
};

static HlrRadio *s_hr = nullptr;
static HlrClock s_clock;
static HlrRng s_rng;
static HlrRtc s_rtc;
static StaticPoolPacketManager *s_pool = nullptr;
static SimpleMeshTables *s_tables = nullptr;
static HlrMesh *s_mesh = nullptr;
static uint32_t s_nextAdvertMs = 0, s_startMs = 0;
static UBaseType_t s_stackLow = 0;   // loop task stack high-water mark (words), seen in meshLoop

static bool loadOrCreateIdentity(mesh::LocalIdentity &id, bool &created) {
  Preferences p;
  created = false;
  uint8_t buf[PRV_KEY_SIZE + PUB_KEY_SIZE];
  if (p.begin("meshcore", true)) {
    size_t n = p.getBytes("id", buf, sizeof(buf));
    p.end();
    if (n == sizeof(buf)) {
      id.readFrom(buf, n);
      return true;
    }
  }
  id = mesh::LocalIdentity(&s_rng);   // Ed25519 key pair from the hardware RNG
  id.writeTo(buf, sizeof(buf));
  created = true;
  if (!p.begin("meshcore", false)) return false;
  bool ok = p.putBytes("id", buf, sizeof(buf)) == sizeof(buf);
  p.end();
  return ok;
}

bool meshStart(PhysicalLayer *radio, uint32_t rxTimeoutInf, const LoraRf &rf, String &err) {
  s_brRx = (BrRx *)heap_caps_calloc(BR_RX_SLOTS, sizeof(BrRx), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_brRx) s_brRx = (BrRx *)calloc(BR_RX_SLOTS, sizeof(BrRx));
  s_hr = new HlrRadio(radio, rxTimeoutInf, rf);
  s_pool = new StaticPoolPacketManager(16);
  s_tables = new SimpleMeshTables();
  s_rtc.begin();
  s_mesh = new HlrMesh(*s_hr, s_clock, s_rng, s_rtc, *s_pool, *s_tables);
  if (!s_brRx || !s_hr || !s_pool || !s_tables || !s_mesh) { err = "out of memory"; return false; }
  bool created;
  if (!loadOrCreateIdentity(s_mesh->self_id, created)) logf("meshcore: could not store the node key in NVS (a new one at every boot)");
  // EU / GB duty cycle: 10 % in 869.40-869.65 MHz, else 1 %
  const LoraRegion *r = loraRegionFor(cfg.halow.region);
  if (r && r->hpLoKhz) {
    uint32_t half = rf.bwHz / 2000;
    bool hp = rf.freqKhz >= r->hpLoKhz + half && rf.freqKhz + half <= r->hpHiKhz;
    s_mesh->airtimeFactor = hp ? 9.0f : 99.0f;
  }
  s_mesh->bridgeOn = cfg.lora.mcBridge;
  s_mesh->begin();
  if (cfg.lora.mcBridge) tcpip_callback(brOpenCb, nullptr);
  s_startMs = millis();
  s_nextAdvertMs = (millis() + 15000) | 1;   // first flood advert once the radio has settled
  const uint8_t *k = s_mesh->self_id.pub_key;
  logf("meshcore: node '%s', key %02X%02X%02X%02X...%s%s", s_mesh->name(), k[0], k[1], k[2], k[3], created ? " (new)" : "",
       cfg.lora.mcBridge ? ", bridge on udp/5357" : "");
  return true;
}

void meshLoop() {
  if (!s_mesh) return;
  while (s_brTail != s_brHead) {
    BrRx &s = s_brRx[s_brTail];
    s_mesh->bridgeIn(s.src, s.data, s.len);
    portENTER_CRITICAL(&s_brMux);
    s_brTail = (s_brTail + 1) % BR_RX_SLOTS;
    portEXIT_CRITICAL(&s_brMux);
  }
  s_mesh->loop();
  s_rtc.tick();
  if (s_nextAdvertMs && (int32_t)(millis() - s_nextAdvertMs) >= 0) {
    s_mesh->sendSelfAdvert(true);
    s_nextAdvertMs = cfg.lora.mcAdvertH ? (millis() + (uint32_t)cfg.lora.mcAdvertH * 3600000u) | 1 : 0;
  }
  UBaseType_t hw = uxTaskGetStackHighWaterMark(nullptr);
  if (!s_stackLow || hw < s_stackLow) s_stackLow = hw;
}

void meshStatusJson(void *parent) {
  cJSON *o = (cJSON *)parent;
  if (!s_mesh) return;
  cJSON *m = cJSON_AddObjectToObject(o, "meshcore");
  char key[65];
  for (int i = 0; i < 32; i++) snprintf(key + 2 * i, 3, "%02x", s_mesh->self_id.pub_key[i]);
  cJSON_AddStringToObject(m, "name", s_mesh->name());
  cJSON_AddStringToObject(m, "public_key", key);
  cJSON_AddNumberToObject(m, "rx_packets", s_hr->nRecv);
  cJSON_AddNumberToObject(m, "rx_errors", s_hr->nRecvErr);
  cJSON_AddNumberToObject(m, "tx_packets", s_hr->nSent);
  cJSON_AddNumberToObject(m, "tx_errors", s_hr->txErr);
  cJSON_AddNumberToObject(m, "forwarded", s_mesh->nFwd);
  cJSON_AddNumberToObject(m, "flood_rx", s_mesh->getNumRecvFlood());
  cJSON_AddNumberToObject(m, "direct_rx", s_mesh->getNumRecvDirect());
  cJSON_AddNumberToObject(m, "flood_tx", s_mesh->getNumSentFlood());
  cJSON_AddNumberToObject(m, "direct_tx", s_mesh->getNumSentDirect());
  cJSON_AddNumberToObject(m, "adverts_sent", s_mesh->nAdverts);
  cJSON_AddNumberToObject(m, "air_time_s", s_mesh->getTotalAirTime() / 1000);
  cJSON_AddNumberToObject(m, "duty_cycle_pct", 100.0 / (1.0 + s_mesh->airtimeFactor));
  cJSON_AddNumberToObject(m, "free_packets", s_pool->getFreeCount());
  cJSON_AddNumberToObject(m, "stack_free_b", s_stackLow * sizeof(StackType_t));
  if (s_nextAdvertMs) cJSON_AddNumberToObject(m, "next_advert_s", (int32_t)(s_nextAdvertMs - millis()) / 1000);
  cJSON *b = cJSON_AddObjectToObject(m, "bridge");
  cJSON_AddBoolToObject(b, "enabled", s_mesh->bridgeOn);
  cJSON_AddNumberToObject(b, "port", BRIDGE_PORT);
  cJSON_AddNumberToObject(b, "tx", s_brTx);
  cJSON_AddNumberToObject(b, "rx", s_brRxN);
  cJSON_AddNumberToObject(b, "dup", s_brDup);
  cJSON_AddNumberToObject(b, "drop", s_brDrop);
  cJSON *pa = cJSON_AddArrayToObject(b, "peers");
  uint32_t now = millis();
  for (const BrPeer &p : s_brPeers) {
    if (!p.ip || now - p.lastMs >= BRIDGE_PEER_TTL_MS) continue;
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "ip", IPAddress(p.ip).toString().c_str());
    cJSON_AddNumberToObject(e, "age_s", (now - p.lastMs) / 1000);
    cJSON_AddNumberToObject(e, "rx", p.rx);
    cJSON_AddItemToArray(pa, e);
  }
  cJSON *na = cJSON_AddArrayToObject(m, "neighbours");
  for (const Neighbour &n : s_neigh) {
    if (!n.used) continue;
    cJSON *e = cJSON_CreateObject();
    char pk[13];
    for (int i = 0; i < 6; i++) snprintf(pk + 2 * i, 3, "%02x", n.pub[i]);
    cJSON_AddStringToObject(e, "name", n.name);
    cJSON_AddStringToObject(e, "key", pk);
    cJSON_AddStringToObject(e, "type", advTypeName(n.type));
    cJSON_AddNumberToObject(e, "hops", n.hops);
    cJSON_AddBoolToObject(e, "via_bridge", n.viaBridge);
    if (!n.hops && !n.viaBridge) {
      cJSON_AddNumberToObject(e, "rssi", n.rssi);
      cJSON_AddNumberToObject(e, "snr", n.snr);
    }
    cJSON_AddNumberToObject(e, "age_s", (now - n.lastMs) / 1000);
    cJSON_AddNumberToObject(e, "adverts", n.adverts);
    cJSON_AddItemToArray(na, e);
  }
}

// serial: lora mesh | lora mesh advert [local] | lora mesh neighbours
String meshConsole(const String &argsIn) {
  String a = argsIn;
  a.trim();
  if (!s_mesh) return "ERR MeshCore is not running (lora.mode meshcore, and the radio ready)";
  if (a == "advert" || a == "advert local") {
    s_mesh->sendSelfAdvert(a == "advert");
    return a == "advert" ? "OK flood advert queued" : "OK zero-hop advert queued";
  }
  cJSON *root = cJSON_CreateObject();
  meshStatusJson(root);
  cJSON *m = cJSON_GetObjectItem(root, "meshcore");
  cJSON *pick = (a == "neighbours" || a == "neighbors") ? cJSON_GetObjectItem(m, "neighbours") : m;
  if (!a.isEmpty() && pick == m && a != "status") {
    cJSON_Delete(root);
    return "ERR usage: lora mesh [status] | lora mesh advert [local] | lora mesh neighbours";
  }
  char *s = cJSON_PrintUnformatted(pick);
  String out = s ? s : "{}";
  if (s) cJSON_free(s);
  cJSON_Delete(root);
  return out;
}

#endif
