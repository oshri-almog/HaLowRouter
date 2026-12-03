#include "logbuf.h"
#include "usbnet.h"
#include <stdarg.h>
#include <time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const size_t LOG_SIZE = 8192;
static char *s_buf = nullptr;   // ring buffer
static size_t s_head = 0;       // next write position
static bool s_wrapped = false;
static SemaphoreHandle_t s_mtx = nullptr;

void logInit() {
  if (s_buf) return;
  s_buf = (char *)(psramFound() ? ps_malloc(LOG_SIZE) : malloc(LOG_SIZE));
  s_mtx = xSemaphoreCreateMutex();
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
