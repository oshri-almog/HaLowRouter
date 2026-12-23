#!/usr/bin/env python3
"""Reference implementation of HaLowRouter signed management (docs/MGMT.md, api 1; §12 Phase 2 in 1.10).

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


UPLOAD_CTYPE = "multipart/form-data"
SIZE_RE = re.compile(r"^[1-9][0-9]{0,9}$")


def canonical_upload(path: str, args, nonce: str, fm: str, kid: str) -> bytes:
    """The canonical request of a signed upload (docs/MGMT.md §12): POST, the path and the query arguments as
    usual, but fields 5-7 fixed: content type "multipart/form-data" (the boundary is not signed), length 0, and
    the `sha256` argument (64 lowercase hex digits) as the body hash. `size` is the image length in bytes."""
    d = dict(args)
    if not HEX64_RE.match(d.get("sha256", "")) or not SIZE_RE.match(d.get("size", "")):
        raise ValueError("a signed upload needs size (bytes) and sha256 (64 lowercase hex) arguments")
    if not PATH_RE.match(path):
        raise ValueError("path not signable")
    if not NONCE_RE.match(nonce) or not FM_RE.match(fm) or not KID_RE.match(kid):
        raise ValueError("bad nonce/fm/kid")
    keys = [k for k, _ in args]
    if len(set(keys)) != len(keys) or "plain" in keys or "" in keys:
        raise ValueError("duplicate, empty or 'plain' argument")
    parts = ["HLR1", "POST", path, canon_args(args), UPLOAD_CTYPE, "0", d["sha256"], nonce, fm, kid]
    return "\n".join(parts).encode("utf-8")


def upload_args(image: bytes, confirm_s=None):
    """The query of a signed upload of `image`, sorted by key as the relays send it."""
    a = [("sha256", sha256_hex(image)), ("size", str(len(image)))]
    if confirm_s is not None:
        a.append(("confirm_s", str(confirm_s)))
    return sorted(a)


def sign_upload(key: bytes, path, args, nonce, fm) -> str:
    """The X-HLR-Auth header value of a signed upload (send the image as the file part of multipart/form-data)."""
    kid = kid_of(key)
    return f"v1 kid={kid} nonce={nonce} sig={hmac_hex(key, canonical_upload(path, args, nonce, fm, kid))}"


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


# ---- tunnels (HLRT1, docs/MGMT.md §12) -------------------------------------------------------------------------

TUNNEL_CODES = ("token", "dest", "busy", "memory", "connect")


class TunnelRefused(Exception):
    """The via unit answered `HLRT1 ERR <code> <text>`; `code` is one of TUNNEL_CODES."""

    def __init__(self, code, text):
        super().__init__(f"{code}: {text}")
        self.code, self.text = code, text


def tunnel_line(token: str, dest_ip: str, dest_port: int = 80) -> bytes:
    if not re.fullmatch(r"[0-9a-f]{32}", token or ""):
        raise ValueError("token must be 32 lowercase hex digits")
    return f"HLRT1 {token} {dest_ip} {int(dest_port)}\r\n".encode()


def tunnel_connect(via_ip: str, via_port: int, token: str, dest_ip: str, dest_port: int = 80, timeout: float = 5.0,
                   source=None):
    """Open a tunnelled connection: connect to the via unit's lease port, send the request line and wait (at most
    `timeout` s) for the answer line. Returns the connected socket (the bytes after "HLRT1 OK\\r\\n" are the
    destination's) or raises TunnelRefused / OSError (no connection, no answer line: "via" in the relays' terms)."""
    import socket
    s = socket.create_connection((via_ip, int(via_port)), timeout=timeout, source_address=source)
    try:
        s.settimeout(timeout)
        s.sendall(tunnel_line(token, dest_ip, dest_port))
        buf = b""
        while not buf.endswith(b"\n"):
            c = s.recv(1)
            if not c:
                raise ConnectionError("the via unit closed without an answer line")
            buf += c
            if len(buf) > 256:
                raise ConnectionError("answer line too long")
        line = buf.decode("ascii", "replace").rstrip("\r\n")
        if line == "HLRT1 OK":
            s.settimeout(None)
            return s
        m = re.fullmatch(r"HLRT1 ERR (\S+) ?(.*)", line)
        if not m:
            raise ConnectionError(f"unexpected answer line {line!r}")
        raise TunnelRefused(m.group(1), m.group(2))
    except BaseException:
        s.close()
        raise


def http_over(sock, method: str, path: str, query: str = "", headers=None, body: bytes = b"", host="unit",
              timeout: float = 30.0):
    """One HTTP/1.1 request over an open (tunnelled) socket, Connection: close; returns (status, headers, body)."""
    hdr = {"Host": host, "Connection": "close", "Accept-Encoding": "identity"}
    hdr.update(headers or {})
    if method.upper() != "GET" or body:
        hdr["Content-Length"] = str(len(body))
    req = f"{method.upper()} {path}{'?' + query if query else ''} HTTP/1.1\r\n"
    req += "".join(f"{k}: {v}\r\n" for k, v in hdr.items()) + "\r\n"
    sock.settimeout(timeout)
    sock.sendall(req.encode() + body)
    data = b""
    while True:
        c = sock.recv(65536)
        if not c:
            break
        data += c
    head, _, rest = data.partition(b"\r\n\r\n")
    lines = head.decode("iso-8859-1").split("\r\n")
    status = int(lines[0].split()[1])
    h = {}
    for ln in lines[1:]:
        k, _, v = ln.partition(":")
        h[k.strip().lower()] = v.strip()
    if h.get("transfer-encoding", "").lower() == "chunked":
        out, r = b"", rest
        while r:
            n, _, r = r.partition(b"\r\n")
            n = int(n.split(b";")[0], 16)
            if not n:
                break
            out, r = out + r[:n], r[n + 2:]
        rest = out
    elif "content-length" in h:
        rest = rest[:int(h["content-length"])]
    return status, h, rest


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

    uploads = []
    image = bytes(i % 251 for i in range(4096))   # the test image: 0, 1, ... 250, 0, 1, ... (4096 bytes)
    for name, cs in (("ota", None), ("ota-confirm", 300)):
        args = upload_args(image, cs)
        c = canonical_upload("/api/ota", args, nonce, fm, kid)
        uploads.append({"name": name, "path": "/api/ota", "args": [[k, v] for k, v in args],
                        "image": "bytes(i % 251 for i in range(4096))", "size": len(image), "sha256": sha256_hex(image),
                        "nonce": nonce, "fm": fm, "canonical": c.decode("utf-8"),
                        "auth": sign_upload(key, "/api/ota", args, nonce, fm)})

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
        "uploads": uploads,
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
    for u in v["uploads"]:
        image = bytes(i % 251 for i in range(u["size"]))
        assert sha256_hex(image) == u["sha256"] == dict(u["args"])["sha256"]
    print(f"ok: {len(v['requests'])} requests, {len(v['uploads'])} uploads, {len(v['replies'])} replies, pairing, "
          f"{len(v['enc']['fields'])} secrets")
    return 0


if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "vectors":
        sys.stdout.write(json.dumps(vectors(), indent=2, ensure_ascii=False) + "\n")
    elif len(sys.argv) >= 3 and sys.argv[1] == "selftest":
        sys.exit(selftest(sys.argv[2]))
    else:
        print(__doc__)
        sys.exit(2)
