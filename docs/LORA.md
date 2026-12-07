# LoRa

A HaLowRouter can carry a LoRa radio beside its Wi-Fi HaLow radio:

| Board | Module | Chip | Notes |
|---|---|---|---|
| RC32 | **Waveshare Core2021-HF-M** | Semtech **LR2021** (850-930 MHz, up to 22 dBm, LoRa + FLRC) | Wiring in [SETUP.md](SETUP.md#lora-module-optional). |
| XIAO ESP32S3 | **Seeed Wio-SX1262 for XIAO** (B2B connector) | Semtech **SX1262** (LoRa only, up to 22 dBm) | Works only with **HaLow off** next to the Seeed HaLow module, see [XIAO: SX1262](#xiao-sx1262). |

Units with either chip talk to each other (ping, link on LoRa, MeshCore). The radio does one job at a
time, chosen with `lora.mode` (the **Job** setting on the LoRa page):

| Mode | Modem | What it does |
|---|---|---|
| `ping` (default) | LoRa | Detection and a range test between two units (`lora ping`, **Ping other units**). |
| `link` | FLRC or LoRa | A backup link between HaLowRouters: signed beacons with each unit's HaLow and uplink state, and signed commands (status, reboot, HaLow reconnect). Works when HaLow is down. |
| `meshcore` | LoRa | A [MeshCore](https://github.com/meshcore-dev/MeshCore) repeater, optionally bridged to the MeshCore radios of other HaLowRouters over the network. |

## Common parts

| Piece | Where |
|---|---|
| Driver | [RadioLib](https://github.com/jgromes/RadioLib) 8.0.0 (MIT), vendored in `firmware/libraries/RadioLib`. Its `LR2021` class (RC32) supports LoRa, GFSK, OOK, LR-FHSS and FLRC; its `SX1262` class (XIAO) LoRa, GFSK and LR-FHSS. The code above the radio uses RadioLib's common `PhysicalLayer` interface, so both chips run the same ping, link and MeshCore code. |
| Module | `firmware/HaLowRouter/lora.cpp` (radio, ping, link), `lora_mesh.cpp` (MeshCore). Off by default (`lora.enabled`). The chip follows the board (`caps.lora_chip`, `status.lora.chip`). |
| Bus | RC32: SPI3, shared with the Ethernet chip. The LoRa module has its own NSS. Every SPI user takes the `SPIClass` lock for each transaction. A W5100 cannot share the bus because it never releases MISO, so that combination is refused. XIAO: SPI2, the HaLow module's bus, see below. |
| Region | Follows `halow.region`. Out-of-band frequencies (the whole signal must fit in the band) and over-limit power are rejected. The 22 dBm limit of EU 869.40-869.65 MHz applies only when the whole signal is inside that sub-band. |
| Safety | The module is started about 3 s after boot, outside `setup()`. A missing module takes under a second to report (BUSY pulled up, so it stays high) and then shows as `not_found`. If the firmware crashes while the radio is starting, LoRa stays off for the next boot (an RTC no-init marker), so a bad module or driver cannot cause a boot loop. A stored LoRa setting that no longer validates turns LoRa off at boot and leaves every other setting alone. |

All LoRa settings apply at boot.

## Mode `ping`

A private packet format (`HLR` + version + type + 3-byte node id + sequence number + host name) on sync
word 0x12. A unit answers a ping after a random 20-170 ms wait; the pong reports the RSSI and SNR at
which the peer heard the ping. Meshtastic (0x2B) and LoRaWAN (0x34) use other sync words, so the chip
does not decode them; MeshCore also uses 0x12, so its packets count as "foreign" packets.

Defaults: SF9, 125 kHz, CR 4/5, 14 dBm, preamble 16. `lora.freq_khz: 0` picks the frequency: in
902-928 MHz the band edge farther from the configured HaLow channel (US channel 28: 902.162 MHz),
elsewhere a fixed default (EU/GB 869.525 MHz, IN 866, JP 922, KR 922.1).

## Mode `link`: backup link

`lora.link.modem` picks the modem: `flrc`, `lora`, or `auto` (FLRC on the LR2021, LoRa on the SX1262).
Every unit of one link must use the same modem, so a link with XIAO units sets `lora` on the RC32s too.

FLRC is the LR2021's fast long-range modem (260 kb/s to 2.6 Mb/s). It hears much less far than LoRa
(about -100 dBm sensitivity at 260 kb/s, against about -130 dBm for LoRa SF9), but at short range it is
fast and its packets take a few milliseconds: well suited to a management channel next to a HaLow
link. On LoRa the link uses the ping settings (`lora.sf`, `bw_khz`, `cr`, `sync_word`): a beacon takes
about 0.3 s at SF9 / 125 kHz, and a command round trip about 0.6 s. The waits for a poll answer and a
command reply grow with the air time.

What every unit does:

- **Beacons** every `lora.link.beacon_s` (10 s, +-10 % jitter), and 2 s after its own HaLow or uplink
  state changed. A beacon carries the host name, firmware version, HaLow role (base, remote, mesh),
  whether HaLow is up (a client: associated with an address; a BASE: its HaLow LAN is up), whether an
  uplink is up and which, the uptime, whether it accepts commands, and a fresh challenge.
- **Peer table** (8 units): the LoRa page lists every unit heard, with its HaLow and uplink state and
  signal. The log notes a new unit, a unit whose HaLow goes down or comes back, and a unit lost (no
  beacon for three of its intervals plus 5 s).
- **Commands** (`lora cmd <node id|name> <status|reboot|halow>`, the buttons on the LoRa page,
  `POST /api/lora/cmd peer=..&cmd=..`): `status` answers with a one-line state, `reboot` restarts the
  unit (cause `reboot`, 1.5 s after the reply), `halow` makes a HaLow client reassociate. `reboot` and
  `halow` need `lora.link.remote_cmds` (on by default) on the target.
- `lora ping` works in this mode too (on FLRC without SNR: FLRC does not report one).

Security:

- Every link packet ends in an 8-byte truncated HMAC-SHA256 under the link key: SHA-256 of a label and
  `lora.link.key`, or, when that is empty, of the HaLow SSID and password. Units on one HaLow network
  therefore find each other with no setup; an open HaLow network needs an explicit key. Packets with a
  wrong MAC are counted (`link.auth_fail`) and ignored.
- A beacon carries a random per-boot nonce and a counter; a recorded beacon is ignored once a newer one
  was heard from that unit.
- A command carries the target's latest challenge. The commander first polls the target (it answers
  with a beacon, at most once a second), then sends the command; the target accepts a challenge once
  and draws a new one, so a recorded command never runs twice. A stale challenge is answered with
  "stale challenge" and the commander retries once.

Settings: `lora.link.flrc_kbps` (260; 325, 520, 650, 1040, 1300, 2080, 2600), `lora.link.key`,
`lora.link.beacon_s` (5-600), `lora.link.remote_cmds`, plus `lora.freq_khz` (0 = auto: the 902-928 MHz
band edge away from HaLow, EU/GB 868.3 MHz) and `lora.tx_dbm`. Coding rate 1/2, preamble 32 bits.

Regulatory notes: in EU/GB only 260 and 325 kb/s (444 kHz) fit the 600 kHz 868.0-868.6 MHz sub-band
(14 dBm, 1 %). In the US/CA, the FCC 15.247 / RSS-247 digital-modulation rules (continuous use, up to
30 dBm) need a 6 dB bandwidth of at least 500 kHz: 520 kb/s or faster qualifies; 260 and 325 kb/s are
narrower, like a single-channel LoRa signal. Check your local rules.

Not built yet: an IP uplink over the link (`WAN_LORA` in `uplinks.cpp`: framing, ACK/retry,
fragmentation of 1500-byte packets into 255-byte frames, and a `netif` like `uplink_wrap.cpp`'s), and
the same protocol on LoRa for kilometre range.

## Mode `meshcore`: MeshCore repeater

`lora_mesh.cpp` runs MeshCore's own core (MIT, vendored and pruned in `firmware/libraries/MeshCore`:
packet format, Ed25519 identities, flood and direct routing, duplicate suppression, with the parts of
rweather/Crypto and orlp/ed25519 it needs) on a small `mesh::Radio` adapter for RadioLib 8's
`PhysicalLayer` (LR2021 or SX1262; IRQ bits through RadioLib's generic map). MeshCore's own LR2021 and
SX1262 wrappers target RadioLib 7's API, so they are not used.

What it does:

- **Repeats** flood and direct packets like a MeshCore repeater (flood limit 64 hops, MeshCore's
  random retransmit delays, listen-before-talk on a detected preamble or header).
- **Advertises** itself as a repeater named `lora.meshcore.name` (empty = the host name), 15 s after
  start and then every `lora.meshcore.advert_h` hours (12; 0 = only at start), so it shows in the
  MeshCore apps. **Send advert now** (`lora mesh advert`) floods one at once.
- **Lists the nodes heard** (24): name, type (companion, repeater, room, sensor), key prefix, hops,
  signal of a direct advert, whether it came over the bridge (`lora mesh neighbours`).
- **Bridges** (`lora.meshcore.bridge`, on by default): every packet it transmits on LoRa, and every new
  packet that comes over the bridge, goes in a UDP datagram (port 5357, `HLMC` + version + the raw
  MeshCore packet) to its HaLow gateway (on a HaLow client) and to every unit it heard a bridge datagram
  from in the last 10 minutes. Datagrams are accepted only from hosts in our LAN subnets or from our
  WAN gateway. Each packet crosses the bridge once per unit (a table of packet hashes), so a BASE relays
  between its remotes without loops. Two LoRa meshes out of radio range of each other become one,
  joined over HaLow. The bridge carries MeshCore packets as they are: they are already signed and
  end-to-end encrypted.

The node key (Ed25519) is made from the hardware RNG at the first start and kept in NVS (namespace
`meshcore`); it survives firmware updates and config changes. MeshCore timestamps adverts and nodes
ignore an advert older than one they have, so the clock never goes back: NTP time once the router has
it, else a floor kept in NVS (raised every 30 min) plus the uptime.

Radio settings: `lora.meshcore.freq_khz`, `bw_khz` (62.5, 125, 250, 500), `sf`, `cr`; 0 = the region's
preset, and every node of a mesh must use the same four values:

| Region | Preset | Frequency | BW | SF | CR |
|---|---|---|---|---|---|
| US, CA | MeshCore USA/Canada | 910.525 MHz | 62.5 kHz | 7 | 4/5 |
| EU, GB | MeshCore EU/UK (narrow) | 869.618 MHz | 62.5 kHz | 8 | 4/8 |
| AU | MeshCore Australia | 915.800 MHz | 250 kHz | 10 | 4/5 |
| NZ | MeshCore New Zealand | 917.375 MHz | 250 kHz | 11 | 4/5 |
| IN, JP, KR | none (a starting point only) | 866.000 / 922.000 / 922.100 MHz | 250 / 125 / 125 kHz | 10 | 4/5 |

These are the presets the MeshCore apps offered when this was written; local communities sometimes
use others. Sync word 0x12, preamble 32 symbols at SF7-8 and 16 above (as MeshCore does).

Not supported: logins and the repeater CLI from the MeshCore apps (settings come from the router's
config), room servers, and the companion role (a phone app using the RC32 as its radio over TCP). The
companion role is the natural next step: MeshCore's companion protocol over a TCP socket on the router.

## Coexistence with HaLow

In the 902-928 MHz regions (US, CA, AU, NZ), both radios use the same band. A HaLow channel is 1-8 MHz
wide, and a LoRa signal is 125-500 kHz wide.

- **Antennas.** The two radios sit a few centimetres apart. Even when they are on different
  frequencies, the transmitting radio can desensitize or block the other one's front end. The LR2021's
  blocking is good, but the MM6108 has no SAW filter. Put the antennas at least 30-50 cm apart, or use
  cross-polarized antennas (one vertical, one horizontal) when they must be close. Never run either
  radio without an antenna.
- **Frequency.** Keep LoRa out of the HaLow channel. Automatic mode does this from the configured
  channel. A HaLow client uses whatever channel its BASE picks, so set `halow.channel` on clients to
  match the BASE, or set `lora.freq_khz` by hand. In EU, HaLow uses 863-868 MHz and the LoRa default
  869.525 MHz is outside it.
- **MeshCore presets.** MeshCore's US/CA preset (910.525 MHz, 62.5 kHz) sits inside the HaLow band,
  and every node of a mesh must use it. The status shows `halow_overlap: true` (and the log a warning)
  when the radio frequency falls inside the configured HaLow channel: move the HaLow channel, not the
  MeshCore frequency.
- **Time.** If LoRa traffic becomes heavy, coordinate transmissions: hold LoRa transmissions while the
  HaLow TX queue is busy, or ask the HaLow side to hold off for the LoRa time on air (the memguard wrap
  on `mmwlan_tx_wait_until_ready` is a natural hook). Not done yet: a repeater on a quiet mesh, link
  beacons every 10 s (a few ms each) and pings do not need it.
- **Duty cycle.** EU 869.4-869.65 MHz allows 10 %, and the rest of 863-870 MHz 1 % or less. The ping
  is limited to 10 packets per command; link beacons use well under 0.1 %; the MeshCore repeater caps
  its own air time at 10 % in 869.4-869.65 MHz and 1 % elsewhere in EU/GB (50 % in other regions,
  MeshCore's default).

## Other protocols (not built)

Only one LoRa modem runs at a time, so each would be another `lora.mode`.

### Meshtastic compatibility: licence impact

[Meshtastic](https://github.com/meshtastic/firmware) firmware is **GPL-3.0**. Linking its code into
HaLowRouter would make the combined firmware GPL-3.0. That would require publishing the full source
of every binary, and the Heltec HaLow library and the Morse Micro BCF/firmware blobs this project
links are closed. Distributing such a combined binary is probably not possible at all.

Options:

- **Wire-compatible reimplementation.** Write our own code for the Meshtastic radio protocol, based on
  the documented format (LoRa presets, sync word 0x2B, the packet header, AES-CTR with the channel key,
  protobuf payloads; the `.proto` files are GPL-3.0 too, so we would write our own encoders or use the
  MIT nanopb runtime with our own message definitions). The protocol itself is not copyrighted, but the
  implementation must be written without copying firmware code. Start with a **gateway** that receives
  and decodes channel messages and position packets and serves them on the web UI or over MQTT. Full
  node behaviour (rebroadcast rules, NodeInfo, routing) comes later.
- **Separate radio.** Run stock Meshtastic on its own small board, connected over UART or TCP. The
  RC32 only relays its MQTT or serial API. This raises no licence questions but needs extra hardware.

Recommendation: the separate radio, or a receive-only gateway first. Never copy code from the
Meshtastic firmware.

### LoRaWAN class A node

RadioLib includes a LoRaWAN 1.1 / 1.0.4 stack (`LoRaWANNode`, class A, OTAA, US915/EU868/AU915/AS923
band plans) that works with `LR2021`. A node could report router health to The Things Network or a
ChirpStack server: uptime, uplink state, HaLow RSSI, client count. This works even while the IP
uplink is down, which is when it matters most.

Work needed:

- Persist the session (DevNonce, frame counters, keys) in NVS, as RadioLib's examples do with
  `getBufferSession`/`setBufferSession`, so a reboot does not need a new join.
- Pick the band plan from `halow.region` and the sub-band from config (US915 sub-band 2 for TTN).
- Keep uplinks rare: once per 15 min, within TTN's fair-use limit and EU duty cycle.
- The class A RX windows (1 s and 2 s after TX) stop the radio from listening for other traffic. The
  module serves one protocol at a time anyway.

Sync word 0x34 (public) is set by the LoRaWAN stack itself.

## XIAO: SX1262

The Seeed Wio-SX1262 for XIAO plugs into the XIAO ESP32S3's B2B connector. Its pins (Seeed schematic
"Wio-SX1262 for XIAO V1.0", Meshtastic's `seeed_xiao_s3` variant, confirmed on hardware with
`lora probe`): SCK 7, MISO 8, MOSI 9 (the same GPIOs as the HaLow module's D8/D9/D10), NSS 41, RESET 42,
BUSY 40, DIO1 39 (IRQ), RF switch RXEN 38, DIO2 drives the TX side of the switch, TCXO on DIO3 at 1.8 V.
These are the XIAO defaults of `lora.pins`.

The radio is a second device on SPI2, the bus the Morse HaLow driver sets up. The Morse driver holds
the bus for as long as its chip select is low, so the two take turns per transaction; with HaLow off
the LoRa code sets the bus up itself and holds the HaLow module deselected and in reset.

**Hardware limit:** once the HaLow driver has set it up, the MM6108 on the Seeed HaLow module keeps
driving MISO (GPIO8) even with its chip select high, so the SX1262 cannot be read while HaLow runs.
Measured with `lora diag` on a XIAO ESP32S3 Sense with the Seeed HaLow module on the headers and the
Wio-SX1262 on the B2B connector (2026-12-07):

| State | MISO idle, internal pull-down on | SX1262 version read |
|---|---|---|
| HaLow running, its chip select high | high | FF FF FF FF |
| MM6108 held in reset | low | `SX1261 V2D 2D02` |
| Reset released, not yet set up by the driver | low | `SX1261 V2D 2D02` |

So no pull-up holds the line, and the same SPI path reads the SX1262 as soon as the HaLow chip is quiet.
Two dummy bytes clocked with every chip select high did not make the MM6108 let go. The status says
`SX1262 not readable: the running HaLow module holds the shared MISO line`; with `halow.mode: off` the
SX1262 works fully. (Camera + HaLow builds on the XIAO Sense do not meet this: the camera uses the
parallel DVP bus and I2C, not SPI. The Sense board's SD card, which does use SPI on GPIO 7/8/9, would.)
A fix needs hardware: a series resistor (about 470 R to 1 k) in the HaLow module's MISO line, so the
SX1262 can pull the line against it (the HaLow SPI clock is 40 MHz: check that HaLow still works), or a
buffer gated by the HaLow chip select. The Elecrow HaLow module has not been tried.

`lora diag` (XIAO console, LoRa on) prints the table above for the unit (it resets the HaLow chip:
reboot afterwards). `lora probe` (XIAO console, LoRa and HaLow off) bit-bangs the SX1262 version read on GPIO 38-42 without
RadioLib or the SPI driver and prints what answers; reboot afterwards.

## Hardware test status

Verified on the bench (2026-12-07, units about 1 m apart):

- RC32 + RC32 (two LR2021), HaLow running on both: ping 5/5 both ways (about 640 ms, -35 to -40 dBm);
  FLRC link at 260 and 1300 kb/s with beacons, status and `halow` commands both ways; the link on
  the LoRa modem; wrong-key rejection; reboot over LoRa; MeshCore neighbours both ways. MeshCore
  bridge over HaLow (one unit a HaLow client of the other): with the two radios on different
  frequencies, so that nothing is heard over the air, each unit lists the other as a neighbour
  "via bridge".
- RC32 + XIAO with the XIAO's HaLow off: ping, LoRa link beacons and all three commands, wrong-key
  rejection, MeshCore advert exchange and forwarding.
- Setup retry: after a warm reboot the LR2021 sometimes rejects a setup command (-707); seen in 2 of
  about 50 boots before the retry; with it, 110 of 110 reboots came up ready (in the 50 where it was
  logged, no retry was needed, so the retry itself has not been seen to fire yet).

Still open:

- Ethernet (W5500) and LoRa on the same SPI bus with a W5500 fitted (the test RC32s have none; with
  Ethernet on and no chip, LoRa starts normally).
- FLRC range at 260 and 520 kb/s next to LoRa ping range on the same path.
- HaLow throughput while LoRa transmits on the same unit, with antennas a few cm apart and 50 cm apart
  (desense).
- Loop task stack with MeshCore running: `lora.meshcore.stack_free_b` in the status (an Ed25519
  signature check needs about 3 KB).
- How much internal RAM RadioLib, MeshCore and the module objects use (`mem.int_min` before and after
  enabling LoRa).
