// Optional LoRa radio (RC32: Semtech LR2021 / Waveshare Core2021-HF-M; XIAO: SX1262 / Seeed Wio-SX1262). See lora.h.
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include "lora.h"
#include "logbuf.h"
#include "netmgr.h"
#include "clients.h"
#include "cJSON.h"
#include "mmwlan.h"
#include "mmregdb.h"
#include <esp_mac.h>
#include <esp_system.h>
#include <esp_attr.h>

// ---- Regions (compiled on every board: config validation uses them) -------------------------
// Conducted limits, capped at the module's 22 dBm. 902-928 MHz: FCC 15.247 / ISED RSS-247 / AU and
// NZ class licences allow 30 dBm. EU / GB 863-870 MHz: 25 mW ERP (14 dBm) in general, 500 mW ERP in
// 869.40-869.65 MHz (10 % duty cycle). India 865-867 MHz: 1 W. Japan 920.6-923.4 MHz (ARIB STD-T108):
// 20 mW. Korea 920.9-923.3 MHz: 25 mW.
// defKhz: ping default; linkKhz: FLRC link default (EU: 868.0-868.6 MHz, the 600 kHz sub-band an
// FLRC signal fits in). The 902-928 MHz regions pick a band edge instead (loraRf).
static const LoraRegion kRegions[] = {
  {"US", 902000, 928000, 925000, 22, 0, 0, 0},
  {"CA", 902000, 928000, 925000, 22, 0, 0, 0},
  {"AU", 915000, 928000, 925000, 22, 0, 0, 0},
  {"NZ", 915000, 928000, 925000, 22, 0, 0, 0},
  {"EU", 863000, 870000, 869525, 14, 869400, 869650, 22},
  {"GB", 863000, 870000, 869525, 14, 869400, 869650, 22},
  {"IN", 865000, 867000, 866000, 22, 0, 0, 0},
  {"JP", 920600, 923400, 922000, 13, 0, 0, 0},
  {"KR", 920900, 923300, 922100, 14, 0, 0, 0},
};
static uint32_t linkDefaultKhz(const LoraRegion &r) { return r.hpLoKhz ? 868300 : r.defKhz; }

// MeshCore radio presets (what the MeshCore apps offer for the region; every node of one mesh must
// use the same four values). IN / JP / KR have no community preset: these are only starting points.
struct McPreset { const char *code; uint32_t freqKhz, bwHz; uint8_t sf, cr; const char *name; };
static const McPreset kMcPresets[] = {
  {"US", 910525, 62500, 7, 5, "MeshCore USA/Canada"},
  {"CA", 910525, 62500, 7, 5, "MeshCore USA/Canada"},
  {"EU", 869618, 62500, 8, 8, "MeshCore EU/UK (narrow)"},
  {"GB", 869618, 62500, 8, 8, "MeshCore EU/UK (narrow)"},
  {"AU", 915800, 250000, 10, 5, "MeshCore Australia"},
  {"NZ", 917375, 250000, 11, 5, "MeshCore New Zealand"},
  {"IN", 866000, 250000, 10, 5, "IN (no MeshCore preset)"},
  {"JP", 922000, 125000, 10, 5, "JP (no MeshCore preset)"},
  {"KR", 922100, 125000, 10, 5, "KR (no MeshCore preset)"},
};

// FLRC bit rate (kbps) -> occupied bandwidth (kHz), LR2021 datasheet
static uint32_t flrcBwKhz(uint16_t kbps) {
  switch (kbps) {
    case 260: case 325: return 444;
    case 520: return 769;
    case 650: return 888;
    case 1040: case 1300: return 1333;
    case 2080: return 2222;
    case 2600: return 2666;
    default: return 0;
  }
}

bool loraBoardHas() { return HLR_HAS_LORA; }
const char *loraChip() { return HLR_LORA_CHIP; }

const LoraRegion *loraRegionFor(const char *r) {
  for (const LoraRegion &x : kRegions)
    if (!strcmp(r, x.code)) return &x;
  return nullptr;
}

// The higher limit of a sub-band applies only when the whole signal is inside it.
static int8_t maxDbmFor(const LoraRegion &r, uint32_t f, uint32_t bwHz) {
  uint32_t half = (bwHz / 2 + 999) / 1000;
  if (r.hpLoKhz && f >= r.hpLoKhz + half && f + half <= r.hpHiKhz) return r.hpMaxDbm;
  return r.maxDbm;
}
int8_t loraMaxDbm(const LoraRegion &r, uint32_t f) { return maxDbmFor(r, f, 0); }

// Centre and width of the configured HaLow channel (kHz), false if it is not in the regulatory DB.
static bool halowChannelKhz(const RouterConfig &c, uint32_t &centre, uint32_t &width) {
  const struct mmwlan_s1g_channel_list *cl = mmwlan_lookup_regulatory_domain(get_regulatory_db(), c.halow.region);
  if (!cl) return false;
  for (unsigned i = 0; i < cl->num_channels; i++) {
    const auto &ch = cl->channels[i];
    if (ch.s1g_chan_num == c.halow.channel && (!c.halow.bwMhz || ch.bw_mhz == c.halow.bwMhz)) {
      centre = ch.centre_freq_hz / 1000;
      width = (uint32_t)ch.bw_mhz * 1000;
      return true;
    }
  }
  return false;
}

bool loraRf(const RouterConfig &c, LoraRf &rf) {
  const LoraCfg &l = c.lora;
  rf = LoraRf();
  rf.mode = l.mode;
  rf.dbm = l.txDbm;
  rf.syncWord = l.syncWord;
  const LoraRegion *r = loraRegionFor(c.halow.region);
  if (l.mode == LORA_MESHCORE) {
    const McPreset *p = nullptr;
    for (const McPreset &x : kMcPresets)
      if (!strcmp(c.halow.region, x.code)) p = &x;
    rf.syncWord = 0x12;   // MeshCore: RADIOLIB_LR2021_LORA_SYNC_WORD_PRIVATE
    rf.freqKhz = l.mcFreqKhz ? l.mcFreqKhz : p ? p->freqKhz : 0;
    rf.bwHz = l.mcBwHz ? l.mcBwHz : p ? p->bwHz : 125000;
    rf.sf = l.mcSf ? l.mcSf : p ? p->sf : 10;
    rf.cr = l.mcCr ? l.mcCr : p ? p->cr : 5;
    if (p && !(l.mcFreqKhz && l.mcBwHz && l.mcSf && l.mcCr)) rf.preset = p->name;
    return rf.freqKhz && r;
  }
  if (l.mode == LORA_LINK && (l.linkModem == LINK_MODEM_FLRC || (l.linkModem == LINK_MODEM_AUTO && !HLR_LORA_SX1262))) {
    rf.flrc = true;
    rf.flrcKbps = l.flrcKbps;
    rf.bwHz = flrcBwKhz(l.flrcKbps) * 1000;
  } else {
    rf.bwHz = (uint32_t)l.bwKhz * 1000;
    rf.sf = l.sf;
    rf.cr = l.cr;
  }
  if (l.freqKhz) { rf.freqKhz = l.freqKhz; return r; }
  if (!r) return false;
  // 902-928 MHz shares the whole band with HaLow: take the edge farther from the HaLow channel
  // (a HaLow client uses the channel the BASE picks; its own stored channel is the best guess).
  uint32_t centre, width;
  if (r->hiKhz == 928000 && halowChannelKhz(c, centre, width)) {
    uint32_t half = rf.bwHz / 2000 + 100;   // half bandwidth + 100 kHz margin
    uint32_t lo = r->loKhz + half, hi = r->hiKhz - half;
    rf.freqKhz = (centre - lo > hi - centre) ? lo : hi;
  } else {
    rf.freqKhz = l.mode == LORA_LINK ? linkDefaultKhz(*r) : r->defKhz;
  }
  return true;
}

uint32_t loraEffectiveFreqKhz(const RouterConfig &c) {
  LoraRf rf;
  loraRf(c, rf);
  return rf.freqKhz;
}

static String khzStr(uint32_t hz) {   // 62500 -> "62.5", 125000 -> "125"
  return hz % 1000 ? String(hz / 1000.0, 1) : String(hz / 1000);
}

bool loraValidate(const RouterConfig &c, String &err) {
  const LoraCfg &l = c.lora;
  if (!l.enabled) return true;
  if (!loraBoardHas()) { err = "LoRa is not available on this board (no free GPIOs for the module)"; return false; }
  const LoraRegion *r = loraRegionFor(c.halow.region);
  if (!r) { err = String("LoRa has no frequency plan for HaLow region ") + c.halow.region; return false; }
  LoraRf rf;
  loraRf(c, rf);
  if (l.mode != LORA_MESHCORE && !rf.flrc && l.bwKhz != 125 && l.bwKhz != 250 && l.bwKhz != 500) { err = "LoRa bandwidth must be 125, 250 or 500 kHz"; return false; }
  if (l.mode == LORA_LINK) {
    if (HLR_LORA_SX1262 && l.linkModem == LINK_MODEM_FLRC) { err = "the SX1262 has no FLRC modem: lora.link.modem must be lora (or auto)"; return false; }
    if (rf.flrc && !flrcBwKhz(l.flrcKbps)) { err = "lora.link.flrc_kbps must be 260, 325, 520, 650, 1040, 1300, 2080 or 2600"; return false; }
    size_t kl = strlen(l.linkKey);
    if (kl && kl < 8) { err = "lora.link.key must be at least 8 characters (or empty: derived from the HaLow SSID and password)"; return false; }
    if (!kl && !c.halow.pass[0]) { err = "the LoRa link needs a key (lora.link.key) when the HaLow network is open"; return false; }
  }
  const char *what = rf.flrc ? "FLRC" : "LoRa";
  uint32_t f = rf.freqKhz, half = (rf.bwHz / 2 + 999) / 1000;
  if (f < r->loKhz + half || f > r->hiKhz - half) {
    err = String(what) + " frequency " + String(f) + " kHz is outside region " + c.halow.region + " (" + String(r->loKhz + half) +
          "-" + String(r->hiKhz - half) + " kHz at " + khzStr(rf.bwHz) + " kHz bandwidth)";
    return false;
  }
  int8_t mx = maxDbmFor(*r, f, rf.bwHz);
  if (l.txDbm > mx) {
    err = "LoRa TX power " + String(l.txDbm) + " dBm is above the " + String(mx) + " dBm limit for region " + c.halow.region +
          " at " + String(f) + " kHz";
    return false;
  }
#if HLR_LORA_SX1262
  // XIAO: the radio is a second device on the HaLow module's SPI bus; the HaLow module's own control
  // pins, BOOT 0, USB 19/20 and flash/PSRAM 26-37 are taken.
  static const int8_t reserved[] = {0, CONFIG_MM_RESET_N, CONFIG_MM_SPI_CS, CONFIG_MM_SPI_IRQ, CONFIG_MM_WAKE, CONFIG_MM_BUSY, 19, 20,
                                    26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37};
  static const char *const kReservedText = "HaLow module control pins, BOOT 0, USB 19/20, flash/PSRAM 26-37";
  if (l.pinSck != CONFIG_MM_SPI_SCK || l.pinMosi != CONFIG_MM_SPI_MOSI || l.pinMiso != CONFIG_MM_SPI_MISO) {
    err = "LoRa shares the HaLow module's SPI bus: its SCK/MOSI/MISO must be " + String(CONFIG_MM_SPI_SCK) + "/" + String(CONFIG_MM_SPI_MOSI) +
          "/" + String(CONFIG_MM_SPI_MISO);
    return false;
  }
#else
  if (l.irqDio != 7 && l.irqDio != 8 && l.irqDio != 11) { err = "LoRa IRQ DIO must be 7, 8 or 11 (the DIOs the Core2021 module breaks out)"; return false; }
  // GPIOs: the same reserved set as Ethernet (HaLow 1,3,8-14, BOOT 0, USB 19/20, flash/PSRAM 26-37)
  static const int8_t reserved[] = {0, 1, 3, 8, 9, 10, 11, 12, 13, 14, 19, 20, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37};
  static const char *const kReservedText = "HaLow 1,3,8-14, BOOT 0, USB 19/20, flash/PSRAM 26-37";
#endif
  const bool sharedBus = HLR_LORA_SX1262;   // the bus pins are the HaLow module's own (checked above)
  const int8_t pins[8] = {l.pinNss, l.pinRst, l.pinBusy, l.pinIrq, l.pinSck, l.pinMosi, l.pinMiso, l.pinRxen};
  const char *pn[8] = {"NSS", "RESET", "BUSY", "IRQ", "SCK", "MOSI", "MISO", "RXEN"};
  for (int i = 0; i < 8; i++) {
    int p = pins[i];
    if (i == 7 && p < 0) continue;   // no RF switch pin
    bool bad = p < 0 || p > 48 || !GPIO_IS_VALID_GPIO(p);
    if (!(sharedBus && i >= 4 && i <= 6))
      for (int8_t q : reserved) bad |= p == q;
    if (bad) {
      err = String("LoRa ") + pn[i] + " pin " + p + " is reserved (" + kReservedText + ") or invalid";
      return false;
    }
    for (int j = 0; j < i; j++)
      if (p == pins[j]) { err = String("LoRa ") + pn[i] + " and " + pn[j] + " use the same GPIO"; return false; }
  }
  if (c.eth.mode != ETH_OFF && c.eth.chip == ETH_CHIP_W5100) {
    err = "LoRa cannot share the SPI bus with a W5100 (it never releases MISO): use a W5500, or turn Ethernet off";
    return false;
  }
  if (c.eth.mode != ETH_OFF) {
    // one SPI3 bus: the bus pins are the Ethernet ones, the control pins must not collide with Ethernet's
    if (l.pinSck != c.eth.pinSck || l.pinMosi != c.eth.pinMosi || l.pinMiso != c.eth.pinMiso) {
      err = "LoRa shares the SPI bus with Ethernet: its SCK/MOSI/MISO must be the Ethernet ones (" + String(c.eth.pinSck) + "/" +
            String(c.eth.pinMosi) + "/" + String(c.eth.pinMiso) + ") while Ethernet is on";
      return false;
    }
    const int8_t ep[3] = {c.eth.pinCs, c.eth.pinRst, c.eth.pinInt};
    const char *en[3] = {"CS", "RST", "INT"};
    for (int i = 0; i < 4; i++)
      for (int j = 0; j < 3; j++)
        if (ep[j] >= 0 && pins[i] == ep[j]) {
          err = String("LoRa ") + pn[i] + " and Ethernet " + en[j] + " use the same GPIO " + String(pins[i]);
          return false;
        }
  }
  return true;
}

// ---- Radio ------------------------------------------------------------------------------------
#if HLR_HAS_LORA
#include <SPI.h>
#include <RadioLib.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include "lora_mesh.h"
#if HLR_LORA_SX1262
#include <driver/spi_master.h>
#include <driver/gpio.h>
#endif

enum LoraState : uint8_t { LS_OFF = 0, LS_WAIT, LS_NOT_FOUND, LS_ERROR, LS_READY, LS_SKIPPED };
static const char *const kStateName[] = {"off", "starting", "not_found", "error", "ready", "skipped"};

static const uint32_t START_DELAY_MS = 3000;   // after boot: the network comes up first
static const uint32_t INIT_MAGIC = 0x4C6F5261;  // "LoRa"
// Set while the radio is being brought up; still set at the next boot means that bring-up crashed
// the firmware: LoRa then stays off for one boot (no boot loop from a broken module or driver).
RTC_NOINIT_ATTR static uint32_t s_initMark;

static Module *s_mod = nullptr;
static PhysicalLayer *s_radio = nullptr;   // the chip, through RadioLib's common interface
#if HLR_LORA_SX1262
static SX1262 *s_chip = nullptr;

// RadioLib HAL for the XIAO: the SX1262 is a second device on SPI2, the bus the Morse HaLow driver
// set up (D8/D9/D10). The Morse driver holds the bus (spi_device_acquire_bus) for as long as its
// chip select is low, so taking the bus per RadioLib transaction keeps the two apart. The bus is
// initialised here when HaLow has not done it yet (HaLow off); the Morse driver tolerates an
// initialised bus, and a bus with our device on it survives its deinit (spi_bus_free then fails).
// Hardware limit (Seeed HaLow module, 2026-12-07): a running MM6108 drives MISO even with its chip
// select high, so the SX1262 can only be read while HaLow is off (bringUp names that case).
class SharedSpiHal : public ArduinoHal {
 public:
  explicit SharedSpiHal(uint32_t hz) : hz_(hz) {}
  int16_t spiBegin() override {
    if (dev_) return RADIOLIB_ERR_NONE;
    spi_bus_config_t bc = {};
    bc.mosi_io_num = CONFIG_MM_SPI_MOSI;
    bc.miso_io_num = CONFIG_MM_SPI_MISO;
    bc.sclk_io_num = CONFIG_MM_SPI_SCK;
    bc.quadwp_io_num = -1;
    bc.quadhd_io_num = -1;
    bc.max_transfer_sz = 0;
    bc.flags = SPICOMMON_BUSFLAG_MASTER;
    esp_err_t e = spi_bus_initialize(SPI2_HOST, &bc, SPI_DMA_CH_AUTO);   // same settings as the Morse driver
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) { logf("lora: SPI2 bus init failed (%d)", (int)e); return RADIOLIB_ERR_SPI_CMD_FAILED; }
    if (e == ESP_OK) {
      // HaLow has not started (off): nobody drives the HaLow module's chip select, and a floating
      // one lets it answer on MISO too. Hold it deselected until the Morse driver takes the pin.
      gpio_set_direction((gpio_num_t)CONFIG_MM_SPI_CS, GPIO_MODE_OUTPUT);
      gpio_set_level((gpio_num_t)CONFIG_MM_SPI_CS, 1);
      gpio_set_direction((gpio_num_t)CONFIG_MM_RESET_N, GPIO_MODE_OUTPUT);   // and in reset: a running MM6108
      gpio_set_level((gpio_num_t)CONFIG_MM_RESET_N, 0);                      // may hold MISO (see docs/LORA.md)
    }
    spi_device_interface_config_t dc = {};
    dc.clock_speed_hz = (int)hz_;
    dc.mode = 0;
    dc.spics_io_num = -1;   // RadioLib drives NSS itself
    dc.queue_size = 1;
    e = spi_bus_add_device(SPI2_HOST, &dc, &dev_);
    if (e != ESP_OK) { logf("lora: SPI2 add device failed (%d)", (int)e); dev_ = nullptr; return RADIOLIB_ERR_SPI_CMD_FAILED; }
    return RADIOLIB_ERR_NONE;
  }
  void spiBeginTransaction() override { if (dev_) spi_device_acquire_bus(dev_, portMAX_DELAY); }
  int16_t spiTransfer(uint8_t *out, size_t len, uint8_t *in) override {
    if (!dev_) return RADIOLIB_ERR_SPI_CMD_FAILED;
    spi_transaction_t t = {};
    t.length = len * 8;
    t.tx_buffer = out;
    t.rx_buffer = in;
    return spi_device_polling_transmit(dev_, &t) == ESP_OK ? RADIOLIB_ERR_NONE : RADIOLIB_ERR_SPI_CMD_FAILED;
  }
  void spiEndTransaction() override { if (dev_) spi_device_release_bus(dev_); }
  int16_t spiEnd() override { return RADIOLIB_ERR_NONE; }   // the bus stays: HaLow uses it

 private:
  uint32_t hz_;
  spi_device_handle_t dev_ = nullptr;
};
static SharedSpiHal *s_hal = nullptr;
#else
static LR2021 *s_chip = nullptr;
#endif
static LoraState s_state = LS_OFF;
static String s_err;
static LoraRf s_rf;                 // what the radio was started with
static bool s_halowOverlap = false; // the radio frequency is inside the configured HaLow channel
static volatile bool s_irq = false;
static uint8_t s_id[3];   // last 3 bytes of the factory MAC: this unit's LoRa node id

// counters and last packet (ping / link modes; MeshCore keeps its own)
static uint32_t s_rx = 0, s_tx = 0, s_rxErr = 0, s_pingsAnswered = 0;
static float s_lastRssi = 0, s_lastSnr = 0;
static uint32_t s_lastRxMs = 0;
static char s_lastFrom[24] = "";
// last ping run
static uint32_t s_pingSent = 0, s_pingOk = 0, s_pingRttMs = 0;
static float s_peerRssi = 0, s_peerSnr = 0;   // how the peer heard our last answered ping
static char s_peerName[24] = "";

static void IRAM_ATTR onIrq() { s_irq = true; }

static String idStr(const uint8_t *id) {
  char b[7];
  snprintf(b, sizeof(b), "%02X%02X%02X", id[0], id[1], id[2]);
  return b;
}

// Our packets: "HLR" 1 type src[3] seq[2] ... In ping mode the private sync word 0x12 is the one
// MeshCore uses too, so its packets show up as "foreign"; Meshtastic (0x2B) and LoRaWAN (0x34) are
// not even demodulated. A link on FLRC has its own sync word; a link on LoRa uses lora.sync_word,
// and the link MAC keeps everyone else's packets out.
//   ping (1): ... name                       pong (2): ... dst[3] rssi(int8) snr*4(int8) name
//   link packets (3-6, link mode only): see "FLRC link" below
enum : uint8_t { PKT_VER = 1, PKT_PING = 1, PKT_PONG = 2, PKT_BEACON = 3, PKT_POLL = 4, PKT_CMD = 5, PKT_RESP = 6 };
static const size_t HDR = 10, LP_NAME_MAX = 20, MAC_LEN = 8;

static size_t buildPkt(uint8_t *b, uint8_t type, uint16_t seq) {
  memcpy(b, "HLR", 3);
  b[3] = PKT_VER;
  b[4] = type;
  memcpy(b + 5, s_id, 3);
  b[8] = seq & 0xFF;
  b[9] = seq >> 8;
  return HDR;
}

static size_t addName(uint8_t *b, size_t n) {
  size_t k = strnlen(cfg.sys.hostname, LP_NAME_MAX);
  memcpy(b + n, cfg.sys.hostname, k);
  return n + k;
}

static void nameFrom(char *dst, size_t cap, const uint8_t *p, size_t len, const uint8_t *id) {
  size_t k = 0;
  for (; k < len && k + 1 < cap; k++) dst[k] = (p[k] >= 0x20 && p[k] < 0x7F) ? (char)p[k] : '?';
  dst[k] = 0;
  if (!k) snprintf(dst, cap, "%s", idStr(id).c_str());
}

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

static void restartRx() {
  // standby first: the LR2021 stays in RX after readData, and startReceive in RX fails (-706)
  s_radio->standby();
  s_irq = false;
  int st = s_radio->startReceive();
  if (st != RADIOLIB_ERR_NONE) {
    s_state = LS_ERROR;
    s_err = "startReceive failed (" + String(st) + ")";
    logf("lora: %s", s_err.c_str());
  }
}

// RadioLib 8.0.0's blocking transmit() takes its timeout from getTimeOnAir(), which for FLRC returns
// seconds instead of microseconds (0): so start the transmission and wait for TX done here.
static int radioTransmit(const uint8_t *b, size_t n) {
  uint32_t toaUs = s_rf.flrc ? (uint32_t)(((uint64_t)n * 16 + 200) * 1000 / s_rf.flrcKbps)   // CR 1/2 + preamble, sync, header
                             : (uint32_t)s_radio->getTimeOnAir(n);
  uint32_t limitMs = toaUs / 500 + 50;   // twice the time on air + 50 ms
  s_irq = false;
  int st = s_radio->startTransmit(b, n);
  if (st != RADIOLIB_ERR_NONE) return st;
  uint32_t t0 = millis();
  while (!s_irq && millis() - t0 < limitMs) delay(1);
  bool done = s_irq;
  st = s_radio->finishTransmit();
  return done ? st : RADIOLIB_ERR_TX_TIMEOUT;
}

static bool sendPkt(const uint8_t *b, size_t n) {
  int st = radioTransmit(b, n);
  if (st == RADIOLIB_ERR_NONE) s_tx++;
  else logf("lora: transmit failed (%d)", st);
  restartRx();   // also clears the TX-done interrupt
  return st == RADIOLIB_ERR_NONE;
}

// ---- Link (FLRC or LoRa) ------------------------------------------------------------------
// Every link packet ends in an 8-byte MAC: HMAC-SHA256 under the link key (SHA-256 of a label and
// lora.link.key, or of the HaLow SSID and password when no key is set), truncated. A unit only
// listens to units with the same key.
//   beacon (3): nonce u32, ctr u32, chal u32, flags u8, role u8, wan u8, beacon_s u16, uptime_s u32,
//               fwlen u8, fw, name                       every lora.link.beacon_s, and on a poll
//   poll   (4): dst[3]                                    "beacon now" (fresh challenge)
//   cmd    (5): dst[3], chal u32, cmd u8                  chal = the target's latest challenge
//   resp   (6): dst[3], cmd_seq u16, status u8, text
// Beacons: nonce is random per boot, ctr counts up, so a recorded beacon is ignored once a newer one
// was heard. Commands: the target accepts a challenge once and then draws a new one, so a recorded
// command never runs twice.
enum : uint8_t { LF_HALOW_UP = 1, LF_WAN_UP = 2, LF_CMDS = 4 };
enum : uint8_t { LC_STATUS = 1, LC_REBOOT = 2, LC_HALOW = 3 };
enum : uint8_t { LR_OK = 0, LR_REFUSED = 1, LR_UNKNOWN = 2, LR_STALE = 3 };

struct LinkPeer {
  uint8_t id[3];
  bool used;
  char name[LP_NAME_MAX + 1];
  char fw[9];
  uint32_t nonce, ctr, chal;
  uint8_t flags, role, wan;
  uint16_t beaconS;
  uint32_t uptimeS;
  float rssi;
  uint32_t lastMs;
  bool lost;   // logged as lost (beacons stopped)
};
static const int MAX_PEERS = 8;
static LinkPeer s_peers[MAX_PEERS];
static uint8_t s_linkKey[32];
static uint32_t s_nonce, s_bctr = 0, s_chal;
static uint32_t s_nextBeaconMs = 0, s_lastPollAnswerMs = 0;
static uint8_t s_lastFlags = 0xFF;
static uint32_t s_beaconsTx = 0, s_beaconsRx = 0, s_authFail = 0, s_cmdsRx = 0, s_cmdsTx = 0;
static uint32_t s_rebootAtMs = 0;
static uint16_t s_seq = 0;   // header seq of the packets we send (ping keeps its own)

static void linkDeriveKey() {
  mbedtls_sha256_context c;
  mbedtls_sha256_init(&c);
  mbedtls_sha256_starts(&c, 0);
  static const char label[] = "HaLowRouter LoRa link v1";
  mbedtls_sha256_update(&c, (const uint8_t *)label, sizeof(label));
  if (cfg.lora.linkKey[0]) {
    mbedtls_sha256_update(&c, (const uint8_t *)"k", 1);
    mbedtls_sha256_update(&c, (const uint8_t *)cfg.lora.linkKey, strlen(cfg.lora.linkKey));
  } else {
    mbedtls_sha256_update(&c, (const uint8_t *)"h", 1);
    mbedtls_sha256_update(&c, (const uint8_t *)cfg.halow.ssid, strlen(cfg.halow.ssid) + 1);
    mbedtls_sha256_update(&c, (const uint8_t *)cfg.halow.pass, strlen(cfg.halow.pass));
  }
  mbedtls_sha256_finish(&c, s_linkKey);
  mbedtls_sha256_free(&c);
}

static void linkMac(const uint8_t *b, size_t n, uint8_t out[MAC_LEN]) {
  uint8_t full[32];
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), s_linkKey, sizeof(s_linkKey), b, n, full);
  memcpy(out, full, MAC_LEN);
}

static bool linkMacOk(const uint8_t *b, size_t n) {   // n includes the MAC
  if (n < HDR + MAC_LEN) return false;
  uint8_t m[MAC_LEN], d = 0;
  linkMac(b, n - MAC_LEN, m);
  for (size_t i = 0; i < MAC_LEN; i++) d |= m[i] ^ b[n - MAC_LEN + i];
  return d == 0;
}

static bool linkSend(uint8_t *b, size_t n) {   // appends the MAC (b has room for it)
  linkMac(b, n, b + n);
  return sendPkt(b, n + MAC_LEN);
}

static bool halowUp() {
  switch (cfg.halow.mode) {
    case HALOW_STA: case HALOW_MESH_POINT: return netUplinkLinked(WAN_HALOW);
    case HALOW_AP: case HALOW_MESH_GW: return netLanUp(CIF_HALOW);
    default: return false;
  }
}

static uint8_t linkFlags() {
  return (halowUp() ? LF_HALOW_UP : 0) | (netWanUp() ? LF_WAN_UP : 0) | (cfg.lora.linkCmds ? LF_CMDS : 0);
}

static const char *roleName(uint8_t r) {
  switch (r) {
    case HALOW_AP: return "base";
    case HALOW_STA: return "remote";
    case HALOW_MESH_GW: return "mesh_gateway";
    case HALOW_MESH_POINT: return "mesh_point";
    default: return "halow_off";
  }
}
static const char *wanName(uint8_t w) {
  switch (w) {
    case WAN_ETH: return "ethernet";
    case WAN_WIFI: return "wifi";
    case WAN_HALOW: return "halow";
    case WAN_USB: return "usb";   // older units decode it as "none"
    default: return "none";
  }
}

static void linkSendBeacon() {
  uint8_t b[HDR + 30 + LP_NAME_MAX + MAC_LEN];
  size_t n = buildPkt(b, PKT_BEACON, ++s_seq);
  uint8_t fl = linkFlags();
  put32(b + n, s_nonce);
  put32(b + n + 4, ++s_bctr);
  put32(b + n + 8, s_chal);
  b[n + 12] = fl;
  b[n + 13] = cfg.halow.mode;
  b[n + 14] = netWanUp() ? netActiveWan() : WAN_NONE;
  b[n + 15] = cfg.lora.beaconS & 0xFF;
  b[n + 16] = cfg.lora.beaconS >> 8;
  put32(b + n + 17, millis() / 1000);
  size_t fl8 = strnlen(FW_VERSION, 8);
  b[n + 21] = fl8;
  memcpy(b + n + 22, FW_VERSION, fl8);
  n = addName(b, n + 22 + fl8);
  if (linkSend(b, n)) s_beaconsTx++;
  s_lastFlags = fl;
  uint32_t iv = (uint32_t)cfg.lora.beaconS * 1000;
  s_nextBeaconMs = (millis() + iv - iv / 10 + esp_random() % (iv / 5 + 1)) | 1;   // +-10 % jitter
}

static LinkPeer *peerFind(const uint8_t *id, bool create) {
  LinkPeer *freeSlot = nullptr, *oldest = nullptr;
  for (LinkPeer &p : s_peers) {
    if (p.used && !memcmp(p.id, id, 3)) return &p;
    if (!p.used && !freeSlot) freeSlot = &p;
    if (p.used && (!oldest || (int32_t)(p.lastMs - oldest->lastMs) < 0)) oldest = &p;
  }
  if (!create) return nullptr;
  LinkPeer *p = freeSlot ? freeSlot : oldest;
  memset(p, 0, sizeof(*p));
  memcpy(p->id, id, 3);
  p->used = true;
  return p;
}

static LinkPeer *peerByName(const String &s) {
  for (LinkPeer &p : s_peers)
    if (p.used && (s.equalsIgnoreCase(p.name) || s.equalsIgnoreCase(idStr(p.id)))) return &p;
  return nullptr;
}

static uint32_t peerTimeoutMs(const LinkPeer &p) { return (uint32_t)(p.beaconS ? p.beaconS : 10) * 3000 + 5000; }

// One received packet: stats, answer pings / polls / commands, track link peers. Returns the packet
// type (0 = not ours / bad) and fills what the blocking callers (ping, cmd) wait for.
struct RxInfo {
  uint8_t type;
  uint16_t seq;
  uint8_t src[3];
  bool forMe;
  int8_t peerRssi, peerSnr4;   // pong
  uint16_t cmdSeq;             // resp
  uint8_t status;              // resp
  char name[48];               // ping / pong: peer name; resp: text
};

static void linkHandle(const uint8_t *b, size_t len, RxInfo &ri) {
  if (!linkMacOk(b, len)) {
    s_authFail++;
    ri.type = 0;
    return;
  }
  len -= MAC_LEN;
  const uint8_t *p = b + HDR;
  size_t pl = len - HDR;
  if (ri.type == PKT_BEACON && pl >= 22 && pl >= 22u + p[21]) {
    uint32_t nonce = get32(p), ctr = get32(p + 4);
    LinkPeer *pe = peerFind(ri.src, false);
    bool fresh = !pe || pe->nonce != nonce || ctr > pe->ctr;
    if (!fresh) { ri.type = 0; return; }   // replayed or duplicate
    bool isNew = !pe || pe->lost;
    uint8_t oldFlags = pe ? pe->flags : 0;
    if (!pe) pe = peerFind(ri.src, true);
    pe->nonce = nonce;
    pe->ctr = ctr;
    pe->chal = get32(p + 8);
    pe->flags = p[12];
    pe->role = p[13];
    pe->wan = p[14];
    pe->beaconS = p[15] | (p[16] << 8);
    pe->uptimeS = get32(p + 17);
    size_t fl = p[21] > 8 ? 8 : p[21];
    memcpy(pe->fw, p + 22, fl);
    pe->fw[fl] = 0;
    nameFrom(pe->name, sizeof(pe->name), p + 22 + p[21], pl - 22 - p[21], ri.src);
    pe->rssi = s_lastRssi;
    pe->lastMs = millis() | 1;
    pe->lost = false;
    s_beaconsRx++;
    snprintf(s_lastFrom, sizeof(s_lastFrom), "%s", pe->name);
    if (isNew)
      logf("lora link: peer %s (%s, %s) heard at %.0f dBm, HaLow %s", pe->name, idStr(pe->id).c_str(), roleName(pe->role),
           pe->rssi, (pe->flags & LF_HALOW_UP) ? "up" : "DOWN");
    else if ((oldFlags ^ pe->flags) & LF_HALOW_UP)
      logf("lora link: peer %s reports HaLow %s", pe->name, (pe->flags & LF_HALOW_UP) ? "up again" : "DOWN");
    return;
  }
  if (pl < 3) { ri.type = 0; return; }
  ri.forMe = !memcmp(p, s_id, 3);
  if (ri.type == PKT_POLL) {
    // at most one answer per second, so a flood of polls cannot take the channel
    if (ri.forMe && millis() - s_lastPollAnswerMs > 1000) {
      s_lastPollAnswerMs = millis();
      delay(5 + esp_random() % 20);
      linkSendBeacon();
    }
    return;
  }
  if (ri.type == PKT_CMD && pl >= 8) {
    if (!ri.forMe) return;
    uint32_t chal = get32(p + 3);
    uint8_t cmd = p[7], st = LR_OK;
    String text;
    s_cmdsRx++;
    LinkPeer *from = peerFind(ri.src, false);
    String whoS = from ? String(from->name) : idStr(ri.src);
    const char *who = whoS.c_str();
    if (chal != s_chal) {
      st = LR_STALE;
      text = "stale challenge";
    } else {
      s_chal = esp_random();   // each challenge runs one command
      if (cmd == LC_STATUS) {
        text = String("HaLow ") + (halowUp() ? "up" : "down") + ", uplink " + (netWanUp() ? wanName(netActiveWan()) : "down") +
               ", up " + String(millis() / 1000) + " s, fw " + FW_VERSION;
      } else if (!cfg.lora.linkCmds) {
        st = LR_REFUSED;
        text = "remote commands are off on this unit (lora.link.remote_cmds)";
      } else if (cmd == LC_REBOOT) {
        text = "rebooting";
        s_rebootAtMs = (millis() + 1500) | 1;
        logf("lora link: reboot requested by %s", who);
      } else if (cmd == LC_HALOW) {
        if (cfg.halow.mode == HALOW_STA) {
          bool ok = netHalowReassociate("lora link command", false);
          text = ok ? "HaLow reconnecting" : "HaLow reconnect not started";
          logf("lora link: HaLow reconnect requested by %s", who);
        } else {
          st = LR_REFUSED;
          text = "not a HaLow client";
        }
      } else {
        st = LR_UNKNOWN;
        text = "unknown command";
      }
    }
    uint8_t o[HDR + 6 + 64 + MAC_LEN];
    size_t n = buildPkt(o, PKT_RESP, ++s_seq);
    memcpy(o + n, ri.src, 3);
    o[n + 3] = ri.seq & 0xFF;
    o[n + 4] = ri.seq >> 8;
    o[n + 5] = st;
    size_t tl = text.length() > 64 ? 64 : text.length();
    memcpy(o + n + 6, text.c_str(), tl);
    delay(5);
    linkSend(o, n + 6 + tl);
    return;
  }
  if (ri.type == PKT_RESP && pl >= 6) {
    ri.cmdSeq = p[3] | (p[4] << 8);
    ri.status = p[5];
    size_t tl = pl - 6 < sizeof(ri.name) - 1 ? pl - 6 : sizeof(ri.name) - 1;
    for (size_t i = 0; i < tl; i++) ri.name[i] = (p[6 + i] >= 0x20 && p[6 + i] < 0x7F) ? (char)p[6 + i] : '?';
    ri.name[tl] = 0;
    return;
  }
  ri.type = 0;
}

static void linkTick() {
  uint32_t now = millis();
  if (s_rebootAtMs && (int32_t)(now - s_rebootAtMs) >= 0) {
    s_rebootAtMs = 0;
    netRestart(RST_REBOOT);
  }
  uint8_t fl = linkFlags();
  // beacon on schedule, and soon after our HaLow / uplink state changed (at most every 2 s)
  bool changed = fl != s_lastFlags && (int32_t)(s_nextBeaconMs - now) > 2000;
  if (changed) s_nextBeaconMs = (now + 2000) | 1;
  if (!s_nextBeaconMs || (int32_t)(now - s_nextBeaconMs) >= 0) linkSendBeacon();
  for (LinkPeer &p : s_peers)
    if (p.used && !p.lost && now - p.lastMs > peerTimeoutMs(p)) {
      p.lost = true;
      logf("lora link: peer %s lost (no beacon for %u s)", p.name, (unsigned)((now - p.lastMs) / 1000));
    }
}

static uint8_t handleRx(RxInfo &ri) {
  ri.type = 0;
  uint8_t b[128];
  size_t len = s_radio->getPacketLength();
  if (len > sizeof(b)) len = sizeof(b);
  int st = s_radio->readData(b, len);
  if (st != RADIOLIB_ERR_NONE) {
    s_rxErr++;
    restartRx();
    return 0;
  }
  s_rx++;
  s_lastRssi = s_radio->getRSSI();
  s_lastSnr = s_rf.flrc ? 0 : s_radio->getSNR();
  s_lastRxMs = millis() | 1;
  if (len < HDR || memcmp(b, "HLR", 3) || b[3] != PKT_VER || !memcmp(b + 5, s_id, 3)) {
    snprintf(s_lastFrom, sizeof(s_lastFrom), "(foreign, %u bytes)", (unsigned)len);
    restartRx();
    return 0;
  }
  ri.type = b[4];
  ri.seq = b[8] | (b[9] << 8);
  memcpy(ri.src, b + 5, 3);
  ri.forMe = false;
  ri.name[0] = 0;
  if (ri.type >= PKT_BEACON) {
    if (s_rf.mode == LORA_LINK) linkHandle(b, len, ri);
    else ri.type = 0;
    restartRx();
    return ri.type;
  }
  if (ri.type == PKT_PING) {
    nameFrom(ri.name, sizeof(ri.name), b + HDR, len - HDR, b + 5);
    snprintf(s_lastFrom, sizeof(s_lastFrom), "%s", ri.name);
    // answer after a short random wait, so two listeners rarely collide
    float rssi = s_lastRssi, snr = s_lastSnr;
    delay(20 + esp_random() % 150);
    uint8_t o[HDR + 5 + LP_NAME_MAX];
    size_t n = buildPkt(o, PKT_PONG, ri.seq);
    memcpy(o + n, b + 5, 3);
    o[n + 3] = (uint8_t)(int8_t)constrain((int)lroundf(rssi), -128, 127);
    o[n + 4] = (uint8_t)(int8_t)constrain((int)lroundf(snr * 4), -128, 127);
    n = addName(o, n + 5);
    if (sendPkt(o, n)) s_pingsAnswered++;
    return ri.type;
  }
  if (ri.type == PKT_PONG && len >= HDR + 5) {
    ri.forMe = !memcmp(b + HDR, s_id, 3);
    ri.peerRssi = (int8_t)b[HDR + 3];
    ri.peerSnr4 = (int8_t)b[HDR + 4];
    nameFrom(ri.name, sizeof(ri.name), b + HDR + 5, len - HDR - 5, b + 5);
    snprintf(s_lastFrom, sizeof(s_lastFrom), "%s", ri.name);
  }
  restartRx();
  return ri.type;
}

// Fast presence check before RadioLib: after a reset the LR2021 drops BUSY within ~300 ms. BUSY is
// pulled up here, so a missing module reads "stuck high" and fails in under a second (RadioLib's
// own detection would spend several seconds retrying).
static bool busyDrops(const LoraCfg &l) {
  pinMode(l.pinBusy, INPUT_PULLUP);
  pinMode(l.pinRst, OUTPUT);
  digitalWrite(l.pinRst, LOW);
  delay(5);
  digitalWrite(l.pinRst, HIGH);
  uint32_t t0 = millis();
  while (millis() - t0 < 700) {
    if (millis() - t0 > 20 && digitalRead(l.pinBusy) == LOW) return true;
    delay(5);
  }
  return false;
}

static void bringUp() {
  const LoraCfg &l = cfg.lora;
  loraRf(cfg, s_rf);
  uint32_t hc, hw;
  s_halowOverlap = cfg.halow.mode != HALOW_OFF && halowChannelKhz(cfg, hc, hw) &&
                   (uint32_t)abs((int32_t)(s_rf.freqKhz - hc)) < hw / 2 + s_rf.bwHz / 2000;
  if (cfg.eth.mode != ETH_OFF && netEthW5100()) {
    s_state = LS_ERROR;
    s_err = "not started: Ethernet found a W5100 on the shared SPI bus, and a W5100 never releases MISO (use a W5500 or turn Ethernet off)";
    logf("lora: %s", s_err.c_str());
    return;
  }
  if (!busyDrops(l)) {
    s_state = LS_NOT_FOUND;
    s_err = "no " HLR_LORA_CHIP " answered (BUSY GPIO" + String(l.pinBusy) + " stayed high after reset): check wiring and 3.3 V";
    logf("lora: %s", s_err.c_str());
    pinMode(l.pinBusy, INPUT);
    return;
  }
#if HLR_LORA_SX1262
  s_hal = new SharedSpiHal((uint32_t)l.spiMhz * 1000000u);
  pinMode(l.pinNss, OUTPUT);
  digitalWrite(l.pinNss, HIGH);
  s_mod = new Module(s_hal, l.pinNss, l.pinIrq, l.pinRst, l.pinBusy);
  s_chip = new SX1262(s_mod);
  s_chip->tcxoVoltage = RadioLibTCXOVoltage_t::Voltage1V8;   // Wio-SX1262: TCXO powered from DIO3 at 1.8 V
#else
  // SPI3: begun by the Ethernet driver with the same pins when Ethernet is on (begin() is then a
  // no-op), else begun here. Every user takes the SPIClass lock per transaction.
  SPIClass &spi = netEthSpi();
  spi.begin(l.pinSck, l.pinMiso, l.pinMosi);
  pinMode(l.pinNss, OUTPUT);
  digitalWrite(l.pinNss, HIGH);
  s_mod = new Module(l.pinNss, l.pinIrq, l.pinRst, l.pinBusy, spi, SPISettings((uint32_t)l.spiMhz * 1000000u, MSBFIRST, SPI_MODE0));
  s_chip = new LR2021(s_mod);
  s_chip->irqDioNum = l.irqDio;
  s_chip->tcxoVoltage = RadioLibTCXOVoltage_t::VoltageNone;   // the Core2021 has a 32 MHz crystal, no TCXO
#endif
  s_radio = s_chip;
  int st = RADIOLIB_ERR_UNKNOWN;
  s_initMark = INIT_MAGIC;
  // Each begin() pulses RESET. Now and then (about 1 boot in 25 on the bench) the LR2021 rejects a
  // setup command right after a warm reboot (-707, SPI command failed); a second attempt works, so
  // retry anything but a missing chip.
  for (int attempt = 0; attempt < 3; attempt++) {
    if (attempt) {
      logf("lora: " HLR_LORA_CHIP " setup attempt %d failed (RadioLib %d), retrying", attempt, st);
      delay(50);
    }
    if (s_rf.flrc) {
      ConfigFLRC_t fc;
      fc.frequency = s_rf.freqKhz * 1000u;
      fc.bitRate = (uint32_t)s_rf.flrcKbps * 1000u;
      fc.codingRate = RADIOLIB_FLRC_CR_1_2;   // the most robust one: this is the backup link
      fc.power = s_rf.dbm;
      fc.preambleLength = 32;
#if HLR_LORA_SX1262
      st = RADIOLIB_ERR_UNSUPPORTED;   // no FLRC modem (validation refuses it)
#else
      st = s_chip->beginFLRC(fc);
#endif
    } else {
      ConfigLoRa_t lc;
      lc.frequency = s_rf.freqKhz * 1000u;
      lc.bandwidth = s_rf.bwHz;
      lc.spreadingFactor = s_rf.sf;
      lc.codingRate = s_rf.cr;
      lc.syncWord = s_rf.syncWord;
      lc.power = s_rf.dbm;
      lc.preambleLength = l.mode == LORA_MESHCORE ? (s_rf.sf <= 8 ? 32 : 16) : 16;   // MeshCore's preambleLengthForSF
      st = s_chip->begin(lc);
#if HLR_LORA_SX1262
      // Wio-SX1262: DIO2 switches the antenna to TX, the RXEN GPIO enables the receive path
      if (st == RADIOLIB_ERR_NONE) st = s_chip->setDio2AsRfSwitch(true);
      if (st == RADIOLIB_ERR_NONE && l.pinRxen >= 0) s_chip->setRfSwitchPins(l.pinRxen, RADIOLIB_NC);
      if (st == RADIOLIB_ERR_NONE) st = s_chip->setCurrentLimit(140);   // full 22 dBm needs more than the 60 mA default
#endif
    }
    if (st == RADIOLIB_ERR_NONE || st == RADIOLIB_ERR_CHIP_NOT_FOUND || st == RADIOLIB_ERR_UNSUPPORTED) break;
  }
  s_initMark = 0;
  bool misoHeld = false;   // XIAO: something else drives the shared MISO line (the running HaLow module)
  if (HLR_LORA_SX1262 && st == RADIOLIB_ERR_CHIP_NOT_FOUND) {
    // what the chip answered for its version string (SX126x 0x0320, "SX1261 ..."): 00 / FF = nothing on MISO
    uint8_t v[16] = {0};
    s_mod->SPIreadRegisterBurst(0x0320, 16, v);
    char hex[16 * 3 + 1];
    for (int i = 0; i < 16; i++) snprintf(hex + i * 3, 4, "%02X ", v[i]);
    // is something else driving MISO? (high against the internal pull-down = yes)
    gpio_pulldown_en((gpio_num_t)l.pinMiso);
    delayMicroseconds(50);
    int misoDn = gpio_get_level((gpio_num_t)l.pinMiso);
    gpio_pulldown_dis((gpio_num_t)l.pinMiso);
    misoHeld = misoDn;
    logf("lora: version read gave %s(BUSY GPIO%d %s, MISO idle %s with pull-down)", hex, l.pinBusy, digitalRead(l.pinBusy) ? "high" : "low",
         misoDn ? "HIGH" : "low");
  }
  if (st != RADIOLIB_ERR_NONE) {
    s_state = st == RADIOLIB_ERR_CHIP_NOT_FOUND ? LS_NOT_FOUND : LS_ERROR;
    s_err = st == RADIOLIB_ERR_CHIP_NOT_FOUND ? String(HLR_LORA_CHIP " not found (wrong answer over SPI): check SCK/MOSI/MISO/NSS")
            : (st == -707 ? String(HLR_LORA_CHIP " setup failed (RadioLib -707): it resets but does not answer over SPI, check SCK/MOSI/MISO/NSS")
                          : HLR_LORA_CHIP " setup failed (RadioLib " + String(st) + ")");
    if (misoHeld)
      s_err = cfg.halow.mode != HALOW_OFF
                  ? "SX1262 not readable: the running HaLow module holds the shared MISO line (GPIO" + String(l.pinMiso) +
                        "), so on this board LoRa works only with HaLow off (or with a resistor in the HaLow module's MISO, see docs/LORA.md)"
                  : "SX1262 not readable: another device holds the shared MISO line (GPIO" + String(l.pinMiso) + ")";
    logf("lora: %s", s_err.c_str());
    return;
  }
  if (s_halowOverlap)
    logf("lora: warning: %.3f MHz is inside the HaLow channel (%.1f MHz, %u MHz wide): both radios will suffer", s_rf.freqKhz / 1000.0,
         hc / 1000.0, (unsigned)(hw / 1000));
  if (l.mode == LORA_MESHCORE) {
    String err;
#if HLR_LORA_SX1262
    const uint32_t rxInf = RADIOLIB_SX126X_RX_TIMEOUT_INF;
#else
    const uint32_t rxInf = RADIOLIB_LR2021_RX_TIMEOUT_INF;
#endif
    if (!meshStart(s_radio, rxInf, s_rf, err)) {
      s_state = LS_ERROR;
      s_err = "MeshCore did not start: " + err;
      logf("lora: %s", s_err.c_str());
      return;
    }
    s_state = LS_READY;
    s_err = "";
    logf("lora: " HLR_LORA_CHIP " ready, MeshCore repeater on %.3f MHz SF%u BW%s CR4/%u %d dBm%s%s", s_rf.freqKhz / 1000.0, s_rf.sf,
         khzStr(s_rf.bwHz).c_str(), s_rf.cr, s_rf.dbm, s_rf.preset ? ", preset " : "", s_rf.preset ? s_rf.preset : "");
    return;
  }
  s_radio->setIrqAction(onIrq);
  s_state = LS_READY;
  s_err = "";
  restartRx();
  if (s_state != LS_READY) return;
  if (s_rf.mode == LORA_LINK) {
    linkDeriveKey();
    s_nonce = esp_random();
    s_chal = esp_random();
    s_nextBeaconMs = (millis() + 500 + esp_random() % 1500) | 1;   // first beacon soon, units booted together spread out
    if (s_rf.flrc)
      logf("lora: " HLR_LORA_CHIP " ready, FLRC link on %.3f MHz %u kbps %d dBm, node %s, %s key", s_rf.freqKhz / 1000.0, s_rf.flrcKbps,
           s_rf.dbm, idStr(s_id).c_str(), cfg.lora.linkKey[0] ? "own" : "HaLow-derived");
    else
      logf("lora: " HLR_LORA_CHIP " ready, LoRa link on %.3f MHz SF%u BW%u CR4/%u %d dBm, node %s, %s key", s_rf.freqKhz / 1000.0, s_rf.sf,
           (unsigned)(s_rf.bwHz / 1000), s_rf.cr, s_rf.dbm, idStr(s_id).c_str(), cfg.lora.linkKey[0] ? "own" : "HaLow-derived");
  } else {
    logf("lora: " HLR_LORA_CHIP " ready, %.3f MHz SF%u BW%u CR4/%u %d dBm, node %s", s_rf.freqKhz / 1000.0, s_rf.sf,
         (unsigned)(s_rf.bwHz / 1000), s_rf.cr, s_rf.dbm, idStr(s_id).c_str());
  }
}

void loraBegin() {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  memcpy(s_id, mac + 3, 3);
  esp_reset_reason_t rr = esp_reset_reason();
  bool crashed = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT;
  if (s_initMark == INIT_MAGIC && crashed && cfg.lora.enabled) {
    s_initMark = 0;
    s_state = LS_SKIPPED;
    s_err = "skipped for this boot: the firmware crashed while starting the LoRa radio last time";
    logf("lora: %s", s_err.c_str());
    return;
  }
  s_initMark = 0;
  s_state = cfg.lora.enabled ? LS_WAIT : LS_OFF;
}

void loraLoop() {
  if (s_state == LS_WAIT) {
    if (millis() > START_DELAY_MS) bringUp();
    return;
  }
  if (s_state != LS_READY) return;
  if (s_rf.mode == LORA_MESHCORE) {
    meshLoop();
    return;
  }
  if (s_irq) {
    RxInfo ri;
    handleRx(ri);
  }
  if (s_rf.mode == LORA_LINK && s_state == LS_READY) linkTick();
}

static bool radioUsable(String &err) {
  if (s_state == LS_READY && s_rf.mode != LORA_MESHCORE) return true;
  if (s_state == LS_READY) err = "the radio runs MeshCore (lora.mode meshcore): ping and link commands need mode ping or link";
  else err = s_state == LS_OFF ? String("LoRa is disabled (lora.enabled)") : s_state == LS_WAIT ? String("LoRa is still starting") : s_err;
  return false;
}

bool loraPing(int n, uint32_t timeoutMs, String &json, String &err) {
  if (!radioUsable(err)) return false;
  if (n < 1 || n > 10) { err = "n must be 1-10"; return false; }
  static uint16_t seq = 0;
  int ok = 0;
  uint32_t rttSum = 0;
  cJSON *root = cJSON_CreateObject(), *arr = cJSON_AddArrayToObject(root, "replies");
  for (int i = 0; i < n; i++) {
    uint16_t sq = ++seq;
    uint8_t b[HDR + LP_NAME_MAX];
    size_t len = addName(b, buildPkt(b, PKT_PING, sq));
    uint32_t t0 = millis();
    s_pingSent++;
    if (!sendPkt(b, len)) { err = "transmit failed"; cJSON_Delete(root); return false; }
    bool got = false;
    while (!got && millis() - t0 < timeoutMs) {
      if (s_irq) {
        RxInfo ri;
        if (handleRx(ri) == PKT_PONG && ri.forMe && ri.seq == sq) {
          got = true;
          uint32_t rtt = millis() - t0;
          ok++;
          rttSum += rtt;
          s_pingOk++;
          s_pingRttMs = rtt;
          s_peerRssi = ri.peerRssi;
          s_peerSnr = ri.peerSnr4 / 4.0f;
          snprintf(s_peerName, sizeof(s_peerName), "%s", ri.name);
          cJSON *r = cJSON_CreateObject();
          cJSON_AddNumberToObject(r, "seq", sq);
          cJSON_AddStringToObject(r, "from", ri.name);
          cJSON_AddNumberToObject(r, "rtt_ms", rtt);
          cJSON_AddNumberToObject(r, "rssi", s_lastRssi);           // how we heard the pong
          cJSON_AddNumberToObject(r, "snr", s_lastSnr);
          cJSON_AddNumberToObject(r, "peer_rssi", ri.peerRssi);     // how the peer heard the ping
          cJSON_AddNumberToObject(r, "peer_snr", ri.peerSnr4 / 4.0);
          cJSON_AddItemToArray(arr, r);
        }
      }
      delay(2);
    }
    if (!got) {
      cJSON *r = cJSON_CreateObject();
      cJSON_AddNumberToObject(r, "seq", sq);
      cJSON_AddBoolToObject(r, "timeout", true);
      cJSON_AddItemToArray(arr, r);
    }
    if (i + 1 < n) delay(300);
  }
  cJSON_AddNumberToObject(root, "sent", n);
  cJSON_AddNumberToObject(root, "received", ok);
  if (ok) cJSON_AddNumberToObject(root, "avg_rtt_ms", rttSum / ok);
  char *s = cJSON_PrintUnformatted(root);
  json = s ? s : "{}";
  if (s) cJSON_free(s);
  cJSON_Delete(root);
  return true;
}

// Waits up to ms for a packet the predicate accepts; everything else is handled as usual.
// Air time of an n-byte packet in ms (FLRC: well under 10 ms for our sizes)
static uint32_t airMs(size_t n) { return s_rf.flrc ? 10 : (uint32_t)(s_radio->getTimeOnAir(n) / 1000); }

template <typename F> static bool waitFor(uint32_t ms, RxInfo &ri, F pred) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    if (s_irq && handleRx(ri) && pred(ri)) return true;
    delay(2);
  }
  return false;
}

bool loraLinkCmd(const String &peerIn, const String &cmdIn, String &json, String &err) {
  if (!radioUsable(err)) return false;
  if (s_rf.mode != LORA_LINK) { err = "link commands need lora.mode link"; return false; }
  uint8_t cmd = cmdIn == "status" ? LC_STATUS : cmdIn == "reboot" ? LC_REBOOT : cmdIn == "halow" ? LC_HALOW : 0;
  if (!cmd) { err = "command must be status, reboot or halow"; return false; }
  LinkPeer *pe = peerByName(peerIn);
  if (!pe) { err = "no link peer '" + peerIn + "' (node id or name of a unit whose beacons we heard)"; return false; }
  uint8_t id[3];
  memcpy(id, pe->id, 3);
  RxInfo ri;
  for (int attempt = 0; attempt < 2; attempt++) {
    // fresh challenge: poll, wait for its beacon
    uint8_t b[HDR + 8 + MAC_LEN];
    size_t n = buildPkt(b, PKT_POLL, ++s_seq);
    memcpy(b + n, id, 3);
    uint32_t ctrBefore = pe->ctr, nonceBefore = pe->nonce;
    linkSend(b, n + 3);
    waitFor(1000 + 2 * airMs(96), ri, [&](const RxInfo &r) { return r.type == PKT_BEACON && !memcmp(r.src, id, 3); });
    pe = peerFind(id, false);
    if (!pe) { err = "peer dropped from the table"; return false; }
    if (pe->ctr == ctrBefore && pe->nonce == nonceBefore && attempt == 0) continue;   // poll or beacon lost: once more
    n = buildPkt(b, PKT_CMD, ++s_seq);
    uint16_t cseq = s_seq;
    memcpy(b + n, id, 3);
    put32(b + n + 3, pe->chal);
    b[n + 7] = cmd;
    uint32_t t0 = millis();
    s_cmdsTx++;
    linkSend(b, n + 8);
    if (!waitFor(1300 + 2 * airMs(64), ri, [&](const RxInfo &r) { return r.type == PKT_RESP && r.forMe && r.cmdSeq == cseq && !memcmp(r.src, id, 3); }))
      continue;
    if (ri.status == LR_STALE && attempt == 0) continue;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "peer", pe->name);
    cJSON_AddStringToObject(root, "node_id", idStr(id).c_str());
    cJSON_AddStringToObject(root, "command", cmdIn.c_str());
    cJSON_AddBoolToObject(root, "ok", ri.status == LR_OK);
    cJSON_AddStringToObject(root, "reply", ri.name);
    cJSON_AddNumberToObject(root, "rtt_ms", millis() - t0);
    cJSON_AddNumberToObject(root, "rssi", s_lastRssi);
    char *s = cJSON_PrintUnformatted(root);
    json = s ? s : "{}";
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return true;
  }
  err = "no answer from " + String(pe ? pe->name : idStr(id).c_str()) + " over the LoRa link";
  return false;
}

void loraStatusJson(void *parent) {
  cJSON *o = cJSON_AddObjectToObject((cJSON *)parent, "lora");
  LoraRf rf = s_rf;
  if (s_state == LS_OFF || s_state == LS_WAIT || s_state == LS_SKIPPED) loraRf(cfg, rf);   // not started: what it would use
  cJSON_AddBoolToObject(o, "enabled", cfg.lora.enabled);
  cJSON_AddStringToObject(o, "mode", loraModeName(rf.mode));
  cJSON_AddStringToObject(o, "state", kStateName[s_state]);
  if (s_err.length()) cJSON_AddStringToObject(o, "error", s_err.c_str());
  cJSON_AddBoolToObject(o, "detected", s_state == LS_READY);
  cJSON_AddStringToObject(o, "chip", HLR_LORA_CHIP);
  cJSON_AddStringToObject(o, "node_id", idStr(s_id).c_str());
  cJSON_AddStringToObject(o, "region", cfg.halow.region);
  cJSON_AddStringToObject(o, "modem", rf.flrc ? "flrc" : "lora");
  cJSON_AddNumberToObject(o, "freq_khz", rf.freqKhz);
  cJSON_AddNumberToObject(o, "bw_khz", rf.bwHz / 1000.0);
  if (rf.flrc) {
    cJSON_AddNumberToObject(o, "flrc_kbps", rf.flrcKbps);
  } else {
    cJSON_AddNumberToObject(o, "sf", rf.sf);
    cJSON_AddNumberToObject(o, "cr", rf.cr);
  }
  if (rf.preset) cJSON_AddStringToObject(o, "preset", rf.preset);
  cJSON_AddNumberToObject(o, "tx_dbm", rf.dbm);
  cJSON_AddBoolToObject(o, "halow_overlap", s_halowOverlap);
  if (rf.mode == LORA_MESHCORE) {
    if (s_state == LS_READY) meshStatusJson(o);
    return;
  }
  cJSON_AddNumberToObject(o, "rx_packets", s_rx);
  cJSON_AddNumberToObject(o, "rx_errors", s_rxErr);
  cJSON_AddNumberToObject(o, "tx_packets", s_tx);
  cJSON_AddNumberToObject(o, "pings_answered", s_pingsAnswered);
  if (s_lastRxMs) {
    cJSON_AddNumberToObject(o, "last_rssi", s_lastRssi);
    if (rf.flrc) cJSON_AddNullToObject(o, "last_snr");
    else cJSON_AddNumberToObject(o, "last_snr", s_lastSnr);
    cJSON_AddNumberToObject(o, "last_rx_age_s", (millis() - s_lastRxMs) / 1000);
    cJSON_AddStringToObject(o, "last_from", s_lastFrom);
  } else {
    cJSON_AddNullToObject(o, "last_rssi");
    cJSON_AddNullToObject(o, "last_snr");
  }
  cJSON *p = cJSON_AddObjectToObject(o, "ping");
  cJSON_AddNumberToObject(p, "sent", s_pingSent);
  cJSON_AddNumberToObject(p, "ok", s_pingOk);
  if (s_pingOk) {
    cJSON_AddNumberToObject(p, "last_rtt_ms", s_pingRttMs);
    cJSON_AddNumberToObject(p, "peer_rssi", s_peerRssi);
    cJSON_AddNumberToObject(p, "peer_snr", s_peerSnr);
    cJSON_AddStringToObject(p, "peer", s_peerName);
  }
  if (rf.mode != LORA_LINK) return;
  cJSON *lk = cJSON_AddObjectToObject(o, "link");
  cJSON_AddStringToObject(lk, "key", cfg.lora.linkKey[0] ? "own" : "halow");
  cJSON_AddBoolToObject(lk, "remote_cmds", cfg.lora.linkCmds);
  cJSON_AddNumberToObject(lk, "beacon_s", cfg.lora.beaconS);
  cJSON_AddNumberToObject(lk, "beacons_tx", s_beaconsTx);
  cJSON_AddNumberToObject(lk, "beacons_rx", s_beaconsRx);
  cJSON_AddNumberToObject(lk, "auth_fail", s_authFail);
  cJSON_AddNumberToObject(lk, "cmds_rx", s_cmdsRx);
  cJSON_AddNumberToObject(lk, "cmds_tx", s_cmdsTx);
  cJSON *arr = cJSON_AddArrayToObject(lk, "peers");
  uint32_t now = millis();
  for (const LinkPeer &pe : s_peers) {
    if (!pe.used) continue;
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "node_id", idStr(pe.id).c_str());
    cJSON_AddStringToObject(e, "name", pe.name);
    cJSON_AddStringToObject(e, "role", roleName(pe.role));
    cJSON_AddStringToObject(e, "fw", pe.fw);
    cJSON_AddBoolToObject(e, "online", !pe.lost && now - pe.lastMs <= peerTimeoutMs(pe));
    cJSON_AddNumberToObject(e, "age_s", (now - pe.lastMs) / 1000);
    cJSON_AddNumberToObject(e, "rssi", pe.rssi);
    cJSON_AddBoolToObject(e, "halow_up", pe.flags & LF_HALOW_UP);
    cJSON_AddBoolToObject(e, "wan_up", pe.flags & LF_WAN_UP);
    cJSON_AddStringToObject(e, "wan", wanName(pe.wan));
    cJSON_AddBoolToObject(e, "remote_cmds", pe.flags & LF_CMDS);
    cJSON_AddNumberToObject(e, "uptime_s", pe.uptimeS + (now - pe.lastMs) / 1000);
    cJSON_AddItemToArray(arr, e);
  }
}

#else   // no LoRa on this board

void loraBegin() {}
void loraLoop() {}
void loraStatusJson(void *parent) {
  cJSON *o = cJSON_AddObjectToObject((cJSON *)parent, "lora");
  cJSON_AddBoolToObject(o, "enabled", false);
  cJSON_AddStringToObject(o, "state", "unsupported");
}
bool loraPing(int, uint32_t, String &, String &err) {
  err = "LoRa is not available on this board";
  return false;
}
bool loraLinkCmd(const String &, const String &, String &, String &err) {
  err = "LoRa is not available on this board";
  return false;
}
static String meshConsole(const String &) { return "ERR LoRa is not available on this board"; }

#endif

// serial: lora | lora ping [n] [timeout_ms] | lora cmd <peer> <status|reboot|halow> | lora mesh ...
#if HLR_LORA_SX1262
// `lora probe` (XIAO): finds the SX1262's control pins without RadioLib or the SPI driver. Needs LoRa
// off and HaLow off (it takes the SPI pins over as plain GPIOs; reboot afterwards). For GPIO 38-42 it
// reports which ones something drives (same level with pull-up and pull-down), then tries every
// undriven one as NSS, bit-banging the SX126x version read (register 0x0320, "SX1261 ...") with both
// MOSI/MISO orders on D9/D10.
static uint8_t bbByte(int sck, int mosi, int miso, uint8_t v) {
  uint8_t r = 0;
  for (int b = 7; b >= 0; b--) {
    digitalWrite(mosi, (v >> b) & 1);
    delayMicroseconds(3);
    digitalWrite(sck, HIGH);
    delayMicroseconds(3);
    r = (r << 1) | (digitalRead(miso) ? 1 : 0);
    digitalWrite(sck, LOW);
  }
  return r;
}
static String loraProbe(bool holdReset) {
  if (cfg.lora.enabled || cfg.halow.mode != HALOW_OFF)
    return "ERR lora probe needs lora.enabled false and halow.mode off (it takes the SPI pins over; reboot afterwards)";
  pinMode(CONFIG_MM_SPI_CS, OUTPUT);
  digitalWrite(CONFIG_MM_SPI_CS, HIGH);   // HaLow module deselected
  pinMode(CONFIG_MM_RESET_N, OUTPUT);
  digitalWrite(CONFIG_MM_RESET_N, holdReset ? LOW : HIGH);   // in reset, or running (`lora probe run`)
  delay(holdReset ? 5 : 50);
  String out;
  bool driven[49] = {false};
  for (int p = 38; p <= 42; p++) {
    pinMode(p, INPUT_PULLUP);
    delay(2);
    int up = digitalRead(p);
    pinMode(p, INPUT_PULLDOWN);
    delay(2);
    int dn = digitalRead(p);
    pinMode(p, INPUT);
    driven[p] = up == dn;
    out += "GPIO" + String(p) + (driven[p] ? (up ? " held high" : " held low") : " floating") + "\n";
  }
  const int sck = CONFIG_MM_SPI_SCK;
  const int buses[2][2] = {{CONFIG_MM_SPI_MOSI, CONFIG_MM_SPI_MISO}, {CONFIG_MM_SPI_MISO, CONFIG_MM_SPI_MOSI}};
  for (auto &bus : buses) {
    int mosi = bus[0], miso = bus[1];
    for (int nss = 38; nss <= 42; nss++) {
      if (driven[nss]) continue;
      for (int p : {sck, mosi, miso}) gpio_reset_pin((gpio_num_t)p);
      pinMode(sck, OUTPUT);
      digitalWrite(sck, LOW);
      pinMode(mosi, OUTPUT);
      pinMode(miso, INPUT_PULLDOWN);
      pinMode(nss, OUTPUT);
      digitalWrite(nss, HIGH);
      delayMicroseconds(200);
      digitalWrite(nss, LOW);
      delayMicroseconds(20);
      const uint8_t cmd[4] = {0x1D, 0x03, 0x20, 0x00};
      uint8_t st[4], v[16];
      for (int i = 0; i < 4; i++) st[i] = bbByte(sck, mosi, miso, cmd[i]);
      for (int i = 0; i < 16; i++) v[i] = bbByte(sck, mosi, miso, 0);
      digitalWrite(nss, HIGH);
      pinMode(nss, INPUT);
      char line[160];
      int k = snprintf(line, sizeof(line), "mosi %d miso %d nss %d: st %02X %02X %02X %02X ver ", mosi, miso, nss, st[0], st[1], st[2], st[3]);
      for (int i = 0; i < 16 && k < (int)sizeof(line) - 2; i++) line[k++] = (v[i] >= 0x20 && v[i] < 0x7F) ? (char)v[i] : '.';
      line[k] = 0;
      out += String(line) + "\n";
    }
  }
  return out + "OK probe done: reboot before using HaLow or LoRa";
}
#endif

#if HLR_LORA_SX1262
// `lora diag` (XIAO, LoRa on): reads the SX1262 version through the normal SPI path, then again with
// the MM6108 held in reset for a moment, and samples MISO with the internal pull-down each time. Tells
// "the HaLow module drives MISO" from "the shared-bus driver is wrong". Resets the HaLow chip behind
// its driver's back: reboot afterwards.
static String loraDiag() {
  if (!s_mod) return "ERR lora diag needs lora.enabled true (the radio was not set up)";
  const LoraCfg &l = cfg.lora;
  auto misoLevel = [&]() {
    gpio_pulldown_en((gpio_num_t)l.pinMiso);
    delayMicroseconds(100);
    int v = gpio_get_level((gpio_num_t)l.pinMiso);
    gpio_pulldown_dis((gpio_num_t)l.pinMiso);
    return v ? String("high") : String("low");
  };
  auto version = [&]() {
    uint8_t v[16] = {0};
    s_mod->SPIreadRegisterBurst(0x0320, 16, v);
    char b[80];
    int k = snprintf(b, sizeof(b), "%02X %02X %02X %02X \"", v[0], v[1], v[2], v[3]);
    for (int i = 0; i < 16 && k < (int)sizeof(b) - 2; i++) b[k++] = (v[i] >= 0x20 && v[i] < 0x7F) ? (char)v[i] : '.';
    b[k++] = '"';
    b[k] = 0;
    return String(b);
  };
  // input+output: they keep driving what they drove, and become readable
  gpio_set_direction((gpio_num_t)CONFIG_MM_RESET_N, GPIO_MODE_INPUT_OUTPUT);
  gpio_set_direction((gpio_num_t)CONFIG_MM_SPI_CS, GPIO_MODE_INPUT_OUTPUT);
  String out = String("HaLow ") + (cfg.halow.mode == HALOW_OFF ? "off" : "on") + ", MM6108 RESET_N " +
               String(gpio_get_level((gpio_num_t)CONFIG_MM_RESET_N)) + ", CS " + String(gpio_get_level((gpio_num_t)CONFIG_MM_SPI_CS)) + "\n";
  out += "1 normal:            MISO idle " + misoLevel() + ", version " + version() + "\n";
  out += "2 normal again:      MISO idle " + misoLevel() + ", version " + version() + "\n";
  int rstWas = gpio_get_level((gpio_num_t)CONFIG_MM_RESET_N);
  gpio_set_level((gpio_num_t)CONFIG_MM_RESET_N, 0);
  delay(20);
  out += "3 MM6108 in reset:   MISO idle " + misoLevel() + ", version " + version() + "\n";
  gpio_set_level((gpio_num_t)CONFIG_MM_RESET_N, rstWas);
  delay(50);
  out += "4 reset released:    MISO idle " + misoLevel() + ", version " + version() + "\n";
  return out + "OK diag done: reboot now (the HaLow chip was reset behind its driver)";
}
#endif

String loraConsole(const String &argsIn) {
  String a = argsIn;
  a.trim();
  if (a.isEmpty() || a == "status") {
    cJSON *root = cJSON_CreateObject();
    loraStatusJson(root);
    char *s = cJSON_PrintUnformatted(cJSON_GetObjectItem(root, "lora"));
    String out = s ? s : "{}";
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return out;
  }
#if HLR_LORA_SX1262
  if (a == "probe" || a == "probe run") return loraProbe(a == "probe");
  if (a == "diag") return loraDiag();
#endif
  if (a == "ping" || a.startsWith("ping ")) {
    String rest = a.substring(4);
    rest.trim();
    long n = 3, to = 3000;
    if (rest.length()) {
      int sp = rest.indexOf(' ');
      String sn = sp < 0 ? rest : rest.substring(0, sp), st = sp < 0 ? String("") : rest.substring(sp + 1);
      st.trim();
      n = sn.toInt();
      if (String(n) != sn || n < 1 || n > 10) return "ERR n must be 1-10";
      if (st.length()) {
        to = st.toInt();
        if (String(to) != st || to < 200 || to > 20000) return "ERR timeout_ms must be 200-20000";
      }
    }
    String json, err;
    if (loraPing((int)n, (uint32_t)to, json, err)) return "OK " + json;
    return "ERR " + err;
  }
  if (a.startsWith("cmd ")) {
    String rest = a.substring(4);
    rest.trim();
    int sp = rest.indexOf(' ');
    if (sp < 0) return "ERR usage: lora cmd <node id|name> <status|reboot|halow>";
    String peer = rest.substring(0, sp), c = rest.substring(sp + 1);
    c.trim();
    String json, err;
    if (loraLinkCmd(peer, c, json, err)) return "OK " + json;
    return "ERR " + err;
  }
  if (a == "mesh" || a.startsWith("mesh ")) return meshConsole(a.substring(4));
  return "ERR usage: lora [status] | lora ping [n 1-10] [timeout_ms] | lora cmd <peer> <status|reboot|halow> | lora mesh [advert|neighbours]";
}
