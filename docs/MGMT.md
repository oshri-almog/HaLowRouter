# Signed management (firmware 1.9 and 1.10, api 1)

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
- **fm:** the factory MAC (the USB serial number), 12 uppercase hex digits, no separators, e.g. `0E5EA1000042`.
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
- No duplicate keys, no empty key, no query key named `plain`, and no NUL byte in a decoded key or value.
- Values are percent-decoded by the unit (`+` is a space); senders encode with `%20`. The unit takes the
  arguments in the order they arrive; the relays (§11) send them sorted by key, byte-wise.
- A bodyless signed POST (`/api/reboot`, `/api/config/confirm`, `/api/mgmt/unpair`, ...) is sent and signed
  with `Content-Type: application/json` and `Content-Length: 0`: content type `application/json`, length `0`,
  the hash of nothing. A GET has neither header: content type `""`, length `0`.

The unit then checks, in this order: header syntax → unit paired (else 401 `unpaired`) → kid matches (else 401
`kid`) → nonce outstanding and not expired, and consumed now whatever the outcome (else 401 `nonce`) → signature,
compared in constant time (else 401 `signature`, counted in `sys.mgmt.auth_fail` and logged). A valid signature
admits the request from any source address, ahead of the LAN/WAN test and the several-uplinks refusal, and skips
Basic auth. The Host check stays. A valid signature is never rate-limited and never answered 429.

The error body is `{"ok":false,"error":"<text>","code":"unpaired|kid|nonce|signature|canonical"}`. Every
refusal of a request that carries `X-HLR-Auth`, the 400 `canonical` ones before the signature check and every
401, carries a fresh `X-HLR-Next` nonce and no `X-HLR-RSig`. Only replies after a valid signature are signed
(§5); those include the Host-check 403, the missing-`X-Requested-With` 400 and 404s.

## 4. Nonces

- Issued by the unit: 12 random bytes as 24 lowercase hex digits, single use, valid 120 s, at most 4 outstanding
  (a fifth evicts the oldest), kept in RAM only, so a reboot voids them.
- `GET /api/mgmt[?c=<challenge>]` is open (no Basic, any source; the Host check stays) and answers

  ```json
  {"api":1,"fw":"1.9.0","board":"rc32","fm":"0E5EA1000042","paired":true,"kid":"ba7d4e6aec199216",
   "boot":"1a2b3c4d","nonce":"00112233445566778899aabb",
   "parent_pair":{"enabled":true,"open":false,"remaining_s":0}}
  ```

  `boot` is a random 32-bit id per boot. `kid` is `null` while unpaired; `parent_pair.remaining_s` is `0` while
  the window is closed (the reason is in `/api/status`, never here). When the unit is paired and `c` (16-64 hex
  digits) is given, the reply carries `X-HLR-RSig: HMAC(key, "HLR1M\n" + c + "\n" + sha256hex(body))`, from any
  source (LAN, USB, HaLow): a fresh proof of which unit answers. A bad `c` is a 400.
- When all four nonces are outstanding, the fifth evicts the oldest one issued to the same client address, else
  the oldest of all.
- Every reply to a validly signed request carries `X-HLR-Next`, the next nonce, so a client chains requests
  without asking again.

## 5. Reply signatures

Every reply to a validly signed request, errors included, carries

```
X-HLR-Next: <24 hex>
X-HLR-RSig: HMAC(key, "HLR1R\n" + nonce + "\n" + status + "\n" + next + "\n" + sha256hex(body))
```

where `nonce` is the request's nonce, `status` the decimal HTTP status and `body` the exact reply bytes. The key
is the one that admitted the request, also when the request changes it: a signed re-key (§6) is answered under
the old key, a signed `/api/mgmt/unpair` or `/api/factory` under the key it erases. A signed reply is never
compressed (a signed `GET /` answers 406: the page exists only gzipped). A client that sent a signed request
must refuse an answer without a valid `X-HLR-RSig`.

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
1. from a LAN client with Basic auth (also while paired: the local admin may re-pair). The USB host of a unit in
   `usb.mode` `wan` with `usb.wan_admin` (the phone that is its router) counts as a LAN client;
2. from the console: `mgmt pair <server pub hex>` prints the same JSON on one line (`ERR <text>` when refused);
3. signed with the current key (re-keying; the answer is signed with the old key, `proof` with the new one);
4. from the HaLow uplink side (the request reaches the unit at its HaLow station / mesh-point address) with Basic
   auth **only while all of these hold**: the unit is unpaired, it booted less than 30 minutes ago (or a LAN
   admin opened a new 30-minute window with `POST /api/mgmt/arm`), `sys.mgmt_parent_pair` is on (default on),
   the admin password is not the default (`sys.default_pass` false) and the HaLow credentials are not the
   defaults (`configHalowDefaultCreds()` false). Another uplink is refused (403), also inside the window.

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
`wifi.ap_pass_set`, `wifi.sta_pass_set`, `lora.link.key_set`; `sys.admin_pass` was already masked), each in its own
section (`{"halow":{"pass":"","pass_set":true,"open":false}}`). On POST, `""` means "unchanged". Open networks are
explicit: `halow.open`, `wifi.ap_open` and `wifi.sta_open` (the Wi-Fi uplink network) true (an open network used to
be an empty password; a password beside a true flag is refused, a false flag with no password saved is refused).
`lora.link.key_clear` true puts the LoRa link key back to "derived from the HaLow network" (`lora.link.key_set`
false afterwards). A secret that is not a string in an unsigned request is refused. `?export=1` returns secrets
only to a LAN caller with Basic auth (a LAN host or the USB host above), or encrypted as above to a signed caller;
others get 403. The console's `config` is masked too; `config export` prints the secrets.

## 8. Config changes

- `GET /api/config` adds `rev`: an opaque id of the saved config (16 hex digits) that changes whenever it changes
  (also `sys.rev` in `/api/status`). `?saved=1` returns the saved config while a restart is pending
  (`sys.restart_pending`; the default is the running one).
- Every answer to `POST /api/config` carries the new saved config's `rev`:
  `{"ok":true,"msg":"saved","reboot":true,"live":false,"rev":"<16 hex>"[,"confirm_s":N]}`. `live` true: it applied
  without a restart.
- `POST /api/config?if_rev=<rev>` answers 409 `{"ok":false,"error":"conflict","rev":"<current>"}` when the saved
  config moved. While a restart is pending a POST merges onto the saved config.
- `POST /api/config/check` runs the validator without saving: `{"ok":true|false,"errors":[…],"warnings":[…]}`.
- A save that wouldn't fit in NVS (`nvs_get_stats`) is refused before anything is written.
- **Commit-confirm:** `POST /api/config?confirm_s=<60..900>` saves the change and keeps the previous config in the
  `spiffs` A/B store. After the apply (and its reboot, if any) the unit waits `confirm_s` seconds for
  `POST /api/config/confirm?rev=<new rev>`. With `apply=0` the timer starts at the restart that applies the change,
  not at the save. It reverts to the previous config and reboots when the time runs out (restart cause
  `config_revert`), or on the 4th boot without a confirm (before the config is loaded). `POST /api/config/revert`
  reverts now. `/api/status` shows `sys.config_pending = {"rev","prev_rev","remaining_s","boots","confirm_s",
  "live","started"}` (null when nothing is pending; `started` false: saved with `apply=0`, `remaining_s` is then
  `confirm_s`). A change that applies live (no reboot) reverts live. A confirm with another rev answers 409; a
  repeated confirm of the kept rev answers 200. While a change waits, `POST /api/config`, the console's
  `config set` and firmware installs are refused with 409 `{"ok":false,"error":"pending_confirm","rev":...}`.

## 9. Firmware

- `GET /api/fwup` adds `pending_verify` and `remaining_s`.
- A new image is marked valid only after it has been healthy for 60 s (uplink up, AP serving if it is an AP, web
  server answering) and, when the install was started with `confirm_s`, after `POST /api/fwup/confirm`. Otherwise
  the unit rolls back to the previous image and reboots (restart cause `fw_rollback`) `max(confirm_s, 600)` s after
  its boot. No config push or reboot during that window: a config POST answers 409 `fw_pending_verify`, and a
  restart rolls back. `GET /api/fwup` also has `verify` (`rollback`: `bootloader` or `app`, `healthy_s`, `confirm`,
  `confirmed`; null when nothing is on trial) and `verify_note`.
- `POST /api/fwup/install?version=<v>&force=1&confirm_s=<s>` (signed callers, and LAN callers with Basic auth):
  reinstall or downgrade from the release channel. A LAN web upload (`/api/ota`) takes `confirm_s` too.
- Phase 2: `POST /api/ota?size=<n>&sha256=<hex>` signed, with the image hash checked before the boot partition is
  switched (the signed body hash is replaced by the `sha256` argument).

## 10. Capabilities and status

`/api/status` adds

```json
"sys": { "caps": { "mgmt": { "api":1, "sign":true, "enc":true, "confirm":true, "check":true, "rev":true,
                             "mask":true, "fw_verify":true, "tunnel":false } },
         "mgmt": { "paired":true, "kid":"…", "auth_fail":0, "last_ok_s":12, "fm":"…",
                   "parent_pair": { "enabled":true, "open":false, "remaining_s":0, "blocked":"paired" } },
         "config_pending": null, "restart_pending": false, "rev": "…", "halow_default_creds": false }
```

A board counts as 1.9 when `/api/status` has a `sys.caps.mgmt` object; 1.10 sets `tunnel` true and adds `"ota":true`
(§12). `parent_pair.blocked` is `""` while the
window is open, else `paired`, `disabled`, `expired`, `default_pass` or `default_halow`.

The clients sharing record (`/api/clients`) gains optional `fm` (factory MAC), `mg` (0 not capable, 1 capable,
2 paired) and `lat`/`lon`/`fix_s`; its `"v"` stays 1. 1.11 adds `"ps":1` beside them when the position came from the
unit's host (§13) and not from a receiver of its own.

## 11. Relaying agents

The SegAP app (`node.http`) and segapd (`node.http`) pass through exactly one request header, `X-HLR-Auth`, and
return the reply's `X-HLR-*` headers (`X-HLR-RSig`, `X-HLR-Next`) in `result.headers`. They send the query keys
sorted byte-wise with `%20` for spaces, a bodyless POST as `Content-Type: application/json` with
`Content-Length: 0`, and `Accept-Encoding: identity`. They advertise the
capability `node.sign`. They never add Basic auth to a request that carries `X-HLR-Auth`, and they refuse
`/api/factory`, `/api/usb/flashmode` and `/api/mgmt/unpair` unless the server marks the call `dangerous`.

## 12. Phase 2 (firmware 1.10): tunnels, signed uploads (`caps.mgmt.tunnel`, `caps.mgmt.ota`)

The routed path of §1-§11 doesn't reach every unit: "RC32 is the router" mode (NAT on its HaLow LAN), an RC32 with
uplinks besides USB, a USB RC32 that is a mesh gateway, a USB RC32 that is itself a station managing the unit above
it (the car), units behind a station's NAT. There the **via unit**, the board on an agent's USB, opens the TCP
connection to the **destination** from its own stack and splices the bytes. The request inside is the destination's
own signed request, end to end: the agent and the via unit only carry it. The relays' side is in the SegAP repository's
`server/PROTOCOL.md`, "Tunnels".

**Lease.** Signed `POST /api/mgmt/tunnel` on the via unit (only a signed caller opens one) with `{"ttl_s":60..600}`
(default 300) answers `{"ok":true,"port":8080,"token":"<32 hex>","ttl_s":300,"max_conns":4,"expires_s":300}`.
- One lease per opener address (the request's source address as the unit sees it); a new one replaces the old one and
  closes its connections. At most 2 leases at once.
- The token is 16 random bytes, compared in constant time, never logged.
- `POST /api/mgmt/tunnel/close` (signed) ends the caller's lease and its connections.
- Refused with 503 `{"ok":false,"error":"…","code":"memory"}` below the memory guard's thresholds.

**Connection.** The opener connects to `<via unit>:<port>` from the lease's address and sends one line (at most 128
bytes, within 5 s):

```
HLRT1 <token> <dest-ip> <dest-port>\r\n
```

The via unit answers one line, then splices raw bytes both ways until either side closes:

```
HLRT1 OK\r\n
HLRT1 ERR <code> <text>\r\n          (then closes)
```

Codes: `token` (no lease for this opener, expired, wrong token), `dest` (not allowed), `busy` (`max_conns` reached, or
8 tunnelled connections in all), `memory`, `connect` (the destination didn't accept within 5 s).

**Allowed destinations:** port 80 only, and an address that is a unit in the via unit's clients tree (`/api/clients`
units) or its own uplink gateway (to manage the unit above it). Not the internet, not other hosts.

**Resources:** the port-forward relay's raw lwIP splice with `tcp_recved` backpressure; 30 s idle timeout. Counters in
`/api/status` `sys.mgmt.tunnel` = `{leases, conns, refused, bytes_in, bytes_out}`.

**`sys.boot`** in `/api/status` (all units, 1.10): the boot id of `GET /api/mgmt`, so a signed status read tells a
restart where the open `GET /api/mgmt` doesn't go (through a tunnel, agents send only signed requests).

**Signed upload** (`caps.mgmt.ota`): `POST /api/ota?size=<bytes>&sha256=<64 hex>[&confirm_s=<60..900>]` with the image
as the file part of `multipart/form-data`. The canonical request (§3) covers the method, the path and the arguments
(`confirm_s`, `sha256`, `size`, sorted as sent) as usual, but fields 5-7 are fixed: content type `multipart/form-data`
(the header's value before any `;`, so the boundary isn't signed), length `0`, body hash = the `sha256` argument. The
unit hashes the image as it arrives and switches the boot partition only if the length is `size` and the SHA-256 is
`sha256` (else 400 `{"ok":false,"error":"image hash mismatch"}`, nothing switched). The image then boots on trial as in
§9 (with `confirm_s`: kept only after `POST /api/fwup/confirm`). The reply to a signed upload is signed (§5).

**`sys.remote_admin_from`** (optional): a list of CIDRs (at most 8) that remote admin is limited to; empty = everywhere
(the 1.8 behaviour when `remote_admin` is on).

### 12.1 Firmware 1.10: details

What the contract above leaves open, as firmware 1.10 does it. None of it changes the wire format.

- **Lease answers.** `ttl_s` must be a whole number 60-600 (else 400, signed); a bodyless signed POST
  (`Content-Type: application/json`, `Content-Length: 0`) gets 300 s. An unsigned request (LAN Basic too) is 403.
  Refusals: 503 `{"ok":false,"error":"…","code":"memory"}` (free internal RAM under the HaLow RAM guard's bulk
  floor, 48 KB by default, or under 1 MB of PSRAM free), 503 `code` `busy` (two other openers hold a live lease),
  503 `code` `listen` (no port free). `expires_s` equals `ttl_s` in the answer; the status counts it down.
- **Port.** The listener is up while the unit is paired (from its boot, after the port forwards took their ports),
  on the first free port of 8080-8089 (a TCP port forward may hold 8080), so a connection with a stale lease, also
  after the via unit restarted, is answered `HLRT1 ERR token` (get a new lease) rather than refused. Use the `port`
  of the latest lease answer.
- **Leases.** A lease that runs out refuses new connections (`token`) but ends no connection already open. A new
  lease from the same address, `POST /api/mgmt/tunnel/close`, `/api/mgmt/unpair`, a re-key or a LAN re-pairing
  end the lease and its connections at once. `close` answers `{"ok":true,"closed":1}` (or `0`: no live lease for
  that address); from a LAN admin with Basic it ends every lease (`closed`: how many). The console's
  `mgmt tunnel close` does the same.
- **Handshake.** The line may end in `\n` alone; the whole line counts toward the 128 bytes. A peer address without
  a live lease is answered `HLRT1 ERR token …` right after the connect, before its line. Codes and texts:
  `token` (`no tunnel lease for this address`, `… (expired?)`, `wrong token`, `malformed request line …`,
  `request line longer than 128 bytes`, `no request line within 5 s`), `dest` (`malformed destination …`, `not a
  unit this unit tunnels to …`: anything but port 80 of an allowed address), `busy` (`this lease has 4 connections
  open`, `8 tunnelled connections are open`), `memory` (`low on memory`, `no connection free`), `connect`
  (`the destination did not accept within 5 s`, `the destination refused the connection`, `the destination
  cannot be reached`, `cannot connect (no route?)`). The connect timeout is 4.5 s, so that `ERR connect` still
  reaches an agent that waits 5 s for the answer line. After an `ERR` line the via unit sends FIN and reads and
  drops whatever still arrives for 5 s (so the line is not lost to a reset). Bytes the opener sends after its line
  and before `HLRT1 OK` are kept and go to the destination first.
- **Allowed destinations** are refreshed every 2 s while a lease exists: every unit's address in the via unit's
  merged clients view (its WAN address, its address as a client of its parent, and the parent address of each unit
  whose parent is in the view, i.e. that unit's uplink gateway), plus the gateway of the via unit's own HaLow
  uplink; never one of the via unit's own addresses. A unit that is not in the view yet (client sharing off, or
  just joined) is refused with `dest` until it is.
- **Splice.** The port forwards' relay: data is acknowledged to its sender only once the other side's send buffer
  took it, at most 8 segments (11.7 KB) are queued toward the destination unacknowledged, and what waits is kept in
  PSRAM (1.10.1; in 1.10.0 a fast opener could run a whole window ahead and starve the HaLow link of internal RAM);
  a half-close is passed on; 30 s without data either way closes both sides (a signed upload's flash write
  on the destination, before its answer, must fit in that). The destination sees the via unit's address as the
  source, so the request inside must be signed (§3). lwIP has 16 TCP connections in all and a tunnelled one takes
  two: near that limit a new one is refused `memory`, and the via unit's own web server takes precedence (tunnel
  connections have the lowest lwIP priority, so a new web connection may end the oldest idle one).
- **Status.** `sys.mgmt.tunnel` = `{"leases","conns","refused","refused_by","bytes_in","bytes_out","opened","port",
  "list"}`: `leases` and `conns` are open now (`conns` counts connections in their handshake too), `refused` counts
  `ERR` answers since the boot and `refused_by` the same per code (`{"token","dest","busy","memory","connect"}`,
  1.10.1), `bytes_in` opener → destination, `bytes_out` back, `opened` connections spliced since
  the boot, `port` the listener's (0: none, the unit is unpaired), `list` one `{"from","expires_s","conns"}` per
  live lease.
- **Signed upload.** Checked when the file part starts: the canonical rules of §3 over the query arguments (a
  missing or upper-case `sha256`, or a `size` that is not a positive decimal number, is 400 `canonical` with a
  fresh, unsigned `X-HLR-Next`), the content type before `;` must be `multipart/form-data` (any case), then
  paired, kid, nonce and signature (401). A signed POST without a file part is 400 `canonical`. After the
  signature every answer is signed: 200 `{"ok":true,"msg":"firmware updated","reboot":true}` (the restart follows
  1.5 s later), 400 `image hash mismatch` (the length is not `size` or the hash not `sha256`; nothing was written
  to flash: the image is received into PSRAM, and a unit that cannot set `size` bytes of it aside answers 503
  `no room to receive the image (PSRAM)` before it reads the image), 400 for `confirm_s` outside 60-900 and for a
  `size` above the OTA partition, 400 without
  `X-Requested-With`, 403 for the Host check, 409 `fw_pending_verify` / `pending_confirm` / an online update
  running, 500 `update failed: …` (not an ESP32 image, another board's image, the image check). The nonce is
  consumed when the file part starts, so a slow upload is fine. The answer comes only after the whole body: a
  refused upload still sends all of it. `size`, `sha256` and `confirm_s` are read from the query only (a form field
  of the same name is ignored). The body must be complete within 15 minutes, with no gap over 30 s inside the image
  and 20 s elsewhere; otherwise the unit answers 400 (if the client is still there) and nothing is written.
- **Vectors.** `tests/mgmt_vectors.json` has an `uploads` section (two signed uploads of a 4096-byte test image,
  with and without `confirm_s`); `mgmt selftest` checks one of them on the unit.
- **`sys.remote_admin_from`.** A JSON list of strings `"a.b.c.d/n"` (n 0-32) or `"a.b.c.d"` (= `/32`); the host
  bits are dropped when it is saved (`"192.168.81.7/24"` reads back as `"192.168.81.0/24"`). More than 8 entries,
  a non-list or an entry that is not such a string is refused by the validator. A list in a POST replaces the
  saved one. LAN hosts, the USB host and signed requests are never limited by it.

## 13. What a host device gives its board (firmware 1.11)

For the device a board hangs on by USB, such as a SegAP board; each has its own flag in `sys.caps`.

**Position** (`caps.gps_set`): `POST /api/gps/position`, signed or Basic from a LAN host or the USB host (remote admin:
403), with `X-Requested-With`:

```json
{ "lat": 12.5, "lon": -45.25, "alt_m": 30, "acc_m": 8, "age_s": 3, "ttl_s": 120, "src": "segap" }
```

`lat` and `lon` are needed. `age_s` (default 0) is how old the position is now, `ttl_s` (1-86400, default 120) how long
the unit may use it from now on, `src` a name for the page (15 characters). `{"clear":true}` ends it. Answers
`{"ok":true}`, or 400 with the reason. It stays in RAM: no config change, no new `rev`, no restart, and it works without
a receiver and with GPS off. Send it again before `ttl_s` is over, e.g. every 30 s and after 20 m. The console has
`gps set <lat> <lon> [alt_m|-] [acc_m|-] [age_s]` (good for 120 s) and `gps clear`.

`gps.host` in `/api/status` and `/api/gps` is `{"lat","lon","alt_m","acc_m","age_s","src"}` (`alt_m` and `acc_m` may be
null) or null. `gps.fix`, `gps.lat` and `gps.lon` stay the unit's own receiver. The client list shares the unit's own
position while its fix is younger than 60 s, else the host's (with `ps`), else its own last one. A host must not take
`gps.host`, or a unit's position with `ps`, as its own position.

**Networks kept apart** (`caps.lan_isolate`): `isolate` in `eth.lan`, `wifi.lan`, `halow.lan` and `usb.lan` (default
false; needs a restart; also in `/api/status` `lans[]`). A packet from an isolated LAN goes on only when its destination is
outside the unit's other LANs, and nothing from those goes into it. Of the unit itself its devices get DHCP, DNS and ping,
not the web page, the API or the client sharing. Port forwards, tunnels and link probes into it work. At least one way to the
web UI must stay: another LAN, remote admin, or `usb.wan_admin` with `usb.mode` `wan`.

**Blocked devices** (`caps.wifi_blocked`, false on a XIAO): `wifi.blocked`, a list of at most 32 MAC addresses that replaces
the saved one. The access point disconnects such a device as soon as it has joined and takes none of its frames. A change of
this list (also together with `halow.ap_isolate`, `sys.auto_update`, `sys.update_hour`) applies without a restart.
