// Optional GPS / GNSS receiver (see gps.h).
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include "gps.h"
#include "logbuf.h"
#include "display.h"
#include "cJSON.h"
#include <driver/uart.h>
#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_timer.h>
#include <sys/time.h>

static const uart_port_t GPS_UART = UART_NUM_1;   // UART0 stays the ROM / boot console
static const int RX_BUF = 2048;

// ------------------------------------------------------------------ pins
// The GPIOs a receiver could be wired to: the RC32 header (pins 3-16 of its two rows, see
// hardware/README.md) or the XIAO's D6/D7 (Seeed's L76K GNSS module for XIAO), minus those
// Ethernet or LoRa use while they are on.
#if defined(HLR_BOARD_XIAO)
static const int8_t kHeader[] = {44, 43};
static const int8_t kReserved[] = {0, CONFIG_MM_RESET_N, CONFIG_MM_SPI_CS, CONFIG_MM_SPI_IRQ, CONFIG_MM_WAKE, CONFIG_MM_BUSY,
                                   CONFIG_MM_SPI_SCK, CONFIG_MM_SPI_MOSI, CONFIG_MM_SPI_MISO, 19, 20,
                                   26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37};
static const char *const kReservedText = "HaLow module pins, BOOT 0, USB 19/20, flash/PSRAM 26-37";
#else
static const int8_t kHeader[] = {44, 43, 4, 5, 6, 16, 17, 38, 39, 40, 41, 42};
static const int8_t kReserved[] = {0, 1, 3, 8, 9, 10, 11, 12, 13, 14, 19, 20, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37};
static const char *const kReservedText = "HaLow 1,3,8-14, BOOT 0, USB 19/20, flash/PSRAM 26-37";
#endif
static const uint32_t kBauds[] = {9600, 115200, 38400, 57600, 4800, 19200, 230400, 460800};   // the order tried

bool gpsBoardHas() { return true; }

// who else uses pin p in config c (nullptr: nobody)
static const char *pinUser(const RouterConfig &c, int p) {
  if (c.eth.mode != ETH_OFF) {
    const int8_t e[6] = {c.eth.pinCs, c.eth.pinSck, c.eth.pinMosi, c.eth.pinMiso, c.eth.pinRst, c.eth.pinInt};
    for (int8_t q : e) if (q >= 0 && q == p) return "Ethernet";
  }
  if (c.lora.enabled) {
    const int8_t l[8] = {c.lora.pinNss, c.lora.pinRst, c.lora.pinBusy, c.lora.pinIrq, c.lora.pinSck, c.lora.pinMosi, c.lora.pinMiso, c.lora.pinRxen};
    for (int8_t q : l) if (q >= 0 && q == p) return "LoRa";
  }
  if (c.battery.pin >= 0 && (p == c.battery.pin || p == c.battery.ctrlPin)) return "the battery monitor";
  if (displayUsesPin(c, p)) return "the display";
  return nullptr;
}

static bool baudOk(uint32_t b) {
  if (!b) return true;
  for (uint32_t k : kBauds) if (k == b) return true;
  return false;
}

bool gpsValidate(const RouterConfig &c, String &err) {
  const GpsCfg &g = c.gps;
  if (!baudOk(g.baud)) { err = "gps.baud must be 0 (find it), 4800, 9600, 19200, 38400, 57600, 115200, 230400 or 460800"; return false; }
  if (!g.enabled) return true;
  if (g.pinTx >= 0 && g.pinRx < 0) { err = "gps.pins.tx needs a fixed gps.pins.rx"; return false; }
  const int8_t pins[3] = {g.pinRx, g.pinTx, g.pinEn};
  const char *pn[3] = {"RX", "TX", "power enable"};
  for (int i = 0; i < 3; i++) {
    int p = pins[i];
    if (p < 0) continue;
    bool bad = p > 48 || !GPIO_IS_VALID_GPIO(p) || (i >= 1 && !GPIO_IS_VALID_OUTPUT_GPIO(p));
    for (int8_t q : kReserved) bad |= p == q;
    if (bad) { err = String("GPS ") + pn[i] + " pin " + p + " is reserved (" + kReservedText + ") or invalid"; return false; }
    const char *u = pinUser(c, p);
    if (u) { err = String("GPS ") + pn[i] + " pin " + p + " is used by " + u; return false; }
  }
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < i; j++)
      if (pins[i] >= 0 && pins[i] == pins[j]) { err = String("GPS ") + pn[i] + " and " + pn[j] + " use the same GPIO"; return false; }
  return true;
}

// ------------------------------------------------------------------ state
enum GpsState : uint8_t { GS_OFF = 0, GS_EDGES, GS_TRY, GS_RUN, GS_NOT_FOUND, GS_POWER };
static GpsState s_state = GS_OFF;
static const char *const kStateName[] = {"off", "searching", "searching", "running", "not found", "searching"};

static bool s_uart = false;
static int8_t s_rx = -1, s_tx = -1;
static uint32_t s_baud = 0;
static uint32_t s_stateMs = 0, s_retryMs = 0, s_retries = 0;

// detection: edges and the shortest pulse on each candidate pin
struct EdgeSlot {
  int8_t pin;
  volatile uint32_t edges, last, minUs;
};
static EdgeSlot s_slots[sizeof(kHeader)];
static int s_nslots = 0;
static int8_t s_order[sizeof(kHeader)];   // pins with traffic, most edges first
static int s_norder = 0, s_tryPin = 0, s_tryBaud = 0;
static uint32_t s_tryBauds[sizeof(kBauds) / sizeof(kBauds[0]) + 1];
static int s_ntryBauds = 0;
static uint32_t s_tryGood = 0;

// NMEA
static char s_line[100];
static int s_len = -1;   // -1: waiting for '$'
static uint32_t s_sentences = 0, s_badSum = 0, s_lastGoodMs = 0;
static const int RAW_N = 12;
static char s_raw[RAW_N][84];
static int s_rawHead = 0;
static char s_antenna[12] = "";

// the fix
static struct {
  bool have;                 // ever had a position since boot
  double lat, lon;
  float altM;
  bool altOk;
  float speedKmh, courseDeg;
  bool courseOk;
  float hdop;
  uint8_t used, quality, fixType;   // GGA quality (0 none, 1 GPS, 2 DGPS, 4/5 RTK, 6 estimated); GSA 1/2/3
  uint32_t fixMs;            // millis() of the last valid position
  bool rmcValid;
  uint32_t rmcMs;
  time_t utc;                // from the last valid RMC
  uint32_t utcMs;
} F;
static uint8_t s_gsaType[6];
static uint32_t s_gsaMs[6];
static uint8_t s_view[6];
static uint32_t s_viewMs[6];
static bool s_clockSet = false;

static int talkerIdx(const char *t) {   // GP GL GA GB/BD GQ GN
  if (t[0] == 'G' && t[1] == 'P') return 0;
  if (t[0] == 'G' && t[1] == 'L') return 1;
  if (t[0] == 'G' && t[1] == 'A') return 2;
  if ((t[0] == 'G' && t[1] == 'B') || (t[0] == 'B' && t[1] == 'D')) return 3;
  if (t[0] == 'G' && t[1] == 'Q') return 4;
  return 5;
}

// ------------------------------------------------------------------ UART
static void uartStop() {
  if (s_uart) uart_driver_delete(GPS_UART);
  s_uart = false;
}

static bool uartStart(int rx, int tx, uint32_t baud) {
  uartStop();
  uart_config_t uc = {};
  uc.baud_rate = (int)baud;
  uc.data_bits = UART_DATA_8_BITS;
  uc.parity = UART_PARITY_DISABLE;
  uc.stop_bits = UART_STOP_BITS_1;
  uc.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  uc.source_clk = UART_SCLK_DEFAULT;
  if (uart_driver_install(GPS_UART, RX_BUF, 0, 0, nullptr, 0) != ESP_OK) return false;
  s_uart = true;
  // tx -1: no pin at all (UART_PIN_NO_CHANGE leaves the TX signal unrouted, never a default GPIO)
  if (uart_param_config(GPS_UART, &uc) != ESP_OK ||
      uart_set_pin(GPS_UART, tx >= 0 ? tx : UART_PIN_NO_CHANGE, rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
    uartStop();
    return false;
  }
  s_len = -1;
  return true;
}

// ------------------------------------------------------------------ NMEA
static int hexv(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
  if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
  return -1;
}

static double nmeaCoord(const char *v, const char *hemi) {   // ddmm.mmmm / dddmm.mmmm
  double x = strtod(v, nullptr);
  int deg = (int)(x / 100);
  double d = deg + (x - deg * 100.0) / 60.0;
  return (*hemi == 'S' || *hemi == 'W') ? -d : d;
}

static int64_t daysFromCivil(int y, unsigned m, unsigned d) {   // H. Hinnant's algorithm, 1970-01-01 = 0
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}

static void maybeSetClock() {
  if (!cfg.gps.setClock || s_clockSet || !F.rmcValid || F.utc < 1700000000) return;
  if (time(nullptr) > 1700000000) return;   // NTP (or a previous source) set it already
  struct timeval tv = {F.utc, 0};
  settimeofday(&tv, nullptr);
  s_clockSet = true;
  logf("gps: clock set from GPS time (no NTP yet)");
}

static void parseSentence(char *s) {   // s: "GPRMC,..." without '$' and '*hh'
  char *f[24];
  int n = 0;
  f[n++] = s;
  for (char *p = s; *p && n < 24; p++)
    if (*p == ',') { *p = 0; f[n++] = p + 1; }
  if (strlen(f[0]) < 5) return;
  const char *type = f[0] + 2;
  int ti = talkerIdx(f[0]);
  uint32_t now = millis();
  if (!strcmp(type, "RMC") && n >= 10) {
    // time, status, lat, N/S, lon, E/W, speed (kn), course, date
    F.rmcValid = f[2][0] == 'A';
    F.rmcMs = now;
    if (F.rmcValid && f[3][0] && f[5][0]) {
      F.lat = nmeaCoord(f[3], f[4]);
      F.lon = nmeaCoord(f[5], f[6]);
      F.have = true;
      F.fixMs = now;
      F.speedKmh = f[7][0] ? strtof(f[7], nullptr) * 1.852f : 0;
      F.courseOk = f[8][0] != 0;
      F.courseDeg = F.courseOk ? strtof(f[8], nullptr) : 0;
    }
    if (F.rmcValid && strlen(f[1]) >= 6 && strlen(f[9]) == 6) {
      int hh = (f[1][0] - '0') * 10 + f[1][1] - '0', mi = (f[1][2] - '0') * 10 + f[1][3] - '0', ss = (f[1][4] - '0') * 10 + f[1][5] - '0';
      int dd = (f[9][0] - '0') * 10 + f[9][1] - '0', mo = (f[9][2] - '0') * 10 + f[9][3] - '0', yy = (f[9][4] - '0') * 10 + f[9][5] - '0';
      if (mo >= 1 && mo <= 12 && dd >= 1 && dd <= 31 && hh < 24 && mi < 60 && ss < 61) {
        F.utc = (time_t)(daysFromCivil(2000 + yy, mo, dd) * 86400 + hh * 3600 + mi * 60 + ss);
        F.utcMs = now;
        maybeSetClock();
      }
    }
  } else if (!strcmp(type, "GGA") && n >= 10) {
    // time, lat, N/S, lon, E/W, quality, sats used, hdop, alt, M
    F.quality = (uint8_t)atoi(f[6]);
    F.used = (uint8_t)atoi(f[7]);
    F.hdop = f[8][0] ? strtof(f[8], nullptr) : 0;
    if (F.quality && f[2][0] && f[4][0]) {
      F.lat = nmeaCoord(f[2], f[3]);
      F.lon = nmeaCoord(f[4], f[5]);
      F.have = true;
      F.fixMs = now;
      F.altOk = f[9][0] != 0;
      F.altM = F.altOk ? strtof(f[9], nullptr) : 0;
    }
  } else if (!strcmp(type, "GSA") && n >= 3) {
    s_gsaType[ti] = (uint8_t)atoi(f[2]);
    s_gsaMs[ti] = now;
  } else if (!strcmp(type, "GSV") && n >= 4) {
    s_view[ti] = (uint8_t)atoi(f[3]);
    s_viewMs[ti] = now;
  } else if (!strcmp(type, "TXT") && n >= 5) {
    // L76K: $GPTXT,01,01,02,ANTENNA OK / ANTENNA OPEN / ANTENNA SHORT
    if (!strncmp(f[4], "ANTENNA ", 8)) {
      strlcpy(s_antenna, f[4] + 8, sizeof(s_antenna));
      for (char *p = s_antenna; *p; p++) *p = tolower(*p);
    }
  }
}

// one complete line in s_line: true when its checksum is good
static bool lineDone() {
  s_line[s_len] = 0;
  char *star = strrchr(s_line, '*');
  if (!star || star[1] == 0 || star[2] == 0) { s_badSum++; return false; }
  uint8_t sum = 0;
  for (char *p = s_line; p < star; p++) sum ^= (uint8_t)*p;
  int h = hexv(star[1]), l = hexv(star[2]);
  if (h < 0 || l < 0 || sum != (uint8_t)(h * 16 + l)) { s_badSum++; return false; }
  snprintf(s_raw[s_rawHead], sizeof(s_raw[0]), "$%s", s_line);
  s_rawHead = (s_rawHead + 1) % RAW_N;
  *star = 0;
  s_sentences++;
  s_lastGoodMs = millis();
  parseSentence(s_line);
  return true;
}

static uint32_t s_bytes = 0;   // bytes read in the current detection try
static uint32_t readUart() {   // good sentences seen
  uint8_t buf[128];
  uint32_t good = 0;
  for (int rounds = 0; rounds < 8; rounds++) {
    int n = uart_read_bytes(GPS_UART, buf, sizeof(buf), 0);
    if (n <= 0) break;
    s_bytes += n;
    for (int i = 0; i < n; i++) {
      char ch = (char)buf[i];
      if (ch == '$') { s_len = 0; continue; }
      if (s_len < 0) continue;
      if (ch == '\r' || ch == '\n') {
        if (s_len > 0 && lineDone()) good++;
        s_len = -1;
      } else if (s_len < (int)sizeof(s_line) - 1 && ch >= 0x20 && ch < 0x7f) {
        s_line[s_len++] = ch;
      } else {
        s_len = -1;   // too long or binary: not NMEA at this bit rate
      }
    }
  }
  return good;
}

// ------------------------------------------------------------------ detection
static void IRAM_ATTR edgeIsr(void *arg) {
  EdgeSlot *s = (EdgeSlot *)arg;
  uint32_t now = (uint32_t)esp_timer_get_time();
  uint32_t d = now - s->last;
  if (s->last && d < s->minUs) s->minUs = d;
  s->last = now;
  s->edges++;
}

static void startEdges() {
  uartStop();
  s_nslots = 0;
  bool fixed = cfg.gps.pinRx >= 0;
  for (int8_t p : kHeader) {
    if (fixed ? p != cfg.gps.pinRx : (pinUser(cfg, p) != nullptr || p == cfg.gps.pinEn || p == cfg.gps.pinTx)) continue;
    EdgeSlot &s = s_slots[s_nslots++];
    s.pin = p;
    s.edges = 0;
    s.last = 0;
    s.minUs = UINT32_MAX;
    pinMode(p, INPUT_PULLDOWN);   // a floating pin stays quiet; a receiver's TX idles high
    attachInterruptArg(p, edgeIsr, &s, CHANGE);
  }
  if (fixed && !s_nslots) {   // a pin outside the header list (validated): watch it anyway
    EdgeSlot &s = s_slots[s_nslots++];
    s.pin = cfg.gps.pinRx;
    s.edges = s.last = 0;
    s.minUs = UINT32_MAX;
    pinMode(s.pin, INPUT_PULLDOWN);
    attachInterruptArg(s.pin, edgeIsr, &s, CHANGE);
  }
  s_state = GS_EDGES;
  s_stateMs = millis();
}

static uint32_t baudFromPulse(uint32_t us) {   // the standard rate whose bit time is nearest the shortest pulse
  uint32_t best = 9600;
  float bd = 1e9;
  for (uint32_t b : kBauds) {
    float bit = 1e6f / b, d = (float)fabs(log((double)us / bit));
    if (d < bd) { bd = d; best = b; }
  }
  return bd < 0.35f ? best : 0;   // within about 40 %
}

static void nextTry();

// the last detection, for serial `gps diag`
static String s_diag;

static void endEdges() {
  s_norder = 0;
  uint32_t minUs[sizeof(kHeader)];
  s_diag = "edges in 1.5 s:";
  for (int i = 0; i < s_nslots; i++)
    s_diag += " " + String(s_slots[i].pin) + "=" + String(s_slots[i].edges) +
              (s_slots[i].edges > 1 ? "/" + String(s_slots[i].minUs) + "us" : "");
  for (int i = 0; i < s_nslots; i++) {
    detachInterrupt(s_slots[i].pin);
    pinMode(s_slots[i].pin, INPUT);
    if (s_slots[i].edges >= 40) {   // one NMEA sentence is hundreds of edges
      int j = s_norder++;
      while (j > 0 && s_slots[i].edges > s_slots[s_order[j - 1]].edges) { s_order[j] = s_order[j - 1]; minUs[j] = minUs[j - 1]; j--; }
      s_order[j] = (int8_t)i;
      minUs[j] = s_slots[i].minUs;
    }
  }
  if (!s_norder) {
    s_state = GS_NOT_FOUND;
    s_stateMs = millis();
    if (!s_retries) logf("gps: no receiver found (no serial traffic on %s)", cfg.gps.pinRx >= 0 ? "gps.pins.rx" : "the free header pins");
    return;
  }
  for (int i = 0; i < s_norder; i++) s_order[i] = s_slots[s_order[i]].pin;
  // the bit rates to try on each pin: the configured one, else the measured one first
  s_ntryBauds = 0;
  if (cfg.gps.baud) {
    s_tryBauds[s_ntryBauds++] = cfg.gps.baud;
  } else {
    uint32_t m = baudFromPulse(minUs[0]);
    if (m) s_tryBauds[s_ntryBauds++] = m;
    for (uint32_t b : kBauds) if (b != m) s_tryBauds[s_ntryBauds++] = b;
  }
  s_tryPin = 0;
  s_tryBaud = -1;
  nextTry();
}

static void nextTry() {
  if (s_state == GS_TRY)
    s_diag += "\n  GPIO " + String(s_order[s_tryPin]) + " @ " + String(s_tryBauds[s_tryBaud]) + ": " + String(s_bytes) +
              " bytes, " + String(s_tryGood) + " sentences, " + String(s_badSum) + " bad so far";
  s_bytes = 0;
  if (++s_tryBaud >= s_ntryBauds) { s_tryBaud = 0; s_tryPin++; }
  if (s_tryPin >= s_norder) {
    uartStop();
    s_state = GS_NOT_FOUND;
    s_stateMs = millis();
    if (!s_retries) logf("gps: serial traffic but no NMEA on %d pin(s)", s_norder);
    return;
  }
  s_tryGood = 0;
  int8_t tx = cfg.gps.pinRx >= 0 ? cfg.gps.pinTx : -1;
  if (!uartStart(s_order[s_tryPin], tx, s_tryBauds[s_tryBaud])) {
    logf("gps: UART start failed");
    s_state = GS_NOT_FOUND;
    s_stateMs = millis();
    return;
  }
  s_state = GS_TRY;
  s_stateMs = millis();
}

static void found() {
  s_rx = s_order[s_tryPin];
  s_tx = cfg.gps.pinRx >= 0 ? cfg.gps.pinTx : -1;
  s_baud = s_tryBauds[s_tryBaud];
  s_state = GS_RUN;
  s_stateMs = millis();
  s_retries = 0;
  logf("gps: receiver on GPIO %d at %lu baud", s_rx, (unsigned long)s_baud);
}

static void startDetect() {
  memset(&F, 0, sizeof(F));
  startEdges();
}

// The receiver's power switch (the RC32 GPS hat: GPIO 45, high = on). Off while GPS is off.
static void power(bool on) {
  int p = cfg.gps.pinEn;
  if (p < 0) return;
  pinMode(p, OUTPUT);
  digitalWrite(p, on == cfg.gps.enHigh ? HIGH : LOW);
}

void gpsBegin() {
  if (!cfg.gps.enabled) {
    s_state = GS_OFF;
    // only a pin no other part claims: a disabled GPS must not fight Ethernet or LoRa for it
    if (cfg.gps.pinEn >= 0 && !pinUser(cfg, cfg.gps.pinEn)) power(false);
    return;
  }
  power(true);
  s_state = GS_POWER;   // the receiver starts sending about half a second after power-up
  s_stateMs = millis();
}

void gpsLoop() {
  uint32_t now = millis();
  switch (s_state) {
    case GS_OFF:
      return;
    case GS_POWER:
      if (now - s_stateMs >= 1000) startDetect();
      return;
    case GS_EDGES:
      if (now - s_stateMs >= 1500) endEdges();
      return;
    case GS_TRY:
      s_tryGood += readUart();
      if (s_tryGood >= 2) found();
      else if (now - s_stateMs >= 2300) nextTry();   // receivers send at least one burst a second
      return;
    case GS_RUN:
      readUart();
      if (millis() - s_lastGoodMs > 15000) {   // gone quiet: look for it again (millis(): readUart stamps a later time than now)
        logf("gps: no NMEA for 15 s, searching again");
        s_retries = 0;
        startDetect();
      }
      return;
    case GS_NOT_FOUND: {
      uint32_t wait = s_retries < 3 ? 60000 : 600000;   // a receiver that starts late, then rarely
      if (now - s_stateMs >= wait) {
        s_retries++;
        startDetect();
      }
      return;
    }
  }
}

// ------------------------------------------------------------------ status
static void addNum(cJSON *o, const char *k, double v, int dec) {
  double p = pow(10, dec);
  cJSON_AddNumberToObject(o, k, round(v * p) / p);
}

int gpsSummary(int *sats) {
  if (sats) *sats = s_state == GS_RUN ? F.used : 0;
  if (!cfg.gps.enabled || s_state == GS_OFF) return 0;
  if (s_state != GS_RUN) return 1;
  return F.have && millis() - F.fixMs < 5000 ? 3 : 2;
}

// ------------------------------------------------------------------ a position from the host
static struct {
  bool set;
  double lat, lon, altM, accM;   // altM, accM: NAN = not given
  uint32_t ageS, ttlS, ms;       // its age when it came, how long it is good for, when it came
  char src[16];
} H;

static bool hostHave() {
  if (H.set && millis() - H.ms >= H.ttlS * 1000) {
    H.set = false;
    logf("gps: the position from the host ran out");
  }
  return H.set;
}

static void hostClear() {
  if (H.set) logf("gps: position from the host cleared");
  H.set = false;
}

// o: {"lat","lon"[,"alt_m","acc_m","age_s","ttl_s","src"]} or {"clear":true}
static bool hostSet(const cJSON *o, String &err) {
  if (!cJSON_IsObject(o)) { err = "send {\"lat\":..,\"lon\":..} or {\"clear\":true}"; return false; }
  if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "clear"))) { hostClear(); return true; }
  struct { const char *k; double lo, hi, v; bool need; } n[] = {{"lat", -90, 90, NAN, true}, {"lon", -180, 180, NAN, true},
    {"alt_m", -1000, 100000, NAN, false}, {"acc_m", 0, 1000000, NAN, false}, {"age_s", 0, 31536000, 0, false}, {"ttl_s", 1, 86400, 120, false}};
  for (auto &f : n) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, f.k);
    if (!f.need && (!v || cJSON_IsNull(v))) continue;
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= f.lo && v->valuedouble <= f.hi)) {
      err = String(f.k) + " must be a number between " + String((long)f.lo) + " and " + String((long)f.hi);
      return false;
    }
    f.v = v->valuedouble;
  }
  const cJSON *s = cJSON_GetObjectItemCaseSensitive(o, "src");
  if (s && !cJSON_IsString(s)) { err = "src must be a text"; return false; }
  char src[sizeof(H.src)] = "";
  for (const char *p = s ? s->valuestring : "host"; *p && strlen(src) < sizeof(src) - 1; p++)
    if (*p >= ' ' && *p < 0x7F) src[strlen(src)] = *p;
  if (!hostHave()) logf("gps: position from the host (%s)", src);
  H = {true, n[0].v, n[1].v, n[2].v, n[3].v, (uint32_t)n[4].v, (uint32_t)n[5].v, millis(), ""};
  memcpy(H.src, src, sizeof(src));
  return true;
}

bool gpsHostSet(const char *json, String &err) {
  cJSON *o = cJSON_Parse(json);
  bool ok = hostSet(o, err);
  cJSON_Delete(o);
  return ok;
}

bool gpsPosition(double *lat, double *lon, uint32_t *ageS, bool *host) {
  bool own = cfg.gps.enabled && F.have;
  uint32_t now = millis();
  *host = !(own && now - F.fixMs < 60000) && hostHave();
  if (!own && !*host) return false;
  *lat = *host ? H.lat : F.lat;
  *lon = *host ? H.lon : F.lon;
  *ageS = *host ? H.ageS + (now - H.ms) / 1000 : (now - F.fixMs) / 1000;
  return true;
}

static void fill(cJSON *o) {
  uint32_t now = millis();
  cJSON_AddBoolToObject(o, "enabled", cfg.gps.enabled);
  cJSON_AddStringToObject(o, "state", kStateName[s_state]);
  cJSON_AddBoolToObject(o, "detected", s_state == GS_RUN);
  cJSON_AddBoolToObject(o, "auto_pins", cfg.gps.pinRx < 0);
  cJSON_AddNumberToObject(o, "rx_pin", s_state == GS_RUN ? s_rx : cfg.gps.pinRx);
  cJSON_AddNumberToObject(o, "tx_pin", s_state == GS_RUN ? s_tx : cfg.gps.pinTx);
  cJSON_AddNumberToObject(o, "baud", s_state == GS_RUN ? s_baud : cfg.gps.baud);
  cJSON_AddNumberToObject(o, "en_pin", cfg.gps.pinEn);
  bool fresh = F.have && now - F.fixMs < 5000 && s_state == GS_RUN;
  int ft = 0;
  for (int i = 0; i < 6; i++) if (now - s_gsaMs[i] < 5000 && s_gsaType[i] > ft) ft = s_gsaType[i];
  if (fresh && ft < 2) ft = 2;
  cJSON_AddBoolToObject(o, "fix", fresh);
  cJSON_AddStringToObject(o, "fix_type", !fresh ? "none" : ft >= 3 ? "3d" : "2d");
  cJSON_AddNumberToObject(o, "quality", fresh ? F.quality : 0);
  if (F.have) {   // the last position, also once the fix is gone (fix_age_s says how old)
    addNum(o, "lat", F.lat, 7);
    addNum(o, "lon", F.lon, 7);
    if (F.altOk) addNum(o, "alt_m", F.altM, 1);
    else cJSON_AddNullToObject(o, "alt_m");
    addNum(o, "speed_kmh", F.speedKmh, 1);
    if (F.courseOk) addNum(o, "course_deg", F.courseDeg, 1);
    else cJSON_AddNullToObject(o, "course_deg");
    cJSON_AddNumberToObject(o, "fix_age_s", (now - F.fixMs) / 1000);
  } else {
    cJSON_AddNullToObject(o, "lat");
    cJSON_AddNullToObject(o, "lon");
    cJSON_AddNullToObject(o, "alt_m");
    cJSON_AddNullToObject(o, "speed_kmh");
    cJSON_AddNullToObject(o, "course_deg");
    cJSON_AddNullToObject(o, "fix_age_s");
  }
  if (fresh && F.hdop > 0) addNum(o, "hdop", F.hdop, 2);
  else cJSON_AddNullToObject(o, "hdop");
  cJSON_AddNumberToObject(o, "sats_used", s_state == GS_RUN ? F.used : 0);
  int view = 0;
  for (int i = 0; i < 6; i++) if (now - s_viewMs[i] < 10000) view += s_view[i];
  cJSON_AddNumberToObject(o, "sats_view", s_state == GS_RUN ? view : 0);
  if (F.rmcValid && F.utc && s_state == GS_RUN) cJSON_AddNumberToObject(o, "utc", (double)(F.utc + (now - F.utcMs) / 1000));
  else cJSON_AddNullToObject(o, "utc");
  if (s_antenna[0]) cJSON_AddStringToObject(o, "antenna", s_antenna);
  else cJSON_AddNullToObject(o, "antenna");
  cJSON_AddBoolToObject(o, "set_clock", cfg.gps.setClock);
  cJSON_AddBoolToObject(o, "clock_set", s_clockSet);
  cJSON_AddNumberToObject(o, "sentences", s_sentences);
  cJSON_AddNumberToObject(o, "checksum_errors", s_badSum);
  if (!hostHave()) { cJSON_AddNullToObject(o, "host"); return; }
  cJSON *h = cJSON_AddObjectToObject(o, "host");   // from the host; the keys above stay the receiver's own
  addNum(h, "lat", H.lat, 7);
  addNum(h, "lon", H.lon, 7);
  if (isnan(H.altM)) cJSON_AddNullToObject(h, "alt_m");
  else addNum(h, "alt_m", H.altM, 1);
  if (isnan(H.accM)) cJSON_AddNullToObject(h, "acc_m");
  else addNum(h, "acc_m", H.accM, 1);
  cJSON_AddNumberToObject(h, "age_s", H.ageS + (now - H.ms) / 1000);
  cJSON_AddStringToObject(h, "src", H.src);
}

void gpsStatusJson(void *parent) { fill(cJSON_AddObjectToObject((cJSON *)parent, "gps")); }

String gpsJson() {
  cJSON *o = cJSON_CreateObject();
  fill(o);
  char *s = cJSON_PrintUnformatted(o);
  String r = s ? s : "{}";
  free(s);
  cJSON_Delete(o);
  return r;
}

bool gpsProbe() {
  if (!cfg.gps.enabled) return false;
  s_retries = 0;
  startDetect();
  return true;
}

String gpsRawJson() {
  cJSON *o = cJSON_CreateObject();
  cJSON *a = cJSON_AddArrayToObject(o, "lines");
  for (int i = 0; i < RAW_N; i++) {
    const char *l = s_raw[(s_rawHead + i) % RAW_N];
    if (*l) cJSON_AddItemToArray(a, cJSON_CreateString(l));
  }
  char *s = cJSON_PrintUnformatted(o);
  String r = s ? s : "{\"lines\":[]}";
  free(s);
  cJSON_Delete(o);
  return r;
}

String gpsConsole(const String &argsIn) {
  String a = argsIn;
  a.trim();
  if (a.isEmpty()) return gpsJson();
  if (a == "clear") { hostClear(); return "OK"; }
  if (a == "set" || a.startsWith("set ")) {   // set <lat> <lon> [alt] [acc] [age]: - = not known
    cJSON *o = cJSON_CreateObject();
    static const char *const k[] = {"lat", "lon", "alt_m", "acc_m", "age_s"};
    char w[24];
    int pos = 3, used = 0, i = 0;
    bool ok = true;
    for (; sscanf(a.c_str() + pos, "%23s%n", w, &used) == 1; pos += used, i++) {
      char *end;
      double v = strtod(w, &end);
      if (i >= 5) ok = false;
      else if (!strcmp(w, "-")) continue;
      else if (*end) ok = false;
      else cJSON_AddNumberToObject(o, k[i], v);
    }
    cJSON_AddStringToObject(o, "src", "console");
    String err = "usage: gps set <lat> <lon> [alt_m|-] [acc_m|-] [age_s]";
    ok = ok && i >= 2 && hostSet(o, err);
    cJSON_Delete(o);
    return ok ? String("OK") : "ERR " + err;
  }
  if (!cfg.gps.enabled) return "ERR GPS is off (gps.enabled)";
  if (a == "probe") {
    gpsProbe();
    return "OK searching for the receiver (see `gps` in a few seconds)";
  }
  if (a == "diag") return "OK " + (s_diag.length() ? s_diag : String("no detection run yet"));   // OK first: a host on the USB console waits for it
  if (a.startsWith("listen ")) {   // listen <pin> <baud>: 3 s of raw bytes (detection restarts afterwards)
    int sp = a.indexOf(' ', 7);
    int pin = a.substring(7, sp < 0 ? a.length() : sp).toInt();
    long baud = sp < 0 ? 9600 : a.substring(sp + 1).toInt();
    if (pin < 0 || pin > 48 || baud < 300 || baud > 1000000) return "ERR usage: gps listen <pin> <baud>";
    if (!uartStart(pin, -1, (uint32_t)baud)) return "ERR UART start failed";
    s_state = GS_TRY;   // keeps gpsLoop off the UART; detection restarts below
    uint8_t buf[256];
    int got = 0;
    uint32_t t0 = millis();
    while (millis() - t0 < 3000 && got < (int)sizeof(buf)) {
      int n = uart_read_bytes(GPS_UART, buf + got, sizeof(buf) - got, pdMS_TO_TICKS(50));
      if (n > 0) got += n;
    }
    String r = "OK " + String(got) + " bytes on GPIO " + String(pin) + " @ " + String(baud) + ":\n";
    for (int i = 0; i < got; i++) {
      uint8_t ch = buf[i];
      if (ch >= 0x20 && ch < 0x7f) r += (char)ch;
      else if (ch == '\n') r += "\\n\n";
      else { char h[6]; snprintf(h, sizeof(h), "<%02X>", ch); r += h; }
    }
    s_retries = 0;
    startDetect();
    return r;
  }
  if (a == "raw") {
    String r;
    for (int i = 0; i < RAW_N; i++) {
      const char *l = s_raw[(s_rawHead + i) % RAW_N];
      if (*l) { r += l; r += '\n'; }
    }
    if (r.isEmpty()) return "OK no sentences yet";
    r.trim();
    return r;
  }
  return "ERR usage: gps [probe|raw|diag|listen <pin> <baud>|set <lat> <lon> [alt_m|-] [acc_m|-] [age_s]|clear]";
}
