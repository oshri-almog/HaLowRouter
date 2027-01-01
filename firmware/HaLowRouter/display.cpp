// Optional TFT status display (see display.h).
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include "display.h"
#include "display_font.h"
#include "netmgr.h"
#include "logbuf.h"
#include "cJSON.h"
#include "clients.h"
#include <initializer_list>
#include <SPI.h>
#include <esp_heap_caps.h>
#include <time.h>

// ------------------------------------------------------------------ geometry and colours
static const int W = 220, H = 128;          // landscape (the panel is 128x220 portrait)
static const int CW = 6;                    // text cell: 5x7 glyph + 1 px gap (x the text size)
static const int TITLE_H = 11;              // title bar

static constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)); }
static const uint16_t C_BG = rgb(0, 0, 0), C_FG = rgb(235, 235, 235), C_DIM = rgb(120, 130, 140);
static const uint16_t C_OK = rgb(60, 210, 90), C_WARN = rgb(255, 180, 0), C_BAD = rgb(240, 70, 60), C_ACC = rgb(80, 170, 255);
static const uint16_t C_TITLE_OK = rgb(20, 90, 50), C_TITLE_WARN = rgb(110, 80, 0), C_TITLE_BAD = rgb(110, 25, 20);

// ------------------------------------------------------------------ NV3001B
// Power-on register sequence from Heltec's NV3001B driver (Quency-D/Arduino_GFX fork,
// Arduino_NV3001B.h, BSD license): {command, data length, data...} entries back to back.
static const uint8_t kInit[] = {
  0xFF, 1, 0xA5, 0x41, 1, 0x00, 0x50, 1, 0x02, 0x52, 1, 0x6E, 0x57, 1, 0x02, 0x46, 1, 0x11,
  0x47, 2, 0x00, 0x01, 0x8F, 2, 0x22, 0x03,
  0x9A, 1, 0x78, 0x9B, 1, 0x78, 0x9C, 1, 0xA0, 0x9D, 1, 0x17, 0x9E, 1, 0xC1,
  0x83, 1, 0x5A, 0x84, 1, 0xB6, 0xFF, 1, 0xA5, 0x85, 1, 0x5F,
  0x6E, 1, 0x0F, 0x7E, 1, 0x0F, 0x60, 1, 0x00, 0x70, 1, 0x00, 0x6D, 1, 0x33, 0x7D, 1, 0x37,
  0x61, 1, 0x09, 0x71, 1, 0x0A, 0x6C, 1, 0x2A, 0x7C, 1, 0x36, 0x62, 1, 0x11, 0x72, 1, 0x10,
  0x68, 1, 0x4E, 0x78, 1, 0x4E, 0x66, 1, 0x36, 0x76, 1, 0x3C, 0x1A, 1, 0x1C, 0x7B, 1, 0x14,
  0x63, 1, 0x0D, 0x73, 1, 0x0A, 0x6A, 1, 0x16, 0x7A, 1, 0x12, 0x64, 1, 0x0B, 0x74, 1, 0x0A,
  0x69, 1, 0x08, 0x79, 1, 0x0A, 0x65, 1, 0x06, 0x75, 1, 0x07, 0x67, 1, 0x23, 0x77, 1, 0x44,
  0xE0, 1, 0x00, 0xE9, 1, 0x30, 0xEB, 1, 0xB7, 0xEC, 1, 0x00, 0xED, 1, 0x11, 0xF0, 1, 0xB7,
  0x53, 1, 0x04, 0x54, 1, 0x04, 0x55, 1, 0x40, 0x56, 1, 0x40,
  0xA0, 2, 0x60, 0x01, 0xA1, 1, 0x84, 0xA2, 1, 0x85, 0xAB, 2, 0x00, 0x02, 0xAC, 2, 0x00, 0x06,
  0xAD, 2, 0x00, 0x03, 0xAE, 2, 0x00, 0x07, 0xC7, 1, 0x01, 0xB9, 1, 0x82, 0xBA, 1, 0x83,
  0xBB, 1, 0x00, 0xBC, 1, 0x81, 0xBD, 1, 0x02, 0xBE, 1, 0x01, 0xBF, 1, 0x04, 0xC0, 1, 0x03,
  0xC8, 1, 0x55, 0xC9, 1, 0xC9, 0xCA, 1, 0xC8, 0xCB, 1, 0xCB, 0xCC, 1, 0xCA, 0xCD, 1, 0x55,
  0xCE, 1, 0xCE, 0xCF, 1, 0xCD, 0xD0, 1, 0xD0, 0xD1, 1, 0xCF, 0xF2, 1, 0x46,
  0xA8, 1, 0x04, 0xA9, 1, 0xB0, 0xAA, 1, 0xA3, 0xB6, 1, 0x00, 0xB7, 1, 0xB0, 0xB8, 1, 0xA3,
  0xC4, 1, 0x03, 0xC5, 1, 0xB0, 0xC6, 1, 0xA3,
  0x80, 1, 0x10, 0xFF, 1, 0x00, 0x35, 1, 0x00};
static const uint8_t CMD_SLPIN = 0x10, CMD_SLPOUT = 0x11, CMD_INVOFF = 0x20, CMD_DISPON = 0x29;
static const uint8_t CMD_CASET = 0x2A, CMD_RASET = 0x2B, CMD_RAMWR = 0x2C, CMD_MADCTL = 0x36, CMD_COLMOD = 0x3A;
static const uint8_t MADCTL_ROT3 = 0x80 | 0x20, MADCTL_ROT1 = 0x40 | 0x20;   // MY|MV (Heltec's rotation 3), MX|MV

static SPIClass *s_spi = nullptr;
static uint32_t s_hz = 8000000;

static inline void csLow() { digitalWrite(cfg.display.pinCs, LOW); }
static inline void csHigh() { digitalWrite(cfg.display.pinCs, HIGH); }
static void cmd(uint8_t c, const uint8_t *d = nullptr, size_t n = 0) {
  s_spi->beginTransaction(SPISettings(s_hz, MSBFIRST, SPI_MODE0));
  csLow();
  digitalWrite(cfg.display.pinDc, LOW);
  s_spi->write(c);
  if (n) {
    digitalWrite(cfg.display.pinDc, HIGH);
    s_spi->writeBytes(d, n);
  }
  csHigh();
  s_spi->endTransaction();
}
static void cmd1(uint8_t c, uint8_t v) { cmd(c, &v, 1); }

static void panelInit() {
  const DisplayCfg &d = cfg.display;
  if (d.pinRst >= 0) {
    pinMode(d.pinRst, OUTPUT);
    digitalWrite(d.pinRst, HIGH); delay(20);
    digitalWrite(d.pinRst, LOW);  delay(20);
    digitalWrite(d.pinRst, HIGH); delay(120);
  }
  for (size_t i = 0; i + 1 < sizeof(kInit); i += 2 + kInit[i + 1]) cmd(kInit[i], &kInit[i + 2], kInit[i + 1]);
  cmd(CMD_SLPOUT); delay(120);
  cmd1(CMD_COLMOD, 0x05);   // 16-bit RGB565
  cmd1(CMD_MADCTL, cfg.display.flip ? MADCTL_ROT1 : MADCTL_ROT3);
  cmd(CMD_INVOFF);          // Heltec's driver: ips=true + invertDisplay(true) -> INVOFF
  cmd(CMD_DISPON); delay(10);
}

static void window(int x0, int y0, int x1, int y1) {
  uint8_t a[4] = {(uint8_t)(x0 >> 8), (uint8_t)x0, (uint8_t)(x1 >> 8), (uint8_t)x1};
  uint8_t b[4] = {(uint8_t)(y0 >> 8), (uint8_t)y0, (uint8_t)(y1 >> 8), (uint8_t)y1};
  cmd(CMD_CASET, a, 4);
  cmd(CMD_RASET, b, 4);
}

// ------------------------------------------------------------------ framebuffer
// Pixels are kept big-endian (as the panel wants them); s_shown holds what the panel shows, so a
// flush only sends the 8-line bands that changed.
static uint16_t *s_fb = nullptr, *s_shown = nullptr;
static bool s_forceFull = true;

static inline uint16_t be(uint16_t c) { return (uint16_t)((c >> 8) | (c << 8)); }
static void fill(int x, int y, int w, int h, uint16_t c) {
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > W) w = W - x;
  if (y + h > H) h = H - y;
  if (w <= 0 || h <= 0) return;
  uint16_t v = be(c);
  for (int j = y; j < y + h; j++) {
    uint16_t *p = s_fb + j * W + x;
    for (int i = 0; i < w; i++) p[i] = v;
  }
}
static int glyph(int x, int y, char ch, uint16_t fg, uint16_t bg, int s) {
  if (ch < 32 || ch > 126) ch = '?';
  const uint8_t *g = &kFont5x7[(ch - 32) * 5];
  for (int col = 0; col < 6; col++) {
    uint8_t bits = col < 5 ? g[col] : 0;
    for (int row = 0; row < 8; row++) fill(x + col * s, y + row * s, s, s, (bits >> row) & 1 ? fg : bg);
  }
  return x + 6 * s;
}
static int text(int x, int y, const char *s, uint16_t fg, uint16_t bg = C_BG, int scale = 1, int maxChars = 999) {
  for (int n = 0; *s && n < maxChars && x < W; n++) x = glyph(x, y, *s++, fg, bg, scale);
  return x;
}

static void flush() {
  if (!s_spi) return;
  for (int band = 0; band < H; band += 8) {
    size_t off = (size_t)band * W, len = (size_t)W * 8 * 2;
    if (!s_forceFull && !memcmp(s_fb + off, s_shown + off, len)) continue;
    window(0, band, W - 1, band + 7);
    s_spi->beginTransaction(SPISettings(s_hz, MSBFIRST, SPI_MODE0));
    csLow();
    digitalWrite(cfg.display.pinDc, LOW);
    s_spi->write(CMD_RAMWR);
    digitalWrite(cfg.display.pinDc, HIGH);
    s_spi->writeBytes((const uint8_t *)(s_fb + off), len);
    csHigh();
    s_spi->endTransaction();
    memcpy(s_shown + off, s_fb + off, len);
  }
  s_forceFull = false;
}

// ------------------------------------------------------------------ validation
#if defined(HLR_BOARD_XIAO)
static const bool kBoardHas = false;
#else
static const bool kBoardHas = true;
#endif
static const int8_t kReserved[] = {0, 1, 3, 8, 9, 10, 11, 12, 13, 14, 19, 20, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37};

bool displayBoardHas() { return kBoardHas; }

bool displayUsesPin(const RouterConfig &c, int p) {
  if (!c.display.enabled || p < 0) return false;
  const DisplayCfg &d = c.display;
  const int8_t pins[7] = {d.pinSck, d.pinMosi, d.pinCs, d.pinDc, d.pinRst, d.pinEn, d.pinBl};
  for (int8_t q : pins) if (q == p) return true;
  return false;
}

bool displayValidate(const RouterConfig &c, String &err) {
  const DisplayCfg &d = c.display;
  if (!d.enabled) return true;
  if (!kBoardHas) { err = "This board has no display connector (the HaLow module uses its free GPIOs)"; return false; }
  if (c.eth.mode != ETH_OFF) {
    err = "The display needs the SPI bus and header pins the Ethernet hat uses: set Ethernet to off to use the display";
    return false;
  }
  if (c.lora.enabled) {
    err = "The display needs the SPI bus and header pins the LoRa module uses: turn LoRa off to use the display";
    return false;
  }
  const int8_t pins[7] = {d.pinSck, d.pinMosi, d.pinCs, d.pinDc, d.pinRst, d.pinEn, d.pinBl};
  const char *pn[7] = {"SCK", "MOSI", "CS", "DC", "RST", "EN", "BL"};
  for (int i = 0; i < 7; i++) {
    int p = pins[i];
    if (p < 0) {
      if (i < 4 || i == 6) { err = String("Display ") + pn[i] + " pin is required (only RST and EN may be -1)"; return false; }
      continue;
    }
    bool bad = p > 48 || !GPIO_IS_VALID_OUTPUT_GPIO(p);
    for (int8_t q : kReserved) bad |= p == q;
    if (bad) { err = String("Display ") + pn[i] + " pin " + p + " is reserved (HaLow 1,3,8-14, BOOT 0, USB 19/20, flash/PSRAM 26-37) or invalid"; return false; }
    for (int j = 0; j < i; j++)
      if (pins[j] == p) { err = String("Display ") + pn[i] + " and " + pn[j] + " use the same GPIO"; return false; }
    if (c.gps.enabled && (p == c.gps.pinRx || p == c.gps.pinTx || p == c.gps.pinEn)) { err = String("Display ") + pn[i] + " pin " + p + " is used by GPS"; return false; }
    if (c.battery.pin >= 0 && (p == c.battery.pin || p == c.battery.ctrlPin)) { err = String("Display ") + pn[i] + " pin " + p + " is used by the battery monitor"; return false; }
  }
  return true;
}

// ------------------------------------------------------------------ state
enum DispState : uint8_t { DS_OFF = 0, DS_RUN, DS_SLEEP, DS_FAILED };
static const char *const kStateName[] = {"off", "running", "sleeping", "failed"};
static DispState s_state = DS_OFF;
static const char *s_err = "";
static uint8_t s_page = 0;
static uint32_t s_lastDrawMs = 0, s_lastPageMs = 0, s_lastInputMs = 0, s_frames = 0, s_skipped = 0, s_lastFlushUs = 0;
static uint32_t s_testUntilMs = 0;
static bool s_btnDown = false;
static uint32_t s_btnChangeMs = 0;

static void backlight(bool on) {
  const DisplayCfg &d = cfg.display;
  if (d.pinBl < 0) return;
  analogWrite(d.pinBl, on ? (int)d.brightness * 255 / 100 : 0);   // LEDC PWM
}

// ------------------------------------------------------------------ status helpers
static cJSON *obj(cJSON *o, const char *k) { return o ? cJSON_GetObjectItemCaseSensitive(o, k) : nullptr; }
static const char *str(cJSON *o, const char *k, const char *def = "") {
  cJSON *v = obj(o, k);
  return cJSON_IsString(v) && v->valuestring ? v->valuestring : def;
}
static double num(cJSON *o, const char *k, double def = 0) {
  cJSON *v = obj(o, k);
  return cJSON_IsNumber(v) ? v->valuedouble : def;
}
static bool flag(cJSON *o, const char *k) { return cJSON_IsTrue(obj(o, k)); }
static bool has(cJSON *o, const char *k) { cJSON *v = obj(o, k); return v && !cJSON_IsNull(v); }
static int count(cJSON *o, const char *k) { return cJSON_GetArraySize(obj(o, k)); }

static String uptimeStr(uint32_t s) {
  char b[24];
  if (s >= 86400) snprintf(b, sizeof(b), "%lud %02lu:%02lu", (unsigned long)(s / 86400), (unsigned long)(s / 3600 % 24), (unsigned long)(s / 60 % 60));
  else snprintf(b, sizeof(b), "%02lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
  return b;
}
static String rateStr(double bps) {   // bytes/s -> bit/s, short
  double b = bps * 8;
  char s[16];
  if (b >= 1e6) snprintf(s, sizeof(s), "%.1fM", b / 1e6);
  else if (b >= 1e3) snprintf(s, sizeof(s), "%.0fk", b / 1e3);
  else snprintf(s, sizeof(s), "%.0f", b);
  return s;
}
static String bytesStr(double v) {
  char s[16];
  if (v >= 1e9) snprintf(s, sizeof(s), "%.2fG", v / 1e9);
  else if (v >= 1e6) snprintf(s, sizeof(s), "%.1fM", v / 1e6);
  else if (v >= 1e3) snprintf(s, sizeof(s), "%.0fk", v / 1e3);
  else snprintf(s, sizeof(s), "%.0f", v);
  return s;
}
static const char *macTail(const char *mac, char *buf) {   // "..ED:44:F8"
  size_t l = strlen(mac);
  snprintf(buf, 16, "..%s", l > 8 ? mac + l - 8 : mac);
  return buf;
}

// ------------------------------------------------------------------ page layout
// A page is drawn row by row; each item writes one row (label + value) or, for list items, one
// row per entry. The text size scales the 5x7 font: 1 = 36 x 13 characters, 2 = 18 x 6, 3 = 12 x 4.
struct Ctx {
  cJSON *st;
  int scale, cols, rows, row, labelCols;
  bool labels;
  int reserve;   // rows the items after the current one need (lists leave them room)
};
static int rowY(const Ctx &c, int r) { return TITLE_H + 2 + r * 9 * c.scale; }

static void line(Ctx &c, const char *label, const String &value, uint16_t col = C_FG) {
  if (c.row >= c.rows) return;
  int y = rowY(c, c.row++), x = 2;
  if (c.labels && c.labelCols) {
    if (label && *label) text(x, y, label, C_DIM, C_BG, c.scale, c.labelCols - 1);
    x += c.labelCols * CW * c.scale;
  }
  text(x, y, value.c_str(), col, C_BG, c.scale, c.cols - (x - 2) / (CW * c.scale));
}
static bool listRoom(const Ctx &c) { return c.row < c.rows - c.reserve; }
static void listLine(Ctx &c, const String &value, uint16_t col = C_FG) {   // a list entry: the full width
  if (c.row >= c.rows) return;
  text(2, rowY(c, c.row++), value.c_str(), col, C_BG, c.scale, c.cols);
}
static void off(Ctx &c, const char *label, const char *why = "off") { line(c, label, why, C_DIM); }

// ------------------------------------------------------------------ item catalog
// id (saved in the config), label (5 characters at most), group and description (web UI),
// list = one row per entry.
struct DispItem {
  const char *id, *label, *group, *desc;
  bool list;
  void (*draw)(Ctx &c, const DispItem &it);
};

#define ITEM(fn) static void fn(Ctx &c, const DispItem &it)
#define S(k) obj(c.st, k)

// --- system
ITEM(iHost) { line(c, it.label, str(S("sys"), "hostname")); }
ITEM(iFw) { line(c, it.label, String("v") + str(S("sys"), "fw") + " " + str(S("sys"), "board")); }
ITEM(iUptime) { line(c, it.label, uptimeStr((uint32_t)num(S("sys"), "uptime"))); }
ITEM(iTime) {
  time_t t = (time_t)num(S("sys"), "time");
  if (t < 1700000000) { off(c, it.label, "not set"); return; }
  struct tm tm;
  localtime_r(&t, &tm);
  char b[24];
  strftime(b, sizeof(b), "%Y-%m-%d %H:%M", &tm);
  line(c, it.label, b);
}
ITEM(iClock) {
  time_t t = (time_t)num(S("sys"), "time");
  if (t < 1700000000) { off(c, it.label, "--:--"); return; }
  struct tm tm;
  localtime_r(&t, &tm);
  char b[12];
  strftime(b, sizeof(b), "%H:%M:%S", &tm);
  line(c, it.label, b);
}
ITEM(iTemp) {
  double t = num(S("sys"), "temp_c");
  line(c, it.label, String((int)lround(t)) + " C", t > 75 ? C_BAD : t > 60 ? C_WARN : C_FG);
}
ITEM(iCpu) {
  cJSON *cpu = S("cpu");
  if (!has(cpu, "load")) { off(c, it.label, "measuring"); return; }
  int l = (int)num(cpu, "load");
  line(c, it.label, String(l) + "% @ " + (int)num(cpu, "mhz") + " MHz", l > 85 ? C_BAD : l > 60 ? C_WARN : C_FG);
}
ITEM(iCpuCores) {
  cJSON *cores = obj(S("cpu"), "cores");
  String v;
  for (int i = 0; i < cJSON_GetArraySize(cores); i++) {
    cJSON *x = cJSON_GetArrayItem(cores, i);
    v += String(i ? "  " : "") + "core" + i + " " + (cJSON_IsNumber(x) ? String((int)x->valuedouble) + "%" : String("-"));
  }
  line(c, it.label, v);
}
ITEM(iHeap) {
  cJSON *sys = S("sys");
  int f = (int)(num(sys, "heap_free") / 1024), m = (int)(num(sys, "heap_min") / 1024);
  line(c, it.label, String(f) + "k free, min " + m + "k", m < 24 ? C_BAD : f < 48 ? C_WARN : C_FG);
}
ITEM(iPsram) { line(c, it.label, String((int)(num(S("sys"), "psram_free") / 1024)) + "k free"); }
ITEM(iMemDrops) {
  cJSON *m = S("mem");
  int tx = (int)num(m, "halow_tx_dropped_lowmem"), rx = (int)num(m, "halow_rx_dropped_lowmem");
  line(c, it.label, String("tx ") + tx + "  rx " + rx, tx || rx ? C_WARN : C_FG);
}
ITEM(iReset) { line(c, it.label, str(obj(S("sys"), "last_restart"), "cause", str(S("sys"), "reset_reason"))); }
ITEM(iMac) { line(c, it.label, str(S("sys"), "mac")); }

// --- WAN
ITEM(iWan) {
  cJSON *w = S("wan");
  if (flag(w, "up")) line(c, it.label, String(str(w, "iface")) + " " + str(w, "ip"), C_OK);
  else line(c, it.label, strcmp(str(w, "iface"), "none") ? String(str(w, "iface")) + " down" : String("none"), C_BAD);
}
ITEM(iWanIp) { cJSON *w = S("wan"); line(c, it.label, String(str(w, "ip")) + "/" + str(w, "mask")); }
ITEM(iWanGw) { line(c, it.label, str(S("wan"), "gw")); }
ITEM(iWanDns) { cJSON *w = S("wan"); line(c, it.label, String(str(w, "dns1")) + " " + str(w, "dns2")); }
ITEM(iWanHealth) {
  cJSON *u = cJSON_GetArrayItem(S("uplinks"), 0);
  for (int i = 0; i < count(c.st, "uplinks"); i++) {
    cJSON *x = cJSON_GetArrayItem(S("uplinks"), i);
    if (flag(x, "active")) { u = x; break; }
  }
  if (!u) { line(c, it.label, flag(S("wan"), "up") ? "up" : "down", flag(S("wan"), "up") ? C_OK : C_BAD); return; }
  String v = String(str(u, "state"));
  if (has(u, "gw_rtt_ms")) v += String(" gw ") + (int)num(u, "gw_rtt_ms") + "ms";
  if (has(u, "inet_rtt_ms")) v += String(" net ") + (int)num(u, "inet_rtt_ms") + "ms";
  line(c, it.label, v, !strcmp(str(u, "state"), "healthy") ? C_OK : C_WARN);
}
ITEM(iWanSwitch) {
  cJSON *w = S("wan"), *ls = obj(w, "last_switch");
  String v = String((int)num(w, "switches"));
  if (ls) v += String(", last ") + str(ls, "from") + ">" + str(ls, "to");
  line(c, it.label, v);
}
ITEM(iUplinks) {
  cJSON *ul = S("uplinks");
  int n = count(c.st, "uplinks");
  if (!n) { cJSON *w = S("wan"); listLine(c, String(str(w, "iface")) + " " + str(w, "ip"), flag(w, "up") ? C_OK : C_BAD); return; }
  for (int i = 0; i < n && listRoom(c); i++) {
    cJSON *u = cJSON_GetArrayItem(ul, i);
    const char *s = str(u, "state");
    char b[48];
    snprintf(b, sizeof(b), "%-5s %-8.8s %s%s", str(u, "iface"), s, str(u, "ip"), flag(u, "active") ? " *" : "");
    listLine(c, b, !strcmp(s, "healthy") ? C_OK : !strcmp(s, "absent") ? C_DIM : C_WARN);
  }
}

// --- traffic (netstats.cpp)
static void rateLine(Ctx &c, const DispItem &it, const char *k) {
  cJSON *t = obj(S("traffic"), k);
  line(c, it.label, String("v") + rateStr(num(t, "rx_bps")) + " ^" + rateStr(num(t, "tx_bps")) + " bit/s");
}
static void totalLine(Ctx &c, const DispItem &it, const char *k) {
  cJSON *t = obj(S("traffic"), k);
  line(c, it.label, String("v") + bytesStr(num(t, "rx_bytes")) + " ^" + bytesStr(num(t, "tx_bytes")) + " B");
}
ITEM(iRateWan) { rateLine(c, it, "wan"); }
ITEM(iRateHalow) { rateLine(c, it, "halow"); }
ITEM(iRateWifi) { rateLine(c, it, "wifi"); }
ITEM(iRateEth) { rateLine(c, it, "eth"); }
ITEM(iRateUsb) { rateLine(c, it, "usb"); }
ITEM(iTotWan) { totalLine(c, it, "wan"); }
ITEM(iTotHalow) { totalLine(c, it, "halow"); }
ITEM(iTotWifi) { totalLine(c, it, "wifi"); }
ITEM(iTotEth) { totalLine(c, it, "eth"); }
ITEM(iTotUsb) { totalLine(c, it, "usb"); }
ITEM(iTraffic) {
  static const char *const k[] = {"wan", "halow", "wifi", "eth", "usb"};
  for (const char *x : k) {
    if (!listRoom(c)) break;
    cJSON *t = obj(S("traffic"), x);
    if (!num(t, "rx_bytes") && !num(t, "tx_bytes")) continue;   // an interface that carried nothing
    char b[48];
    snprintf(b, sizeof(b), "%-5s v%-6s ^%-6s %s", x, rateStr(num(t, "rx_bps")).c_str(), rateStr(num(t, "tx_bps")).c_str(),
             bytesStr(num(t, "rx_bytes") + num(t, "tx_bytes")).c_str());
    listLine(c, b);
  }
}

// --- HaLow
static bool halowIsAp(cJSON *h) { return !strcmp(str(h, "mode"), "ap") || !strcmp(str(h, "mode"), "mesh_gw"); }
ITEM(iHalow) {
  cJSON *h = S("halow");
  const char *m = str(h, "mode", "off");
  if (!strcmp(m, "off")) { off(c, it.label); return; }
  if (halowIsAp(h)) {
    int n = count(h, "clients");
    line(c, it.label, String(m) + " ch" + (int)num(h, "channel") + ", " + n + " station" + (n == 1 ? "" : "s"), flag(h, "started") ? C_OK : C_BAD);
  } else if (flag(h, "connected")) line(c, it.label, String(m) + " " + (int)num(h, "rssi") + "dBm " + str(h, "ip"), C_OK);
  else line(c, it.label, String(m) + ", not connected", C_WARN);
}
ITEM(iHalowSsid) { line(c, it.label, str(S("halow"), "ssid")); }
ITEM(iHalowChan) {
  cJSON *h = S("halow");
  char b[40];
  snprintf(b, sizeof(b), "%.1f MHz, %d MHz %s", num(h, "freq_khz") / 1000.0, (int)num(h, "bw"), str(h, "region"));
  line(c, it.label, b);
}
ITEM(iHalowIp) { line(c, it.label, str(S("halow"), "ip")); }
ITEM(iHalowSignal) {
  cJSON *h = S("halow");
  if (halowIsAp(h) || !flag(h, "connected")) { off(c, it.label, halowIsAp(h) ? "AP: see stations" : "not connected"); return; }
  int r = (int)num(h, "rssi");
  line(c, it.label, String(r) + " dBm, noise " + (int)num(h, "noise"), r > -75 ? C_OK : r > -90 ? C_WARN : C_BAD);
}
ITEM(iHalowBssid) { line(c, it.label, str(S("halow"), "bssid")); }
ITEM(iHalowStas) { line(c, it.label, String(count(S("halow"), "clients"))); }
ITEM(iHalowStaList) {
  cJSON *cl = obj(S("halow"), "clients");
  int n = cJSON_GetArraySize(cl);
  if (!n) { listLine(c, "no stations", C_DIM); return; }
  for (int i = 0; i < n && listRoom(c); i++) {
    cJSON *x = cJSON_GetArrayItem(cl, i);
    int r = (int)num(x, "rssi");
    listLine(c, String(str(x, "mac")) + " " + r + "dBm", r > -75 ? C_FG : r > -90 ? C_WARN : C_BAD);
  }
}
ITEM(iHalowRelay) {
  cJSON *r = obj(S("halow"), "relay");
  if (!r || !flag(r, "on")) { off(c, it.label); return; }
  line(c, it.label, String("uc ") + (int)num(r, "ucast") + " bc " + (int)num(r, "bcast") + " err " + (int)num(r, "tx_err"),
       num(r, "tx_err") || num(r, "drop_nomem") ? C_WARN : C_FG);
}
ITEM(iHalowWd) {
  cJSON *w = obj(S("halow"), "wd");
  if (!w) { off(c, it.label, "-"); return; }
  line(c, it.label, String((int)num(w, "fails")) + " fails " + (int)num(w, "reassocs") + " reassoc " + (int)num(w, "restarts") + " rst");
}

// --- Wi-Fi, Ethernet, USB
ITEM(iWifi) {
  cJSON *w = S("wifi");
  const char *m = str(w, "mode", "off");
  if (!strcmp(m, "off")) { off(c, it.label); return; }
  String v = m;
  if (has(w, "ap_ssid")) v += String(" ") + str(w, "ap_ssid") + " (" + count(w, "clients") + ")";
  if (strlen(str(w, "sta_ssid"))) v += flag(w, "sta_connected") ? String(" ") + (int)num(w, "sta_rssi") + "dBm" : String(" sta down");
  line(c, it.label, v);
}
ITEM(iWifiAp) {
  cJSON *w = S("wifi");
  if (!has(w, "ap_ssid")) { off(c, it.label); return; }
  line(c, it.label, String(str(w, "ap_ssid")) + " ch" + (int)num(w, "ap_channel"));
}
ITEM(iWifiSta) {
  cJSON *w = S("wifi");
  if (!strlen(str(w, "sta_ssid"))) { off(c, it.label); return; }
  if (!flag(w, "sta_connected")) { line(c, it.label, String(str(w, "sta_ssid")) + " down", C_WARN); return; }
  line(c, it.label, String(str(w, "sta_ssid")) + " " + (int)num(w, "sta_rssi") + "dBm", C_OK);
}
ITEM(iWifiClients) { line(c, it.label, String(count(S("wifi"), "clients"))); }
ITEM(iEth) {
  cJSON *e = S("eth");
  const char *m = str(e, "mode", "off");
  if (!strcmp(m, "off")) { off(c, it.label); return; }
  if (!flag(e, "present")) { line(c, it.label, "no chip", C_BAD); return; }
  if (!flag(e, "link")) { line(c, it.label, String(m) + ", no cable link", C_WARN); return; }
  line(c, it.label, String(m) + " " + (int)num(e, "speed") + "M " + (flag(e, "full_duplex") ? "full" : "half"), C_OK);
}
ITEM(iEthIp) { cJSON *e = S("eth"); if (!strcmp(str(e, "mode", "off"), "off")) off(c, it.label); else line(c, it.label, str(e, "ip")); }
ITEM(iUsb) {
  cJSON *u = S("usb");
  const char *m = str(u, "mode", "off");
  if (!strcmp(m, "off")) { off(c, it.label); return; }
  line(c, it.label, String(m) + (flag(u, "link") ? " up " : " down ") + str(u, "ip"), flag(u, "link") ? C_FG : C_WARN);
}
ITEM(iUsbIp) { cJSON *u = S("usb"); if (!strcmp(str(u, "mode", "off"), "off")) off(c, it.label); else line(c, it.label, str(u, "ip")); }

// --- LAN, clients, network
ITEM(iLeases) { int n = count(c.st, "leases"); line(c, it.label, String(n) + " with an address"); }
ITEM(iClientList) {
  cJSON *ls = S("leases");
  int n = cJSON_GetArraySize(ls);
  if (!n) { listLine(c, "no devices", C_DIM); return; }
  for (int i = 0; i < n; i++) {
    if (!listRoom(c)) {   // replace the last row with the number left out
      if (c.row > 0) { c.row--; fill(0, rowY(c, c.row), W, 9 * c.scale, C_BG); listLine(c, String("... ") + (n - i + 1) + " more", C_DIM); }
      break;
    }
    cJSON *l = cJSON_GetArrayItem(ls, i);
    const char *host = str(l, "host");
    char tail[16], b[64];
    snprintf(b, sizeof(b), "%-15s %-5.5s %s", str(l, "ip"), str(l, "iface"), *host ? host : macTail(str(l, "mac"), tail));
    listLine(c, b);
  }
}
ITEM(iLans) {
  cJSON *lans = S("lans");
  for (int i = 0; i < cJSON_GetArraySize(lans) && listRoom(c); i++) {
    cJSON *l = cJSON_GetArrayItem(lans, i);
    char b[48];
    snprintf(b, sizeof(b), "%-5s %s%s%s", str(l, "iface"), str(l, "ip"), flag(l, "dhcp") ? " dhcp" : "", flag(l, "nat") ? " nat" : "");
    listLine(c, b, flag(l, "up") ? C_FG : C_DIM);
  }
}
static char (*s_nodeNames)[24] = nullptr;   // 16 names, in PSRAM (allocated with the framebuffer)
static int s_nodes = -1, s_netDevices = 0;   // filled once per frame (clientsNetworkCounts)
ITEM(iNodes) { line(c, it.label, s_nodes < 0 ? String("-") : String(s_nodes) + " router" + (s_nodes == 1 ? "" : "s")); }
ITEM(iNetDevices) { line(c, it.label, String(s_netDevices) + " on the network"); }
ITEM(iNodeList) {
  for (int i = 0; s_nodeNames && i < s_nodes && i < 16 && listRoom(c); i++) listLine(c, String(i ? "  " : "* ") + s_nodeNames[i], i ? C_FG : C_ACC);
}

// --- battery, GPS, LoRa
ITEM(iBattery) {
  cJSON *b = S("battery");
  if (!flag(b, "enabled")) { off(c, it.label); return; }
  if (!has(b, "percent")) { line(c, it.label, str(b, "state"), C_DIM); return; }
  int p = (int)num(b, "percent");
  char v[24];
  snprintf(v, sizeof(v), "%.2f V  %d%%", num(b, "voltage"), p);
  line(c, it.label, v, p < 10 ? C_BAD : p < 25 ? C_WARN : C_OK);
}
ITEM(iBatteryBar) {
  cJSON *b = S("battery");
  if (!flag(b, "enabled") || !has(b, "percent")) { off(c, it.label); return; }
  int p = (int)num(b, "percent"), cells = 10, full = (p + 5) / 10;
  String v = "[";
  for (int i = 0; i < cells; i++) v += i < full ? "#" : ".";
  v += String("] ") + p + "%";
  line(c, it.label, v, p < 10 ? C_BAD : p < 25 ? C_WARN : C_OK);
}
ITEM(iGps) {
  cJSON *g = S("gps");
  if (!flag(g, "enabled")) { off(c, it.label); return; }
  if (!flag(g, "detected")) { line(c, it.label, str(g, "state"), C_WARN); return; }
  if (flag(g, "fix")) line(c, it.label, String(str(g, "fix_type")) + " fix, " + (int)num(g, "sats_used") + " sats", C_OK);
  else line(c, it.label, String("no fix (") + (int)num(g, "sats_view") + " in view)", C_WARN);
}
ITEM(iGpsPos) {
  cJSON *g = S("gps"), *h = cJSON_GetObjectItem(g, "host");   // without a fix: the host's position, marked "h"
  bool host = !flag(g, "fix") && cJSON_IsObject(h);
  if (host) g = h;
  if (!has(g, "lat")) { off(c, it.label, "no position"); return; }
  char b[32];
  snprintf(b, sizeof(b), "%.5f,%.5f%s", num(g, "lat"), num(g, "lon"), host ? " h" : "");
  line(c, it.label, b, host || flag(g, "fix") ? C_FG : C_DIM);
}
ITEM(iGpsAlt) { cJSON *g = S("gps"); if (!has(g, "alt_m")) off(c, it.label, "-"); else line(c, it.label, String((int)num(g, "alt_m")) + " m"); }
ITEM(iGpsSpeed) {
  cJSON *g = S("gps");
  if (!has(g, "speed_kmh")) { off(c, it.label, "-"); return; }
  char b[24];
  snprintf(b, sizeof(b), "%.1f km/h %d deg", num(g, "speed_kmh"), (int)num(g, "course_deg"));
  line(c, it.label, b);
}
ITEM(iGpsSats) { cJSON *g = S("gps"); line(c, it.label, String((int)num(g, "sats_used")) + " used / " + (int)num(g, "sats_view") + " in view"); }
ITEM(iGpsTime) {
  cJSON *g = S("gps");
  if (!has(g, "utc")) { off(c, it.label, "-"); return; }
  time_t t = (time_t)num(g, "utc");
  struct tm tm;
  gmtime_r(&t, &tm);
  char b[24];
  strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &tm);
  line(c, it.label, b);
}
ITEM(iLora) {
  cJSON *l = S("lora");
  if (!flag(l, "enabled")) { off(c, it.label); return; }
  line(c, it.label, String(str(l, "state")) + " " + str(l, "chip") + " " + str(l, "modem"), !strcmp(str(l, "state"), "running") ? C_OK : C_WARN);
}
ITEM(iLoraStats) {
  cJSON *l = S("lora");
  if (!flag(l, "enabled")) { off(c, it.label); return; }
  String v = String("rx ") + (int)num(l, "rx_packets") + " tx " + (int)num(l, "tx_packets");
  if (has(l, "last_rssi")) v += String(" ") + (int)num(l, "last_rssi") + "dBm";
  line(c, it.label, v);
}

// --- layout helpers
ITEM(iBlank) { if (c.row < c.rows) c.row++; }
ITEM(iRule) {
  if (c.row >= c.rows) return;
  int y = rowY(c, c.row++) + 4 * c.scale;
  fill(2, y, W - 4, c.scale, C_DIM);
}

#undef S
#undef ITEM

static const DispItem kItems[] = {
  {"hostname", "Host", "System", "Hostname", false, iHost},
  {"firmware", "FW", "System", "Firmware version and board", false, iFw},
  {"uptime", "Up", "System", "Time since boot", false, iUptime},
  {"date_time", "Time", "System", "Local date and time (once NTP or GPS set the clock)", false, iTime},
  {"clock", "Clock", "System", "Local time, with seconds", false, iClock},
  {"temperature", "Temp", "System", "Chip temperature", false, iTemp},
  {"cpu", "CPU", "System", "CPU load (both cores) and clock", false, iCpu},
  {"cpu_cores", "Cores", "System", "CPU load of each core", false, iCpuCores},
  {"memory", "RAM", "System", "Internal RAM free and lowest since boot", false, iHeap},
  {"psram", "PSRAM", "System", "PSRAM free", false, iPsram},
  {"mem_drops", "Drops", "System", "HaLow packets dropped for low RAM (tx / rx)", false, iMemDrops},
  {"last_restart", "Reset", "System", "Cause of the last restart", false, iReset},
  {"mac", "MAC", "System", "The unit's MAC address", false, iMac},
  {"wan", "WAN", "Internet / WAN", "Active uplink, its address and state", false, iWan},
  {"wan_ip", "IP", "Internet / WAN", "WAN address and mask", false, iWanIp},
  {"wan_gateway", "GW", "Internet / WAN", "WAN gateway", false, iWanGw},
  {"wan_dns", "DNS", "Internet / WAN", "Upstream DNS servers", false, iWanDns},
  {"wan_health", "Inet", "Internet / WAN", "Uplink health and gateway / internet round trip", false, iWanHealth},
  {"wan_switches", "Swch", "Internet / WAN", "Uplink switches since boot and the last one", false, iWanSwitch},
  {"uplinks", "", "Internet / WAN", "Every uplink with its state (list)", true, iUplinks},
  {"rate_wan", "WAN", "Traffic", "WAN traffic now (down / up)", false, iRateWan},
  {"rate_halow", "HaLow", "Traffic", "HaLow traffic now", false, iRateHalow},
  {"rate_wifi", "WiFi", "Traffic", "Wi-Fi traffic now", false, iRateWifi},
  {"rate_eth", "Eth", "Traffic", "Ethernet traffic now", false, iRateEth},
  {"rate_usb", "USB", "Traffic", "USB network traffic now", false, iRateUsb},
  {"total_wan", "WAN", "Traffic", "WAN data since boot", false, iTotWan},
  {"total_halow", "HaLow", "Traffic", "HaLow data since boot", false, iTotHalow},
  {"total_wifi", "WiFi", "Traffic", "Wi-Fi data since boot", false, iTotWifi},
  {"total_eth", "Eth", "Traffic", "Ethernet data since boot", false, iTotEth},
  {"total_usb", "USB", "Traffic", "USB network data since boot", false, iTotUsb},
  {"traffic", "", "Traffic", "Every interface: rate and total (list)", true, iTraffic},
  {"halow", "HaLow", "Wi-Fi HaLow", "HaLow role and state", false, iHalow},
  {"halow_ssid", "SSID", "Wi-Fi HaLow", "HaLow network name", false, iHalowSsid},
  {"halow_channel", "Chan", "Wi-Fi HaLow", "Frequency, bandwidth and region", false, iHalowChan},
  {"halow_ip", "IP", "Wi-Fi HaLow", "HaLow address", false, iHalowIp},
  {"halow_signal", "Sig", "Wi-Fi HaLow", "Signal and noise (station)", false, iHalowSignal},
  {"halow_bssid", "BSSID", "Wi-Fi HaLow", "Access point the station uses", false, iHalowBssid},
  {"halow_stations", "Stas", "Wi-Fi HaLow", "Number of connected stations (access point)", false, iHalowStas},
  {"halow_station_list", "", "Wi-Fi HaLow", "Every connected station with its signal (list)", true, iHalowStaList},
  {"halow_relay", "Relay", "Wi-Fi HaLow", "Station-to-station relay counters", false, iHalowRelay},
  {"halow_watchdog", "Watch", "Wi-Fi HaLow", "Link watchdog counters (station)", false, iHalowWd},
  {"wifi", "WiFi", "Wi-Fi 2.4 GHz", "Wi-Fi role, access point clients and station signal", false, iWifi},
  {"wifi_ap", "AP", "Wi-Fi 2.4 GHz", "Access point name and channel", false, iWifiAp},
  {"wifi_sta", "STA", "Wi-Fi 2.4 GHz", "Network the station uses and its signal", false, iWifiSta},
  {"wifi_clients", "WiCl", "Wi-Fi 2.4 GHz", "Number of Wi-Fi clients", false, iWifiClients},
  {"ethernet", "Eth", "Ethernet / USB", "Ethernet role, cable link, speed and duplex", false, iEth},
  {"eth_ip", "EthIP", "Ethernet / USB", "Ethernet address", false, iEthIp},
  {"usb", "USB", "Ethernet / USB", "USB networking role, link and address", false, iUsb},
  {"usb_ip", "USBIP", "Ethernet / USB", "USB networking address", false, iUsbIp},
  {"clients", "LAN", "Clients and network", "Number of devices with a lease from this unit", false, iLeases},
  {"client_list", "", "Clients and network", "Every device with a lease: address, LAN, name (list)", true, iClientList},
  {"lans", "", "Clients and network", "Every LAN with its address (list)", true, iLans},
  {"nodes", "Nodes", "Clients and network", "Number of routers (HaLowRouter units) in the network", false, iNodes},
  {"network_devices", "Devs", "Clients and network", "Number of devices on the whole network (all units)", false, iNetDevices},
  {"node_list", "", "Clients and network", "Every router in the network, this one first (list)", true, iNodeList},
  {"battery", "Batt", "Battery and GPS", "Battery voltage and charge", false, iBattery},
  {"battery_bar", "Batt", "Battery and GPS", "Battery charge as a bar", false, iBatteryBar},
  {"gps", "GPS", "Battery and GPS", "GPS state, fix and satellites", false, iGps},
  {"gps_position", "Pos", "Battery and GPS", "Latitude, longitude", false, iGpsPos},
  {"gps_altitude", "Alt", "Battery and GPS", "Altitude", false, iGpsAlt},
  {"gps_speed", "Speed", "Battery and GPS", "Speed and heading", false, iGpsSpeed},
  {"gps_satellites", "Sats", "Battery and GPS", "Satellites used and in view", false, iGpsSats},
  {"gps_time", "UTC", "Battery and GPS", "GPS time (UTC)", false, iGpsTime},
  {"lora", "LoRa", "LoRa", "LoRa state, chip and modem", false, iLora},
  {"lora_stats", "LoRa", "LoRa", "LoRa packets and last signal", false, iLoraStats},
  {"blank", "", "Layout", "An empty row", false, iBlank},
  {"line", "", "Layout", "A horizontal line", false, iRule},
};
static const int NITEMS = sizeof(kItems) / sizeof(kItems[0]);
static_assert(NITEMS < 255, "item ids are uint8_t");

int displayItemId(const char *name) {
  for (int i = 0; i < NITEMS; i++) if (!strcmp(kItems[i].id, name)) return i;
  return -1;
}
const char *displayItemName(uint8_t id) { return id < NITEMS ? kItems[id].id : "blank"; }

String displayItemsJson() {
  cJSON *a = cJSON_CreateArray();
  for (int i = 0; i < NITEMS; i++) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", kItems[i].id);
    cJSON_AddStringToObject(o, "group", kItems[i].group);
    cJSON_AddStringToObject(o, "desc", kItems[i].desc);
    cJSON_AddBoolToObject(o, "list", kItems[i].list);
    cJSON_AddItemToArray(a, o);
  }
  char *s = cJSON_PrintUnformatted(a);
  String r = s ? s : "[]";
  free(s);
  cJSON_Delete(a);
  return r;
}

static void setPage(DisplayPage &p, const char *title, uint8_t size, std::initializer_list<const char *> items) {
  memset(&p, 0, sizeof(p));
  strlcpy(p.title, title, sizeof(p.title));
  p.size = size;
  p.labels = true;
  for (const char *n : items) {
    int id = displayItemId(n);
    if (id >= 0 && p.n < MAX_DISPLAY_ITEMS) p.items[p.n++] = (uint8_t)id;
  }
}

void displayDefaultPages(DisplayCfg &d) {
  setPage(d.pages[0], "", 1, {"wan", "halow", "ethernet", "wifi", "usb", "clients", "nodes", "battery", "gps", "cpu", "memory", "uptime", "date_time"});
  setPage(d.pages[1], "HaLow", 1, {"halow", "halow_ssid", "halow_channel", "halow_ip", "halow_signal", "halow_stations", "halow_station_list"});
  setPage(d.pages[2], "Clients", 1, {"clients", "client_list"});
  setPage(d.pages[3], "Traffic", 1, {"rate_wan", "total_wan", "line", "traffic"});
  setPage(d.pages[4], "Network", 1, {"uplinks", "line", "lans", "nodes", "node_list"});
  d.pageCount = 5;
}

// ------------------------------------------------------------------ drawing a page
static void title(cJSON *st, const DisplayPage &pg) {
  cJSON *wan = obj(st, "wan");
  bool up = flag(wan, "up");
  uint16_t bg = up ? C_TITLE_OK : (strcmp(str(wan, "iface"), "none") ? C_TITLE_BAD : C_TITLE_WARN);
  fill(0, 0, W, TITLE_H, bg);
  text(2, 2, pg.title[0] ? pg.title : str(obj(st, "sys"), "hostname", "HaLowRouter"), C_FG, bg, 1, 28);
  char p[8];
  snprintf(p, sizeof(p), "%u/%u", s_page + 1, cfg.display.pageCount);
  text(W - 2 - (int)strlen(p) * CW, 2, p, C_FG, bg);
}

static void drawPage(cJSON *st, const DisplayPage &pg) {
  Ctx c;
  c.st = st;
  c.scale = pg.size < 1 ? 1 : pg.size > 3 ? 3 : pg.size;
  c.cols = (W - 4) / (CW * c.scale);
  c.rows = (H - TITLE_H - 2 + 2 * c.scale) / (9 * c.scale);   // rows 9*scale apart; the last needs only its 7*scale glyphs (13/6/4)
  c.row = 0;
  c.labels = pg.labels;
  c.labelCols = 0;
  if (pg.labels)   // the longest label on the page + a space, at most 6 columns
    for (int i = 0; i < pg.n; i++) {
      int l = (int)strlen(kItems[pg.items[i]].label);
      if (l + 1 > c.labelCols) c.labelCols = l + 1 > 6 ? 6 : l + 1;
    }
  for (int i = 0; i < pg.n && c.row < c.rows; i++) {
    c.reserve = 0;
    for (int j = i + 1; j < pg.n; j++) c.reserve++;   // one row for each item after this one
    const DispItem &it = kItems[pg.items[i] < NITEMS ? pg.items[i] : NITEMS - 2];
    it.draw(c, it);
  }
  if (!pg.n) text(2, rowY(c, 0), "(no items on this page)", C_DIM, C_BG, 1);
}

// The status snapshot is a few thousand small cJSON nodes. HaLowRouter.ino installs cJSON hooks that
// put every cJSON allocation in PSRAM first (jsonAlloc), so the snapshot stays out of the internal RAM
// the HaLow data path needs; the display must not change those process-wide hooks.

// Internal RAM is where HaLow packets live: memguard.cpp drops bulk HaLow TX below 48 KB free. The
// display only redraws with a clear margin above that, so it never pushes the router into dropping
// traffic. While it is paused the last picture stays, with "low RAM" in the title bar.
static const size_t DISP_MIN_FREE = 60 * 1024;   // the 48 KB floor + up to ~8 KB a frame can take briefly (measured on ed28, 6 stations)
static bool s_paused = false;
static uint32_t s_pausedFrames = 0;

static void markPaused() {
  if (s_paused) return;
  s_paused = true;
  static const char *msg = "low RAM, paused";
  int w = (int)strlen(msg) * CW + 4;
  fill(W - w - 30, 0, w, TITLE_H, C_TITLE_BAD);
  text(W - w - 28, 2, msg, C_FG, C_TITLE_BAD);
  flush();   // a few framebuffer bands: no allocation
}

// The first minute after boot is when HaLow stations rejoin all at once and internal RAM dips
// lowest: the display keeps its boot splash until then and builds no status snapshot.
static const uint32_t DISP_START_DELAY_MS = 60000;

static void drawStatus() {
  if (millis() < DISP_START_DELAY_MS) return;
  if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < DISP_MIN_FREE) { s_skipped++; s_pausedFrames++; markPaused(); return; }
  s_paused = false;
  if (s_page >= cfg.display.pageCount) s_page = 0;
  const DisplayPage &pg = cfg.display.pages[s_page];
  bool wantNodes = false;
  for (int i = 0; i < pg.n; i++) {
    const char *id = kItems[pg.items[i] < NITEMS ? pg.items[i] : 0].id;
    wantNodes |= !strcmp(id, "nodes") || !strcmp(id, "node_list") || !strcmp(id, "network_devices");
  }
  if (wantNodes && s_nodeNames) s_nodes = clientsNetworkCounts(&s_netDevices, s_nodeNames, 16);
  cJSON *st = (cJSON *)netStatusTree();   // PSRAM-first through the global cJSON hooks
  if (!st) { s_skipped++; return; }
  fill(0, 0, W, H, C_BG);
  title(st, pg);
  drawPage(st, pg);
  cJSON_Delete(st);
  uint32_t t0 = micros();
  flush();
  s_lastFlushUs = micros() - t0;
  s_frames++;
}

static void drawTest() {   // colour bars + orientation marks: checks colour order and rotation
  const uint16_t bars[] = {rgb(255, 0, 0), rgb(0, 255, 0), rgb(0, 0, 255), rgb(255, 255, 255), rgb(255, 255, 0), rgb(0, 255, 255), rgb(255, 0, 255), C_BG};
  for (int i = 0; i < 8; i++) fill(i * W / 8, 0, W / 8 + 1, H, bars[i]);
  fill(0, 0, W, 12, C_BG);
  text(2, 2, "R G B W Y C M K   top-left", C_FG);
  fill(W - 10, H - 10, 10, 10, C_FG);
  flush();
}

// ------------------------------------------------------------------ power / sleep
static void wake() {
  s_lastInputMs = millis();
  if (s_state != DS_SLEEP) return;
  cmd(CMD_SLPOUT); delay(120);
  s_state = DS_RUN;
  s_forceFull = true;
  drawStatus();
  backlight(true);
}
static void sleepNow() {
  if (s_state != DS_RUN) return;
  backlight(false);
  cmd(CMD_SLPIN);
  s_state = DS_SLEEP;
}
static void showPage(int p) {
  s_page = (uint8_t)(p % (cfg.display.pageCount ? cfg.display.pageCount : 1));
  s_lastPageMs = millis();
  s_testUntilMs = 0;
  drawStatus();
  s_lastDrawMs = millis();
}

// ------------------------------------------------------------------ public
void displayBegin() {
  const DisplayCfg &d = cfg.display;
  if (!d.enabled) return;
  String err;
  if (!displayValidate(cfg, err)) { s_state = DS_FAILED; s_err = "invalid settings"; logf("display: not started: %s", err.c_str()); return; }
  size_t fbBytes = (size_t)W * H * 2;
  s_fb = (uint16_t *)heap_caps_malloc(fbBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_shown = (uint16_t *)heap_caps_malloc(fbBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_nodeNames = (char (*)[24])heap_caps_calloc(16, 24, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_fb || !s_shown) { s_state = DS_FAILED; s_err = "no PSRAM for the framebuffer"; logf("display: not started: no PSRAM"); return; }
  if (d.pinEn >= 0) { pinMode(d.pinEn, OUTPUT); digitalWrite(d.pinEn, LOW); }   // panel power on (active low)
  if (d.pinBl >= 0) { pinMode(d.pinBl, OUTPUT); digitalWrite(d.pinBl, LOW); }   // dark until the first frame
  pinMode(d.pinCs, OUTPUT); csHigh();
  pinMode(d.pinDc, OUTPUT); digitalWrite(d.pinDc, HIGH);
  delay(20);
  s_hz = (uint32_t)d.spiMhz * 1000000u;
  s_spi = &netEthSpi();   // SPI3: free, since Ethernet and LoRa are off while the display is on
  s_spi->begin(d.pinSck, -1, d.pinMosi, -1);
  panelInit();
  s_forceFull = true;
  fill(0, 0, W, H, C_BG);
  text(10, 40, "HaLowRouter", C_ACC, C_BG, 2);
  text(10, 64, "v" FW_VERSION, C_FG);
  text(10, 76, cfg.sys.hostname, C_DIM);
  text(10, 96, "status in a minute...", C_DIM);
  flush();
  backlight(true);
  pinMode(0, INPUT_PULLUP);   // BOOT button: next page / wake
  s_state = DS_RUN;
  s_lastDrawMs = s_lastPageMs = s_lastInputMs = millis();
  logf("display: T108 started (NV3001B 220x128, SPI %u MHz, pins SCK %d MOSI %d CS %d DC %d RST %d EN %d BL %d, %u pages)", d.spiMhz,
       d.pinSck, d.pinMosi, d.pinCs, d.pinDc, d.pinRst, d.pinEn, d.pinBl, d.pageCount);
}

void displayLoop() {
  if (s_state != DS_RUN && s_state != DS_SLEEP) return;
  const DisplayCfg &d = cfg.display;
  uint32_t now = millis();
  // BOOT button (active low, debounced): a press wakes the screen, or turns to the next page
  bool down = digitalRead(0) == LOW;
  if (down != s_btnDown && now - s_btnChangeMs > 30) {
    s_btnDown = down;
    s_btnChangeMs = now;
    if (down) {
      if (s_state == DS_SLEEP) wake();
      else { s_lastInputMs = now; showPage(s_page + 1); }
    }
  }
  if (s_state != DS_RUN) return;
  if (s_testUntilMs) {
    if ((int32_t)(now - s_testUntilMs) < 0) return;
    s_testUntilMs = 0;
    s_forceFull = true;
  }
  if (d.sleepS && now - s_lastInputMs > d.sleepS * 1000UL) { sleepNow(); return; }
  if (d.pageS && d.pageCount > 1 && now - s_lastPageMs > d.pageS * 1000UL) { showPage(s_page + 1); return; }
  if (now - s_lastDrawMs >= (d.refreshS < 2 ? 2 : d.refreshS) * 1000UL) {
    s_lastDrawMs = now;
    drawStatus();
  }
}

void displayStatusJson(void *parent) {
  cJSON *o = cJSON_AddObjectToObject((cJSON *)parent, "display");
  cJSON_AddBoolToObject(o, "enabled", cfg.display.enabled);
  cJSON_AddStringToObject(o, "state", kStateName[s_state]);
  if (s_state == DS_FAILED) cJSON_AddStringToObject(o, "error", s_err);
  if (s_state == DS_RUN || s_state == DS_SLEEP) {
    cJSON_AddNumberToObject(o, "page", s_page + 1);
    cJSON_AddNumberToObject(o, "pages", cfg.display.pageCount);
    const DisplayPage &pg = cfg.display.pages[s_page < cfg.display.pageCount ? s_page : 0];
    cJSON_AddStringToObject(o, "page_title", pg.title);
    cJSON_AddNumberToObject(o, "frames", s_frames);
    cJSON_AddNumberToObject(o, "skipped_low_ram", s_skipped);
    cJSON_AddBoolToObject(o, "paused_low_ram", s_paused);
    cJSON_AddNumberToObject(o, "last_flush_ms", s_lastFlushUs / 1000.0);
  }
}

String displayCommand(const String &argsIn) {
  String a = argsIn;
  a.trim();
  bool on = s_state == DS_RUN || s_state == DS_SLEEP;
  if (a.length() && !on) return "ERR the display is not running (display.enabled)";
  if (a == "next") { wake(); showPage(s_page + 1); return String("OK page ") + (s_page + 1); }
  if (a.startsWith("page ")) {
    int n = a.substring(5).toInt();
    if (n < 1 || n > cfg.display.pageCount) return "ERR page 1-" + String(cfg.display.pageCount);
    wake();
    showPage(n - 1);
    return String("OK page ") + n;
  }
  if (a == "test") { wake(); drawTest(); s_testUntilMs = millis() + 10000; return "OK colour bars for 10 s: red, green, blue, white, yellow, cyan, magenta, black from the left; a white square at the bottom right"; }
  if (a == "wake") { wake(); return "OK"; }
  if (a == "sleep") { sleepNow(); return "OK"; }
  if (!a.isEmpty()) return "ERR usage: display [next|page <n>|test|wake|sleep]";
  cJSON *o = cJSON_CreateObject();
  displayStatusJson(o);
  char *s = cJSON_PrintUnformatted(cJSON_GetObjectItem(o, "display"));
  String r = s ? s : "{}";
  free(s);
  cJSON_Delete(o);
  return r;
}
String displayConsole(const String &args) { return displayCommand(args); }
