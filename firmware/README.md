# HaLowRouter firmware

Router firmware with a web UI for the **Heltec HT-RC3268 (RC32 + MM6108 Wi-Fi HaLow)** with the
**W5500 Ethernet hat** in `../hardware`. It is built on Heltec's
[ESP_HaLow](https://github.com/HelTecAutomation/ESP_HaLow) Arduino core.

Each unit has three interfaces, and you set the role of each one in the web UI:

| Interface | Roles |
|---|---|
| **Wi-Fi HaLow** (sub-GHz, MM6108) | off · Access point · Client (STA) · 802.11s Mesh gateway · Mesh point |
| **Wi-Fi 2.4 GHz** (ESP32-S3) | off · Access point · Client · AP + client |
| **Ethernet** (W5500 or W5100 on SPI3) | off · WAN (DHCP or static client) · LAN (static IP + DHCP server) |

One interface in a client role is the **WAN (uplink)**. Every interface in an AP or LAN role is a
**routed LAN segment** with its own subnet and DHCP server, NAT'd (or plainly routed) out of the WAN.

## Features

- **Status dashboard**: uplink state, HaLow link (RSSI, noise, channel, frequency, BSSID, Morse FW version), Ethernet link speed and duplex, heap, temperature, uptime
- **Clients**: HaLow stations (RSSI, noise, AID, last seen), mesh peers (RSSI, RX bytes, TX ok/fail), 2.4 GHz stations, DHCP leases
- **Quick Setup presets**: Base station, Remote/client, Wi-Fi uplink, Mesh gateway, Mesh point
- **HaLow**: region (US/EU/AU/CA/GB/IN/JP/KR/NZ); a channel picker that reads the radio's regulatory DB; bandwidth 1/2/4/8 MHz; WPA3-SAE or open; max stations; beacon interval; DTIM; mesh peer whitelist; scan
- **Wi-Fi 2.4 GHz**: AP (SSID, WPA2 password, channel, hidden, max clients), client uplink with scan, TX power
- **WAN**: DHCP client or static IP/gateway/DNS, uplink watchdog (reboots if the WAN stays down)
- **Per-LAN**: router IP and netmask, DHCP server on/off, pool, lease time, NAT on/off
- **NAPT** on each LAN, and **port forwarding** (up to 16 TCP/UDP rules). The Heltec core's lwIP is built
  without NAT port mapping, so forwards are relayed by the router: the LAN device sees the router's LAN
  address as the source.
- **DNS proxy**: LAN clients use the router as their DNS server. It answers `router.lan` and `<hostname>.lan` itself and forwards everything else upstream. You can override the upstream servers.
- **mDNS** (`http://<hostname>.local/`), **NTP** with a POSIX timezone
- **Admin**: HTTP Basic auth, CSRF protection, optional remote admin from the WAN (off by default)
- **Maintenance**: firmware upgrade from the web page (OTA, A/B partitions), config backup/restore as JSON, reboot, factory reset, ping, system log

## Typical setup: two units as a long-range Ethernet link

```
 Internet router ──eth── [RC32 #1 "Base station"] ))) HaLow ((( [RC32 #2 "Remote"] ──eth── PC / switch / camera
                         eth=WAN (DHCP)                           halow=client (WAN)
                         halow=AP 192.168.150.1/24 + DHCP         eth=LAN 192.168.120.1/24 + DHCP
                         wifi=AP 192.168.4.1 (management)         wifi=AP 192.168.105.1 (management)
```

1. Flash both units. Each one comes up with the **default config** (see below).
2. Unit #1: the defaults already make it a **base station**. Plug its Ethernet into your router.
   You only need to change the HaLow region, SSID and password.
3. Unit #2: join its Wi-Fi AP, open http://192.168.4.1, and go to **Quick Setup → Remote / client**.
   Set the same HaLow SSID, password and region as unit #1, then **Save & Apply**.
4. Devices plugged into unit #2's Ethernet get addresses in 192.168.120.x and reach the internet through HaLow.
   Traffic is NAT'd twice (remote → base → your router). Add port forwards on both units if you need
   to reach a device behind the remote from outside.

Keep NAT on for the remote's LAN. The firmware has no static routes, so the base cannot route traffic
back to a subnet behind the remote. Turning NAT off is only useful for a LAN that hangs directly off a
unit whose upstream router has a route back to it.

## Default configuration (first boot / after factory reset)

| | |
|---|---|
| Admin login | `admin` / `admin` (change it under **System**) |
| Wi-Fi 2.4 GHz AP | SSID `HaLowRouter-XXXX`, password `halowsetup`, 192.168.4.1/24, DHCP |
| Ethernet | WAN, DHCP client |
| HaLow | AP, region **US**, SSID `HaLowRouter`, password `halowrouter`, ch 28 / 8 MHz, 192.168.150.1/24, DHCP |
| Web UI | http://192.168.4.1 from the Wi-Fi AP, http://halow-router-xxxx.local, or the Ethernet WAN IP if remote admin is on |

**Set the HaLow region for your country before you use it.** The sub-GHz bands differ by country
(US 902-928 MHz, EU 863-868 MHz, and so on).

**Factory reset**, any of these:
- In the web UI: **Backup & Firmware → Factory reset**.
- While the unit is running: hold **BOOT** for 6 seconds.
- During startup, before any radio starts, so it works even if a saved config makes the unit crash:
  press and release **RST**, then press **BOOT** within about 1.5 s and hold it for 3 s. Don't hold BOOT
  *while* pressing RST, because that enters the ROM bootloader instead.
- Over USB serial: send `factory`.

**Serial console** (USB, 115200 baud). It's useful when the web UI can't be reached:
`help`, `status`, `config`, `config set {json}`, `log`, `reboot`, `factory`. Run
`python tools/console.py COM5 status` to send one command and print the reply. `config set` takes the
same partial JSON as the web API (for example `config set {"halow":{"mode":"sta"}}`) and reboots to
apply it.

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
[web flasher](https://oshri-almog.github.io/HaLowRouter/) installs them from the browser.

Use `.\build.ps1 -Clean` for release builds. It skips arduino-cli's shared core cache, so the
`-fmacro-prefix-map` flags that keep local folder names out of the binary apply to the core too.

Using the Arduino IDE instead: install the Heltec core as described in its
[install guide](https://github.com/HelTecAutomation/ESP_HaLow/blob/main/InstallGuide/windows.md),
open `HaLowRouter/HaLowRouter.ino`, select board **HT-RC3268** with partition scheme **8MB default
(with OTA)**, and upload.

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
| `HaLowRouter/webui.*` | WebServer routes, auth, OTA, ping |
| `HaLowRouter/logbuf.*` | 8 KB ring-buffer log shown in the UI |
| `web/index.html` | the web UI |
| `tools/embed_web.py` | gzips the UI into a C header |
| `tools/mock_server.py` | fake API for UI development |
| `tools/screenshots.py` | regenerates `docs/screenshots/` from the mock server (needs `pip install playwright` and Edge or Chrome) |
| `tools/console.py` | sends one serial-console command and prints the reply |

## Hardware-in-the-loop tests

`tests/hil.py` drives two units and an Android phone (over adb) and checks every feature end to end:
API/auth/CSRF/DNS-rebinding, 45 config-validation cases, DHCP and leases, NAT across HaLow, the DNS
proxy and mDNS, TCP/UDP port forwarding, HaLow channels/bandwidths (with ping and throughput), open and
wrong-password networks, 802.11s mesh with peer whitelist, Wi-Fi AP options, Wi-Fi client uplink
(DHCP/static), the WAN watchdog, OTA over HaLow and over Wi-Fi, backup/restore, factory reset, the
serial console and stress. The test topology and the phone relays are described at the top of the file.

```powershell
python firmware\tests\hil.py
```
```powershell
python firmware\tests\hil.py api validate
```

## Pin map (W5500 hat, or a W5100 module wired the same way)

| Signal | GPIO |
|---|---|
| CS / SCK / MOSI / MISO | 42 / 41 / 40 / 38 |
| RST / INT | 39 / 4 |

HaLow (MM6108) uses SPI2 on GPIO 1, 3 (LDO enable), 8, 9, 10-14, and the firmware turns on its LDO.
You can change the pins under **Ethernet → Hardware (advanced)**.

### W5100 modules

The Arduino core only ships W5500, DM9051 and KSZ8851 drivers, so `HaLowRouter/eth_w5100.cpp` adds a
W5100 MAC/PHY driver for ESP-IDF's `esp_eth`. It plugs in through two linker wraps
(`-Wl,--wrap=esp_eth_mac_new_w5500 -Wl,--wrap=esp_eth_phy_new_w5500`, set by `build.ps1`): when a W5100
is selected, the core's `ETH.begin(ETH_PHY_W5500, ...)` builds the W5100 driver instead, and everything
above it (events, DHCP, NAT) stays shared. The Arduino IDE doesn't add these flags; to build there, put
`build.extra_libs=-Wl,--wrap=esp_eth_mac_new_w5500 -Wl,--wrap=esp_eth_phy_new_w5500` in a
`platform.local.txt` next to the core's `platform.txt`. Without them, the log says the W5100 driver is
missing.

**Ethernet → Chip** is *Auto-detect* by default: the W5500 is probed first (VERSIONR), then the W5100
(soft reset, then the RTR reset value). The W5100 driver runs socket 0 in MACRAW mode, polls every 2 ms
(the common modules have no INT pin), and caps SPI at 13 MHz.

## Limitations

- **This is an L3 router, not a bridge.** Each interface is its own subnet. Transparent L2 bridging
  of Ethernet over HaLow needs 4-address/WDS support, which the Heltec library does not expose.
- **Throughput**: Heltec measures about 6.5 Mbit/s TCP at 8 MHz bandwidth, and range trades against
  speed (1-2 MHz channels reach farther). The W5500 SPI link and lwIP NAPT on the ESP32-S3 add
  further limits.
- **Applying settings reboots the unit** (about 15 s). The HaLow stack cannot be reconfigured live.
- **DHCP**: no static reservations. The lease table lists leases handed out since boot. Each pool can hold
  at most 100 addresses, all in the router's /24. This is an ESP-IDF DHCP server limit, and validation
  enforces it.
- **Port forwarding** is a relay, because the Heltec core's lwIP has no NAT port mapping. The LAN host
  sees the router's LAN address as the source. The relay holds at most 16 TCP connections and 16 UDP
  sessions. Idle UDP sessions expire after 60 s, and TCP connections are dropped after 30 min idle or
  when TCP keepalive fails. Destinations must be hosts inside a LAN subnet.
- **mDNS** (`hostname.local`) answers on the Wi-Fi and Ethernet interfaces only. Espressif's mDNS
  component doesn't run on the HaLow interface. `router.lan` / `<hostname>.lan` through the DNS proxy
  works on every LAN.
- **DNS proxy** is UDP only (no TCP/53). It clamps the clients' EDNS buffer size to 1232 bytes, so large
  answers come back truncated (TC) instead of as IP fragments that lwIP cannot reassemble. A client
  that then retries over TCP/53 fails for those few very large answers.
- **Subnets**: each LAN must not overlap your other networks, including VPN subnet routes on your
  devices. A VPN app that routes a subnet sends traffic for it into the tunnel. The defaults use
  192.168.4/110/150.x to stay clear of the common 192.168.0-50 ranges.
- **DNS proxy access** is limited to clients inside a LAN subnet. lwIP has no reverse-path filtering, so
  a host on the WAN segment that spoofs a LAN source address could still send queries.
- **Firmware updates keep settings.** If a newer firmware rejects a saved setting, the unit repairs
  the config at boot instead of resetting. It first removes the port forwards, then turns off
  Ethernet, then resets LAN addressing. As a last resort it keeps only the HaLow, Wi-Fi AP and admin
  settings. The overview page shows a warning when this happens.
- **HaLow link watchdog**: after the AP restarts, the Morse/Heltec stack sometimes leaves a station
  "connected" with no data flowing. While HaLow is the uplink, the unit pings its gateway every 10 s
  and restarts after ~40 s of silence, which clears it. It gives up after 3 restarts in a row (for
  example with a wrong static gateway) until the gateway answers again.
- **HaLow DTIM** is limited to 1: DTIM 3 caused 85-100% loss for traffic forwarded to stations in
  testing (Morse AP power-save buffering).
- **Applying a config** writes it to flash and reboots. With the API's `?apply=0` it is only saved, and
  the running settings don't change until the next reboot.
- **Firewall**: NAPT already blocks unsolicited inbound traffic, and remote admin is off by default.
  There are no custom filter rules, VLANs, IPv6 routing or VPN.
- **Limits**: 8 HaLow stations per AP (library limit), 16 DHCP clients per pool (`LWIP_DHCPS_MAX_STATION_NUM`),
  and the 2.4 GHz AP supports up to 10 clients.
- **Wi-Fi channel**: in Wi-Fi AP + client mode, the AP uses the uplink's channel.
- **No IP reassembly**: the core's lwIP is built without IPv4 reassembly, so the router itself doesn't
  answer fragmented packets (for example a ping larger than 1472 bytes to the router's own address).
  Traffic it forwards is not affected.
- **W5100**:
  - The chip has no link-status register. The UI shows the link as "not reported", and the driver only
    reports link down when the chip stops answering on SPI.
  - When the W5100 is the WAN, the firmware watches for incoming frames instead. After 10 s of silence
    it pings the gateway, and after 30 s without any frame it counts the uplink as down. The status page
    and the uplink watchdog then see it.
  - If the chip stops answering (for example after a power glitch), the driver resets it through /RESET
    and sets it up again.
  - Each data byte costs a 4-byte SPI frame. On the bench (13 MHz SPI) HTTP from the router ran at
    about 1.1 Mbit/s, and a 1472-byte ping took about 15 ms. That is still about what the HaLow link
    carries.
  - The W5100 never releases MISO, so nothing else may share its SPI bus.
  - The chip's MAC filter would drop multicast, so it receives all frames and the driver filters them
    in software.
