#include "logbuf.h"
#include "usbnet.h"
#include <stdarg.h>
#include <time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_attr.h>
#include <esp_system.h>

static const size_t LOG_SIZE = 8192;
static char *s_buf = nullptr;   // ring buffer
static size_t s_head = 0;       // next write position
static bool s_wrapped = false;
static SemaphoreHandle_t s_mtx = nullptr;

// The last lines of the log, also in RTC memory, which a software restart, a panic or a watchdog reset
// keep (power-on does not): the next boot prints them first, so the end of a boot that restarted on its
// own is not lost with the RAM log (1.10.1).
static const uint32_t LW_MAGIC = 0x4C535457u;   // "LSTW"
static const size_t LW_SIZE = 1536;
struct LastWords {
  uint32_t magic, head, wrapped;
  char buf[LW_SIZE];
};
RTC_NOINIT_ATTR static LastWords s_lw;

static void lwWrite(const char *s, size_t n) {
  if (s_lw.magic != LW_MAGIC || s_lw.head >= LW_SIZE) return;
  for (size_t i = 0; i < n; i++) {
    s_lw.buf[s_lw.head++] = s[i];
    if (s_lw.head >= LW_SIZE) { s_lw.head = 0; s_lw.wrapped = 1; }
  }
}

void logLastWords(const char *text) {   // no lock, no console: an assert or a restart path
  char line[160];
  int n = snprintf(line, sizeof(line), "[%7lu] %s\n", (unsigned long)(millis() / 1000), text);
  if (n > 0) lwWrite(line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
}

void logInit() {
  if (s_buf) return;
  s_buf = (char *)(psramFound() ? ps_malloc(LOG_SIZE) : malloc(LOG_SIZE));
  s_mtx = xSemaphoreCreateMutex();
  // what the previous boot logged last, unless this is a power-on (RTC memory is random then)
  esp_reset_reason_t r = esp_reset_reason();
  String prev;
  if (s_lw.magic == LW_MAGIC && s_lw.head < LW_SIZE && r != ESP_RST_POWERON && r != ESP_RST_BROWNOUT) {
    if (s_lw.wrapped) {
      size_t i = s_lw.head;
      while (i < LW_SIZE && s_lw.buf[i] != '\n') i++;   // the first, partial line
      for (i = i + 1; i < LW_SIZE; i++) prev += s_lw.buf[i];
    }
    for (size_t i = 0; i < s_lw.head; i++) prev += s_lw.buf[i];
  }
  s_lw.magic = LW_MAGIC;
  s_lw.head = 0;
  s_lw.wrapped = 0;
  if (!prev.length()) return;
  logf("log: the last lines before this restart (reset reason %d):", (int)r);
  int from = 0;
  while (from < (int)prev.length()) {
    int nl = prev.indexOf('\n', from);
    if (nl < 0) nl = prev.length();
    String ln = prev.substring(from, nl);
    for (size_t i = 0; i < ln.length(); i++) if ((uint8_t)ln[i] < 0x20 || (uint8_t)ln[i] > 0x7e) ln.setCharAt(i, '?');
    if (ln.length()) logf("| %s", ln.c_str());
    from = nl + 1;
  }
}

static void ringWrite(const char *s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    s_buf[s_head++] = s[i];
    if (s_head >= LOG_SIZE) { s_head = 0; s_wrapped = true; }
  }
}

void logf(const char *fmt, ...) {
  char line[256];
  int off;
  time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm tmv;
    localtime_r(&now, &tmv);
    off = strftime(line, sizeof(line), "%m-%d %H:%M:%S ", &tmv);
  } else {
    off = snprintf(line, sizeof(line), "[%7lu] ", (unsigned long)(millis() / 1000));
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line + off, sizeof(line) - off - 2, fmt, ap);
  va_end(ap);
  strcat(line, "\n");
  consoleWrite(line, strlen(line));   // USB-Serial/JTAG, or the USB CDC console while USB networking is on
  if (!s_buf) return;
  xSemaphoreTake(s_mtx, portMAX_DELAY);
  ringWrite(line, strlen(line));
  lwWrite(line, strlen(line));
  xSemaphoreGive(s_mtx);
}

String logDump() {
  String out;
  if (!s_buf) return out;
  xSemaphoreTake(s_mtx, portMAX_DELAY);
  out.reserve(LOG_SIZE + 1);
  if (s_wrapped) {
    // skip the partial first line
    size_t i = s_head;
    while (i < LOG_SIZE && s_buf[i] != '\n') i++;
    for (i = i + 1; i < LOG_SIZE; i++) out += s_buf[i];
  }
  for (size_t i = 0; i < s_head; i++) out += s_buf[i];
  xSemaphoreGive(s_mtx);
  return out;
}

void logClear() {
  if (!s_buf) return;
  xSemaphoreTake(s_mtx, portMAX_DELAY);
  s_head = 0;
  s_wrapped = false;
  xSemaphoreGive(s_mtx);
}

#ifdef HLR_HEAPWATCH
#include <esp_heap_caps.h>
void heapWatch(const char *where) {
  static uint32_t lastMin = UINT32_MAX;
  uint32_t mn = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
  bool loop = !strcmp(where, "loop");
  if (loop && mn + 512 > lastMin) return;
  lastMin = mn;
  logf("heap: %s: min %u free %u largest %u (up %lu ms)", where, (unsigned)mn,
       (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
       (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned long)millis());
}
#endif
