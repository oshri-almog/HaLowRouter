# HaLowRouter

Router firmware with a full web UI for the **Heltec RC32 (HT-RC3268: ESP32-S3R8 + Morse Micro MM6108
Wi-Fi HaLow)**, plus an open-hardware **W5500 Ethernet hat** for it.

Two RC32s make a long-range (sub-GHz, 802.11ah) IP link: plug one into your internet router, put the
other wherever you need a network, and devices there get DHCP, DNS and internet through the HaLow
link. Each unit routes between three interfaces (Wi-Fi HaLow, 2.4 GHz Wi-Fi and Ethernet), and you
choose the role of each one in the browser.

**[Live UI demo](https://oshri-almog.github.io/HaLowRouter/demo/)** · **[Web flasher](https://oshri-almog.github.io/HaLowRouter/)** · **[Setup guide](docs/SETUP.md)** ·
**[Releases](https://github.com/oshri-almog/HaLowRouter/releases)** · **[Hardware](hardware/README.md)** ·
**[Firmware details](firmware/README.md)** · **[USB network](docs/USB.md)** · **[LoRa](docs/LORA.md)** ·
**[Test report](firmware/tests/TEST_REPORT.md)**

[![The web UI in the live demo: click to try it](docs/demo-overview.png)](https://oshri-almog.github.io/HaLowRouter/demo/)

**[Try the live demo](https://oshri-almog.github.io/HaLowRouter/demo/)**: the real web UI running in your browser against a
simulated router (an RC32 base unit, an RC32 with a phone on USB as its router, or a XIAO adapter). Change
settings, save and watch it reboot, scan, ping, upload firmware. Nothing leaves your browser; **Reset demo** starts over.

## Features

- **Any interface can be the uplink (WAN):** Ethernet, 2.4 GHz Wi-Fi client, HaLow client, HaLow
  mesh point or (RC32) a phone or PC on USB; DHCP or static.
- **Several uplinks with failover (RC32):** up to 4 uplinks at once (Ethernet, 2.4 GHz Wi-Fi client,
  HaLow client, USB host) with gateway and internet probes, a priority order and failback.
- **Several BASEs for a remote:** a HaLow client can list up to 4 base stations of the same network
  and moves to the next one when its base loses the link, the gateway or the internet.
- **Every other interface is a routed LAN** with its own subnet, DHCP server and NAT (NAPT).
  Fragmented IPv4 (large UDP, big pings) is reassembled before NAT, so it passes the router too.
- **Wi-Fi HaLow:** access point, client, 802.11s mesh gateway or mesh point; 9 regions; a channel picker
  driven by the radio's regulatory database; 1/2/4/8 MHz; WPA3-SAE or open; TX power limit; mesh peer
  whitelist; scan.
- **Several mesh gateways (RC32):** up to 4 gateways, each with its own uplink, serve one HaLow
  mesh; mesh points use the best gateway with internet and move when it fails.
- **HaLow stations reach each other:** the base station relays traffic between its remotes, as on a
  normal Wi-Fi AP. *Isolate stations* keeps them apart.
- **2.4 GHz Wi-Fi:** AP, client uplink with scan, or both at once.
- **Ethernet on SPI3:** a W5500 (the hat) or a common W5100 module, detected automatically; WAN or LAN,
  with configurable pins and a link speed setting (auto, or forced 100 / 10 Mbit/s).
- **LoRa backup radio (optional):** a Waveshare Core2021-HF-M (LR2021) on the RC32 or a Seeed
  Wio-SX1262 on the XIAO: a range test, a signed backup link (FLRC or LoRa) that shows the other units'
  HaLow state and can reboot them when HaLow is down, or a MeshCore repeater bridged between units
  over the network. See [docs/LORA.md](docs/LORA.md).
- **Location and battery (optional):** with the Heltec GPS hat on the RC32 the overview shows the
  position, satellites and GPS time. GPS time sets the clock when there is no internet. A LiPo cell on
  the hat's battery port shows as voltage and charge. Any NMEA receiver on a serial line also works.
- **TFT display (RC32, optional):** the Heltec RS-T108 1.08" screen on the RC32 header shows the router's
  status on up to 8 pages you build from 67 items; the BOOT button turns pages. See
  [docs/SETUP.md](docs/SETUP.md#tft-display-optional).
- **USB network adapter (optional):** plug a PC, Raspberry Pi or Android phone into the USB-C port and
  it gets a routed LAN (CDC-NCM, about 5 Mbit/s) plus a serial console on the same cable.
- **USB uplink (RC32, optional):** the other way round: a phone or PC on the USB-C port is the
  unit's router, and the unit shares its internet over HaLow. The USB host may manage the unit
  without remote admin. See [docs/USB.md](docs/USB.md).
- **SegAP companion app:** [SegAP](https://github.com/oshri-almog/SegAP/wiki/RC32-HaLow-boards-on-USB), an
  Android hotspot app (root), drives RC32s over USB in both directions: the phone as the RC32's
  router, or the RC32 as an internet source and a way into its HaLow network. It manages the RC32
  and lists the devices of its HaLow network.
- **Network-wide client list and map:** every unit lists every device in the network (HaLow, Wi-Fi,
  Ethernet, USB) with its hostname and the router it is connected through; the units share their lists
  over UDP. While the Clients page is open, the map shows each link's ping time and, on wireless
  links, the signal from both ends.
- **Router services:** port forwarding (16 TCP/UDP rules), DNS proxy with local names (`router.lan`,
  `<device>.lan`), mDNS, NTP, uplink watchdog, HaLow link watchdog.
- **Admin:** Basic auth (failed logins blocked per address), CSRF and DNS-rebinding protection, remote admin
  off by default (optionally limited to listed networks), OTA firmware update, config backup/restore, factory reset (web, button or serial), system
  log, ping, serial console. Saved passwords are never shown again.
- **Signed management (1.9):** paired with the SegAP management server, a unit takes requests signed with
  its own key from wherever the server reaches it, over HaLow through the AP above it too, without remote
  admin; secrets cross the network encrypted. A config change can wait for a confirm and goes back by
  itself without one, and a new firmware image rolls back unless it proves healthy. From 1.10 the unit on a
  phone's or router's USB can tunnel the server's signed requests to units that cannot be reached by address,
  and the server can upload firmware images (signed, hash checked before anything is switched). See
  [docs/MGMT.md](docs/MGMT.md).
- **Quick Setup presets:** base station, second BASE station, remote/client, remote with Wi-Fi
  backup, Wi-Fi uplink, mesh gateway, mesh point.
- **Web flasher with settings:** pick the hardware, then keep the board's settings, flash factory
  settings or fill in your own settings in the browser before flashing. It never erases the chip, and
  writes back an RC32's HaLow license if it is missing (looked up at Heltec by chip ID).

## Quick start

1. Open the **[web flasher](https://oshri-almog.github.io/HaLowRouter/)** in desktop Chrome or Edge,
   pick the hardware, optionally fill in all the settings first (they are flashed with the
   firmware), connect the board over USB-C and click **Connect & install**.
2. Join the Wi-Fi network `HaLowRouter-XXXX` (password `halowsetup`) and open http://192.168.4.1/
   (login `admin` / `admin`).
3. Set your HaLow **region**, change the passwords, and pick a role in **Quick Setup**: *Base station*
   on the unit with internet, *Remote / client* on the other.

The [setup guide](docs/SETUP.md) covers the hat, flashing options, every page of the UI, updates and
troubleshooting.

To update a running unit, open **Backup & Firmware → Firmware upgrade** and press **Install** (from
v1.4.0 the unit fetches the newest stable release for its board from GitHub, and can do it nightly by
itself), or upload the release's `HaLowRouter-vX.Y.Z.bin` there. Settings are kept. Never upload a `*-xiao*.bin` file to an RC32: units on v1.1.0
or older accept it and lose HaLow, Wi-Fi and Ethernet until they are reflashed over USB on site.

```
 Internet router ──eth── [RC32 Base station] ))) HaLow 902-928 MHz ((( [RC32 Remote] ──eth/Wi-Fi── devices
```

## W5500 Ethernet hat

A 23.8 × 31 mm, 2-layer, hand-solderable board that plugs onto the RC32 and carries an NXG-W5500-MOD
(W5500 + RJ45). It has an optional on-board 3.3 V LDO. The KiCad 10 project, Gerbers, schematic,
assembly drawing, a 1:1 fit-check print and the generator script are in [hardware/](hardware/README.md).

**Built and tested:** the v1.0 board was fabricated (with its SMD parts assembled by the board house) and
works on three RC32s: the W5500 is detected, links at 100 Mbit/s full duplex, serves DHCP to a PC and
routes it to the internet over HaLow. Bridge the power jumper **JP1** (pads 1–2) before use: without
it the module gets no power.

<img src="hardware/docs/hat_top_render.png" alt="W5500 hat, top render" width="320"> <img src="hardware/docs/hat_bottom_render.png" alt="W5500 hat, bottom render" width="320">

## Project status

| Area | Status |
|---|---|
| HaLow, 2.4 GHz Wi-Fi, routing, DHCP, DNS, port forwarding, OTA, web UI | Tested on two RC32 units with a hardware-in-the-loop suite (13 groups in v1.2.0, plus groups for the v1.3.0 features below, and a XIAO as a third HaLow station). Results and known failures are in the [test report](firmware/tests/TEST_REPORT.md). |
| Internet through a two-unit HaLow link | Tested: DHCP, DNS, ping and HTTP through both units' NAT. About 1 Mbit/s HTTP at 4-8 MHz on a bench. |
| W5500 Ethernet | **Tested and working on hardware (v1.8.0):** three RC32s with the W5500 hat, each cabled to a Windows 11 PC, ran a 27-test Ethernet matrix: 76 of 78 run passed (one test needs a board without a hat and was skipped). Covered: detection (auto and forced), link speed and duplex matching the PC, DHCP (same address after a router reboot), ping (100/100; about 1 ms or less on two of the three PC adapters), web UI and API (about 0.75 MB/s), DNS proxy, the client list, routing to the HaLow AP, to another HaLow station and to the internet (2.8 to 4.4 Mbit/s HTTPS), Ethernet LAN and USB LAN at once, 300 web requests with 1400-byte pings in parallel, a router reboot, HaLow off (LAN keeps working) and all three link speeds. The 2 failures: a constant 12 ms ping that followed one PC adapter across two boards, and one load run (1 web error, 5 of 120 pings lost) that passed when repeated. Ethernet as a **static** WAN kept its address at forced 10 Mbit/s and at auto on two boards; on one, at 10 Mbit/s with link-local addresses, the gateway check answered and the PC pinged the unit 10 of 10. **Not tested:** a DHCP WAN and internet through an Ethernet WAN (no router on the Ethernet side of the bench), a cable pull, the W5500 sharing the bus with LoRa. Details in the [test report](firmware/tests/TEST_REPORT.md#v180-runs-2026-12-20). |
| W5100 Ethernet (v1.1.0) | Tested on a red W5100 module wired to an RC32: auto-detect and forced mode, LAN and static WAN, ping, DNS, web UI, OTA update over Ethernet, 8 and 13 MHz SPI, 10/10 cold boots, 100 Mbit/s UDP floods, module power loss (recovered through /RESET) and cable unplug on the WAN (down after 30 s, up on replug), and a PC on the W5100 LAN getting a DHCP lease and reaching the internet through both units' NAT and the HaLow link (about 1.3 Mbit/s HTTPS), with no driver errors. |
| USB network adapter (v1.2.0) | Off by default. Tested on an RC32 with Windows 11 (no driver install; DHCP, DNS, internet through the HaLow link at about 4 Mbit/s, *Offer default gateway* on and off, 15/15 HIL `usb` checks) and with an Android phone on a powered OTG cable (shown as Ethernet, used for internet). Flashing without the buttons (1200-baud touch, `dfu`, *Reboot for flashing*, `arduino-cli ... UploadMode=cdc`) and the boot-loop safe mode tested on an RC32. **Not tested:** Linux / Raspberry Pi, Windows 10, macOS. |
| Seeed XIAO ESP32S3 + Wi-Fi HaLow Module (v1.2.0) | Separate build (`build.ps1 -Board xiao`): a USB HaLow adapter (HaLow client uplink, USB network LAN, 2.4 GHz Wi-Fi off, regions US/CA/AU) on a license-free Morse Micro driver backend. Tested on one XIAO (region US) with an earlier 1.2.0 build, before the DHCP address memory was added: flashed with esptool without pressing the buttons, joined an RC32 base station as a HaLow client with the 2.4 GHz radio off, USB network on Windows 11 (14 `usb` checks of the hardware-in-the-loop suite passed; the internet check was skipped), *Reboot for flashing*, and recovery after the base station rebooted. **Not tested:** Android and Linux hosts, web OTA on the XIAO, the HaLow crash-loop guard. See [firmware/README.md](firmware/README.md#seeed-xiao-esp32s3--wi-fi-halow-module). |
| Several uplinks (v1.3.0) | RC32, Heltec backend; the Morse builds keep one uplink. Tested on an RC32: a full hardware-in-the-loop run (240 checks passed) and the uplink failover tests T0-T15, slow cases included. **Not tested:** T14, which needs a PC cabled to the W5100. |
| Several BASEs (v1.3.0) | Every build. Tested on two RC32 units and a XIAO as the remote: 150 checks passed in tiers e0, e0c and two (the 2 failures were a static USB address on the test PC) and 72 of 72 in tier f (remote on the RC32 Morse build). |
| Several mesh gateways (v1.3.0) | RC32, Heltec backend. Tested on two RC32 units: one numbered gateway with a mesh point (tier A, final build): 35 checks passed, 2 failed (A3b: the serial test path does not cover that web route). Two numbered gateways on one mesh (tier B): 7 of 7 passed. **Not tested:** three or four gateways, a mesh with more than two units. |
| HaLow station relay, *Isolate stations* (v1.3.0) | Heltec backend, HaLow AP mode. The hardware-in-the-loop suite has a `relay` group (one station pings another with *Isolate stations* off and on). **No recorded result yet.** |
| Web flasher settings image (v1.3.0) | Checked by `firmware/tools/flasher_test.js` and on an RC32: settings images of one and of two chunks were written and loaded by the firmware. **Not tested:** the settings image on a XIAO. |
| XIAO + Elecrow HaLow module (v1.3.0) | Separate build (`build.ps1 -Board xiao -XiaoModule elecrow`). Tested on one unit: HaLow client of an RC32 base station, USB network on Windows 11 (19 checks of the `validate_morse` and `usb` groups passed, internet included). The v1.8.0 release image went on over the web upload and passed a 22-check smoke test, 10 minutes stable included ([test report](firmware/tests/TEST_REPORT.md#v180-runs-2026-12-20)). **Not tested:** Android and Linux hosts. |
| Online firmware update, automatic updates (v1.4.0) | Every build. Tested on an RC32 base station with a test image reporting 1.1.99: the check found the v1.3.0 release in 2 s, **Install** downloaded it (2.28 MB in 6 s) and flashed it with all 114 settings kept, and the automatic update installed it by itself inside its hour window. **Not tested on hardware:** the no-internet message (mock server only) and the rule that skips a version that did not start; an online install on a XIAO was tested with v1.5.0 (settings kept). |
| LoRa (v1.5.0) | Optional, off by default. Tested on two RC32s with Core2021 modules (LR2021) about 1 m apart: ping 5/5 both ways, the FLRC backup link at 260 and 1300 kb/s with status, HaLow and reboot commands, wrong-key rejection, the link on LoRa, MeshCore neighbours, and the MeshCore bridge over HaLow (radios on different frequencies, neighbours seen only via the bridge); 110 of 110 reboots brought the radio up. An RC32 and a XIAO with a Wio-SX1262 talked on ping, the LoRa link and MeshCore with the XIAO's HaLow off. **Limits:** on the XIAO the running Seeed HaLow module holds the shared MISO line, so LoRa works only with HaLow off there. **Not tested:** range, a W5500 sharing the bus with LoRa. Details in [docs/LORA.md](docs/LORA.md#hardware-test-status). |
| USB uplink (v1.6.0) | RC32, Heltec backend. Tested on two RC32s with a Galaxy S10 (Android 12, root) running SegAP: *RC32 is the router* (USB LAN, also with an RC32 still on 1.5.0), the switch to *Phone is the router* from the app (static 10.48.2.2/24, link up about 4 s after the RC32 enumerated, ping about 2 ms), the USB uplink healthy with internet as backup behind a Wi-Fi client uplink, and the RC32's admin API answering the phone over USB through `usb.wan_admin`. The boot loop with Wi-Fi off found there is fixed; the fixed build ran past 170 s with Wi-Fi off. **Not tested:** a DHCP client on the USB uplink, a PC as the USB host, failover onto USB on hardware, two RC32s on a hub. Details in [docs/USB.md](docs/USB.md#hardware-test-status). |
| Location (GPS) and battery (v1.6.0) | Optional; GPS on by default on the RC32. **No recorded hardware test yet** of the GPS hat or the battery measurement. |
| Web flasher license restore (v1.6.0) | Checked by `firmware/tools/flasher_test.js`. **No recorded run yet** on a board with an erased license. |
| Link status on the Clients map (v1.7.0) | Tested on two RC32s (Heltec backend, one HaLow AP and one station) running pre-release builds of 1.7.0 (the same code), with a XIAO on 1.6.0 as a second station: both signal readings and the ping time on the RC32-to-RC32 HaLow link (the XIAO showed the AP's side only), the ping to USB hosts (a PC, a Galaxy S10, a Galaxy Tab S8 Ultra), no reply shown for an uplink gateway that was not there, and one viewer's watch reaching the other RC32. The page was checked in Edge on a PC and on the tablet, and with SegAP's map on the S10. **Not tested:** the release images themselves on a board, mesh links, a Wi-Fi client uplink, Ethernet links, the XIAO and Morse builds running 1.7.0, a 1.5.x unit in the network, many devices at once, `hil.py`. Details in the [test report](firmware/tests/TEST_REPORT.md#v170-runs-2026-12-09). |
| HaLow client recovery (v1.7.1) | A six-unit test matrix on v1.7.0 (four RC32s, two XIAOs) found an RC32 station that stayed disconnected after about 1 BASE restart in 23. Tested with builds of the fix on three RC32 stations and a XIAO: a forced stall re-associated in about 3 minutes; with the BASE off for 13 minutes the station with HaLow as its only uplink restarted at about 10 minutes, while the station whose link was forgotten after a config save and the one with a working Wi-Fi backup only re-associated; 8 of 8 BASE restarts recovered. The release images ran on three RC32s and both XIAOs, and a forced stall on the RC32 release image re-associated in 196 s. **Not tested:** a stall that happens by itself on 1.7.1, the RC32 Morse build with the fix, the Elecrow XIAO with its BASE off, the 10- and 30-minute repeats, the 3-restart cap, `hil.py`. Details in the [test report](firmware/tests/TEST_REPORT.md#v171-runs-2026-12-16-to-2026-12-17). |
| Signed management, masked secrets, commit-confirm, firmware verify (v1.9.0) | Every build (Elecrow and RC32-Morse built, not run). Tested on two RC32s and two XIAOs with `hil.py mgmt` and `tools/mgmt_ref.py` as the server: the shared vectors on every unit (`mgmt selftest`), signed requests from a station's uplink side through its HaLow AP (unsigned still 403), every pairing path and the 30-minute parent window with its refusals, the request attacks (replay, expired and evicted nonces, forms, `plain`, NUL bytes, duplicate keys, tampering, wrong kid), masking and the web UI's round trip, encrypted secrets and exports, rev / if_rev / check, commit-confirm (a wrong HaLow password reverted by itself and the station came back over HaLow; revert after 3 boots), a signed factory reset, and firmware on trial (kept after 60 s healthy, or after a confirm; a broken image rolled back by itself). **Not tested:** the app-level rollback fallback (these bootloaders all roll back), an online install that downloads, the NVS-full refusal, the GPS fields, pairing through SegAP or the management server, an AP with 6 stations. Details in the [test report](firmware/tests/TEST_REPORT.md#v190-runs-2026-12-23). |
| W5500 hat PCB (v1.0) | **Fabricated, tested and working.** Boards made by JLCPCB with the SMD parts assembled there (`hardware/fab/jlc/`); headers and the W5500 module hand-soldered. Fitted on three RC32s, all three work (see W5500 Ethernet above). JP1 must be bridged (pads 1–2) or the module is unpowered. One of the bench's NXG-W5500-MOD modules was faulty (links, but never answers on SPI); the fault followed the module across boards. |
| IPv4 fragment reassembly (v1.8.0) | Every build. Tested on three RC32s and through the HaLow AP: pings of 12000 bytes to the router over Ethernet and 4000 bytes over USB, 4000 bytes to the HaLow AP (19 of 20) and to another HaLow station (20 of 20), and 3000 bytes to the internet through two NATs (20 of 20); tested with ICMP only; in a separate run, 60 pings of 15 KB with web traffic in parallel (60 of 60, at least 86 KB of internal RAM kept free); larger than 16 KB is dropped and counted (`ipfrag` in the status). Before the fix, 4000-byte pings to the router were all lost (0 of 20, also over USB). |
| TFT display, RS-T108 (v1.8.0) | RC32 only, off by default. On an RC32 HaLow AP with six stations and its 2.4 GHz Wi-Fi off, the firmware drove the panel for 12 minutes (132 frames, none skipped, about 72 KB of internal RAM free); with Wi-Fi on, free RAM stayed under 60 KB and drawing stayed paused (reported in the display development session). The picture on the panel is not part of this record. 17 of 17 display and link-speed validation cases gave the expected answer on an RC32. **Not tested:** the BOOT button and the sleep timer over a long run, the display together with GPS on one unit. |

## Repository layout

| Path | Contents |
|---|---|
| `firmware/HaLowRouter/` | Arduino sketch (C++): config, network manager, DNS proxy, port forwarding, web server |
| `firmware/web/index.html` | The web UI (single file, embedded gzipped into the firmware) |
| `firmware/build.ps1` | Windows build/flash script: fetches arduino-cli, the Heltec core and the toolchain |
| `firmware/boards/xiao/` | XIAO ESP32S3 board files: variant header, partition table, the module's Morse Micro BCF |
| `firmware/boards/xiao-elecrow/` | Variant header for the XIAO with the Elecrow Wi-Fi HaLow module (its pin map) |
| `firmware/libraries/` | Vendored, pruned TinyUSB (USB network adapter), passed to the build with `--libraries` |
| `firmware/tools/` | UI embedder, mock API server, demo builder, web flasher staging, serial console |
| `firmware/tests/` | Hardware-in-the-loop test suite, logs and test report |
| `hardware/` | W5500 hat: KiCad project, Gerbers, PDFs, renders, generator script |
| `docs/` | Setup guide, the web flasher and the live UI demo (GitHub Pages) |

## Building

```powershell
cd firmware
.\build.ps1             # first run downloads the toolchain, then compiles
.\build.ps1 -Port COM5  # compile and flash
.\build.ps1 -Board xiao # Seeed XIAO ESP32S3 + Wi-Fi HaLow Module build
```

Details, the Arduino IDE route and the source layout are in [firmware/README.md](firmware/README.md).

## Credits and license

Built on Heltec's [ESP_HaLow](https://github.com/HelTecAutomation/ESP_HaLow) Arduino core, which includes
Morse Micro's HaLow driver and Espressif's ESP-IDF. Release binaries contain those components under their
own licenses. The USB network adapter uses [TinyUSB](https://github.com/hathach/tinyusb) (MIT). The web flasher uses [ESP Web Tools](https://esphome.github.io/esp-web-tools/).

The firmware, tools, documentation and hardware design in this repository are released under the
[MIT License](LICENSE).

Wi-Fi HaLow operates in licence-exempt sub-GHz bands whose rules differ by country. You are responsible
for selecting the correct region and complying with local regulations.
