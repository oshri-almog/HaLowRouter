# Changelog

## v1.2.0 (unreleased)

### Added
- **Network-wide client list.** The *Clients & Leases* page now lists every device in the whole
  network on every unit: the gateway shows the devices behind the remote units, and each remote shows
  the gateway's devices and those of the other remotes. Units exchange their lists over UDP port 5356
  (each unit reports to its uplink gateway every 10 s, and the gateway answers with its view of the
  network). New *Routers in this network* table with each unit's address, parent, firmware and last
  report.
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
  - Windows 11, Linux and Android bind their built-in NCM drivers; Windows 10 is matched through a
    Microsoft OS 2.0 descriptor (WINNCM). macOS should work (untested).
  - The console and flashing move to the new serial port. Opening it at 1200 baud (or
    `arduino-cli upload ... :UploadMode=cdc`, which waits for the port), the `dfu` command or the web
    UI's *Reboot for flashing* button reboot the board once with USB networking paused: the
    USB-Serial/JTAG port comes back and the board is flashed on it as usual, without the BOOT button.
    The next reset turns USB networking back on.
  - A boot guard and a restart handler give the USB port back to USB-Serial/JTAG whenever the
    firmware restarts or USB networking is off.
  - TX stall watchdog (reconnects the device if the host stops taking data, with back-off), and
    frame/drop/stall counters in a new `usb` object of `/api/status` and on the Overview page.
  - The USB host appears on the *Clients & Leases* page (interface `usb`).
  - Uses TinyUSB master @ `9adcc9304f` (pruned, vendored in `firmware/libraries/TinyUSB_HaLow`).
- **Seeed XIAO ESP32S3 + Wi-Fi HaLow Module** (hardware tests pending): a separate build,
  `build.ps1 -Board xiao`, that turns the XIAO into a USB HaLow adapter: HaLow client uplink, USB
  network LAN (on by default), 2.4 GHz Wi-Fi radio never initialised, no Ethernet, HaLow regions
  US/CA/AU only (the module's Morse Micro BCF `bcf_mf16858`, linked from `firmware/boards/xiao/`).
  Output in `firmware/build/xiao/`. `-XiaoStaging` builds a first-flash image with the USB network
  off and remote admin on.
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

### Changed
- `build.ps1` passes `--libraries firmware/libraries` (vendored TinyUSB). Arduino IDE users copy
  `firmware/libraries/TinyUSB_HaLow` into their sketchbook's `libraries` folder.
- The ETH LAN's DHCP server code is shared with the USB LAN (no behaviour change).
- UDP port 5356 is reserved for port forwards while client-list sharing is on. A unit upgraded with an
  enabled UDP 5356 port forward keeps all its rules and starts with client-list sharing turned off
  (reported as a config warning); remove or change the rule to turn sharing on.
- `build.ps1` takes `-Board rc32|xiao`, `-HalowBackend heltec|morse`, `-XiaoStaging` and
  `-ExtraDefines`; without them it builds the RC32 image exactly as before (same output folder). Other
  variants build into `firmware/build/<variant>/` and the post-link checks verify the image tag and the
  flash header of every variant.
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
  those addresses are reserved (at most half the pool), and a device gets its remembered address
  back, or else the address it asks for, if it is free and in the pool. An address a device declines
  as in use is dropped. A factory reset clears the table.
- **Internal RAM exhaustion under LAN traffic** (both HaLow backends). Every HaLow packet is held in
  internal RAM, and the Morse driver's packet pools are limited only by count, so a phone on the Wi-Fi
  AP sending faster than the HaLow link drains could take free internal RAM from about 100 KB to under
  1 KB, after which Wi-Fi, USB and other drivers failed. New admission control on the HaLow data path
  (`memguard.cpp`, linker wraps set by `build.ps1`): bulk HaLow TX is dropped below 48 KB free (frames
  up to 600 bytes below 24 KB), the TX path waits at most 20 ms for a paused link instead of 1 s per
  packet, and below 16 KB most new HaLow RX frames are dropped. The Wi-Fi driver gets 16 dynamic TX
  buffers instead of 32. Counters are in a new `mem` object of `/api/status`. Under a combined phone
  download + UDP flood test the lowest free internal RAM stayed at 27-35 KB and HaLow stayed connected.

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
