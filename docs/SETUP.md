# HaLowRouter setup guide

This guide takes you from a bare Heltec RC32 to a working long-range link, and explains every page of the
web UI.

- [1. What you need](#1-what-you-need)
- [2. Build the W5500 Ethernet hat (optional)](#2-build-the-w5500-ethernet-hat-optional)
- [3. Flash the firmware](#3-flash-the-firmware)
- [4. First login](#4-first-login)
- [5. Choose a setup](#5-choose-a-setup)
- [6. The web UI, page by page](#6-the-web-ui-page-by-page)
- [7. Updating, backup and recovery](#7-updating-backup-and-recovery)
- [8. Troubleshooting](#8-troubleshooting)

## 1. What you need

| Item | Notes |
|---|---|
| Heltec **RC32** (HT-RC3268: ESP32-S3R8 + MM6108 HaLow) | One per site. A point-to-point link needs two. |
| HaLow antenna for your band | **Never transmit without an antenna**: it can damage the radio. |
| USB-C **data** cable | Charge-only cables don't show a serial port. |
| W5500 Ethernet hat, or a W5100 module (optional) | Gives the unit a wired port. See [hardware/](../hardware/README.md) and [Using a W5100 module](#using-a-w5100-module-instead). Without one, the unit routes between HaLow and 2.4 GHz Wi-Fi. |
| A desktop browser with Web Serial | Chrome, Edge or Opera, for the web flasher. |

**Regulatory note.** Wi-Fi HaLow uses sub-GHz ISM bands that differ by country (US 902-928 MHz,
EU 863-868 MHz, JP 916-927 MHz, and so on). Set the **Region** on the HaLow page to the country where the
unit operates, before you use it. The firmware only offers channels and power levels from the radio's
regulatory database for that region.

## 2. Build the W5500 Ethernet hat (optional)

The hat is a small 2-layer board that plugs onto the RC32's top header and carries an
NXG-W5500-MOD (W5500 + RJ45) module. Everything is hand-solderable.

![Hat, top](../hardware/docs/hat_top_render.png)

1. Order the board from `hardware/fab/rc32_w5500_hat_gerbers.zip` (any 2-layer service, 1.6 mm).
2. **Before you order**, print `hardware/docs/print_1to1_fit_check.pdf` at 100 % and test-fit it on your
   RC32. The header positions come from vendor drawings.
3. Follow the BOM, power-jumper (JP1) and assembly order in [hardware/README.md](../hardware/README.md).
4. Before first power-up, check with a meter that 3V3, 5V and GND are not shorted.

Wiring, if you hand-wire a W5500 module instead of using the hat:

| W5500 | RC32 GPIO |
|---|---|
| CS (nSS) | 42 |
| SCK | 41 |
| MOSI | 40 |
| MISO | 38 |
| RST | 39 |
| INT | 4 |
| VIN | 3V3 |
| GND | GND |

### Using a W5100 module instead

The common red W5100 module (HanRun jack, 10-pin header `G +5 R SS CK MO MI G P+ P-`) also works,
using the same GPIOs:

| W5100 module pin | RC32 |
|---|---|
| `+5` | 5V |
| `G` | GND |
| `R` (reset) | GPIO 39 |
| `SS` | GPIO 42 |
| `CK` | GPIO 41 |
| `MO` | GPIO 40 |
| `MI` | GPIO 38 |
| `P+`, `P-` | leave unconnected |

- **Power it from 5 V, not 3.3 V.** The module has its own 3.3 V regulator and draws about 150-180 mA.
  On 3.3 V it browns out.
- **Wire `R` to GPIO 39.** The module has no proper power-on reset, and the firmware resets it at boot.
- **Give it the SPI pins to itself.** The W5100 never releases MISO.
- Leave **Ethernet → Chip** on *Auto-detect* (or pick *W5100*). The log shows `eth: W5100 probe ok`
  when it answers. There is no INT pin, so the INT setting is ignored and the driver polls.
- The W5100 runs at most at 13 MHz SPI. With long jumper wires, set **SPI clock** to 8 MHz if you see
  errors.
- The W5100 can't tell whether a cable is plugged in, so the UI shows the link as "not reported".
- Some batches of these modules have a wrong termination resistor pack behind the RJ45: marked `511`
  instead of `510` or `49R9`. With it, the link is unreliable or never comes up. Replacing it with 49.9 Ω
  or 51 Ω resistors fixes it.

The HaLow radio already uses GPIO 1, 3 and 8-14, and GPIO 26-37 are flash/PSRAM pins, so don't move the
W5500 onto those. The firmware rejects such pin choices. After boot, the **System Log** shows
`eth: W5500 probe VERSIONR=0x04 (ok)` when the module answers. `0x00` or `0xFF` means no SPI response:
check power, solder joints and the pin map.

## 3. Flash the firmware

### Option A: web flasher (easiest)

1. Open **https://oshri-almog.github.io/HaLowRouter/** in Chrome or Edge.
2. Connect the RC32 over USB-C and click **Connect & install**. Pick the board's serial port.
3. On the first install, tick **Erase device**. When updating, leave it unticked to keep your settings.
4. If the port doesn't connect, put the board in download mode: hold **BOOT**, tap **RST**, release
   **BOOT**, and try again. Press **RST** after flashing in that case.

### Option B: esptool

Download `HaLowRouter-vX.Y.Z-merged.bin` from the
[latest release](https://github.com/oshri-almog/HaLowRouter/releases/latest) and write it at `0x0`:

```powershell
python -m esptool --chip esp32s3 --port COM5 --baud 921600 write_flash 0x0 HaLowRouter-v1.0.0-merged.bin
```

The merged image also covers the settings partition, so it resets the configuration. To update and keep
your settings, flash the separate parts from the release instead:

```powershell
python -m esptool --chip esp32s3 --port COM5 --baud 921600 write_flash 0x0 bootloader.bin 0x8000 partitions.bin 0xe000 boot_app0.bin 0x10000 HaLowRouter-v1.0.0.bin
```

### Option C: build from source

See [firmware/README.md](../firmware/README.md#building-and-flashing). On Windows, `firmware\build.ps1
-Port COM5` downloads the toolchain, compiles and flashes.

## 4. First login

After flashing, every unit starts with this configuration:

| | |
|---|---|
| Wi-Fi 2.4 GHz AP | SSID `HaLowRouter-XXXX` (XXXX = end of the MAC address), password `halowsetup`, 192.168.4.1 |
| Web UI | http://192.168.4.1/, or http://halow-router-xxxx.local/ |
| Admin login | `admin` / `admin` |
| Ethernet | WAN, DHCP client |
| HaLow | Access point, region **US**, SSID `HaLowRouter`, password `halowrouter`, channel 28 (8 MHz), 192.168.150.1 |

1. Join the `HaLowRouter-XXXX` Wi-Fi network from a phone or laptop.
2. Open http://192.168.4.1/ and log in.
3. Go to **System** and set a new admin password.
4. Go to **Wi-Fi HaLow**, set your **Region**, and change the HaLow SSID and password.
5. Press **Save & Apply**. The unit writes the settings and restarts (about 15 s).

Every page works the same way: when you change a field, a **Save & Apply** bar appears at the bottom.
Nothing changes on the unit until you press it, and **Discard changes** reverts the forms.

## 5. Choose a setup

The **Quick Setup** page fills in the forms for common roles. Review the result on the other pages,
then press **Save & Apply**.

![Quick Setup](screenshots/03-quick-setup.png)

### Point-to-point link (two units)

```
 Internet router ──eth── [RC32 #1 Base station] ))) HaLow ((( [RC32 #2 Remote] ──eth── PC / switch / camera
                         eth = WAN (DHCP)                        halow = client (WAN)
                         halow = AP 192.168.150.1                eth = LAN 192.168.120.1 + DHCP
                         wifi  = AP 192.168.4.1                  wifi = AP 192.168.105.1
```

1. **Unit #1 (base):** Quick Setup → **Base station**. Set the region, HaLow SSID and password.
   Save & Apply, and plug its Ethernet port into your router.
2. **Unit #2 (remote):** Quick Setup → **Remote / client**. Enter the *same* region, HaLow SSID and
   password. Save & Apply.
3. Within about 30 s the remote associates. The base lists it under **Clients & Leases**, and the
   remote's **Overview** shows the HaLow link with its RSSI.
4. Devices on the remote's Ethernet port or Wi-Fi AP get addresses from the remote and reach the
   internet through the link.

Traffic is NAT'd twice (remote, then base). To reach a device behind the remote from your home
network, add a port forward on the base to the remote's HaLow address (192.168.150.100 by default), and
one on the remote to the device.

### Other roles

| Preset | Uplink (WAN) | LANs |
|---|---|---|
| **Wi-Fi uplink** | 2.4 GHz client to an existing Wi-Fi network | HaLow AP + Ethernet LAN |
| **Mesh gateway** | Ethernet | HaLow 802.11s mesh |
| **Mesh point** | HaLow 802.11s mesh | Ethernet LAN + Wi-Fi AP |

Rules the firmware enforces: exactly one interface is the uplink, LAN subnets can't overlap each other
or the WAN, and you can't save a config that leaves no way to reach the admin page.

## 6. The web UI, page by page

The screenshots are from the UI running against sample data (`firmware/tools/mock_server.py`). The UI
follows your system's light or dark theme.

### Overview

![Overview](screenshots/01-overview.png)

Live status of the system, the uplink, each radio, Ethernet, and every LAN segment with its DHCP and NAT
state. It refreshes every 4 seconds. A warning card appears if the unit had to repair a saved
configuration after a firmware update.

### Clients & Leases

![Clients](screenshots/02-clients.png)

HaLow stations (or mesh peers) with RSSI, noise and bandwidth; 2.4 GHz stations; and the DHCP leases
handed out since boot.

### Wi-Fi HaLow

![Wi-Fi HaLow](screenshots/04-halow.png)

- **Mode**: Disabled, Access point (LAN), Client (WAN uplink), Mesh gateway (LAN), Mesh point (WAN uplink).
- **Region** and **Channel**: the channel list comes from the radio's regulatory database for the region,
  with frequency, bandwidth and maximum power. 1 MHz channels reach farthest; 8 MHz is fastest.
- **Password**: WPA3-SAE, at least 8 characters, or empty for an open network.
- **Max TX power**: lower it when two units sit close together on a bench. At full power they saturate
  each other's receiver.
- **Max stations**, **Beacon interval**, **DTIM** (limited to 1; larger values caused heavy loss).
- **Mesh peer whitelist**: in mesh modes, only peer with these MAC addresses.
- **HaLow LAN**: router IP, netmask, NAT, DHCP pool and lease time (AP and mesh-gateway modes).

### Wi-Fi 2.4 GHz

![Wi-Fi 2.4 GHz](screenshots/05-wifi.png)

Access point (SSID, WPA2 password, channel, hidden SSID, max clients), its LAN settings, TX power, and in
client modes the uplink network with a **Scan** button. In AP + client mode, the AP follows the uplink's
channel.

### Ethernet

![Ethernet](screenshots/06-ethernet.png)

Mode (Disabled, WAN uplink, LAN with DHCP server), **Chip** (Auto-detect, W5500, or W5100), the LAN
settings, and **Hardware (advanced)**: the SPI pins and clock. Only change the pins if you wired the module differently.

### WAN / Uplink

![WAN](screenshots/07-wan.png)

DHCP or static address for whichever interface is the uplink, DNS servers, and the **uplink watchdog**,
which reboots the unit if the uplink stays down for the set number of minutes.

### DHCP & DNS

![DHCP and DNS](screenshots/08-dhcp-dns.png)

The DNS proxy (LAN clients use the router as their DNS server; it answers `router.lan` and
`<hostname>.lan` itself), optional upstream DNS servers, and the DHCP settings of every LAN in one place.
Each pool holds at most 100 addresses inside the router's /24.

### Port Forwarding

![Port forwarding](screenshots/09-port-forwarding.png)

Up to 16 TCP or UDP rules from a WAN port to a host and port inside a LAN. The **State** column shows
whether a rule is listening and how many sessions are open. Forwards are relayed by the router, so the
LAN device sees the router's LAN address as the source. **Allow web admin from WAN** is off by default.

### System

![System](screenshots/10-system.png)

Hostname (also used for `<hostname>.local` and `<hostname>.lan`), mDNS, NTP server, POSIX timezone (for
example `CET-1CEST,M3.5.0,M10.5.0/3`), and the admin username and password.

### Backup & Firmware

![Backup and firmware](screenshots/11-backup-firmware.png)

**Download backup** / **Restore backup** (the configuration as JSON), **Firmware upgrade** (upload
`HaLowRouter-vX.Y.Z.bin` from a release; it's the same file the build calls `HaLowRouter.ino.bin`),
**Reboot** and **Factory reset**.

### Diagnostics

![Diagnostics](screenshots/12-diagnostics.png)

Ping any host from the router, and scan for HaLow networks. Scanning only works while HaLow is in client
or mesh-point mode, and takes up to a minute.

### System Log

![System log](screenshots/13-log.png)

The last 8 KB of log messages: interface bring-up, DHCP, link changes, port forwards and errors.

## 7. Updating, backup and recovery

- **Firmware update over the network:** download `HaLowRouter-vX.Y.Z.bin` from the
  [releases page](https://github.com/oshri-almog/HaLowRouter/releases) and upload it under **Backup &
  Firmware → Firmware upgrade**. Settings are kept. This also works across the HaLow link, for example
  to update the remote from the base's network.
- **Backup:** **Backup & Firmware → Download backup**. Restore it with **Restore backup** on the same page. It contains your
  Wi-Fi and HaLow passwords, so store it safely.
- **Factory reset**, any of these:
  - In the web UI: **Backup & Firmware → Factory reset**.
  - While running: hold **BOOT** for 6 s.
  - During startup, if a saved config makes the unit misbehave: press and release **RST**, then within
    about 1.5 s press **BOOT** and hold it for 3 s. Don't hold BOOT *while* pressing RST, which enters
    the ROM bootloader instead.
  - Over USB serial (115200 baud): send `factory`.
- **Serial console:** `help`, `status`, `config`, `config set {json}`, `log`, `reboot`, `factory`.
  `python firmware/tools/console.py COM5 status` sends one command and prints the reply.

## 8. Troubleshooting

| Symptom | What to check |
|---|---|
| Web flasher can't connect | Use a data cable; enter download mode (hold BOOT, tap RST, release BOOT); close other programs that hold the port (Arduino IDE, serial monitors). |
| Can't open 192.168.4.1 | Make sure you're on the `HaLowRouter-XXXX` network. Phones may switch back to mobile data on a network without internet: open the Wi-Fi settings and tap the network, or turn off mobile data while you configure. A VPN app on the phone can also capture the router's subnet. |
| The remote doesn't associate | Same region, channel, SSID and password on both units. Check the antennas. On the base's **Clients** page, look for the remote. Run **Diagnostics → HaLow scan** on the remote. |
| Link is up but slow or lossy | Units very close together at full power saturate each other: lower **Max TX power**. Over distance, try a narrower channel (2 or 1 MHz). |
| Ethernet shows "not detected" | No chip answered on SPI. The log lines `eth: W5500 probe ...` and `eth: W5100 probe ...` say what was tried. Check power (3V3 via JP1 on the hat; 5 V for a W5100 module), solder joints, the reset wire and the pins. |
| W5100 detected but no traffic | Check the termination resistor pack behind the RJ45 (see the W5100 section), lower the SPI clock to 8 MHz, and look at the frame and error counters on the Overview page. |
| Devices behind the remote can't be reached from home | Expected with double NAT. Use port forwards on both units. |
| Some subnet is unreachable from one device | Overlap with another network or a VPN route on that device. Move the router's LANs to unused subnets. |
| Locked out after a config change | Factory reset with the BOOT button, or use the serial console. |
