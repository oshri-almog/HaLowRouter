// Host test of the web server's request parser (libraries/HLR_WebServer/src/Parsing.cpp) with a scripted client
// and a fake clock (shim/). Build and run: python tests/host/run_host_tests.py
// The same cases against the core's original Parsing.cpp show the bug the vendored copy fixes (a request that
// stops after its first boundary keeps the parser forever; a failed form's fields reach the next request).
#include <cstdio>
#include <memory>
#include <string>
#include "HlrWebServer.h"

uint32_t g_now = 0;
uint32_t g_hangAt = 0xFFFFFFFFu;

// ---- the few WebServer members Parsing.cpp uses that live in WebServer.cpp (copied from it) ----
WebServer::WebServer(int port)
  : _corsEnabled(false), _server(port), _currentMethod(HTTP_ANY), _currentVersion(0), _currentStatus(HC_NONE), _statusChange(0), _nullDelay(true),
    _currentHandler(nullptr), _firstHandler(nullptr), _lastHandler(nullptr), _currentArgCount(0), _currentArgs(nullptr), _postArgsLen(0), _postArgs(nullptr),
    _headerKeysCount(0), _currentHeaders(nullptr), _contentLength(0), _clientContentLength(0), _chunked(false) {}
WebServer::~WebServer() {}
void WebServer::begin() {}
void WebServer::begin(uint16_t) {}
void WebServer::handleClient() {}
void WebServer::close() {}
String WebServer::arg(const String &name) const {
  for (int j = 0; j < _postArgsLen; ++j)
    if (_postArgs[j].key == name) return _postArgs[j].value;
  for (int i = 0; i < _currentArgCount; ++i)
    if (_currentArgs[i].key == name) return _currentArgs[i].value;
  return "";
}
bool WebServer::hasArg(const String &name) const {
  for (int j = 0; j < _postArgsLen; ++j)
    if (_postArgs[j].key == name) return true;
  for (int i = 0; i < _currentArgCount; ++i)
    if (_currentArgs[i].key == name) return true;
  return false;
}
int WebServer::args() const { return _currentArgCount; }

// ---- an upload handler for /api/ota and a plain one for /api/config ----
struct Recorder : RequestHandler {
  String path;
  bool uploads;
  std::string events;
  size_t bytes = 0;
  Recorder(const char *p, bool u) : path(p), uploads(u) {}
  bool canHandle(WebServer &, HTTPMethod, const String &uri) override { return uri == path; }
  bool canUpload(WebServer &, const String &uri) override { return uploads && uri == path; }
  void upload(WebServer &, const String &, HTTPUpload &u) override {
    static const char k[] = {'S', 'W', 'E', 'A'};
    events += k[u.status];
    if (u.status == UPLOAD_FILE_WRITE) bytes += u.currentSize;
  }
};

struct T : WebServer {
  Recorder *ota = new Recorder("/api/ota", true), *config = new Recorder("/api/config", false);
  T() : WebServer(80) {
    ota->next(config);
    _firstHandler = ota;
    _lastHandler = config;
  }
  bool parse(NetworkClient &c) {
    c.setTimeout(HTTP_MAX_SEND_WAIT);   // as handleClient() does
    return _parseRequest(c);
  }
  bool failed() const {
#ifdef HLR_ORIGINAL
    return false;
#else
    return _formFailed;
#endif
  }
  bool stale() const { return _postArgsLen > 0; }
  std::string argOf(const char *n) { return arg(n).c_str(); }
};

static int s_pass = 0, s_fail = 0;
static void check(const char *name, bool ok, const std::string &detail = "") {
  printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", name, detail.empty() ? "" : "  -- ", detail.c_str());
  (ok ? s_pass : s_fail)++;
}

static std::string head(const char *path, size_t len, const char *ctype = "multipart/form-data; boundary=XyZ") {
  char b[512];
  snprintf(b, sizeof(b), "POST %s HTTP/1.1\r\nHost: unit\r\nContent-Type: %s\r\nContent-Length: %u\r\n\r\n", path, ctype, (unsigned)len);
  return b;
}

// Run one request; returns true if the parser returned (not hung) within an hour of fake time
static bool run(T &w, NetworkClient &c, bool &result, uint32_t &took) {
  uint32_t t0 = g_now;
  g_hangAt = t0 + 3600 * 1000;
  try {
    result = w.parse(c);
  } catch (Hung &) {
    g_hangAt = 0xFFFFFFFFu;
    took = g_now - t0;
    return false;
  }
  g_hangAt = 0xFFFFFFFFu;
  took = g_now - t0;
  return true;
}

int main() {
  std::string file(5000, 'x');
  for (size_t i = 0; i < file.size(); i++) file[i] = (char)(i * 7);
  const std::string good = "--XyZ\r\nContent-Disposition: form-data; name=\"note\"\r\n\r\nhello\r\n"
                           "--XyZ\r\nContent-Disposition: form-data; name=\"firmware\"; filename=\"fw.bin\"\r\n"
                           "Content-Type: application/octet-stream\r\n\r\n" + file + "\r\n--XyZ--\r\n";
  bool r;
  uint32_t ms;
  {   // a well-formed form: parsed as before
    T w; NetworkClient c;
    c.at(0, head("/api/ota", good.size()) + good);
    bool ret = run(w, c, r, ms);
    check("a complete form parses: fields, file part START/WRITE/END with every byte", ret && r && w.argOf("note") == "hello" &&
          w.ota->events.front() == 'S' && w.ota->events.back() == 'E' && w.ota->bytes == file.size() && !w.stale(),
          w.ota->events.substr(0, 4) + " " + std::to_string(w.ota->bytes));
  }
  {   // headers + the first boundary, then the client closes
    T w; NetworkClient c;
    c.at(0, head("/api/ota", 100000) + "--XyZ\r\n");
    c.closeAt = 10;
    bool ret = run(w, c, r, ms);
    check("first boundary, then closed: the parser gives up at once", ret && !r && ms < 1000 && w.failed() && !w.stale(),
          ret ? std::to_string(ms) + " ms" : "still in the parser after 1 h");
  }
  {   // ... then silent (connected)
    T w; NetworkClient c;
    c.at(0, head("/api/ota", 100000) + "--XyZ\r\n");
    bool ret = run(w, c, r, ms);
    check("first boundary, then silent: the parser gives up after the 20 s stall limit", ret && !r && ms >= HLR_FORM_STALL_MS &&
          ms < HLR_FORM_STALL_MS + 6000 && w.failed(), ret ? std::to_string(ms) + " ms" : "still in the parser after 1 h");
  }
  {   // silent inside a part header
    T w; NetworkClient c;
    c.at(0, head("/api/config", 100000) + "--XyZ\r\nContent-Disposition: form-data; name=\"a\"\r\n");
    bool ret = run(w, c, r, ms);
    check("silent in a part header: gives up after the stall limit", ret && !r && ms < HLR_FORM_STALL_MS + 6000 && w.failed(),
          ret ? std::to_string(ms) + " ms" : "still in the parser after 1 h");
  }
  {   // closed inside a text field
    T w; NetworkClient c;
    c.at(0, head("/api/config", 100000) + "--XyZ\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nvalue\r\nmore");
    c.closeAt = 5;
    bool ret = run(w, c, r, ms);
    check("closed in a text field: gives up at once, keeps no field", ret && !r && ms < 1000 && !w.stale(),
          ret ? std::to_string(ms) + " ms" : "still in the parser after 1 h");
  }
  {   // stray lines instead of a part
    T w; NetworkClient c;
    std::string junk;
    for (int i = 0; i < 40; i++) junk += "junk\r\n";
    c.at(0, head("/api/config", 100000) + "--XyZ\r\n" + junk);
    bool ret = run(w, c, r, ms);
    check("lines that never start a part: refused", ret && !r && w.failed(), ret ? std::to_string(ms) + " ms" : "still in the parser after 1 h");
  }
  {   // a trickle: a line every 15 s (under the stall limit) never ends before the form's deadline
    T w; NetworkClient c;
    c.at(0, head("/api/config", 100000) + "--XyZ\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n");
    for (uint32_t t = 15000; t < 3 * 3600 * 1000u; t += 15000) c.at(t, "x\r\n");
    bool ret = run(w, c, r, ms);
    check("a trickle of lines ends at the form's 15 min deadline", ret && !r && ms >= HLR_FORM_DEADLINE_MS && ms < HLR_FORM_DEADLINE_MS + 30000,
          ret ? std::to_string(ms / 1000) + " s" : "still in the parser after 1 h");
  }
  {   // a file part whose client stalls: aborted with the client's read timeout, the form's fields dropped
    T w; NetworkClient c;
    c.at(0, head("/api/ota", 100000) + "--XyZ\r\nContent-Disposition: form-data; name=\"plain\"\r\n\r\n{\"stale\":1}\r\n"
             "--XyZ\r\nContent-Disposition: form-data; name=\"firmware\"; filename=\"fw.bin\"\r\n\r\n" + std::string(3000, 'y'));
    c.closeAt = 100;
    bool ret = run(w, c, r, ms);
    check("a file part that stops: START, WRITE, ABORTED; the form's fields dropped", ret && !r && w.ota->events.front() == 'S' &&
          w.ota->events.back() == 'A' && !w.stale(), w.ota->events);
    // the next request on the same server: a JSON body, its own "plain"
    NetworkClient c2;
    std::string body = "{\"real\":true}";
    c2.at(g_now, head("/api/config", body.size(), "application/json") + body);
    bool ret2 = run(w, c2, r, ms);
    check("the next request reads its own body, not the aborted form's field", ret2 && r && w.argOf("plain") == body, w.argOf("plain"));
  }
  {   // a JSON body over the limit
    T w; NetworkClient c;
    c.at(0, head("/api/config", 300 * 1024, "application/json") + "{");
    bool ret = run(w, c, r, ms);
    check("a JSON body over 256 KB is refused before it is read", ret && !r && w.failed() && ms < 1000, ret ? std::to_string(ms) + " ms" : "hung");
  }
  {   // a JSON body cut short
    T w; NetworkClient c;
    c.at(0, head("/api/config", 100, "application/json") + "{\"a\":");
    c.closeAt = 5;
    bool ret = run(w, c, r, ms);
    check("a JSON body cut short: refused when the client goes", ret && !r && ms < 6000, ret ? std::to_string(ms) + " ms" : "hung");
  }
  printf("%d passed, %d failed\n", s_pass, s_fail);
  return s_fail ? 1 : 0;
}
