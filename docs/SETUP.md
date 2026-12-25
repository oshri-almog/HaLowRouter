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

The v1.0 board has been built and **tested working** on three RC32s (see the README's project status).
JLCPCB can assemble its small SMD parts: upload `hardware/fab/jlc/BOM_JLC.csv` and `CPL_JLC.csv`.

![Hat, top](../hardware/docs/hat_top_render.png)

1. Order the board from `hardware/fab/rc32_w5500_hat_gerbers.zip` (any 2-layer service, 1.6 mm).
2. **Before you order**, print `hardware/docs/print_1to1_fit_check.pdf` at 100 % and test-fit it on your
   RC32. The header positions come from vendor drawings.
3. Follow the BOM, power-jumper (JP1) and assembly order in [hardware/README.md](../hardware/README.md).
4. Before first power-up, check with a meter that 3V3, 5V and GND are not shorted.
5. **Bridge JP1, pads 1–2** (the pad marked ▲ and the middle one) with a solder blob. It is open on a new
   board, and without it the W5500 gets no power: the log then shows `VERSIONR=0x00`.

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

### LoRa module (optional)

The RC32 can also carry a **Waveshare Core2021-HF-M** (Semtech LR2021, 850-930 MHz, up to 22 dBm,
3.3 V logic and supply). It does one job at a time: a LoRa range test between two units (`ping`), an
FLRC **backup link** that shows and manages the other units even when HaLow is down (`link`), or a
**MeshCore repeater**, optionally bridged to other units' MeshCore radios over HaLow (`meshcore`).
How each works is in [LORA.md](LORA.md). Only the RC32 build supports it: the XIAO has no free pins.

The module has 16 castellated pads at 2.54 mm pitch. Its antennas connect to two IPEX (MHF4) sockets:
use **ANT2, the sub-GHz one**. ANT1 is for 2.4 GHz and is not used. It shares the SPI3 bus (SCK, MOSI,
MISO) with the Ethernet chip and has its own chip select. Its control lines go to GPIOs that are free
on the RC32 header and on the W5500 hat. Pin numbers below are from Waveshare's Core2021-HF schematic.

| Core2021 pad | Signal | RC32 | ESP32-S3 |
|---|---|---|---|
| 8 | 3V3 | pin 19 (3V3) | |
| 2, 7, 15 | GND | pin 20 (GND) | |
| 13 | SCK | pin 14 | **GPIO 41** (shared with the W5500 SCLK) |
| 12 | MOSI | pin 15 | **GPIO 40** (shared with the W5500 MOSI) |
| 11 | MISO | pin 17 | **GPIO 38** (shared with the W5500 MISO) |
| 14 | NSS | pin 9 | **GPIO 5** |
| 10 | RESET | pin 8 | **GPIO 6** |
| 9 | BUSY | pin 7 | **GPIO 16** |
| 3 | DIO11 (IRQ) | pin 6 | **GPIO 17** |
| 4, 5 | DIO8, DIO7 | leave unconnected (either can be the IRQ instead: set **IRQ DIO**) | |
| 1, 6, 16 | 2.4G_ANT, NC, LoRa_ANT | leave unconnected (antennas use the IPEX sockets) | |

- With the W5500 hat fitted, solder the wires to the hat's J1 pads, which carry every RC32 pin. The hat
  uses GPIO 38-42 and 4. GPIO 5, 6, 16 and 17 are free.
- **Not with a W5100 module.** It never releases MISO, so nothing else can share the bus. The firmware
  refuses LoRa when Ethernet is set to W5100, and doesn't start it when auto-detect finds a W5100. If
  Ethernet is off, LoRa can use other free GPIOs for SCK/MOSI/MISO (**LoRa → Hardware**).
- Power: at 22 dBm the module draws on the order of 100+ mA from 3.3 V, on top of HaLow and the W5500.
  If the RC32's 3V3 rail sags (resets during transmit), feed the module from the hat's LDO option, or
  keep the power at the default 14 dBm.
- **Antennas:** never transmit without an antenna on ANT2. LoRa and HaLow share 902-928 MHz in the US,
  CA, AU and NZ regions, so keep the two antennas at least 30-50 cm apart if you can (see
  [LORA.md](LORA.md#coexistence-with-halow)).

To turn it on, open the **LoRa** page, tick **LoRa radio**, and then **Save & Apply**. Or use the serial
console: `config set {"lora":{"enabled":true}}`. About 3 s after boot the **System Log** shows
`lora: LR2021 ready, 902.162 MHz SF9 ...` (or `no LR2021 answered ...` if the wiring is wrong). The
frequency comes from the HaLow **Region**. In the 902-928 MHz regions it uses the band edge farther
from the HaLow channel. Every unit must use the same frequency, spreading factor, bandwidth and coding
rate. To test the link between two units, type `lora ping` on one unit's console. It sends 3 pings,
and each reply shows the round-trip time and the RSSI/SNR at both ends:

```
lora ping 3          (example output)
OK {"replies":[{"seq":1,"from":"halowrouter-dd60","rtt_ms":412,"rssi":-41,"snr":12.5,"peer_rssi":-40,"peer_snr":12.25},...],"sent":3,"received":3,"avg_rtt_ms":415}
```

Other jobs (**LoRa → Job**, or `config set {"lora":{"enabled":true,"mode":"link"}}`):

- **Backup link** (`link`): give every unit the same job; with the default empty **Link key** the units
  of one HaLow network trust each other (the key comes from the HaLow SSID and password). The LoRa
  page then lists the other units with their HaLow and uplink state, and offers **status**, **reconnect
  HaLow** and **reboot** buttons; the console has `lora cmd <name or node id> status|reboot|halow`.
- **MeshCore repeater** (`meshcore`): uses the region's MeshCore preset (US/CA 910.525 MHz, 62.5 kHz,
  SF7) unless you set the radio values. It shows up in the MeshCore apps under the host name, lists the
  nodes it hears, and with **Bridge over the network** on (the default) it carries MeshCore packets to
  the other units in `meshcore` mode over UDP 5357.

**XIAO ESP32S3 with a Seeed Wio-SX1262 for XIAO** on its B2B connector: no wiring, the defaults of
**LoRa → Hardware** match the board (NSS 41, RESET 42, BUSY 40, DIO1 39, RXEN 38, SPI 7/9/8). It shares
the SPI bus with the Seeed HaLow module, and a running HaLow module holds the bus's MISO line, so **LoRa
works only with HaLow off** on that combination (the status says so otherwise; details in
[LORA.md](LORA.md#xiao-sx1262)). The SX1262 has no FLRC: for a backup link with RC32 units, set
**Link modem** to **LoRa** on the RC32s.

### GPS hat and battery (optional)

The Heltec GPS hat for the RC32 plugs onto the header with no wiring, and the defaults match it. Its
receiver sends NMEA at 9600 baud to GPIO 44, and GPIO 45 switches its power (on when high). The firmware
does not use the hat's reset (GPIO 40) or PPS (GPIO 41) lines. A few seconds after boot the **System Log**
shows `gps: receiver on GPIO 44 at 9600 baud`. A first fix needs a sky view and can take a few minutes.
Indoors the receiver still sends sentences, but with no position. The **Overview** then has a **Location**
card with the position (and a map link), altitude, satellites and GPS time. While NTP has not set the
clock, GPS time sets it (`gps.set_clock`), so a network with no internet still logs the right time.

Another receiver that sends NMEA over a serial line works too. Set its pins on **Location (GPS) →
Hardware**. With **Receive pin** set to -1, the unit watches the free header GPIOs for serial traffic
and measures the bit rate. The serial console has `gps`, `gps raw` (the last sentences) and `gps diag`
(what the search saw). On the XIAO, GPS is off by default. Seeed's L76K module on D6/D7 (GPIO 43/44)
works when you turn it on.

**Battery:** a LiPo cell plugged into the hat's battery port shows on the **Overview** as voltage and
an estimated charge. The RC32 measures its VBAT pin on GPIO 7 through a 390k/100k divider (factor 4.9).
GPIO 15 connects the divider only while measuring, so it draws no current in between. A warning is logged
below about 10 % (3.55 V). Another board's divider can be set on **System → Battery**. `battery scan` on the console
shows the voltage on every free ADC pin, which helps to find it.

**Not tested:** the GPS hat stacked with the Ethernet hat or a LoRa module. The hat's reset and PPS lines
(GPIO 40, 41) are the default Ethernet and LoRa MOSI and SCK pins. With both hats stacked, move
Ethernet or LoRa to other pins, or cut those two lines on the GPS hat.

### TFT display (optional)

The Heltec **RS-T108** (1.08" 128×220 colour TFT, NV3001B controller) plugs onto the RC32 header and
shows the router's status. Turn it on at **Display** in the web UI, or with
`config set {"display":{"enabled":true},"eth":{"mode":"off"}}` on the console. The display uses the
same header pins and SPI bus as the W5500 Ethernet hat (GPIO 38, 39, 4) and the LoRa module (5, 6, 16,
17, 38), so **Ethernet and LoRa must be off** while it is on. Saving refuses otherwise. It is off by
default. Its pins are SCK 17, MOSI 38, CS 39, DC 16, RST 4, panel power 6 (on when low) and backlight 5.
The GPS hat and the battery monitor use other pins, so they can stay on (not yet tested together with the display).

The pages are yours to set up on **Display → Pages**: up to 8 pages, each with a title, a text size
(small: 36 characters × 13 rows, medium: 18 × 6, large: 12 × 4), labels on or off, and up to 16 items
in the order you choose. The items cover the system (hostname, firmware, uptime, date and time, chip
temperature, CPU load per core, internal RAM and PSRAM, HaLow low-RAM drops, last restart), the WAN
(active uplink, address, gateway, DNS, health and round trip, uplink switches, every uplink), traffic
(the live rate and the data since boot of the WAN, HaLow, Wi-Fi, Ethernet and USB, or all of them in a
list), Wi-Fi HaLow (role, SSID, channel, signal, stations and their signal, relay and watchdog
counters), Wi-Fi, Ethernet and USB, clients (lease count and list, LANs), the network (routers and
devices on the whole network, router list), battery (voltage, charge, a bar), GPS (fix, position,
altitude, speed, satellites, time), LoRa, and an empty row or a line. List items take one row per entry.
The default pages are an overview, HaLow, clients, traffic and network; **Restore the default pages**
brings them back. Traffic is counted on every Ethernet-type interface since boot. CPU load is estimated
from how often each core goes idle. The title bar is green while the WAN is up, red while it is down and amber when no uplink is configured; "low RAM, paused" shows in it while drawing is paused.
**Show**, **Next page** and **Colour test** on the same page drive the display from the browser. Press the **BOOT** button for the next page; **Next page every** turns
pages by itself and **Screen off after** switches the backlight off until the next press. The panel is
write-only, so the firmware cannot tell whether one is plugged in. On the console, `display` shows the
state, `display page 2` jumps to a page and `display test` shows colour bars for 10 s. The bars run red,
green, blue, white, yellow, cyan, magenta and black from the left. Wrong colours or a mirrored picture
point to a different panel revision.

## 3. Flash the firmware

### Option A: web flasher (easiest)

1. Open **https://oshri-almog.github.io/HaLowRouter/** in Chrome or Edge.
2. Pick the hardware (RC32, or a XIAO with the Seeed or the Elecrow HaLow module).
3. Pick what happens to the settings: **Keep the settings on the board** when updating,
   **Factory settings** for a new board or to start over, or **Flash with my settings** to set
   everything up first in the board's own web UI, embedded in the page (role, region, channel, SSIDs,
   passwords, TX power, BASEs, uplinks, LANs, port forwarding, admin login...). Only the settings you
   change are written; the board keeps its own MAC-based hostname, Wi-Fi name and USB subnet.
4. Connect the board over USB-C, click **Connect & install** and pick its serial port. The page never
   erases the whole flash: that would also erase the RC32's HaLow license. If an RC32's license is
   already gone (it stops at `Please provide a correct license!`), the page looks it up at Heltec by
   the board's chip ID and writes it back with the firmware.
5. If an RC32 doesn't connect, put it in download mode: hold **BOOT**, tap **RST**, release
   **BOOT**, and try again. Press **RST** after flashing in that case.
6. If the unit has the USB network or the USB uplink on (a XIAO by default), its USB-Serial/JTAG port is gone. Press **Reboot for flashing**
   (Network → USB network) in the web UI, or type `dfu` on the new serial port. The board reboots once
   with the USB network paused. Then connect to the port that comes back.

The web flasher installs the RC32 and XIAO images from v1.3.0 on. For older versions of the XIAO
image use Option B.

### Option B: esptool

Download `HaLowRouter-vX.Y.Z-merged.bin` from the
[latest release](https://github.com/oshri-almog/HaLowRouter/releases/latest) and write it at `0x0`. On a
XIAO use `HaLowRouter-xiao-vX.Y.Z-merged.bin` (Seeed HaLow module) or
`HaLowRouter-xiao-elecrow-vX.Y.Z-merged.bin` (Elecrow HaLow module) instead. The examples use v1.8.0:

```powershell
python -m esptool --chip esp32s3 --port COM5 --baud 921600 write_flash 0x0 HaLowRouter-v1.8.0-merged.bin
```

The merged image also covers the settings partition, so it resets the configuration. To update and keep
your settings, flash the separate parts from the release instead:

```powershell
python -m esptool --chip esp32s3 --port COM5 --baud 921600 write_flash 0x0 bootloader.bin 0x8000 partitions.bin 0xe000 boot_app0.bin 0x10000 HaLowRouter-v1.8.0.bin
```

### Option C: build from source

See [firmware/README.md](../firmware/README.md#building-and-flashing). On Windows, `firmware\build.ps1
-Port COM5` downloads the toolchain, compiles and flashes.

## 4. First login

After flashing, every unit starts with this configuration:

| | |
|---|---|
| Wi-Fi 2.4 GHz AP | SSID `HaLowRouter-XXXX` (XXXX = end of the MAC address), password `halowsetup`, 192.168.4.1 |
| Web UI | http://192.168.4.1/, or http://rc32-xxxx.local/ (xiao-xxxx or xiao-elecrow-xxxx on a XIAO) |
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
| **Second BASE station** | Ethernet | HaLow AP on its own channel (US: 44) with DHCP pool .150-.199 + Wi-Fi AP. See [Several BASE stations](#several-base-stations). |
| **Remote with Wi-Fi backup** | HaLow client, 2.4 GHz client as backup | Ethernet LAN + Wi-Fi AP. Only on builds with several uplinks (RC32, Heltec backend). |
| **Wi-Fi uplink** | 2.4 GHz client to an existing Wi-Fi network | HaLow AP + Ethernet LAN |
| **Mesh gateway** | Ethernet | HaLow 802.11s mesh |
| **Mesh point** | HaLow 802.11s mesh | Ethernet LAN + Wi-Fi AP |
| **USB HaLow adapter** | HaLow client | USB network (XIAO only) |

Rules the firmware enforces: every interface in a client role (Ethernet *WAN*, HaLow *client* or
*mesh point*, Wi-Fi *client*, USB *Uplink (WAN)*) is an uplink. An RC32 can have up to four uplinks
(Ethernet, HaLow, Wi-Fi and USB), and two or more need the DNS proxy. The XIAO and the RC32 Morse build
have exactly one. LAN subnets can't overlap each other or the WAN, and you can't save a config that
leaves no way to reach the admin page: a LAN, an uplink with remote admin on, or a USB uplink with
**Allow admin from the USB host** on.

### Backup uplinks

An RC32 (Heltec backend) can use a second, third or fourth interface (Ethernet, HaLow, 2.4 GHz
Wi-Fi, a phone on USB) as a backup uplink and switch to it when the first one fails. A remote that uses its HaLow link and falls back to a 2.4 GHz Wi-Fi
network:

1. Quick Setup → **Remote with Wi-Fi backup**, then set the HaLow region, SSID and password as for a
   normal remote.
2. On **Wi-Fi 2.4 GHz**, press **Scan** and pick the backup network. The unit's own AP moves to that
   network's channel.
3. On **WAN / Uplinks**, check the order (the first healthy uplink carries the traffic) and the
   health check. Save & Apply.

For a base station with two internet connections, set Ethernet to *WAN uplink* and the 2.4 GHz Wi-Fi
to *Access point + client uplink* (or *Client*), and order them on **WAN / Uplinks**. The Overview lists every uplink with
its state, and **Use now** picks one by hand until the next restart.

### A phone as the uplink (USB)

An RC32 (Heltec backend) can take its internet from a phone plugged into its USB-C port and share it
over HaLow, for example as a base station in the field:

```
 internet ── phone (SegAP) ──USB── [RC32 Base station] ))) HaLow ((( [RC32 Remote] ── devices
                                   usb = uplink 10.48.K.2, gateway the phone
```

- **With [SegAP](https://github.com/oshri-almog/SegAP/wiki/RC32-HaLow-boards-on-USB)** (Android, root): plug the
  RC32 in, add it on SegAP's **Networks** tab and choose *Phone is the router* in its editor. SegAP
  writes the USB mode and the address into the RC32 over its serial console, and the RC32 restarts.
- **By hand:** **Network → USB network → Mode** *Uplink (WAN)*, then the *USB* uplink's address on
  **WAN / Uplinks** (static, with the phone or PC as the gateway, or DHCP). The USB host must route
  and share its internet on that link.

Set up the HaLow side as for any base station: Quick Setup → **Base station**, then set USB to
*Uplink (WAN)*. The preset makes Ethernet a WAN uplink too: set Ethernet to *off* or *LAN* if USB
should be the only uplink, or keep it (or a Wi-Fi client) as a second uplink. One RC32 runs from a
phone's USB port; for more, use a self-powered hub. All the details: [USB.md](USB.md).

### Several BASE stations

A remote can list up to 4 BASE stations of the same network and move to the next one when its BASE
fails, without a restart. This works on every build, including the XIAO. With two BASEs:

1. **BASE 1:** Quick Setup → **Base station**, as usual. On **Wi-Fi HaLow → HaLow LAN**, set its DHCP
   pool to 192.168.150.100-149.
2. **BASE 2:** Quick Setup → **Second BASE station**. Use the *same* region, HaLow SSID and password
   as BASE 1. The preset picks another channel (US: 44, 8 MHz) and the pool .150-.199. Each BASE
   needs its own channel and its own uplink.
3. **Remote:** Quick Setup → **Remote / client**, same SSID and password. On **Wi-Fi HaLow → Several
   BASEs**, enter both BASEs' BSSIDs (press **Pick** to choose them from a scan) and give them names.
   Turn on **Use listed BASEs only** so the remote never joins another AP with the same SSID. Save &
   Apply.

The remote stays on one BASE and moves when that BASE loses the link, the address, the gateway or
(with the internet probe on) the internet for **Move after** seconds (default 40). Several BASEs need
the DNS proxy (on by default). Port forwards on the BASEs should point to static addresses in
.2-.99, which stay the same on either BASE. With BASEs listed, the uplink watchdog (*Reboot if no
uplink is up for*) must be off or long enough for a move: at least 5 minutes with the default
*Move after* (more when *Move after* is above 190 s).

The BASEs are separate networks: remotes on BASE 1 do not reach remotes on BASE 2 over HaLow.

For a HaLow mesh with several gateways (up to 4, each with its own uplink), see
[Mesh with several gateways](../firmware/README.md#mesh-with-several-gateways) in firmware/README.md.

### USB HaLow adapter: Seeed XIAO ESP32S3 + Wi-Fi HaLow Module

> **Tested on one XIAO** (region US) as a HaLow client of an RC32 base station, with the USB network
> on Windows 11, with an earlier 1.2.0 build (before the DHCP address memory was added). Android,
> Linux and macOS hosts have not been tested with the XIAO.

A Seeed XIAO ESP32S3 with the *Wi-Fi HaLow Module for XIAO* can join your HaLow network as a client
and give the PC (or Raspberry Pi, or phone) it is plugged into a network connection over USB:

```
 [RC32 Base station] ))) HaLow ((( [XIAO + HaLow module] ──USB-C── PC  (192.168.N.x, DHCP)
```

- It needs its own firmware: write `HaLowRouter-xiao-vX.Y.Z-merged.bin` from the
  [latest release](https://github.com/oshri-almog/HaLowRouter/releases/latest) at `0x0` with esptool
  (Option B above, on the XIAO's serial port; with the Elecrow HaLow module, see below), or build it with `firmware\build.ps1 -Board xiao`
  (`build\xiao\HaLowRouter-xiao-merged.bin`), or use the web flasher (from v1.3.0; pick the XIAO
  there). RC32 images do not run on the XIAO, and the web upload refuses them.
- It starts as a HaLow client of SSID `HaLowRouter` / password `halowrouter`, region US, with the
  USB network on. Plug it into the PC and open http://192.168.N.1/ (`admin` / `admin`; see
  [USB network](#usb-network) for N), set the region
  and your HaLow network on **Wi-Fi HaLow**, and press Save & Apply.
- Region **US, CA or AU** only (902-928 MHz module). HaLow can only be off or a client; the 2.4 GHz
  Wi-Fi radio stays off and there is no Ethernet, so those pages are hidden.
- Power it from USB with the antenna fitted: on battery alone its transmitter is far too weak.
- **Reflashing it** (the USB network is on, so the console is on its new serial port): type `dfu` on
  that port, press **Network → USB network → Reboot for flashing** in the web UI, or open the port at
  1200 baud (`arduino-cli upload ... :UploadMode=cdc` does this). It reboots once with the USB
  network paused, its USB-Serial/JTAG port comes back, and you flash on that port; the next reset
  turns the USB network back on. Web OTA (**Backup & Firmware**) works over the USB network too.
  After 3 crashes in a row shortly after boot it starts once without the USB network (safe mode), and
  after 3 resets in a row during the HaLow start it keeps HaLow off for one boot, so it stays
  reachable either way.
- **Elecrow module:** a XIAO with the Elecrow *Wireless Module for Wi-Fi HaLow V1.0* needs the Elecrow
  image instead: `HaLowRouter-xiao-elecrow-v1.8.0-merged.bin` (esptool, at `0x0`), or the XIAO +
  Elecrow choice in the web flasher, or `firmware\build.ps1 -Board xiao -XiaoModule elecrow`. The
  Seeed and Elecrow images do not run on each other's module, and the web upload refuses the other
  one's image. Tested on one unit: HaLow client of an RC32 base station and the USB network on
  Windows 11; the v1.8.0 release image was installed on it with the web upload.
- **Never upload a XIAO image (`*-xiao*.bin`) to an RC32.** RC32 units refuse it only from v1.2.0 on;
  an RC32 on v1.1.0 or older installs it and loses HaLow, Wi-Fi and Ethernet until it is reflashed over
  USB on site. Update every RC32 to an RC32 image of 1.2.0 or later (for example 1.3.0) first.

Details: [firmware/README.md](../firmware/README.md#seeed-xiao-esp32s3--wi-fi-halow-module).

## 6. The web UI, page by page

The screenshots are from the UI running against sample data (`firmware/tools/mock_server.py`). The UI
follows your system's light or dark theme.

### Overview

![Overview](screenshots/01-overview.png)

Live status of the system, the uplink, each radio, Ethernet, and every LAN segment with its DHCP and NAT
state. It refreshes every 4 seconds. A warning card appears if the unit had to repair a saved
configuration after a firmware update. With a GPS receiver there is a **Location** card. With a battery
monitor there is a **Battery** card with the voltage and the estimated charge. The **USB network** card
shows the mode and the host connection; in *Uplink (WAN)* mode also the uplink's address, gateway and
protocol.

### Clients & Leases

![Clients](screenshots/02-clients.png)

Every device in the network, not only this unit's: the units exchange their client lists (see
**DHCP & DNS → Share client list**), so the base also shows the devices behind each remote, and each
remote shows the base's devices.

- **Routers in this network**: each unit with its WAN address, the unit it is connected to, its
  firmware version and the age of its last report.
- **Wi-Fi HaLow stations / mesh peers** (state, AID, RSSI, noise), **Wi-Fi 2.4 GHz stations** (RSSI),
  **Ethernet devices** and **DHCP leases**. A **USB devices** table appears when a unit reports devices
  on a USB network interface.
- Every table has a **Hostname** column (the name the device sent with its DHCP request) and a
  **Connected through** column: the router unit and the interface the device is on. Another router
  unit connected as a station shows its unit name and a *router* tag.
- Ethernet devices with a static address appear once they have talked to the router (ARP). The dot
  before **Last seen** is green while the device is associated, in the ARP table, or within its lease.

Devices are kept for up to 2 hours after they were last seen.

**Link status.** While the page is open (and for a minute after), every unit pings its devices and
its own gateway every 5 seconds, and the map shows the result on each link. The page asks for this
with `/api/clients?watch=1`; a plain `/api/clients` request returns the latest values but starts no
pings. A link to another unit reads, for example, *HaLow · -61/-58 dBm* with *4 ms* under it: the
first signal value is the one the unit hears from its AP, the second the one the AP hears from the
unit; the time is the unit's ping to its parent. A dash stands for a side that is not known, for
example *—/-58 dBm* when the unit sends no reading of its own (older firmware). An end device's box
gets a fourth line with the signal the unit hears from it (one value) and the unit's ping to it.
Orange values mean a weak signal (below -80 dBm), a slow reply (200 ms or more) or lost pings; a red
*no reply* and a dashed line mean that none of the last pings were answered. Hover over a link or a box
for both pings with their loss and age. The **Signal (both sides)** and **Ping** columns of the table
show the same values. Units with older firmware send no link status: their links are drawn as before.

### Wi-Fi HaLow

![Wi-Fi HaLow](screenshots/04-halow.png)

- **Mode**: Disabled, Access point (LAN), Client (WAN uplink), Mesh gateway (LAN), Mesh point (WAN uplink).
- **Region** and **Channel**: the channel list comes from the radio's regulatory database for the region,
  with frequency, bandwidth and maximum power. 1 MHz channels reach farthest; 8 MHz is fastest.
- **Password**: WPA3-SAE, at least 8 characters. The page never shows a saved password: it says
  *unchanged (set)*, and leaving the field empty keeps it. Tick **Open network (no password)** for an open
  network (from 1.9 an empty password no longer means open).
- **Max TX power**: lower it when two units sit close together on a bench. At full power they saturate
  each other's receiver.
- **Max stations**, **Beacon interval**, **DTIM** (limited to 1; larger values caused heavy loss).
- **Mesh peer whitelist**: in mesh modes, only peer with these MAC addresses.
- **Isolate stations** (AP mode, Heltec backend, off by default): off, the remotes of this base reach each other's
  HaLow addresses, as on a normal Wi-Fi AP, so their port forwards and web UI (with remote admin on)
  can be reached from the other remotes. Turn it on to keep the remotes apart. It applies at once,
  without a restart.
- **Several gateways on one mesh** (mesh gateway): **Gateway number** (*Only gateway* = 0, as before,
  or 1-4), **Priority** (points prefer the lowest, default 5), and **Fill IP and pool**, which sets
  this gateway's router IP and DHCP pool for its number and turns DHCP, NAT and the DNS proxy on.
  On a mesh point: **Gateway choice** (*Automatic*, prefer 1-4, or *Off*), **Failback after** (default
  60 s, 0 = stay) and **Leave a silent gateway after** (default 40 s). See
  [Mesh with several gateways](../firmware/README.md#mesh-with-several-gateways).
- **Several BASEs** (client mode): up to 4 BASE BSSIDs with names (**Pick** chooses from a scan),
  **Use listed BASEs only** (never join another AP with the same SSID), **Move back to an earlier
  BASE when it is healthy again** (off by default) and **Move after** (default 40 s). See
  [Several BASE stations](#several-base-stations).
- **HaLow LAN**: router IP, netmask, NAT, DHCP pool and lease time (AP and mesh-gateway modes).
  Remote units and other devices get the same address again after the base restarts, so port
  forwards to them keep working. (The same holds on every LAN.)

### Wi-Fi 2.4 GHz

![Wi-Fi 2.4 GHz](screenshots/05-wifi.png)

Access point (SSID, WPA2 password or **Open network**, channel, hidden SSID, max clients), its LAN settings,
TX power, and in client modes the uplink network with a **Scan** button (its saved password is not shown;
tick **No password (open network)** for an open uplink network). In AP + client mode, the AP follows the uplink's
channel. AP channels are 1-11 (channels 12 and 13 are not supported).

### Ethernet

![Ethernet](screenshots/06-ethernet.png)

Mode (Disabled, WAN uplink, LAN with DHCP server), **Chip** (Auto-detect, W5500, or W5100), the LAN
settings, and **Hardware (advanced)**: the SPI pins and clock. Only change the pins if you wired the module differently.

### USB network

![USB network](screenshots/14-usb-network.png)

Off by default. Set **Mode** to *LAN* and **Save & Apply** to turn the USB-C port into a USB network
adapter (or over the serial console: `config set {"usb":{"mode":"lan"}}`). After the reboot:

- **Windows 11** (tested with an RC32 and a XIAO): the *USB Serial Device (COMx)* of the board disappears; a new composite device
  appears with a new COM port (the console) and a network adapter, *HaLowRouter HaLowRouter USB network*, which gets an
  address from 192.168.N.100-199. Open http://192.168.N.1. Windows 10 uses the same driver
  (not tested).
- **Linux / Raspberry Pi (not tested):** a new `ethX` / `enx...` interface (driver `cdc_ncm`) plus `/dev/ttyACM0`.
  NetworkManager and dhcpcd pick up the lease on their own.
- **Android** (tested with an RC32): plug it in with a USB-C cable or an OTG adapter. Android names it `eth0` and treats it
  as Ethernet. Whether it sets up the network by itself depends on the phone: in a v1.2.0 test a phone used it for
  internet; a Galaxy S10 (Android 12) only showed the cable notification. [SegAP](USB.md#with-segap) sets the link up
  itself (root).
- **macOS:** should appear as a USB 10/100 LAN adapter (not tested).

**The address:** 192.168.N.1, where N (170-249) is the unit's own: it comes from the unit's factory
MAC, so units usually differ (two units share N with a chance of about 1 in 80: then set one of them
by hand on **Network → USB network**), and stays the same across factory resets. The unit is the DHCP server (and, with
*Offer default gateway* on, the default gateway) of the host's new network adapter, so `ipconfig`
(Windows) or `ip route` (Linux) shows it. It is also on this page (*This unit's own subnet*), in
`/api/status` and the serial `status` command (`usb.lan_default`; `usb.ip` is the address in use), and
in the boot log (`usb: LAN 192.168.N.1/...`). With the DNS proxy on (the default) the unit is the DNS
server it hands out, so `http://router.lan` (or `http://<hostname>.lan`) works too, as long as the
host asks that server: a host with another network connection may ask that connection's DNS first.

Units with a config saved by older firmware keep 192.168.170.0/24, the subnet every unit used before.
The page shows a *Use this unit's own subnet* button then: it fills in the fields, and the change
takes effect when you save.

**Offer default gateway** (on by default) lets the host route its internet traffic through the router.
Turn it off for a management-only link: the host keeps its own internet and over USB reaches only the
router itself (192.168.N.1: web UI, DNS, API). To reach devices on the router's other LANs with it
off, add a static route on the host via 192.168.N.1 (for example
`route add 192.168.4.0 mask 255.255.255.0 192.168.N.1` on Windows), or turn the option on. The link
runs at USB full speed, about 5 Mbit/s.

**Power:** the board is powered by the host. A phone may not supply the current peaks of the HaLow
transmitter; if the link drops, use a powered hub or power the board separately.

**Console and flashing while USB networking is on:** the console (logs and commands, 115200) is on the
new serial port. To flash over USB, open that port at **1200 baud** and close it, or upload with
`arduino-cli upload --fqbn heltec:esp_halow:HT-RC3268:UploadMode=cdc -p COMx ...`, or type `dfu` on that
port, or press **Reboot for flashing** in the web UI: the board reboots once with USB networking paused,
the original USB-Serial/JTAG port comes back, and you flash on that port as usual (arduino-cli with
`UploadMode=cdc` waits for it automatically). The next reset, such as the one after flashing, turns USB
networking back on. Web OTA keeps working as usual. To turn USB networking off again, set Mode back to *Disabled*, or send
`config set {"usb":{"mode":"off"}}` on the new serial port.

**USB uplink (RC32 only):** Mode *Uplink (WAN)* turns the roles around: the USB host, for example an
Android phone running SegAP, is the router and gives the unit internet. The unit then has no USB LAN
(no DHCP server on USB, no USB devices table). The page shows **Allow admin from the USB host** and a
link to **WAN / Uplinks**, where the *USB* uplink's address is set: static, as SegAP sets it up, with
the phone as the gateway, or DHCP. With **Allow admin from the USB host** on (the default) the phone
itself can open the web UI at the unit's USB address, also with remote admin off; other devices behind
the phone need remote admin. The USB uplink takes part in failover like the other uplinks, and the
uplink watchdog pauses while it is the only one, so an unplugged phone does not reboot the unit again
and again. Linux and Android name the link `usbN` (not `ethN`), so Android does not take it over. The XIAO and
the RC32 Morse build do not offer this mode. The status card shows the uplink's address, gateway,
protocol and whether admin from the host is allowed. See [USB.md](USB.md), also for going back to
firmware 1.5.x or older.

### LoRa

Shown on every board (RC32: LR2021, XIAO: SX1262). The **LoRa radio** switch and the **Job** (applied at boot), TX power, and the
settings of that job: frequency (0 = automatic from the HaLow region), spreading factor, bandwidth and
coding rate for the range test (and for a backup link on LoRa); link modem (RC32), FLRC bit rate, link key, beacon interval and **Accept commands** for the
backup link; frequency, bandwidth, SF and CR (0 = the region's MeshCore preset), node name, advert
interval and **Bridge over the network** for MeshCore. The **Status** card shows whether the chip was
detected, the frequency and modulation, packet counts and the last packet; **Ping other units** does
the same as `lora ping`. In link mode a table lists the other units (role, HaLow, uplink, signal, last
beacon, uptime) with **status**, **reconnect HaLow** and **reboot** buttons. In MeshCore mode a table
lists the MeshCore nodes heard, and **Send advert now** floods this repeater's advert. **Hardware
(advanced)** has the pins, the RF switch RXEN pin, the IRQ DIO (RC32), the SPI clock and (range test) the sync word. See [LoRa
module](#lora-module-optional) and [LORA.md](LORA.md).

### Location (GPS)

![Location (GPS)](screenshots/15-location.png)

**GPS receiver** switch, **Set the clock from GPS**, and a **Status** card: receiver state, pin and bit rate, fix
(2D/3D), position with a map link, altitude, speed, course, satellites used and in view, HDOP, antenna,
GPS time and sentence counts. **Search for the receiver again** restarts detection; **Show the last NMEA
sentences** shows the raw NMEA. **Hardware** has the receive and transmit pins, the power switch pin, and the bit rate (0 = measure
it). See [GPS hat and battery](#gps-hat-and-battery-optional).

### WAN / Uplinks

![WAN](screenshots/07-wan.png)

- **Uplinks**: every interface in a client role, each with its own DHCP or static address and DNS
  servers. With several uplinks (RC32, Heltec backend), the arrows set the order (default Ethernet,
  HaLow, Wi-Fi, USB): traffic uses the first healthy uplink, and the default route and DNS servers follow
  it. On the XIAO and the RC32 Morse build there is one uplink. The *USB* uplink appears when **USB
  network** is in *Uplink (WAN)* mode.
- **Health check** (with several uplinks, BASEs listed, or as a numbered mesh gateway): **Internet
  probe** (*Automatic* = on with two or more uplinks or as a numbered mesh gateway) pings the **Probe
  hosts** (default 1.1.1.1 and 8.8.8.8) through every uplink, every 5 s by default. An uplink counts as
  failed or healthy after 3 rounds in a row. **Fail back after** (default 60 s, 0 = stay on the backup)
  moves back to an earlier uplink once it has been healthy that long. **Wi-Fi backup** *Hot* keeps the
  2.4 GHz client connected; *Cold* connects it only when needed, which makes the switch a few seconds
  slower.
- **Use now** on the Overview picks an uplink by hand until the next restart.
- **Uplink watchdog**: reboots the unit if no uplink is up for the set number of minutes (0 = off).
  Paused while a USB uplink is the only one in use (a reboot does not bring back the phone).

### DHCP & DNS

![DHCP and DNS](screenshots/08-dhcp-dns.png)

The DNS proxy (LAN clients use the router as their DNS server; it answers `router.lan` and
`<hostname>.lan` itself), optional upstream DNS servers, client-list sharing, and the DHCP settings of
every LAN in one place. Each pool holds at most 100 addresses inside the router's /24.

**DNS names for devices.** The DNS proxy also answers `<device>.lan` (and the bare `<device>`) for every
device that sent a hostname with its DHCP request, and `<unit>.lan` for the other routers, as long as
the name is reachable from this unit: devices on this unit or on the units above it (its uplink side),
the units above it, and the units directly below it. Devices behind a unit further down sit behind that
unit's NAT and are not answered (forward a port on that unit instead). The router's own names always
win, and if two devices claim the same name the most recently seen one is used.

**Share client list with other units** (on by default). Each unit sends its devices, and the lists it
received from the units below it, to its uplink gateway on UDP port 5356 every 10 seconds; a gateway that
is a HaLowRouter answers with its view of the whole network. Reports are only accepted on LAN
interfaces, and answers only from the unit's own gateway. The data is display-only and not
authenticated. With the setting off, the unit lists only its own devices and does not open port 5356.
A unit whose uplink is not a HaLowRouter (your home router) simply gets no answer.

### Port Forwarding

![Port forwarding](screenshots/09-port-forwarding.png)

Up to 16 TCP or UDP rules from a WAN port to a host and port inside a LAN (80/tcp, 53, 67 and
5353/udp, and 5356/udp while client-list sharing is on, are used by the router itself). The **State** column shows
whether a rule is listening and how many sessions are open. Forwards are relayed by the router, so the
LAN device sees the router's LAN address as the source. **Allow web admin from WAN** is off by default.

### System

![System](screenshots/10-system.png)

Hostname (also used for `<hostname>.local` and `<hostname>.lan`), mDNS, NTP server, POSIX timezone (for
example `CET-1CEST,M3.5.0,M10.5.0/3`), and the admin username and password. The **Battery** card has
the battery monitor's ADC pin (-1 = none), divider factor and divider switch pin (RC32: 7, 4.9, 15).

The **Management server** card (1.9) shows whether the unit is paired with the SegAP management server,
its key id and when the server last reached it. The server pairs a unit from its LAN with the admin login,
or through the unit's parent (the HaLow AP above it) for 30 minutes after a restart or after **Open
pairing window**, and only while the admin password and the HaLow SSID and password are not the factory
ones (*Allow pairing through the parent*, on by default). **Unpair** erases the key. When the server
changes a setting with a confirm, every page shows **Keep these settings?** with a countdown: without
**Keep** the unit goes back to its previous settings by itself (see [docs/MGMT.md](MGMT.md)).

### Backup & Firmware

![Backup and firmware](screenshots/11-backup-firmware.png)

**Download backup** / **Restore backup** (the configuration as JSON), **Firmware upgrade**,
**Reboot** and **Factory reset**.

**Firmware upgrade** shows the installed version and the newest stable release on GitHub (it checks
when you open the page, or with **Check for updates**; the unit needs internet on its uplink). When a
newer one is out, **Install X.Y.Z** downloads the image for this board, writes it and restarts. Settings
are kept. **Install stable releases automatically** (off by default) does the same once a day, at a
random minute in the chosen **Update time** hour (the unit's local time, so set the time zone on the
System page); pre-releases are never installed automatically. Under **Upload a file** you can still
upload `HaLowRouter-vX.Y.Z.bin` from a release, or `HaLowRouter-xiao-vX.Y.Z.bin` on a XIAO (the build
calls them `build\HaLowRouter.ino.bin` and `build\xiao\HaLowRouter-xiao.bin`). From v1.2.0 on the upload
refuses an image for another board. From 1.9 a new firmware runs on trial: it is kept once it has run
healthy (uplink up, access point serving) for a minute, and goes back to the previous firmware by itself
within 10 minutes otherwise; a restart before it is kept goes back too.

### Diagnostics

![Diagnostics](screenshots/12-diagnostics.png)

Ping any host from the router, and scan for HaLow networks. Scanning only works while HaLow is in client
or mesh-point mode, and takes up to a minute.

### System Log

![System log](screenshots/13-log.png)

The last 8 KB of log messages: interface bring-up, DHCP, link changes, port forwards and errors.

## 7. Updating, backup and recovery

- **Online update (v1.4.0 and later):** **Backup & Firmware → Firmware upgrade → Install** fetches the
  newest stable release for this board from GitHub and installs it; settings are kept. Turn on
  **Install stable releases automatically** to have it done every night in the hour you pick. A remote
  gets the image through its BASE, so the BASE needs internet; with automatic updates on several units,
  each picks a random minute, and a remote whose BASE is restarting tries again 15 minutes later.
- **Firmware update over the network:** download `HaLowRouter-vX.Y.Z.bin` from the
  [releases page](https://github.com/oshri-almog/HaLowRouter/releases) and upload it under **Backup &
  Firmware → Firmware upgrade**. Settings are kept. This also works across the HaLow link, for example
  to update the remote from the base's network. On a XIAO, upload `HaLowRouter-xiao-vX.Y.Z.bin`.
  **Never upload a `*-xiao*.bin` file to an RC32:** an RC32 on v1.1.0 or older does not check the
  board. It installs the image and loses HaLow, Wi-Fi and Ethernet until it is reflashed over USB on
  site. Update every RC32 to an RC32 image of 1.2.0 or later (for example 1.3.0) first.
- **Updating from v1.1.0 or older:** a saved Wi-Fi AP channel 12 or 13 is moved to 11 at boot, and a
  unit with an enabled UDP 5356 port forward keeps its rules and starts with client-list sharing off.
  Both are reported as a config warning. A backup file from an older version with Wi-Fi channel 12 or
  13 cannot be restored: change `wifi.ap_channel` in the file first.
- **Backup:** **Backup & Firmware → Download backup**. Restore it with **Restore backup** on the same page. It contains your
  Wi-Fi and HaLow passwords, so store it safely.
- **Factory reset**, any of these:
  - In the web UI: **Backup & Firmware → Factory reset**.
  - While running: hold **BOOT** for 6 s.
  - During startup, if a saved config makes the unit misbehave: press and release **RST**, then within
    about 1.5 s press **BOOT** and hold it for 3 s. Don't hold BOOT *while* pressing RST, which enters
    the ROM bootloader instead.
  - Over USB serial (115200 baud): send `factory`.
- **USB network adapter on, and you need the USB port back** (any of these, no buttons needed):
  - Type `dfu` on the new serial port, press **Reboot for flashing** (Network → USB network) in the
    web UI, or open the new COM port at 1200 baud (or `UploadMode=cdc` in arduino-cli): the board
    reboots once with USB networking paused and the USB-Serial/JTAG port back, for flashing there.
  - Web UI or new serial port: set USB network to *Disabled* (`config set {"usb":{"mode":"off"}}`).
  - Web OTA works regardless.
  - Last resort: hold BOOT while pressing RST (ROM bootloader), or a UART adapter on GPIO43/44.
- **Serial console** (115200 baud; with the USB network or USB uplink on, the new serial port):
  `help`, `status`, `clients`, `config`, `config set {json}` (saves and reboots), `config check {json}`
  (validates only), `log`, `uplink`, `ping <host> [n]`, `update [check|install <ver>]`, `lora ...`,
  `gps [probe|raw|diag]`, `battery [scan]`, `reboot`, `dfu` (reboot once with USB networking paused,
  for flashing), `factory`. `python firmware/tools/console.py COM5 status` sends one command and
  prints the reply. A program that only talks to the console must not open the new port at 1200 baud:
  that requests the flashing reboot (see [USB.md](USB.md#serial-console)).

## 8. Troubleshooting

| Symptom | What to check |
|---|---|
| Web flasher can't connect | Use a data cable; enter download mode (hold BOOT, tap RST, release BOOT); close other programs that hold the port (Arduino IDE, serial monitors). |
| RC32 starts nothing (no Wi-Fi AP, no HaLow, no USB network); the serial console shows `Please provide a correct license!` and `ESP32ChipID=...` | The Heltec HaLow license (flash at `0x7D0000`) was erased, for example by a full-chip erase in another flasher (the web flasher before 2026-12-08 did one on every install). Installing from the web flasher writes it back on its own (it fetches the license from Heltec by chip ID). By hand: enter the 12-digit chip ID at [resource.heltec.cn/search](https://resource.heltec.cn/search) to get the license, then send `AT+CDKEY=` followed by its 32 hex digits (no spaces or `0x`) on the serial console (115200 baud) while the board shows that message. If the chip ID is not found, Heltec support regenerates the license on request. |
| Can't open 192.168.4.1 | Make sure you're on the `HaLowRouter-XXXX` network. Phones may switch back to mobile data on a network without internet: open the Wi-Fi settings and tap the network, or turn off mobile data while you configure. A VPN app on the phone can also capture the router's subnet. |
| The remote doesn't associate | Same region, channel, SSID and password on both units. Check the antennas. On the base's **Clients** page, look for the remote. Run **Diagnostics → HaLow scan** on the remote. |
| Link is up but slow or lossy | Units very close together at full power saturate each other: lower **Max TX power**. Over distance, try a narrower channel (2 or 1 MHz). |
| Ethernet shows "not detected" | No chip answered on SPI. The log lines `eth: W5500 probe ...` and `eth: W5100 probe ...` say what was tried. Check power (3V3 via JP1 on the hat; 5 V for a W5100 module), solder joints, the reset wire and the pins. |
| W5100 detected but no traffic | Check the termination resistor pack behind the RJ45 (see the W5100 section), lower the SPI clock to 8 MHz, and look at the frame and error counters on the Overview page. |
| Devices behind the remote can't be reached from home | Expected with double NAT. Use port forwards on both units. |
| Some subnet is unreachable from one device | Overlap with another network or a VPN route on that device. Move the router's LANs to unused subnets. |
| USB network adapter: no lease / no adapter | Check the Overview page (USB network: *attached, interface not active* means the host has not enabled its NCM interface). Use a data cable. Windows: Device Manager → Network adapters → *UsbNcm Host Device* must show no warning. |
| USB uplink: no internet through the phone | **Overview → USB network**: *Host* must be *connected* and *Address* set; the gateway must be the phone's address on the link. The phone has to route and share its internet on the USB link (SegAP does this in *Phone is the router*). On **WAN / Uplinks**, check the USB uplink's order and the health check. |
| The board shows up as `303A:1001` (USB-Serial/JTAG) although USB networking is on | It is in a flashing (maintenance) boot or in safe mode after 3 quick crashes, or USB networking failed to start: the USB network is off for this boot. **Overview → USB network** says which, and **System Log** shows why. Reset or replug it to start USB networking again. |
| Board resets when a phone powers it | The phone's USB supply sags under HaLow transmit peaks. Use a powered hub or power the board separately. |
| Locked out after a config change | Factory reset with the BOOT button, or use the serial console. |
