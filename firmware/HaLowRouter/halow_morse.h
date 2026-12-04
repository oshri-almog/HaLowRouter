// HaLow station backend on the Morse Micro API (mmhal / mmwlan / mmipal), used
// when the firmware is built with HLR_HALOW_MORSE=1 (build.ps1 -HalowBackend morse,
// always on the XIAO). Station (client) mode only: no AP, mesh or HaLow DHCP server.
//
// It does not use Heltec's HaLow library (HalowClass / HalowSTAClass / HalowScanClass /
// halowtcpipInit); only the Morse libraries, which are licensed for any Morse Micro chip.
//
// Threading: one FreeRTOS task ("halow") brings the MM6108 up and then owns every
// mmwlan / mmipal call (events, a status snapshot every 2 s, scans). The getters below
// only read that snapshot, so a stuck MM6108 can never block the loop task, the web UI
// or the console.
#pragma once
#if HLR_HALOW_MORSE
#include <Arduino.h>
#include <IPAddress.h>
#include <WiFiType.h>

struct netif;

enum HlrHalowEvent : uint8_t {
  HLR_HEV_STA_CONNECTING,
  HLR_HEV_STA_CONNECTED,
  HLR_HEV_STA_DISCONNECTED,
  HLR_HEV_GOT_IP,
  HLR_HEV_LOST_IP,
};
typedef void (*HlrHalowEventCb)(HlrHalowEvent ev);   // runs in the "halow" task

struct HalowMorseParams {
  char region[3];
  char ssid[33];
  char pass[65];          // "" = open network
  bool dhcp;              // false: static WAN below
  IPAddress ip, mask, gw, dns1, dns2;
  uint8_t txPowerDbm;     // 0 = regulatory maximum
};

struct HalowScanEntry {
  char ssid[33];
  uint8_t bssid[6];
  int16_t rssi;
  int8_t noise;
  uint32_t freqHz;
  uint8_t bw, opBw;
  uint16_t chan;          // S1G channel of the AP's operating channel, 0 if unknown
  char sec[8];            // OPEN / SAE / OWE / PSK / UNKNOWN
};

class HalowMorseClass {
 public:
  enum State : uint8_t { IDLE, PAUSED, STARTING, RUNNING, FAILED };

  // Starts the "halow" task and waits at most waitMs for the bring-up to finish.
  // Checks the bring-up guard first (3 resets in a row during bring-up -> PAUSED).
  void beginSta(const HalowMorseParams &p, HlrHalowEventCb cb, uint32_t waitMs);

  State state() const;
  const char *stateName() const;
  const char *error() const;          // last failure text, "" if none
  uint32_t startingForMs() const;     // > 0 while STARTING

  // Same meaning as the Heltec calls (snapshot values, never call the driver)
  wl_status_t status();               // WL_CONNECTED only while associated with an IP
  struct netif *netif();              // the "MM" lwIP netif, nullptr before mmipal_init
  IPAddress localIP();
  IPAddress dnsIP(uint8_t n = 0);     // DNS learned at GOT_IP, 0.0.0.0 unless connected
  String macAddress();
  uint8_t *BSSID(uint8_t *buf);       // nullptr unless connected
  String BSSIDstr();
  int8_t RSSI();
  bool linkStats(int16_t &rssi, int8_t &noise, uint8_t &bw, uint32_t &freqHz);
  bool version(String &morselib, String &fw, String &chip);
  bool bcf(String &boardDesc, String &buildVer);
  const char *eventName(HlrHalowEvent ev);

  // Blocking scan run by the halow task; the caller waits <= timeoutMs (+5 s).
  // Returns the number of entries, or -1 with err set.
  int scan(HalowScanEntry *out, int max, uint32_t timeoutMs, String &err);

  // Queue a re-association (abort scan, disable, enable with the same args) or a retarget
  // to bssid (all zero = any AP) for the halow task (halow_sta.cpp). Any task, never blocks;
  // false if HaLow is not running or the queue is full.
  bool reassociate();
  // true once if the last queued re-association failed to enable the station
  bool takeReassocFailed();
  bool retarget(const uint8_t bssid[6]);

  // Test hook (console "halowtest guard"): arm the bring-up guard, as if a reset
  // happened during bring-up, then restart.
  void testArmGuardAndRestart();
};

extern HalowMorseClass HalowM;

#endif  // HLR_HALOW_MORSE
