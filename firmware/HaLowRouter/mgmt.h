// Signed management (docs/MGMT.md, api 1): the unit's management key, single-use nonces, request
// and reply signatures, X25519 pairing and AES-256-GCM secret fields. The reference
// implementation is tools/mgmt_ref.py; `mgmt selftest` on the console checks this code against
// the shared vectors (tests/mgmt_vectors.json).
//
// The key is 32 random bytes shared with the SegAP management server, set by pairing, kept in the
// spiffs partition (mgmtstore.h), never in NVS or the config. Everything here runs in the loop task
// (the web server, the console), except mgmtRandom, which any task may call.
#pragma once
#include <Arduino.h>

#define MGMT_API 1   // 1.10 adds tunnels and signed uploads (caps.mgmt.tunnel, caps.mgmt.ota) to api 1
static const int MGMT_NONCE_TTL_S = 120;
static const int MGMT_NONCES = 4;
static const uint32_t MGMT_PARENT_WINDOW_S = 30 * 60;

void mgmtEarlyInit();                    // setup(), first thing after logInit: entropy, store, key
void mgmtRandom(void *out, size_t n);    // cryptographic random bytes (seeded from the RNG with its entropy source on)
bool mgmtPaired();
const char *mgmtKid();                   // 16 hex digits, "" when unpaired
const char *mgmtFm();                    // the factory MAC: 12 upper-case hex digits
const char *mgmtBootId();                // 8 hex digits, random per boot
void mgmtFactoryErase();                 // factory reset: key, salt and pending records (configErase)

// Helpers shared with the config code
void mgmtSha256Hex(const void *data, size_t n, char out[65]);
void mgmtHmac(const uint8_t *key, size_t klen, const void *msg, size_t n, uint8_t out[32]);
bool mgmtCtEq(const void *a, const void *b, size_t n);   // constant time

// ---- requests -----------------------------------------------------------------------------
enum MgmtVerdict : uint8_t { MV_OK, MV_SYNTAX, MV_UNPAIRED, MV_KID, MV_NONCE, MV_SIGNATURE };
const char *mgmtVerdictCode(MgmtVerdict v);   // "canonical", "unpaired", "kid", "nonce", "signature"

struct MgmtAuth { char kid[17], nonce[25], sig[65]; };
bool mgmtParseAuth(const String &hdr, MgmtAuth &a);   // "v1 kid=<16 hex> nonce=<24 hex> sig=<64 hex>", exactly
// The canonical string of docs/MGMT.md §3 (args already decoded, in the order sent)
String mgmtCanonical(const char *method, const String &path, const String *keys, const String *vals, int nArgs,
                     const String &ctype, const uint8_t *body, size_t blen, const char *nonce, const char *kid);
// The same with fields 6 and 7 given: the signed upload (§12) signs content type "multipart/form-data",
// length 0 and its sha256 argument as the body hash (64 lower-case hex digits)
String mgmtCanonicalH(const char *method, const String &path, const String *keys, const String *vals, int nArgs,
                      const String &ctype, size_t blen, const char *bodyHash, const char *nonce, const char *kid);
// paired -> kid -> nonce (consumed whatever the outcome) -> signature. MV_OK starts a signed request:
// its reply is signed with the key it was checked with (mgmtReplyHeaders) until mgmtRequestEnd.
MgmtVerdict mgmtVerify(const MgmtAuth &a, const String &canonical, uint32_t peer);
bool mgmtRequestSigned();                // the current request carried a valid signature
void mgmtRequestEnd();                   // after each request: forget its key copy
void mgmtIssueNonce(char out[25], uint32_t peer);
// X-HLR-Next and X-HLR-RSig for the reply to the current signed request
void mgmtReplyHeaders(int status, const uint8_t *body, size_t len, char next[25], char rsig[65]);

// ---- GET /api/mgmt -------------------------------------------------------------------------
String mgmtInfoJson(uint32_t peer);      // issues a nonce
bool mgmtInfoSig(const String &challenge, const String &body, char out[65]);   // false when unpaired

// ---- pairing ---------------------------------------------------------------------------------
// X25519 with the server's public key (64 lower-case hex digits); stores the new key and gives the
// answer {"ok":true,"pub","kid","fm","proof"}
bool mgmtPair(const String &serverPubHex, String &json, String &err);
bool mgmtUnpair();
// The parent-pairing window (pairing from the uplink side with Basic auth): open while unpaired,
// sys.mgmt_parent_pair on, the admin password and the HaLow credentials not the defaults, within
// 30 minutes of the boot or of mgmtParentPairArm(). why: what keeps it closed ("" when open).
bool mgmtParentPairOpen(const char **why = nullptr);
uint32_t mgmtParentPairRemainingS();     // of the 30-minute window itself
void mgmtParentPairArm();                // the local admin opens a new 30-minute window

// ---- secret fields ---------------------------------------------------------------------------
// The five secret paths (sys.admin_pass, halow.pass, wifi.ap_pass, wifi.sta_pass, lora.link.key):
// {"enc":"<base64(iv12 || ciphertext || tag16)>"} -> the plaintext string (signed requests only)
bool mgmtDecryptConfigSecrets(String &json, String &err);
// a config document with those fields encrypted (a signed export); false on a parse error
bool mgmtEncryptConfigSecrets(String &json);

// ---- status / console ------------------------------------------------------------------------
void mgmtCapsJson(void *capsObj);        // sys.caps.mgmt
void mgmtStateJson(void *sysObj);        // sys.mgmt
String mgmtConsole(const String &args);  // `mgmt [pair <hex> | unpair | arm | selftest | tunnel [close]]`
