// Optional LoRa radio next to the HaLow radio:
//   RC32  a Semtech LR2021 module (Waveshare Core2021-HF-M) on the SPI3 bus it shares with the
//         Ethernet chip (own NSS), so its SCK/MOSI/MISO are the Ethernet ones while Ethernet is on.
//   XIAO  a Semtech SX1262 (Seeed Wio-SX1262 for XIAO on the B2B connector) on the HaLow module's
//         SPI bus (SPI2, D8/D9/D10): a second device on the bus the Morse driver set up.
//
// Off by default (lora.enabled). The frequency band and power limit come from the HaLow region
// (halow.region). A missing or silent module only shows up as "not found" in the status: the router
// never waits on it or restarts because of it.
//
// One job at a time (lora.mode):
//   ping      LoRa with HaLowRouter's own packets: detection and a range test between two units
//             (serial `lora ping`, GET /api/lora/ping).
//   link      backup link between HaLowRouters: authenticated beacons (HaLow / uplink state of
//             each unit, seen even when HaLow is down) and commands (`lora cmd`, POST /api/lora/cmd).
//             FLRC on the LR2021; LoRa on the SX1262, or on both by choice (lora.link.modem), so
//             mixed links set lora on every unit. `lora ping` works here too.
//   meshcore  a MeshCore repeater on LoRa (lora_mesh.cpp), optionally bridged to the MeshCore radios
//             of other HaLowRouters over the network.
// See docs/LORA.md.
#pragma once
#include <Arduino.h>
#include "config.h"
#include "board.h"

// Every board has LoRa; the chip follows the board.
#define HLR_HAS_LORA 1
#if defined(HLR_BOARD_XIAO)
  #define HLR_LORA_SX1262 1   // no FLRC modem: the link runs on LoRa
  #define HLR_LORA_CHIP "SX1262"
#else
  #define HLR_LORA_SX1262 0
  #define HLR_LORA_CHIP "LR2021"
#endif

// Band and power limit for one HaLow region (conducted power at the module; antenna gain is the
// installer's business, see docs/LORA.md).
struct LoraRegion {
  const char *code;       // HaLow region code
  uint32_t loKhz, hiKhz;  // allowed centre frequencies (inclusive, bandwidth margin included by the caller)
  uint32_t defKhz;        // default when lora.freq_khz is 0 and no better choice exists
  int8_t maxDbm;          // power limit in the band (module maximum 22 dBm)
  uint32_t hpLoKhz, hpHiKhz;   // optional sub-band with a higher limit (EU 869.4-869.65 MHz), 0 = none
  int8_t hpMaxDbm;
};

// The radio settings the current lora.mode uses.
struct LoraRf {
  LoraMode mode;
  bool flrc;              // FLRC modem (link mode with lora.link.modem flrc / auto on the LR2021), else LoRa
  uint32_t freqKhz;       // 0: no frequency plan for the region
  uint32_t bwHz;          // LoRa bandwidth, or the FLRC occupied bandwidth
  uint8_t sf, cr, syncWord;
  uint16_t flrcKbps;
  int8_t dbm;
  const char *preset;     // meshcore: name of the region preset used for a field left at 0, else nullptr
};

bool loraBoardHas();                                     // HLR_HAS_LORA
const char *loraChip();                                  // "LR2021" / "SX1262"
const LoraRegion *loraRegionFor(const char *halowRegion); // nullptr: no LoRa plan for that region
int8_t loraMaxDbm(const LoraRegion &r, uint32_t freqKhz); // power limit at freqKhz
// Radio settings for c.lora.mode. Ping / link: lora.freq_khz, or (0 = auto) the region's choice;
// in the 902-928 MHz regions auto takes the band edge farther from the configured HaLow channel.
// MeshCore: lora.meshcore fields, 0 = the region's MeshCore preset. False if the region has no plan.
bool loraRf(const RouterConfig &c, LoraRf &rf);
uint32_t loraEffectiveFreqKhz(const RouterConfig &c);   // loraRf().freqKhz
// Cross-field checks for config validate(): false with the reason in err.
bool loraValidate(const RouterConfig &c, String &err);

void loraBegin();   // after netBegin() (the Ethernet driver has set up the SPI3 bus by then)
void loraLoop();
void loraStatusJson(void *cjsonParent);   // adds "lora" to the status object (a cJSON *)
// Sends n pings (1-10) and waits up to timeoutMs for each pong. Blocks like `ping`.
// true with a JSON summary, false with err.
bool loraPing(int n, uint32_t timeoutMs, String &json, String &err);
// link mode: run a command on another unit ("status", "reboot", "halow"), peer = node id (6 hex
// digits) or hostname. Blocks up to ~4 s. true with a JSON result, false with err.
bool loraLinkCmd(const String &peer, const String &cmd, String &json, String &err);
String loraConsole(const String &args);   // serial `lora ...`
