# Signed management (firmware 1.9, api 1)

This is the contract between a HaLowRouter unit, the SegAP management server and the agents that relay its calls
(the SegAP app on a phone, segapd on an OpenWrt router). The reference implementation is
[`firmware/tools/mgmt_ref.py`](../firmware/tools/mgmt_ref.py); every implementation must reproduce
[`firmware/tests/mgmt_vectors.json`](../firmware/tests/mgmt_vectors.json) byte for byte.

## 1. Why

Up to 1.8.x a unit admits its admin API from its LAN, from the USB uplink's host, or from anyone when
`sys.remote_admin` is on. Stations behind a HaLow access point are on the uplink side of every other unit, so the
server could read them only through a relayed `remote_admin`, with Basic auth crossing HaLow in clear. From 1.9 a
request signed with the unit's own management key is admitted from any address, `remote_admin` stays off, and
secrets never cross the network in clear.

## 2. Keys and identity

- **Management key:** 32 random bytes per unit, shared by the unit and the server, set by pairing (§5). One key
  per unit, never per site.
- **kid:** the first 8 bytes of `SHA-256("HLR1 kid" || key)`, as 16 lowercase hex digits.
- **fm:** the factory MAC (the USB serial number), 12 uppercase hex digits, no separators, e.g. `2884859DD8EC`.
- **Storage on the unit:** A/B records with a CRC in the `spiffs` partition (RC32 0x670000, XIAO 0x710000), which no
  other code uses. The key is never in NVS, never in the config blob, export, restore, templates or revert. A
  factory reset (`/api/factory`, the console's `factory`) erases it.
- **Storage on the server:** encrypted at rest like the other node secrets.

## 3. Signed requests

A signed request carries

```
X-HLR-Auth: v1 kid=<16 hex> nonce=<24 hex> sig=<64 hex>
X-Requested-With: <anything>          (the CSRF check stays)
```

`sig` is lowercase hex `HMAC-SHA256(key, canonical)`, where `canonical` is these ten fields joined by `\n`
(0x0A), with no trailing newline:

| # | Field | Value |
|---|---|---|
| 1 | tag | `HLR1` |
| 2 | method | `GET`, `POST`, … (upper case) |
| 3 | path | the request path without the query, exactly as sent; it must match `^/[A-Za-z0-9/_.-]*$` |
| 4 | args | the query arguments in the order sent, each as `<len>:<key><len>:<value>`, concatenated; lengths count the UTF-8 bytes of the decoded key and value; `""` when there are none |
| 5 | content type | the Content-Type header verbatim, `""` when absent |
| 6 | content length | the body's length in bytes, decimal (`0` without a body) |
| 7 | body hash | lowercase hex SHA-256 of the body (of nothing: `e3b0c442…b855`) |
| 8 | nonce | as issued by the unit (§4) |
| 9 | fm | the unit's factory MAC |
| 10 | kid | the key id |

Rules for a signed request (the unit refuses anything else with 400, before checking the signature):
- The body, if any, is `application/json` (charset parameters allowed) and arrives whole as the `plain` argument;
  its length equals Content-Length (so a NUL byte can't shorten what was signed).
- `application/x-www-form-urlencoded` and `multipart/form-data` are refused (the web server would turn them into
  arguments). Phase 2 adds a signed `/api/ota` (§9).
- No duplicate keys, no empty key, and no query key named `plain`.
- Values are percent-decoded by the unit (`+` is a space); senders encode with `%20`.

The unit then checks, in this order: header syntax → unit paired (else 401 `unpaired`) → kid matches (else 401
`kid`) → nonce outstanding and not expired, and consumed now whatever the outcome (else 401 `nonce`) → signature,
compared in constant time (else 401 `signature`, counted in `sys.mgmt.auth_fail` and logged). A valid signature
admits the request from any source address, ahead of the LAN/WAN test and the several-uplinks refusal, and skips
Basic auth. The Host check stays. A valid signature is never rate-limited and never answered 429.

The error body is `{"ok":false,"error":"<text>","code":"unpaired|kid|nonce|signature|canonical"}` and every 401
carries a fresh `X-HLR-Next` nonce (unsigned).

## 4. Nonces

- Issued by the unit: 12 random bytes as 24 lowercase hex digits, single use, valid 120 s, at most 4 outstanding
  (a fifth evicts the oldest), kept in RAM only, so a reboot voids them.
- `GET /api/mgmt[?c=<challenge>]` is open (no Basic, any source; the Host check stays) and answers

  ```json
  {"api":1,"fw":"1.9.0","board":"rc32","fm":"2884859DD8EC","paired":true,"kid":"ba7d4e6aec199216",
   "boot":"1a2b3c4d","nonce":"00112233445566778899aabb",
   "parent_pair":{"enabled":true,"open":false,"remaining_s":0}}
  ```

  `boot` is a random 32-bit id per boot. When the unit is paired and `c` (16-64 hex digits) is given, the reply
  carries `X-HLR-RSig: HMAC(key, "HLR1M\n" + c + "\n" + sha256hex(body))`: a fresh proof of which unit answers.
- Every reply to a validly signed request carries `X-HLR-Next`, the next nonce, so a client chains requests
  without asking again.

## 5. Reply signatures

Every reply to a validly signed request, errors included, carries

```
X-HLR-Next: <24 hex>
X-HLR-RSig: HMAC(key, "HLR1R\n" + nonce + "\n" + status + "\n" + next + "\n" + sha256hex(body))
```

where `nonce` is the request's nonce, `status` the decimal HTTP status and `body` the exact reply bytes. A client
that sent a signed request must refuse an answer without a valid `X-HLR-RSig`.

## 6. Pairing

`POST /api/mgmt/pair` with `{"pub":"<64 hex: the server's X25519 public key>"}`. The unit makes its own X25519 key
pair, then

```
shared = X25519(unit_priv, server_pub)
key    = HMAC-SHA256(shared, "HLR1 pair\n" + server_pub_hex + "\n" + unit_pub_hex + "\n" + fm)
proof  = HMAC-SHA256(key, "HLR1P\n" + server_pub_hex + "\n" + unit_pub_hex + "\n" + fm)
```

stores the key and answers `{"ok":true,"pub":"<unit pub hex>","kid":"…","fm":"…","proof":"<64 hex>"}`. The server
derives the same key and checks `proof` and `kid` before it stores the key.

It is admitted only:
1. from a LAN client with Basic auth (also while paired: the local admin may re-pair);
2. from the console: `mgmt pair <server pub hex>` prints the same JSON;
3. signed with the current key (re-keying);
4. from the uplink side with Basic auth **only while all of these hold**: the unit is unpaired, it booted less than
   30 minutes ago, `sys.mgmt_parent_pair` is on (default on), the admin password is not the default
   (`sys.default_pass` false) and the HaLow credentials are not the defaults (`configHalowDefaultCreds()` false).

Pairing posts go through the CSRF check like every POST. `POST /api/mgmt/unpair` (signed, or LAN with Basic, or
the console's `mgmt unpair`) erases the key. The console's `mgmt` prints the state.

## 7. Secret fields

In a signed POST to `/api/config` or `/api/config/check`, the fields `sys.admin_pass`, `halow.pass`, `wifi.ap_pass`,
`wifi.sta_pass` and `lora.link.key` may be sent as

```json
{"enc":"<base64(iv12 || ciphertext || tag16)>"}
```

AES-256-GCM under `HMAC-SHA256(key, "HLR1 enc")`, with the field's dotted path (e.g. `halow.pass`) as the AAD. A
plaintext secret in a signed request is still accepted (the LAN UI and the console use plaintext), but the server
never sends one.

**Masking.** `GET /api/config` returns `""` for those fields plus `<field>_set` booleans (`halow.pass_set`,
`wifi.ap_pass_set`, `wifi.sta_pass_set`, `lora.link.key_set`; `sys.admin_pass` was already masked). On POST, `""`
means "unchanged". Open networks are explicit: `halow.open` and `wifi.ap_open` (an open network used to be an empty
password). `?export=1` returns secrets only to a LAN caller with Basic auth, or encrypted as above to a signed
caller.

## 8. Config changes

- `GET /api/config` adds `rev`: an opaque id of the saved config (16 hex digits) that changes whenever it changes.
  `?saved=1` returns the saved config while a restart is pending (the default is the running one).
- `POST /api/config?if_rev=<rev>` answers 409 `{"ok":false,"error":"conflict","rev":"<current>"}` when the saved
  config moved. While a restart is pending a POST merges onto the saved config.
- `POST /api/config/check` runs the validator without saving: `{"ok":true|false,"errors":[…],"warnings":[…]}`.
- A save that wouldn't fit in NVS (`nvs_get_stats`) is refused before anything is written.
- **Commit-confirm:** `POST /api/config?confirm_s=<60..900>` saves the change and keeps the previous config in the
  `spiffs` A/B store. After the apply (and its reboot, if any) the unit waits `confirm_s` seconds for
  `POST /api/config/confirm?rev=<new rev>`. It reverts to the previous config and reboots when the time runs out,
  or after 3 boots without a confirm. `POST /api/config/revert` reverts now. `/api/status` shows
  `sys.config_pending = {"rev","prev_rev","remaining_s","boots"}` (null when nothing is pending). A change that
  applies live (no reboot) reverts live.

## 9. Firmware

- `GET /api/fwup` adds `pending_verify` and `remaining_s`.
- A new image is marked valid only after it has been healthy for 60 s (uplink up, AP serving if it is an AP, web
  server answering) and, when the install was started with `confirm_s`, after `POST /api/fwup/confirm`. Otherwise
  the unit rolls back to the previous image and reboots. No config push or reboot during that window.
- `POST /api/fwup/install?version=<v>&force=1&confirm_s=<s>` (signed callers): reinstall or downgrade from the
  release channel.
- Phase 2: `POST /api/ota?size=<n>&sha256=<hex>` signed, with the image hash checked before the boot partition is
  switched (the signed body hash is replaced by the `sha256` argument).

## 10. Capabilities and status

`/api/status` adds

```json
"sys": { "caps": { "mgmt": { "api":1, "sign":true, "enc":true, "confirm":true, "check":true, "rev":true,
                             "mask":true, "fw_verify":true, "tunnel":false } },
         "mgmt": { "paired":true, "kid":"…", "auth_fail":0, "last_ok_s":12 },
         "config_pending": null }
```

The clients sharing record (`/api/clients`) gains optional `fm` (factory MAC), `mg` (0 not capable, 1 capable,
2 paired) and `lat`/`lon`/`fix_s`; its `"v"` stays 1.

## 11. Relaying agents

The SegAP app (`node.http`) and segapd (`node.http`) pass through exactly one request header, `X-HLR-Auth`, and
return the reply's `X-HLR-*` headers (`X-HLR-RSig`, `X-HLR-Next`) in `result.headers`. They advertise the
capability `node.sign`. They never add Basic auth to a request that carries `X-HLR-Auth`, and they refuse
`/api/factory`, `/api/usb/flashmode` and `/api/mgmt/unpair` unless the server marks the call `dangerous`.
