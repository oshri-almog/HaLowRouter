// Host shim of the Arduino core for tests/host (only what the web server's parser needs). A fake clock:
// millis() is g_now, delay() advances it, so timeouts run instantly and deterministically.
#pragma once
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

typedef bool boolean;
extern uint32_t g_now;
extern uint32_t g_hangAt;   // fake time at which a test counts the code under test as hung
struct Hung {};
inline uint32_t millis() { return g_now; }
inline void delay(uint32_t ms) {
  g_now += ms;
  if (g_now >= g_hangAt) throw Hung();
}
inline void yield() {}

class __FlashStringHelper;
#define F(s) ((const __FlashStringHelper *)(s))
#define FPSTR(p) ((const __FlashStringHelper *)(p))
#define PROGMEM
#define PGM_P const char *

class String {
  std::string s;

 public:
  String() {}
  String(const char *c) : s(c ? c : "") {}
  String(const std::string &c) : s(c) {}
  String(const __FlashStringHelper *f) : s((const char *)f) {}
  explicit String(char c) : s(1, c) {}
  explicit String(int n) : s(std::to_string(n)) {}
  explicit String(unsigned n) : s(std::to_string(n)) {}
  const char *c_str() const { return s.c_str(); }
  unsigned length() const { return (unsigned)s.size(); }
  bool isEmpty() const { return s.empty(); }
  char charAt(unsigned i) const { return i < s.size() ? s[i] : 0; }
  char operator[](unsigned i) const { return charAt(i); }
  int indexOf(char c, unsigned from = 0) const { size_t p = s.find(c, from); return p == std::string::npos ? -1 : (int)p; }
  int indexOf(const String &t, unsigned from = 0) const { size_t p = s.find(t.s, from); return p == std::string::npos ? -1 : (int)p; }
  int lastIndexOf(char c) const { size_t p = s.rfind(c); return p == std::string::npos ? -1 : (int)p; }
  String substring(unsigned from) const { return from >= s.size() ? String() : String(s.substr(from)); }
  String substring(unsigned from, int to) const {
    if (to < 0) return substring(from);   // Arduino: (from, -1) is how the parser passes "no end" (an int)
    unsigned t = (unsigned)to;
    if (from > t) std::swap(from, t);
    if (from >= s.size()) return String();
    return String(s.substr(from, (t > s.size() ? s.size() : t) - from));
  }
  bool startsWith(const String &p) const { return s.compare(0, p.s.size(), p.s) == 0 && s.size() >= p.s.size(); }
  bool endsWith(const String &p) const { return s.size() >= p.s.size() && s.compare(s.size() - p.s.size(), p.s.size(), p.s) == 0; }
  bool equalsIgnoreCase(const String &o) const {
    if (o.s.size() != s.size()) return false;
    for (size_t i = 0; i < s.size(); i++)
      if (tolower((unsigned char)s[i]) != tolower((unsigned char)o.s[i])) return false;
    return true;
  }
  long toInt() const { return atol(s.c_str()); }
  void trim() {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) a++;
    while (b > a && isspace((unsigned char)s[b - 1])) b--;
    s = s.substr(a, b - a);
  }
  void replace(const String &f, const String &t) {
    if (f.s.empty()) return;
    size_t p = 0;
    while ((p = s.find(f.s, p)) != std::string::npos) { s.replace(p, f.s.size(), t.s); p += t.s.size(); }
  }
  void toLowerCase() { for (char &c : s) c = (char)tolower((unsigned char)c); }
  void reserve(unsigned n) { s.reserve(n); }
  String &operator+=(const String &o) { s += o.s; return *this; }
  String &operator+=(const char *o) { s += o; return *this; }
  String &operator+=(char c) { s += c; return *this; }
  bool operator==(const String &o) const { return s == o.s; }
  bool operator==(const char *o) const { return s == (o ? o : ""); }
  bool operator!=(const String &o) const { return s != o.s; }
  bool operator!=(const char *o) const { return !(*this == o); }
  friend String operator+(const String &a, const String &b) { return String(a.s + b.s); }
  friend String operator+(const char *a, const String &b) { return String(std::string(a) + b.s); }
  friend String operator+(const String &a, const char *b) { return String(a.s + b); }
  friend String operator+(const String &a, char b) { return String(a.s + b); }
};

class IPAddress {
 public:
  IPAddress() {}
  IPAddress(uint8_t, uint8_t, uint8_t, uint8_t) {}
  String toString() const { return "0.0.0.0"; }
};
