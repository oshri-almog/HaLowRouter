# Changelog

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
