# HaLowRouter

Router firmware with a full web UI for the **Heltec RC32 (HT-RC3268: ESP32-S3R8 + Morse Micro MM6108
Wi-Fi HaLow)** and the **Seeed XIAO ESP32S3** with a Wi-Fi HaLow module, plus an open-hardware **W5500 Ethernet hat**
for the RC32.

Two RC32s make a long-range (sub-GHz, 802.11ah) IP link: plug one into your internet router, put the
other wherever you need a network, and devices there get DHCP, DNS and internet through the HaLow
link. Each unit routes between three interfaces (Wi-Fi HaLow, 2.4 GHz Wi-Fi and Ethernet), and you
choose the role of each one in the browser.

**[Wiki](https://github.com/oshri-almog/HaLowRouter/wiki)**: hardware, flashing, setup, every page of the web UI, every
feature · **[Live UI demo](https://oshri-almog.github.io/HaLowRouter/demo/)** · **[Web flasher](https://oshri-almog.github.io/HaLowRouter/)** ·
**[Releases](https://github.com/oshri-almog/HaLowRouter/releases)**

[![The web UI in the live demo: click to try it](docs/demo-overview.png)](https://oshri-almog.github.io/HaLowRouter/demo/)

**[Try the live demo](https://oshri-almog.github.io/HaLowRouter/demo/)**: the real web UI running in your browser against a
simulated router (an RC32 base unit, an RC32 with a phone on USB as its router, or a XIAO adapter). Nothing leaves
your browser; **Reset demo** starts over.

## Capabilities

- **Any interface can be the uplink:** Ethernet, 2.4 GHz Wi-Fi client, HaLow client, HaLow mesh point or (RC32) a
  phone or PC on USB; on the RC32, up to 4 uplinks at once with probes, failover and failback.
- **Wi-Fi HaLow:** access point, client, 802.11s mesh gateway or mesh point, 9 regions, 1/2/4/8 MHz, WPA3-SAE; a
  remote can fail over between up to 4 base stations, and a mesh can have up to 4 gateways.
- **Routed LANs:** every other interface is a LAN with its own subnet, DHCP and NAT (one that lets direct connections of
  Tailscale, WebRTC calls and games through); a LAN for guests or cameras can be kept apart from the others, and the
  2.4 GHz access point can block devices; port forwarding, a DNS proxy with local names, mDNS and NTP.
- **A network-wide client list and map:** every unit lists every device in the network, with the signal and ping of
  each link.
- **USB:** the USB-C port as a network adapter for a PC or phone, or (RC32) a phone or PC as the unit's router, as
  [SegAP](https://github.com/oshri-almog/SegAP/wiki/RC32-HaLow-boards-on-USB) does.
- **Options:** Ethernet (the W5500 hat or a W5100 module), a LoRa backup radio, a GPS hat with battery status (or the
  position from the device on USB), a TFT display.
- **Admin:** online firmware updates (automatic if you like), backup and restore, remote admin off by default, and
  signed management by the SegAP management server, with changes and firmware that roll back by themselves.
- **Web flasher:** flash from the browser, keeping the board's settings or filling in your own first; it never erases
  the chip.

Every feature in detail: [Features](https://github.com/oshri-almog/HaLowRouter/wiki/Features).

## Hardware

| Board | Build | |
|---|---|---|
| Heltec RC32 | Default (Heltec HaLow backend) | Every feature |
| Heltec RC32 | Morse backend | One uplink, no USB uplink |
| Seeed XIAO ESP32S3 + Wi-Fi HaLow Module | XIAO | A USB HaLow adapter |
| Seeed XIAO ESP32S3 + Elecrow Wi-Fi HaLow module | XIAO Elecrow | A USB HaLow adapter |

The **W5500 Ethernet hat** is a 23.8 × 31 mm, 2-layer, hand-solderable board that plugs onto the RC32; it is built and
tested working on three RC32s. Its KiCad project, Gerbers, BOM and assembly notes are in [hardware/](hardware/README.md).
What you need and the optional modules: [Hardware](https://github.com/oshri-almog/HaLowRouter/wiki/Hardware) and
[Ethernet hat and add-ons](https://github.com/oshri-almog/HaLowRouter/wiki/Ethernet-hat-and-add-ons).

<img src="hardware/docs/hat_top_render.png" alt="W5500 hat, top render" width="260"> <img src="hardware/docs/hat_bottom_render.png" alt="W5500 hat, bottom render" width="260">

## Quick start

1. Open the **[web flasher](https://oshri-almog.github.io/HaLowRouter/)** in desktop Chrome or Edge, pick the hardware,
   connect the board over USB-C and click **Connect & install**.
2. Join the Wi-Fi network `HaLowRouter-XXXX` (password `halowsetup`) and open http://192.168.4.1/ (login `admin` /
   `admin`).
3. Set your HaLow **region**, change the passwords, and pick a role in **Quick Setup**: *Base station* on the unit
   with internet, *Remote / client* on the other.

```
 Internet router ──eth── [RC32 Base station] ))) HaLow 902-928 MHz ((( [RC32 Remote] ──eth/Wi-Fi── devices
```

The wiki walks through [flashing](https://github.com/oshri-almog/HaLowRouter/wiki/Flashing-the-firmware), the
[first setup](https://github.com/oshri-almog/HaLowRouter/wiki/First-setup), the
[web UI](https://github.com/oshri-almog/HaLowRouter/wiki/Web-UI-guide) and
[updating](https://github.com/oshri-almog/HaLowRouter/wiki/Updating-backup-and-recovery). What is tested on hardware:
[Test status](https://github.com/oshri-almog/HaLowRouter/wiki/Test-status).

## Repository

| Path | Contents |
|---|---|
| [`firmware/`](firmware/README.md) | The firmware (Arduino, C++), its web UI, the build script, tools and the hardware-in-the-loop tests; its README is the developer reference |
| [`hardware/`](hardware/README.md) | The W5500 hat: KiCad project, Gerbers, PDFs, renders, generator script |
| [`docs/`](docs/) | The web flasher and the live UI demo (GitHub Pages), and the [signed management protocol](docs/MGMT.md) |
| [`CHANGELOG.md`](CHANGELOG.md) | Every release |

Build on Windows with `firmware\build.ps1` (`-Port COM5` to flash, `-Board xiao` for the XIAO): see
[Building from source](https://github.com/oshri-almog/HaLowRouter/wiki/Building-from-source).

## Future features

Ideas for future versions. None of these are in the firmware yet, and there are no dates:

- **Reticulum:** support for the [Reticulum](https://reticulum.network/) network stack, as a client or a gateway.
- **Zigbee and Thread:** as a client or a gateway. The ESP32-S3 has no 802.15.4 radio, so this needs
  extra radio hardware.
- **ESP-NOW:** as a client or a gateway for ESP-NOW devices.
- **Community requests:** other features that users ask for. Suggest one by opening an
  [issue](https://github.com/oshri-almog/HaLowRouter/issues).

### Funding needed

Adding new support to this project requires funding. It pays for:

- **AI credits** used to develop the new features.
- **Hardware** (boards, radio modules and accessories) to develop and test them on.

**Donate with Bitcoin** (Bitcoin network only):

```
bc1q4k3rq77p53gj8c92789mrc4t92hp73zqrldvfe
```

**Gift a Claude subscription:** buy one at [claude.ai/gift](https://claude.ai/gift) and have it emailed to
[Sponsorships.GitHub@almog.me](mailto:Sponsorships.GitHub@almog.me). Please don't post gift links in public issues.

To fund a specific feature or donate hardware, please open an
[issue](https://github.com/oshri-almog/HaLowRouter/issues) and say which feature you are interested in.

## Credits and license

Built on Heltec's [ESP_HaLow](https://github.com/HelTecAutomation/ESP_HaLow) Arduino core, which includes
Morse Micro's HaLow driver and Espressif's ESP-IDF. Release binaries contain those components under their
own licenses. The USB network adapter uses [TinyUSB](https://github.com/hathach/tinyusb) (MIT). The web flasher uses [ESP Web Tools](https://esphome.github.io/esp-web-tools/).

The firmware, tools, documentation and hardware design in this repository are released under the
[MIT License](LICENSE).

Wi-Fi HaLow operates in licence-exempt sub-GHz bands whose rules differ by country. You are responsible
for selecting the correct region and complying with local regulations.
