# Changelog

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
