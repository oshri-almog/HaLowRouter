# HaLowRouter

Router firmware with a full web UI for the **Heltec RC32 (HT-RC3268: ESP32-S3R8 + Morse Micro MM6108
Wi-Fi HaLow)**, plus an open-hardware **W5500 Ethernet hat** for it.

Two RC32s make a long-range (sub-GHz, 802.11ah) IP link: plug one into your internet router, put the
other wherever you need a network, and devices there get DHCP, DNS and internet through the HaLow
link. Each unit routes between three interfaces (Wi-Fi HaLow, 2.4 GHz Wi-Fi and Ethernet), and you
choose the role of each one in the browser.

**[Live UI demo](https://oshri-almog.github.io/HaLowRouter/demo/)** · **[Web flasher](https://oshri-almog.github.io/HaLowRouter/)** · **[Setup guide](docs/SETUP.md)** ·
**[Releases](https://github.com/oshri-almog/HaLowRouter/releases)** · **[Hardware](hardware/README.md)** ·
**[Firmware details](firmware/README.md)** · **[Test report](firmware/tests/TEST_REPORT.md)**

![Overview page](docs/screenshots/01-overview.png)

## Features

- **Any interface can be the uplink (WAN):** Ethernet, 2.4 GHz Wi-Fi client, HaLow client or HaLow
  mesh point; DHCP or static.
- **Every other interface is a routed LAN** with its own subnet, DHCP server and NAT (NAPT).
- **Wi-Fi HaLow:** access point, client, 802.11s mesh gateway or mesh point; 9 regions; a channel picker
  driven by the radio's regulatory database; 1/2/4/8 MHz; WPA3-SAE or open; TX power limit; mesh peer
  whitelist; scan.
- **2.4 GHz Wi-Fi:** AP, client uplink with scan, or both at once.
- **Ethernet on SPI3:** a W5500 (the hat) or a common W5100 module, detected automatically; WAN or LAN,
  with configurable pins.
- **USB network adapter (optional):** plug a PC, Raspberry Pi or Android phone into the USB-C port and
  it gets a routed LAN (CDC-NCM, about 5 Mbit/s) plus a serial console on the same cable.
- **Network-wide client list:** every unit lists every device in the network (HaLow, Wi-Fi, Ethernet)
  with its hostname and the router it is connected through; the units share their lists over UDP.
- **Router services:** port forwarding (16 TCP/UDP rules), DNS proxy with local names (`router.lan`,
  `<device>.lan`), mDNS, NTP, uplink watchdog, HaLow link watchdog.
- **Admin:** Basic auth, CSRF and DNS-rebinding protection, remote admin off by default, OTA firmware
  update, config backup/restore, factory reset (web, button or serial), system log, ping, serial console.
- **Quick Setup presets:** base station, remote/client, Wi-Fi uplink, mesh gateway, mesh point.

## Quick start

1. Open the **[web flasher](https://oshri-almog.github.io/HaLowRouter/)** in desktop Chrome or Edge,
   connect the RC32 over USB-C and click **Connect & install**.
2. Join the Wi-Fi network `HaLowRouter-XXXX` (password `halowsetup`) and open http://192.168.4.1/
   (login `admin` / `admin`).
3. Set your HaLow **region**, change the passwords, and pick a role in **Quick Setup**: *Base station*
   on the unit with internet, *Remote / client* on the other.

The [setup guide](docs/SETUP.md) covers the hat, flashing options, every page of the UI, updates and
troubleshooting.

```
 Internet router ──eth── [RC32 Base station] ))) HaLow 902-928 MHz ((( [RC32 Remote] ──eth/Wi-Fi── devices
```

## Screenshots

| | | |
|---|---|---|
| [![Overview](docs/screenshots/01-overview.png)](docs/screenshots/01-overview.png) Overview | [![Clients](docs/screenshots/02-clients.png)](docs/screenshots/02-clients.png) Clients & Leases | [![Quick Setup](docs/screenshots/03-quick-setup.png)](docs/screenshots/03-quick-setup.png) Quick Setup |
| [![HaLow](docs/screenshots/04-halow.png)](docs/screenshots/04-halow.png) Wi-Fi HaLow | [![Wi-Fi](docs/screenshots/05-wifi.png)](docs/screenshots/05-wifi.png) Wi-Fi 2.4 GHz | [![Ethernet](docs/screenshots/06-ethernet.png)](docs/screenshots/06-ethernet.png) Ethernet |
| [![WAN](docs/screenshots/07-wan.png)](docs/screenshots/07-wan.png) WAN / Uplink | [![DHCP](docs/screenshots/08-dhcp-dns.png)](docs/screenshots/08-dhcp-dns.png) DHCP & DNS | [![Port forwarding](docs/screenshots/09-port-forwarding.png)](docs/screenshots/09-port-forwarding.png) Port Forwarding |
| [![System](docs/screenshots/10-system.png)](docs/screenshots/10-system.png) System | [![Backup](docs/screenshots/11-backup-firmware.png)](docs/screenshots/11-backup-firmware.png) Backup & Firmware | [![Diagnostics](docs/screenshots/12-diagnostics.png)](docs/screenshots/12-diagnostics.png) Diagnostics |
| [![Log](docs/screenshots/13-log.png)](docs/screenshots/13-log.png) System Log | [![Dark mode](docs/screenshots/01-overview-dark.png)](docs/screenshots/01-overview-dark.png) Dark mode | |

**Try it: [live demo of the web UI](https://oshri-almog.github.io/HaLowRouter/demo/).** It is the real UI running in your browser against a
simulated router (an RC32 base unit or a XIAO adapter): change settings, save and watch it reboot,
scan, ping, upload firmware. Nothing leaves your browser; **Reset demo** starts over.

The screenshots show the real UI served by `firmware/tools/mock_server.py` with sample data. Run
`python firmware/tools/screenshots.py` to regenerate them.

## W5500 Ethernet hat

A 23.8 × 31 mm, 2-layer, hand-solderable board that plugs onto the RC32 and carries an NXG-W5500-MOD
(W5500 + RJ45). It has an optional on-board 3.3 V LDO. The KiCad 10 project, Gerbers, schematic,
assembly drawing, a 1:1 fit-check print and the generator script are in [hardware/](hardware/README.md).

<img src="hardware/docs/hat_top_render.png" alt="W5500 hat, top render" width="320"> <img src="hardware/docs/hat_bottom_render.png" alt="W5500 hat, bottom render" width="320">

## Project status

| Area | Status |
|---|---|
| HaLow, 2.4 GHz Wi-Fi, routing, DHCP, DNS, port forwarding, OTA, web UI | Tested on two RC32 units with a hardware-in-the-loop suite (11 groups, all passing). See the [test report](firmware/tests/TEST_REPORT.md). |
| Internet through a two-unit HaLow link | Tested: DHCP, DNS, ping and HTTP through both units' NAT. About 1 Mbit/s HTTP at 4-8 MHz on a bench. |
| W5500 Ethernet | Firmware support complete, and absence detection tested. **Not yet verified on hardware**: the test module didn't answer on SPI. |
| W5100 Ethernet (v1.1.0) | Tested on a red W5100 module wired to an RC32: auto-detect and forced mode, LAN and static WAN, ping, DNS, web UI, OTA update over Ethernet, 8 and 13 MHz SPI, 10/10 cold boots, 100 Mbit/s UDP floods, module power loss (recovered through /RESET) and cable unplug on the WAN (down after 30 s, up on replug), and a PC on the W5100 LAN getting a DHCP lease and reaching the internet through both units' NAT and the HaLow link (about 1.3 Mbit/s HTTPS), with no driver errors. |
| USB network adapter (v1.2.0) | Firmware complete and builds; **hardware tests pending** (Windows 11, Android, Linux; Windows 10 best effort). Off by default. |
| Seeed XIAO ESP32S3 + Wi-Fi HaLow Module (v1.2.0) | Separate build (`build.ps1 -Board xiao`): a USB HaLow adapter (HaLow client uplink, USB network LAN, 2.4 GHz Wi-Fi off, regions US/CA/AU) on a license-free Morse Micro driver backend. Builds and passes the compile-only checks; **hardware tests pending**. See [firmware/README.md](firmware/README.md#seeed-xiao-esp32s3--wi-fi-halow-module). |
| W5500 hat PCB (v1.0) | Design passes ERC/DRC. **Not yet fabricated.** Do the paper fit check before ordering. |

## Repository layout

| Path | Contents |
|---|---|
| `firmware/HaLowRouter/` | Arduino sketch (C++): config, network manager, DNS proxy, port forwarding, web server |
| `firmware/web/index.html` | The web UI (single file, embedded gzipped into the firmware) |
| `firmware/build.ps1` | Windows build/flash script: fetches arduino-cli, the Heltec core and the toolchain |
| `firmware/boards/xiao/` | XIAO ESP32S3 board files: variant header, partition table, the module's Morse Micro BCF |
| `firmware/libraries/` | Vendored, pruned TinyUSB (USB network adapter), passed to the build with `--libraries` |
| `firmware/tools/` | UI embedder, mock API server, screenshot script, serial console |
| `firmware/tests/` | Hardware-in-the-loop test suite, logs and test report |
| `hardware/` | W5500 hat: KiCad project, Gerbers, PDFs, renders, generator script |
| `docs/` | Setup guide, screenshots, the web flasher and the live UI demo (GitHub Pages) |

## Building

```powershell
cd firmware
.\build.ps1             # first run downloads the toolchain, then compiles
.\build.ps1 -Port COM5  # compile and flash
.\build.ps1 -Board xiao # Seeed XIAO ESP32S3 + Wi-Fi HaLow Module build (hardware tests pending)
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
