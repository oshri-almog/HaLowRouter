// The HaLow driver's messages in the log. See halow_log.h.
#include "halow_log.h"
#include <Arduino.h>
#include <stdarg.h>
#include "logbuf.h"

static const int LINES = 12;
static char s_line[LINES][112];
static uint8_t s_head = 0, s_count = 0;
static uint32_t s_lost = 0;
static char s_prev[2][64];     // the last two messages without level and time: a dead chip repeats a pair of them
static uint8_t s_prevAt = 0;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

// Any task of the driver, task context only (the original is vprintf). Format of its lines:
// "<level> <ms> <task> <function>[<line>] <text>"; anything else (a backtrace) is left to stdout.
extern "C" int __wrap_mmosal_printf(const char *fmt, ...) {
  char b[112];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  if ((b[0] != 'E' && b[0] != 'W') || b[1] != ' ') {
    va_start(ap, fmt);
    n = vprintf(fmt, ap);
    va_end(ap);
    return n;
  }
  for (char *p = b; *p; p++) if (*p < ' ' || *p > '~') *p = ' ';
  size_t l = strlen(b);
  while (l && b[l - 1] == ' ') b[--l] = 0;
  const char *text = b + 1;
  while (*text == ' ' || (*text >= '0' && *text <= '9')) text++;
  portENTER_CRITICAL(&s_mux);
  if (!strncmp(text, s_prev[0], sizeof(s_prev[0]) - 1) || !strncmp(text, s_prev[1], sizeof(s_prev[0]) - 1)) s_lost++;
  else if (s_count < LINES) {
    strncpy(s_prev[s_prevAt], text, sizeof(s_prev[0]) - 1);
    s_prevAt ^= 1;
    memcpy(s_line[(s_head + s_count++) % LINES], b, l + 1);
  }
  else s_lost++;   // the first ones tell the cause
  portEXIT_CRITICAL(&s_mux);
  return n;
}

static bool take(char out[112]) {
  portENTER_CRITICAL(&s_mux);
  bool any = s_count > 0;
  if (any) {
    memcpy(out, s_line[s_head], sizeof(s_line[0]));
    s_head = (s_head + 1) % LINES;
    s_count--;
  }
  portEXIT_CRITICAL(&s_mux);
  return any;
}

// At most 30 lines a minute: a dying link repeats itself, and the log is 8 KB
void halowLogLoop() {
  static uint32_t since = 0, lines = 0, skipped = 0;
  uint32_t now = millis();
  if (now - since >= 60000) {
    if (skipped) logf("halow driver: %u more message(s)", (unsigned)skipped);
    since = now;
    lines = skipped = 0;
    portENTER_CRITICAL(&s_mux);
    memset(s_prev, 0, sizeof(s_prev));   // the same trouble a minute later is worth a line again
    portEXIT_CRITICAL(&s_mux);
  }
  char b[112];
  while (take(b)) {
    if (lines++ < 30) logf("halow driver: %s", b);
    else skipped++;
  }
  portENTER_CRITICAL(&s_mux);
  uint32_t lost = s_lost;
  s_lost = 0;
  portEXIT_CRITICAL(&s_mux);
  skipped += lost;
}

void halowLogLastWords() {
  char b[112];
  while (take(b)) logLastWords(b);
}
