# HaLowRouter test report: 2026-12-01

Hardware-in-the-loop tests on two Heltec HT-RC3268 (RC32) units and an Android phone, plus two
adversarial code reviews.

## Test bench

```
 internet ── home Wi-Fi ───────► BASE (COM18) ═══ HaLow 916 MHz ═══ REMOTE (COM5) ──► Wi-Fi AP 192.168.5.x
            static IP on uplink    Wi-Fi AP 192.168.4.x               HaLow client      (phone joins for the
                                   HaLow AP 192.168.150.x             192.168.150.100    end-to-end tests)
```

- The PC drives both units over USB serial, and the phone over adb.
- An `nc` relay on the phone gives the PC HTTP access to both web UIs.
- The W5500 on COM5 was disconnected for this run (it reads `VERSIONR=0x00`, no SPI response), so the
  Ethernet tests only check that its absence is detected and handled.

## Final results (final firmware)

| Group | What it covers | Result |
|---|---|---|
| api | auth (401), CSRF on POST and side-effecting GETs, DNS-rebinding Host check, gzip UI, config mask/export, channel DB for US/EU/JP, log, JSON error escaping, remote admin on and off | 19/19 |
| validate | 43 invalid configs rejected with clear errors, malformed JSON, and the saved config left untouched | 45/45 |
| net | HaLow association, DHCP on both LANs, lease table, NAT, ping tool, 1400-byte frames over HaLow, Ethernet absence | 14/14 |
| dns | DNS proxy (local names, case, AAAA, upstream forwarding), WAN-side queries ignored, mDNS | 7/7 |
| fwd | TCP forward (single, 15 sequential, 12 with 6 concurrent, slots released), UDP relay, disabled rules | 6/6 |
| e2e | client on REMOTE's LAN: DHCP, chained DNS proxies, internet ping, HTTP through two NATs, page download, NTP over HaLow (run twice) | 16/16 |
| ota | CSRF and garbage-image rejection, 2 MB update of REMOTE over HaLow, 2 MB update of BASE over its own Wi-Fi AP | 4/4 |
| halow | scan (STA) and clean refusal (AP); 5 channel/bandwidth settings with ping and throughput; open network; wrong password; beacon/max-stations; 802.11s mesh; whitelist block and allow | 14/14 |
| wifi | hidden SSID / channel / TX power, open AP, client uplink DHCP and static, UDP relay round trip, wrong password plus WAN watchdog, static HaLow WAN, WAN-down detection | 8/8 |
| sys | password change, hostname, backup/restore, save without apply, reboot, serial console, factory reset with re-provisioning, NTP | 8/8 |
| stress | 100 API requests (20 at a time), 300 pings across HaLow, 2 min continuous polling over HaLow | 3/3 |
| extra | 6 AP reboots (traffic back in 26-45 s each); link watchdog against a gateway that never answers (3 restarts, then pauses) | pass |

Every group passed in the final runs. Two tests changed along the way:
- The internet download test now fetches a 95 KB web page. Every public test-file host redirects
  plain HTTP to HTTPS, and the phone shell has no TLS client.
- The DTIM test now uses DTIM 1, because DTIM above 1 is no longer supported (see below).

One release run saw 20% loss on an internet ping across HaLow. The two later runs had 0% loss.

### Measured performance (boards side by side, RSSI about 0 dBm)

| HaLow setting | Avg ping | HTTP throughput |
|---|---|---|
| ch 28, 8 MHz | 70 ms | ~1.05 Mbit/s |
| ch 32, 4 MHz | 85 ms | ~1.06 Mbit/s |
| ch 26, 2 MHz | 120 ms | ~0.94 Mbit/s |
| ch 27, 1 MHz | 95 ms | ~0.2 Mbit/s |
| 2 MB OTA over HaLow | | 0.85-1.6 Mbit/s |

The HaLow numbers vary between runs. Two radios centimetres apart at full power saturate each
other's receiver. The new `HaLow → Max TX power` setting brings RSSI down to about -20 dBm on a bench.

## Bugs found by testing and fixed

| # | Problem | Fix |
|---|---|---|
| 1 | Ping tool pinged 0.0.0.0 for an unknown host | Treat a 0.0.0.0 lookup result as a failure |
| 2 | OTA over a unit's own Wi-Fi AP aborted: flash erases dropped Wi-Fi frames, then TCP backoff exceeded the 5 s upload timeout | Stage the image in PSRAM, write flash after the upload, and allow 30 s gaps for uploads |
| 3 | A failing Wi-Fi uplink retried every 4.5 s and knocked the AP off its channel | Exponential backoff; in AP+client mode the uplink search is pinned to the AP channel |
| 4 | HaLow scan always failed (Heltec's 10 s limit; AP mode cannot scan) | Async scan with a 60 s limit; immediate clear message in AP mode |
| 5 | The station sometimes stays "connected" after an AP restart while no data flows | Link watchdog: pings the gateway, restarts after ~40 s, stops after 3 restarts in a row |
| 6 | HaLow DTIM 3 caused 85-100% loss for forwarded traffic | DTIM limited to 1 in the UI and validation |
| 7 | Long `config set` lines over serial were silently dropped (256-byte USB receive buffer) | 4 KB receive buffer; `console.py` sends long commands in paced chunks |
| 8 | A W5500 init failure left the driver logging errors every second | Driver shut down cleanly; a raw SPI probe reports what it found |
| 9 | The default subnets (192.168.10/50) collide with common setups, such as VPN subnet routes | Defaults moved to 192.168.110/150 |
| 10 | `last_seen` from the HaLow API was misleading, and mesh peers showed an all-zero MAC | Column removed; zero entries filtered |

## Bugs found by code review and fixed

Two review rounds. In each, agents reviewed one area of the code each, and two skeptics
independently tried to refute every finding before it counted. The first round confirmed 35
findings. A second round checked every fix against the code and reviewed the new code. These are
the main ones:

- **HaLow client with an open network (no password) boot-looped the unit** (NULL passphrase). Fixed,
  and the hardware test now passes.
- **TCP relay**: a use-after-free on reaped TIME_WAIT pcbs, data loss on close, no idle timeout, and
  UDP session injection. The relay was rewritten.
- **Security**:
  - XSS through a hostile HaLow SSID in the scan table.
  - The WAN admin block checked the wrong address (lwIP's weak-host model).
  - No DNS-rebinding defence.
  - CSRF on scan/ping GETs.
  - The DNS proxy accepted spoofed replies with predictable IDs.
  - All of these are fixed and tested.
- **Config**:
  - Out-of-range numbers wrapped around.
  - Unknown mode strings silently became "off".
  - IPv6 literals were accepted.
  - W5500 pins could hit the HaLow/PSRAM/USB pins.
  - DHCP pools that ESP-IDF silently rewrites were accepted.
  - The unit could be locked out (no LAN and remote admin off).
  - Port forwards could target the router itself.
  - A saved config swapped the live one while it was running.
  - All of these are fixed, with 45 validation tests.
- **Firmware updates no longer wipe settings**: a saved config that fails newer rules is repaired at
  boot instead of being reset, and the UI shows a warning.
- Smaller fixes:
  - Wi-Fi DHCP leases kept on DNS changes.
  - DNS learned only from real upstreams.
  - EDNS size clamped to 1232.
  - An OTA request with no file is reported as a failure.
  - The region-change channel list was fixed.
  - Passwords are no longer trimmed.

## Not fixed (platform limits, documented in the README)

- **mDNS** does not run on the HaLow interface (Espressif component limitation).
- **DNS over TCP/53** is not supported (UDP only, with an EDNS clamp).
- There are **no static routes**, so a remote's LAN must stay NAT'd.
- **lwIP has no reverse-path filtering**: a WAN host that spoofs a LAN source address can still query
  the DNS proxy.

## Notes about the test environment

- The uplink Wi-Fi network's DHCP server did not answer any client, so the base unit used a
  static WAN address on it, which worked.
- The test phone ran an always-on VPN that routes 192.168.10/20/30/40/50.0/24. Router subnets in
  those ranges were unreachable from it, which is why the defaults moved to 192.168.110/150.
- The W5500 on COM5 did not answer on SPI. It needs a wiring or solder check before Ethernet can
  be tested on hardware.

## v1.2.0 runs (2026-12-03)

The same two RC32 units, both on 1.2.0 (BASE was updated over serial with the split parts, so its
settings were kept), an Android phone as the test client, and a Seeed XIAO ESP32S3 + Wi-Fi HaLow
Module on the PC's USB port as a third HaLow station of BASE. A W5100 module was wired to REMOTE
(`HIL_ETH=w5100`). The suite now has 13 groups (new: `clients` and `usb`).

| Run | Groups | Result |
|---|---|---|
| Full run 1 | all 13 | 173 passed, 3 failed, 2 skipped |
| Rerun | net, halow, ota, stress | 33 passed, 3 failed |
| Rerun | net, ota, halow | 32 passed, 1 failed |
| Rerun (twice) | net | 14/14 |
| Full run 2 | all 13 | 172 passed, 4 failed, 2 skipped |
| Final rerun | clients, fwd, wifi, ota, stress | 37 passed, 0 failed, 1 skipped |
| Stable DHCP regression | api, net, dns, clients, fwd, sys, e2e, ota | 82 passed, 2 failed, 1 blocked, 1 skipped |
| Stable DHCP rerun | net, clients | 27 passed, 1 failed, 1 skipped |

Every group passed in at least one run.
- **HaLow loss.** Most failures were lost pings or low throughput across HaLow: the 20-ping test
  through BASE, channels 28 and 44 / 8 MHz, the static HaLow client and the 300-ping stress test.
  Each passed in another run. The RAM guard's drop counters stayed at zero, and turning the XIAO's
  HaLow off did not change the loss. The two RC32s sit at about -1 dBm from each other (see the
  measured performance above).
- **Other failures**, all passed in later runs: the Ethernet check in the first two runs (bench setup
  of the W5100), the max-stations test (the XIAO took REMOTE's only slot), and one garbage-image OTA
  request that timed out over HaLow.
- **Test-suite fixes** in `hil.py`: the XIAO took 192.168.150.100, the address the suite assumed for
  REMOTE, so the suite now reads REMOTE's address from its console; the phone joins BASE's AP with a
  shell command (it works behind the lock screen); the max-stations test counts every station; the
  port-forward test re-checks its target after BASE reboots; the factory-reset test restores the
  W5100 setup (8 MHz SPI) when `HIL_ETH=w5100` is set; damaged serial replies are retried.
- **Skipped:** REMOTE's own devices on BASE (REMOTE had no client), and internet from the USB address
  (the XIAO had *Offer default gateway* off on the test PC). **Blocked:** DNS forwarding upstream
  once, with no answer from the uplink at that moment.
- **Stable DHCP** (on BASE): REMOTE and the XIAO kept their addresses across reboots, also when the
  XIAO asked first; a Wi-Fi AP client kept its address, also after its reservation had expired. In
  the regression the DNS failure (unit names, case-insensitive) passed on rerun, and the 20-ping test
  to REMOTE also failed before the change (7% loss to REMOTE, 0% to the XIAO over the same link).

### USB network adapter

| Unit | Host | Result |
|---|---|---|
| RC32 (REMOTE) | Windows 11 | 15/15 `usb` checks. No driver install; the PC reached the internet through USB, HaLow and BASE at about 4.1 Mbit/s. With *Offer default gateway* off the PC kept its own internet. |
| RC32 (REMOTE) | Android phone, powered OTG cable | Shown as `eth0` with a DHCP lease, used as the default network with internet. About 2.1 Mbit/s fetching the web UI. No USB stalls; 4 frames dropped, probably while the phone attached. |
| XIAO | Windows 11 | 14 passed, 1 skipped in both full runs (the internet check, gateway off). About 3 Mbit/s web UI throughput. |

- The ping sizes around the 64-byte USB packet boundary (1374-1472 byte payloads) pass.
- Flashing without the buttons on an RC32: `arduino-cli upload ... UploadMode=cdc` (full flash in
  35 s), the `dfu` command, *Reboot for flashing* and the 1200-baud touch.
- Boot-loop safe mode on an RC32: after three forced crashes the fourth boot came up on the plain
  USB-Serial/JTAG port; a reboot turned USB networking back on.
- Not tested: Linux / Raspberry Pi, Windows 10, macOS.

### Seeed XIAO ESP32S3 + Wi-Fi HaLow Module

- Flashed with esptool over its USB-Serial/JTAG port without the buttons (staging image), then
  `usb.mode` set to `lan` from the console.
- The boot log shows the Morse backend, the 2.4 GHz radio off and the SAR-ADC entropy source on. It
  joined BASE (region US) as a HaLow client about 11 s after boot. From the XIAO, pings to BASE and
  to the internet and DNS lookups worked.
- *Reboot for flashing* brought the USB-Serial/JTAG port back, esptool reached the chip, and a
  reset turned USB networking back on.
- It restarted once during a run: its gateway watchdog recovering after BASE rebooted.
- It ran a 1.2.0 build from before the stable-DHCP change. The release image builds and passes the
  link-time checks but was not run on the XIAO.
- Not tested: Android and Linux hosts, web OTA on the XIAO, the HaLow crash-loop guard, regions CA
  and AU.

## v1.3.0 runs (2026-12-04 to 2026-12-06)

The same two RC32 units and the Android phone. The suite now has 18 groups (new: `validate_morse`,
`multiwan`, `multibase`, `meshgw` and `relay`; `meshgw` and `relay` run only when named). The multi-gateway
work was tested in three steps, one per feature.

### Several uplinks (multiwan)

REMOTE ran the uplink build with two uplinks: its HaLow client (first) and a 2.4 GHz Wi-Fi client on
BASE's AP as the backup. BASE kept one uplink. The `multiwan` group injects RAM-only faults (link,
gateway, internet) and checks the switch, the failback, the default route and DNS.

| Run | Groups | Result |
|---|---|---|
| Full run 1 | all 15 groups of that build, multiwan without the slow cases | 214 passed, 8 failed, 1 blocked, 5 skipped (an e2e rerun right after: 8 passed) |
| Full run 2 | all 15 groups of that build, multiwan with the slow cases | 240 passed, 3 failed, 4 skipped |
| Rerun | e2e, multiwan | 40 passed, 0 failed, 1 skipped |

- **Full run 1**, all passed in run 2: HaLow loss on the 20-ping test through BASE; no internet from
  REMOTE's LAN at that moment (100% loss to 8.8.8.8, no DNS answer through the two proxies); T1 found
  the RAM guard active with two hot uplinks; in T2 the reconnecting Wi-Fi standby wrote its DNS
  servers; T4 was blocked because the gateway fault did not drop HaLow data frames; T8 timed out
  waiting for both uplinks after BASE's reboot. T7 and T12 failed as in run 2.
- **Full run 2**, all passed in the rerun: 15% loss on the internet ping from REMOTE's LAN (HaLow
  loss), and two checks whose replies the suite misread (T7, the ping tool resolving a name; T12,
  `POST /api/uplink/use` from REMOTE's LAN, which answered 200). The suite's reply parser was fixed.
- **Measured:** a hard switch (HaLow link lost) cut the phone's internet ping for at most 1 s; a dead
  HaLow gateway for 16-18 s (switch within the 25 s limit). Failback came after the 60 s hold. A
  stuck HaLow as the first uplink rebooted the unit 10 min into the episode; as a backup it only
  re-associated (no reboot in 12 min). With no uplink up the WAN watchdog rebooted after 61 s. The
  cold Wi-Fi standby carried traffic 9 s after HaLow was lost.
- **Skipped:** T14 (Ethernet uplink parking: needs a PC cabled to the W5100), `usb` (no unit on the
  PC's USB), `validate_morse` (no Morse unit or XIAO attached; the rc32-morse build was validated
  separately), and REMOTE's own devices on BASE (REMOTE had no client).

### Several BASEs (multibase)

The `multibase` group drives the units over their consoles only. As stated in the commit:
- Tiers e0 (REMOTE on the rc32-heltec build, BASE as A), e0c (the same with multiwan's Wi-Fi backup)
  and two (the XIAO as the remote between two RC32 BASEs): 150 passed, 2 failed. Both failures were
  the USB lease check: the test PC had a static address on the USB network. The suite now reports
  that case as BLOCKED.
- Tier f (REMOTE on the rc32-morse build): 72 passed, 0 failed. One case (M17) passed on rerun.
- Moving to another BASE on the Heltec backend sometimes broke the host-chip link (a reset about
  25 s later). With a 200 ms pause after the scan abort: 0 crashes in 24 moves, against about 29%
  without it.

### Mesh gateways, station relay, web flasher

1.3.0 code on both RC32 units, the XIAO and the XIAO + Elecrow (2026-12-06; the later mesh renew and
re-peer fixes touched only the mesh gateway code, which tier A re-ran):

| Run | Groups | Result |
|---|---|---|
| RC32 pair | validate, api, halow, sys, clients | 167 passed, 7 failed; rerun of the failures: 4 of 7 passed |
| XIAO (Seeed module) | validate_morse, usb | 20 passed, 0 failed |
| XIAO + Elecrow module | validate_morse, usb | 19 passed, 0 failed (internet from the USB host included) |
| Mesh gateways, tier A (BASE numbered gateway 1, REMOTE a point), final build | meshgw | 35 passed, 2 failed, 1 blocked |
| Mesh gateways, tier B (two numbered gateways) | meshgw | 7 passed, 0 failed |

- **RC32 pair, failed after the rerun:** the open (no password) HaLow AP + station check (the remote
  joined the open network, checked over its console, but the follow-up scan request could not reach
  it: on this bench the PC reaches REMOTE's HaLow address through the XIAO, a station of BASE that
  still had the password and dropped off when BASE went open); the base listing the phone on its Wi-Fi AP (the phone was not on that AP
  at the time); the hostname change check (the status showed the new name, but the DNS answer was
  the unit's HaLow address, not the address the check expected for the bench path).
- **Mesh tier A:** both A3b failures are the same test limit: the suite reaches the units over their
  serial consoles, and that path does not cover `POST /api/mesh/use`. A7b was blocked (it needs the
  phone on the base's Wi-Fi AP). A11 (the base restarts under a point) is reported as INFO: the point
  keeps its address and, when the stale mesh peer link stops traffic, re-peers by restarting
  (`mesh_repeer`), as designed. A11b (a point restarting keeps its address) passed in the slow runs.
  Earlier runs of tier B found one B3 timeout (the internet flag of gateway 2 seen late); it passed in
  the two later runs.
- **Web flasher settings image:** checked by `firmware/tools/flasher_test.js`, and on an RC32: images
  with a one-chunk (75 B) and a two-chunk (6 KB) settings blob were written at `0x9000` and the
  firmware loaded both. The `relay` group was not run for this report.

### Not tested on 1.3.0

- The W5500: still unverified on hardware.
- An Ethernet uplink (multiwan T14, Ethernet uplink parking).
- multibase tier h (a third RC32 as the remote).
- The `usb` group on an RC32 (it ran on both XIAOs only).
- Web OTA on the XIAOs; Android and Linux USB hosts. The XIAO + Elecrow: one unit only.
- The `relay` group (HaLow station relay, *Isolate stations*).
- The release images themselves were built after these runs from the same source (`build.ps1 -Clean`).

## v1.4.0 runs (2026-12-06)

Online firmware update, on BASE (RC32, Heltec backend) over its Wi-Fi client uplink. To make a published
release look newer, BASE first got a test image of the same code reporting version 1.1.99 (web upload).

| Step | Result |
|---|---|
| Check (`POST /api/fwup/check`) | Found v1.3.0 (`HaLowRouter-v1.3.0.bin`) in 2 s over TLS |
| Install (`POST /api/fwup/install?version=1.3.0`) | 2,276,464 bytes downloaded in 6 s, board tag and image checks passed, flash write 20 s, restart cause `ota`, back on 1.3.0 |
| Settings after the install | All 114 keys of the exported config (secrets included) equal to the backup taken before |
| Automatic update (test image again, `sys.auto_update` on, `sys.update_hour` = the current hour) | Settings applied without a restart; the check ran 2 min after boot, installed v1.3.0 and restarted; settings again unchanged |
| Every unit flashed with the online-update build (BASE, REMOTE, three XIAOs incl. Elecrow) | Each back on HaLow with its settings (only the two new keys added at their defaults); `update` reports the right board (rc32, xiao, xiaoe) |

- **Not tested on hardware:** the message without internet (mock server only), the rule that skips
  a version that did not start after an automatic update (the image the unit landed on, 1.3.0, does not
  have it), an online install on a XIAO (the release before 1.4.0 has no XIAO with the feature).
- Without hardware: `check_validate_parity.js` 131/131 and migration 8/8, `flasher_test.js` 57/57, the
  UI against `mock_server.py` (check, progress, restart, the automatic-update switch).

## v1.5.0 runs (2026-12-07)

LoRa, on two RC32s with Waveshare Core2021-HF-M modules (LR2021) and a Seeed XIAO ESP32S3 with a Wio-SX1262,
about 1 m apart, HaLow running on the RC32s. Bench scripts, not the hardware-in-the-loop suite (no entries in
results.jsonl).

| Test | Result |
|---|---|
| Single unit, each RC32 (ping TX and clean timeouts, FLRC link at 260/325/520/1300 kb/s with beacons, unknown-peer command, MeshCore US preset, advert, node key kept over a reboot, 6 validation cases) | 21/21 on each |
| RC32 + RC32: ping, FLRC link at 260 and 1300 kb/s (each hears the other, `status` and `halow` commands both ways), link on the LoRa modem, wrong key (auth_fail rises), reboot over LoRa, MeshCore neighbours | 20/20; ping 5/5 both ways, about 640 ms, -35 to -40 dBm |
| MeshCore bridge: one RC32 a HaLow client of the other, radios on different frequencies | 0 packets heard over the air; each unit lists the other as a neighbour via the bridge, bridge tx/rx counters match |
| RC32 + XIAO (SX1262), XIAO HaLow off: ping, LoRa link beacons and all three commands, wrong key, MeshCore adverts and forwarding | All passed; ping 3/3 both ways, about 600 ms |
| XIAO with HaLow running | SX1262 not readable: the running HaLow module drives MISO (GPIO8) while deselected (`lora diag`: MISO idle high, version FF; with the MM6108 held in reset the SX1262 answers). The status says so |
| LR2021 start after warm reboots | Before the fix 2 of about 50 boots failed with RadioLib -707; with the setup retry 110 of 110 came up ready |
| Release images (after publishing) | XIAO 44f8 on v1.4.0 found v1.5.0 with the online update, downloaded it (2,543,824 bytes in 15 s), restarted on 1.5.0 and rejoined HaLow. XIAO d2d8 reinstalled v1.5.0 online (`update install 1.5.0 force`): all 146 config keys unchanged. Two RC32s and d2d8 flashed with the release images over v1.4.0: settings kept, LoRa ping 5/5 both ways |
| Config validation against the web demo | 29 LoRa cases sent to an RC32 (`config check`) give the same answers in docs/demo/hlr-config.js |

- **Not tested:** range, a W5500 sharing the SPI bus with LoRa (neither RC32 has one; with Ethernet on and no
  chip LoRa starts normally), HaLow throughput while LoRa transmits, the Elecrow XIAO with a LoRa module.

## v1.6.0 runs (2026-12-08)

USB uplink, with a Galaxy S10 (SM-G973F, Android 12, Magisk root, stock kernel) running a pre-release build of
SegAP 1.3, and two RC32s (Heltec backend), DD60 and DDC4, one at a time on the phone's USB-C port. Pre-release
builds of 1.6.0 (the same code, version string 1.5.0). Bench runs, not the hardware-in-the-loop suite (no
entries in results.jsonl).

| Test | Result |
|---|---|
| Update over v1.5.0 over USB (app at `0x10000`) | Both units: settings kept. DDC4 (an older 1.5.0 build) gained the `gps` and `battery` sections and `usb.wan_admin` at their defaults |
| USB LAN (`usb.mode` `lan`), phone as DHCP client | The phone got 192.168.240.100/24 from DD60 and 192.168.229.100/24 from DDC4 (still on 1.5.0), about 4 s after plug-in |
| Switch to the USB uplink from SegAP (console `config set` with `usb.mode` `wan` and a static `wan.ifs.usb` 10.48.2.2/24, gateway 10.48.2.1) | `OK saved, rebooting`; the link was up about 4 s after the unit came back on USB; ping about 2 ms. `uplinks`: usb healthy, `inet_ok` true (internet through the phone's Wi-Fi), as backup (prio 2) behind the Wi-Fi client uplink. `/api/status` answered the phone at 10.48.2.2 (`usb.wan_admin`) |
| Host-side names on the S10 | Uplink mode: `usb0` (locally administered MAC), ignored by Android. LAN mode: `eth0` (universal MAC); Android's EthernetTracker noticed it (cable notification) but did not start its own DHCP or network on it |
| Wi-Fi turned off from the API, USB uplink the only uplink, Ethernet off | Before the fix: `assert failed: xQueueSemaphoreTake queue.c:1653 (( pxQueue ))` about 3 s after every boot (backtrace through `MDNS.begin` -> `mdns_init` -> `esp_netif_get_handle_from_ifkey`; esp_netif never initialised), 3 crashes -> USB safe mode (303A:1001), still crashing there. After the fix (a0308cf): normal boot, USB uplink up, mDNS up at 5 s, no reset in 170 s |
| Builds | rc32-heltec, rc32-morse, xiao-morse and xiao-elecrow compile (release images: `-Clean`); `check_validate_parity.js` 147/147; `flasher_test.js` 92/92; `clients_table_test.js` passed |
| Web UI against the mock server (Microsoft Edge, Playwright) | `ui_smoke.py` 16/16, including the `--usb-wan` mock and the XIAO (no *Uplink (WAN)* option, `usb.mode` `wan` refused with 400) |

- **Not tested:** the release images themselves on a board (the units ran the same code built before the version
  bump), the GPS hat and the battery measurement, the web flasher's license restore on a board, the USB uplink
  with DHCP or with a PC as the host (a PC was the host only while checking the fix), failover to and from the
  USB uplink, two RC32s on one phone at once, the XIAO boards, `hil.py` (its `usbwan` group needs
  `HIL_USB_WAN=1` and a USB host acting as the gateway), the web UI against a real unit in a browser.

## v1.7.0 runs (2026-12-09)

Link status, with two RC32s (Heltec backend): DD60 as the HaLow AP and DDC4 as its station, and a XIAO (Seeed HaLow
module) still on 1.6.0 as a second station. Pre-release builds of 1.7.0 on both RC32s (the same code, version
string 1.6.0). USB hosts: a Windows 11 PC, a Galaxy S10 (Android 12, root) running a pre-release build of SegAP 1.4,
a Galaxy Tab S8 Ultra (Android 16, no root) and a Galaxy S24 Ultra (Android 17, no root). Bench runs, not the
hardware-in-the-loop suite (no entries in results.jsonl).

| Test | Result |
|---|---|
| Update over v1.6.0 over USB (`dfu`, then the app at `0x10000`) | Both RC32s: settings kept, back on the HaLow link within about 15 s |
| `GET /api/clients?watch=1` on DDC4 (USB LAN to the PC) | Within 12 s: DDC4's `up_rssi` -5, `up_rtt_ms` 22, `up_loss` 0; DD60's reading of DDC4 `rssi` -8, `rtt_ms` 37; the PC on USB `rtt_ms` 2. DD60's uplink was USB to a host that did not answer on its gateway address: `up_loss` 100, `up_rtt_ms` null |
| Clients page on DDC4 (Microsoft Edge on the PC) | HaLow link "-5/-7 dBm, 16 ms"; the PC "7 ms"; DD60's uplink dashed with "no reply"; the *Signal (both sides)* and *Ping* columns filled |
| DD60 on the S10's USB (USB uplink), SegAP's map open | DD60's uplink 2 ms, 0 % loss (DD60 pinging the phone); the phone's own ping of DD60 2.2 ms, 0 % loss |
| Watch passed on: only DD60 polled (by SegAP), DDC4 on the tablet's USB | DDC4 measured without being asked: `up_rssi` -3, `up_rtt_ms` 15, `up_age_s` 2; DD60's reading of DDC4 -5 dBm, 95 ms; the tablet on DDC4's USB 4 ms |
| XIAO on 1.6.0 in the same network | Shown with DD60's side only: "—/-26 dBm, 6 ms" (the XIAO sends no `up_rssi`); its USB host (the S24) without a ping time, as expected from 1.6.0 |
| Clients page on DDC4 in Edge on the tablet (Android 16), over the tablet's USB | Map: "-4/-3 dBm, 11 ms" to DDC4, "—/-26 dBm, 6 ms" to the XIAO, the tablet 4 ms; 5 devices in the table |
| Android and a unit's USB LAN | The tablet and the S24 sent the browser's traffic over Wi-Fi until Android had checked the USB link's internet: at first the units had none (not yet on the HaLow network), and Android checked again about 10 minutes later. Requests bound to `eth0` reached the units meanwhile. Not a firmware issue |
| Builds | rc32-heltec, rc32-morse, xiao-morse and xiao-elecrow compile (release images: `-Clean`); `check_validate_parity.js` 155/155; `flasher_test.js` 92/92; `clients_table_test.js` passed |
| Web UI against the mock server (Microsoft Edge, Playwright) | `ui_smoke.py` 24/24, including the link labels, the legend and the new columns |

- Round trips over HaLow were not symmetric: DD60 (the AP) measured 37 to 95 ms to DDC4 while DDC4 measured 11 to
  22 ms to DD60.
- **Not tested:** the release images themselves on a board (the units ran the same code built before the version
  bump), mesh links (a mesh point's `up_rssi`), a Wi-Fi client uplink, Ethernet links, the XIAO and the RC32 Morse
  build running 1.7.0, a 1.5.x unit in the network, many devices at once (the 10-a-second limit), `hil.py`.

## v1.7.1 runs (2026-12-16 to 2026-12-17)

A test matrix on v1.7.0 with six units, then the fix for the stall it found. Units: four RC32s (Heltec backend:
DDC4, DD60, ED28, D8EC), a XIAO with the Seeed HaLow module (44F8) and a XIAO with the Elecrow HaLow module (0720),
all flashed with the v1.7.0 release images and factory settings. The matrix covered HaLow (AP/STA, channels,
widths, regions, beacon and power settings, relay between stations), several BASEs, mesh, Wi-Fi AP and client
uplinks, USB networking and USB uplinks, port forwarding, DNS, online update, watchdogs and
factory reset. A bench script on a Windows 11 PC, not the hardware-in-the-loop suite (no entries in results.jsonl).

**v1.7.0 matrix** (the release images): 285 pass, 18 fail, 1 warning, 8 blocked (4 LoRa tests: the radio's BUSY line stayed high on the
two RC32s with a LoRa radio wired; 4 internet-through-USB tests on the factory XIAOs, which had no uplink), 30 not applicable, 28 for information. 14 more passes ran with test builds of the fix (below). 10 of the 18 failures were one
firmware gap:

- **A HaLow station could stay disconnected after its BASE restarted** (fixed in 1.7.1). DD60 stayed unassociated
  for 5 to 20+ minutes after BASE restarts in the channel, beacon, power and region tests, and once D8EC did too: 1
  stall in 23 BASE-restart cycles in a controlled run (`DDX`), not tied to one unit, its Wi-Fi AP or its GPS hat.
  Once the station is enabled its reconnects are left to the HaLow driver, and nothing in the firmware acted when
  those stopped: the HaLow link watchdog runs only while connected, and the WAN watchdog is off by default. With
  `sys.wan_watchdog_min` 3 as a stop-gap, 10 of 10 cycles recovered.

Other findings, not fixed in 1.7.1:

- A Wi-Fi client uplink that stays linked after its upstream AP restarts can stay `failed` (more than 300 s, 2 of
  2 runs): nothing re-associates a linked Wi-Fi station whose gateway stopped answering.
- TCP from a LAN client to the router's address on another interface (for example the HaLow-side address from the
  Wi-Fi AP's LAN) gets no reply, while ping works: lwIP routes the reply by its source address.
- Traffic between two RC32 stations through the BASE was the weakest pair (in one run 0 of 30 pings; 203 kbit/s
  for 2.6 MB): the Heltec station path keeps 802.11 power save on (keeping one station awake cut the average round
  trip from 177 to 95 ms).
- The XIAO with the Seeed HaLow module reset (cause power-on) during web HaLow scans, 3 of 3 times at the default
  power (the regulatory maximum), also on 1.6.0; later in the night not at the same power, nor at 10 dBm. Likely a supply dip on the XIAO's 5 V pin. A second
  XIAO of that kind went into a boot loop after its factory flash and was left out.
- One panic on the BASE under load, not reproduced in a 10-minute run; low internal RAM on the BASE with five
  stations and USB LAN (minimum free 44.7 KB, 1231 HaLow frames dropped by the memory guard).

**The fix**, with test builds of the 1.7.1 code (the release images were built afterwards; the only difference is
one log message on the XIAO builds):

| Test | Result |
|---|---|
| `halowtest stall` on an RC32 station (the station driver stopped, the firmware not told) | Re-associated at 189 s and 196 s (2 runs), `down_reassocs` 0 to 1, no restart |
| The BASE's HaLow off for 13 min, three RC32 stations | D8EC (had its link, HaLow its only uplink): re-associated at about 3 min, restarted at about 10 min with cause `halow_down`. ED28 (link forgotten after a config save): re-associated, no restart. DD60 (a healthy Wi-Fi client uplink as backup): re-associated, no restart. 2 runs |
| The BASE back | Every station rejoined; `down_restarts` back to 0; the gateway watchdog's restart count untouched (2 runs) |
| 8 BASE-restart cycles | Every station back within 300 s, 8 of 8 (no stall happened in these cycles) |
| XIAO build (Seeed HaLow module), the BASE's HaLow off for 13 min | No re-association (Heltec backend only), one `halow_down` restart at about 10 min; 1 power-on reset in the window (3 in the run with re-associations, which is why the XIAO builds skip them) |
| Builds | rc32-heltec, xiao-morse and xiao-elecrow compile (release images: `-Clean`) |
| The release images, app only over 1.7.0 (settings kept), on DDC4 (BASE), ED28, D8EC and both XIAOs | All on 1.7.1 with their HaLow links and internet through the BASE; `halowtest stall` on D8EC re-associated at 196 s, `down_reassocs` 0 to 1, no restart; no unit restarted in the 4 minutes after |

- **Not tested:** the RC32 Morse build with the fix, the XIAO with the Elecrow module with its BASE off (it ran the release image only on a working link), a stall that
  happens by itself on 1.7.1 (the 1-in-23 rate needs many cycles), the 10- and 30-minute re-association repeats (the
  BASE was off for 13 minutes), re-association of a station that is associated but has no IP address, a third
  `halow_down` restart in a row, the recovery staying off while the BASE selector (`halow.bases`) runs, the link being
  forgotten at power-on or after a factory reset (only after a config save), `hil.py`.

## Files

- `tests/hil.py`: the hardware test suite (18 groups). `tests/stall.py`: AP-reboot recovery test.
  `tests/followup.py`: isolation checks.
- `tests/logs/`: logs of the final runs.
- `tests/review_findings.json`: the first review's confirmed findings.

## v1.8.0 runs (2026-12-20)

Bench: four RC32s (Heltec backend) and three XIAOs (two with the Seeed HaLow module, one Elecrow). One RC32
was the HaLow AP and internet gateway (internet over USB from a phone, later a Wi-Fi uplink); three RC32s
carried the W5500 hat (v1.0 board), each cabled to its own USB Ethernet adapter on a Windows 11 PC. All units ran
pre-release builds of 1.8.0 (version string still 1.7.1; the fixes from the pre-release review below were checked
separately on the release code, and the release images got their own smoke test, see the end of this section). A bench script (`firmware/tests/eth_matrix.py`,
plus a fleet check), not the hardware-in-the-loop suite.

**Ethernet matrix**, per hat board (27 tests, 26 run; E-04, a board without a hat, skipped on all three as none was left):

| Board | Pass | Fail | Notes |
|---|---|---|---|
| RC32 #1 | 26 | 0 | ping under 1 ms, web 0.75 MB/s, internet 4.0 Mbit/s |
| RC32 #2 | 25 | 1 | E-27: constant 12 ms ping on this board's PC adapter (an earlier manual check of another board on the same adapter also gave 12 ms); the other two adapters gave under 1 ms with the same firmware |
| RC32 #3 | 25 | 1 | E-18 load: 1 web error and 5 of 120 pings lost, internal RAM down to 18.6 KB (a HaLow download burst earlier in the run); passed when repeated alone (0 errors, 120 of 120, 81.9 KB) |

Covered: detection (auto and forced), link state, speed and duplex against the PC, DHCP lease and the same
address after a reboot, 100 pings, 1472- and 4000-byte pings, web UI and API with and without login, web
throughput (0.71 to 0.79 MB/s), DNS proxy, the client list (also seen on the AP), ping and web to the HaLow AP and
to another HaLow station, internet (DNS, ping, 5 MB HTTPS at 2.8 to 4.4 Mbit/s), Ethernet LAN and USB LAN at once,
300 web requests with 1400-byte pings in parallel, router reboot (web back in 8 s, PC address back in 12 to 23 s),
chip auto-detect, `eth.speed` 10, 100 and auto (the PC saw 10 half, 100 half, 100 full), HaLow off and back (LAN
kept working, internet back 5 s after HaLow returned), 24 config-validation cases on each board, and fragmented IPv4 (E-28).

**IPv4 fragments** (new in 1.8.0): before the fix every fragmented datagram died at the router (0 of 20 pings of
4000 bytes, also over USB). After it, on all three boards: 12000 bytes to the router, 4000 bytes over USB, 4000
bytes to the HaLow AP and to another HaLow station, 3000 bytes to 1.1.1.1 through two NATs, all 4 or 5 of 5, and
more than 16 KB dropped and counted. Stress on one board (the fragment-fix build, before the display code was merged): 60 pings of 15 KB with 40 web
requests in parallel, 60 of 60, internal RAM never below 86 KB. 8.8.8.8 never answers pings over 1472 bytes, also straight from the PC.

**Validation**: `check_validate_parity.js` 164 of 164 (the web demo now has the display and `eth.speed` rules), and
the 17 display and `eth.speed` cases on an RC32 over `config check`, 17 of 17. One case (a display pin used by GPS)
had expected the wrong message: the GPS check runs first and answers "GPS RX pin 44 is used by the display".

**Display** (RS-T108 on the AP RC32, with six stations): with the AP's Wi-Fi off the firmware drew 132 frames in the
first 12 minutes, none skipped, with about 72 KB of internal RAM free (firmware counters; the panel is write-only, so
the picture itself is not part of this record). With Wi-Fi on, free RAM stayed under the display's 60 KB floor and
drawing stayed paused (reported in the display development session). A review found the display reset the process-wide cJSON allocator after each frame (so the
web UI's status builds went to internal RAM); fixed before release.

**Fixes from the pre-release review**, checked on hardware with the release code:

- The display reset the process-wide cJSON allocator after each frame. With the display on, 30 back-to-back web
  status requests to the AP lowered its lowest free internal RAM from 49.4 to 43.8 KB on the old code, and from 72.3 to
  70.8 KB with the fix.
- A forced link speed stops and restarts the Ethernet driver, whose events could clear a static address set just after.
  The fix waits for them. A static Ethernet WAN at forced 10 Mbit/s and at auto kept its address on two boards; on one,
  with link-local addresses, the uplink's gateway check answered (3 ms) and the PC pinged the unit 10 of 10.
- Updating the busy AP over HaLow failed once (the upload dropped while its free internal RAM fell to 15.7 KB); it
  was updated over USB.

**Fleet check**, six of the seven units (the seventh, a XIAO, had dropped off USB, see below): the 1.8.0 code,
`ipfrag` active, HaLow associated, 5 pings to 8.8.8.8 from the unit itself (4 or 5 of 5). Three PCs downloading 10 MB each over their Ethernet at once through the AP: all three
complete, 4.85 Mbit/s in total.

Findings, not fixed in 1.8.0:

- **The HaLow AP runs short of internal RAM with six stations under load.** Each associated station costs the AP
  several KB (free RAM fell by about 5.5 KB when a sixth joined); with six, free internal RAM sat at 46 to 51 KB, around the RAM guard's 48 KB bulk-TX floor, and during
  the three-PC download the AP dropped 2,746 HaLow frames (`halow_tx_dropped_lowmem`; the AP's lowest free
  internal RAM in the fleet check was 18.6 KB). Traffic
  still flowed. With the AP's 2.4 GHz Wi-Fi off its idle free RAM was about 72 to 80 KB, but the drops under the three-PC
  load came with Wi-Fi already off.
- **XIAO drop-outs on this bench were probably USB power.** One XIAO fell off USB (and HaLow) after several units
  were flashed at once and did not enumerate again after a replug; another XIAO had fallen off USB earlier and came
  back after a replug. In 9 AP outages (6 reboots, 3 of 90 s HaLow off) a XIAO on
  1.8.0 and one on 1.7.1 both rejoined every time, and plugging another board into the PC power-cycled the XIAO on
  1.7.1. Power the XIAOs from a powered hub.
- In the log of one hat board, after a router boot, the W5500 link went down and up a few times in the first 30 s,
  then stayed up (seen on two boots; not a test case).
- A faulty NXG-W5500-MOD module (links at 100 Mbit/s, never answers on SPI) was found in manual checks before the
  matrix; the fault followed the module when it was moved to another board.

**Release images** (the release's `HaLowRouter-v1.8.0.bin`, `HaLowRouter-xiao-v1.8.0.bin` and
`HaLowRouter-xiao-elecrow-v1.8.0.bin`, flashed over the web upload with settings kept, the AP over its USB uplink):
four RC32s and the two working XIAOs (Seeed and Elecrow) came up on 1.8.0 with `ipfrag` active,
HaLow associated and internet from the unit itself (5 of 5 pings each). The non-disruptive half of the Ethernet matrix
on two hat boards: 15 of 18 passed on each. Fragments on every path passed (to the AP 4 or 5 of 5), as did the web UI,
DNS, internet (2.7 and 5.1 Mbit/s HTTPS), validation (24 cases) and latency (about 1 ms or less). The failures were
pings through the AP while it was short of internal RAM after the load tests (18 and 14 of 20 to the AP, 17 of 20
to the internet over the Ethernet LAN with the USB LAN busy too; 100 of 100 and 99 of 100 to the AP once idle), the station-to-station path (12 to 18 of 20), and on one board the DHCP lease list (below).
The display API answered every command as designed (`/api/display/items` 67 items, 401 without login, an empty
command gets an error naming the expected form, an unknown one the usage). Three PCs downloading at once through
the AP: two finished (4.97 Mbit/s together); the third PC's adapter had dropped off USB and its download never started.

Also seen with the release images, not caused by 1.8.0 code:

- When the AP restarted for its own update, one RC32 station restarted too (`last_restart` cause `software`, no
  recorded reason: how this firmware sees an assert inside the HaLow driver) and rejoined by itself.
- After that unplanned restart its status listed no DHCP leases although the PC kept its address: the list is filled
  when an address is handed out, and the PC's lease was still valid, so it did not ask again until renewal.
- The Elecrow XIAO dropped off USB during its first web upload (like the other XIAO drop-outs above) and stayed on
  1.7.1. After it was plugged in again it took the upload (23 s).

**Elecrow XIAO release image** (USB LAN to the PC, HaLow station of the AP): 22 of 22 checks passed. Status showed the
`xiaoe` image tag, no Ethernet, 125 KB free internal RAM (120 KB lowest), internet from the unit (5 of 5). Over its USB
LAN: the PC's DHCP lease listed, 100 of 100 pings, 1472- and 4000-byte pings 20 of 20, fragments on every path 5 of 5
(12000 bytes to the router, 4000 to the AP and to another station, 3000 to 1.1.1.1; more than 16 KB dropped and
counted), web UI and API (401 without login, 0.55 MB/s), DNS proxy, the client list shared to the AP, the AP 20 of 20
and another HaLow station 20 of 20 (with its web UI), internet (20 of 20 pings, 5 MB HTTPS at 4.4 Mbit/s), under 1 ms
to the router. The display API answered as a board without a display connector should (67 items, commands refused with
"the display is not running", enabling it refused). Validation over `config check`: the 6 cases scoped to the XIAO plus
3 Ethernet cases (Ethernet refused on the XIAO). Then 10 minutes without a restart, HaLow up, USB present, 190 of 190
internet pings, and no panic, assert, watchdog or brownout line in the log.

## v1.8.1 runs (2026-12-21)

Bench: four RC32s (rc32-ed28 the HaLow AP, three stations, two with the W5500 hat) and three XIAOs (two Seeed, one
Elecrow).

- **Unit tests:** `clients_table_test.js` 8 groups passed (including the new map-details group: tooltip, stable map key
  while values change, short labels for wide rows), `flasher_test.js` 92 of 92, and the demo's config validation port
  matches the firmware's.
- **Pre-release build** (before the review fixes for uptime wrap and icon fit): installed over the web upload on all
  seven units with settings kept. The AP's `/api/clients` listed every unit with its interfaces and roles, battery, GPS
  state and uptime; a station's unplugged Ethernet LAN was reported down. The four RC32s were renamed to `rc32-xxxx`
  over `/api/config`; the three XIAOs, still on factory settings, took `xiao-xxxx` / `xiao-elecrow-xxxx` by themselves.
- **Release images:** installed over the web upload on the four RC32s and two XIAOs (one XIAO stayed on the
  pre-release build for the online-update check). Each came back on 1.8.1 with restart cause
  `ota`, name kept. About a minute later the AP's `/api/clients` listed all seven units, each with its HaLow link up and
  its interfaces, battery (RC32s), GPS state (RC32s) and uptime.
- **Not tested:** the hardware-in-the-loop suite (`hil.py`); the map with a GPS fix or with a HaLow mesh.

## v1.9.0 runs (2026-12-23)

Signed management (docs/MGMT.md). Bench: two RC32s (Heltec backend) and two Seeed XIAOs, all on USB to one Windows PC.
**Test bed:** rc32-d8ec became a HaLow AP on a private test network (its own SSID and password, channel 44 / 8 MHz,
away from the network of the other units) with TCP port forwards 8081 and 8082 to the static HaLow addresses of two
stations: xiao-44f8 (USB LAN to the PC, console) and rc32-dd60 (console only; a second uplink, a Wi-Fi client of the
AP's 2.4 GHz AP, so it runs several uplinks). Through the forwards the PC reaches each station from its uplink side
(the station sees the AP's HaLow address), without any route on the PC. xiao-d2d8 stayed a station of the other
network on the factory HaLow credentials. `tools/mgmt_ref.py` was the signing client.

- **Shared vectors on the units:** `mgmt selftest` (kid, canonical strings incl. UTF-8 arguments, request and reply
  signatures, the `/api/mgmt` signature, X25519 pairing with the vectors' keys, AES-GCM fields) printed "all vectors
  match" on both RC32s and both XIAOs.
- **Baseline:** with 1.8.1 on xiao-44f8, an admin request from its uplink side answered 403.
- **Firmware verify:** every OTA upload of 1.9 (over 1.8.1 and over 1.9) booted with `pending_verify` and
  `verify.rollback` `bootloader`: the bootloaders on these boards were built with rollback. Each image was kept after
  60 s healthy. On rc32-d8ec the HaLow station took 136 s to associate after the update, so the trial window became
  `max(confirm_s, 600)` s instead of 300. An upload with `confirm_s` was kept only after `POST /api/fwup/confirm`.
  Config POSTs during a trial answered 409 `fw_pending_verify`.
- **hil.py mgmt, final XIAO build on xiao-44f8 through its uplink side:** tiers basic, config, confirm, slow and
  factory passed in full: the pairing paths and refusals (default admin password, `sys.mgmt_parent_pair` off, missing
  login or CSRF header, already paired), signed requests with chained nonces, `/api/mgmt?c=`, the signed re-key (reply
  under the old key, proof under the new), LAN and console pairing, signed and refused unpair; rev, if_rev 409, check,
  apply=0 merge and `?saved=1`, live apply; commit-confirm (live keep, live revert after 60 s, the revert endpoint, a
  restart change kept, apply=0 with the timer at the restart, 409 while pending, wrong rev 409, idempotent confirm); a
  nonce 125 s old refused; a change never confirmed reverted on the 4th boot; a wrong `halow.pass` sent encrypted with
  `confirm_s=120`: the station dropped off, reverted by itself at 122 s of uptime (cause `config_revert`) and was back
  over HaLow 137 s after the POST, listed by the AP with `fm` and `mg` 2; a signed factory reset answered signed, left
  the unit unpaired, and the LAN export restored everything. The window tier: 30 minutes after the boot pairing from
  the uplink side answered 403 `expired`; `POST /api/mgmt/arm` on the LAN opened a new window and parent pairing
  worked again; arming from the uplink side was refused. Final XIAO build, all tiers: 70 + 47 + 11 checks passed, 0
  failed (two tier aborts in the first final run were the bench relay below; re-run with the retrying client: attacks
  and secrets 47 of 47).
- **The attacks and secrets tiers** passed in full on the earlier XIAO build through the uplink side (78 checks with
  basic and config): replay, unknown, expired and evicted nonces, wrong kid (nonce kept), bad signature (counted),
  form and multipart bodies, a `plain` argument, NUL bytes in the body and in an argument, duplicate and empty keys,
  an unsignable path, a malformed header, tampered argument / body / method / fm, the Host and CSRF refusals signed,
  404 signed, UTF-8 and spaces in arguments, the Basic block (429 after 5 failures, a signature from the same peer
  still admitted, released after 30 s), heap steady over 40 signed requests; masking with `*_set` and open flags, the
  clear LAN export, the encrypted signed export, encrypted secrets in a signed check, wrong AAD / wrong key refused,
  an unsigned `{"enc"}` refused, the masked document posted back keeping every secret. On the final build both tiers
  passed again (47 of 47), with a bodyless `application/json` POST as the relays send it and the 406 for a signed `GET
  /`.
- **rc32-dd60 (RC32 station with two uplinks):** an unsigned admin request to its HaLow uplink address answered 403
  (the several-uplinks rule); signed requests were admitted; console pairing printed one JSON line; parent pairing
  over HaLow inside the window paired it; encrypted `wifi.sta_pass` in a signed check, a signed live change with a
  confirm, a signed export that decrypts, signed unpair. Final RC32 build: 10 of 11 and 5 of 5 (the miss: `mg` in the
  AP's merged client list still 1 seconds after pairing, one sharing round behind); with a forward to its Wi-Fi uplink
  address, parent pairing there was refused inside an open window (HaLow uplink only) while the same pairing over
  HaLow worked, and a signed request over the Wi-Fi uplink was admitted (6 of 6).
- **xiao-d2d8 (factory HaLow credentials):** the window stayed closed with reason `default_halow` once the admin
  password was changed (the open `/api/mgmt` gives no reason); a console factory reset erased the key (signed requests
  then 401 `unpaired`, a new rev salt). The real web UI (Edge, Playwright): the HaLow password field empty with
  "unchanged (set)", the Management card, and the document Save would post (captured, not sent) had every secret `""`
  with its flags; it validated on the unit and, saved, kept every secret, with no restart pending.
- **Validation cases:** `validate_morse` on xiao-d2d8 12 of 12 (with the 1.9 cases); the 13 cases tagged 1.9 on
  rc32-dd60 13 of 13 (`config check`). The demo port matches: 177 of 177. `ui_smoke.py`: 32 of 33 in the mock; the one
  failure (bignet: the Internet box height) also fails on the v1.8.1 UI.
- **Rollback of a broken image:** a XIAO image built with `-DHLR_TEST_HALOW_OFF=1` (HaLow never started), uploaded
  over the USB LAN, booted on trial and rolled back by itself 603 s after its boot (restart cause `fw_rollback`); the
  unit came back on the previous image with HaLow up and nothing on trial. The ota tier also started a signed
  `/api/fwup/install` with `force` and `confirm_s` (it failed for want of internet, as expected) and refused
  `confirm_s` below 60 (11 of 11).
- **The RC32 AP (rc32-d8ec, final build) over its LAN:** attacks, secrets, config and confirm 71 of 71. Its heap with
  two HaLow stations, its 2.4 GHz AP on and three port forwards relaying the tests: 59 KB free, 46 KB minimum
  (`sys.heap_min`); a XIAO station: 120 KB free, 109 KB minimum. Not measured with 6 stations.
- **Bench artifact:** the AP's port-forward relay refused about 2% of the connections under the test's rapid
  connection churn (`port_forwards[].errors` 7 of 332); the test client retries a refused connection (the request
  never reached the station).
**Release images (2026-12-23).** The shared vectors were regenerated with a fictional factory MAC (0E5EA1000042, in
place of a real board's) before the release; only the on-device self-test's expected values changed in `mgmt.cpp`.
The release images were rebuilt from the release commit (RC32 d813c37e, XIAO b6fbb014, XIAO Elecrow 204a29a5); the
images tested above (RC32 e2791dbc, XIAO b2026874) were the same tree before that change, rebuilt byte for byte from
it. The RC32 release image went onto the test network's AP over HaLow (a web upload through the GL-MT1300 and the RC32
on its USB, 2.8 MB in 2 minutes): booted on trial, kept after 60 s healthy, and the management server read both
stations' configuration over the signed path through it. End to end with the SegAP management server (pairing over
USB and over HaLow, signed changes with confirm and revert): see the server's DESIGN.md, "Signed management".

- **Not tested:** the app-level rollback fallback (every bootloader here supports rollback); an online install with
  `confirm_s` that downloads (the test network has no internet: the job started and failed with "cannot connect to
  GitHub"); the NVS room refusal (NVS was never full); `lat` / `lon` / `fix_s` (no GPS fix indoors); pairing through a
  phone (SegAP) and the management server; the USB-WAN pairing path (no RC32 in usb.mode wan on this bench); the
  Elecrow and RC32-Morse builds on hardware (built only); an AP with 6 stations.

## v1.10.0 (2026-12-23, a pre-release; superseded by v1.10.1)

Phase 2 of signed management (docs/MGMT.md §12): tunnels, signed uploads, `sys.boot`, `sys.remote_admin_from`; the
loop watchdog; the vendored web server with a safe form parser. **Not run on hardware yet**: the PC's USB hub with the
four bench boards was in an error state the whole session (no board on USB), the test HaLow network was down from about
13:30 to 16:50 UTC, and after it came back its AP (rc32-d8ec) was paired with the live management server under a new
admin password; images are kept unflashed until the coordinator clears it.

- **Builds** (`build.ps1`, the firmware tree of 5e448da): every variant compiled and passed the post-link checks; each
  image carries `HaLowRouter/1.10.0` and its one board tag. App images (SHA-256): RC32 `d5d9d0c5…628f` (2844672 B),
  XIAO `9479149a…b4f4` (2716560 B), XIAO Elecrow `bb486be2…3642` (2716608 B), RC32-Morse `b72f2942…e70b`
  (2781792 B); merged RC32 `bbeec410…6539`, XIAO `b92444b7…a98f`, XIAO Elecrow `9f4c9b1a…18d2`, RC32-Morse
  `98288a0c…6e94`.
- **Shared vectors:** `mgmt_ref.py selftest` passes with the new `uploads` section (two signed uploads of a 4096-byte
  test image); `mgmt selftest` on the unit checks the `ota-confirm` vector too (not run on a unit yet).
- **Validation parity:** `check_validate_parity.js` 185 of 185 with the 8 new `sys.remote_admin_from` cases (the
  firmware side, `config check` on a unit, not run yet).
- **UI smoke** (`ui_smoke.py`, mock): 37 of 38; the new checks pass (the Management card lists the tunnel lease with its
  counters, Close tunnels posts `/api/mgmt/tunnel/close`, *Only from* posts `sys.remote_admin_from` as a list and shows
  it again after a reload); the one failure (bignet: the Internet box height) also fails on v1.8.1 and 1.9.
- **HLRT1 client:** `mgmt_ref.tunnel_connect` / `http_over` against a local stand-in via unit (OK and `ERR token`).
- **Code review** (a second reader over the whole change) found, and this branch fixed: a pcb allocation in the
  tunnel handshake that lwIP could satisfy by aborting the very connection being handled (now `tcp_alloc` at the
  lowest priority: it fails instead); form fields of a failed multipart parse that later requests read as their own
  arguments (pre-existing, in the core's WebServer); signed-upload arguments read by name, so a form field could stand
  in for the signed `confirm_s` (now from the query only); a signed upload without a PSRAM buffer streamed to flash
  before its hash was known (now refused 503); a new lease after an expired one kept the old connections.
- **Web server parser, host test** (`tests/host/run_host_tests.py --original`, the parser built on the PC with a
  scripted client and a fake clock): the vendored parser passes 11 of 11 (a complete form; first boundary then closed:
  gives up in 10 ms; then silent: 400 after the 20 s stall limit; silence in a part header; a close in a text field;
  lines that never start a part; a trickle ended by the 15-minute deadline; a file part that stops, and the next
  request reads its own body; a 300 KB JSON body refused before it is read; one cut short). The core's original
  `Parsing.cpp` fails 9 of the same 11: six requests are still in the parser after an hour of fake time, and the
  aborted form's `plain` field (`{"stale":1}`) is what the next request reads as its body.
- **hil.py** has three new `mgmt` tiers for the bench: `tunnel`, `sota` (signed uploads) and `parser` (a multipart
  body that stops after its first boundary, closed or silent; stalls in a part header and in a field; an aborted form's
  `plain` field; a 300 KB JSON body; the console and HTTP answering throughout, no restart).
- **Not tested:** everything on hardware: the tunnel through a via unit, the signed upload and its hash refusals, the
  flash-write time of a signed image against the 30 s tunnel idle timeout, `sys.boot`, `remote_admin_from` on a unit,
  the loop watchdog, the parser fixes, and the Elecrow and RC32-Morse images.

## v1.10.1 (2026-12-23)

**The bench failure** (1.10.0, reported by the management-server session): the server's 2,844,672-byte image
uploaded signed to the AP rc32-d8ec through the tunnel of rc32-ddc4 (the via unit, on the GL-MT1300's USB) stopped
after 104,828 bytes reached the AP; 41 s later the AP's parser gave up ("upload aborted") and the router's agent got a
broken pipe. ddc4 afterwards: `heap_min` 34,715 B, under the HaLow RAM guard's 48 KB bulk floor. The same image
uploaded straight to ddc4 over USB, and live signed calls through the tunnel, worked.

**Cause** (from the code; the bench numbers fit it): the relay acknowledged the fast side's data only as it went on,
but the fast side (USB) still filled a whole 64 KB receive window, and those frames stayed in their USB driver
buffers, which are internal RAM (`usbnet.cpp` copies each frame into `malloc`, under the 4 KB PSRAM threshold), while
they waited; and toward HaLow lwIP could push its whole 64 KB send buffer into the HaLow driver at once, a driver packet
in internal RAM per segment. Together that is well over the ~100 KB the via unit has free: the guard dropped bulk HaLow
frames, lwIP retransmitted on doubling timeouts, and after 30 s without progress the relay's idle timeout cut both
sides.

**Fix:** what waits in the relay is copied into a PSRAM pbuf (the driver buffer is freed at once), and at most
8 segments (11,680 B) are queued toward the far side unacknowledged. Port forwards share the relay and get the same
toward their LAN host. `sys.mgmt.tunnel.refused_by` counts refusals per code.

- **Host test** (`tests/host/run_host_tests.py`, the relay on a fake lwIP, a model of a HaLow link that drops frames
  once more than 24 KB is queued and then recovers only through doubling retransmission timeouts): 2.8 MB from a fast
  side through a 45 KB/s link arrive in order in 63 s, the reply comes back and both sides close; at most 11,680 B
  queued toward the slow side and one frame of driver buffer held; the same with a quarter of `tcp_write` calls
  refused; 300 KB over a 3 KB/s link (100 s, never idle 30 s). 1.10.0's relay in the same model holds 66,990 B of
  driver buffers and is cut by the idle timeout after 31.5 s, as on the bench. Parser tests: 11 of 11, as for 1.10.0.
- **hil.py** tier `tunnel` now also sends a 2 MB body through the tunnel to the destination's `/api/ota` (signed with
  the via unit's key, so answered 401 only after the whole body) and checks `refused_by`.
**Second bench report: an AP under the guard.** rc32-d8ec (1.10.0, RC32 HaLow AP with three stations, Wi-Fi AP and
client on, paired, tunnel listener up): `mem.int_free` 47,255 B (under the 48 KB bulk floor: `halow_tx_dropped_lowmem`
1822), the stations' signed status reads behind it timing out now and then. On 1.9.0 the same AP measured 59 KB free
with two stations (above). 1.10.0's own share: the loop watchdog's task (3 KB stack and its control block, about
3.4 KB) and the tunnel tables in static RAM (connections 1,696 B, allowed list 192 B, leases 64 B, the signed upload's
state 236 B): about 5.6 KB. The rest of the gap is the third station and the Wi-Fi client. `int_min` 10 KB and the
driver's RX allocation failures fit a TLS session (mbedTLS allocates in internal RAM here), i.e. the GitHub download
of the 1.10.0 rollout, not the steady state.

**Fix (1.10.1):** the loop watchdog checks from an esp_timer callback (no task); the tunnel tables are made in PSRAM by
the first listen or lease, and its 500 ms sweep runs only while a lease or a connection exists; the client registry
(3 KB) and the `<name>.lan` tables (6 KB), the DNS proxy's buffers (3 KB) and the port-forward tables (1.7 KB, only
with rules) moved to PSRAM. RC32 build: `.dram0.bss` 96,984 B to 81,168 B (static internal RAM 116.3 KB to 100.7 KB),
plus the watchdog task's ~3.4 KB at run time: about 19 KB more free internal RAM than 1.10.0, about 13 KB more than
1.9.0. The guard's floors are unchanged (see the coordinator report).

- **Builds** (3476a5a): every variant passed its post-link checks; each image carries `HaLowRouter/1.10.1` and its one
  board tag. App images (SHA-256): RC32 `21c012d2…f150` (2845632 B), XIAO `f63a819c…cb1d` (2717488 B), XIAO Elecrow
  `e80cb99e…5610` (2717536 B), RC32-Morse `419200e2…31cb` (2782656 B). Host tests: relay 7 of 7, parser 11 of 11.
- On hardware: see the bench runs below.

## Bench runs of 1.10.0 and 1.10.1, 2026-12-23 (with the SegAP management server)

Bench: a private HaLow network, AP rc32-d8ec (RC32, Wi-Fi AP, three stations) and the stations rc32-ddc4 (on a
GL-MT1300's USB, the server's way in), xiao-44f8 and rc32-dd60; all paired with the management server, which works
through the router's agent (segapd 0.7.0-1).
- **1.9.0 to 1.10.0:** ddc4 by its web upload from the router (Basic `/api/ota`, 27.7 s, `confirm_s` 600, kept);
  d8ec, 44f8 and dd60 by the server's rollout from the GitHub pre-release (installed with force: not the newest stable
  release), one at a time, the stations first and the AP last, each kept once back healthy (363 s in all).
- **caps, `sys.boot`:** `caps.mgmt.tunnel` and `ota` true; the server tells a restart by the boot id.
- **Tunnel:** the AP reached through ddc4's tunnel (the lease from the router's USB address); live signed calls 0.3 s.
- **Signed upload:** the server's image to ddc4 over USB (about 46 s with the hand-over to the router), kept; a
  reinstall of the running version followed by its boot id.
- **Parser** (ddc4, 1.10.0): a multipart request stopped after its first boundary and closed: the unit answered 2 s
  later; the same kept open and silent: 400 after the 20 s stall limit, another request answered meanwhile (after
  17 s); the console answered throughout. (1.9 froze in both cases until a power cycle.)
- **Found on 1.10.0, fixed in 1.10.1:** the signed upload through the tunnel to the AP stopped after 104,828 B (above).
  With 1.10.1 on the via unit: 2.84 MB through the tunnel to the AP in about 45 s, ddc4's `int_min` stayed at
  58.8 KB, no HaLow frame dropped.
- **Found on 1.10.0, fixed in 1.10.1:** the AP under the guard (above): pings of 1000 B and more from the router to
  the stations (through the AP) were all lost while small ones passed, and the stations' larger answers (status, log,
  configuration) timed out. On 1.10.1 the AP idles at 67.7 KB free with three stations (Wi-Fi AP only); every packet
  size reaches the stations; live configuration reads of all four units took 0.4-1.7 s. While it relays a bulk upload
  to a station it still dips under the floor (`int_min` about 37 KB): the upload is slower but completes.
- **1.10.1 on all four** from the server's images: ddc4 over USB, the AP through the tunnel, 44f8 and dd60 over two
  HaLow hops (43.6 s and 78 s). dd60 needed a restart first: on 1.10.0, after an hour up, its `int_min` was 4-10 KB and
  three uploads timed out.
- **Not run on hardware:** the loop watchdog (never triggered), the Elecrow and RC32-Morse images
  (`sys.remote_admin_from`: see below).

**Third bench report: a restart nobody recorded.** rc32-ddc4 (1.10.1 of 3476a5a, the station on the router's USB that
forwards all the router's traffic into HaLow) restarted by itself at 19:25:33, about 90 s after a routed 2.8 MB upload
through it to rc32-dd60 failed; `sys.last_restart` `{"cause":"software","uptime_s":null}`, reset reason 3 (SW), the
previous boot's log lost. The loop watchdog was not it: it writes its record (`loop_stuck`, `where`) into RTC memory
before `esp_restart()`, and the next boot reads that back; a SW reset without a record was, by the firmware's own
account, an assert in the HaLow driver (MMOSAL asserts print a backtrace, wait 1 s and call `esp_restart()`), the only
other caller of `esp_restart()` (the driver's own record of the failure, `preserved_failure_info`, is zeroed at boot in
this build). The routed path from USB to HaLow runs in the tcpip thread, never in the loop task, so it could not have
held the loop; but it could empty internal RAM: every frame from the USB host was copied into internal RAM, and while
the tcpip thread waited on the HaLow link (up to 20 ms a frame) the frames queued in its mailbox, up to 64 of them,
about 96 KB: more than the unit has. Driver allocations then fail, and the HaLow driver asserts.

**Fix (1.10.1, second round):** USB frames are received into PSRAM; the HaLow driver's assert handler is wrapped
(`--wrap=mmosal_impl_assert`) to record `halow_assert` with the driver's file id and line; every other `esp_restart()`
without a record is recorded as `software` with the task that called it (a shutdown handler); the last 1.5 KB of the
log is kept in RTC memory and printed at the start of the next boot. Builds (e5c02c9), app images (SHA-256): RC32
`db597fb8…bfa7` (2847248 B), XIAO `9ba87ca8…a91d` (2719072 B), XIAO Elecrow `89940bff…70b1` (2719104 B), RC32-Morse
`0469f35d…08f4` (2784192 B); every post-link check passed, the assert wrap included.

**On the bench (the e5c02c9 build, the one released):** all four units installed it from the server's images (ddc4
over USB, the AP through ddc4's tunnel, the two stations routed through ddc4 over two HaLow hops). Through both routed
2.7-2.8 MB uploads ddc4's `int_min` stayed at 84 KB (34 KB on the earlier build) with no HaLow frame dropped, and no
unit restarted by itself. The XIAO's upload answer was lost on the way (it restarted onto the image first; the
management server now checks the unit in that case) and the image was kept. A reboot from the server is recorded as
`{"cause":"reboot","uptime_s":231}` and the next boot's log starts with the previous boot's last lines ("the last
lines before this restart (reset reason 3)"). The first boot after the update from the earlier 1.10.1 build reported
`software` (that build's record is not read back by this one): once, on the upgrade.
- **`sys.remote_admin_from`** (after the release, on rc32-dd60, set from the management server; the probe a wrong login
  from the router, which reaches the station through the via unit's NAT as 192.168.160.102): remote admin off: 403;
  on, only from `192.168.160.102/32`: 401 (admitted, the login refused); only from `10.99.0.0/16`: 403; off again: 403.

## 1.10.2: a HaLow station that stood still under traffic (30 Dec 2026 to 1 Jan 2027)

Rig: an RC32 station, its USB network ("lan") on an ESP32-P4 board that takes its internet from it, 5 dBm; a second RC32 as
access point with a phone as its uplink. Traffic: a Wi-Fi client of the P4 board, or the board's web page every 2 s.

| Firmware | Traffic | Result |
|---|---|---|
| 1.10.1 | a 25 s download every 90 s, a ping per second | stuck after 8 minutes (`loop_stuck`, `net`), 180 s until the restart; the same about every 5 to 10 minutes of a night |
| 1.10.2 without the power save change | the same | 42 minutes without a fault (1784 of 1795 pings, about 530 kB/s in every download); later the chip fault came once by itself: found by the health check, back on HaLow after 22 s |
| 1.10.2 as released | 80 s and 45 s at full load | no request lost |
| 1.10.2 as released | a page every 2 s for 62 minutes, 58 MB over HaLow | 1847 of 1848 pages, no restart, no chip restart, `int_min` 66 KB |

- **Dead chip on purpose:** `halowtest chip`: the driver gives up after 10 s, back on HaLow after 20 s. `halowtest chip restart`
  (the call that used to hang): restart after 23 s with `loop_stuck`, back after 30 s. The driver's messages are in the next boot's log.
- **Address of a USB uplink:** 7 cases in `tools/check_validate_parity.js`, 4 of them fail with the old rule.
- **Installed** through the management server over the P4 board's USB (signed upload, 2.8 MB, under 45 s), kept after its confirm.
- **Not run on hardware:** the two XIAO images; they build and pass every post-link check.

App images (7754801, SHA-256): RC32 `cc5d31cd…b2e4` (2849408 B), XIAO `6f1f6cd8…108b` (2720032 B), XIAO Elecrow `d970351d…c4a6` (2720064 B).

## 1.11.0: UDP NAT, position from the host, networks kept apart, blocked devices (1 Jan 2027)

Rig: four RC32 boards. One has its USB network ("lan") on an ESP32-P4 board and HaLow as its uplink; two are HaLow and Wi-Fi
access points on the USB of a SegAP device (ESP32-P4); one is a HaLow access point with a phone as its uplink.

| Test | Result |
|---|---|
| Install: signed upload from the management server, through each board's host | all four boards back after 15 to 30 s with 1.11.0, kept after the confirm |
| UDP NAT: 27 STUN requests at once out of one socket, through RC32, HaLow, RC32 | 430 of 432 answered in 16 rounds, half of them with 20 ms between the requests (1.10.2: 1 of 27 in each round); over a cable without a HaLowRouter 215 of 216. Three rounds a few minutes before had 3, 26 and 25 of 27, at a time when a download over the same link was slow, too; the cause was not looked for |
| Load over the same path | 5.3 + 1.1 Mbit/s for a minute; an earlier 1.11.0 build 2.8 + 1.0 Mbit/s for 4 minutes |
| Position from the host | shown on three boards, and gone again after it was cleared |
| Networks kept apart: Wi-Fi and HaLow of one board | a ping from one to a device in the other: no answer; the internet works in both |
| Blocked Wi-Fi device | thrown out at once, without a restart, and refused again each time it tried to come back |

- **The released RC32 image is the one that ran on the four boards.**
- **GPS hat:** an RC32 with the Heltec GPS hat found its receiver on GPIO 44 at 9600 baud and read more than 6000 sentences
  without a checksum error. It saw no satellites (the receiver reported the antenna as open), so a position was not tested.
- **Host tests** (`tests/host/run_host_tests.py`): TCP relay 7 of 7, networks kept apart 40 of 40, UDP NAT 108 of 108, web server's
  parser 11 of 11. `check_validate_parity.js` 196 of 196, `clients_table_test.js` 8 groups, `flasher_test.js` 92 of 92,
  `mgmt_ref.py selftest` passes.
- **UI smoke** (`ui_smoke.py`, mock): 42 of 43. The one failure (bignet: the height of the Internet box) is there since 1.8.1.
- **Not run on hardware:** 1.11 on the XIAO and on the XIAO with the Elecrow module (the images build and pass every post-link
  check); the drop of packets with a forged source address, on LANs with NAT (host tests only); port forwards; a WebRTC call; a run of 24 hours.

App images (4305968, SHA-256): RC32 `72e8c0d0…ede6` (2860736 B), XIAO `cfde1515…af4e` (2731472 B), XIAO Elecrow `d4ae8d44…0ef0` (2731504 B).
