// A scripted client for tests/host: bytes arrive at fake times (the clock of Arduino.h), the peer can
// close at a time; reads follow Stream's timed semantics against that clock.
#pragma once
#include <deque>
#include <utility>
#include "Arduino.h"

class NetworkClient {
 public:
  std::deque<std::pair<uint32_t, std::string>> script;   // (time, bytes)
  std::string rx, tx;
  uint32_t closeAt = 0xFFFFFFFFu;
  uint32_t timeout = 1000;

  void at(uint32_t t, const std::string &b) { script.push_back({t, b}); }
  void pump() {
    while (!script.empty() && script.front().first <= g_now) {
      rx += script.front().second;
      script.pop_front();
    }
  }
  int available() { pump(); return (int)rx.size(); }
  int read() {
    pump();
    if (rx.empty()) return -1;
    int c = (uint8_t)rx[0];
    rx.erase(0, 1);
    return c;
  }
  uint8_t connected() { pump(); return g_now < closeAt || !rx.empty(); }
  int timedRead() {
    uint32_t t0 = g_now;
    for (;;) {
      int c = read();
      if (c >= 0) return c;
      if (g_now - t0 >= timeout) return -1;
      delay(1);
    }
  }
  String readStringUntil(char t) {
    std::string r;
    int c;
    while ((c = timedRead()) >= 0 && c != t) r += (char)c;
    return String(r);
  }
  size_t readBytes(char *b, size_t n) {
    size_t k = 0;
    int c;
    while (k < n && (c = timedRead()) >= 0) b[k++] = (char)c;
    return k;
  }
  size_t readBytes(uint8_t *b, size_t n) { return readBytes((char *)b, n); }
  void setTimeout(uint32_t ms) { timeout = ms; }
  uint32_t getTimeout() const { return timeout; }
  void clear() { rx.clear(); }
  size_t write(const char *b, size_t l) { tx.append(b, l); return l; }
  size_t write_P(const char *b, size_t l) { return write(b, l); }
  template <typename T> size_t write(T &) { return 0; }
  bool isSSE() const { return false; }
  void stop() { closeAt = g_now; }
  operator bool() const { return true; }
};
