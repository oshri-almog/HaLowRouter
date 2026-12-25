# HaLowRouter firmware

Router firmware with a web UI for the **Heltec HT-RC3268 (RC32 + MM6108 Wi-Fi HaLow)** with the
**W5500 Ethernet hat** in `../hardware`. It is built on Heltec's
[ESP_HaLow](https://github.com/HelTecAutomation/ESP_HaLow) Arduino core.

Each unit has three network interfaces, plus an optional USB network on its USB-C port, and you set
the role of each one in the web UI:

| Interface | Roles |
|---|---|
| **Wi-Fi HaLow** (sub-GHz, MM6108) | off · Access point · Client (STA) · 802.11s Mesh gateway · Mesh point |
| **Wi-Fi 2.4 GHz** (ESP32-S3) | off · Access point · Client · AP + client |
| **Ethernet** (W5500 or W5100 on SPI3) | off · WAN (DHCP or static client) · LAN (static IP + DHCP server) |
| **USB network** (CDC-NCM on the USB-C port) | off · LAN (static IP + DHCP server) · Uplink (WAN, DHCP or static client; RC32 default build only) |

Every interface in a client role is an **uplink (WAN)**. The default RC32 build can use several at
once and fails over between them (see [Several uplinks](#several-uplinks)); the Morse builds (XIAO,
RC32 with the Morse backend) allow one. Every interface in an AP or LAN role is a **routed LAN
segment** with its own subnet and DHCP server, NAT'd (or plainly routed) out of the active uplink.

## Features

- **Status dashboard**: uplink state, HaLow link (RSSI, noise, channel, frequency, BSSID, Morse FW version), Ethernet link speed and duplex, heap, temperature, uptime
- **Clients**: HaLow stations (RSSI, noise, AID, last seen), mesh peers (RSSI, RX bytes, TX ok/fail), 2.4 GHz stations, Ethernet devices, DHCP leases, each with the device's hostname and the router unit it is connected through. Units share their lists (UDP 5356), so every unit shows every device in the network.
- **Quick Setup presets**: Base station, Second BASE station, Remote/client, Remote with Wi-Fi backup (builds with several uplinks), Wi-Fi uplink, Mesh gateway, Mesh point, USB HaLow adapter (XIAO)
- **HaLow**: region (US/EU/AU/CA/GB/IN/JP/KR/NZ); a channel picker that reads the radio's regulatory DB; bandwidth 1/2/4/8 MHz; WPA3-SAE or open; max stations; beacon interval; DTIM; stations of the AP reach each other, or are isolated (see [HaLow AP: stations reaching each other](#halow-ap-stations-reaching-each-other)); mesh peer whitelist; scan; a remote that fails over between up to 4 BASEs (see [Several BASEs](#several-bases)); up to 4 gateways on one mesh (see [Mesh with several gateways](#mesh-with-several-gateways))
- **Wi-Fi 2.4 GHz**: AP (SSID, WPA2 password, channel, hidden, max clients), client uplink with scan, TX power
- **WAN / Uplinks**: DHCP client or static IP/gateway/DNS for each uplink; on the RC32, Ethernet, Wi-Fi, HaLow and USB uplinks at the same time with a priority order, health probes, failover, failback and a hot or cold Wi-Fi standby (see [Several uplinks](#several-uplinks)); uplink watchdog (reboots if no uplink is up for a set time)
- **Per-LAN**: router IP and netmask, DHCP server on/off, pool, lease time, NAT on/off
- **IPv4 fragments**: fragmented datagrams (large UDP, big pings) are reassembled before NAT, up to 16 KB each and 4 at a time (`HaLowRouter/ipfrag.h`; the prebuilt lwIP has no reassembly). Counters in the status `ipfrag` object.
- **NAPT** on each LAN, and **port forwarding** (up to 16 TCP/UDP rules). The Heltec core's lwIP is built
  without NAT port mapping, so forwards are relayed by the router: the LAN device sees the router's LAN
  address as the source.
- **DNS proxy**: LAN clients use the router as their DNS server. It answers `router.lan` and `<hostname>.lan` itself, `<device>.lan` / `<unit>.lan` for the devices and routers reachable from this unit, and forwards everything else upstream. You can override the upstream servers.
- **mDNS** (`http://<hostname>.local/`), **NTP** with a POSIX timezone
- **Admin**: HTTP Basic auth (failed logins blocked per address), CSRF protection, optional remote admin from the WAN (off by default); with a USB uplink, admin from the USB host itself (`usb.wan_admin`, on by default)
- **Signed management** (1.9): the SegAP management server configures a paired unit with signed requests from wherever it reaches it (over HaLow through the AP above it too) without remote admin; secrets cross the network encrypted, the web UI and `GET /api/config` never show a saved password, a config change can wait for a confirm and revert by itself, and a new firmware image rolls back unless it proves healthy. See [Signed management](#signed-management) and [docs/MGMT.md](../docs/MGMT.md).
- **USB network adapter** (optional, off by default): the USB-C port becomes a CDC-NCM network adapter plus a CDC-ACM console. The USB host gets its own routed LAN (192.168.N.1/24 by default, N = 170-249 and different per unit) with DHCP, NAT and DNS proxy, at USB full speed (about 5 Mbit/s). On the RC32 the USB host can instead be an uplink: a phone that
  routes for the unit. See [USB network adapter](#usb-network-adapter),
  [USB uplink](#usb-uplink-phone-as-the-router) and [docs/USB.md](../docs/USB.md).
- **LoRa module** (optional, off by default): on the RC32 a Waveshare Core2021-HF-M (Semtech LR2021) on the SPI3 bus next to the Ethernet chip; on the XIAO a Seeed Wio-SX1262 on the B2B connector (only with HaLow off next to the Seeed HaLow module). One job at a time: a range test (`lora ping`), a backup link (FLRC or LoRa) that shows the other units' HaLow state and can reboot them when HaLow is down, or a MeshCore repeater bridged between units over the network. See [docs/LORA.md](../docs/LORA.md).
- **Location (GPS)** (optional): an NMEA receiver on a serial line, such as the Heltec GPS hat on the RC32 (on by default there: GPIO 44, power switch GPIO 45, bit rate measured); with `gps.pins.rx` -1 the free header pins are searched. Position, altitude, speed, satellites and fix on the overview and the Location page, `GET /api/gps`, serial `gps`; GPS time sets the clock while NTP has not (`gps.set_clock`). See [Location (GPS) and battery](#location-gps-and-battery).
- **TFT display** (RC32, optional, off by default): the Heltec RS-T108 (1.08" 128x220, NV3001B) on the RC32 header shows the status on up to 8 pages of up to 16 items each, built on the Display page from a catalog of 67 items; the BOOT button turns pages; optional page timer and sleep. Needs Ethernet and LoRa off (same pins and SPI bus). It draws only after the first minute and pauses while free internal RAM is under 60 KB. `GET /api/display/items`, `POST /api/display`, serial `display`. See [docs/SETUP.md](../docs/SETUP.md#tft-display-optional).
- **Traffic and CPU load**: bytes since boot and rates (bytes per second) per interface and for the WAN, and the load of each core, in the status (`traffic`, `cpu`).
- **Battery status** (optional): a LiPo cell's voltage through a divider on an ADC pin (RC32: GPIO 7, factor 4.9, switched by GPIO 15, the GPS hat's battery port), with an estimated charge and a low warning; serial `battery [scan]`
- **Maintenance**: firmware upgrade from the web page (OTA, A/B partitions), online update from the GitHub releases with optional automatic updates (see [Online firmware update](#online-firmware-update)), config backup/restore as JSON, reboot, factory reset, ping, system log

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

## HaLow AP: stations reaching each other

The stations of one HaLow AP (a BASE) reach each other by default, as on a normal Wi-Fi AP: a remote
can ping, browse or port-forward to another remote's HaLow address, and the devices on a remote's LAN
can too, through that remote's NAT. The radio stack does not do this itself: it hands every frame a
station sends to the AP's IP stack, and lwIP neither sends a packet back out of the interface it came
in on nor answers ARP for other hosts. So the AP firmware (Heltec backend) relays at layer 2
(`HaLowRouter/halow_relay.*`, in the `tcpip_input` wrap):

- a frame from an authorized station to another authorized station goes straight back into the BSS
  (sent from the tcpip thread; the source stays the sending station);
- a broadcast or multicast frame from a station (an ARP request, say) is copied back into the BSS, and
  the AP still handles the original itself.

Never relayed: EAPOL, bridge link-local groups (`01:80:C2:00:00:0X`), DHCP to the server port 67 (the
AP is the only DHCP server), IPv6 duplicate-address checks (neighbour solicitations from `::`), and
frames from a sender that is not an authorized station. A relayed group frame also comes back to the
station that sent it. The radio stack drops a group frame with the station's own address as the source;
the duplicate-address checks are held back in case it does not (a station would take its own check
coming back as another host claiming its address). A station's own gratuitous ARP coming back is
harmless. At most 16 relayed frames wait for the tcpip thread at a time; more are dropped and counted.

**HaLow → Isolate stations** (`halow.ap_isolate`, off by default) turns the relay off: stations then
reach only the AP and its uplink, as in earlier firmware. It applies at once, without a restart (a save that
changes only this setting does not reboot). With isolation off, each station's HaLow address, its port
forwards and its web UI (when `sys.remote_admin` is on) are reachable from every other station of the
BASE and from the devices on their LANs. Turn isolation on if the remotes belong to parties that must
not reach each other.

The relay connects the stations of the same BASE only. With several BASEs (a remote that lists BASEs
and fails over between them) each BASE is a network of its own, even though they all use the same
subnet: a remote on one BASE cannot reach a remote on another.

It runs only in HaLow AP mode (in mesh modes the radio stack forwards itself) and only on the Heltec
backend: the Morse backend has no AP, and `build.ps1` checks that its builds do not link the relay.
`/api/status` shows it as `halow.relay` on an AP: `on`, `isolate`, `stas` (authorized stations it
knows), `ucast` / `bcast` (frames relayed), `tx_err` (dropped in the send step: interface down or the
radio refused), `drop_post` (tcpip queue full), `drop_nomem` (no memory for a group copy),
`drop_busy` (16 already waiting), `drop_off` (queued, then dropped because isolation was
switched on or the interface went away meanwhile), `unknown_da` (unicast to neither the AP nor a known station) and
`skipped` (frames of the never-relayed kinds above). The serial console's `ping <host> [count]`
pings from the unit, as the web UI's ping does.

## Mesh with several gateways

Up to 4 units can be gateways of one 802.11s HaLow mesh (Heltec backend, RC32 only). Each gateway
has its own uplink; the mesh points use the best gateway that has internet and move to another one
when it fails.

```
 Internet ──eth── [gateway 1  .1  pool .100-.124] )))                ((( [mesh point] ──eth── LAN
                                                      HaLow mesh
 Internet ──eth── [gateway 2  .2  pool .125-.149] )))  192.168.150.0/24  ((( [mesh point] ──eth── LAN
```

**Setup**

1. Every gateway and point uses the same mesh ID, password, region and channel.
2. On each gateway: **Wi-Fi HaLow → Mode** *Mesh gateway*, **Gateway number** 1-4 (each gateway its
   own number), then **Fill IP and pool** and **Save & Apply**. Gateway k gets router IP `.k` and the
   DHCP pool `.100+25(k-1)` to `.124+25(k-1)` of the shared /24, with DHCP, NAT and the DNS proxy on.
   **Priority** (1-9, default 5) ranks gateways that have internet: points prefer the lower number,
   then the lower gateway number. The rules are checked when you save: a numbered gateway needs a
   /24, the router IP `.k`, its DHCP server on with its pool inside its share, NAT and the DNS proxy.
3. Each gateway announces itself on the mesh every 5 s (UDP 5357 broadcast; 3 times 1 s apart after a
   change), with its number, address, pool and whether it has internet (its uplink's internet probe,
   which runs even with one uplink: `wan.probe_only` in `/api/status`). Its DHCP server answers only
   the points that lease from it, so the gateways never hand out conflicting leases.

**Points** choose by themselves (**Gateway choice** *Automatic*, the default):

- A point leases its address from any gateway, then uses the best gateway it hears as its router
  and DNS server: one with internet first, then the preferred gateway (**Gateway choice** 1-4), then
  priority, then the number. It changes only the route and DNS: its address stays.
- It leaves a gateway that loses internet for one that has it, and one it has not heard for **Leave a silent
  gateway after** (`halow.fail_s`, 40 s). It moves back to a better gateway once that one has had
  internet for **Failback after** (`halow.mesh_failback_s`, 60 s; 0 = stay). Every move breaks open
  connections once.
- **Gateway choice** *Off* uses the gateway the DHCP lease names, as before. A point that follows
  the gateways needs the DNS proxy (saving another choice with the proxy off is refused); after an
  upgrade, a point whose DNS proxy is off starts with *Off*, so nothing changes for it.
- While no gateway announces itself (a classic single gateway, or older firmware), a point behaves
  as before. After 300 s without a usable gateway it returns to its DHCP gateway.
- The overview lists the gateways a unit hears, with their internet state, and on a point a
  **Use** button (until **Auto** or a restart; `POST /api/mesh/use?gw=<1-4|auto>`). A banner shows
  conflicts: two gateways with one number, an address that does not match its number, a gateway
  outside the mesh's /24, overlapping pools, or a DHCP server that does not announce itself.
  `halow.mesh` in `/api/status` has the details.

**Reserved port:** UDP 5357 (the announcements) cannot be port-forwarded on a numbered gateway or a
following point.

**Port forwards and static addresses:** a point's address comes from DHCP and can change when it
leases from another gateway, so a mesh device that is a port-forward target needs a static address in
.5-.99 (or .200-.254). .1-.4 are the gateways and .100-.199 their pools.

**Limits**

- At most 4 gateways, /24 only. Every gateway must run this firmware with a number.
- About 16 live leases per gateway (the ESP-IDF DHCP server's limit); the client list holds 8 points
  per gateway.
- Multi-hop broadcast forwarding is not verified. No root/gate announcements, and a gateway does not
  fall back to another gateway over the mesh when its own uplink fails (the points move instead).

**Restoring a 1.2 backup** (a whole exported config without these keys): it comes back as gateway 0
(the only gateway) or, on a point, as automatic choice (*Off* if its DNS proxy is off), wherever 1.2
accepted it.

**Downgrade:** 1.2 ignores the keys. A numbered gateway keeps its `.k` address and its pool share but
loses the DHCP filter, so two downgraded gateways answer each other's points with NAKs. Set the
gateway numbers back to 0 (and one pool) before installing older firmware.

**Serial console** (test and diagnosis): `mesh` prints `halow.mesh` with the mesh forwarding counters;
`mesh use <1-4|auto>` and `mesh set failback <0-3600|cfg>` (a point, until a restart);
`mesh fault <mode> [args] [secs]` (test faults at the selection and announcement level: `inet`,
`silent`, `id`, `ip`, `slice`, `ignore`, `unreach`, `none`); `mesh leases`, `mesh inject ...`
(a gateway: DHCP test messages from test MACs `02:48:4C:52:...`, 32 per minute); `mesh poke gw <ip>`
and `mesh renew` (a point). `ping <host> [n]` pings from the unit.

**Morse backend / XIAO:** no mesh, so none of this. The keys are accepted and kept, and
`sys.caps.mesh_gw_max` is 0.

## Several uplinks

The default RC32 build (Heltec backend) can use Ethernet WAN, a 2.4 GHz Wi-Fi client, a HaLow
client (or mesh point) and the USB host ([USB uplink](#usb-uplink-phone-as-the-router)) as uplinks at
the same time. One of them is active: the default route, the
router's DNS servers and the *WAN* status follow it, and the unit moves to another one when it fails.
The Morse builds (XIAO, `-HalowBackend morse`) keep one uplink: a second one is refused when you save,
and `sys.caps.max_uplinks` is 1.

**Setup** (**Network → WAN / Uplinks**)

1. Put each interface in a client role on its own page: Ethernet *WAN uplink*, Wi-Fi *Client* or
   *Access point + client uplink*, HaLow *Client / station* or *Mesh point*, USB *Uplink (WAN)*. A
   Wi-Fi backup in AP + client mode must be on the AP's channel.
2. Each uplink has its own addressing block (`wan.ifs.eth`, `wan.ifs.halow`, `wan.ifs.wifi`,
   `wan.ifs.usb`: DHCP or static IP, netmask, gateway, DNS) and a place in the priority order
   (`wan.order`, default Ethernet, HaLow, Wi-Fi, USB; interfaces left out are added in that order). The first present uplink in the order
   is the primary. Two uplinks may not use the same static address; the same subnet is allowed after a
   warning.
3. Several uplinks need the DNS proxy (saving without it is refused): LAN devices ask the router, and
   the router asks the active uplink's DNS servers.

**Quick Setup → Remote with Wi-Fi backup** sets up a remote with a HaLow client uplink and the 2.4 GHz
client as a hot backup (Wi-Fi AP + client); pick the backup network on the Wi-Fi page.

**Health checks** (*Health check* card): every uplink is probed each `wan.probe_s` seconds (2-10,
default 5) from the tcpip thread: an ICMP echo to its gateway and, with the internet probe on, to the
`wan.probe` hosts (up to 2, default 1.1.1.1 and 8.8.8.8, public addresses outside the LANs), sent out
of that uplink with its own address. `wan.inet_probe` is `auto` (on with two or more uplinks or on a
numbered mesh gateway, the default), `on` or `off` (gateway only). An uplink counts as failed after
`wan.fail_n` rounds in a row without the replies it needs and as healthy after `wan.ok_n` rounds with
them (1-10, default 3 each).

**Selection**

- A better uplink takes over at once (failover); at most one automatic switch per 10 s.
- An earlier uplink in the order takes over again once it has been healthy for `wan.failback_s`
  seconds (0-3600, default 60; 0 = stay on the backup until it fails). In the first 90 s after a
  start it takes over without that wait.
- With nothing usable the unit keeps the current uplink.
- A DHCP uplink whose subnet overlaps a LAN is refused (`refused`); a Wi-Fi one is parked for 10 min.
- An uplink whose interface did not start (no Ethernet chip, say) is `absent`: it is passed over and
  the UI warns, but the saved config is not changed.
- A switch moves the default route and the DNS servers. Open connections through the old uplink break
  once.

**Wi-Fi standby** (`wan.wifi_standby`, shown when the Wi-Fi client is a backup): `hot` (default) keeps
the client connected. `cold` connects it only while it may be needed: when it is active or chosen with
**Use now**, or when no other uplink is healthy (not in the first 30 s after a start, while the others
still come up). It is parked again 10 s after it is no longer needed. Switching to a cold backup takes
a few seconds longer.

**Use now:** the overview's *Uplinks* card has a **Use now** button on a healthy (or checking) uplink
that is not active. The unit then uses that uplink until **Back to automatic**, a restart, or the
uplink stops being usable. `POST /api/uplink/use?iface=eth|halow|wifi|usb|auto` does the same: 400 for an
unknown name, 409 on a unit that is not switching between uplinks or for an uplink that is not usable
now.

**Routing:** esp_netif, lwIP's DHCP client and the HaLow libraries set the default route and the global
DNS servers whenever any interface gets a lease, so a standby uplink would take them. Linker wraps on
`netif_set_default` and `dns_setserver` (`HaLowRouter/uplink_wrap.*`, set by `build.ps1`; see
[W5100 modules](#w5100-modules) for the Arduino IDE) keep them on the active uplink and record each
uplink's DHCP DNS servers. Port forwards answer on every connected uplink (see
[Limitations](#limitations)). The client list is reported to the active uplink's gateway only.

**Status** (`/api/status`): `wan.multi` is true while several present uplinks are switched between;
`wan.iface` is the active uplink, `wan.primary` the first present one, and `wan.pinned`,
`wan.health`, `wan.switches` and `wan.last_switch` describe the selection. `uplinks[]` has one entry
per uplink in priority order: `state` (`off`, `absent`, `cold`, `down`, `checking`, `healthy`,
`failed`, `refused`), `active`, `link`, the gateway and internet results with their round-trip times,
`since_s`, `standby`, `fault`, `overlap` and `same_subnet`. `routing` shows the routing layer:
`present`, `wraps` (the wraps are linked and reached), `dns_global`, and counters of the default-route
and DNS changes it held back.

**Serial console** (test and diagnosis): `uplink` prints the uplink status; `uplink use
<eth|halow|wifi|usb|auto>` does what **Use now** does; `uplink fault <eth|halow|wifi|usb>
<none|link|gw|inet> [secs]` sets a test fault in RAM (default 300 s, at most 3600; `none` clears it).
`link` takes the uplink's link down (HaLow station disabled, Wi-Fi client parked, Ethernet link down,
USB link held down in lwIP while the host stays attached), `gw` drops every
reply on it (probes and data), `inet` only the replies from hosts outside its subnet. The data part of
`gw` and `inet` needs the `tcpip_input` wrap.

**Legacy `wan` keys:** the top-level `wan.dhcp`, `wan.ip`, `wan.mask`, `wan.gw`, `wan.dns1` and
`wan.dns2` are a copy of the primary uplink's block, for older tools. A config that sets only these
edits the primary uplink. A whole document (a backup, `GET /api/config`) carries both: a field changed
in one place is taken from there, and a field changed differently in both is refused. A single uplink
moved to another interface takes its block along. At boot `wan.ifs` wins.

The uplink watchdog (*Reboot if no uplink is up for*, `sys.wan_watchdog_min`) counts the time with no
uplink up. It pauses for a USB uplink that is the only way out (see
[USB uplink](#usb-uplink-phone-as-the-router)). For the HaLow link watchdog with several uplinks see
[Limitations](#limitations).

## Several BASEs

A remote (HaLow *Client / station*) can list up to 4 BASE stations of the same network and move
between them when its BASE fails, without a restart. This works on every build (Heltec and Morse
backends, RC32 and XIAO). Each BASE has its own uplink.

```
 Internet ──eth── [BASE 1  ch 28  pool .100-.149] )))
                                                       HaLow  ((( [remote] ──eth── LAN
 Internet ──eth── [BASE 2  ch 44  pool .150-.199] )))
```

**Setup**

1. Every BASE uses the same SSID, password and HaLow subnet (192.168.150.0/24 by default), each on its
   own channel (US 8 MHz: 12, 28, 44) and with its own DHCP pool (two BASEs: .100-.149 and
   .150-.199). **Quick Setup → Second BASE station** sets up a base station on channel 44 (US) with the
   pool .150-.199; set BASE 1's pool to .100-.149.
2. On the remote: **Wi-Fi HaLow → Several BASEs**, BASE 1-4 with a BSSID and an optional name of up to
   15 characters (`halow.bases`, `halow.base_names`). **Pick** fills one in from a scan. The order is
   the preference.
3. The remote needs the DNS proxy (the upstream DNS can change with the BASE), and the uplink watchdog
   must be off or at least `max(5, ceil((fail_s + 110) / 60))` minutes (`configBaseWdMinMinutes`: a
   move takes at most `fail_s`, the 50 s pin wait and 60 s of association slack), so 5 minutes with the
   default `fail_s`. Saving otherwise is refused; the boot repair turns the DNS proxy on and raises the
   watchdog.
4. A remote's HaLow address comes from the BASE it is on and changes with it. A remote that is a
   port-forward target needs a static address in .2-.99.

**Options**

- **Use listed BASEs only** (`halow.bases_only`, default off): never join another AP with the same
  SSID. With it off, up to 4 unlisted BSSIDs with the same SSID seen in scans are also candidates,
  after the listed ones.
- **Move back to an earlier BASE when it is healthy again** (`halow.failback`, default off): once the
  remote has been healthy on its BASE for 60 s, it scans for an earlier listed BASE (every 5 minutes
  while none is seen) and moves back to it.
- **Move after (s)** (`halow.fail_s`, 20-600, default 40): how long a BASE may stay bad.

**How the selector decides** (`HaLowRouter/basesel.*`)

- The remote is pinned by BSSID to one BASE. The driver's own roaming is off and its reconnect scan
  back-off is capped at 30 s (`HaLowRouter/halow_sta.*`). While the selector runs, the remote never
  goes back to an unpinned station.
- Health comes from the same probes as the uplinks (`HaLowRouter/ulprobe.*`): association, address,
  gateway and, with `wan.inet_probe` on, internet replies over HaLow. With one uplink the internet
  probe's *Automatic* setting is off, so set it to *On* to move away from a BASE that loses its
  internet. A BASE that stays bad for `halow.fail_s` is left.
- Losing the link or the address moves at once (the wait for the new pin is the search). A gateway or
  internet failure moves straight to a BASE seen in the last 120 s, otherwise after up to two directed
  scans, each followed by one probe round of the current BASE.
- Candidates, in this order: listed BASEs seen recently, listed BASEs not seen yet, listed BASEs one
  scan missed (each in list order), then unlisted ones by signal.
- With nothing to move to, the remote stays and re-associates every 10 minutes; while it is not
  associated it cycles the pin through the listed BASEs.
- At boot it pins the last good BASE (healthy for 60 s, kept in RTC memory) or the first listed one.
  After a watchdog restart it pins the first listed BASE other than the one it restarted on, so a dead
  first BASE cannot loop the unit.

**Blacklist and strikes:** a BASE left for its link, its address, a pin that did not associate, or by
hand is blacklisted for 120 s. A gateway or internet failure adds a strike: 300 s, doubled per strike,
at most 1800 s. A BASE's strikes clear after 600 s healthy on it, or 3600 s after the last one. A manual
move to a BASE deletes its blacklist entry.

**Flap limiter:** after 6 automatic moves within 600 s, moves pause for 300 s (moves after a lost link
excepted).

**Crash guard:** two crash resets in a row while a selector driver action was armed (a pin, a scan or a
re-association, at most 70 s each) pause the selector for the next boot. That boot starts unpinned: the
remote joins any AP with the SSID, and *Use listed BASEs only* is suspended
(`halow.base.bases_only_suspended`). 600 s of running clears the crash count.

**Manual control:** the overview lists the BASEs with **Use** buttons. A BASE chosen by hand is kept
until **Automatic**, a failure there, or a restart. `POST /api/halow/switch?to=1-4|<BSSID>|next|auto`
does the same: a listed BASE, a BSSID seen recently (only a listed one with *Use listed BASEs only*),
the next candidate (the BASE left is blacklisted), or back to automatic. 400 for a bad `to`; 409 while a
move or scan is in progress, while HaLow is not running, or while the selector is paused.

**Status:** `halow.base` in `/api/status`, only on a remote with BASEs listed: `state` (`off`,
`paused`, `held`, `pinned_wait`, `assoc_wait`, `on_base`, `probing_alt`, `no_candidate`), the current
BASE, `health`, `manual`, `default_creds`, the probe results, move counters, `last_scan`,
`last_fail` and `last_move`, the crash guard, and `cands` (each BASE with its channel, signal and
blacklist time).

**Serial console** (test and diagnosis): `halow base` prints `{"base":{...}}`; `halow base switch
<1-4|BSSID|next|auto>`; `halow base fault <current|1-4|BSSID|all> <none|link|gw|inet> [secs]` (test
faults in RAM per BSSID, default 300 s, at most 3600); `halow base clear [all]` (the blacklist and
strikes; `all` also the test faults and the flap limiter); `halow base scan` (an informational scan,
the state stays).

**Default credentials:** with the factory HaLow SSID `HaLowRouter` or password `halowrouter`, any AP
that uses them could capture a remote that does not keep to its listed BASEs. The HaLow page warns,
and `halow.base.default_creds` is true, until you change them on every BASE or turn on *Use listed
BASEs only*.

**Limits:** each BASE is a network of its own, so remotes on different BASEs do not reach each other
(see [HaLow AP: stations reaching each other](#halow-ap-stations-reaching-each-other)). A move breaks
open connections once. A remote without BASEs listed runs none of this and joins any AP with the SSID,
as before.

## Downgrade to 1.5.x

1.5.x knows no USB uplink. A unit that never used it loads its config on 1.5.x as it is. A unit that
did (also one SegAP set to *Phone is the router*) needs its USB uplink reset first: see the
*Downgrade* item under [USB uplink](#usb-uplink-phone-as-the-router). The `gps`, `battery` and
`usb.wan_admin` settings are ignored by 1.5.x.

## Downgrade to 1.2.x

1.2 knows neither several uplinks nor BASE lists nor mesh gateway numbers. Before installing 1.2.x:

- Reduce the unit to one uplink (set the other interfaces back to LAN, AP or off). 1.2 cannot read
  several uplinks: it turns Ethernet off and may give the remaining uplink the primary uplink's static
  address.
- Set every mesh gateway number to 0 (see [Mesh with several gateways](#mesh-with-several-gateways)).
- BASE lists are ignored: a remote with a BASE list joins any AP with the same SSID again.

## Default configuration (first boot / after factory reset)

| | |
|---|---|
| Admin login | `admin` / `admin` (change it under **System**) |
| Wi-Fi 2.4 GHz AP | SSID `HaLowRouter-XXXX`, password `halowsetup`, 192.168.4.1/24, DHCP |
| Ethernet | WAN, DHCP client |
| HaLow | AP, region **US**, SSID `HaLowRouter`, password `halowrouter`, ch 28 / 8 MHz, 192.168.150.1/24, DHCP |
| USB network | RC32: off; when turned on, a LAN on this unit's own subnet 192.168.N.0/24 (see [USB network adapter](#usb-network-adapter)). XIAO: LAN. As an uplink: `wan.ifs.usb` DHCP client, last in `wan.order`, admin from the USB host allowed |
| GPS | RC32: on, NMEA on GPIO 44, power switch GPIO 45 (high = on), bit rate measured, sets the clock. XIAO: off |
| Battery monitor | RC32: GPIO 7, divider 4.9, switch GPIO 15. XIAO: none |
| Web UI | http://192.168.4.1 from the Wi-Fi AP, http://rc32-xxxx.local (xiao-xxxx / xiao-elecrow-xxxx on a XIAO), or the Ethernet WAN IP if remote admin is on |

**Set the HaLow region for your country before you use it.** The sub-GHz bands differ by country
(US 902-928 MHz, EU 863-868 MHz, and so on).

**Factory reset**, any of these:
- In the web UI: **Backup & Firmware → Factory reset**.
- While the unit is running: hold **BOOT** for 6 seconds.
- During startup, before any radio starts, so it works even if a saved config makes the unit crash:
  press and release **RST**, then press **BOOT** within about 1.5 s and hold it for 3 s. Don't hold BOOT
  *while* pressing RST, because that enters the ROM bootloader instead.
- Over USB serial: send `factory`.

**Serial console** (USB, 115200 baud; with the USB network or USB uplink on, it is on the new serial
port, see [USB network adapter](#usb-network-adapter)). It's useful when the web UI can't be reached:
`help`, `status`, `clients`, `config`, `config set {json}`, `config check {json}`, `log`, `uplink`,
`ping <host> [n]`, `update`, `lora`, `gps`, `battery`, `display`, `reboot`, `dfu`, `factory` (`help` lists the
arguments). Run `python tools/console.py COM5 status` to send one command and print the reply.
`config set` takes the same partial JSON as the web API (for example
`config set {"halow":{"mode":"sta"}}`) and reboots to apply it; `config check` only validates it. The
console has no login.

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
[web flasher](https://oshri-almog.github.io/HaLowRouter/) installs the RC32 and XIAO images from the
browser, optionally with settings filled in beforehand (written as the NVS partition at `0x9000`;
`docs/flasher/flasher.js`, tested by `node tools/flasher_test.js`). The flasher never erases the chip,
and before writing an RC32 image it reads the Heltec HaLow license area (`0x7D0000`); when that is
blank it fetches the license from Heltec by chip ID and writes it too. For a release, copy the builds into
it with `python tools/stage_flasher.py` (after the `-Clean` builds of each variant).

Other builds (each in its own folder under `firmware\build`, the default build is unchanged):
`.\build.ps1 -Board xiao` for the Seeed XIAO ESP32S3 + Wi-Fi HaLow Module (see
[below](#seeed-xiao-esp32s3--wi-fi-halow-module)), `.\build.ps1 -Board xiao -XiaoModule elecrow` for the
XIAO with Elecrow's HaLow module, and `.\build.ps1 -HalowBackend morse` for an RC32
with the Morse backend (HaLow off / client only).

Use `.\build.ps1 -Clean` for release builds. It skips arduino-cli's shared core cache, so the
`-fmacro-prefix-map` flags that keep local folder names out of the binary apply to the core too.

Using the Arduino IDE instead: install the Heltec core as described in its
[install guide](https://github.com/HelTecAutomation/ESP_HaLow/blob/main/InstallGuide/windows.md),
copy `libraries/TinyUSB_HaLow` into your sketchbook's `libraries` folder (for example
`Documents\Arduino\libraries\TinyUSB_HaLow`; do not install Adafruit TinyUSB next to it), open
`HaLowRouter/HaLowRouter.ino`, select board **HT-RC3268** with partition scheme **8MB default
(with OTA)**, keep USB Mode *Hardware CDC and JTAG*, and upload.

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
| `HaLowRouter/clients.*` | client registry (leases, DHCP hostnames, Wi-Fi/HaLow associations, ARP), the client-list sharing protocol (UDP 5356), `/api/clients` and the `<name>.lan` table |
| `HaLowRouter/dhcpkeep.*` | keeps each device's DHCP address across restarts (NVS table, edits the ESP-IDF DHCP server's lease list) |
| `HaLowRouter/webui.*` | WebServer routes, auth, OTA (also signed uploads), ping |
| `HaLowRouter/mgmt.*`, `mgmtstore.*`, `cfgsafe.*` | signed management: key, nonces, signatures, pairing, secret fields; the key's flash records; rev and commit-confirm |
| `HaLowRouter/tunnel.*` | management tunnels (1.10): leases, the `HLRT1` handshake, allowed destinations, counters |
| `HaLowRouter/loopwd.*` | loop watchdog (1.10): restarts a unit whose loop task is stuck, cause `loop_stuck` with the module |
| `HaLowRouter/tcprelay.*` | the raw-lwIP TCP splice with `tcp_recved` backpressure shared by the port forwards and the tunnels |
| `HaLowRouter/logbuf.*` | 8 KB ring-buffer log shown in the UI |
| `HaLowRouter/halow_if.h`, `board.h` | selects the HaLow backend (Heltec `HaLow` or Morse `HalowM`) and the board (RC32 / XIAO); first include of every file that touches lwIP |
| `HaLowRouter/halow_morse.*` | Morse backend: HaLow station on the Morse Micro driver libraries (`mmwlan`/`mmipal`), its own task, crash-loop guard, scan |
| `HaLowRouter/halow_sta.*` | HaLow station control for both backends: the station's arguments, the BSSID pin, the reconnect scan back-off capped at 30 s, driver roaming off |
| `HaLowRouter/uplinks.*` | several uplinks (Heltec backend): uplink states, failover and failback, the cold Wi-Fi standby, test faults, the `uplink` console command, `/api/uplink/use` |
| `HaLowRouter/ulprobe.*` | uplink health probes (every build): ICMP echoes to each uplink's gateway and the internet probe hosts, from the tcpip thread; used by the uplink engine and the BASE selector |
| `HaLowRouter/linkprobe.*` | link status for the client list (every build): while someone watches it, ICMP echoes to the live local devices and the uplink's gateway, from the tcpip thread, and the unit's own RSSI of its parent |
| `HaLowRouter/uplink_wrap.*` | linker wraps on `netif_set_default` and `dns_setserver`: only the active uplink owns the default route and the DNS servers |
| `HaLowRouter/basesel.*` | BASE selector (several BASEs, every build): pinning, health, blacklist, failback, flap limiter, crash guard, the `halow base` console commands, `/api/halow/switch` |
| `HaLowRouter/meshgw.*` | several gateways on one HaLow mesh (Heltec backend): announcements, gateway table and conflicts, the gateways' DHCP filter, a point's gateway choice, `mesh` console commands, `/api/mesh/use` |
| `HaLowRouter/halow_relay.*` | HaLow AP (Heltec backend): relays frames between its stations, unless `halow.ap_isolate` |
| `HaLowRouter/fwupdate.*` | online firmware update: latest stable release from GitHub, download over HTTPS into PSRAM, the nightly automatic update, `/api/fwup*`, serial `update` |
| `HaLowRouter/imgtag.*` | OTA board tag (`HLRBOARD=...;HLRHALOW=...;`) and the upload check |
| `HaLowRouter/usbnet.*` | USB network adapter: PHY switch, TinyUSB task, descriptors, NCM ↔ esp_netif glue, the USB uplink's address and DHCP client, USB console, maintenance boot and safe mode |
| `HaLowRouter/lora.*`, `lora_mesh.*` | optional LoRa radio: ping, backup link, MeshCore repeater (see [docs/LORA.md](../docs/LORA.md)) |
| `HaLowRouter/gps.*` | optional GPS receiver: pin and bit-rate search, NMEA parser, clock from GPS time, `/api/gps*`, serial `gps` |
| `HaLowRouter/battery.*` | optional battery monitor: VBAT through a divider, charge estimate, serial `battery` |
| `HaLowRouter/display.*`, `display_font.h` | optional RS-T108 TFT: NV3001B driver on SPI3, page layout from the item catalog, BOOT button, low-RAM pause, `/api/display*`, serial `display` |
| `HaLowRouter/ipfrag.*` | IPv4 fragment reassembly in front of lwIP (`ip4_input` wrap), before NAT; status `ipfrag` |
| `HaLowRouter/netstats.*` | traffic counters per interface (`ethernet_input` / `ethernet_output` wraps) and CPU load (a 1 kHz timer sampling each core); status `traffic` and `cpu` |
| `boards/xiao/` | XIAO variant header, partition table and BCF (`build.ps1 -Board xiao`) |
| `boards/xiao-elecrow/` | variant header (pin map) for the Elecrow HaLow module; partition table and BCF come from `boards/xiao/` (`build.ps1 -Board xiao -XiaoModule elecrow`) |
| `libraries/HLR_WebServer/` | the core's WebServer (Arduino-ESP32 3.0.7) with a form parser that gives up on a client that leaves or stalls, and no stale form fields (see its README) |
| `libraries/TinyUSB_HaLow/` | vendored, pruned TinyUSB (pinned commit, see its README) |
| `web/index.html` | the web UI |
| `tools/embed_web.py` | gzips the UI into a C header |
| `tools/mock_server.py` | fake API for UI development |
| `tools/build_demo.py` | builds the GitHub Pages UI demo (`docs/demo/index.html`) from `web/index.html`; the simulated router is in `docs/demo/*.js`. Run it after every UI change |
| `tools/screenshots.py` | regenerates `docs/screenshots/` from the mock server (needs `pip install playwright` and Edge or Chrome) |
| `tools/ui_smoke.py` | Playwright smoke test of the mesh gateway UI against the mock server's `--mesh` worlds (same requirements as screenshots.py) |
| `tests/host/` | host tests (no board): the TCP relay on a fake lwIP, the web server's request parser with a scripted client (`python tests/host/run_host_tests.py`) |
| `tools/console.py` | sends one serial-console command and prints the reply |

## Online firmware update

**Backup & Firmware → Firmware upgrade** looks up the newest stable release of
[oshri-almog/HaLowRouter](https://github.com/oshri-almog/HaLowRouter/releases) and installs the image
for this board, keeping the settings like an upload does.

- **Check:** `GET https://github.com/oshri-almog/HaLowRouter/releases/latest` without following the
  redirect; its `Location` (`/releases/tag/vX.Y.Z`) names the newest stable release. GitHub leaves drafts
  and pre-releases out of "latest", so they are never offered. No GitHub API call, so no API rate limit.
- **Asset per board** (the image tag's `HLRBOARD`, `board.h` `HLR_BOARD_NAME`): `rc32` →
  `HaLowRouter-vX.Y.Z.bin`, `xiao` → `HaLowRouter-xiao-vX.Y.Z.bin`, `xiaoe` →
  `HaLowRouter-xiao-elecrow-vX.Y.Z.bin`. A release without the asset answers 404 and nothing is written.
- **Download:** `esp_http_client` with the ESP-IDF certificate bundle (`esp_crt_bundle_attach`, already
  in the core's prebuilt mbedTLS), following the redirect to GitHub's asset host. The whole image goes
  into a PSRAM buffer (no flash access while it arrives), then the web OTA's writer
  (`webui.cpp otaFlashImage`) checks it like an upload, board tag, flash header and the ESP-IDF image
  validation, writes the other OTA slot and switches the boot partition; the unit restarts 3 s later.
  An image for another board is refused there as well.
- **Memory:** this SDK builds mbedTLS with `CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC`, so a TLS session would
  take ~40 KB of internal RAM. While the update task talks to GitHub, `mbedtls_platform_set_calloc_free`
  points mbedTLS at PSRAM (internal RAM only as a fallback); the HTTP buffers (8 KB / 6 KB) are PSRAM
  too. The task (8 KB internal stack) exists only during a check or download. Needs PSRAM.
- **No internet:** the check fails with a message (*cannot connect to GitHub ...*), nothing else
  changes. Socket timeout 30 s per read, enough for a slow HaLow hop (a 2.2 MB image takes about 20-40 s
  at 1 Mbit/s).
- **Automatic updates** (`sys.auto_update`, off by default; `sys.update_hour` 0-23, default 4): with the
  clock set (NTP), once a day at a random minute between `:00` and `:44` of that local hour (`sys.tz`), the
  unit checks, and installs and restarts when a newer stable release is out. The random minute spreads
  the units of one network, the hour keeps the restart away from the hours the link is used. A failed
  check (no internet yet, the BASE restarting for its own update) is retried twice, 15 min apart. Before
  restarting into an automatic update the version is noted in NVS (namespace `fwup`); if the unit then
  comes up on another version (the new one did not start), that version is skipped by the automatic
  update from then on (`auto.skip`); installing it by hand still works. Both settings apply without a
  restart.
- **API:** `GET /api/fwup` → `{installed, board, state (idle|checking|downloading|flashing|rebooting|error),
  latest, newer, asset, checked_s, error, installing, done, total, auto: {on, hour, clock, last, skip}}`;
  `POST /api/fwup/check`; `POST /api/fwup/install?version=X.Y.Z` (only the newest stable release found
  by the last check, and only when newer). Both answer the status, or 409 while a job runs. The upload
  (`/api/ota`) is refused while an online update is being installed.
- **Serial console:** `update` (status), `update check`, `update install X.Y.Z [force]`. `force`
  installs any published release, the same version or an older one too (for tests and downgrades).

## Signed management

From 1.9 a unit can be paired with the SegAP management server, which then configures it with
requests signed with that unit's own key, from any address it reaches the unit at: through the HaLow AP
above it, through a phone, over USB. `sys.remote_admin` stays off and secrets never cross the network in
clear. The contract (wire format, check order, error codes) is [docs/MGMT.md](../docs/MGMT.md);
`tools/mgmt_ref.py` is the reference implementation and `tests/mgmt_vectors.json` holds the vectors every
implementation reproduces. `mgmt selftest` on the console checks the firmware against them. Code:
`mgmt.cpp` (key, nonces, signatures, pairing, secret fields), `mgmtstore.cpp` (the key and the other
records in flash), `cfgsafe.cpp` (rev, commit-confirm), `fwupdate.cpp` (firmware verify), `webui.cpp`
(admission and the endpoints).

- **Key storage:** 32 bytes per unit, in A/B records with a CRC in the `spiffs` partition (only its first
  128 KB; the RC32's HaLow license at 0x7D0000 is never touched), never in NVS, the config, an export or a
  revert. A factory reset (web, console, BOOT button) erases it, with the rev salt and any pending change.
  The random numbers (keys, nonces, IVs) come from a pool seeded at boot from the hardware RNG with its
  ADC entropy source on (the XIAO keeps the 2.4 GHz radio off).
- **Admission:** a request with `X-HLR-Auth: v1 kid= nonce= sig=` is checked before anything else:
  header syntax and the canonicalisation rules (400 `canonical`: a body only as `application/json`,
  received whole; no form or multipart; no duplicate, empty or `plain` argument; no NUL byte in an
  argument; a signable path), then paired (401 `unpaired`), key id (401 `kid`), nonce (401 `nonce`,
  consumed whatever happens next) and the HMAC in constant time (401 `signature`, counted in
  `sys.mgmt.auth_fail`). A valid signature admits the request from any source, skips Basic auth and is
  never rate-limited; the Host check and `X-Requested-With` stay. Every reply to it, errors included,
  carries `X-HLR-Next` (the next nonce) and `X-HLR-RSig` under the key that admitted it (also for an
  unpair, a factory reset or a re-key) and is never compressed (`GET /` answers a signed request with
  406); every refusal of a signed request (400 `canonical`, 401) carries a fresh, unsigned `X-HLR-Next`. Requests without the header work as
  before (LAN or USB host with Basic, or remote admin). Five failed Basic logins block that address for
  30 s, doubling up to 15 min (429 with `Retry-After`); a good login clears it.
- **Nonces:** `GET /api/mgmt` (open, no login) answers the unit's identity, whether it is paired, its key
  id, a random boot id, a nonce and the parent-pairing state; with `?c=<16-64 hex>` a paired unit signs
  the answer. Nonces are single use, valid 120 s, at most 4 outstanding (a fifth evicts the oldest, the
  same client's first), in RAM only.
- **Pairing** (`POST /api/mgmt/pair {"pub":"<server X25519 key>"}`, answer `{"ok","pub","kid","fm","proof"}`):
  from a LAN or USB-host client with Basic auth (also to re-pair), on the console (`mgmt pair <hex>`, one
  line of JSON), signed with the current key (a re-key: the reply is signed with the old key, `proof`
  with the new one), or from the HaLow uplink side (the unit reached at its HaLow station address) with
  Basic auth only in the parent-pairing window: unpaired,
  within 30 minutes of the boot (or of **Open pairing window** / `POST /api/mgmt/arm` from the LAN),
  `sys.mgmt_parent_pair` on (the default), and neither the admin password nor the HaLow SSID / password
  the factory ones. `POST /api/mgmt/unpair` (signed, or LAN with Basic, or `mgmt unpair`) erases the key.
- **Secrets:** `GET /api/config` returns `""` for `sys.admin_pass`, `halow.pass`, `wifi.ap_pass`,
  `wifi.sta_pass` and `lora.link.key`, with `halow.pass_set`, `wifi.ap_pass_set`, `wifi.sta_pass_set`
  and `lora.link.key_set` in their sections; `halow.open`, `wifi.ap_open` and `wifi.sta_open` say whether
  those networks are open. In a POST `""` keeps a secret, an open network is `halow.open` / `wifi.ap_open` /
  `wifi.sta_open` true (a password beside it is refused), and `lora.link.key_clear` true puts the LoRa link
  key back to "derived from the HaLow network". A
  signed POST may send any secret as `{"enc":"<base64(iv || ciphertext || tag)>"}` (AES-256-GCM under
  `HMAC(key, "HLR1 enc")`, the field's path as AAD); a value that is not a string in an unsigned request
  is refused. `?export=1` gives the secrets in clear to a LAN or USB-host caller with Basic auth,
  encrypted to a signed caller, and refuses others (403). The console's `config` is masked too;
  `config export` prints everything. The saved config (NVS) keeps the old form, so a downgrade still
  reads it.
- **Config changes:** `GET /api/config` and `/api/status` (`sys.rev`) carry `rev`, an HMAC of the saved
  config under a per-unit salt (it changes with every change, secrets included, and reveals nothing
  about them). `POST /api/config?if_rev=<rev>` answers 409 `{"error":"conflict","rev"}` when the saved
  config moved; while a restart is pending (`sys.restart_pending`: an `apply=0` save, or a save whose
  reboot is due) a POST merges onto the saved config, and `?saved=1` returns that one. Every POST answer
  carries the new `rev` and `live` (applied without a restart). `POST /api/config/check` validates without
  saving: `{"ok","errors","warnings","rev"}`. A save that would not fit in NVS (`nvs_get_stats`, one page
  kept for its garbage collection) is refused before anything is written.
- **Commit-confirm:** `POST /api/config?confirm_s=<60-900>` keeps the config it replaces in the spiffs
  store. After the apply (and its reboot, if any) the unit waits `confirm_s` seconds for
  `POST /api/config/confirm?rev=<new rev>`; without it the old config goes back into NVS and the unit
  restarts (`sys.last_restart.cause` `config_revert`). A live change (only `halow.ap_isolate`,
  `sys.auto_update`, `sys.update_hour`) reverts live. A pending change counts its boots and is reverted
  on the fourth boot without a confirm, before the config is loaded. `POST /api/config/revert` reverts
  now. `sys.config_pending` (`rev`, `prev_rev`, `remaining_s`, `boots`, `confirm_s`, `live`, `started`)
  shows it; while it waits, config changes (web, console) and firmware installs are refused (409
  `pending_confirm`). The web UI shows **Keep these settings?** with a countdown.
- **Firmware verify:** a new image boots on trial (the core's bootloader is built with
  `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`; with a bootloader without it the image points the boot
  partition back at the previous one itself until verified). It is kept once it has been healthy for
  60 s (its uplink up, its HaLow or Wi-Fi AP serving if it is an AP, the loop and web server running)
  and, when the install asked for one, after `POST /api/fwup/confirm`; otherwise it rolls back to the
  previous image `max(confirm_s, 600)` seconds after its boot (`sys.last_restart.cause` `fw_rollback`).
  Any restart before it is kept rolls back too, and config changes wait meanwhile (409
  `fw_pending_verify`). `GET /api/fwup` adds `pending_verify`, `remaining_s`, `verify` and `verify_note`.
  `POST /api/fwup/install?version=&force=1&confirm_s=` (force and confirm_s for signed or LAN callers)
  reinstalls or downgrades from the release channel; a web upload takes `?confirm_s=` too.
- **Status:** `sys.caps.mgmt` (`api`, `sign`, `enc`, `confirm`, `check`, `rev`, `mask`, `fw_verify`; from 1.10
  `tunnel` and `ota` true), `sys.mgmt` (`paired`, `kid`, `auth_fail`, `last_ok_s`, `fm`, `parent_pair`; from
  1.10 `tunnel`), `sys.config_pending`, `sys.restart_pending`, `sys.rev`, `sys.halow_default_creds`, from 1.10
  `sys.boot`. The
  client-sharing record gains `fm` (factory MAC), `mg` (1 capable, 2 paired) and, with a GPS position,
  `lat` / `lon` / `fix_s`; `/api/clients` units show them (`"v"` stays 1).
- **Web UI:** System → **Management server** (paired, key id, last signed request, the parent-pairing
  window and its setting, **Open pairing window**, **Unpair**); passwords show *unchanged (set)* and have
  *Open network* boxes (the LoRa link key a *from HaLow* button); the **Keep these settings?** and *new firmware on trial*
  banners.
- **Console:** `mgmt` (state), `mgmt pair <server pub hex>`, `mgmt unpair`, `mgmt arm`, `mgmt selftest`,
  `mgmt tunnel` (1.10: the tunnel counters), `mgmt tunnel close` (every lease), `config export`, `update confirm`.

**Phase 2 (1.10, [docs/MGMT.md §12](../docs/MGMT.md)): tunnels and signed uploads.**

- **Tunnels** (`tunnel.cpp`, `caps.mgmt.tunnel`): some units cannot be reached by address from the agent (the phone
  or router running SegAP) that a unit is plugged into: a NAT'd HaLow LAN ("RC32 is the router"), a USB RC32 with
  other uplinks or that is a mesh gateway, a USB RC32 that is itself a station managing the unit above it. The unit
  on the agent's USB (the via unit) then opens the TCP connection itself and splices the bytes. A signed
  `POST /api/mgmt/tunnel {"ttl_s":60..600}` (default 300) gives the caller's address a lease:
  `{"ok":true,"port":8080,"token":"<32 hex>","ttl_s":300,"max_conns":4,"expires_s":300}`. The listener is up while
  the unit is paired, on the first free port of 8080-8089 (a TCP port forward may hold 8080), so a stale lease (also
  after a restart) is answered `ERR token` rather than refused.
  The opener connects to that port from the lease's address and sends `HLRT1 <token> <dest-ip> <dest-port>\r\n`
  (at most 128 bytes, within 5 s); the unit answers `HLRT1 OK\r\n` and splices, or
  `HLRT1 ERR <code> <text>\r\n` and closes: `token` (no lease for this address, expired, wrong token, malformed
  line), `dest` (not port 80 of a unit in this unit's clients tree or of its HaLow uplink's gateway; never one of
  its own addresses), `busy` (4 on this lease, 8 in all), `memory` (below the HaLow RAM guard's bulk floor of free
  internal RAM, or under 1 MB of PSRAM free), `connect` (the destination did not accept within 4.5 s, refused, no
  route). One lease per address (a new one replaces it and closes its connections), at most 2; a lease that runs
  out ends no connection already open; `POST /api/mgmt/tunnel/close` (signed) ends the caller's lease and its
  connections, and from a LAN admin (Basic) every lease, as does unpairing or a re-key. A spliced connection is
  the port forwards' relay (`tcprelay.cpp`: `tcp_recved` backpressure; from 1.10.1 what waits is kept in PSRAM and
  at most 8 segments are queued toward the destination, so a fast opener cannot starve the HaLow link of internal
  RAM) with a 30 s idle timeout; its pcbs have the
  lowest lwIP priority, so the web server's connections come first when lwIP runs short. The token is compared in
  constant time and never logged. Refusals of a lease: 403 (unsigned), 400 (bad `ttl_s`), 503 with `code`
  `memory`, `busy` (2 other openers hold a lease) or `listen` (no port free). `sys.mgmt.tunnel`: `leases`,
  `conns` (open now), `refused` and, from 1.10.1, `refused_by` (per `ERR` code), `bytes_in` (opener to destination), `bytes_out`, `opened`, `port` (0: no
  listener: unpaired) and `list` (`from`, `expires_s`, `conns` per lease); the Management card shows them, with **Close
  tunnels**.
- **Signed uploads** (`caps.mgmt.ota`): `POST /api/ota?size=<bytes>&sha256=<64 hex>[&confirm_s=60..900]` with
  `X-HLR-Auth`, the image as the file part of `multipart/form-data`. The signature covers the method, the path and
  the query as usual, with fields 5-7 fixed: `multipart/form-data` (the boundary is not signed), `0` and the
  `sha256` argument. It is checked when the file part starts (the query only; 400 `canonical` without a valid
  `size` and lower-case `sha256`); the image is received into PSRAM and hashed as it arrives, and written to flash
  only when its length is `size` and its SHA-256 `sha256`, else 400 `{"ok":false,"error":"image hash mismatch"}`
  and nothing is erased or switched. Every answer after the signature is signed: 200 `firmware updated` (restart
  1.5 s later, the image then on trial as above), 400 (`confirm_s`, larger than the OTA partition, missing
  `X-Requested-With`), 403 (Host), 409 (`fw_pending_verify`, `pending_confirm`, an online update running), 503 (no
  PSRAM buffer for the image: a signed image is never streamed to flash before its hash is known), 500
  `update failed: ...` (not an ESP32 image, wrong board, the image check). The unsigned LAN upload is unchanged.
- **`sys.boot`** in `/api/status`: the boot id of `GET /api/mgmt`, so a signed status read (all a tunnel carries)
  notices a restart.
- **`sys.remote_admin_from`**: up to 8 CIDRs (`"a.b.c.d/n"`, or `"a.b.c.d"` for one host; the host bits are
  dropped) that remote admin is limited to; `[]` (the default) = from everywhere, as before. LAN hosts, the USB
  host and signed requests are never limited by it. System → Remote administration → *Only from*.

## Stable DHCP addresses

ESP-IDF's DHCP server, used by every LAN here, keeps its leases in RAM and hands out addresses in
order, so after a restart devices used to come back on other addresses, which broke port forwards to
them. `dhcpkeep.cpp` works from the same DHCP receive hook as the client list:

- After every REQUEST the server answered with an ACK, it records (LAN, MAC, address). Up to 64
  devices are kept in NVS (namespace `router`, key `leases`, so a factory reset clears them). The
  table is written only when an address changes, 5 s after the first change and at most 10 times an
  hour.
- When a server starts, the addresses of the devices of its LAN seen most recently are put into the
  server's lease list for one lease time, so new devices are not given them: at most 8, and at most
  half the pool.
- When a device the server does not know asks, its remembered address is put into the lease list if it
  is in the pool and free. A device without one gets the address it asks for (option 50 or `ciaddr`,
  as a device does after the server restarted), if that is in the pool, free and not remembered for
  another device. The server then offers or ACKs it as usual.
- A DHCPDECLINE (the device found the address in use, e.g. by a host with a static address) drops that
  address from the table, and it is not handed out again for 10 minutes.

The server's lease list is reached through the PCB's callback argument, using a copy of ESP-IDF 5.1's
`struct dhcps_t` layout. Each server is checked at runtime (its `dhcps_pcb` must be the hooked PCB,
it must be running, and its address must be its netif's); one that does not match is left alone and
logged, and the build fails on another ESP-IDF minor version.

## Client list and sharing protocol

`clients.cpp` keeps up to 48 devices per unit, keyed by (interface, MAC), from four sources: DHCP
leases; hostnames read from DHCP requests (every DHCP server here, including the HaLow library's, is an
lwIP UDP PCB on port 67, and its receive callback is wrapped in the tcpip thread right after each
server starts and every 5 s, so the request is read before the server gets the untouched packet); the Wi-Fi AP / HaLow AP station lists and
HaLow mesh peers; and the ARP table of the LAN interfaces (static-IP devices). Devices are dropped 2 h
after they were last seen.

Sharing (`sys.share_clients`, on by default) runs over UDP port 5356 along the uplink tree:

- **REPORT** (unit → its WAN gateway, every 10 s and at most every 2 s on a change): the unit, its
  devices and the subtrees its own downstream units reported. With several uplinks it goes to the
  active uplink's gateway only, sent out of that uplink, and again at once after a switch.
- **NETWORK** (gateway → the reporting unit, at most once a second per unit): the gateway's merged view
  of the whole network, minus what the receiver reported.
- REPORTs are accepted only on LAN interfaces from LAN hosts; NETWORK only from the WAN gateway on the
  WAN interface. Both expire after 35 s.
- Every datagram is a self-contained JSON object of at most 1400 bytes (lwIP has no IP reassembly here):
  `{"v":1,"t":"rep"|"net","s":<sender>,"id":n,"part":i,"parts":n,"u":[units],"d":[devices]}`, with
  units as `{"n","ip","mac","p","gw","fw","a"}` and devices as
  `[mac,ip,iface,host,rssi,unit,flags,age_s]`. A message has at most 16 parts; parts are collected by
  (sender, id) and dropped if incomplete after 3 s.
- Limits: 8 downstream units with 96 devices each, 16 units per view, 256 devices in the upstream view,
  320 devices in the merged list. All received strings are reduced to `[A-Za-z0-9-]` like DHCP
  hostnames.
- A unit's WAN MAC listed as a station or client of its parent is shown as that router.

**Link status.** While someone watches the client list, the unit sends one 16-byte ICMP echo every 5 s
to each live local device with an address (child routers and the USB host included) and to its
active uplink's gateway (where `ulprobe.cpp` already
probes that uplink, its gateway results are used instead; nothing goes out while a HaLow scan has the
station off channel). Each echo has a random id; at most 10 go out per second. A result is the RTT of
the latest reply among the last 8 echoes and the loss over them; it expires 30 s after the last probe,
and an RTT whose reply is older than that is never shown, even next to a fresh loss. The age is that of
the newest measurement (a reply or a closed echo), so a link that stops answering shows its loss rising
to 100 % rather than going unknown. Each `GET /api/clients?watch=1` watches for 60 s; the web UI's
Clients page and SegAP's network map ask with it. A plain `GET /api/clients` returns whatever results
are still fresh and starts nothing. Older firmware ignores the parameter.
The unit also reads its own RSSI of its parent: the HaLow station's of its AP, a mesh point's of the
gateway when that is a direct peer, the Wi-Fi client's; Ethernet and USB have none. `/api/clients`
shows them as `up_rssi`, `up_rtt_ms`, `up_loss` and `up_age_s` on each unit (its link to its parent)
and `rtt_ms` and `loss` on each device (the owning unit's probe of it); `null` is unknown.

The protocol carries this in optional additions only, which older units ignore, so `"v"` stays 1:

- `"w"` in the header: whole seconds the sender's watch has left, sent only while it is above 0. The
  receiver watches for that long too (at most 60 s; it never shortens a watch), so a REPORT watches
  the parent and a NETWORK the child. Rounded down, a watch that comes back from a neighbour never
  outlasts its origin. With the REPORT fan-out it comes after `{"nr":0,`, which must stay first.
- Unit keys, each only when known: `"lr"` the unit's RSSI of its parent (-127..-1 dBm), `"lt"` its
  gateway RTT (0..60000 ms), `"ll"` its loss (0..100 %), `"lg"` the age of those values (0..255 s).
  A relaying unit adds the age of its view, as it does for `"a"`.
- Device arrays may have two trailing elements, `[...,age_s,rtt_ms,loss]`, where -1 is unknown. They
  are appended only when one of them is known; older parsers need at least 8 elements and read the
  first 8 only.
- None of the link values is in the change signature, so they never make a REPORT go out early.

Link data is lost behind a unit with older firmware (it re-sends only what it knows), and devices that
drop ICMP (some phones, firewalled hosts) show "no reply" although the link works.

The protocol carries display data only and is not authenticated; remote names never override the
router's own names in DNS.

## Hardware-in-the-loop tests

`tests/hil.py` drives two units and an Android phone (over adb) and checks every feature end to end:
API/auth/CSRF/DNS-rebinding, 50 config-validation cases, DHCP and leases, NAT across HaLow, the DNS
proxy and mDNS, the shared client list (units, hostnames, `<name>.lan`, sharing off/on), TCP/UDP port forwarding, HaLow channels/bandwidths (with ping and throughput), open and
wrong-password networks, 802.11s mesh with peer whitelist, Wi-Fi AP options, Wi-Fi client uplink
(DHCP/static), the WAN watchdog, OTA over HaLow and over Wi-Fi, backup/restore, factory reset, the
serial console and stress, plus the USB network adapter (group `usb`, run on the USB host with
`HIL_USB=1`; `HIL_USB_IP` and `HIL_USB_COM` are optional). The test topology and the phone relays are
described at the top of the file.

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
above it (events, DHCP, NAT) stays shared. The Arduino IDE doesn't add these flags (or the HaLow RAM
guard's wraps below); to build there, put this line in a `platform.local.txt` next to the core's
`platform.txt`:

```
build.extra_libs=-Wl,--wrap=esp_eth_mac_new_w5500 -Wl,--wrap=esp_eth_phy_new_w5500 -Wl,--wrap=mmwlan_alloc_mmpkt_for_tx -Wl,--wrap=mmwlan_tx_wait_until_ready -Wl,--wrap=mmhal_wlan_alloc_mmpkt_for_rx -Wl,--wrap=netif_set_default -Wl,--wrap=dns_setserver -Wl,--wrap=ip4_input -Wl,--wrap=ethernet_input -Wl,--wrap=ethernet_output -Wl,--wrap=tcpip_input
```

Without the W5500 wraps the log says the W5100 driver is missing; without the `mm...` wraps, or the
`netif_set_default` / `dns_setserver` wraps (uplink arbitration, `HaLowRouter/uplink_wrap.h`), or the
`ip4_input` wrap (IPv4 fragment reassembly, `HaLowRouter/ipfrag.h`), or the `ethernet_input` /
`ethernet_output` wraps (traffic counters, `HaLowRouter/netstats.h`), the link fails with undefined
`__real_...` references. These are needed on every build, the Morse ones included. Without `tcpip_input` (the uplink engine's test-fault
filter, `HaLowRouter/uplinks.cpp`) the link still succeeds, but a `uplink fault <if> gw|inet` then
only fails the health checks and lets the data through, and the HaLow AP no longer relays between its
stations (`HaLowRouter/halow_relay.h`). That line is for the default build (RC32,
Heltec HaLow library); a Morse-backend build (`-DHLR_HALOW_MORSE=1`, which `build.ps1 -HalowBackend morse`
and `-Board xiao` set) has no uplink engine and must leave `-Wl,--wrap=tcpip_input` out.

### HaLow RAM guard

Every HaLow packet the Morse Micro driver sends or receives is held in internal RAM, and its packet
pools are limited only by count (64 each way, about 1.7 KB per packet: more than the free internal
RAM). A LAN client that sends faster than the HaLow link drains, such as a phone syncing over the
Wi-Fi AP, could use up internal RAM (measured on the bench: 100 KB free down to under 1 KB), and then
anything else that needs it fails. `HaLowRouter/memguard.cpp` adds admission control through three
linker wraps (set by `build.ps1`):

- bulk HaLow transmit packets are dropped while less than 48 KB of internal RAM is free; frames up to
  600 bytes (TCP ACKs, ARP, DHCP, most DNS) only below 24 KB. TCP slows down as usual;
- the HaLow transmit path waits at most 20 ms (instead of 1 s per packet) when the link is paused, so
  a stalled link cannot block DHCP, DNS and the web UI;
- below 16 KB, most newly received HaLow frames are dropped as a last resort.

The Wi-Fi driver gets 16 transmit buffers instead of the Arduino library's 32 (`HLR_WIFI_DYN_TX_BUFS`).
`/api/status` reports the counters in its `mem` object (`halow_tx_dropped_lowmem` and so on).

**Ethernet → Chip** is *Auto-detect* by default: the W5500 is probed first (VERSIONR), then the W5100
(soft reset, then the RTR reset value). The W5100 driver runs socket 0 in MACRAW mode, polls every 2 ms
(the common modules have no INT pin), and caps SPI at 13 MHz.

**Ethernet → Link speed** (`eth.speed`, W5500 only): *auto* negotiates; *100* or *10* turns
negotiation off and forces that speed at half duplex, which is what an auto-negotiating partner picks
(parallel detection), so the two ends match. The driver is stopped and restarted once at boot to apply
it. 10 Mbit/s draws less power and copes with poorer cables.

## Location (GPS) and battery

- **GPS** (`gps.*`, `gps.cpp`): NMEA 0183 on UART1 (UART0 stays the boot console). On the RC32 the
  defaults fit the Heltec GPS hat: receive on GPIO 44, power switch GPIO 45 (`gps.en_high`), bit rate
  0 = found by itself (the rate measured from the shortest pulse first, then the standard rates
  4800-460800, 9600 first). With `gps.pins.rx` -1 the free header GPIOs (those
  Ethernet, LoRa and the battery monitor do not use) are watched for serial traffic, the bit rate is
  measured from the shortest pulse, and the first pin with NMEA sentences with good checksums is used.
  `gps.pins.tx` (optional) needs a fixed receive pin. A missing receiver shows as "not found" and is
  looked for again now and then; the router never waits on it. Parsed: RMC, GGA, GSA, GSV, TXT.
  `gps.set_clock` sets the system clock from GPS time while NTP has not set it. Status `gps`,
  `GET /api/gps`, `GET /api/gps/raw` (the last sentences), `POST /api/gps/probe` (search again), serial
  `gps [probe|raw|diag]`. Off by default on the XIAO, where Seeed's L76K module on D6/D7 works.
- **Battery** (`battery.*`, `battery.cpp`): a single Li-ion / LiPo cell through a divider on an ADC pin
  (`battery.pin`, `battery.divider` 1-20, `battery.ctrl_pin` / `ctrl_high` for a switch that connects
  the divider only while measuring). RC32 defaults: GPIO 7, 4.9 (390k/100k), GPIO 15. Reported as
  status `battery` with the voltage, an estimated charge from a LiPo discharge curve and a state (`ok`,
  `low` below about 10 %, `absent` below 2.5 V); a low battery is logged once. Serial `battery scan`
  reads every free ADC header pin.

No recorded hardware test yet. Wiring and the hat's other lines: [SETUP.md](../docs/SETUP.md#gps-hat-and-battery-optional).

## USB network adapter

`usb.mode = "lan"` (default `off`, applied at boot) turns the ESP32-S3's USB-C port into a composite
USB device: **CDC-NCM** (network) and **CDC-ACM** (console). The router treats it as one more LAN
(`usb` in status, leases and the client list). `usb.mode = "wan"` (RC32, Heltec backend) makes the
USB host an uplink instead: see [USB uplink](#usb-uplink-phone-as-the-router).

- **Address:** each unit has its own default USB subnet, 192.168.N.0/24 with the router at 192.168.N.1
  and DHCP from .100 to .199. N = 170 + (FNV-1a 32-bit hash of the 6 factory MAC bytes) % 80, so
  170-249, clear of the other default LANs (Wi-Fi AP 4, Ethernet 110, HaLow 150), except that 178 (the
  factory LAN of Fritz!Box routers, a likely uplink subnet) becomes 179; the same after every factory
  reset. So the USB hosts of different units do not all get 192.168.170.100 (one address listed on
  several units in the shared client list), and a host plugged into two units most likely sees two
  different networks: two units share N with a chance of about 1 in 80. If they do, set one unit's
  USB LAN by hand on **Network → USB network**. A saved config keeps its `usb.lan` (firmware before this change used
  192.168.170.0/24 on every unit): **Network → USB network** shows the unit's own subnet and offers
  *Use this unit's own subnet*, which fills in the fields for you to save. Only factory defaults, a
  config without `usb.lan`, and a boot-time repair that resets the LAN addressing use the per-unit
  subnet by themselves.
- **Finding the address:** `/api/status` and the serial `status` command report `usb.lan_default` (the
  unit's own 192.168.N.1, whatever the mode) and, with USB networking on, `usb.ip` (the address in
  use). The boot log has the line `usb: LAN 192.168.N.1/255.255.255.0, ...` (serial `log`, or **System
  Log**). On the USB host it is the DHCP server and, with *Offer default gateway* on, the default
  gateway of the new network adapter (`ipconfig` on Windows, `ip route` on Linux). With the DNS proxy
  on (the default) the unit hands itself out as the DNS server, so `http://router.lan` (or
  `http://<hostname>.lan`) opens the web UI as long as the host asks that DNS server; a host with
  another network connection may ask that connection's DNS server first.

- **Stack:** TinyUSB master @ `9adcc9304f92321432676690a86f895f832700e4` (newer than 0.21.0: NCM `wNdbIn/OutDivisor` = 4,
  required by current Windows 11, and the NCM link-state fixes), vendored and pruned in
  `libraries/TinyUSB_HaLow` with one read-only accessor added. `build.ps1` passes it with
  `--libraries`. The board stays on *USB Mode = Hardware CDC and JTAG*: TinyUSB runs on the OTG
  controller only when enabled at runtime.
- **PHY ownership:** at the very start of `setup()` a boot guard clears the RTC PHY-select bits, so
  USB-Serial/JTAG (USJ) owns the port after any reset. A panic or watchdog reset only resets the CPU
  and leaves the OTG device attached, so when the bits were still set the guard first forces both
  pull-ups off, resets the OTG core and holds D+ low for 100 ms (the host sees an unplug) before
  USJ takes over. With USB networking on, the `usbd` task
  (core 1, priority 10, started after HaLow, Wi-Fi and Ethernet) detaches USJ, calls `usb_new_phy`
  (OTG, internal PHY, device, full speed) and `tusb_init`, then loops `tud_task_ext`. All TinyUSB calls
  are made in that task. A shutdown handler detaches from the host and gives the PHY back to USJ on
  every `esp_restart()`.
- **Descriptors:** bcdUSB 2.01, IAD composite (CDC-ACM interfaces 0-1, NCM 2-3), BOS with a Microsoft
  OS 2.0 descriptor set that gives the NCM function the compatible ID `WINNCM` (Windows 10). VID
  `0x303A` with the **development PID `0x4071`**: request a dedicated PID from Espressif
  (github.com/espressif/usb-pids) before shipping devices. Product "HaLowRouter", serial = base MAC,
  bcdDevice = firmware version (1.2.0 → 0x0120). In `lan` mode the host side of the link uses the
  chip's universal BT MAC (so Linux and Android name the interface `eth*`; `wan` mode differs, see
  [USB uplink](#usb-uplink-phone-as-the-router)); the router side uses a locally administered MAC that
  is checked at boot to differ from every other MAC of the unit.
- **Data path:** an `esp_netif` with the Ethernet netstack and our own driver. Transmit (tcpip thread)
  copies each frame into a 24-entry queue (PSRAM preferred) and wakes the `usbd` task, which packs
  them into NTBs; full queue = drop and count. Receive copies each datagram into an internal-RAM
  buffer and hands it to lwIP. The class at the pinned commit sends the required ZLP after an IN
  transfer that is a multiple of 64 bytes.
- **Link:** up while the host has configured the device and selected the NCM data interface, down on
  suspend/unplug. A TX stall watchdog drops off the bus for 800 ms when frames wait and the host has
  not taken any for 1 s, backing off to 60 s if it repeats; the link stays down until the host has
  enumerated the device again.
- **Console:** log output goes into an 8 KB buffer that the `usbd` task drains to the CDC port whenever
  the device is configured, with or without DTR (pyserial with `dtr=False`, `tools/console.py` and
  `hil.py` open it without). Without DTR, when nobody reads, the newest output replaces the oldest,
  so a terminal opened later first gets up to about 9 KB of recent log lines. With DTR set, command
  replies wait up to 1 s for room. Serial commands work as on USJ. Opening the port at 1200 baud,
  esptool's DTR/RTS reset sequence, the `dfu` command or the web UI's *Reboot for flashing* button
  (`POST /api/usb/flashmode`) reboot the app once with USB networking paused (maintenance boot, a flag
  in RTC memory): USJ comes back and the flash tool runs on that port, where its own reset enters the
  ROM (`arduino-cli upload ... :UploadMode=cdc` waits for the port). The next reset brings USB
  networking back. Three crashes in a row within 2 minutes of boot also keep USJ for one boot (safe mode).
- **DHCP:** the raw lwIP DHCP server (shared with the Ethernet LAN). `usb.offer_gateway = false` clears
  the router option. mDNS does not run on the USB interface (`router.lan` via the DNS proxy does).

### USB uplink (phone as the router)

`usb.mode = "wan"` (**Network → USB network**, *Uplink (WAN)*) turns the roles around: the USB host,
for example an Android phone running [SegAP](https://github.com/oshri-almog/SegAP/wiki/RC32-HaLow-boards-on-USB),
is the router, and the unit gets its internet through it. The user-level description (setup, console,
power, test status) is in [docs/USB.md](../docs/USB.md); this section has the implementation details.
The USB device is the same (NCM + console), but the USB interface is no longer a LAN: no DHCP server,
no `usb` entry in `lans[]`, leases or the client list.

- **Builds:** the default RC32 build (Heltec backend) only. The Morse builds (XIAO,
  `-HalowBackend morse`) keep one uplink and refuse `wan` ("USB uplink needs the Heltec HaLow
  backend"); `sys.caps.usb_modes` lists the modes a build accepts. A stored `wan` that the build
  refuses (a config restored from an RC32) is repaired at boot to the board's default USB mode
  (`lan` on the XIAO, `off` on the RC32 and on a XIAO staging build).
- **Addressing:** `wan.ifs.usb` on **Network → WAN / Uplinks**, like every other uplink. Static (IP,
  netmask, gateway = the USB host, DNS) is what SegAP sets up. With DHCP the unit runs lwIP's own DHCP
  client on the USB interface, started when the host first selects the NCM data interface, and sends
  the hostname (option 12). An unplug only takes the link down: a static address, or a lease still
  valid, stays on the interface, and a lease is re-checked when the host comes back.
- **Uplink engine:** `usb` is one more uplink (`wan.order`, default last). It is present when
  `usb.mode` is `wan` and USB networking is neither paused (maintenance boot, safe mode) nor failed to
  start (`usb.error`), and linked while the host has selected the NCM data interface and the interface
  has an address. Health probes, failover, failback, **Use now** (`iface=usb`) and
  `uplink fault usb ...` work as for the other uplinks.
- **DNS:** a static block's `dns1` / `dns2`; with DHCP the servers of the USB host's lease, recorded by
  the `dns_setserver` wrap also when USB is the only uplink.
- **Admin from the USB host** (`usb.wan_admin`, default on): the web UI and API answer a connection
  from the USB host itself (the uplink's gateway address) to the unit's USB uplink address, also with
  `sys.remote_admin` off (`netUsbWanAdminPeer`: both ends are checked, and only while the uplink has
  an address and a gateway). Hosts behind the phone (its Wi-Fi hotspot, say) keep their own source
  address and still need remote admin. A USB uplink with `wan_admin` on counts as a management path
  for the rule that a unit needs a LAN or a WAN with remote admin.
- **Host MAC:** in `wan` mode the host side of the link gets the BT MAC made locally administered
  (bit 0x02 of the first byte set; bits 2-7 change if that collides with another MAC of the unit).
  Linux's usbnet layer names a CDC-NCM device (a point-to-point device) `usbN` when its MAC is locally
  administered and `ethN` when it is universal, so Android's Ethernet service (which claims `eth*`)
  does not take the link over with its own DHCP client and default route: the phone app owns it. A
  Galaxy S10 (stock kernel) named the link `eth0` in `lan` mode and `usb0` in `wan` mode.
- **Uplink watchdog:** paused while USB is the only present uplink, or, with several, while USB is the
  active one and no other present uplink has a link. A reboot does not bring back an unplugged or
  switched-off phone. The log says `wan: watchdog paused: the only uplink is USB` once; when the
  pause ends the full `sys.wan_watchdog_min` starts again.
- **Status** (`/api/status`): `usb.ip`, `usb.mask`, `usb.gw` (live, `0.0.0.0` without an address),
  `usb.dhcp`, `usb.wan_admin`, `usb.mac`, `usb.host_mac`, `usb.error` and `usb.paused`; the uplink
  itself in `uplinks[]` and `wan` (`iface` `usb`). `sys.mac` is the unit's factory MAC (the same 12 hex
  digits as the USB serial number) and `sys.default_pass` is true while the admin password is
  `admin`, for apps that pair with the unit over USB.
- **Log:** `usb: uplink 10.48.1.2/255.255.255.0 gw 10.48.1.1, ...` or `usb: uplink, DHCP client, ...`
  at boot, then `usb: uplink got 10.48.1.2 gw 10.48.1.1` and `usb: uplink lost address`.
- **Downgrade:** firmware up to 1.5.x knows neither `usb.mode = "wan"` nor `usb` in `wan.order` /
  `wan.ifs`. Its boot repair answers `usb` under `wan` by deleting the port forwards, Ethernet and
  every LAN and WAN address, and `usb.mode = "wan"` by going back to factory settings (only the HaLow
  radio settings, the Wi-Fi AP name and password and the admin login are kept). Only a config that does not use the USB uplink at all (mode not `wan`, `usb` last
  in the order, its `wan.ifs.usb` block the factory one) is saved without `usb` in `wan.order` and
  `wan.ifs` and loads on older firmware as it is. A unit that ever had the USB uplink, for example
  from SegAP's *Phone is the router*, keeps its `wan.ifs.usb` address after the mode changes, so
  before installing 1.5.x or older reset all three on the console:

  ```
  config set {"usb":{"mode":"off"},"wan":{"ifs":{"usb":{"dhcp":true,"ip":"192.168.1.2","mask":"255.255.255.0","gw":"192.168.1.1","dns1":"1.1.1.1","dns2":"8.8.8.8"}}}}
  ```

  (`"lan"` instead of `"off"` keeps the USB network.) If `usb` is not last in `wan.order`, also post
  the order without `usb`, for example `"order":["eth","halow","wifi"]` inside `"wan"`: a name left
  out goes last. Then check that `config` (or `GET /api/config`) no longer names `usb` under `wan`.

## Seeed XIAO ESP32S3 + Wi-Fi HaLow Module

> **Tested on one XIAO** (region US) as a HaLow client of an RC32 base station, with the USB network
> on Windows 11; see the [test report](tests/TEST_REPORT.md#v120-runs-2026-12-03). That run used an
> earlier 1.2.0 build, before the DHCP address memory was added. Not tested: Android and Linux hosts,
> web OTA on the XIAO, and the HaLow crash-loop guard.

The Seeed XIAO ESP32S3 with the *Wi-Fi HaLow Module for XIAO* (Quectel FGH100M-H = Morse Micro
MF16858, MM6108 chip) runs HaLowRouter as a **USB HaLow adapter**: it joins a HaLow network as a
client (for example an RC32 *Base station*), and the PC, Raspberry Pi or phone on its USB-C port gets
a routed LAN through it.

```powershell
cd firmware
.\build.ps1 -Board xiao     # -> build\xiao\HaLowRouter-xiao.bin (OTA) and HaLowRouter-xiao-merged.bin (0x0)
```

**Morse backend.** Heltec's `HaLow` library only starts after its license check, which fails on
hardware that is not a Heltec board. The XIAO build therefore uses a separate backend
(`halow_morse.cpp`) that drives the Morse Micro driver libraries shipped in the Heltec core
(`mmhal`, `mmwlan`, `mmipal`) directly, the same way Morse Micro's own SDK does. It never calls into
Heltec's `HaLow` / `HalowClass` code; `build.ps1` checks the linked image for that and fails the build
if any of it is linked. The backend:

- supports HaLow **off** or **client (station)** only: no AP, no mesh, no HaLow DHCP server;
- runs every driver call in its own `halow` task, so the web UI and the console stay responsive if
  the module does not answer (`halow.backend_state` in `/api/status`: `starting`, `running`,
  `failed` with `halow.error`, or `paused`);
- keeps 802.11 power save **off** (the module has no WAKE/BUSY lines fitted);
- turns on the ESP32-S3's SAR-ADC entropy source (`bootloader_random_enable()`) before the HaLow
  driver starts: the Morse stack takes all its randomness (SAE/WPA3 key exchange, nonces, DRBG seed)
  from `esp_random()`, which is only a true RNG while the 2.4 GHz RF subsystem runs. It stays on while
  Wi-Fi is off (always on the XIAO); on an RC32 + Morse build with Wi-Fi on it is turned off just
  before Wi-Fi starts, and the RF subsystem takes over. The chip temperature sensor is installed
  before it, and nothing else uses the ADC;
- is IPv4 only (Heltec's library also autoconfigures IPv6 on the HaLow interface);
- pauses HaLow for one boot after 3 resets in a row during the HaLow bring-up (a crash-loop guard in
  RTC memory, separate from the USB safe mode), so the unit stays reachable.

The same backend builds for the RC32 with `.\build.ps1 -HalowBackend morse`
(`build\rc32-morse\`). The default RC32 build still uses Heltec's library.

**What the XIAO build allows** (the web UI hides the rest, the server validation enforces it):

| Setting | XIAO |
|---|---|
| HaLow mode | Disabled or Client/station |
| HaLow region | US, CA or AU only (the module's board configuration file is for 902-928 MHz) |
| 2.4 GHz Wi-Fi | always off (the radio is never initialised; `wifi.radio_init` is `false`) |
| Ethernet | not available |
| USB network | on by default (`usb.mode = "lan"`, the unit's own 192.168.N.1/24, N = 170-249) |

**Defaults (first boot / factory reset):** HaLow client to SSID `HaLowRouter`, password
`halowrouter`, region US (the RC32 *Base station* defaults), DHCP on the HaLow uplink, USB network on,
hostname `xiao-xxxx` (`xiao-elecrow-xxxx` with the Elecrow module). Connect the XIAO to a PC and open http://192.168.N.1/ (login `admin` /
`admin`): N is the XIAO's own (170-249, see [USB network adapter](#usb-network-adapter)); the address
is the PC's gateway / DHCP server on the new adapter, and http://router.lan works when the PC uses the
XIAO's DNS. Set the region and the HaLow network, and apply. *Quick Setup* offers a *USB HaLow
adapter*
preset.

**Board files** are in `boards/xiao/` (variant header, partition table, and the module's Morse Micro
BCF `bcf_mf16858` as a linkable archive; see its README for pins, provenance and license).
`build.ps1` copies them to `%LOCALAPPDATA%\HaLowRouter-sdk\boards\xiao\` and points the Heltec core's
`HT-RC3268` board definition at them, so the core itself is not modified. The XIAO's flash layout
(8 MB, DIO, 80 MHz, octal PSRAM) matches the RC32's.

**OTA board check.** Every image carries a tag `HLRBOARD=<board>;HLRHALOW=<backend>;`. The web
firmware upload refuses an image for another board before the boot partition is switched
("wrong firmware for this board"), so an RC32 image cannot be installed on a XIAO (it would hang in
Heltec's license check). The XIAO also refuses untagged images; the RC32 accepts them (releases up to
1.1.x are untagged RC32 images). Switching an RC32 between the Heltec and the Morse backend over OTA
is allowed.

> **RC32 units refuse XIAO images only from v1.2.0 on.** RC32 units on v1.1.0 or older have no board
> check and accept a `HaLowRouter-xiao*.bin`; on an RC32 it does not power the HaLow module, drives
> the wrong pins (GPIO1 = RC32 BUSY, GPIO4 = W5500 INT) and switches Wi-Fi and Ethernet off, so the
> unit loses HaLow, Wi-Fi and Ethernet and needs a USB cable on site. Update every RC32 to the RC32
> 1.2.0 image first, and never upload a `*-xiao*.bin` to an RC32.

**Hardware notes.**
- Power the XIAO from USB: the module's PA is fed from the 5 V pin, so on battery only it transmits
  far too weakly. Never transmit without an antenna on the U.FL connector.
- GPIO 1-5 and 7-9 belong to the module (GPIO3 is its IRQ line); GPIO 6, 43 and 44 are free.
- **Elecrow module.** Elecrow's *Wireless Module for Wi-Fi HaLow V1.0* (same Quectel FGH100M /
  MM6108, sold for CrowPanel screens) fits the XIAO but wires its signals to other pins (IRQ and CS
  on GPIO43 / 44). Build it with `.\build.ps1 -Board xiao -XiaoModule elecrow`
  (`build\xiao-elecrow\`, board tag `xiaoe`); see [boards/xiao-elecrow](boards/xiao-elecrow/README.md).
- The first flash is done with esptool over the XIAO's USB-Serial/JTAG port: write the release's
  `HaLowRouter-xiao-vX.Y.Z-merged.bin` (or the build's `build\xiao\HaLowRouter-xiao-merged.bin`) at
  `0x0`; with the Elecrow module, `HaLowRouter-xiao-elecrow-vX.Y.Z-merged.bin` (or
  `build\xiao-elecrow\HaLowRouter-xiao-elecrow-merged.bin`). Or use the web flasher (from v1.3.0),
  which asks for the HaLow module (Seeed or Elecrow).
  `.\build.ps1 -Board xiao -XiaoStaging` builds an image that starts with the USB network off and
  remote admin on (console on USB-Serial/JTAG), for bringing up a new unit before switching
  `usb.mode` to `lan`.
- `HLR_HALOW_SUBBANDS=0` (`.\build.ps1 -Board xiao -ExtraDefines "-DHLR_HALOW_SUBBANDS=0"`)
  disables the driver's subband feature, a fallback in case the module does not associate.

## Limitations

- **USB network adapter**: full speed only (12 Mbit/s bus, about 5 Mbit/s of IP traffic). With it on,
  the USB-Serial/JTAG port is gone until the next boot with it off, so flash through the 1200-baud
  touch, web OTA or BOOT+RST. Windows 10's NCM driver has a
  known problem with host-to-device transfers that are an exact multiple of 64 bytes. Tested on
  Windows 11 and Android only; Linux, Windows 10 and macOS are not tested. The USB uplink (`wan`
  mode) runs only on the RC32's default build and was tested with an Android phone (SegAP) only.
- **This is an L3 router, not a bridge.** Each interface is its own subnet. Transparent L2 bridging
  of Ethernet over HaLow needs 4-address/WDS support, which the Heltec library does not expose.
- **Throughput**: Heltec measures about 6.5 Mbit/s TCP at 8 MHz bandwidth, and range trades against
  speed (1-2 MHz channels reach farther). The W5500 SPI link and lwIP NAPT on the ESP32-S3 add
  further limits.
- **Applying settings reboots the unit** (about 15 s). The HaLow stack cannot be reconfigured live.
  The one exception is *Isolate stations* (`halow.ap_isolate`): a save that changes only it applies
  at once.
- **DHCP**: no static reservations. A device gets the same address again after the unit restarts
  (the last address of up to 64 devices is kept in flash; see *Stable DHCP addresses*), but that
  address is not reserved forever: a device that stays away longer than its lease time can lose it
  to another device. The lease table lists leases handed out since boot, and the
  client list keeps devices for 2 h after they were last seen. Each pool can hold
  at most 100 addresses, all in the router's /24. This is an ESP-IDF DHCP server limit, and validation
  enforces it.
- **Port forwarding** is a relay, because the Heltec core's lwIP has no NAT port mapping. The LAN host
  sees the router's LAN address as the source. The relay holds at most 16 TCP connections and 16 UDP
  sessions. Idle UDP sessions expire after 60 s, and TCP connections are dropped after 30 min idle or
  when TCP keepalive fails. Destinations must be hosts inside a LAN subnet. With several uplinks a
  forward answers on every connected uplink, not only the active one: replies leave through the uplink
  the client came in on, from the address it used.
- **mDNS** (`hostname.local`) answers on the Wi-Fi and Ethernet interfaces only. Espressif's mDNS
  component doesn't run on the HaLow interface. `router.lan` / `<hostname>.lan` through the DNS proxy
  works on every LAN.
- **DNS proxy** is UDP only (no TCP/53). It clamps the clients' EDNS buffer size to 1232 bytes, so large
  answers come back truncated (TC) instead of as IP fragments that lwIP cannot reassemble. A client
  that then retries over TCP/53 fails for those few very large answers.
- **Subnets**: each LAN must not overlap your other networks, including VPN subnet routes on your
  devices. A VPN app that routes a subnet sends traffic for it into the tunnel. The defaults use
  192.168.4/110/150.x to stay clear of the common 192.168.0-50 ranges.
- **Client list**: hostnames come only from DHCP requests (a static-IP device shows its MAC and IP).
  Devices behind a downstream unit's NAT are listed but not resolvable from above. A very large network
  is truncated to what fits in 16 datagrams per message (about 200 devices). Sharing is
  unauthenticated display data: any LAN host could send fake REPORTs that show up in the list.
- **DNS proxy access** is limited to clients inside a LAN subnet. lwIP has no reverse-path filtering, so
  a host on the WAN segment that spoofs a LAN source address could still send queries.
- **Firmware updates keep settings.** If a newer firmware rejects a saved setting, the unit repairs
  the config at boot instead of resetting. It first removes the port forwards, then turns off
  Ethernet, then resets LAN addressing. As a last resort it keeps only the HaLow, Wi-Fi AP and admin
  settings. The overview page shows a warning when this happens.
- **HaLow link watchdog**: after the AP restarts, the Morse/Heltec stack sometimes leaves a station
  "connected" with no data flowing. While HaLow is an uplink, the unit pings its gateway every 10 s.
  After ~40 s of silence a HaLow client re-associates, and if the gateway still does not answer ~40 s
  later the unit restarts, which clears it (a mesh point restarts straight away). It gives up after 3
  restarts in a row (for example with a wrong static gateway) until the gateway answers again.
  With several uplinks the health probes replace the ping, and while another uplink is healthy the
  unit restarts only for a HaLow it should be using (no usable uplink ahead of it in the order), once
  HaLow has been stuck for 10 minutes. A stuck backup HaLow is only re-associated every 10 minutes.
  Time HaLow spends disassociated does not count toward the 10 minutes.
- **HaLow client that stays disconnected**: after about 1 BASE restart in 23 on the RC32 bench, a
  station's own reconnect attempts stopped and it stayed unassociated for 5 to 20+ minutes, sometimes
  until someone restarted it. Now a HaLow client without its link for 3 minutes (not associated, or
  associated but without an IP address) is re-associated, then again every 10 minutes, and every 30
  minutes after 3 tries (RC32 with the Heltec HaLow library only: on the Seeed XIAO HaLow module a
  re-association's scan burst resets the board, so XIAO builds only use the restart below). A station
  that has not been associated for 10 minutes, with no other uplink healthy for those 10 minutes,
  restarts the unit (status `sys.last_restart` cause `halow_down`), at most 3 times in a row until the
  link is up again (its own limit, separate from the gateway watchdog's). Only a station that has had
  its link restarts (remembered across restarts, forgotten at power-on and after a config save or
  factory reset): a unit with no BASE in range, factory settings included, is never restarted by this. Status
  `halow.wd.down_s` is how long the link has been down, `down_reassocs` how often this re-associated
  the station, `down_restarts` its restarts in a row. The console command `halowtest stall` (Heltec
  HaLow backend) switches the station off without telling the firmware, to test this. With BASEs
  listed (`halow.bases`) the BASE selector does this instead.
- **Loop watchdog** (1.10, `loopwd.cpp`): the web server, the console and most housekeeping run in one
  task that no hardware watchdog watches, so a call there that never returns left a unit that still
  routed and answered ping but whose web API and console were dead until a power cycle (seen once on an
  RC32 HaLow station with no AP to join, about 3 minutes after a boot, when the no-link re-association
  above is due). Now the loop marks each module it runs; when it has not moved for 180 s (checked from an
  esp_timer callback, no task of its own) the unit restarts with `sys.last_restart` cause `loop_stuck` and
  `where` the module it was stuck in (`net`, `web`, `console`, ...). A firmware upload in progress counts
  as moving.
- **Internal RAM** is what the HaLow RAM guard (below) watches, and an AP with stations, its Wi-Fi AP and a
  Wi-Fi uplink has the least of it. From 1.10.1 the larger tables of the firmware's own that need no
  internal RAM live in PSRAM: the client registry and `<name>.lan` tables, the DNS proxy's buffers, the
  port-forward and tunnel tables (made only when used), and the frames received from the USB host. Static
  internal RAM on the RC32 build is 100.7 KB (1.10.0: 116.3 KB).
- **Why it restarted** (`sys.last_restart`): `cause` is the firmware's own reason for a restart it made (`reboot`,
  `config`, `ota`, `halow_wd`, `halow_down`, `config_revert`, `fw_rollback`, `loop_stuck` with `where`, ...), from
  1.10.1 `halow_assert` (an assert in the HaLow driver, with its `fileid` and `line`) and `software` with the `task`
  for any other `esp_restart()`; otherwise the chip's reset reason (`power-on`, `panic`, `watchdog`, `brownout`, ...). The log's
  last 1.5 KB is kept in RTC memory too, and after any restart but a power-on the new log starts with it ("log: the
  last lines before this restart").
- **HaLow DTIM** is limited to 1: DTIM 3 caused 85-100% loss for traffic forwarded to stations in
  testing (Morse AP power-save buffering).
- **Applying a config** writes it to flash and reboots. With the API's `?apply=0` it is only saved, and
  the running settings don't change until the next reboot.
- **Firewall**: NAPT already blocks unsolicited inbound traffic, and remote admin is off by default.
  There are no custom filter rules, VLANs, IPv6 routing or VPN.
- **Limits**: 8 HaLow stations per AP (library limit), 16 DHCP clients per pool (`LWIP_DHCPS_MAX_STATION_NUM`),
  and the 2.4 GHz AP supports up to 10 clients.
- **Wi-Fi channel**: 1-11 only. No Wi-Fi country is set, and the driver's world-safe default does not
  start an AP on 12 or 13. In Wi-Fi AP + client mode, the AP uses the uplink's channel.
- **No IP reassembly**: the core's lwIP is built without IPv4 reassembly, so the router itself doesn't
  answer fragmented packets (for example a ping larger than 1472 bytes to the router's own address).
  Traffic it forwards is not affected.
- **W5100**:
  - The chip has no link-status register. The UI shows the link as "not reported", and the driver only
    reports link down when the chip stops answering on SPI.
  - When the W5100 is the WAN, the firmware watches for incoming frames instead. After 10 s of silence
    it pings the gateway, and after 30 s without any frame it counts the uplink as down. The status page
    and the uplink watchdog then see it. With several uplinks the health probes replace the ping, and
    a W5100 uplink without frames is also parked (its link held down, so no route uses it) until frames
    arrive again.
  - If the chip stops answering (for example after a power glitch), the driver resets it through /RESET
    and sets it up again.
  - Each data byte costs a 4-byte SPI frame. On the bench (13 MHz SPI) HTTP from the router ran at
    about 1.1 Mbit/s, and a 1472-byte ping took about 15 ms. That is still about what the HaLow link
    carries.
  - The W5100 never releases MISO, so nothing else may share its SPI bus.
  - The chip's MAC filter would drop multicast, so it receives all frames and the driver filters them
    in software.
