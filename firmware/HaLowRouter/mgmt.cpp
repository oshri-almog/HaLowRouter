// Signed management, see mgmt.h and docs/MGMT.md.
#include "mgmt.h"
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <bootloader_random.h>
#include <freertos/FreeRTOS.h>
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ecp.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/gcm.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "board.h"
#include "config.h"
#include "logbuf.h"
#include "mgmtstore.h"
#include "tunnel.h"

static uint8_t s_key[32];
static bool s_paired = false;
static char s_kid[17] = "";
static char s_fm[13] = "";
static char s_boot[9] = "";
static uint32_t s_authFail = 0;
static int64_t s_lastOkUs = -1;          // esp_timer time of the last valid signature (-1 = none)
static int64_t s_windowEndUs = (int64_t)MGMT_PARENT_WINDOW_S * 1000000;   // parent pairing: 30 min after boot
static uint32_t s_failLogMs = 0, s_failUnlogged = 0;

// the current signed request (mgmtVerify .. mgmtRequestEnd)
static bool s_reqSigned = false;
static uint8_t s_reqKey[32];
static char s_reqNonce[25];
static uint32_t s_reqPeer = 0;

struct Nonce { uint8_t v[12]; int64_t t; uint32_t peer; bool used; };
static Nonce s_nonce[MGMT_NONCES];

// ---- small helpers ---------------------------------------------------------------------------

static void hexOf(const uint8_t *b, size_t n, char *out) {
  static const char *const H = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) { out[2 * i] = H[b[i] >> 4]; out[2 * i + 1] = H[b[i] & 15]; }
  out[2 * n] = 0;
}

static int hexVal(char c) {   // lower-case only (the wire format is lower-case hex)
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

static bool unhex(const char *s, size_t n, uint8_t *out) {   // exactly 2n lower-case hex digits
  for (size_t i = 0; i < n; i++) {
    int a = hexVal(s[2 * i]), b = a < 0 ? -1 : hexVal(s[2 * i + 1]);
    if (b < 0) return false;
    out[i] = (uint8_t)(a << 4 | b);
  }
  return s[2 * n] == 0;
}

static bool isLowerHex(const char *s, size_t n) {
  for (size_t i = 0; i < n; i++) if (hexVal(s[i]) < 0) return false;
  return true;
}

bool mgmtCtEq(const void *a, const void *b, size_t n) {
  const volatile uint8_t *x = (const volatile uint8_t *)a, *y = (const volatile uint8_t *)b;
  uint8_t d = 0;
  for (size_t i = 0; i < n; i++) d |= x[i] ^ y[i];
  return d == 0;
}

static void wipe(void *p, size_t n) {
  volatile uint8_t *v = (volatile uint8_t *)p;
  while (n--) *v++ = 0;
}

void mgmtSha256Hex(const void *data, size_t n, char out[65]) {
  uint8_t h[32];
  mbedtls_sha256((const unsigned char *)data, n, h, 0);
  hexOf(h, 32, out);
}

void mgmtHmac(const uint8_t *key, size_t klen, const void *msg, size_t n, uint8_t out[32]) {
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, klen, (const unsigned char *)msg, n, out);
}

static void hmacHex(const uint8_t *key, const String &msg, char out[65]) {
  uint8_t m[32];
  mgmtHmac(key, 32, msg.c_str(), msg.length(), m);
  hexOf(m, 32, out);
}

static void kidOf(const uint8_t key[32], char out[17]) {
  uint8_t buf[8 + 32], h[32];
  memcpy(buf, "HLR1 kid", 8);
  memcpy(buf + 8, key, 32);
  mbedtls_sha256(buf, sizeof(buf), h, 0);
  wipe(buf, sizeof(buf));
  hexOf(h, 8, out);
}

// ---- random ----------------------------------------------------------------------------------
// A pool seeded at boot from the hardware RNG with its entropy source switched on (the SAR ADC:
// the XIAO keeps the 2.4 GHz radio off, and without Wi-Fi or the ADC source the RNG is only
// pseudo-random). Each draw is HMAC(pool, counter, fresh RNG words, time) and the pool moves on,
// so earlier outputs cannot be recomputed from a later pool.
static uint8_t s_pool[32];
static uint32_t s_rngCtr = 0;
static portMUX_TYPE s_rngMux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_rngLock = nullptr;

static void seedPool() {
  uint8_t seed[64 + 8 + 6];
  bootloader_random_enable();
  esp_fill_random(seed, 64);
  bootloader_random_disable();
  int64_t t = esp_timer_get_time();
  memcpy(seed + 64, &t, 8);
  esp_read_mac(seed + 72, ESP_MAC_WIFI_STA);
  mgmtHmac((const uint8_t *)"HLR1 rng seed", 13, seed, sizeof(seed), s_pool);
  wipe(seed, sizeof(seed));
}

void mgmtRandom(void *out, size_t n) {
  if (!s_rngLock) {
    portENTER_CRITICAL(&s_rngMux);
    if (!s_rngLock) s_rngLock = xSemaphoreCreateMutex();
    portEXIT_CRITICAL(&s_rngMux);
  }
  xSemaphoreTake(s_rngLock, portMAX_DELAY);
  uint8_t *o = (uint8_t *)out;
  while (n) {
    struct { char tag[4]; uint32_t ctr; uint32_t r[4]; int64_t t; } in;
    memcpy(in.tag, "out", 4);
    in.ctr = ++s_rngCtr;
    for (int i = 0; i < 4; i++) in.r[i] = esp_random();
    in.t = esp_timer_get_time();
    uint8_t blk[32];
    mgmtHmac(s_pool, 32, &in, sizeof(in), blk);
    size_t k = n < 32 ? n : 32;
    memcpy(o, blk, k);
    o += k;
    n -= k;
    memcpy(in.tag, "nxt", 4);
    mgmtHmac(s_pool, 32, &in, sizeof(in), s_pool);
    wipe(blk, sizeof(blk));
  }
  xSemaphoreGive(s_rngLock);
}

static int rngCb(void *, unsigned char *out, size_t n) {
  mgmtRandom(out, n);
  return 0;
}

// ---- state -------------------------------------------------------------------------------------

static void keySet(const uint8_t *key) {
  if (key) {
    memcpy(s_key, key, 32);
    kidOf(s_key, s_kid);
    s_paired = true;
  } else {
    wipe(s_key, 32);
    s_kid[0] = 0;
    s_paired = false;
  }
}

void mgmtEarlyInit() {
  seedPool();
  uint8_t m[6] = {0};
  esp_read_mac(m, ESP_MAC_WIFI_STA);
  snprintf(s_fm, sizeof(s_fm), "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  uint8_t b[4];
  mgmtRandom(b, 4);
  hexOf(b, 4, s_boot);
  if (!mstoreBegin()) return;
  uint8_t k[32];
  size_t len = 0;
  if (mstoreRead(MS_KEY, k, sizeof(k), &len) && len == 32) {
    keySet(k);
    logf("mgmt: paired, key id %s", s_kid);
  } else {
    logf("mgmt: not paired");
  }
  wipe(k, sizeof(k));
}

bool mgmtPaired() { return s_paired; }
const char *mgmtKid() { return s_kid; }
const char *mgmtFm() { return s_fm; }
const char *mgmtBootId() { return s_boot; }

void mgmtFactoryErase() {
  keySet(nullptr);
  mstoreEraseAll();
  for (Nonce &n : s_nonce) n.used = false;
}

// ---- nonces ----------------------------------------------------------------------------------

void mgmtIssueNonce(char out[25], uint32_t peer) {
  int64_t now = esp_timer_get_time();
  int slot = -1, oldest = 0, oldestPeer = -1;
  for (int i = 0; i < MGMT_NONCES; i++) {
    Nonce &n = s_nonce[i];
    if (n.used && now - n.t > (int64_t)MGMT_NONCE_TTL_S * 1000000) n.used = false;   // expired
    if (!n.used) { if (slot < 0) slot = i; continue; }
    if (n.t < s_nonce[oldest].t || !s_nonce[oldest].used) oldest = i;
    if (n.peer == peer && (oldestPeer < 0 || n.t < s_nonce[oldestPeer].t)) oldestPeer = i;
  }
  // all four outstanding: the fifth evicts the oldest, that peer's own first (one busy client on the
  // network cannot void the nonces another one holds)
  if (slot < 0) slot = oldestPeer >= 0 ? oldestPeer : oldest;
  Nonce &n = s_nonce[slot];
  mgmtRandom(n.v, sizeof(n.v));
  n.t = now;
  n.peer = peer;
  n.used = true;
  hexOf(n.v, sizeof(n.v), out);
}

// Consumed whatever the outcome; false when unknown or expired
static bool nonceTake(const char *hex) {
  uint8_t v[12];
  if (!unhex(hex, 12, v)) return false;
  int64_t now = esp_timer_get_time();
  bool ok = false;
  for (Nonce &n : s_nonce) {
    if (!n.used || !mgmtCtEq(n.v, v, 12)) continue;
    ok = now - n.t <= (int64_t)MGMT_NONCE_TTL_S * 1000000;
    n.used = false;
  }
  return ok;
}

// ---- requests --------------------------------------------------------------------------------

const char *mgmtVerdictCode(MgmtVerdict v) {
  static const char *const k[] = {"", "canonical", "unpaired", "kid", "nonce", "signature"};
  return v <= MV_SIGNATURE ? k[v] : "signature";
}

bool mgmtParseAuth(const String &hdr, MgmtAuth &a) {
  // "v1 kid=" 16 " nonce=" 24 " sig=" 64
  const char *s = hdr.c_str();
  if (hdr.length() != 7 + 16 + 7 + 24 + 5 + 64) return false;
  if (strncmp(s, "v1 kid=", 7) || strncmp(s + 23, " nonce=", 7) || strncmp(s + 54, " sig=", 5)) return false;
  if (!isLowerHex(s + 7, 16) || !isLowerHex(s + 30, 24) || !isLowerHex(s + 59, 64)) return false;
  memcpy(a.kid, s + 7, 16);
  a.kid[16] = 0;
  memcpy(a.nonce, s + 30, 24);
  a.nonce[24] = 0;
  memcpy(a.sig, s + 59, 64);
  a.sig[64] = 0;
  return true;
}

String mgmtCanonical(const char *method, const String &path, const String *keys, const String *vals, int nArgs,
                     const String &ctype, const uint8_t *body, size_t blen, const char *nonce, const char *kid) {
  char bh[65];
  mgmtSha256Hex(body ? body : (const uint8_t *)"", blen, bh);
  return mgmtCanonicalH(method, path, keys, vals, nArgs, ctype, blen, bh, nonce, kid);
}

String mgmtCanonicalH(const char *method, const String &path, const String *keys, const String *vals, int nArgs,
                      const String &ctype, size_t blen, const char *bh, const char *nonce, const char *kid) {
  String c;
  c.reserve(160 + path.length() + ctype.length() + nArgs * 24);
  c += "HLR1\n";
  c += method;
  c += '\n';
  c += path;
  c += '\n';
  for (int i = 0; i < nArgs; i++) {
    c += String((unsigned)keys[i].length());
    c += ':';
    c += keys[i];
    c += String((unsigned)vals[i].length());
    c += ':';
    c += vals[i];
  }
  c += '\n';
  c += ctype;
  c += '\n';
  c += String((unsigned)blen);
  c += '\n';
  c += bh;
  c += '\n';
  c += nonce;
  c += '\n';
  c += s_fm;
  c += '\n';
  c += kid;
  return c;
}

MgmtVerdict mgmtVerify(const MgmtAuth &a, const String &canonical, uint32_t peer) {
  if (!s_paired) return MV_UNPAIRED;
  if (!mgmtCtEq(a.kid, s_kid, 16)) return MV_KID;
  if (!nonceTake(a.nonce)) return MV_NONCE;
  uint8_t want[32], got[32];
  mgmtHmac(s_key, 32, canonical.c_str(), canonical.length(), want);
  bool ok = unhex(a.sig, 32, got) && mgmtCtEq(want, got, 32);
  wipe(want, sizeof(want));
  if (!ok) {
    s_authFail++;
    // logged, at most one line per 10 s (the rest are counted in sys.mgmt.auth_fail)
    if (!s_failLogMs || millis() - s_failLogMs > 10000) {
      logf("mgmt: bad request signature (%u failures so far%s)", (unsigned)s_authFail,
           s_failUnlogged ? ", some not logged" : "");
      s_failLogMs = millis() | 1;
      s_failUnlogged = 0;
    } else {
      s_failUnlogged++;
    }
    return MV_SIGNATURE;
  }
  s_reqSigned = true;
  memcpy(s_reqKey, s_key, 32);
  memcpy(s_reqNonce, a.nonce, 25);
  s_reqPeer = peer;
  s_lastOkUs = esp_timer_get_time();
  return MV_OK;
}

bool mgmtRequestSigned() { return s_reqSigned; }

void mgmtRequestEnd() {
  if (!s_reqSigned) return;
  s_reqSigned = false;
  wipe(s_reqKey, sizeof(s_reqKey));
}

void mgmtReplyHeaders(int status, const uint8_t *body, size_t len, char next[25], char rsig[65]) {
  mgmtIssueNonce(next, s_reqPeer);
  char bh[65];
  mgmtSha256Hex(body ? body : (const uint8_t *)"", len, bh);
  String m = String("HLR1R\n") + s_reqNonce + "\n" + String(status) + "\n" + next + "\n" + bh;
  hmacHex(s_reqKey, m, rsig);
}

// ---- GET /api/mgmt -----------------------------------------------------------------------------

String mgmtInfoJson(uint32_t peer) {
  char nonce[25];
  mgmtIssueNonce(nonce, peer);
  bool open = mgmtParentPairOpen();
  char b[360];
  snprintf(b, sizeof(b),
           "{\"api\":%d,\"fw\":\"%s\",\"board\":\"%s\",\"fm\":\"%s\",\"paired\":%s,\"kid\":%s%s%s,\"boot\":\"%s\","
           "\"nonce\":\"%s\",\"parent_pair\":{\"enabled\":%s,\"open\":%s,\"remaining_s\":%u}}",
           MGMT_API, FW_VERSION, HLR_BOARD_NAME, s_fm, s_paired ? "true" : "false", s_paired ? "\"" : "",
           s_paired ? s_kid : "null", s_paired ? "\"" : "", s_boot, nonce, cfg.sys.mgmtParentPair ? "true" : "false",
           open ? "true" : "false", open ? (unsigned)mgmtParentPairRemainingS() : 0u);
  return String(b);
}

bool mgmtInfoSig(const String &challenge, const String &body, char out[65]) {
  if (!s_paired) return false;
  char bh[65];
  mgmtSha256Hex(body.c_str(), body.length(), bh);
  hmacHex(s_key, String("HLR1M\n") + challenge + "\n" + bh, out);
  return true;
}

// ---- pairing -----------------------------------------------------------------------------------

// RFC 7748 X25519: pub = X25519(priv, 9), or shared = X25519(priv, peer). Little-endian bytes.
static bool x25519(const uint8_t priv[32], const uint8_t *peer, uint8_t out[32]) {
  mbedtls_ecp_group g;
  mbedtls_mpi d, z;
  mbedtls_ecp_point P, Q;
  mbedtls_ecp_group_init(&g);
  mbedtls_mpi_init(&d);
  mbedtls_mpi_init(&z);
  mbedtls_ecp_point_init(&P);
  mbedtls_ecp_point_init(&Q);
  uint8_t k[32];
  memcpy(k, priv, 32);
  k[0] &= 248;   // clamping (RFC 7748 §5)
  k[31] &= 127;
  k[31] |= 64;
  size_t olen = 0;
  int r = mbedtls_ecp_group_load(&g, MBEDTLS_ECP_DP_CURVE25519);
  if (!r) r = mbedtls_mpi_read_binary_le(&d, k, 32);
  if (!peer) {
    if (!r) r = mbedtls_ecp_mul(&g, &Q, &d, &g.G, rngCb, nullptr);
    if (!r) r = mbedtls_ecp_point_write_binary(&g, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, out, 32);
  } else {
    if (!r) r = mbedtls_ecp_point_read_binary(&g, &P, peer, 32);   // masks the top bit (RFC 7748)
    if (!r) r = mbedtls_ecdh_compute_shared(&g, &z, &P, &d, rngCb, nullptr);   // refuses an all-zero result
    if (!r) r = mbedtls_mpi_write_binary_le(&z, out, 32);
    olen = 32;
  }
  wipe(k, sizeof(k));
  mbedtls_mpi_free(&d);
  mbedtls_mpi_free(&z);
  mbedtls_ecp_point_free(&P);
  mbedtls_ecp_point_free(&Q);
  mbedtls_ecp_group_free(&g);
  if (!r && peer) {
    uint8_t zero[32] = {0};
    if (mgmtCtEq(out, zero, 32)) r = -1;
  }
  return r == 0 && olen == 32;
}

// key and proof from the shared secret (MGMT.md §6)
static void pairDerive(const uint8_t shared[32], const char *spub, const char *upub, const char *fm, uint8_t key[32],
                       char proof[65]) {
  String ctx = String("\n") + spub + "\n" + upub + "\n" + fm;
  String m = "HLR1 pair" + ctx;
  mgmtHmac(shared, 32, m.c_str(), m.length(), key);
  hmacHex(key, "HLR1P" + ctx, proof);
}

static bool pairWith(const uint8_t upriv[32], const String &serverPubHex, const char *fm, uint8_t key[32], char upubHex[65],
                     char proof[65], String &err) {
  uint8_t spub[32], upub[32], shared[32];
  if (serverPubHex.length() != 64 || !unhex(serverPubHex.c_str(), 32, spub)) {
    err = "pub must be 64 lower-case hex digits (the server's X25519 public key)";
    return false;
  }
  if (!x25519(upriv, nullptr, upub) || !x25519(upriv, spub, shared)) {
    err = "X25519 failed (a low-order or invalid public key?)";
    return false;
  }
  hexOf(upub, 32, upubHex);
  pairDerive(shared, serverPubHex.c_str(), upubHex, fm, key, proof);
  wipe(shared, sizeof(shared));
  return true;
}

bool mgmtPair(const String &serverPubHex, String &json, String &err) {
  if (!mstoreReady()) { err = "no key storage (spiffs partition missing)"; return false; }
  uint8_t upriv[32], key[32];
  char upub[65], proof[65];
  mgmtRandom(upriv, 32);
  bool ok = pairWith(upriv, serverPubHex, s_fm, key, upub, proof, err);
  wipe(upriv, sizeof(upriv));
  if (ok && !mstoreWrite(MS_KEY, key, 32)) { err = "storing the key failed"; ok = false; }
  if (ok) {
    bool rekey = s_paired;
    keySet(key);
    for (Nonce &n : s_nonce) n.used = false;   // nonces issued before belong to the old pairing
    if (rekey) tunnelCloseAll();               // and so do the tunnel leases
    tunnelListen(true);
    logf("mgmt: %s, key id %s", rekey ? "re-keyed" : "paired", s_kid);
    char b[256];
    snprintf(b, sizeof(b), "{\"ok\":true,\"pub\":\"%s\",\"kid\":\"%s\",\"fm\":\"%s\",\"proof\":\"%s\"}", upub, s_kid, s_fm, proof);
    json = b;
  }
  wipe(key, sizeof(key));
  return ok;
}

bool mgmtUnpair() {
  bool was = s_paired;
  keySet(nullptr);
  tunnelListen(false);
  bool ok = mstoreErase(MS_KEY);
  for (Nonce &n : s_nonce) n.used = false;
  if (was) logf("mgmt: unpaired, key erased");
  return ok;
}

bool mgmtParentPairOpen(const char **why) {
  const char *w = "";
  if (s_paired) w = "paired";
  else if (!cfg.sys.mgmtParentPair) w = "disabled";
  else if (esp_timer_get_time() >= s_windowEndUs) w = "expired";
  else if (!strcmp(cfg.sys.adminPass, "admin")) w = "default_pass";
  else if (configHalowDefaultCreds(cfg)) w = "default_halow";
  if (why) *why = w;
  return !*w;
}

uint32_t mgmtParentPairRemainingS() {
  int64_t left = s_windowEndUs - esp_timer_get_time();
  return left > 0 ? (uint32_t)(left / 1000000) : 0;
}

void mgmtParentPairArm() {
  s_windowEndUs = esp_timer_get_time() + (int64_t)MGMT_PARENT_WINDOW_S * 1000000;
  logf("mgmt: parent pairing window armed for %u min", (unsigned)(MGMT_PARENT_WINDOW_S / 60));
}

// ---- secret fields -----------------------------------------------------------------------------

static const char *const kSecretPaths[] = {"sys.admin_pass", "halow.pass", "wifi.ap_pass", "wifi.sta_pass", "lora.link.key"};

static void encKey(const uint8_t *key, uint8_t ek[32]) { mgmtHmac(key, 32, "HLR1 enc", 8, ek); }

static bool encField(const uint8_t *key, const char *path, const String &plain, const uint8_t iv[12], String &b64) {
  uint8_t ek[32];
  encKey(key, ek);
  size_t n = plain.length();
  uint8_t *buf = (uint8_t *)malloc(12 + n + 16);
  if (!buf) return false;
  memcpy(buf, iv, 12);
  mbedtls_gcm_context g;
  mbedtls_gcm_init(&g);
  int r = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, ek, 256);
  if (!r) r = mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, n, iv, 12, (const unsigned char *)path, strlen(path),
                                        (const unsigned char *)plain.c_str(), buf + 12, 16, buf + 12 + n);
  mbedtls_gcm_free(&g);
  wipe(ek, sizeof(ek));
  size_t olen = 0, cap = (12 + n + 16 + 2) / 3 * 4 + 1;
  char *out = (char *)malloc(cap);
  if (!r && out) r = mbedtls_base64_encode((unsigned char *)out, cap, &olen, buf, 12 + n + 16);
  if (!r && out) b64 = String(out);
  wipe(buf, 12 + n + 16);
  free(buf);
  free(out);
  return r == 0;
}

static bool decField(const uint8_t *key, const char *path, const char *b64, String &plain) {
  size_t inLen = strlen(b64), olen = 0;
  uint8_t *raw = (uint8_t *)malloc(inLen * 3 / 4 + 4);
  if (!raw) return false;
  int r = mbedtls_base64_decode(raw, inLen * 3 / 4 + 4, &olen, (const unsigned char *)b64, inLen);
  bool ok = !r && olen >= 12 + 16;
  char *pt = nullptr;
  if (ok) {
    size_t n = olen - 28;
    pt = (char *)malloc(n + 1);
    uint8_t ek[32];
    encKey(key, ek);
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    ok = pt && !mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, ek, 256) &&
         !mbedtls_gcm_auth_decrypt(&g, n, raw, 12, (const unsigned char *)path, strlen(path), raw + 12 + n, 16, raw + 12,
                                   (unsigned char *)pt);
    mbedtls_gcm_free(&g);
    wipe(ek, sizeof(ek));
    if (ok) {
      pt[n] = 0;
      ok = strlen(pt) == n;   // no NUL inside a secret
      if (ok) plain = String(pt);
      wipe(pt, n);
    }
  }
  wipe(raw, olen);
  free(raw);
  free(pt);
  return ok;
}

// The object holding a secret path's last key, found as configParse finds it (sections and
// lora.link case-insensitive, the key itself case-sensitive)
static cJSON *secretParent(cJSON *root, const char *path, const char **leaf) {
  char buf[24];
  strncpy(buf, path, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  cJSON *o = root;
  char *p = buf, *dot;
  while ((dot = strchr(p, '.'))) {
    *dot = 0;
    o = cJSON_IsObject(o) ? cJSON_GetObjectItem(o, p) : nullptr;
    p = dot + 1;
  }
  *leaf = path + (p - buf);
  return cJSON_IsObject(o) ? o : nullptr;
}

bool mgmtDecryptConfigSecrets(String &json, String &err) {
  cJSON *root = cJSON_Parse(json.c_str());
  if (!root) return true;   // configParse reports the malformed JSON
  bool changed = false, ok = true;
  for (const char *path : kSecretPaths) {
    const char *leaf;
    cJSON *o = secretParent(root, path, &leaf);
    cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, leaf) : nullptr;
    if (!cJSON_IsObject(v)) continue;
    cJSON *e = cJSON_GetObjectItemCaseSensitive(v, "enc");
    String plain;
    if (!cJSON_IsString(e) || cJSON_GetArraySize(v) != 1) {
      err = String(path) + ": an encrypted secret is {\"enc\":\"<base64>\"}";
      ok = false;
      break;
    }
    if (!s_reqSigned || !decField(s_reqKey, path, e->valuestring, plain)) {
      err = String(path) + ": cannot decrypt (wrong key, wrong field or damaged)";
      ok = false;
      break;
    }
    cJSON_ReplaceItemInObjectCaseSensitive(o, leaf, cJSON_CreateString(plain.c_str()));
    wipe((void *)plain.c_str(), plain.length());
    changed = true;
  }
  if (ok && changed) {
    char *s = cJSON_PrintUnformatted(root);
    if (s) {
      wipe((void *)json.c_str(), json.length());
      json = s;
      wipe(s, strlen(s));
      cJSON_free(s);
    } else {
      err = "out of memory";
      ok = false;
    }
  }
  cJSON_Delete(root);
  return ok;
}

bool mgmtEncryptConfigSecrets(String &json) {
  if (!s_reqSigned) return false;
  cJSON *root = cJSON_Parse(json.c_str());
  if (!root) return false;
  bool ok = true;
  for (const char *path : kSecretPaths) {
    const char *leaf;
    cJSON *o = secretParent(root, path, &leaf);
    cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, leaf) : nullptr;
    if (!cJSON_IsString(v)) continue;
    uint8_t iv[12];
    mgmtRandom(iv, sizeof(iv));
    String b64;
    if (!encField(s_reqKey, path, String(v->valuestring), iv, b64)) { ok = false; break; }
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "enc", b64.c_str());
    cJSON_ReplaceItemInObjectCaseSensitive(o, leaf, e);
  }
  if (ok) {
    char *s = cJSON_PrintUnformatted(root);
    wipe((void *)json.c_str(), json.length());
    json = s ? s : "";
    if (s) cJSON_free(s);
    ok = s != nullptr;
  }
  cJSON_Delete(root);
  return ok;
}

// ---- status / console ----------------------------------------------------------------------------

void mgmtCapsJson(void *capsObj) {
  cJSON *m = cJSON_AddObjectToObject((cJSON *)capsObj, "mgmt");
  cJSON_AddNumberToObject(m, "api", MGMT_API);
  cJSON_AddBoolToObject(m, "sign", mstoreReady());
  cJSON_AddBoolToObject(m, "enc", true);
  cJSON_AddBoolToObject(m, "confirm", true);
  cJSON_AddBoolToObject(m, "check", true);
  cJSON_AddBoolToObject(m, "rev", true);
  cJSON_AddBoolToObject(m, "mask", true);
  cJSON_AddBoolToObject(m, "fw_verify", true);
  cJSON_AddBoolToObject(m, "tunnel", mstoreReady());   // 1.10: tunnels (tunnel.h, MGMT.md §12)
  cJSON_AddBoolToObject(m, "ota", mstoreReady());      // 1.10: signed uploads to /api/ota
}

static void stateInto(cJSON *m) {
  cJSON_AddBoolToObject(m, "paired", s_paired);
  if (s_paired) cJSON_AddStringToObject(m, "kid", s_kid);
  else cJSON_AddNullToObject(m, "kid");
  cJSON_AddNumberToObject(m, "auth_fail", s_authFail);
  if (s_lastOkUs >= 0) cJSON_AddNumberToObject(m, "last_ok_s", (double)((esp_timer_get_time() - s_lastOkUs) / 1000000));
  else cJSON_AddNullToObject(m, "last_ok_s");
  cJSON_AddStringToObject(m, "fm", s_fm);
  cJSON *pp = cJSON_AddObjectToObject(m, "parent_pair");
  const char *why;
  bool open = mgmtParentPairOpen(&why);
  cJSON_AddBoolToObject(pp, "enabled", cfg.sys.mgmtParentPair);
  cJSON_AddBoolToObject(pp, "open", open);
  cJSON_AddNumberToObject(pp, "remaining_s", mgmtParentPairRemainingS());
  cJSON_AddStringToObject(pp, "blocked", why);   // "" open, else paired|disabled|expired|default_pass|default_halow
  tunnelStatusJson(m);                           // 1.10: leases, connections and their counters
}

void mgmtStateJson(void *sysObj) { stateInto(cJSON_AddObjectToObject((cJSON *)sysObj, "mgmt")); }

// The shared vectors (tests/mgmt_vectors.json), checked on the unit
static String selftest() {
  String bad;
  auto expect = [&](const char *what, const String &got, const char *want) {
    if (got != want) bad += String(bad.length() ? ", " : "") + what;
  };
  uint8_t key[32];
  for (int i = 0; i < 32; i++) key[i] = (uint8_t)i;
  char kid[17], hex[65];
  kidOf(key, kid);
  expect("kid", kid, "ba7d4e6aec199216");
  // requests: post-config-confirm and utf8-and-space-args
  {
    String k[2] = {"if_rev", "confirm_s"}, v[2] = {"9f86d081884c7d65", "120"};
    const char *body = "{\"halow\":{\"channel\":28}}";
    char fm[13];
    strcpy(fm, s_fm);
    strcpy(s_fm, "0E5EA1000042");   // the vectors' unit
    String c = mgmtCanonical("POST", "/api/config", k, v, 2, "application/json", (const uint8_t *)body, strlen(body),
                             "00112233445566778899aabb", kid);
    expect("canonical", c, "HLR1\nPOST\n/api/config\n6:if_rev16:9f86d081884c7d659:confirm_s3:120\napplication/json\n24\n"
                           "4299c1e5e66628fe1e9334a5532faa6fb6f2b97183d1e90110b464858a2cc70b\n00112233445566778899aabb\n"
                           "0E5EA1000042\nba7d4e6aec199216");
    hmacHex(key, c, hex);
    expect("request sig", hex, "8b9d5aebec1fd5512f4ea549e79897d83438bbf60fccaf61c62448680aa08a42");
    String k2[2] = {"host", "note"}, v2[2] = {"a b", "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d"};
    c = mgmtCanonical("POST", "/api/ping", k2, v2, 2, "application/json", (const uint8_t *)"{}", 2, "00112233445566778899aabb", kid);
    hmacHex(key, c, hex);
    expect("utf-8 request sig", hex, "402ab95cbaf875d16aea9a98ed3b0a70051ee1af85b513c1382c1f128186313b");
    c = mgmtCanonical("GET", "/api/status", nullptr, nullptr, 0, "", nullptr, 0, "00112233445566778899aabb", kid);
    hmacHex(key, c, hex);
    expect("GET sig", hex, "81524da077ea28f128acbf15b506f8ab9d1890a78d1c8c0d4930c8b524cdaa15");
    // a signed upload (1.10, "ota-confirm"): fields 5-7 fixed, the image's hash streamed as it arrives
    const char *img = "d67c656e01756650d77717b0839985a056ec28ffe174601d690fc407a2ceffca";
    {
      mbedtls_sha256_context h;
      mbedtls_sha256_init(&h);
      mbedtls_sha256_starts(&h, 0);
      uint8_t chunk[251], d[32];
      for (int i = 0; i < 251; i++) chunk[i] = (uint8_t)i;
      for (int left = 4096; left > 0; left -= 251) mbedtls_sha256_update(&h, chunk, left < 251 ? left : 251);
      mbedtls_sha256_finish(&h, d);
      mbedtls_sha256_free(&h);
      hexOf(d, 32, hex);
      expect("upload image hash", hex, img);
    }
    String k3[3] = {"confirm_s", "sha256", "size"}, v3[3] = {"300", img, "4096"};
    c = mgmtCanonicalH("POST", "/api/ota", k3, v3, 3, "multipart/form-data", 0, img, "00112233445566778899aabb", kid);
    hmacHex(key, c, hex);
    expect("upload sig", hex, "367ecd9611d3d77a0bc5a17b5136a463d3579247103f5567cbac8b9ee420b65f");
    strcpy(s_fm, fm);
  }
  // a reply and the /api/mgmt signature
  {
    char bh[65];
    const char *body = "{\"ok\":false,\"error\":\"conflict\",\"rev\":\"abcd\"}";
    mgmtSha256Hex(body, strlen(body), bh);
    hmacHex(key, String("HLR1R\n00112233445566778899aabb\n409\nffeeddccbbaa998877665544\n") + bh, hex);
    expect("reply sig", hex, "8f6239f6e683def1445776f479b8e81f8bb4e9ed4c8960c579e3aaaa4cccbe4e");
    mgmtSha256Hex("", 0, bh);
    hmacHex(key, String("HLR1R\n00112233445566778899aabb\n204\nffeeddccbbaa998877665544\n") + bh, hex);
    expect("empty reply sig", hex, "d8582884f58f9a00cc70bd448cb01816413873e4ac3b5bc7551008655be09c26");
    const char *mb = "{\"api\":1,\"fw\":\"1.9.0\",\"board\":\"rc32\",\"fm\":\"0E5EA1000042\",\"paired\":true,\"kid\":\"ba7d4e6aec199216\","
                     "\"boot\":\"1a2b3c4d\",\"nonce\":\"00112233445566778899aabb\"}";
    mgmtSha256Hex(mb, strlen(mb), bh);
    hmacHex(key, String("HLR1M\n0123456789abcdef0123456789abcdef\n") + bh, hex);
    expect("mgmt sig", hex, "c194fc62bd588154d48f20019f7f4f7df5daebee0ce4c9e8e16f0365fa949695");
  }
  // pairing with the vectors' fixed private keys
  {
    uint8_t upriv[32], pk[32];
    memset(upriv, 0x22, 32);
    char upub[65], proof[65], pkid[17];
    String err;
    if (!pairWith(upriv, "7b4e909bbe7ffe44c465a220037d608ee35897d31ef972f07f74892cb0f73f13", "0E5EA1000042", pk, upub, proof, err)) {
      bad += String(bad.length() ? ", " : "") + "pairing (" + err + ")";
    } else {
      expect("unit pub", upub, "0faa684ed28867b97f4a6a2dee5df8ce974e76b7018e3f22a1c4cf2678570f20");
      hexOf(pk, 32, hex);
      expect("pair key", hex, "d1a228a78b40f193efd8be5278c298b58e16f1f47bd1d405fed4b20c285c3767");
      kidOf(pk, pkid);
      expect("pair kid", pkid, "04fb3fef8b6b9745");
      expect("proof", proof, "677b8ab66b9b7eeb18d8e6775e12ccb54bf2ba1219baeb7976f06cd936ec0eb0");
    }
  }
  // secret fields
  {
    uint8_t ek[32];
    encKey(key, ek);
    hexOf(ek, 32, hex);
    expect("enc key", hex, "1cafa2e239d5b1cf12b096358ceefc8fcbb9320714cf4f452d7beb5d3bc6919e");
    uint8_t iv[12];
    memset(iv, 0xA0, 12);
    String b64, back;
    encField(key, "halow.pass", "correct horse", iv, b64);
    expect("enc halow.pass", b64, "oKCgoKCgoKCgoKCgQiNvJQQ1T1cbFlBsX+5F87Sw67sgifjVPKL2anc=");
    memset(iv, 0xA1, 12);
    encField(key, "sys.admin_pass", "p\xc3\xa4ss \"q\"", iv, b64);
    expect("enc sys.admin_pass", b64, "oaGhoaGhoaGhoaGh5ALhJhOrDTBDZvB7HPemgtpZICeTAv5F7g==");
    memset(iv, 0xA2, 12);
    encField(key, "wifi.ap_pass", "", iv, b64);
    expect("enc empty", b64, "oqKioqKioqKioqKiGa+W9gJIKHX5HFGNiuB3Jg==");
    if (!decField(key, "halow.pass", "oKCgoKCgoKCgoKCgQiNvJQQ1T1cbFlBsX+5F87Sw67sgifjVPKL2anc=", back) || back != "correct horse")
      bad += String(bad.length() ? ", " : "") + "dec halow.pass";
    if (decField(key, "wifi.ap_pass", "oKCgoKCgoKCgoKCgQiNvJQQ1T1cbFlBsX+5F87Sw67sgifjVPKL2anc=", back))
      bad += String(bad.length() ? ", " : "") + "dec with the wrong AAD accepted";
  }
  return bad.length() ? "ERR vectors differ: " + bad : String("OK all vectors match (kid, requests, uploads, replies, /api/mgmt, pairing, secret fields)");
}

String mgmtConsole(const String &args) {
  String a = args;
  a.trim();
  if (a.isEmpty()) {
    cJSON *o = cJSON_CreateObject();
    stateInto(o);
    char *s = cJSON_PrintUnformatted(o);
    String r = s ? s : "{}";
    cJSON_free(s);
    cJSON_Delete(o);
    return r;
  }
  if (a.startsWith("pair ")) {
    String pub = a.substring(5), json, err;
    pub.trim();
    return mgmtPair(pub, json, err) ? json : "ERR " + err;
  }
  if (a == "unpair") return mgmtUnpair() ? "OK unpaired, key erased" : "ERR erasing the key failed";
  if (a == "arm") {
    mgmtParentPairArm();
    const char *why;
    return mgmtParentPairOpen(&why) ? String("OK parent pairing open for 30 min")
                                    : String("OK window armed for 30 min, but closed: ") + why;
  }
  if (a == "selftest") return selftest();
  if (a == "tunnel") {
    cJSON *o = cJSON_CreateObject();
    tunnelStatusJson(o);
    char *s = cJSON_PrintUnformatted(cJSON_GetObjectItem(o, "tunnel"));
    String r = s ? s : "{}";
    cJSON_free(s);
    cJSON_Delete(o);
    return r;
  }
  if (a == "tunnel close") {
    int n = tunnelCloseAll();
    return "OK " + String(n) + " tunnel lease" + (n == 1 ? "" : "s") + " closed";
  }
  return "ERR usage: mgmt [pair <server pub hex> | unpair | arm | selftest | tunnel [close]]";
}
