#!/usr/bin/env python3
"""Reference implementation of HaLowRouter signed management (docs/MGMT.md, api 1).

Used three ways:
  * `python mgmt_ref.py vectors > ../tests/mgmt_vectors.json` writes the shared test vectors that the firmware,
    the SegAP management server and the SegAP app must all reproduce byte for byte;
  * imported by tests/hil.py (group g_mgmt) as the signing client for hardware tests;
  * `python mgmt_ref.py selftest` checks the vectors file against this code.

Only the standard library plus `cryptography` (X25519, AES-GCM) are needed.
"""
import base64
import hashlib
import hmac
import json
import re
import sys

API = 1
NONCE_RE = re.compile(r"^[0-9a-f]{24}$")
KID_RE = re.compile(r"^[0-9a-f]{16}$")
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
FM_RE = re.compile(r"^[0-9A-F]{12}$")
PATH_RE = re.compile(r"^/[A-Za-z0-9/_.\-]*$")
SECRET_PATHS = ("sys.admin_pass", "halow.pass", "wifi.ap_pass", "wifi.sta_pass", "lora.link.key")


def sha256_hex(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def hmac_hex(key: bytes, msg: bytes) -> str:
    return hmac.new(key, msg, hashlib.sha256).hexdigest()


def kid_of(key: bytes) -> str:
    """Key id: the first 8 bytes of SHA-256("HLR1 kid" || key), lowercase hex."""
    return hashlib.sha256(b"HLR1 kid" + key).hexdigest()[:16]


def canon_args(args) -> str:
    """Query arguments in the order sent, each key and value length-prefixed: "<len>:<key><len>:<value>".

    Lengths count UTF-8 bytes of the DECODED key and value. An empty list gives "".
    """
    out = []
    for k, v in args:
        kb, vb = k.encode("utf-8"), v.encode("utf-8")
        out.append(f"{len(kb)}:{k}{len(vb)}:{v}")
    return "".join(out)


def canonical(method: str, path: str, args, content_type: str, body: bytes, nonce: str, fm: str, kid: str) -> bytes:
    """The bytes a request signature covers (docs/MGMT.md §3)."""
    if not PATH_RE.match(path):
        raise ValueError("path not signable")
    if not NONCE_RE.match(nonce) or not FM_RE.match(fm) or not KID_RE.match(kid):
        raise ValueError("bad nonce/fm/kid")
    keys = [k for k, _ in args]
    if len(set(keys)) != len(keys) or "plain" in keys or "" in keys:
        raise ValueError("duplicate, empty or 'plain' argument")
    parts = [
        "HLR1",
        method.upper(),
        path,
        canon_args(args),
        content_type or "",
        str(len(body)),
        sha256_hex(body),
        nonce,
        fm,
        kid,
    ]
    return "\n".join(parts).encode("utf-8")


def sign_request(key: bytes, method, path, args, content_type, body: bytes, nonce, fm) -> str:
    """The X-HLR-Auth header value."""
    kid = kid_of(key)
    sig = hmac_hex(key, canonical(method, path, args, content_type, body, nonce, fm, kid))
    return f"v1 kid={kid} nonce={nonce} sig={sig}"


def parse_auth(value: str):
    m = re.fullmatch(r"v1 kid=([0-9a-f]{16}) nonce=([0-9a-f]{24}) sig=([0-9a-f]{64})", value or "")
    return None if not m else {"kid": m.group(1), "nonce": m.group(2), "sig": m.group(3)}


def reply_sig(key: bytes, nonce: str, status: int, next_nonce: str, body: bytes) -> str:
    """X-HLR-RSig on every reply to a validly signed request (errors included)."""
    return hmac_hex(key, f"HLR1R\n{nonce}\n{status}\n{next_nonce}\n{sha256_hex(body)}".encode())


def mgmt_sig(key: bytes, challenge: str, body: bytes) -> str:
    """X-HLR-RSig on GET /api/mgmt?c=<challenge> when the unit is paired."""
    return hmac_hex(key, f"HLR1M\n{challenge}\n{sha256_hex(body)}".encode())


# ---- pairing (X25519) -----------------------------------------------------------------------------------------

def x25519_pub(priv: bytes) -> bytes:
    from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey
    from cryptography.hazmat.primitives import serialization
    k = X25519PrivateKey.from_private_bytes(priv)
    return k.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def x25519_shared(priv: bytes, peer_pub: bytes) -> bytes:
    from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
    return X25519PrivateKey.from_private_bytes(priv).exchange(X25519PublicKey.from_public_bytes(peer_pub))


def pair_key(shared: bytes, server_pub_hex: str, unit_pub_hex: str, fm: str) -> bytes:
    """The management key both ends derive after the X25519 exchange."""
    return hmac.new(shared, f"HLR1 pair\n{server_pub_hex}\n{unit_pub_hex}\n{fm}".encode(), hashlib.sha256).digest()


def pair_proof(key: bytes, server_pub_hex: str, unit_pub_hex: str, fm: str) -> str:
    """"proof" in the pairing answer: shows the unit holds the new key."""
    return hmac_hex(key, f"HLR1P\n{server_pub_hex}\n{unit_pub_hex}\n{fm}".encode())


# ---- secret fields (AES-256-GCM) ------------------------------------------------------------------------------

def enc_key(key: bytes) -> bytes:
    return hmac.new(key, b"HLR1 enc", hashlib.sha256).digest()


def enc_field(key: bytes, path: str, plaintext: str, iv: bytes) -> dict:
    """{"enc": base64(iv12 || ciphertext || tag16)}; the AAD is the field's dotted path."""
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    if len(iv) != 12:
        raise ValueError("iv must be 12 bytes")
    ct = AESGCM(enc_key(key)).encrypt(iv, plaintext.encode("utf-8"), path.encode("utf-8"))
    return {"enc": base64.b64encode(iv + ct).decode()}


def dec_field(key: bytes, path: str, value: dict) -> str:
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    raw = base64.b64decode(value["enc"], validate=True)
    if len(raw) < 12 + 16:
        raise ValueError("short")
    return AESGCM(enc_key(key)).decrypt(raw[:12], raw[12:], path.encode("utf-8")).decode("utf-8")


# ---- vectors --------------------------------------------------------------------------------------------------

def vectors():
    key = bytes(range(32))                      # 000102...1f
    fm = "0E5EA1000042"  # fictional
    kid = kid_of(key)
    nonce = "00112233445566778899aabb"
    nxt = "ffeeddccbbaa998877665544"
    cases = []

    def req(name, method, path, args, ctype, body):
        b = body.encode("utf-8") if isinstance(body, str) else body
        c = canonical(method, path, args, ctype, b, nonce, fm, kid)
        cases.append({
            "name": name, "method": method, "path": path, "args": [[k, v] for k, v in args],
            "content_type": ctype, "body": b.decode("utf-8"), "nonce": nonce, "fm": fm,
            "canonical": c.decode("utf-8"),
            "auth": sign_request(key, method, path, args, ctype, b, nonce, fm),
        })

    req("get-status", "GET", "/api/status", [], "", "")
    req("get-config-saved", "GET", "/api/config", [("saved", "1")], "", "")
    req("post-config-confirm", "POST", "/api/config", [("if_rev", "9f86d081884c7d65"), ("confirm_s", "120")],
        "application/json", '{"halow":{"channel":28}}')
    req("utf8-and-space-args", "POST", "/api/ping", [("host", "a b"), ("note", "\u05e9\u05dc\u05d5\u05dd")],
        "application/json", "{}")
    req("empty-value", "GET", "/api/log", [("since", "")], "", "")
    req("fwup-install", "POST", "/api/fwup/install", [("version", "1.9.0"), ("force", "1"), ("confirm_s", "300")],
        "application/json", "")

    replies = []
    for status, body in ((200, '{"ok":true}'), (409, '{"ok":false,"error":"conflict","rev":"abcd"}'), (204, "")):
        b = body.encode()
        replies.append({"nonce": nonce, "status": status, "next": nxt, "body": body,
                        "rsig": reply_sig(key, nonce, status, nxt, b)})

    mgmt_body = json.dumps({"api": 1, "fw": "1.9.0", "board": "rc32", "fm": fm, "paired": True, "kid": kid,
                            "boot": "1a2b3c4d", "nonce": nonce}, separators=(",", ":"))
    challenge = "0123456789abcdef0123456789abcdef"

    s_priv = bytes([0x11] * 32)
    u_priv = bytes([0x22] * 32)
    s_pub, u_pub = x25519_pub(s_priv), x25519_pub(u_priv)
    shared = x25519_shared(u_priv, s_pub)
    assert shared == x25519_shared(s_priv, u_pub)
    pk = pair_key(shared, s_pub.hex(), u_pub.hex(), fm)

    encs = []
    for i, (path, pt) in enumerate((("halow.pass", "correct horse"), ("sys.admin_pass", "p\u00e4ss \"q\""),
                                    ("wifi.ap_pass", ""))):
        iv = bytes([0xA0 + i] * 12)
        v = enc_field(key, path, pt, iv)
        encs.append({"path": path, "plaintext": pt, "iv": iv.hex(), "value": v})

    return {
        "doc": "HaLowRouter signed management, api 1 (docs/MGMT.md). Generated by firmware/tools/mgmt_ref.py.",
        "key": key.hex(), "kid": kid, "fm": fm,
        "requests": cases,
        "replies": replies,
        "mgmt": {"challenge": challenge, "body": mgmt_body, "rsig": mgmt_sig(key, challenge, mgmt_body.encode())},
        "pair": {"server_priv": s_priv.hex(), "server_pub": s_pub.hex(), "unit_priv": u_priv.hex(),
                 "unit_pub": u_pub.hex(), "shared": shared.hex(), "fm": fm, "key": pk.hex(), "kid": kid_of(pk),
                 "proof": pair_proof(pk, s_pub.hex(), u_pub.hex(), fm)},
        "enc": {"enc_key": enc_key(key).hex(), "fields": encs},
        "invalid_requests": [
            {"why": "duplicate key", "args": [["a", "1"], ["a", "2"]]},
            {"why": "query key named plain", "args": [["plain", "x"]]},
            {"why": "empty key", "args": [["", "x"]]},
        ],
    }


def selftest(path):
    v = json.load(open(path, encoding="utf-8"))
    fresh = vectors()
    if v != fresh:
        print("vectors differ from mgmt_ref.py output", file=sys.stderr)
        return 1
    key = bytes.fromhex(v["key"])
    for f in v["enc"]["fields"]:
        assert dec_field(key, f["path"], f["value"]) == f["plaintext"]
    print(f"ok: {len(v['requests'])} requests, {len(v['replies'])} replies, pairing, {len(v['enc']['fields'])} secrets")
    return 0


if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "vectors":
        sys.stdout.write(json.dumps(vectors(), indent=2, ensure_ascii=False) + "\n")
    elif len(sys.argv) >= 3 and sys.argv[1] == "selftest":
        sys.exit(selftest(sys.argv[2]))
    else:
        print(__doc__)
        sys.exit(2)
