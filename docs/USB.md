# USB network

The ESP32-S3's USB-C port can be a network adapter as well as the serial console. One cable then
carries both: a **CDC-NCM** network interface and a **CDC-ACM** serial port. The setting is
`usb.mode` (**Network → USB network → Mode**), applied at boot:

| Mode | Web UI | Who is the router | Boards |
|---|---|---|---|
| `off` (default on the RC32) | *Disabled* | No USB network. The port is the chip's own USB-Serial/JTAG port (console and flashing), as on a stock board. | every board |
| `lan` (default on the XIAO) | *LAN* | The unit. The USB host (a PC, Raspberry Pi or phone) gets an address from the unit's DHCP server and reaches the unit's networks and its uplink. | every board |
| `wan` (new in 1.6.0) | *Uplink (WAN)* | The USB host. It gives the unit internet: a phone running [SegAP](https://github.com/oshri-almog/SegAP/wiki/RC32-HaLow-boards-on-USB), or a PC that shares its connection. The unit shares it with its HaLow, Wi-Fi and Ethernet networks. | RC32, default (Heltec) build only |

```
 lan:  PC / phone ──USB── [RC32]  ))) HaLow (((  ...        the RC32 routes for the USB host
 wan:  internet ── phone ──USB── [RC32]  ))) HaLow ((( remotes and their devices
                                                             the phone routes for the RC32
```

## Common parts

| Piece | Where |
|---|---|
| USB device | A composite device: the serial port (interfaces 0-1) and the NCM network adapter (2-3). VID `0x303A`, PID `0x4071` (Espressif's development PID), product "HaLowRouter", serial number = the unit's factory MAC (12 hex digits, the same as `sys.mac` in the status). It asks the host for 500 mA. |
| Speed | USB full speed: a 12 Mbit/s bus, about 5 Mbit/s of IP traffic. |
| Code | `firmware/HaLowRouter/usbnet.cpp` (TinyUSB task, descriptors, NCM glue, console, maintenance and safe mode), `netmgr.cpp` (DHCP server in `lan` mode, the uplink in `wan` mode, status), `uplinks.cpp` (failover). TinyUSB is vendored in `firmware/libraries/TinyUSB_HaLow`. |
| Link | Up while the host has configured the device and selected the NCM data interface; down on unplug or suspend. If frames wait and the host takes none for 1 s, the unit drops off the bus for 800 ms so that the host enumerates it again (when that repeats, the wait grows up to 60 s). |
| Port | With `usb.mode` `lan` or `wan`, the USB-Serial/JTAG port (`303A:1001`) is gone while the firmware runs. The console moves to the new serial port, see [Serial console](#serial-console). |

Implementation details (PHY switch, descriptors, data path): [firmware/README.md](../firmware/README.md#usb-network-adapter).

## LAN mode

The USB host gets its own routed LAN, 192.168.N.0/24 with the unit at 192.168.N.1 and DHCP from .100 to
.199. N (170-249) comes from the unit's factory MAC, so units usually differ. The unit hands itself out
as gateway (unless *Offer default gateway* is off) and, with the DNS proxy on, as DNS server, so
`http://router.lan` opens the web UI. Windows 10/11, Linux and Android have the driver built in.

The host names the interface after the MAC the unit gives it. In `lan` mode that is the chip's
universal Bluetooth MAC, so Linux's `cdc_ncm` driver names it `ethN` (desktop distributions may rename
it to `enx...`) and Android treats it as Ethernet. Whether Android then sets up the network by itself
depends on the phone: in a v1.2.0 test a phone used it for internet; a Galaxy S10 (Android 12) showed
the cable notification but did not start DHCP on it, and SegAP sets the link up itself (root).

Setup, the address, *Offer default gateway* and the host notes: [SETUP.md](SETUP.md#usb-network).

## Uplink mode (WAN)

In `wan` mode the USB host is the unit's router. Use it when the phone has the internet and the RC32
should share it, for example over HaLow with remotes far away. The USB interface is then not a LAN:
no DHCP server on USB, and no `usb` entry in the LANs, the leases or the client list.

### Setup

SegAP sets everything up by itself over the serial console (see [With SegAP](#with-segap)). By hand:

1. **Network → USB network**: set **Mode** to *Uplink (WAN)*. Leave **Allow admin from the USB host**
   on if the host should manage the unit.
2. **Network → WAN / Uplinks**: the *USB* uplink appears. Set its **Protocol**:
   - *Static address*: the unit's address on the USB link, its netmask, the **Gateway** (the USB
     host's own address on the link) and DNS servers. SegAP uses 10.48.K.2/24 with the phone at
     10.48.K.1.
   - *DHCP client*: when the host runs a DHCP server on the link.
3. With other uplinks, use the arrows to place USB in the priority order. It is last by default.
4. **Save & Apply**. The unit restarts.

The same on the serial console, in one line:

```
config set {"usb":{"mode":"wan"},"wan":{"ifs":{"usb":{"dhcp":false,"ip":"10.48.2.2","mask":"255.255.255.0","gw":"10.48.2.1","dns1":"1.1.1.1","dns2":"8.8.8.8"}}}}
```

The configuration keys:

| Key | Meaning |
|---|---|
| `usb.mode` | `wan` |
| `wan.ifs.usb` | `dhcp`, `ip`, `mask`, `gw`, `dns1`, `dns2`, as for the other uplinks. The factory block is a DHCP client with a static template 192.168.1.2/24, gateway 192.168.1.1. |
| `wan.order` | the priority order, for example `["eth","halow","wifi","usb"]`. A name left out goes last. |
| `usb.wan_admin` | admin from the USB host, on by default (see below) |

Some rules that differ from the other uplinks:

- A Quick Setup preset sets every uplink back to DHCP, but not the USB uplink: its static address
  belongs to the USB host's link.
- When the one uplink of a unit moves to USB (for example from an Ethernet WAN), the old static
  address block stays with the old interface; the USB uplink keeps its own block.
- A unit whose USB uplink has **Allow admin from the USB host** on may have no LAN at all: the USB
  host still reaches the web UI. Without it, a unit needs a LAN or remote admin, as before.

### Addressing and DNS

- **Static:** the address is on the interface from boot, also while no host is attached. Its link is
  down until the host selects the NCM data interface.
- **DHCP:** lwIP's own DHCP client on the USB interface. It starts the first time the host selects the
  NCM data interface and sends the unit's host name (option 12). An unplug only takes the link down:
  a lease that is still valid stays on the interface, and it is checked again when the host comes back.
- **DNS:** a static block's `dns1` / `dns2`; with DHCP the servers of the host's lease. They are used
  while USB is the active uplink, also when it is the only one.

The log shows `usb: uplink 10.48.2.2/255.255.255.0 gw 10.48.2.1, ...` (static) or
`usb: uplink, DHCP client, ...` at boot, then `usb: uplink got <ip> gw <gw>` and
`usb: uplink lost address` when the address changes.

### Admin from the USB host

`usb.wan_admin` (**Allow admin from the USB host**, on by default) lets the USB host open the web UI and
the API without `sys.remote_admin`. The exact rule: `usb.mode` is `wan`, `usb.wan_admin` is on, the USB
uplink has an address and a gateway, and the connection goes **to the unit's USB uplink address**
and comes **from the uplink's gateway address**. Both ends are checked: lwIP accepts a packet for any
of the unit's addresses on any interface, so the local address alone would let in any host that can
route to it, and the source alone could be forged from another interface.

Only the host itself is let in. Devices behind the phone (its Wi-Fi hotspot, say) keep their own
source address when the phone forwards their traffic, and are refused unless remote admin is on. The
login is the same as everywhere else; SegAP keeps it on the phone.

### Interface name on the host: usbN, not ethN

In `wan` mode the host side of the link gets the Bluetooth MAC made locally administered (bit 0x02 of
the first byte set; if that equals another MAC of the unit, bits 2-7 of the first byte change until it
does not). Linux's usbnet layer names a CDC-NCM device with a locally administered MAC `usbN`, and one
with a universal MAC `ethN`. Android's Ethernet service claims only `ethN` interfaces, so it leaves a
`usbN` link alone: it does not start its own DHCP client on it or move the phone's default route, and
the app on the phone (SegAP) owns the link. Seen on a Galaxy S10 with its stock kernel: `eth0` in `lan`
mode, `usb0` in `wan` mode.

The status has both MACs: `usb.host_mac` (the host's interface) and `usb.mac` (the unit's side).

### Several uplinks, failover and the watchdog

On the RC32's default build, USB is the fourth uplink beside Ethernet, the HaLow client and the 2.4 GHz
Wi-Fi client (see [Several uplinks](../firmware/README.md#several-uplinks)):

- **Present** while `usb.mode` is `wan` and USB networking runs: not in a maintenance or safe-mode
  boot, and not after it failed to start (`usb.error`). An unplugged host is a *down* uplink, not an
  absent one.
- **Linked** while the host has selected the NCM data interface and the interface has an address.
- With two or more uplinks, the health probes, failover, failback, **Use now**
  (`POST /api/uplink/use?iface=usb`, serial `uplink use usb`) and the test faults
  (`uplink fault usb <none|link|gw|inet> [secs]`; `link` holds the USB link down in lwIP while the host
  stays attached) work as for the others. With USB as the only uplink there is nothing to fail over
  to, and no probes run, as with any single uplink.
- **Uplink watchdog** (*Reboot if no uplink is up for*, `sys.wan_watchdog_min`): a reboot does not bring
  back an unplugged or switched-off phone, so the watchdog pauses while USB is the only present uplink,
  or, with several, while USB is the active one and no other present uplink has a link. The log says
  `wan: watchdog paused: the only uplink is USB` once. When the pause ends, the full time starts again.

## Serial console

With `usb.mode` `lan` or `wan`, the console (log output and commands) is on the new serial port
(Windows: a new COM port; Linux: `/dev/ttyACM0`; Android: a CDC-ACM device that an app opens). The
bit rate setting does not matter, except 1200 (below). It works with or without DTR: without DTR, when
nobody reads, the newest output replaces the oldest, so a terminal opened later first gets up to
about 9 KB of recent log lines.

The console has no login: anyone who can plug into the unit can change its settings.

Commands (`help` lists them all; replies start with `OK` or `ERR` where there is a result):

| Command | What it does |
|---|---|
| `status` | the status JSON of `/api/status`, on one line |
| `config` | the settings as JSON, without passwords |
| `config set {json}` | saves a partial JSON, as the web API does, and reboots (`OK saved, rebooting`). The JSON must be on one line. |
| `config check {json}` | validates a partial JSON as `config set` does, never saves it |
| `log` | the system log |
| `uplink` | the uplink status; `uplink use <iface\|auto>` |
| `dfu` | reboot once with USB networking paused, to flash on the USB-Serial/JTAG port |
| `reboot`, `factory` | restart; factory reset |

**Never open the port at 1200 baud, and never send esptool's DTR/RTS reset sequence** (DTR off with RTS
on, then DTR on with RTS off, then both off) unless you want to flash: either one requests a
maintenance boot. A program that only talks to the console should open the port at another rate and
leave DTR and RTS alone (pyserial: `dtr=False`, `rts=False`; `firmware/tools/console.py` does this).

## Maintenance boot and safe mode

Two kinds of boot keep USB networking off, so that the stock port comes back:

- **Maintenance:** requested by the 1200-baud touch, esptool's reset sequence, the `dfu` command, or
  **Reboot for flashing** on the USB network page (`POST /api/usb/flashmode`). The unit reboots once with
  USB networking paused. The USB-Serial/JTAG port (`303A:1001`) is back, and any flash tool works on
  it as usual (`arduino-cli upload ... :UploadMode=cdc` waits for it). The next reset, such as the one
  after flashing, turns USB networking back on.
- **Safe mode:** three crashes in a row, each within 2 minutes of boot, keep USB networking off for
  the next boot.

The status then has `usb.paused` (`maintenance` or `safe_mode`) and the log says why. In `wan` mode the
USB uplink is absent for that boot. So a unit set to `lan` or `wan` that shows up as `303A:1001`
instead of `303A:4071` is in one of these boots (or USB networking failed to start: `usb.error` and
the log say why). The next reset, or unplugging and plugging it in again, starts USB networking again.

To give the port back for good, set the mode to *Disabled*, or send `config set {"usb":{"mode":"off"}}`
on the new serial port. Last resort: hold BOOT while pressing RST (ROM bootloader).

## Power

The USB host powers the unit. The RC32 asks for 500 mA, and HaLow transmit peaks go above the average.

- **One RC32 on a phone** works from the phone's USB-C port, with a USB-C cable or an OTG adapter. If
  the unit resets or the link drops when HaLow transmits, the phone's supply sags: use a phone with a
  stronger OTG supply, a powered hub, or power the unit separately.
- **Two or more RC32s** need a **self-powered** USB hub. A phone's OTG supply is limited (often under
  1 A for everything plugged in), and a bus-powered hub can give each port only 100 mA, less than the
  500 mA the RC32 asks for, so it may refuse to configure the RC32. (Not tested.)

## Limits

- `wan` mode needs the default RC32 build (Heltec HaLow backend). The XIAO and the RC32 Morse build
  (`-HalowBackend morse`) run one uplink and refuse it with "USB uplink needs the Heltec HaLow
  backend"; their web UI does not offer it. A stored `wan` that a build cannot run (a config restored
  from an RC32) is repaired at boot to the board's default USB mode: `lan` on the XIAO, `off` on the RC32.
- One USB host per unit, at USB full speed (about 5 Mbit/s).
- Downgrading to 1.5.x or older: firmware up to 1.5.x knows neither `wan` nor `usb` in `wan.order` /
  `wan.ifs`. Its boot repair answers `usb` under `wan` by deleting the port forwards, Ethernet and every
  LAN and WAN address, and `usb.mode` `wan` by going back to factory settings (only the HaLow radio
  settings, the Wi-Fi AP name and password and the admin login are kept). A config that never used the USB uplink is saved without them and loads on 1.5.x
  as it is. A unit that ever used it (SegAP's *Phone is the router* included) needs a reset first:
  see [Downgrade](../firmware/README.md#usb-uplink-phone-as-the-router).

## API and status

`/api/status` (and the serial `status` command):

| Field | Meaning |
|---|---|
| `sys.caps.usb_modes` | the modes this build accepts: `["off","lan","wan"]` on the RC32's default build, `["off","lan"]` on the Morse builds. Missing on firmware before 1.6.0. |
| `sys.mac` | the unit's factory MAC (the same 12 hex digits as the USB serial number) |
| `sys.default_pass` | true while the admin password is still `admin`, so an app can ask for a new one |
| `usb.mode`, `usb.started`, `usb.mounted`, `usb.suspended`, `usb.link` | the mode and the state of the host connection |
| `usb.lan_default` | this unit's own LAN address 192.168.N.1, in every mode |
| `usb.ip`, `usb.offer_gateway` | `lan` mode: the unit's USB LAN address and the gateway setting |
| `usb.ip`, `usb.mask`, `usb.gw` | `wan` mode: the uplink's live address (`0.0.0.0` while it has none) |
| `usb.dhcp`, `usb.wan_admin` | `wan` mode: DHCP client or static, and admin from the USB host |
| `usb.mac`, `usb.host_mac` | the MACs of the unit's side and the host's side of the link |
| `usb.error`, `usb.paused` | why USB networking did not start; `maintenance` or `safe_mode` |
| `uplinks[]`, `wan` | in `wan` mode the USB uplink, with `iface` `usb`, as for the other uplinks |

Settings go through `GET /api/config` and `POST /api/config` (or `config` / `config set`) as usual.
A unit that never used the USB uplink leaves `usb` out of `wan.order` and `wan.ifs` (so that older
firmware can still read its config); the firmware adds it back, last and with the factory block,
when it reads the config.

## With SegAP

[SegAP](https://github.com/oshri-almog/SegAP/wiki/RC32-HaLow-boards-on-USB) is an Android hotspot app (root
needed for this part) that drives RC32s over USB. Per RC32 it offers two directions:

- **RC32 is the router**: the RC32's `lan` mode. The phone takes an address from the RC32's USB
  network. Works with HaLowRouter 1.5.0 too.
- **Phone is the router**: the RC32's `wan` mode, HaLowRouter 1.6.0 or later. SegAP writes
  `usb.mode` `wan` and a static `wan.ifs.usb` (10.48.K.2/24, gateway 10.48.K.1, the phone) over the
  serial console; the RC32 restarts and shares the phone's internet with its HaLow network.

SegAP can turn USB networking on for a factory-fresh RC32 over the console, and opens the RC32's web
UI over the USB link (in `wan` mode through `usb.wan_admin`). The status fields `sys.mac` (the board's
identity) and `sys.default_pass` are there for apps like it. Before you downgrade an RC32 that was set
to *Phone is the router*, reset its USB uplink as described under [Limits](#limits).

## Hardware test status

Tested on 2026-12-08 with a Galaxy S10 (SM-G973F, Android 12, Magisk root, stock kernel) running SegAP
and two Heltec RC32s:

- Both RC32s updated from 1.5.0 to this firmware over USB with their settings kept. One, which ran an
  earlier 1.5.0 build, gained the GPS and battery sections and `usb.wan_admin` with their defaults.
- `lan` mode (*RC32 is the router*): the phone got 192.168.240.100/24 from one RC32 and
  192.168.229.100/24 from the other (that one still on 1.5.0), each link up within about 4 s of plugging
  in. The S10 named a link in this mode `eth0`; Android showed the cable notification but did not set up
  a network on it.
- Switching to `wan` mode from SegAP: SegAP wrote `usb.mode` `wan` and `wan.ifs.usb` static
  10.48.2.2/24, gateway 10.48.2.1, over the console; the RC32 restarted; the phone's side of the link was
  up about 4 s after the RC32 enumerated again, ping about 2 ms. The RC32 reported its USB uplink
  healthy with internet (through the phone's Wi-Fi), as backup (priority 2) behind its Wi-Fi client
  uplink. The S10 named the link `usb0`, and the RC32's admin API answered the phone over it
  (`usb.wan_admin`).
- Turning the RC32's Wi-Fi off with USB as the only uplink found a boot loop (fixed in 1.6.0). With the
  fix the RC32 booted normally with Wi-Fi off and ran past 170 s with no reset.

Not tested yet:

- A DHCP client on the USB uplink; a PC (Windows or Linux) as the USB host in `wan` mode.
- Failover to and from the USB uplink, **Use now** and the test faults on hardware (the
  hardware-in-the-loop suite has a `usbwan` group, with no recorded run yet).
- Two RC32s on one phone through a hub, and the power limits above.
- `lan` mode on Linux, Windows 10 and macOS hosts (Windows 11 and Android were tested with v1.2.0).
