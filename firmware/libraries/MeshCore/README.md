# MeshCore (pruned)

The core of [MeshCore](https://github.com/meshcore-dev/MeshCore), used by HaLowRouter's optional
MeshCore repeater (`HaLowRouter/lora_mesh.cpp`, `lora.mode` = `meshcore`). MIT licence, see
`LICENSE` (upstream `license.txt`).

## Source

- Upstream: https://github.com/meshcore-dev/MeshCore
- Pinned commit: **a2921870ce519bc05db29e1a8aa6d717ba19624c** (2026-12-03, `main`)

## What was kept

From MeshCore, unchanged except for three include lines (marked `HaLowRouter: vendored path`):

- `src/`: `MeshCore.h`, `Dispatcher.*`, `Identity.*`, `Mesh.*`, `Packet.*`, `Utils.*`
- `src/helpers/`: `StaticPoolPacketManager.*`, `SimpleMeshTables.h`, `AdvertDataHelpers.*`, `UTF8Helpers.h`
- `src/ed25519/`: upstream `lib/ed25519` (orlp/ed25519, zlib licence, see `src/ed25519/license.txt`)

Not kept: the radio wrappers (HaLowRouter drives the LR2021 through its own RadioLib 8 copy, see
`HaLowRouter/lora_mesh.cpp`), the board variants, the example firmwares (repeater, companion, room
server), the bridges, the CLI and the file-system stores.

## Crypto

MeshCore's PlatformIO build pulls in [rweather/Crypto](https://github.com/rweather/arduinolibs)
(MIT licence, in each file's header). `src/rweather/` holds the files it uses, unchanged, from
arduinolibs commit `37a76b8` (2024-05-27): `Ed25519`, `Curve25519`, `BigNumberUtil`, `SHA256`,
`SHA512`, `Hash`, `Crypto` and `utility/`. Two files there are HaLowRouter shims, not rweather's:

- `AES.h`: the `AES128` class on mbedtls (rweather's ESP32 AES backend needs an ESP-IDF 4 API).
- `RNG.h` / `RNG.cpp`: `RNG.rand()` on the ESP32 hardware RNG (rweather's RNG keeps a seed in NVS).

## Updating

Copy the files listed above from a newer MeshCore commit, re-apply the three include lines, and check
that `HaLowRouter/lora_mesh.cpp` still compiles against `mesh::Radio` / `mesh::Mesh`.
