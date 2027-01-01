# HaLowRouter firmware

Router firmware with a web UI for the **Heltec HT-RC3268 (RC32 + MM6108 Wi-Fi HaLow)** with the
**W5500 Ethernet hat** in `../hardware`. It is built on Heltec's
[ESP_HaLow](https://github.com/HelTecAutomation/ESP_HaLow) Arduino core.

Each unit has three network interfaces, plus an optional USB network on its USB-C port, and you set
the role of each one in the web UI:

| Interface | Roles |
|---|---|
| **Wi-Fi HaLow** (sub-GHz, MM6108) | off · Access point · Client (STA) · 802.11s Mesh gateway · Mesh point |
| **Wi-Fi 2.4 GHz** (ESP32-S3) | off · Access point · Client · AP + client |
| **Ethernet** (W5500 or W5100 on SPI3) | off · WAN (DHCP or static client) · LAN (static IP + DHCP server) |
| **USB network** (CDC-NCM on the USB-C port) | off · LAN (static IP + DHCP server) · Uplink (WAN, DHCP or static client; RC32 default build only) |

Every interface in a client role is an **uplink (WAN)**. The default RC32 build can use several at
once and fails over between them (see [Several uplinks](https://github.com/oshri-almog/HaLowRouter/wiki/Several-uplinks)); the Morse builds (XIAO,
RC32 with the Morse backend) allow one. Every interface in an AP or LAN role is a **routed LAN
segment** with its own subnet and DHCP server, NAT'd (or plainly routed) out of the active uplink.

This is the firmware's developer reference: building, the source layout and how some parts work inside. How to
set up, use and configure HaLowRouter (every feature, the default configuration, updates, the pin map, the XIAO
builds, limitations) is in the **[wiki](https://github.com/oshri-almog/HaLowRouter/wiki)**: start with [Features](https://github.com/oshri-almog/HaLowRouter/wiki/Features), [First setup](https://github.com/oshri-almog/HaLowRouter/wiki/First-setup)
and the [Web UI guide](https://github.com/oshri-almog/HaLowRouter/wiki/Web-UI-guide).

## Building and flashing

Requirements: Windows with `git` and `python` on the PATH. The script downloads `arduino-cli`, the
Heltec core and the ESP32-S3 toolchain into `%LOCALAPPDATA%\HaLowRouter-sdk` on first run, so it does
not touch an existing Arduino IDE install. Keep that SDK in a short path (`-SdkDir` to change it): with a
long path, GCC's include paths go past the 260-character Windows limit and the build fails with
`bits/c++config.h: No such file or directory`.

```powershell
cd firmware
.\build.ps1                 # first run downloads the toolchain (~400 MB), then compiles
.\build.ps1 -Port COM7      # compile + flash over USB-C
```

If the upload fails, hold **BOOT**, tap **RST**, release BOOT, then run the command again.

The output is `firmware\build\HaLowRouter.ino.bin`. Upload this file under **Backup & Firmware →
Firmware upgrade** for later updates. `firmware\build\HaLowRouter-merged.bin` is a full image for a
blank board (write it at `0x0`). Prebuilt files are on the
[releases page](https://github.com/oshri-almog/HaLowRouter/releases), and the
[web flasher](https://oshri-almog.github.io/HaLowRouter/) installs the RC32 and XIAO images from the
browser, optionally with settings filled in beforehand (written as the NVS partition at `0x9000`;
`docs/flasher/flasher.js`, tested by `node tools/flasher_test.js`). The flasher never erases the chip,
and before writing an RC32 image it reads the Heltec HaLow license area (`0x7D0000`); when that is
blank it fetches the license from Heltec by chip ID and writes it too. For a release, copy the builds into
it with `python tools/stage_flasher.py` (after the `-Clean` builds of each variant).

Other builds (each in its own folder under `firmware\build`, the default build is unchanged):
`.\build.ps1 -Board xiao` for the Seeed XIAO ESP32S3 + Wi-Fi HaLow Module (see
[below](https://github.com/oshri-almog/HaLowRouter/wiki/Seeed-XIAO-HaLow-adapter)), `.\build.ps1 -Board xiao -XiaoModule elecrow` for the
XIAO with Elecrow's HaLow module, and `.\build.ps1 -HalowBackend morse` for an RC32
with the Morse backend (HaLow off / client only).

Use `.\build.ps1 -Clean` for release builds. It skips arduino-cli's shared core cache, so the
`-fmacro-prefix-map` flags that keep local folder names out of the binary apply to the core too.

Using the Arduino IDE instead: install the Heltec core as described in its
[install guide](https://github.com/HelTecAutomation/ESP_HaLow/blob/main/InstallGuide/windows.md),
copy `libraries/TinyUSB_HaLow` into your sketchbook's `libraries` folder (for example
`Documents\Arduino\libraries\TinyUSB_HaLow`; do not install Adafruit TinyUSB next to it), open
`HaLowRouter/HaLowRouter.ino`, select board **HT-RC3268** with partition scheme **8MB default
(with OTA)**, keep USB Mode *Hardware CDC and JTAG*, and upload.

### Editing the web UI

The UI is a single file, `web/index.html`, embedded gzipped (about 12 KB) in `HaLowRouter/web_ui_gz.h`.
`build.ps1` regenerates the header. To work on the UI without hardware, run the mock API:

```powershell
python firmware\tools\mock_server.py     # then open http://localhost:8080/
```

## Source layout

| File | Purpose |
|---|---|
| `HaLowRouter/HaLowRouter.ino` | setup/loop, NTP, mDNS, reset button |
| `HaLowRouter/config.*` | config struct, defaults, JSON (cJSON) ↔ NVS, validation |
| `HaLowRouter/netmgr.*` | brings up HaLow/Wi-Fi/Ethernet (probes W5500, then W5100); handles the default route, NAPT, DHCP servers, port forwards, leases, status JSON, scans |
| `HaLowRouter/dnsproxy.*` | lwIP raw-UDP DNS forwarder with local names |
| `HaLowRouter/clients.*` | client registry (leases, DHCP hostnames, Wi-Fi/HaLow associations, ARP), the client-list sharing protocol (UDP 5356), `/api/clients` and the `<name>.lan` table |
| `HaLowRouter/dhcpkeep.*` | keeps each device's DHCP address across restarts (NVS table, edits the ESP-IDF DHCP server's lease list) |
| `HaLowRouter/webui.*` | WebServer routes, auth, OTA (also signed uploads), ping |
| `HaLowRouter/mgmt.*`, `mgmtstore.*`, `cfgsafe.*` | signed management: key, nonces, signatures, pairing, secret fields; the key's flash records; rev and commit-confirm |
| `HaLowRouter/tunnel.*` | management tunnels (1.10): leases, the `HLRT1` handshake, allowed destinations, counters |
| `HaLowRouter/loopwd.*` | loop watchdog (1.10): restarts a unit whose loop task is stuck, cause `loop_stuck` with the module |
| `HaLowRouter/tcprelay.*` | the raw-lwIP TCP splice with `tcp_recved` backpressure shared by the port forwards and the tunnels |
| `HaLowRouter/logbuf.*` | 8 KB ring-buffer log shown in the UI |
| `HaLowRouter/halow_if.h`, `board.h` | selects the HaLow backend (Heltec `HaLow` or Morse `HalowM`) and the board (RC32 / XIAO); first include of every file that touches lwIP |
| `HaLowRouter/halow_morse.*` | Morse backend: HaLow station on the Morse Micro driver libraries (`mmwlan`/`mmipal`), its own task, crash-loop guard, scan |
| `HaLowRouter/halow_sta.*` | HaLow station control for both backends: the station's arguments, the BSSID pin, the reconnect scan back-off capped at 30 s, driver roaming off |
| `HaLowRouter/uplinks.*` | several uplinks (Heltec backend): uplink states, failover and failback, the cold Wi-Fi standby, test faults, the `uplink` console command, `/api/uplink/use` |
| `HaLowRouter/ulprobe.*` | uplink health probes (every build): ICMP echoes to each uplink's gateway and the internet probe hosts, from the tcpip thread; used by the uplink engine and the BASE selector |
| `HaLowRouter/linkprobe.*` | link status for the client list (every build): while someone watches it, ICMP echoes to the live local devices and the uplink's gateway, from the tcpip thread, and the unit's own RSSI of its parent |
| `HaLowRouter/uplink_wrap.*` | linker wraps on `netif_set_default` and `dns_setserver`: only the active uplink owns the default route and the DNS servers |
| `HaLowRouter/basesel.*` | BASE selector (several BASEs, every build): pinning, health, blacklist, failback, flap limiter, crash guard, the `halow base` console commands, `/api/halow/switch` |
| `HaLowRouter/meshgw.*` | several gateways on one HaLow mesh (Heltec backend): announcements, gateway table and conflicts, the gateways' DHCP filter, a point's gateway choice, `mesh` console commands, `/api/mesh/use` |
| `HaLowRouter/halow_relay.*` | HaLow AP (Heltec backend): relays frames between its stations, unless `halow.ap_isolate` |
| `HaLowRouter/fwupdate.*` | online firmware update: latest stable release from GitHub, download over HTTPS into PSRAM, the nightly automatic update, `/api/fwup*`, serial `update` |
| `HaLowRouter/imgtag.*` | OTA board tag (`HLRBOARD=...;HLRHALOW=...;`) and the upload check |
| `HaLowRouter/usbnet.*` | USB network adapter: PHY switch, TinyUSB task, descriptors, NCM ↔ esp_netif glue, the USB uplink's address and DHCP client, USB console, maintenance boot and safe mode |
| `HaLowRouter/lora.*`, `lora_mesh.*` | optional LoRa radio: ping, backup link, MeshCore repeater (see [docs/LORA.md](https://github.com/oshri-almog/HaLowRouter/wiki/LoRa)) |
| `HaLowRouter/gps.*` | optional GPS receiver: pin and bit-rate search, NMEA parser, clock from GPS time, the position from the host ([MGMT.md §13](../docs/MGMT.md)), `/api/gps*`, serial `gps` |
| `HaLowRouter/battery.*` | optional battery monitor: VBAT through a divider, charge estimate, serial `battery` |
| `HaLowRouter/display.*`, `display_font.h` | optional RS-T108 TFT: NV3001B driver on SPI3, page layout from the item catalog, BOOT button, low-RAM pause, `/api/display*`, serial `display` |
| `HaLowRouter/ipfrag.*` | IPv4 fragment reassembly in front of lwIP (`ip4_input` wrap), before NAT; status `ipfrag` |
| `HaLowRouter/lanfilter.h` | networks kept apart (`*.lan.isolate`): what a packet from an isolated LAN may do; called from the `ip4_input` wrap through `netmgr.cpp`, tested on the PC |
| `HaLowRouter/udpnat.*` | the NAT for UDP in the place of lwIP's (`ip_napt_forward` / `ip_napt_recv` wraps), see [NAT](#nat); status `udpnat`; the logic in `udpnat.h` is tested on the PC |
| `HaLowRouter/netstats.*` | traffic counters per interface (`ethernet_input` / `ethernet_output` wraps) and CPU load (a 1 kHz timer sampling each core); status `traffic` and `cpu` |
| `boards/xiao/` | XIAO variant header, partition table and BCF (`build.ps1 -Board xiao`) |
| `boards/xiao-elecrow/` | variant header (pin map) for the Elecrow HaLow module; partition table and BCF come from `boards/xiao/` (`build.ps1 -Board xiao -XiaoModule elecrow`) |
| `libraries/HLR_WebServer/` | the core's WebServer (Arduino-ESP32 3.0.7) with a form parser that gives up on a client that leaves or stalls, and no stale form fields (see its README) |
| `libraries/TinyUSB_HaLow/` | vendored, pruned TinyUSB (pinned commit, see its README) |
| `web/index.html` | the web UI |
| `tools/embed_web.py` | gzips the UI into a C header |
| `tools/mock_server.py` | fake API for UI development |
| `tools/build_demo.py` | builds the GitHub Pages UI demo (`docs/demo/index.html`) from `web/index.html`; the simulated router is in `docs/demo/*.js`. Run it after every UI change |
| `tools/screenshots.py` | regenerates `docs/screenshots/` from the mock server (needs `pip install playwright` and Edge or Chrome) |
| `tools/ui_smoke.py` | Playwright smoke test of the mesh gateway UI against the mock server's `--mesh` worlds (same requirements as screenshots.py) |
| `tests/host/` | host tests (no board): the TCP relay on a fake lwIP, the filter that keeps networks apart, the NAT for UDP, the web server's request parser with a scripted client (`python tests/host/run_host_tests.py`) |
| `tools/console.py` | sends one serial-console command and prints the reply |

## Stable DHCP addresses

ESP-IDF's DHCP server, used by every LAN here, keeps its leases in RAM and hands out addresses in
order, so after a restart devices used to come back on other addresses, which broke port forwards to
them. `dhcpkeep.cpp` works from the same DHCP receive hook as the client list:

- After every REQUEST the server answered with an ACK, it records (LAN, MAC, address). Up to 64
  devices are kept in NVS (namespace `router`, key `leases`, so a factory reset clears them). The
  table is written only when an address changes, 5 s after the first change and at most 10 times an
  hour.
- When a server starts, the addresses of the devices of its LAN seen most recently are put into the
  server's lease list for one lease time, so new devices are not given them: at most 8, and at most
  half the pool.
- When a device the server does not know asks, its remembered address is put into the lease list if it
  is in the pool and free. A device without one gets the address it asks for (option 50 or `ciaddr`,
  as a device does after the server restarted), if that is in the pool, free and not remembered for
  another device. The server then offers or ACKs it as usual.
- A DHCPDECLINE (the device found the address in use, e.g. by a host with a static address) drops that
  address from the table, and it is not handed out again for 10 minutes.

The server's lease list is reached through the PCB's callback argument, using a copy of ESP-IDF 5.1's
`struct dhcps_t` layout. Each server is checked at runtime (its `dhcps_pcb` must be the hooked PCB,
it must be running, and its address must be its netif's); one that does not match is left alone and
logged, and the build fails on another ESP-IDF minor version.

## NAT

A LAN with NAT on gets the address of the uplink its packets leave by. TCP and ping go through lwIP's own NAT
(`ip4_napt.c` in the prebuilt library: 512 entries, one destination per inner address and port). That is right for
TCP, but not for UDP, where one socket talks to many hosts, and its UDP entries time out after 2 s. So UDP has its own,
`udpnat.h`, on the linker wraps of the library's two entry points. It follows RFC 4787:

- **Mapping: endpoint-independent.** An inner address and port has one outer port for every destination and on every
  uplink, the source port itself when it is free. Ports of the router's own UDP sockets, of UDP port forwards and of other
  mappings are never used; then it is a random one from 49152-61439.
- **Filtering: address-dependent.** A host gets in on a mapping once the inner device has sent to its address, from any
  port. The library also compared the port; peers behind a NAT that changes the port for every destination could not get
  in that way. A host that the device never wrote to is refused, as before, and its packet stays with the router's own
  sockets.
- **Limits:** 512 mappings, 2048 outside hosts in all and 128 for one mapping (the least recently used one gives way). A
  mapping and each of its hosts time out after 5 minutes without a packet in either direction, a mapping that only asked
  DNS servers after 30 s. With a full table, the inner device that holds the most gives way, with the mapping of its own that
  would time out first (the same for the hosts), so one busy device does not push out the silent tunnel of another. Devices
  are counted in 128 shares by address: neighbours in a subnet have different ones. 64 KB of PSRAM, allocated when the
  first UDP packet is translated; without room there, UDP goes through the library's NAT as before (`no_mem`).
- **Failover:** the mappings stay, so a device keeps its outer port and its packets leave with the new uplink's address at
  once. The other side sees a new address, as with any change of the connection.
- **Source addresses:** for every protocol, a packet from a LAN with NAT must have a source address of that LAN's subnet (not
  the router's own one); any other is dropped (`lanSourceOk` in `lanfilter.h`). The NAT makes the way back for the address that
  a packet names, so a forged one would open a port of a device in another LAN, also from a LAN that is kept apart. Within one
  LAN, a device can still use the address of its neighbour.
- **Fragments** arrive as whole datagrams (`ipfrag.cpp`, up to 16 KB). The pieces of a bigger one all get the uplink's
  address on the way out; on the way in they are dropped.
- **Not done:** ICMP errors about a UDP packet (port unreachable, fragmentation needed) don't reach the inner device, and a
  device can't reach another one of its LAN by the router's outer address. When a socket of the router's own takes a random
  port that a mapping already has, and asks the same host, the answer goes to the inner device (rare). All as before.

Status `udpnat`: `active` (the table exists), `mappings`, `peers` and their limits, `idle_s`, packets `out` and `in`, `created`,
`port_changed` (the source port was taken), `refused` (packets for a mapping from a host it never wrote to), `expired`,
`evicted` (the table was full), `drop_noport`, `drop_source` (all protocols: the source address is not of the LAN), `no_mem`.

## Client list and sharing protocol

`clients.cpp` keeps up to 48 devices per unit, keyed by (interface, MAC), from four sources: DHCP
leases; hostnames read from DHCP requests (every DHCP server here, including the HaLow library's, is an
lwIP UDP PCB on port 67, and its receive callback is wrapped in the tcpip thread right after each
server starts and every 5 s, so the request is read before the server gets the untouched packet); the Wi-Fi AP / HaLow AP station lists and
HaLow mesh peers; and the ARP table of the LAN interfaces (static-IP devices). Devices are dropped 2 h
after they were last seen.

Sharing (`sys.share_clients`, on by default) runs over UDP port 5356 along the uplink tree:

- **REPORT** (unit → its WAN gateway, every 10 s and at most every 2 s on a change): the unit, its
  devices and the subtrees its own downstream units reported. With several uplinks it goes to the
  active uplink's gateway only, sent out of that uplink, and again at once after a switch.
- **NETWORK** (gateway → the reporting unit, at most once a second per unit): the gateway's merged view
  of the whole network, minus what the receiver reported.
- REPORTs are accepted only on LAN interfaces from LAN hosts; NETWORK only from the WAN gateway on the
  WAN interface. Both expire after 35 s.
- Every datagram is a self-contained JSON object of at most 1400 bytes (lwIP has no IP reassembly here):
  `{"v":1,"t":"rep"|"net","s":<sender>,"id":n,"part":i,"parts":n,"u":[units],"d":[devices]}`, with
  units as `{"n","ip","mac","p","gw","fw","a"}` and devices as
  `[mac,ip,iface,host,rssi,unit,flags,age_s]`. A message has at most 16 parts; parts are collected by
  (sender, id) and dropped if incomplete after 3 s.
- Limits: 8 downstream units with 96 devices each, 16 units per view, 256 devices in the upstream view,
  320 devices in the merged list. All received strings are reduced to `[A-Za-z0-9-]` like DHCP
  hostnames.
- A unit's WAN MAC listed as a station or client of its parent is shown as that router.

**Link status.** While someone watches the client list, the unit sends one 16-byte ICMP echo every 5 s
to each live local device with an address (child routers and the USB host included) and to its
active uplink's gateway (where `ulprobe.cpp` already
probes that uplink, its gateway results are used instead; nothing goes out while a HaLow scan has the
station off channel). Each echo has a random id; at most 10 go out per second. A result is the RTT of
the latest reply among the last 8 echoes and the loss over them; it expires 30 s after the last probe,
and an RTT whose reply is older than that is never shown, even next to a fresh loss. The age is that of
the newest measurement (a reply or a closed echo), so a link that stops answering shows its loss rising
to 100 % rather than going unknown. Each `GET /api/clients?watch=1` watches for 60 s; the web UI's
Clients page and SegAP's network map ask with it. A plain `GET /api/clients` returns whatever results
are still fresh and starts nothing. Older firmware ignores the parameter.
The unit also reads its own RSSI of its parent: the HaLow station's of its AP, a mesh point's of the
gateway when that is a direct peer, the Wi-Fi client's; Ethernet and USB have none. `/api/clients`
shows them as `up_rssi`, `up_rtt_ms`, `up_loss` and `up_age_s` on each unit (its link to its parent)
and `rtt_ms` and `loss` on each device (the owning unit's probe of it); `null` is unknown.

The protocol carries this in optional additions only, which older units ignore, so `"v"` stays 1:

- `"w"` in the header: whole seconds the sender's watch has left, sent only while it is above 0. The
  receiver watches for that long too (at most 60 s; it never shortens a watch), so a REPORT watches
  the parent and a NETWORK the child. Rounded down, a watch that comes back from a neighbour never
  outlasts its origin. With the REPORT fan-out it comes after `{"nr":0,`, which must stay first.
- Unit keys, each only when known: `"lr"` the unit's RSSI of its parent (-127..-1 dBm), `"lt"` its
  gateway RTT (0..60000 ms), `"ll"` its loss (0..100 %), `"lg"` the age of those values (0..255 s).
  A relaying unit adds the age of its view, as it does for `"a"`.
- Device arrays may have two trailing elements, `[...,age_s,rtt_ms,loss]`, where -1 is unknown. They
  are appended only when one of them is known; older parsers need at least 8 elements and read the
  first 8 only.
- None of the link values is in the change signature, so they never make a REPORT go out early.

Link data is lost behind a unit with older firmware (it re-sends only what it knows), and devices that
drop ICMP (some phones, firewalled hosts) show "no reply" although the link works.

The protocol carries display data only and is not authenticated; remote names never override the
router's own names in DNS.

## Hardware-in-the-loop tests

`tests/hil.py` drives two units and an Android phone (over adb) and checks every feature end to end:
API/auth/CSRF/DNS-rebinding, 50 config-validation cases, DHCP and leases, NAT across HaLow, the DNS
proxy and mDNS, the shared client list (units, hostnames, `<name>.lan`, sharing off/on), TCP/UDP port forwarding, HaLow channels/bandwidths (with ping and throughput), open and
wrong-password networks, 802.11s mesh with peer whitelist, Wi-Fi AP options, Wi-Fi client uplink
(DHCP/static), the WAN watchdog, OTA over HaLow and over Wi-Fi, backup/restore, factory reset, the
serial console and stress, plus the USB network adapter (group `usb`, run on the USB host with
`HIL_USB=1`; `HIL_USB_IP` and `HIL_USB_COM` are optional). The test topology and the phone relays are
described at the top of the file.

```powershell
python firmware\tests\hil.py
```
```powershell
python firmware\tests\hil.py api validate
```

## USB network adapter

`usb.mode = "lan"` (default `off`, applied at boot) turns the ESP32-S3's USB-C port into a composite
USB device: **CDC-NCM** (network) and **CDC-ACM** (console). The router treats it as one more LAN
(`usb` in status, leases and the client list). `usb.mode = "wan"` (RC32, Heltec backend) makes the
USB host an uplink instead: see [USB uplink](#usb-uplink-phone-as-the-router).

- **Address:** each unit has its own default USB subnet, 192.168.N.0/24 with the router at 192.168.N.1
  and DHCP from .100 to .199. N = 170 + (FNV-1a 32-bit hash of the 6 factory MAC bytes) % 80, so
  170-249, clear of the other default LANs (Wi-Fi AP 4, Ethernet 110, HaLow 150), except that 178 (the
  factory LAN of Fritz!Box routers, a likely uplink subnet) becomes 179; the same after every factory
  reset. So the USB hosts of different units do not all get 192.168.170.100 (one address listed on
  several units in the shared client list), and a host plugged into two units most likely sees two
  different networks: two units share N with a chance of about 1 in 80. If they do, set one unit's
  USB LAN by hand on **Network → USB network**. A saved config keeps its `usb.lan` (firmware before this change used
  192.168.170.0/24 on every unit): **Network → USB network** shows the unit's own subnet and offers
  *Use this unit's own subnet*, which fills in the fields for you to save. Only factory defaults, a
  config without `usb.lan`, and a boot-time repair that resets the LAN addressing use the per-unit
  subnet by themselves.
- **Finding the address:** `/api/status` and the serial `status` command report `usb.lan_default` (the
  unit's own 192.168.N.1, whatever the mode) and, with USB networking on, `usb.ip` (the address in
  use). The boot log has the line `usb: LAN 192.168.N.1/255.255.255.0, ...` (serial `log`, or **System
  Log**). On the USB host it is the DHCP server and, with *Offer default gateway* on, the default
  gateway of the new network adapter (`ipconfig` on Windows, `ip route` on Linux). With the DNS proxy
  on (the default) the unit hands itself out as the DNS server, so `http://router.lan` (or
  `http://<hostname>.lan`) opens the web UI as long as the host asks that DNS server; a host with
  another network connection may ask that connection's DNS server first.

- **Stack:** TinyUSB master @ `9adcc9304f92321432676690a86f895f832700e4` (newer than 0.21.0: NCM `wNdbIn/OutDivisor` = 4,
  required by current Windows 11, and the NCM link-state fixes), vendored and pruned in
  `libraries/TinyUSB_HaLow` with one read-only accessor added. `build.ps1` passes it with
  `--libraries`. The board stays on *USB Mode = Hardware CDC and JTAG*: TinyUSB runs on the OTG
  controller only when enabled at runtime.
- **PHY ownership:** at the very start of `setup()` a boot guard clears the RTC PHY-select bits, so
  USB-Serial/JTAG (USJ) owns the port after any reset. A panic or watchdog reset only resets the CPU
  and leaves the OTG device attached, so when the bits were still set the guard first forces both
  pull-ups off, resets the OTG core and holds D+ low for 100 ms (the host sees an unplug) before
  USJ takes over. With USB networking on, the `usbd` task
  (core 1, priority 10, started after HaLow, Wi-Fi and Ethernet) detaches USJ, calls `usb_new_phy`
  (OTG, internal PHY, device, full speed) and `tusb_init`, then loops `tud_task_ext`. All TinyUSB calls
  are made in that task. A shutdown handler detaches from the host and gives the PHY back to USJ on
  every `esp_restart()`.
- **Descriptors:** bcdUSB 2.01, IAD composite (CDC-ACM interfaces 0-1, NCM 2-3), BOS with a Microsoft
  OS 2.0 descriptor set that gives the NCM function the compatible ID `WINNCM` (Windows 10). VID
  `0x303A` with the **development PID `0x4071`**: request a dedicated PID from Espressif
  (github.com/espressif/usb-pids) before shipping devices. Product "HaLowRouter", serial = base MAC,
  bcdDevice = firmware version (1.2.0 → 0x0120). In `lan` mode the host side of the link uses the
  chip's universal BT MAC (so Linux and Android name the interface `eth*`; `wan` mode differs, see
  [USB uplink](#usb-uplink-phone-as-the-router)); the router side uses a locally administered MAC that
  is checked at boot to differ from every other MAC of the unit.
- **Data path:** an `esp_netif` with the Ethernet netstack and our own driver. Transmit (tcpip thread)
  copies each frame into a 24-entry queue (PSRAM preferred) and wakes the `usbd` task, which packs
  them into NTBs; full queue = drop and count. Receive copies each datagram into an internal-RAM
  buffer and hands it to lwIP. The class at the pinned commit sends the required ZLP after an IN
  transfer that is a multiple of 64 bytes.
- **Link:** up while the host has configured the device and selected the NCM data interface, down on
  suspend/unplug. A TX stall watchdog drops off the bus for 800 ms when frames wait and the host has
  not taken any for 1 s, backing off to 60 s if it repeats; the link stays down until the host has
  enumerated the device again.
- **Console:** log output goes into an 8 KB buffer that the `usbd` task drains to the CDC port whenever
  the device is configured, with or without DTR (pyserial with `dtr=False`, `tools/console.py` and
  `hil.py` open it without). Without DTR, when nobody reads, the newest output replaces the oldest,
  so a terminal opened later first gets up to about 9 KB of recent log lines. With DTR set, command
  replies wait up to 1 s for room. Serial commands work as on USJ. Opening the port at 1200 baud,
  esptool's DTR/RTS reset sequence, the `dfu` command or the web UI's *Reboot for flashing* button
  (`POST /api/usb/flashmode`) reboot the app once with USB networking paused (maintenance boot, a flag
  in RTC memory): USJ comes back and the flash tool runs on that port, where its own reset enters the
  ROM (`arduino-cli upload ... :UploadMode=cdc` waits for the port). The next reset brings USB
  networking back. Three crashes in a row within 2 minutes of boot also keep USJ for one boot (safe mode).
- **DHCP:** the raw lwIP DHCP server (shared with the Ethernet LAN). `usb.offer_gateway = false` clears
  the router option. mDNS does not run on the USB interface (`router.lan` via the DNS proxy does).

### USB uplink (phone as the router)

`usb.mode = "wan"` (**Network → USB network**, *Uplink (WAN)*) turns the roles around: the USB host,
for example an Android phone running [SegAP](https://github.com/oshri-almog/SegAP/wiki/RC32-HaLow-boards-on-USB),
is the router, and the unit gets its internet through it. The user-level description (setup, console,
power, test status) is in [docs/USB.md](https://github.com/oshri-almog/HaLowRouter/wiki/USB-network); this section has the implementation details.
The USB device is the same (NCM + console), but the USB interface is no longer a LAN: no DHCP server,
no `usb` entry in `lans[]`, leases or the client list.

- **Builds:** the default RC32 build (Heltec backend) only. The Morse builds (XIAO,
  `-HalowBackend morse`) keep one uplink and refuse `wan` ("USB uplink needs the Heltec HaLow
  backend"); `sys.caps.usb_modes` lists the modes a build accepts. A stored `wan` that the build
  refuses (a config restored from an RC32) is repaired at boot to the board's default USB mode
  (`lan` on the XIAO, `off` on the RC32 and on a XIAO staging build).
- **Addressing:** `wan.ifs.usb` on **Network → WAN / Uplinks**, like every other uplink. Static (IP,
  netmask, gateway = the USB host, DNS) is what SegAP sets up. With DHCP the unit runs lwIP's own DHCP
  client on the USB interface, started when the host first selects the NCM data interface, and sends
  the hostname (option 12). An unplug only takes the link down: a static address, or a lease still
  valid, stays on the interface, and a lease is re-checked when the host comes back.
- **Uplink engine:** `usb` is one more uplink (`wan.order`, default last). It is present when
  `usb.mode` is `wan` and USB networking is neither paused (maintenance boot, safe mode) nor failed to
  start (`usb.error`), and linked while the host has selected the NCM data interface and the interface
  has an address. Health probes, failover, failback, **Use now** (`iface=usb`) and
  `uplink fault usb ...` work as for the other uplinks.
- **DNS:** a static block's `dns1` / `dns2`; with DHCP the servers of the USB host's lease, recorded by
  the `dns_setserver` wrap also when USB is the only uplink.
- **Admin from the USB host** (`usb.wan_admin`, default on): the web UI and API answer a connection
  from the USB host itself (the uplink's gateway address) to the unit's USB uplink address, also with
  `sys.remote_admin` off (`netUsbWanAdminPeer`: both ends are checked, and only while the uplink has
  an address and a gateway). Hosts behind the phone (its Wi-Fi hotspot, say) keep their own source
  address and still need remote admin. A USB uplink with `wan_admin` on counts as a management path
  for the rule that a unit needs a LAN or a WAN with remote admin.
- **Host MAC:** in `wan` mode the host side of the link gets the BT MAC made locally administered
  (bit 0x02 of the first byte set; bits 2-7 change if that collides with another MAC of the unit).
  Linux's usbnet layer names a CDC-NCM device (a point-to-point device) `usbN` when its MAC is locally
  administered and `ethN` when it is universal, so Android's Ethernet service (which claims `eth*`)
  does not take the link over with its own DHCP client and default route: the phone app owns it. A
  Galaxy S10 (stock kernel) named the link `eth0` in `lan` mode and `usb0` in `wan` mode.
- **Uplink watchdog:** paused while USB is the only present uplink, or, with several, while USB is the
  active one and no other present uplink has a link. A reboot does not bring back an unplugged or
  switched-off phone. The log says `wan: watchdog paused: the only uplink is USB` once; when the
  pause ends the full `sys.wan_watchdog_min` starts again.
- **Status** (`/api/status`): `usb.ip`, `usb.mask`, `usb.gw` (live, `0.0.0.0` without an address),
  `usb.dhcp`, `usb.wan_admin`, `usb.mac`, `usb.host_mac`, `usb.error` and `usb.paused`; the uplink
  itself in `uplinks[]` and `wan` (`iface` `usb`). `sys.mac` is the unit's factory MAC (the same 12 hex
  digits as the USB serial number) and `sys.default_pass` is true while the admin password is
  `admin`, for apps that pair with the unit over USB.
- **Log:** `usb: uplink 10.48.1.2/255.255.255.0 gw 10.48.1.1, ...` or `usb: uplink, DHCP client, ...`
  at boot, then `usb: uplink got 10.48.1.2 gw 10.48.1.1` and `usb: uplink lost address`.
- **Downgrade:** firmware up to 1.5.x knows neither `usb.mode = "wan"` nor `usb` in `wan.order` /
  `wan.ifs`. Its boot repair answers `usb` under `wan` by deleting the port forwards, Ethernet and
  every LAN and WAN address, and `usb.mode = "wan"` by going back to factory settings (only the HaLow
  radio settings, the Wi-Fi AP name and password and the admin login are kept). Only a config that does not use the USB uplink at all (mode not `wan`, `usb` last
  in the order, its `wan.ifs.usb` block the factory one) is saved without `usb` in `wan.order` and
  `wan.ifs` and loads on older firmware as it is. A unit that ever had the USB uplink, for example
  from SegAP's *Phone is the router*, keeps its `wan.ifs.usb` address after the mode changes, so
  before installing 1.5.x or older reset all three on the console:

  ```
  config set {"usb":{"mode":"off"},"wan":{"ifs":{"usb":{"dhcp":true,"ip":"192.168.1.2","mask":"255.255.255.0","gw":"192.168.1.1","dns1":"1.1.1.1","dns2":"8.8.8.8"}}}}
  ```

  (`"lan"` instead of `"off"` keeps the USB network.) If `usb` is not last in `wan.order`, also post
  the order without `usb`, for example `"order":["eth","halow","wifi"]` inside `"wan"`: a name left
  out goes last. Then check that `config` (or `GET /api/config`) no longer names `usb` under `wan`.
