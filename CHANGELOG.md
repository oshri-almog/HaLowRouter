# Changelog

## v1.11.0 (2027-01-01)

For boards on the USB port of a SegAP device (ESP32-P4), and useful without one. `sys.caps` names each part, so that the
other side knows what a board can do. And a fix for every router: direct connections through its NAT.

### Fixed
- **Devices behind a router could not make direct connections** (Tailscale, WireGuard meshes, WebRTC calls, games). The NAT of
  the ESP32's network library remembers one destination for each UDP socket of a device, the last one: a device that asked 27
  STUN servers at once out of one socket got 1 answer through a HaLowRouter, and 27 any other way (now 27 of 27, tested
  through two routers and the HaLow link between them). It also forgot a UDP
  connection after 2 seconds of silence, often gave it another outer port, and dropped packets from ports below 1024
  (the time service of Windows, for example). UDP now has a NAT of its own:
  - A device's socket has one outer port for all destinations and on every uplink, the same number as inside when it is free.
    It is never a port that the router listens on itself or that a port forward uses.
  - Up to 128 hosts at once for each socket, 2048 in all, for 512 sockets. A connection is kept for 5 minutes without traffic,
    a DNS question for 30 seconds. When the table is full, the device that holds the most loses its oldest one, so a device that
    opens hundreds of sockets does not cut off the others.
  - An outside host gets in only after the device has sent something to its address. New: it may then answer from another port,
    which a peer behind a strict NAT needs.
  - The table takes 64 KB of PSRAM, from the first such packet on. TCP, ping and the port forwards work as before. Status
    `udpnat`.
- **A device could open a port of a device in another LAN to the Internet**, by sending a packet with that device's address as
  its source: the NAT made the way back for the address that the packet named. So a guest on a LAN that is kept apart could
  let a server outside in to a device of the home LAN. From a LAN with NAT on, the router now takes only packets whose
  source address belongs to that LAN, for UDP, TCP and ping (status `udpnat.drop_source`). A LAN with NAT off is as before.

### Added
- **The position from the host** (`caps.gps_set`). The device a board hangs on sends where it is: `POST /api/gps/position`, or
  `gps set <lat> <lon>` on the console. The board shows it (overview, Location page, display) and shares it with the client list
  while it has no GPS fix of its own. It works without a receiver and with GPS off, is kept in RAM only, needs no restart, and is
  forgotten after the time the sender gave (2 minutes by default). It never shows as the board's own GPS: status `gps.host`
  beside `gps.fix`, `gps.lat` and `gps.lon`, and `"ps":1` in the client list.
- **Keep apart**, a switch in every LAN's settings (`*.lan.isolate`, `caps.lan_isolate`), for guests and cameras: the LAN's devices
  reach the uplink, but not the router's other LANs (nor those them), and of the router only DHCP, DNS and ping, so not its page.
  Port forwards into it still work. Devices of the same LAN still reach each other. The last way to the web page can't be closed
  with it: such settings are refused.
- **Blocked devices** on the 2.4 GHz access point (`wifi.blocked`, `caps.wifi_blocked`): up to 32 MAC addresses. Applies at once,
  without a restart; a blocked device that is connected is disconnected.

## v1.10.2 (2027-01-01)

### Fixed
- **A HaLow station on an RC32 stood still for more than 4 minutes, again and again, while it carried traffic** (bench: a station
  giving an ESP32-P4 board internet over USB, every 5 to 10 minutes). Two faults, one behind the other:
  - **802.11 power save was on for stations.** Heltec's library switches it off for an access point and a mesh, this firmware's own
    station start did not. The radio chip slept between frames and at some point did not wake up any more. It is off now, as it always
    was on the Morse builds (XIAO).
  - **With a dead chip the unit hung.** The link check noticed after 40 s and re-associated, and that driver call never returned: the
    loop and the whole network stack stood still with it, USB and the web page included, until the loop watchdog restarted the unit
    after 180 s. Now the driver checks a station's chip every 15 s (its default is 90 s) and starts a dead one again; when that fails,
    the unit restarts, and it does so too when a driver call has not returned after 20 s: back on HaLow in 20 to 30 s, tried by
    resetting the chip on purpose. The BASE selector's crash guard counts such a restart.
- **A unit moved from the USB uplink to another one took the USB link's fixed address along**, and never got online on HaLow, Wi-Fi or
  Ethernet, also when it had no uplink in between. The USB uplink's address belongs to that link: the other uplink keeps its own
  block (DHCP unless set).

### Added
- **The HaLow driver's error messages are in the log** (`halow driver: E ... Failed to write page`), also those of the last moments
  before a restart. They went to a serial port nobody reads while USB networking is on. Repeated ones are counted.
- `mem.halow_chip_restarts` in the status: how often the driver has started its chip again without a restart of the unit.
- Console `halowtest chip` and `halowtest chip restart`: the radio chip is reset without telling the driver, for testing both ways back.

## v1.10.1 (2026-12-23)

### Fixed
- **A firmware upload through a management tunnel died after about 100 KB** (1.10.0, bench: the server's image to the
  AP through the station on a router's USB). The via unit's relay let the fast side (USB) run a whole TCP window ahead
  of the slow one (HaLow), and two things then ate its internal RAM: the received USB frames, which stayed in their
  driver buffers (internal RAM) while they waited, about 64 KB of them; and up to a whole 64 KB send buffer pushed into
  the HaLow driver at once, every segment a packet in internal RAM until it is on the air. Free internal RAM fell under
  the HaLow RAM guard's floor (34 KB seen), bulk HaLow frames were dropped, lwIP's retransmission timer backed off past
  the relay's 30 s idle timeout and the connection was cut. Now what waits in the relay is copied to PSRAM, and at
  most 8 segments (11.7 KB) are queued toward the far side unacknowledged. The port forwards use the same relay and
  get the same fix toward their LAN host (an AP forwarding to a HaLow station had the same weakness). A host test
  (`tests/host`) runs the relay on a fake lwIP: 2.8 MB from a fast side to a slow, lossy-when-overfilled link get
  through in order; 1.10.0's relay in the same model is cut by the idle timeout.

- **An AP sat under the HaLow RAM guard's floor and dropped HaLow traffic** (1.10.0, bench: an RC32 HaLow AP with
  three stations and the Wi-Fi AP and client on, `mem.int_free` 47 KB under the 48 KB bulk floor, the stations' status
  reads timing out now and then). 1.10.0 had taken about 5.6 KB more internal RAM than 1.9 (the loop watchdog's task
  and stack, the tunnel tables), on units that were already close. 1.10.1 gives back about 19 KB: the loop watchdog
  runs from the esp_timer task, the tunnel tables are made in PSRAM on the first listen or lease, and the port-forward
  tables (only with rules), the DNS proxy's buffers, the client registry and the `<name>.lan` tables moved to PSRAM
  too (static internal RAM 116.3 KB to 100.7 KB on the RC32 build). The tunnel's 500 ms sweep runs only while a lease
  or a connection exists.
- **A unit forwarding a fast host's traffic into HaLow could run out of internal RAM and restart** (bench: the station
  on a router's USB, a routed 2.8 MB upload to a station behind the AP, a restart with no recorded cause). Every frame
  from the USB host was copied into internal RAM, and while the tcpip thread waited on the slower HaLow link up to 64
  of them queued in its mailbox, close to 100 KB. USB frames now go to PSRAM.
- **Restarts nobody recorded are named.** An assert in the HaLow driver (MMOSAL) restarts through `esp_restart()`, which
  left `sys.last_restart` at `"software"` with nothing else. Now it records `halow_assert` with the driver's `fileid`
  and `line`, and any other unrecorded `esp_restart()` records `"software"` with the `task` that called it and
  `uptime_s`. The BASE selector's crash guard counts both as crashes, as before.

### Added
- `sys.mgmt.tunnel.refused_by`: the refusals counted per `HLRT1 ERR` code (`token`, `dest`, `busy`, `memory`,
  `connect`).
- **The last log lines survive a restart.** The log's last 1.5 KB is also kept in RTC memory, which a software restart,
  a panic or a watchdog reset keep (not a power-on): the next boot starts its log with "log: the last lines before
  this restart", then those lines. The loop watchdog, the HaLow assert record and an unrecorded restart add a line
  there too.

## v1.10.0 (2026-12-23)

Phase 2 of signed management ([docs/MGMT.md §12](docs/MGMT.md)).

### Added
- **Management tunnels** (`sys.caps.mgmt.tunnel`). The unit on an agent's USB (a SegAP phone or router) opens TCP
  connections to other units for the management server, for units the agent cannot reach by address (a NAT'd HaLow
  LAN, an RC32 with other uplinks or that is a mesh gateway, an RC32 that is itself a station managing the unit
  above it). A signed `POST /api/mgmt/tunnel` gives the caller's address a lease (port, token, 60-600 s); the agent
  connects to that port, sends `HLRT1 <token> <dest-ip> 80`, and after `HLRT1 OK` the unit splices the bytes with
  the port forwards' relay (backpressure, 30 s idle timeout), or answers `HLRT1 ERR token|dest|busy|memory|connect`.
  Destinations: port 80 of the units in its clients tree and of its HaLow uplink's gateway only. One lease per
  address, 2 at once, 4 connections per lease, 8 in all; refused below the HaLow RAM guard's floor.
  `POST /api/mgmt/tunnel/close` (signed: the caller's lease; LAN admin: every lease). Counters in
  `sys.mgmt.tunnel`; the Management card lists the leases and has **Close tunnels**; console `mgmt tunnel [close]`.
- **Signed firmware upload** (`sys.caps.mgmt.ota`): `POST /api/ota?size=&sha256=[&confirm_s=]` signed by the
  management server, the image as multipart file; the unit hashes the image as it arrives and switches images only
  if its length and SHA-256 are the signed ones (else 400 `image hash mismatch`, nothing written). The reply is
  signed; the image then boots on trial as in 1.9. The shared vectors gain an `uploads` section.
- **`sys.boot`** in `/api/status`: the boot id of `GET /api/mgmt`, so a signed status read notices a restart.
- **`sys.remote_admin_from`**: up to 8 CIDRs that remote admin is limited to (empty: everywhere, as before).
  System → Remote administration → *Only from*.

### Fixed
- **A multipart request that stopped half-way froze the web server and the console** (pre-existing, from the core's
  WebServer): a client that sent a `multipart/form-data` request's headers and first boundary, then closed or went
  silent, kept the web server's parser waiting for good, also before any login; and a form that did not complete
  left its fields for the next request to find. The web server is now a vendored copy
  (`firmware/libraries/HLR_WebServer`) whose parser checks the connection, a 20 s stall limit and a deadline for the
  whole body, answers 400 and keeps nothing; bodies that are not forms are limited to 256 KB.
- **A unit whose loop task got stuck stayed half alive.** It still routed and answered ping, but its web API and
  console were dead until a power cycle (seen on an RC32 HaLow station with no AP to join, about 3 minutes after a
  boot). A loop watchdog now restarts it after 180 s, with `sys.last_restart` cause `loop_stuck` and `where`, the
  module it was stuck in.

### Changed
- The port forwards' TCP relay moved to `tcprelay.cpp` (unchanged, shared with the tunnels).

## v1.9.0 (2026-12-23)

### Added
- **Signed management** ([docs/MGMT.md](docs/MGMT.md), api 1). A unit paired with the SegAP management server
  takes requests signed with its own key from any address (over HaLow through the AP above it, through a phone,
  over USB) without remote admin: HMAC-SHA256 over a canonical form of the request, bound to a single-use nonce the
  unit issued (`GET /api/mgmt`, open), and every reply signed too. Pairing is an X25519 exchange
  (`POST /api/mgmt/pair`): from the LAN with the admin login, on the console (`mgmt pair`), re-keyed by a signed
  request, or from the uplink side with the admin login within 30 minutes of a boot while the unit is unpaired and
  neither the admin password nor the HaLow credentials are the factory ones (`sys.mgmt_parent_pair`, on by
  default; the LAN can open a new window; only over the HaLow uplink). The key lives in its own flash records, never in NVS or the config,
  and a factory reset erases it. Secret fields can be sent AES-256-GCM encrypted. `mgmt selftest` checks the
  firmware against the shared test vectors (`firmware/tests/mgmt_vectors.json`).
- **Safe config changes.** `rev` (an id of the saved config) in `GET /api/config` and `/api/status`;
  `POST /api/config?if_rev=` answers 409 when the config moved; `?saved=1`; a POST while a restart is pending
  merges onto the saved config; `POST /api/config/check` validates without saving; a save that would not fit in
  NVS is refused before anything is written. **Commit-confirm:** `?confirm_s=60..900` keeps the previous config,
  and unless `POST /api/config/confirm?rev=` arrives in time (or after 3 boots without it) the unit goes back to it
  by itself; `POST /api/config/revert`; `sys.config_pending`; the web UI asks **Keep these settings?**.
- **Firmware on trial.** A new image is kept only after 60 s healthy (uplink up, AP serving) and, when asked
  for, a `POST /api/fwup/confirm`; otherwise it rolls back to the previous image by itself (restart cause
  `fw_rollback`). `POST /api/fwup/install` takes `force=1` and `confirm_s` for signed and LAN callers (reinstall
  or downgrade), a web upload takes `confirm_s`. `GET /api/fwup` adds `pending_verify` and `remaining_s`.
- **Status:** `sys.caps.mgmt`, `sys.mgmt`, `sys.config_pending`, `sys.restart_pending`, `sys.rev`,
  `sys.halow_default_creds`; restart causes `config_revert` and `fw_rollback`. The client-sharing record carries
  the factory MAC (`fm`), the management state (`mg`) and the last GPS position (`lat`, `lon`, `fix_s`);
  `/api/clients` units show them.
- **Web UI:** System → **Management server** card (paired, key id, pairing window, unpair); open-network boxes for
  the HaLow and Wi-Fi APs; the new-firmware-on-trial banner.
- **Console:** `config export` (the config with its secrets), `mgmt ...`, `update confirm`.
- Failed Basic logins are blocked per address: 5 in a row block it for 30 s, doubling up to 15 min (429); a
  good login clears it.

### Changed
- **Saved passwords are never shown.** `GET /api/config`, the web UI and the console's `config` return `""` for
  every secret (admin, HaLow, Wi-Fi AP, Wi-Fi client, LoRa link key) with `*_set` flags; `""` in a POST keeps the
  saved value. An open network is now explicit: `halow.open` / `wifi.ap_open` true (an empty password no longer
  means open in a POST), `wifi.sta_open` for an open Wi-Fi uplink network, and `lora.link.key_clear` true puts the
  LoRa link key back to "derived from the HaLow network". A backup from
  `?export=1` still has everything and restores as before; a backup of an open network from an older version
  restores with its password kept (tick *Open network* afterwards). Tools that read passwords from the console
  use `config export`.
- `?export=1` (the config with its secrets) is refused to callers admitted only by remote admin.
- While a config change waits for its confirm or new firmware is on trial, config changes and firmware
  installs are refused (409 `pending_confirm` / `fw_pending_verify`).

## v1.8.1 (2026-12-21)

### Added
- **Router details on the network map.** Every router box on Clients & Leases now shows icons of its enabled
  interfaces with their role (HaLow AP / STA / mesh gate / mesh point, Wi-Fi AP / STA / AP+STA, Ethernet and USB LAN or
  WAN; faded and struck through while down), its battery level, GPS state and uptime, with a tooltip spelling them out.
  The routers share these over the client-list protocol (new optional unit fields `if`, `bt`, `gp`, `gs`, `up`; older
  units ignore them and are drawn as before), and `/api/clients` units gain `ifs`, `battery`, `gps` and `uptime_s`.

### Changed
- **Default names follow the hardware.** A factory-reset unit is now named `rc32-xxxx`, `xiao-xxxx` or
  `xiao-elecrow-xxxx` (the last two bytes of its MAC) instead of `halow-router-xxxx` / `halow-xiao-xxxx`. Units that
  have saved their settings keep their name; a unit still on factory settings takes the new name after the
  update (its `.local` and `.lan` names change with it).

## v1.8.0 (2026-12-20)

### Fixed
- **Fragmented IPv4 packets did not pass through the router.** The prebuilt ESP-IDF network stack
  has no IP reassembly, so every fragment addressed to the router was dropped and NAT could not
  translate fragments (only the first one carries the ports): UDP datagrams larger than one frame
  and big pings failed on every LAN and through HaLow hops (seen on Ethernet and USB LANs and HaLow paths). Fragments
  are now reassembled before the stack sees them (up to 16 KB per datagram, 4 at a time, 5 s to
  complete), then NAT handles the whole datagram and it is fragmented again on the way out. Status
  has a new `ipfrag` object (fragments, reassembled, drops by cause). Every router on the path needs
  this version.

### Hardware
- **The W5500 Ethernet hat PCB (v1.0) is built, tested and working** on three RC32s. JLCPCB assembly files
  for its SMD parts are in `hardware/fab/jlc/`. Bridge JP1 (pads 1–2) before use, or the module is unpowered.

### Added
- **Status and API additions:** `traffic` (bytes since boot and rates in bytes per second, per interface) and `cpu` (load per core) in
  `/api/status`, `sys.caps.display`, and the endpoints `GET /api/display/items` and `POST /api/display`
  (`{"cmd": "next" | "page N" | "test" | "wake" | "sleep"}`).
- **RS-T108 TFT display** (Heltec 1.08" 128×220, NV3001B) on the RC32 header: router status on
  configurable pages (by default overview, HaLow, clients, traffic, network), BOOT button turns pages, optional sleep
  timer; web UI **Display** page, console `display`, status `display` object. Off by default; needs
  Ethernet and LoRa off (it shares their header pins and SPI bus). Drawing pauses while free internal
  RAM is under 60 KB and starts 60 s after boot, so it never competes with the HaLow data path.
  Per-interface traffic counters and a CPU-load estimate feed its pages. See SETUP.md → TFT display.
- **Ethernet link speed** (`eth.speed`: `auto`, `100` or `10`; web UI: Ethernet → Hardware → Link
  speed). A forced speed turns auto-negotiation off and uses half duplex, which is what an
  auto-negotiating partner picks; 10 Mbit/s needs less power and copes with poorer cables. W5500 only.

### Known issues
- A HaLow AP with many stations runs short of internal RAM under load: every associated station costs the AP
  several KB (about 5.5 KB when a sixth joined), and with six stations and heavy downloads it drops HaLow frames
  (`mem.halow_tx_dropped_lowmem`). With the AP's 2.4 GHz Wi-Fi off it had about 72-80 KB free against 46-51 KB
  with it on. Details in the test report.
- Updating such a busy AP over HaLow can fail (the upload drops while its RAM is low); update it over USB or
  its Wi-Fi/Ethernet uplink instead.

## v1.7.1 (2026-12-17)

### Fixed
- **A HaLow client could stay disconnected until restarted by hand.** After about 1 BASE restart in
  23, an RC32 station stayed unassociated for 5 to 20+ minutes on the 6-unit v1.7.0 bench, sometimes
  until restarted by hand: once the station is enabled its reconnects are left to the HaLow driver,
  and nothing in the firmware acted when those stopped. A HaLow client without its link for 3 minutes
  is now re-associated, then every 10 minutes (every 30 after 3 tries; Heltec HaLow backend only,
  since on the Seeed XIAO HaLow module a re-association's scan burst resets the board). Not associated
  for 10 minutes with no other uplink healthy meanwhile, the unit restarts (`sys.last_restart` cause
  `halow_down`), at most 3 times in a row until the link is up, and only if the station has had its
  link (remembered across restarts, forgotten at power-on and after a config save or factory reset): a
  unit with no BASE in range, factory settings included, is never restarted by this. New status keys
  `halow.wd.down_s`, `down_reassocs` and `down_restarts`, and the console test command
  `halowtest stall` (Heltec HaLow backend only). Not used while the BASE selector runs
  (`halow.bases`), which re-associates on its own.

## v1.7.0 (2026-12-09)

### Added
- **Link status on the Clients map**: each link shows its ping time and, for wireless links, the
  signal from both ends, written "remote/AP": `-61/-58 dBm` is how the remote router hears its AP,
  then how the AP hears the remote; `—` stands for a side that is not known, and an end device shows
  the one value its router measures. Loss is shown next to the ping time, weak or lossy links are
  coloured, and a link that gets no reply is dashed (many devices simply don't answer pings). The
  device table has new *Signal (both sides)* and *Ping* columns, hidden with older firmware. Values
  update in place every 4 s, so tooltips and focus stay put.
- **Link probing** (`linkprobe.cpp`): while someone watches (`GET /api/clients?watch=1`, sent by the
  Clients page and SegAP's network map; 60 s per request), each unit pings its live local devices,
  child routers and USB host included, and its uplink gateway: one 16-byte echo every 5 s per target,
  at most 10 a second, nothing while a HaLow scan has the station off channel. Results are the latest
  RTT and the loss over the last 8 echoes and expire after 30 s. The watch is passed to the other units
  over the clients-sharing protocol, so the whole network measures while one viewer looks. A unit that
  is never watched sends nothing and allocates nothing.
- `/api/clients`: units gain `up_rssi` (the unit's own reading of its parent: HaLow station, mesh
  point when the gateway is a direct peer, Wi-Fi client), `up_rtt_ms`, `up_loss` and `up_age_s`;
  devices gain `rtt_ms` and `loss`. `null` is unknown.
- Clients-sharing protocol (UDP 5356): optional unit keys `lr`, `lt`, `ll`, `lg`, two optional trailing
  device elements (RTT, loss) and an optional header key `w` (watch seconds left). `"v"` stays 1, and
  1.5/1.6 units ignore all of it; link values reach a viewer only along units that run this firmware.

## v1.6.0 (2026-12-08)

> **Downgrading to 1.5.x:** firmware up to 1.5.x refuses a config that names `usb` under `wan`, and
> its boot repair then deletes the port forwards, Ethernet and every LAN and WAN address. With
> `usb.mode` still `wan` it goes further: back to factory settings, keeping only the HaLow radio
> settings, the Wi-Fi AP name and password and the admin login. A unit that never used the USB uplink
> saves no such entry and loads on 1.5.x as it is. On a unit that did (SegAP's
> *Phone is the router* included), first set `usb.mode` to `off` or `lan`, put `usb` last in
> `wan.order` and reset `wan.ifs.usb` to the factory block (the console command is in the firmware
> README's [USB uplink](firmware/README.md#usb-uplink-phone-as-the-router) section), then check that
> `config` no longer names `usb` under `wan`. The new `gps`, `battery` and `usb.wan_admin` settings
> are ignored by 1.5.x.

### Added
- **USB uplink (RC32, Heltec backend)**: `usb.mode = "wan"` (*Uplink (WAN)* on Network → USB network)
  makes the USB host the unit's router, for example an Android phone running
  [SegAP](https://github.com/oshri-almog/SegAP/wiki/RC32-HaLow-boards-on-USB). USB is a fourth uplink (`usb` in
  `wan.order`, last by default; `wan.ifs.usb` with a static address or a DHCP client) with health
  probes, failover, **Use now** and `uplink fault usb`. With `usb.wan_admin` (on by default) the USB
  host itself may open the web UI at the unit's USB address without remote admin: only connections
  to the USB uplink address from the uplink's gateway. The host side of the link gets a locally
  administered MAC, so Linux and Android name it `usbN` and Android's Ethernet service leaves it to
  the app. The uplink watchdog pauses while USB is the only uplink in use. The XIAO and the RC32
  Morse build refuse the mode ("USB uplink needs the Heltec HaLow backend"). `/api/status` has
  `sys.caps.usb_modes` (the modes a build accepts), `sys.mac`, `sys.default_pass` and, in `wan` mode,
  the uplink's `usb.ip`, `mask`, `gw`, `dhcp` and `wan_admin`. Everything about the USB port, both
  modes, the console and power: [docs/USB.md](https://github.com/oshri-almog/HaLowRouter/wiki/USB-network).
- **Location (GPS)**: an optional GPS / GNSS receiver that sends NMEA over a serial line, such as
  the Heltec GPS hat on the RC32 header. On by default on the RC32 with the hat's pins (NMEA on GPIO 44,
  power switch GPIO 45); the bit rate is measured. With `gps.pins.rx` -1 the free header pins are
  watched for serial traffic instead. The Overview has a Location card (fix, position with a map link,
  altitude, satellites, antenna, GPS time), and a new Location page has the details, the last NMEA
  sentences and the settings. GPS time sets the clock while NTP has not (`gps.set_clock`), so a
  network with no internet still gets the right time. Also in `status.gps`, `GET /api/gps` and the
  serial `gps [probe|raw|diag]`. Off on the XIAO (Seeed's L76K module on D6/D7 works when turned on).
- **Battery status**: the RC32's VBAT (the GPS hat's battery port) is measured on GPIO 7 through its
  4.9 divider, switched by GPIO 15. The Overview has a Battery card with the voltage and an estimated
  LiPo charge, and a warning is logged below about 10 %. Set on System → Battery (`battery.pin`,
  `divider`, `ctrl_pin`); also in `status.battery` and the serial `battery [scan]`.
- **Web flasher restores a lost RC32 HaLow license**: before writing, it reads the board's license
  area (0x7D0000). When that is blank, it looks the license up on Heltec's license site by the board's
  chip ID (from its MAC address) and writes it with the firmware. A license already on the board is
  never touched. If Heltec has none, or the site can't be reached, the install goes ahead and the page
  says how to enter the license by hand.

### Fixed
- **Web flasher erased the whole chip** on every install, deleting an RC32's Heltec HaLow license
  (the board then stops at "Please provide a correct license!"): ESP Web Tools erases a board without
  Improv Serial when the manifest has `new_install_prompt_erase: false`, the setting the page used to
  mean "never erase". The page now loads ESP Web Tools' install dialog up front and makes it never
  erase; if that cannot be applied, the manifests ask (erase unticked) instead of erasing. The
  setup guide's troubleshooting table shows how to write a lost license back.
- **Boot loop with Wi-Fi and Ethernet both off** (RC32, Heltec backend): only Wi-Fi and Ethernet set
  up esp_netif, so with both off a USB network adapter, or mDNS a few seconds after boot, hit an
  assert and the unit restarted every few seconds; with USB on, it ended in USB safe mode. Seen with a
  USB uplink after turning Wi-Fi off. esp_netif is now set up on every boot.

## v1.5.0 (2026-12-07)

### Added

- **Optional LoRa module (RC32):** a Waveshare Core2021-HF-M (Semtech LR2021, 850-930 MHz) on the
  SPI3 bus next to the Ethernet chip, through the vendored RadioLib 8.0.0. It is off by default
  (`lora.enabled`), and its pins, frequency, power, SF, bandwidth and coding rate can be configured. The
  band and power limit follow the HaLow region. In 902-928 MHz the automatic frequency is the band edge
  farther from the HaLow channel. The status JSON has a `lora` object (detected, frequency, packet
  counts, last RSSI/SNR) and `caps.lora`. The web UI has a LoRa page and an Overview card. Two units can
  test the link with `lora ping` on the serial console or `GET /api/lora/ping`. A missing module shows
  as "not found" without delaying the boot. A crash while the radio starts keeps LoRa off for one boot.
  The radio's setup is retried up to three times: after a warm reboot the LR2021 now and then rejects a
  setup command (RadioLib -707), and a second attempt starts it.
  A W5100 cannot share the bus, so that combination is refused. Wiring: docs/SETUP.md; how it works:
  docs/LORA.md.
- **LoRa jobs** (`lora.mode`): besides the range test (`ping`), an **FLRC backup link** (`link`) and a
  **MeshCore repeater** (`meshcore`).
  - Backup link: every unit beacons its HaLow role, HaLow and uplink state over FLRC; the LoRa page lists
    the other units and can ask one for its status, make it reconnect HaLow or reboot it (`lora cmd`,
    `POST /api/lora/cmd`). Packets are signed (HMAC-SHA256) with `lora.link.key`, or a key derived from
    the HaLow SSID and password; commands use a one-time challenge, so a recorded command cannot run
    again. `lora.link.remote_cmds` turns commands off on a unit.
  - MeshCore: MeshCore's core (MIT, vendored in `firmware/libraries/MeshCore`) on the LR2021, with the
    region's MeshCore preset by default. It repeats packets, advertises itself under the host name,
    lists the nodes it hears, and with `lora.meshcore.bridge` carries MeshCore packets between the
    MeshCore radios of several units over the network (UDP 5357). The node key is kept in NVS. In EU/GB
    it caps its air time at the duty cycle of the sub-band.
- **LoRa on the XIAO:** a Seeed Wio-SX1262 for XIAO (Semtech SX1262) on the XIAO ESP32S3's B2B
  connector, with the same three jobs; the defaults of `lora.pins` match the board. The SX1262 shares
  the HaLow module's SPI bus, and a running Seeed HaLow module holds MISO, so on that combination LoRa
  works only with HaLow off (the status names the cause). The link can run on LoRa
  (`lora.link.modem`: `auto` = FLRC on the LR2021, LoRa on the SX1262), so RC32 and XIAO units share a
  link. New: `caps.lora_chip`, `lora.pins.rxen`, XIAO console `lora probe` (finds the SX1262 by
  bit-banging, without the SPI driver) and `lora diag` (shows whether the HaLow module holds MISO).

## v1.4.0 (2026-12-06)

### Added
- **Online firmware update.** **Backup & Firmware → Firmware upgrade** shows the installed version
  and the newest stable release of the GitHub project, and **Install** downloads the image for this
  board (`HaLowRouter-vX.Y.Z.bin` on an RC32, `HaLowRouter-xiao-vX.Y.Z.bin` /
  `HaLowRouter-xiao-elecrow-vX.Y.Z.bin` on a XIAO, chosen from the image's board tag), writes it with
  the upload's checks (an image for another board is refused) and restarts. Settings are kept. The
  download goes over HTTPS (the ESP-IDF certificate bundle) into PSRAM; a unit without internet shows
  why the check failed and nothing else changes. API: `GET /api/fwup`, `POST /api/fwup/check`,
  `POST /api/fwup/install?version=X.Y.Z`; serial `update [check | install X.Y.Z [force]]`.
- **Automatic updates to stable releases** (`sys.auto_update`, off by default). Once a day, at a
  random minute in the hour `sys.update_hour` (0-23, default 4, local time; needs the NTP clock), the
  unit installs a newer stable release (never a pre-release or draft) and restarts. A failed check is
  retried twice, 15 min apart; a version that did not come up after an automatic update is not
  installed automatically again. Both settings apply without a restart.

## v1.3.0 (2026-12-06)

> **Downgrading to 1.2.x:** first reduce the unit to one uplink (set the other interfaces back to
> LAN, AP or off) and set every mesh gateway number to 0. 1.2 cannot read several uplinks: it turns
> Ethernet off and may give the remaining uplink the primary uplink's static address. A remote
> with a BASE list joins any AP with the same SSID again on 1.2.

### Added
- **Several uplinks on one unit** (RC32, Heltec backend). A unit can use Ethernet WAN, a 2.4 GHz
  Wi-Fi client and a HaLow client as uplinks at the same time and fails over between them on
  **Network → WAN / Uplinks**: one addressing block per uplink (`wan.ifs`), a priority order
  (`wan.order`, default Ethernet, HaLow, Wi-Fi), gateway and internet probes per uplink
  (`wan.inet_probe` *Automatic* = on with two or more uplinks; `wan.probe` hosts, default 1.1.1.1 and
  8.8.8.8; `probe_s` 5 s, `fail_n` / `ok_n` 3 rounds), failback after `wan.failback_s` (default 60 s,
  0 = never) and a hot or cold Wi-Fi standby (`wan.wifi_standby`). **Use now** pins an uplink until a
  restart (`POST /api/uplink/use?iface=eth|halow|wifi|auto`, serial `uplink`). The default route and
  the DNS servers follow the active uplink; several uplinks need the DNS proxy. Status:
  `wan.multi`, `uplinks[]`, `routing`. The legacy `wan` block mirrors the primary uplink for older
  tools. The Morse builds (RC32 Morse backend, XIAO) keep one uplink. New Quick Setup preset
  **Remote with Wi-Fi backup** (HaLow client uplink, 2.4 GHz client as backup).
- **Several BASEs with failover for a remote** (every build). A HaLow client can list up to 4 BASE
  stations of the same network by BSSID, with names (**Wi-Fi HaLow → Several BASEs**:
  `halow.bases`, `halow.base_names`). It stays pinned to one BASE and moves to the next when its
  BASE loses the link, the address, the gateway or (with the internet probe on) the internet for
  `halow.fail_s` (default 40 s), without a restart. Bad BASEs are blacklisted for a while (longer
  after repeated failures), a flap limiter prevents ping-pong, **Use listed BASEs only**
  (`halow.bases_only`) never joins another AP with the same SSID, and **Move back to an earlier
  BASE** (`halow.failback`) is optional. Switch by hand with `POST /api/halow/switch?to=1-4|<BSSID>|next|auto`
  or the serial `halow base` commands; status `halow.base`. New Quick Setup preset **Second BASE
  station** (a base station on its own channel). With BASEs listed, the uplink watchdog
  (*Reboot if no uplink is up for*) must be off or long enough for a move (at least 5 minutes). The HaLow
  watchdog now re-associates once before it restarts the unit.
- **XIAO + Elecrow "Wireless Module for Wi-Fi HaLow V1.0"** build (`build.ps1 -Board xiao
  -XiaoModule elecrow`, image tag `xiaoe`, files `HaLowRouter-xiao-elecrow-*.bin`): the same USB
  HaLow adapter with the Elecrow module's pin map. Tested on one unit: it joins an RC32 base station as a
  HaLow client and its USB network works on Windows 11 (DHCP, DNS, internet). Not tested on it:
  web OTA, Android and Linux hosts.
- **Web flasher: hardware choice and settings before flashing.** The page now installs the RC32
  and the XIAO images (Seeed or Elecrow HaLow module), and can flash the settings with the
  firmware: *Keep the settings on the board*, *Factory settings*, or *Flash with my settings*, which
  embeds the board's own web UI (every page: role presets, HaLow mode, region, channel and
  bandwidth, SSIDs, passwords, TX power, BASEs and failover, Wi-Fi, Ethernet, uplinks, LANs, DHCP and
  DNS, port forwarding, USB network, admin login), checks the result with the firmware's rules for
  that hardware and lists what will be written. The settings go to the NVS partition at `0x9000`
  as the firmware stores them, and only the ones that differ from the factory defaults, so each
  board keeps its own MAC-based hostname, Wi-Fi network name and USB subnet. Nothing leaves the
  browser. `firmware/tools/stage_flasher.py` copies the builds of every hardware type into the page
  for a release; `firmware/tools/flasher_test.js` tests the settings image.
- **HaLow stations reach each other.** The HaLow AP (base station) now relays frames between its
  stations, so remotes of the same base can reach one another's HaLow addresses, as on a normal
  Wi-Fi AP. Before, a remote could reach the base but not another remote. Relayed: unicast between
  authorized stations, and copies of their broadcast / multicast frames (ARP). Never relayed: EAPOL,
  bridge link-local groups, DHCP to port 67, IPv6 duplicate-address checks. Status: `halow.relay`
  (on, stations, frames relayed, drops). Heltec backend in HaLow AP mode only; the relay connects the
  stations of one base only (several bases are separate networks).
- **HaLow → Isolate stations** (`halow.ap_isolate`, default off) turns the relay off. It applies at
  once: a save that changes only this setting does not reboot the unit.
- **Several gateways on one HaLow mesh** (Heltec backend, RC32). Up to 4 mesh gateways, each with
  its own uplink, serve one 802.11s mesh; mesh points use the best gateway with internet and move when
  it fails. New HaLow settings: **Gateway number** (`halow.mesh_gw_id`, 0 = the only gateway, as
  before), **Priority** (`halow.mesh_prio`) and a **Fill IP and pool** button on a gateway (gateway k:
  router IP `.k`, DHCP pool `.100+25(k-1)` to `.124+25(k-1)`, DHCP, NAT and DNS proxy on);
  **Gateway choice** (`halow.mesh_select`: automatic, prefer 1-4, or off), **Failback after**
  (`halow.mesh_failback_s`) and **Leave a silent gateway after** (`halow.fail_s`) on a point.
  Numbered gateways announce themselves on UDP 5357 (now reserved for them) and filter their DHCP
  servers so that each one answers only its own points. Their one uplink is probed for internet
  (`wan.probe_only` in `/api/status`; the internet probe's *Automatic* setting now includes a numbered
  gateway). Status: `halow.mesh` (role, the gateways heard, the selection and its switches, DHCP filter
  counters, conflicts) and `sys.caps.mesh_gw_max`. The overview lists the gateways and shows a banner
  for conflicts (duplicate numbers or addresses, a gateway outside the mesh subnet, overlapping pools,
  a DHCP server that does not announce itself); a point gets **Use** / **Auto** buttons
  (`POST /api/mesh/use?gw=<1-4|auto>`, until a restart). Serial console: `mesh` (status),
  `mesh use`, `mesh set failback`, `mesh fault` (test faults), `mesh leases`, `mesh inject`
  (DHCP test messages), `mesh poke gw` and `mesh renew`. See *Mesh with several gateways* in
  firmware/README.md. A classic mesh gateway (number 0) and a mesh point that hears no announcement
  behave exactly as before.
  A point asks for a fresh mesh path (PREQ) to its gateway when that gateway restarts, is heard again
  after silence, or is newly chosen, so unicast to it (DHCP renewals, the uplink) resumes sooner.
  `mesh renew` that the HaLow layer refuses (no mesh path yet) answers "renew pending" and retries
  for 20 s instead of failing. A restarted gateway no longer knows the point's mesh peer link,
  which the point keeps (the HaLow driver cannot close one link): when the selected gateway restarted
  and two link checks in a row (~20 s) fail within 90 s of that, even after one passed, the point restarts to re-peer at once instead of after the
  whole watchdog ladder (~60 s); same capped restart, logged as a stale mesh peer link
  (`sys.last_restart` cause `mesh_repeer`). Not when
  another usable gateway (the point moves there) or another healthy uplink is available. Status: `halow.mesh.path` (PREQs sent, last reason) and
  `halow.mesh.renew` (pending, last lwIP result, retried, gave up).
- Serial console command `config check <json>`: validates a config as `config set` does, without
  saving it.
- Serial console command `ping <host> [n]` (n 1-10, default 4): `OK {json}` as the web UI's ping returns it, or `ERR <reason>`.

### Changed
- **The web flasher no longer offers "Erase device".** ESP Web Tools erases the whole chip, and on
  an RC32 that also erases the per-chip Heltec HaLow license, after which the HaLow radio never
  starts again. *Factory settings* clears only the settings partition instead.
- **Clients & Leases page redesigned.** A network map draws every router and device of the shared
  client list as a tree, coloured by link type (HaLow, HaLow mesh, Wi-Fi, Ethernet, USB); clicking a
  box finds it in the table. One **All devices** table replaces the separate lists, with sorting and
  per-column filters, copy buttons for hostnames, IP and MAC addresses, and hostnames that link to
  `http://<hostname>.lan/`.
- **Mesh points follow several gateways after an upgrade** (when their DNS proxy is on and UDP 5357
  is not port-forwarded): `halow.mesh_select` starts as *Automatic*. Until a numbered gateway
  announces itself nothing changes. A restored 1.2 backup comes back as gateway 0 / automatic choice.
- **Security: stations are no longer isolated by default.** With `halow.ap_isolate` off (the default,
  also after an upgrade), each remote's HaLow address, its port forwards and its web UI (with remote
  admin on) can be reached from the other remotes of the same base and, through their NAT, from the
  devices on their LANs. Turn *Isolate stations* on to keep the remotes apart.
- **Each unit's USB network has its own subnet by default**: 192.168.N.0/24 with N = 170-249 taken
  from the unit's factory MAC (FNV-1a hash), instead of 192.168.170.0/24 on every unit. The USB
  hosts of different units no longer all show up as 192.168.170.100 in the shared client list, and a
  host plugged into two units most likely sees two different networks (two units share N with a
  chance of about 1 in 80; then set one unit's USB LAN by hand on **Network → USB network**). N = 178,
  the Fritz!Box factory LAN, is skipped (179 instead). Saved configs keep their USB subnet:
  **Network → USB network** shows the unit's own subnet and a *Use this unit's own subnet* button.
  New `usb.lan_default` in `/api/status`.

## v1.2.0 (2026-12-03)

### Added
- **Network-wide client list.** The *Clients & Leases* page now lists every device in the whole
  network on every unit: the gateway shows the devices behind the remote units, and each remote shows
  the gateway's devices and those of the other remotes. Units exchange their lists over UDP port 5356
  (each unit reports to its uplink gateway every 10 s, and the gateway answers with its view of the
  network). New *Routers in this network* table with each unit's address, parent, firmware and last
  report. Devices are kept for up to 2 hours after they were last seen. The exchange is not
  authenticated (display data only), and one message is limited to 16 datagrams (about 200 devices).
- **Ethernet devices** table (devices with a lease, and devices with static addresses seen in the ARP
  table). A USB table appears automatically once a unit reports devices on a USB network interface.
- **Hostname** and **Connected through** (router unit + interface) columns in every client table.
  Hostnames are taken from the devices' DHCP requests (option 12, or the client FQDN option 81).
  Router units listed as stations show their unit name and a *router* tag.
- **`<hostname>.lan` DNS names** for devices (and `<unit>.lan` for the other routers) through each
  unit's DNS proxy, for the names reachable from that unit.
- `GET /api/clients`, the `clients` serial-console command, and a `host` field on the leases and client
  entries of `/api/status`.
- Setting **DHCP & DNS → Share client list with other units** (`sys.share_clients`, on by default).
- **USB network adapter** (off by default; **Network → USB network**, `usb.mode = "lan"`). The RC32's
  USB-C port becomes a composite USB device: a CDC-NCM network adapter plus a CDC-ACM serial port for
  the console. A PC, Raspberry Pi or Android phone plugged into it gets a routed LAN of its own
  (default 192.168.170.1/24, DHCP, NAT, DNS proxy), at USB full speed (about 5 Mbit/s).
  - `usb.offer_gateway` (default on): off = DHCP offers no default gateway, so the host keeps its own
    internet connection and over USB reaches only the router itself (web UI, DNS, API); the router's
    other LANs need a static route on the host via the router's USB address.
  - Windows 11 and Android bind their built-in NCM drivers (tested). Linux (`cdc_ncm`) should bind its
    driver too, and Windows 10 is matched through a Microsoft OS 2.0 descriptor (WINNCM); neither is
    tested, nor is macOS.
  - The console and flashing move to the new serial port. Opening it at 1200 baud (or
    `arduino-cli upload ... :UploadMode=cdc`, which waits for the port), esptool's DTR/RTS reset
    sequence, the `dfu` command or the web UI's *Reboot for flashing* button (`POST /api/usb/flashmode`)
    reboot the board once with USB networking paused: the
    USB-Serial/JTAG port comes back and the board is flashed on it as usual, without the BOOT button.
    The next reset turns USB networking back on.
  - A boot guard and a restart handler give the USB port back to USB-Serial/JTAG whenever the
    firmware restarts or USB networking is off.
  - Safe mode: after 3 crashes in a row within 2 minutes of boot, the next boot keeps USB networking
    off, so the USB-Serial/JTAG port stays reachable. `usb.paused` in `/api/status` (`maintenance` or
    `safe_mode`) and the Overview page show such a boot.
  - TX stall watchdog (reconnects the device if the host stops taking data, with back-off), and
    frame/drop/stall counters in a new `usb` object of `/api/status` and on the Overview page.
  - The USB host appears on the *Clients & Leases* page (interface `usb`).
  - Uses TinyUSB master @ `9adcc9304f` (pruned, vendored in `firmware/libraries/TinyUSB_HaLow`).
  - USB IDs: Espressif VID 0x303A with the development PID 0x4071 (no dedicated PID yet).
- **Seeed XIAO ESP32S3 + Wi-Fi HaLow Module** : a separate build,
  `build.ps1 -Board xiao`, that turns the XIAO into a USB HaLow adapter: HaLow client uplink, USB
  network LAN (on by default), 2.4 GHz Wi-Fi radio never initialised, no Ethernet, HaLow regions
  US/CA/AU only (the module's Morse Micro BCF `bcf_mf16858`, linked from `firmware/boards/xiao/`).
  Output in `firmware/build/xiao/` (`HaLowRouter-xiao.bin` for web OTA, `HaLowRouter-xiao-merged.bin`
  for a first flash at 0x0). It starts as a HaLow client of the default HaLow network (region US),
  hostname `halow-xiao-XXXX`. `-XiaoStaging` builds a first-flash image into
  `firmware/build/xiao-staging/` with the USB network off and remote admin on.
- **Morse HaLow backend** (`halow_morse.cpp`): HaLow station on the Morse Micro driver libraries
  (`mmhal`/`mmwlan`/`mmipal`) without Heltec's `HaLow` library. Used by the XIAO build, and available
  for the RC32 with `build.ps1 -HalowBackend morse` (HaLow off / client only). It runs in its own task
  (the UI and console stay up if the module does not answer), keeps 802.11 power save off, reconnects
  with a 30 s scan back-off limit, and pauses HaLow for one boot after 3 resets in a row during bring-up.
  It turns on the ESP32-S3's SAR-ADC hardware entropy source while the 2.4 GHz radio is off, so the
  SAE/WPA3 key exchange gets true random numbers (on an RC32 with Wi-Fi on, only until Wi-Fi starts).
  `build.ps1` fails a Morse build if any of Heltec's `HaLow` initialisation code is linked.
- **OTA board tag.** Every image carries `HLRBOARD=<board>;HLRHALOW=<backend>;`; the web firmware
  upload refuses an image for another board (or with a different flash mode/size) before the boot
  partition is switched. Untagged images (releases up to 1.1.x) are accepted on the RC32 only.
  **RC32 units refuse XIAO images only from v1.2.0 on:** units on v1.1.0 or older accept a
  `*-xiao*.bin` and lose HaLow, Wi-Fi and Ethernet with it. Update every RC32 to the RC32 1.2.0 image
  first, and never upload a XIAO image to an RC32.
- `/api/status`: `sys.board`, `sys.halow_backend`, `sys.image_tag`, `sys.caps` (HaLow modes, regions,
  Wi-Fi, Ethernet the firmware supports; the web UI hides what is unavailable), `wifi.radio_init`;
  on Morse builds `halow.backend_state`, `halow.error`, `halow.power_save`, `halow.bcf`. The boot log
  prints the image tag.
- Web UI: the header shows the board and HaLow backend next to the firmware version. *Quick Setup* has
  a *USB HaLow adapter* preset on boards without 2.4 GHz Wi-Fi (XIAO). The USB LAN is checked for
  overlap with the other LANs before saving.
- Serial console test commands, not listed by `help`: `crashtest` crashes and restarts the unit (to
  test the safe mode that keeps USB networking off for one boot after 3 crashes in a row), and on
  Morse builds `halowtest guard` tests the HaLow bring-up guard.

### Changed
- `build.ps1` passes `--libraries firmware/libraries` (vendored TinyUSB). Arduino IDE users copy
  `firmware/libraries/TinyUSB_HaLow` into their sketchbook's `libraries` folder.
- The ETH LAN's DHCP server code is shared with the USB LAN (no behaviour change).
- UDP port 5356 is reserved for port forwards while client-list sharing is on. A unit upgraded with an
  enabled UDP 5356 port forward keeps all its rules and starts with client-list sharing turned off
  (reported as a config warning); remove or change the rule to turn sharing on.
- `build.ps1` takes `-Board rc32|xiao`, `-HalowBackend heltec|morse`, `-XiaoStaging` and
  `-ExtraDefines`; without them it builds the RC32 image exactly as before (same output folder). Other
  variants build into `firmware/build/<name>/` (`rc32-morse`, `xiao` or `xiao-staging`; `-ExtraDefines`
  appends `-custom`, and on the default RC32 build gives `rc32-heltec-custom`), with that name in the
  file names (`HaLowRouter-<name>.bin`, `HaLowRouter-<name>-merged.bin`). `-Clean` on the default build
  keeps those folders. The post-link checks verify the image tag, the flash header and the HaLow RAM
  guard wraps of every variant.
- On the Morse backend the HaLow interface is IPv4 only (Heltec's library also autoconfigures IPv6).
  Morse HaLow scans report the channel number from the regulatory database.
- The Wi-Fi AP channel is limited to 1-11 (was 1-13). The firmware sets no Wi-Fi country, and the
  driver's world-safe default never started an AP on channel 12 or 13 ("softAP start FAILED"; the AP
  kept its previous channel). A saved config with channel 12 or 13 is moved to 11 at boot (reported as
  a config warning until the settings are saved again). Restoring an older backup file with channel 12
  or 13 is refused: change `wifi.ap_channel` in the file first.

### Fixed
- **Devices kept their DHCP address only until the unit restarted.** ESP-IDF's DHCP server keeps
  leases in RAM, so after a restart (settings applied, OTA update, power cut) a remote unit or other
  device often came back on another address and port forwards to it stopped working. Each unit now
  keeps the last address of up to 64 devices in flash (`dhcpkeep.cpp`): when a DHCP server starts,
  those addresses are reserved (at most 8 per LAN and at most half the pool), and a device gets its remembered address
  back, or else the address it asks for, if it is free and in the pool. An address a device declines
  as in use is dropped, and for 10 minutes it is not kept for any device. The table is written to
  flash at most 10 times an hour. A factory reset clears the table.
- **Internal RAM exhaustion under LAN traffic** (both HaLow backends). Every HaLow packet is held in
  internal RAM, and the Morse driver's packet pools are limited only by count, so a phone on the Wi-Fi
  AP sending faster than the HaLow link drains could take free internal RAM from about 100 KB to under
  1 KB, after which Wi-Fi, USB and other drivers failed. New admission control on the HaLow data path
  (`memguard.cpp`, linker wraps set by `build.ps1`): bulk HaLow TX is dropped below 48 KB free (frames
  up to 600 bytes below 24 KB), the TX path waits at most 20 ms for a paused link instead of 1 s per
  packet, and below 16 KB most new HaLow RX frames are dropped. The Wi-Fi driver gets 16 dynamic TX
  buffers instead of 32. Counters are in a new `mem` object of `/api/status`. Under a combined phone
  download + UDP flood test the lowest free internal RAM stayed at 27-35 KB and HaLow stayed connected.
- **Web UI: a failed firmware upload showed "Update failed: update failed: ...".** The message now
  appears once (for example "Update failed: wrong firmware for this board: ..."), or as
  "Update failed: HTTP <code>" when the reply has no error text.

### Docs
- **Live web UI demo** on GitHub Pages (`docs/demo/`, linked from the README, the firmware README and
  the web flasher page). It is the real web UI against a router simulated in the browser, as an RC32
  base unit or a XIAO adapter: settings, reboots, scans, ping, firmware upload checks, backup and
  factory reset. Nothing leaves the browser. `firmware/tools/build_demo.py` rebuilds
  `docs/demo/index.html` from `firmware/web/index.html`.
- `firmware/tools/mock_server.py --board xiao` simulates a XIAO unit; the RC32 sample now includes a
  remote unit's shared client list.
- Setup guide: new sections for the USB network and the XIAO adapter; the *Clients & Leases* and
  *DHCP & DNS* sections describe the network-wide client list and the `.lan` names.

### Tested
- Two RC32 units (base station and remote) on 1.2.0 with the hardware-in-the-loop suite and an
  Android phone as the test client: two full runs (13 groups, 178 checks each) and reruns of the
  affected groups. Every group passed in at least one run. The failures were test-suite problems
  (fixed in `hil.py`) or HaLow packet loss between two radios a few centimetres apart.
- Stable DHCP addresses on the base station: the remote and the XIAO kept their addresses across
  reboots, also when the XIAO asked first, and a Wi-Fi AP client got its address back after its
  reservation had expired. Regression (api, net, dns, clients, fwd, sys, e2e, ota): 82 passed,
  2 failed. The DNS failure passed on rerun; the 20-ping test across HaLow also failed before the
  change.
- USB network on an RC32: Windows 11 (15/15 HIL `usb` checks, internet through the HaLow link at
  about 4 Mbit/s; turning *Offer default gateway* off also tested) and an Android phone on a powered
  OTG cable (Ethernet, internet). Flashing without the buttons in all four ways, and the boot-loop
  safe mode after three forced crashes.
- Seeed XIAO ESP32S3 + Wi-Fi HaLow Module: flashed without the buttons, joined an RC32 base station
  as a HaLow client (region US, 2.4 GHz radio off), USB network on Windows 11 (14 HIL `usb` checks
  passed, the internet check skipped), *Reboot for flashing*, and reconnecting after the base station
  rebooted. It ran as a third HaLow station during the full HIL runs. This was an earlier 1.2.0
  build, before the DHCP address memory was added; the release image builds and passes the
  link-time checks but was not run on the XIAO.
- An RC32 refuses a XIAO image in a web firmware update.
- Morse backend on an RC32: WPA3 association, DHCP, NAPT and DNS for a USB host, HaLow scan,
  reconnecting about 7 s after the base station rebooted, and web updates from Heltec to Morse and
  back.
- Not tested: the USB network on Linux, Windows 10 and macOS; the XIAO with Android or Linux hosts;
  web OTA on the XIAO; the HaLow crash-loop guard; regions CA and AU on the XIAO.

## v1.1.0 (2026-12-02)

### Added
- **W5100 Ethernet support**, for the common red W5100 modules and W5100S chips. A new `esp_eth`
  MAC/PHY driver (`eth_w5100.cpp`) runs socket 0 in MACRAW mode and is polled, so no INT pin is
  needed. It recovers the socket after RX/TX errors and re-initialises the chip after a power glitch.
- **Ethernet → Chip** setting: Auto-detect (default), W5500 or W5100. Auto-detect probes the W5500
  first, then the W5100.
- The status shows the detected chip; for a W5100 it also shows frame and error counters.

### Changed
- Pin and SPI-clock validation messages now say "Ethernet" instead of "W5500".
- `build.ps1` links with the `--wrap` flags the W5100 driver needs.

### Tested
- On a red W5100 module wired to an RC32: auto-detect and forced chip, LAN and static WAN, ping,
  DNS, web UI, 100 parallel requests and 2 minutes of continuous API polling with no RX/TX errors or
  resets. About 1.1 Mbit/s HTTP from the router at 13 MHz SPI (0.94 Mbit/s at 8 MHz).
- OTA update over the W5100 (upload at about 1.4 Mbit/s), 10 reboots in a row, and 100 Mbit/s UDP
  floods: the router stays up and is fully responsive again within seconds.
- Pulling the module's 5 V: the driver notices within a second or two, resets the chip through
  /RESET when power returns, and traffic resumes.
- Unplugging the cable with the W5100 as WAN: the uplink counts as down after 30 s and comes back as
  soon as frames arrive again.
- A PC on the W5100 LAN gets a DHCP lease and reaches the internet through the remote unit, the HaLow
  link and the base unit (about 1.3 Mbit/s HTTPS download).

## v1.0.0 (2026-12-02)

First public release.

### Firmware
- Router for the Heltec RC32 (HT-RC3268) with three interfaces: Wi-Fi HaLow (MM6108), 2.4 GHz Wi-Fi
  and W5500 Ethernet. Any one is the WAN; the others are routed LANs with DHCP and NAT.
- HaLow AP, client, 802.11s mesh gateway and mesh point; 9 regions with a regulatory channel picker;
  1/2/4/8 MHz; WPA3-SAE or open; TX power limit; scan.
- Port forwarding (16 TCP/UDP rules), DNS proxy with local names, mDNS, NTP, uplink watchdog, HaLow
  link watchdog.
- Web UI with Quick Setup presets, OTA updates (settings kept), config backup/restore, ping, HaLow
  scan, system log; Basic auth with CSRF and DNS-rebinding protection.
- Serial console and three factory-reset methods.

### Hardware
- W5500 Ethernet hat v1.0 (KiCad 10, Gerbers, schematic, assembly and fit-check PDFs). Not yet
  fabricated.

### Known limitations
- Ethernet has not been verified on hardware yet.
- See the "Limitations" section of `firmware/README.md`.
