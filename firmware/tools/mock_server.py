#!/usr/bin/env python3
"""Serve web/index.html with a fake JSON API so the UI can be developed (and screenshotted) on a PC.

    python firmware/tools/mock_server.py            ->  http://localhost:8080/
    python firmware/tools/mock_server.py --port 9000
    python firmware/tools/mock_server.py --board xiao   ->  XIAO ESP32S3 + HaLow module (Morse backend)
    python firmware/tools/mock_server.py --backend morse  ->  RC32 with the Morse HaLow backend
    python firmware/tools/mock_server.py --multiwan     ->  remote unit with a Wi-Fi backup uplink
    python firmware/tools/mock_server.py --no-eth       ->  no Ethernet chip on the board

The sample data describes a "base" unit: Ethernet (W5500 hat) WAN to a home router, a 2.4 GHz
Wi-Fi AP for phones and laptops, and a HaLow AP with one remote unit associated. The remote unit
shares its client list (Ethernet LAN with a camera and a NAS, Wi-Fi AP with a tablet), so
/api/clients lists the whole network. Values are modelled on status output from real RC32 units.

--board xiao describes a XIAO USB HaLow adapter instead: HaLow station uplink, USB network LAN,
no 2.4 GHz Wi-Fi and no Ethernet (sys.caps tells the UI what to hide).

--backend morse describes an RC32 running the Morse HaLow backend: a HaLow station uplink with
Ethernet as a LAN, HaLow off/sta only and one uplink (the XIAO always runs this backend).

--multiwan describes a remote unit with two uplinks, as Quick Setup's "Remote with Wi-Fi backup"
sets it up: HaLow client first, the 2.4 GHz client of HomeWiFi (AP + client on channel 6) as the
hot backup, Ethernet as a LAN. HaLow loses the internet every other 90 s, so the UI shows the
failover to Wi-Fi and the failback. POST /api/mock/fault?iface=<eth|halow|wifi>&mode=<none|link|
gw|inet> (mock only; the firmware has the serial `uplink fault`) sets a fault instead and ends
that drill. "Use now" (POST /api/uplink/use) works as on a unit.

--no-eth: the Ethernet chip does not answer. With --multiwan, Ethernet stays set as an uplink, so
the status lists it as absent and the UI warns about it.
"""
import argparse
import copy
import http.server
import json
import math
import pathlib
import re
import time
import urllib.parse

ROOT = pathlib.Path(__file__).resolve().parent.parent
START = time.time() - 3 * 3600 - 17 * 60
T0 = time.time()   # the --multiwan drill's clock
BOARD = "rc32"   # --board
BACKEND = "heltec"   # --backend (the XIAO is always "morse")
MULTIWAN = False   # --multiwan
NO_ETH = False   # --no-eth
FW = "1.3.0"

# sys.caps per board (what /api/status reports; the UI hides what the board cannot do)
CAPS = {
    "rc32": {"halow_modes": ["off", "ap", "sta", "mesh_gw", "mesh_point"], "regions": None, "wifi": True,
             "eth": True, "halow_scan": True, "max_uplinks": 3},
    "xiao": {"halow_modes": ["off", "sta"], "regions": ["US", "CA", "AU"], "wifi": False, "eth": False,
             "halow_scan": True, "max_uplinks": 1},
}


def caps():
    """sys.caps of this board and HaLow backend: the Morse backend is a station only, with one uplink."""
    c = dict(CAPS[BOARD])
    if BACKEND == "morse":
        c.update({"halow_modes": ["off", "sta"], "max_uplinks": 1})
    return c


def lan(net, nat=True):
    return {"ip": f"192.168.{net}.1", "mask": "255.255.255.0", "dhcp": True, "dhcp_start": f"192.168.{net}.100",
            "dhcp_end": f"192.168.{net}.199", "lease_min": 120, "nat": nat}


UL_ORDER = ["eth", "halow", "wifi"]   # the default wan.order
UL_KEYS = ("dhcp", "ip", "mask", "gw", "dns1", "dns2")   # one uplink's addressing
WAN_ADDR = {"dhcp": True, "ip": "192.168.1.2", "mask": "255.255.255.0", "gw": "192.168.1.1", "dns1": "1.1.1.1",
            "dns2": "8.8.8.8"}


CFG = {
    "sys": {"hostname": "halow-router-ddc4", "admin_user": "admin", "admin_pass": "", "ntp": "pool.ntp.org",
            "tz": "UTC0", "remote_admin": False, "dns_proxy": True, "dns1": "0.0.0.0", "dns2": "0.0.0.0",
            "wan_watchdog_min": 0, "mdns": True, "share_clients": True},
    # the legacy keys mirror the primary uplink's block in "ifs"
    "wan": {**WAN_ADDR, "order": list(UL_ORDER), "ifs": {k: dict(WAN_ADDR) for k in ("eth", "wifi", "halow")},
            "inet_probe": "auto", "probe": ["1.1.1.1", "8.8.8.8"], "probe_s": 5, "fail_n": 3, "ok_n": 3,
            "failback_s": 60, "wifi_standby": "hot"},
    "eth": {"mode": "wan", "chip": "auto", "lan": lan(110),
            "pins": {"cs": 42, "sck": 41, "mosi": 40, "miso": 38, "rst": 39, "int": 4}, "spi_mhz": 20},
    "wifi": {"mode": "ap", "ap_ssid": "HaLowRouter-DDC4", "ap_pass": "halowsetup", "ap_channel": 6,
             "ap_hidden": False, "ap_max_clients": 8, "lan": lan(4), "sta_ssid": "", "sta_pass": "",
             "tx_power_qdbm": 0},
    "halow": {"mode": "ap", "region": "US", "ssid": "HaLowRouter", "pass": "halowrouter", "channel": 28, "bw": 8,
              "max_stas": 8, "tx_power_dbm": 0, "beacon_tu": 0, "dtim": 0, "lan": lan(150),
              "mesh_peers": ["", "", "", ""]},
    # USB network adapter (CDC-NCM); set mode to "lan" to see the connected-host sample
    "usb": {"mode": "off", "offer_gateway": True, "lan": lan(170)},
    "port_forwards": [
        {"enabled": True, "name": "remote-web", "proto": "tcp", "ext_port": 8081, "ip": "192.168.150.100", "port": 80},
        {"enabled": True, "name": "camera", "proto": "tcp", "ext_port": 8554, "ip": "192.168.150.100", "port": 554},
        {"enabled": False, "name": "sensor-udp", "proto": "udp", "ext_port": 5683, "ip": "192.168.4.120",
         "port": 5683},
    ],
}


def channels(region):
    """S1G channel list in the shape of /api/channels (US plan generated; others abbreviated)."""
    if region == "US":
        out = []
        for bw, chans in ((1, range(1, 52, 2)), (2, range(2, 51, 4)), (4, range(8, 49, 8)), (8, (12, 28, 44))):
            out += [{"ch": c, "bw": bw, "freq_khz": 902000 + 500 * c, "eirp": 30, "duty": 10000} for c in chans]
        return out
    if region == "EU":
        return [{"ch": c, "bw": 1, "freq_khz": 863000 + 500 * c, "eirp": 16, "duty": 280} for c in (1, 3, 5, 7, 9)] + \
               [{"ch": c, "bw": 2, "freq_khz": 863000 + 500 * c, "eirp": 16, "duty": 280} for c in (2, 6)]
    return [{"ch": 9, "bw": 1, "freq_khz": 923000, "eirp": 20, "duty": 10000},
            {"ch": 4, "bw": 2, "freq_khz": 924500, "eirp": 20, "duty": 10000}]


USB_HOST_MAC = "02:00:5E:10:20:30"   # sample host-side MAC (iMACAddress)


def usb_status():
    if CFG.get("usb", {}).get("mode") != "lan":
        return {"mode": "off", "started": False, "mounted": False, "suspended": False, "link": False,
                "rx_frames": 0, "tx_frames": 0, "rx_drops": 0, "tx_drops": 0, "stall_resets": 0}
    up = int(time.time() - START)
    return {"mode": "lan", "started": True, "mounted": True, "suspended": False, "link": True,
            "mac": "2E:84:85:9D:DD:C4", "host_mac": USB_HOST_MAC, "ip": CFG["usb"]["lan"]["ip"],
            "offer_gateway": CFG["usb"]["offer_gateway"], "rx_frames": 1200 + up, "tx_frames": 1500 + 2 * up,
            "rx_drops": 0, "tx_drops": 3, "stall_resets": 0}


def status():
    s = rc32_status()
    s["sys"].update({"board": BOARD, "halow_backend": BACKEND,
                     "image_tag": f"HLRBOARD={BOARD};HLRHALOW={BACKEND};", "caps": caps()})
    s["wifi"]["radio_init"] = BOARD != "xiao"
    if BOARD == "xiao":
        xiao_status(s)
    elif BACKEND == "morse":
        morse_status(s)
    elif MULTIWAN:
        remote_status(s)
    if NO_ETH:
        s["eth"] = {"mode": CFG["eth"]["mode"], "present": False, "chip": "", "link_detect": True, "link": False}
    uplinks_status(s)
    return s


def xiao_config():
    """Defaults of a XIAO unit: HaLow station uplink, USB network LAN, Wi-Fi and Ethernet off."""
    CFG["sys"]["hostname"] = "halow-xiao-5e10"
    CFG["eth"].update({"mode": "off", "pins": {k: -1 for k in CFG["eth"]["pins"]}})
    CFG["wifi"]["mode"] = "off"
    CFG["halow"].update({"mode": "sta", "region": "US"})
    CFG["usb"]["mode"] = "lan"
    CFG["port_forwards"] = []


def halow_sta_status(s, bcf=None):
    """The HaLow block of a station associated with the sample base. bcf: the Morse backend's board
    file (that backend also reports its state and chip); None = Heltec backend."""
    h = CFG["halow"]
    hl = {"mode": h["mode"], "started": h["mode"] != "off"}
    if h["mode"] != "off":
        if bcf:
            hl.update({"backend_state": "running", "power_save": "off"})
        hl.update({"connected": True, "link_check_fails": 0, "mac": "7A:72:64:5E:10:20", "ip": "192.168.150.101",
                   "region": h["region"], "morselib": "2.10.4-esp32", "morse_fw": "1.17.6"})
        if bcf:
            hl.update({"chip": "0x0306", "bcf": bcf})
        hl.update({"ssid": h["ssid"], "bssid": "7A:72:64:ED:DD:C4", "rssi": -61, "noise": -92, "bw": 8,
                   "freq_khz": 916000})
    s["halow"] = hl


def remote_status(s):
    """--multiwan: rewrites the base-unit sample into a remote unit with a Wi-Fi backup (HaLow client,
    Wi-Fi AP + client, Ethernet LAN with the remote's sample devices)."""
    e, wi = CFG["eth"], CFG["wifi"]
    halow_sta_status(s)
    s["eth"] = {"mode": e["mode"], "present": True, "chip": "w5500", "link_detect": True, "link": True, "speed": 100,
                "full_duplex": True, "mac": "2A:84:85:9D:DD:C7", "ip": e["lan"]["ip"]}
    s["wifi"] = {"mode": wi["mode"], "radio_init": True, "ap_ssid": wi["ap_ssid"], "ap_mac": "2A:84:85:9D:DD:C4",
                 "ap_ip": wi["lan"]["ip"], "ap_channel": wi["ap_channel"],
                 "clients": [{"mac": "5E:21:9A:0B:C3:77", "rssi": -55, "host": "tablet"}]}
    lans = [("eth", e["lan"])] if e["mode"] == "lan" else []
    s["lans"] = [{"iface": i, "up": True, "ip": l["ip"], "mask": l["mask"], "dhcp": l["dhcp"], "nat": l["nat"],
                  "nat_active": l["nat"]} for i, l in lans + [("wifi", wi["lan"])]] + \
                [l for l in s["lans"] if l["iface"] == "usb"]
    s["leases"] = ([{"iface": "eth", "mac": "02:1A:7D:30:44:10", "ip": "192.168.120.100", "age_s": 1730,
                     "host": "camera"}] if lans else []) + \
                  [{"iface": "wifi", "mac": "5E:21:9A:0B:C3:77", "ip": "192.168.105.100", "age_s": 940, "host": "tablet"}] + \
                  [l for l in s["leases"] if l["iface"] == "usb"]
    s["port_forwards"] = []


def morse_status(s):
    """Rewrites the base-unit sample into an RC32 on the Morse backend: HaLow station, Ethernet LAN."""
    halow_sta_status(s, "mm6108-rc32 1.0")
    s["eth"] = {"mode": CFG["eth"]["mode"], "present": True, "chip": "w5500", "link_detect": True, "link": True,
                "speed": 100, "full_duplex": True, "mac": "2A:84:85:9D:DD:C7", "ip": CFG["eth"]["lan"]["ip"]}
    s["lans"] = [l for l in s["lans"] if l["iface"] != "halow"]
    if CFG["eth"]["mode"] == "lan":
        e = CFG["eth"]["lan"]
        s["lans"].insert(0, {"iface": "eth", "up": True, "ip": e["ip"], "mask": e["mask"], "dhcp": e["dhcp"],
                             "nat": e["nat"], "nat_active": e["nat"]})
    s["leases"] = [l for l in s["leases"] if l["iface"] != "halow"]
    s["port_forwards"] = []


def xiao_status(s):
    """Rewrites the base-unit sample into what a XIAO USB adapter reports."""
    usb_on = CFG["usb"]["mode"] == "lan"
    halow_sta_status(s, "mm6108-mf16858 1.0")
    s["eth"] = {"mode": "off", "present": False, "chip": "", "link_detect": False, "link": False}
    s["wifi"] = {"mode": "off", "radio_init": False}
    s["lans"] = [l for l in s["lans"] if l["iface"] == "usb"]
    s["port_forwards"] = []
    s["leases"] = [l for l in s["leases"] if l["iface"] == "usb"] if usb_on else []


def rc32_status():
    up = int(time.time() - START)
    usb_on = CFG.get("usb", {}).get("mode") == "lan"
    return {
        "sys": {"fw": FW, "hostname": CFG["sys"]["hostname"], "uptime": up, "heap_free": 126831,
                "heap_min": 66855, "psram_free": 8345552, "cpu_mhz": 240, "reset_reason": "power-on",
                "temp_c": 47.2, "time": int(time.time())},
        "wan": {"iface": "eth", "up": True, "proto": "dhcp", "ip": "192.168.1.57", "mask": "255.255.255.0",
                "gw": "192.168.1.1", "dns1": "192.168.1.1", "dns2": "8.8.8.8", "down_s": 0},
        "eth": {"mode": "wan", "present": True, "chip": "w5500", "link_detect": True, "link": True, "speed": 100, "full_duplex": True,
                "mac": "2A:84:85:9D:DD:C7", "ip": "192.168.1.57"},
        "wifi": {"mode": "ap", "ap_ssid": CFG["wifi"]["ap_ssid"], "ap_mac": "2A:84:85:9D:DD:C4", "ap_ip": "192.168.4.1",
                 "ap_channel": 6, "clients": [{"mac": "DA:64:0C:CC:51:6F", "rssi": -41, "host": "phone"},
                                              {"mac": "3C:22:FB:10:7A:02", "rssi": -63, "host": "laptop"}]},
        "halow": {"mode": "ap", "started": True, "connected": True, "mac": "7A:72:64:ED:DD:C4",
                  "ip": "192.168.150.1", "region": "US", "morselib": "2.10.4-esp32", "morse_fw": "1.17.6",
                  "ssid": "HaLowRouter", "bssid": "7A:72:64:ED:DD:C4", "channel": 28, "bw": 8, "freq_khz": 916000,
                  "clients": [{"mac": "78:72:64:ED:DD:60", "aid": 1, "state": "authorized", "rssi": -58,
                               "noise": -91, "bw": 8, "last_seen_ms": 40, "host": "halow-router-dd60"}]},
        "lans": [{"iface": "wifi", "up": True, "ip": "192.168.4.1", "mask": "255.255.255.0", "dhcp": True,
                  "nat": True, "nat_active": True},
                 {"iface": "halow", "up": True, "ip": "192.168.150.1", "mask": "255.255.255.0", "dhcp": True,
                  "nat": True, "nat_active": True}] +
                ([{"iface": "usb", "up": True, "ip": CFG["usb"]["lan"]["ip"], "mask": CFG["usb"]["lan"]["mask"],
                   "dhcp": CFG["usb"]["lan"]["dhcp"], "nat": CFG["usb"]["lan"]["nat"],
                   "nat_active": CFG["usb"]["lan"]["nat"]}] if usb_on else []),
        "usb": usb_status(),
        "port_forwards": [
            {"listening": True, "sessions": 1, "conns": 42, "pkts_in": 3810, "pkts_out": 3807, "pkts_back": 5122,
             "errors": 0},
            {"listening": True, "sessions": 0, "conns": 3, "pkts_in": 950, "pkts_out": 950, "pkts_back": 20411,
             "errors": 0},
            {"listening": False, "sessions": 0, "conns": 0, "pkts_in": 0, "pkts_out": 0, "pkts_back": 0, "errors": 0},
        ],
        "leases": [{"iface": "halow", "mac": "78:72:64:ED:DD:60", "ip": "192.168.150.100", "age_s": 2519,
                    "host": "halow-router-dd60"},
                   {"iface": "wifi", "mac": "DA:64:0C:CC:51:6F", "ip": "192.168.4.100", "age_s": 2055, "host": "phone"},
                   {"iface": "wifi", "mac": "3C:22:FB:10:7A:02", "ip": "192.168.4.101", "age_s": 611,
                    "host": "laptop"}] +
                  ([{"iface": "usb", "mac": USB_HOST_MAC, "ip": "192.168.170.100", "age_s": 95, "host": "usb-pc"}]
                   if usb_on else []),
    }


def dev(mac, ip, iface, host, unit, rssi=None, noise=None, state=None, aid=None, kind="client", dhcp=True,
        seen=0, lease=None, local=False):
    return {"mac": mac, "ip": ip, "iface": iface, "host": host, "rssi": rssi, "noise": noise, "state": state,
            "aid": aid, "unit": unit, "kind": kind, "dhcp": dhcp, "active": True, "last_seen_s": seen,
            "lease_s": lease, "local": local}


def clients():
    """/api/clients: this unit (base) plus the remote unit's devices, as shared over UDP 5356."""
    me, rem = CFG["sys"]["hostname"], "halow-router-dd60"
    share = CFG["sys"].get("share_clients", True)
    units = [{"name": me, "ip": "192.168.1.57", "mac": "2A:84:85:9D:DD:C7", "parent": "", "gw": "192.168.1.1",
              "fw": FW, "self": True, "age_s": 0}]
    devices = [
        dev("78:72:64:ED:DD:60", "192.168.150.100", "halow", rem, me, -58, -91, "authorized", 1, kind="router",
            lease=2519, local=True),
        dev("DA:64:0C:CC:51:6F", "192.168.4.100", "wifi", "phone", me, -41, lease=2055, local=True),
        dev("3C:22:FB:10:7A:02", "192.168.4.101", "wifi", "laptop", me, -63, lease=611, local=True),
    ]
    if CFG.get("usb", {}).get("mode") == "lan":
        devices.append(dev(USB_HOST_MAC, "192.168.170.100", "usb", "usb-pc", me, state="associated", lease=95,
                           local=True))
    if share:
        units.append({"name": rem, "ip": "192.168.150.100", "mac": "78:72:64:ED:DD:60", "parent": me,
                      "gw": "192.168.150.1", "fw": FW, "self": False, "age_s": 4})
        devices += [
            dev("02:1A:7D:30:44:10", "192.168.120.100", "eth", "camera", rem, seen=6),
            dev("02:1A:7D:30:44:11", "192.168.120.20", "eth", "nas", rem, dhcp=False, seen=4),
            dev("5E:21:9A:0B:C3:77", "192.168.105.100", "wifi", "tablet", rem, -55, seen=4),
        ]
    return {"self": me, "share": share, "units": units, "devices": devices}


# the base-unit sample; {net} and {decide}: netBegin()'s uplink lines for the running config (log_text)
LOG = """12-01 21:18:28 HaLowRouter {fw} booting (reset: 1) {tag}
12-01 21:18:29 config: loaded (1275 bytes)
12-01 21:18:29 {net}
12-01 21:18:29 eth: W5500 probe VERSIONR=0x04 (ok)
12-01 21:18:29 eth: WAN DHCP client
{decide}12-01 21:18:30 halow: AP 'HaLowRouter' region US ch 28 bw 8 MHz -> ok
12-01 21:18:30 nat: NAPT enabled on halow LAN (192.168.150.1)
12-01 21:18:30 nat: NAPT enabled on wifi LAN (192.168.4.1)
12-01 21:18:30 wifi: AP DHCP server 192.168.4.100 - 192.168.4.199 (ok)
12-01 21:18:30 wifi: AP 'HaLowRouter-DDC4' ch 6, 192.168.4.1/255.255.255.0
12-01 21:18:30 dns: proxy listening on LAN addresses, port 53
12-01 21:18:30 clients: sharing the client list on udp/5356
12-01 21:18:30 web: admin UI on port 80
12-01 21:18:31 eth: link up 100 Mbps full
12-01 21:18:31 eth: got IP 192.168.1.57 gw 192.168.1.1
12-01 21:18:31 wan: up (192.168.1.57)
12-01 21:18:31 ntp: syncing with pool.ntp.org
12-01 21:18:31 halow: DHCP server 192.168.150.100 - 192.168.150.199
12-01 21:18:31 fw: tcp :8081 -> 192.168.150.100:80 listening
12-01 21:18:31 fw: tcp :8554 -> 192.168.150.100:554 listening
12-01 21:18:32 mdns: http://halow-router-ddc4.local/
12-01 21:18:49 wifi: AP client DA:64:0C:CC:51:6F joined
12-01 21:31:02 wifi: AP client 3C:22:FB:10:7A:02 joined
"""


def merge(dst, src):
    for k, v in src.items():
        if isinstance(v, dict) and isinstance(dst.get(k), dict):
            merge(dst[k], v)
        else:
            dst[k] = copy.deepcopy(v)


def uplinks(c):
    """The configured uplinks in wan.order (configUplinks): every interface in a client role."""
    roles = {"eth": ("wan",), "wifi": ("sta", "apsta"), "halow": ("sta", "mesh_point")}
    return [w for w in c["wan"]["order"] if c[w]["mode"] in roles[w]]


# Several uplinks (netmgr.cpp, uplinks.cpp). Runtime state, RAM only as on a unit: the "Use now" choice,
# its switches, mock faults and whether the --multiwan drill runs.
MW = {"pin": "", "fault": {}, "drill": True, "switches": 0, "last": None}
UL_LEASE = {"eth": "192.168.1.57", "halow": "192.168.150.101", "wifi": "192.168.1.64"}   # by DHCP: /24, gw = DNS = .1
UL_RTT = {"eth": (2, 21), "halow": (14, 61), "wifi": (4, 27)}   # probe round trips in ms: gateway, internet
UL_LABEL = {"eth": "Ethernet", "wifi": "Wi-Fi client", "halow": "HaLow client"}   # wanIfLabel
WIFI_CH = {"HomeWiFi": 6, "Neighbour-5G": 11, "CoffeeShop": 1}   # the 2.4 GHz scan sample: SSID -> channel
TIER = {"healthy": 3, "checking": 2, "failed": 1}
ZERO3 = ("0.0.0.0",) * 3


def drill(probe):
    """--multiwan: HaLow loses the internet every other 90 s and the engine fails over to Wi-Fi, then back
    once HaLow has been healthy for wan.failback_s. Returns the HaLow fault, whether Wi-Fi carries the
    traffic, the failback countdown, the switches so far and the last one."""
    n, pt = divmod(time.time() - T0, 90)
    n, fb, up0 = int(n), CFG["wan"]["failback_s"], int(T0 - START)
    holds = 0 < fb < 90   # the failback happens inside a healthy phase; else Wi-Fi keeps the traffic
    to_wifi = {"from": "halow", "to": "wifi", "at_s": up0 + (90 * (n - 1 + n % 2) if holds else 90),
               "reason": f"halow failed: {'internet' if probe else 'gateway'} probe {CFG['wan']['fail_n']}x"}
    if n == 0:
        return {}, False, None, 0, None
    if n % 2:
        return {"halow": "inet" if probe else "gw"}, True, None, n if holds else 1, to_wifi
    if not holds:
        return {}, True, None, 1, to_wifi
    if pt < fb:
        return {}, True, math.ceil(fb - pt), n - 1, to_wifi
    return {}, False, None, n, {"from": "wifi", "to": "halow", "reason": f"failback: halow healthy for {fb} s",
                                "at_s": up0 + 90 * n + fb}


def uplink_model():
    """The uplinks as the firmware sees them: configured (wan.order), present (the interface started),
    their states and the active one."""
    c, w = CFG, CFG["wan"]
    ul = uplinks(c)
    has = {"eth": caps()["eth"] and not NO_ETH, "wifi": caps()["wifi"], "halow": True}
    present = [x for x in ul if has[x]]
    multi = caps()["max_uplinks"] > 1 and len(present) >= 2
    probe = w["inet_probe"] == "on" or w["inet_probe"] == "auto" and len(ul) >= 2   # configInetProbeOn
    dr = drill(probe) if MULTIWAN and MW["drill"] and multi and "halow" in present and "wifi" in present else None
    fault = dr[0] if dr else MW["fault"]
    wi = c["wifi"]
    ch = WIFI_CH.get(wi["sta_ssid"])
    # netWifiStaReason(): the client looks for its network on the AP's channel only in AP + client mode
    reason = "" if ch and (wi["mode"] != "apsta" or ch == wi["ap_channel"]) else \
        f"not found on channel {wi['ap_channel']}" if wi["mode"] == "apsta" else "not found"
    st, linked = {}, {}
    for x in ul:
        linked[x] = x in present and fault.get(x) != "link" and not (x == "wifi" and reason)
        st[x] = "absent" if x not in present else "down" if not linked[x] else \
            "failed" if multi and (fault.get(x) == "gw" or fault.get(x) == "inet" and probe) else "healthy"
    cold = multi and w["wifi_standby"] == "cold" and "wifi" in present and present[0] != "wifi"
    if cold and any(st[x] == "healthy" for x in ul[:ul.index("wifi")]):
        st["wifi"], linked["wifi"] = "cold", False   # parked while an uplink ahead of it works
    if MW["pin"] and TIER.get(st.get(MW["pin"]), 0) < 2:
        MW["pin"] = ""   # an unusable choice is dropped, as the engine does
    if not multi:
        act = present[0] if present else ul[0] if ul else "none"
    elif MW["pin"]:
        act = MW["pin"]
    elif dr and dr[1] and st["wifi"] == "healthy":
        act = "wifi"
    else:
        act = max(present, key=lambda x: (TIER.get(st[x], 0), -ul.index(x)))   # the best, the earlier on a tie
    return {"ul": ul, "present": present, "multi": multi, "probe": probe, "fault": fault, "st": st,
            "linked": linked, "reason": reason, "cold": cold, "act": act, "drill": dr}


def uplinks_status(s):
    """wan, uplinks, routing, halow.wd and sys.last_restart as netStatusJson() reports them, and the
    interface blocks' uplink addresses."""
    m, w, up = uplink_model(), CFG["wan"], int(time.time() - START)
    st, act, dr = m["st"], m["act"], m["drill"]

    def addr(x):   # the netif's address: static as configured, else the lease while linked
        a = w["ifs"][x]
        if x not in m["present"] or a["dhcp"] and not m["linked"][x]:
            return ZERO3
        if not a["dhcp"]:
            return a["ip"], a["mask"], a["gw"]
        return UL_LEASE[x], "255.255.255.0", UL_LEASE[x].rsplit(".", 1)[0] + ".1"

    def dns(x, i):   # netUpstreamDnsFor(): override, static, the lease's one server, fallback
        k = f"dns{i + 1}"
        a = w["ifs"].get(x, {"dhcp": True})
        if CFG["sys"][k] != "0.0.0.0":
            return CFG["sys"][k]
        if not a["dhcp"] and a[k] != "0.0.0.0":
            return a[k]
        if a["dhcp"] and i == 0 and m["linked"].get(x):
            return addr(x)[2]
        return "8.8.8.8" if i else "1.1.1.1"

    for x in m["ul"]:   # the interface blocks show the uplink's own address
        ip = addr(x)[0]
        if x == "eth" and s["eth"]["present"]:
            s["eth"]["ip"] = ip
        if x == "halow" and s["halow"]["started"]:
            s["halow"].update({"connected": m["linked"][x], "ip": ip})
        if x == "wifi":
            wi = CFG["wifi"]
            s["wifi"].update({"mode": wi["mode"], "sta_ssid": wi["sta_ssid"], "sta_connected": m["linked"][x]})
            if m["linked"][x]:
                s["wifi"].update({"sta_rssi": -52, "sta_bssid": "CE:F5:74:95:F2:BB", "sta_channel": WIFI_CH[wi["sta_ssid"]],
                                  "sta_ip": ip})
    a = w["ifs"].get(act, w)
    ip, mask, gw = addr(act) if act != "none" else ZERO3
    wan_up = act != "none" and m["linked"][act]
    s["wan"] = {"iface": act, "up": wan_up, "proto": "dhcp" if a["dhcp"] else "static", "ip": ip, "mask": mask,
                "gw": gw, "dns1": dns(act, 0), "dns2": dns(act, 1), "down_s": 0 if wan_up or act == "none" else up,
                "multi": m["multi"], "default_if": act if wan_up else "none"}
    fb_in = dr[2] if dr else None
    if m["multi"]:
        sw, last = (dr[3], dr[4]) if dr else (0, None)
        if MW["last"] and (not last or MW["last"]["at_s"] >= last["at_s"]):
            last = MW["last"]
        s["wan"].update({"primary": m["present"][0],
                         "health": {"healthy": "ok", "checking": "checking", "failed": "failed"}.get(st[act], "down"),
                         "pinned": MW["pin"], "inet_probe": m["probe"], "switches": sw + MW["switches"],
                         "last_switch": last, "failback_in_s": fb_in})

    ups = []
    for i, x in enumerate(m["ul"]):
        if not m["multi"] and x != act and st[x] != "absent":
            continue   # one uplink in use: the others are not routed
        ip, mask, gw = addr(x)
        e = {"iface": x, "prio": i + 1, "active": x == act, "state": st[x], "link": m["linked"][x],
             "proto": "dhcp" if w["ifs"][x]["dhcp"] else "static", "ip": ip, "mask": mask, "gw": gw}
        if not m["multi"]:
            e.update({"dns1": dns(x, 0) if x == act else "0.0.0.0", "dns2": dns(x, 1) if x == act else "0.0.0.0",
                      "gw_ok": None, "gw_rtt_ms": None, "inet_ok": None, "inet_rtt_ms": None})
            ups.append(e)
            continue
        probing, f, failed = st[x] in ("checking", "healthy", "failed"), m["fault"].get(x, "none"), st[x] == "failed"
        gw_ok, inet_ok = f != "gw", f not in ("gw", "inet")
        since = int((time.time() - T0) % 90) if dr and x == "halow" and dr[4] else up
        sent = up // w["probe_s"] if probing else 0
        e.update({"dns1": dns(x, 0), "dns2": dns(x, 1),
                  "gw_ok": gw_ok if probing else None, "gw_rtt_ms": UL_RTT[x][0] if probing and gw_ok else None,
                  "inet_ok": inet_ok if probing and m["probe"] else None,
                  "inet_rtt_ms": UL_RTT[x][1] if probing and m["probe"] and inet_ok else None,
                  "fails": w["fail_n"] if failed else 0, "oks": w["ok_n"] if st[x] == "healthy" else 0,
                  "since_s": since, "healthy_s": since if st[x] == "healthy" else None,
                  "failback_in_s": fb_in if x == "halow" else None,
                  "probes_sent": sent, "probes_ok": sent - (w["fail_n"] if failed else 0),
                  "standby": "cold" if x == "wifi" and m["cold"] else "hot",
                  "reason": m["reason"] if x == "wifi" and st[x] == "down" else "", "fault": f,
                  "fault_left_s": 0, "fault_set_s": 0, "fault_drops": 0, "overlap": "", "same_subnet": False})
        ups.append(e)
    if m["multi"]:   # allowed, but then two uplinks claim the same on-link subnet
        def net(e):
            return e["mask"], [int(a) & int(b) for a, b in zip(e["ip"].split("."), e["mask"].split("."))]
        for e in ups:
            e["same_subnet"] = e["ip"] != "0.0.0.0" and any(o is not e and o["ip"] != "0.0.0.0" and net(o) == net(e)
                                                           for o in ups)
    s["uplinks"] = ups
    s["routing"] = {"multi": m["multi"], "wraps": True, "present": m["present"], "default_blocked": 0,
                    "default_foreign": 0, "dns_global": [s["wan"]["dns1"], s["wan"]["dns2"]], "dns_foreign": 0,
                    "dns_recorded": sum(1 for x in m["present"] if w["ifs"][x]["dhcp"] and m["linked"][x]) if m["multi"] else 0,
                    "dns_blocked": 0, "cb_fail": 0, "eth_parked": False, "eth_reparks": 0}
    if "halow" in m["ul"]:
        s["halow"]["wd"] = {"fails": 0, "reassoc_tried": False, "reassocs": 0, "stuck_s": 0, "restarts": 0,
                            "gave_up": False, "reboot_in_s": None}
    s["sys"]["last_restart"] = {"cause": s["sys"]["reset_reason"], "uptime_s": None}


def use_uplink(iface):
    """POST /api/uplink/use (webui.cpp, uplinksUse): (HTTP status, reply)."""
    i = iface.lower()
    if i != "auto" and i not in UL_ORDER:
        return 400, {"ok": False, "error": f"unknown interface '{iface}' (eth, halow, wifi or auto)"}
    if caps()["max_uplinks"] == 1:
        return 409, {"ok": False, "error": "not available on this firmware (one uplink only)"}
    m = uplink_model()
    if not m["multi"]:
        return 409, {"ok": False, "error": "only one of the configured uplinks started" if len(m["ul"]) >= 2
                     else "only one uplink is configured"}
    if i != "auto" and i not in m["ul"]:
        return 409, {"ok": False, "error": f"{i} is not a configured uplink"}
    if i != "auto" and TIER.get(m["st"][i], 0) < 2:
        return 409, {"ok": False, "error": f"{i} is not usable now (state {m['st'][i]})"}
    MW["pin"] = "" if i == "auto" else i
    if i not in ("auto", m["act"]):
        MW["switches"] += 1
        MW["last"] = {"from": m["act"], "to": i, "reason": "manual", "at_s": int(time.time() - START)}
    return 200, {"ok": True, "active": m["act"] if i == "auto" else i}


def log_text():
    """/api/log: the sample with netBegin()'s uplink lines for the running config."""
    m, c, ts = uplink_model(), CFG, "12-01 21:18:29 "
    net = "net: uplinks={} eth={} wifi={} halow={} usb={}".format(
        ">".join(m["ul"]) or "none", c["eth"]["mode"], c["wifi"]["mode"], c["halow"]["mode"], c["usb"]["mode"])
    decide, p, w = [], m["present"], c["wan"]
    if m["multi"]:
        backup = "" if "wifi" not in p or p[0] == "wifi" else ", Wi-Fi backup " + ("cold" if m["cold"] else "hot")
        decide.append(f"net: uplinks={'>'.join(p)} ({len(p)} present, internet probe {'on' if m['probe'] else 'off'}, "
                      f"failback {str(w['failback_s']) + ' s' if w['failback_s'] else 'off'}{backup})")
    for x in m["ul"]:
        if x not in p and len(m["ul"]) >= 2:
            decide.append(f"uplinks: {UL_LABEL[x]} is set as an uplink but its interface did not start; " +
                          (f"running on {p[0]} only" if len(p) == 1 else "ignored"))
    if not m["multi"]:
        decide.append(f"net: WAN={m['act']}")
    return LOG.format(fw=FW, tag=f"HLRBOARD={BOARD};HLRHALOW={BACKEND};", net=net,
                      decide="".join(ts + d + "\n" for d in decide))


def apply_config(body):
    """POST /api/config: the body merged onto the running config, the firmware's legacy-key
    precedence (configParse) and its uplink-count rules. Returns the error text, or "" when saved."""
    new = copy.deepcopy(CFG)
    merge(new, body)
    w, given = new["wan"], body.get("wan") if isinstance(body.get("wan"), dict) else {}
    w["order"] += [x for x in UL_ORDER if x not in w["order"]]
    ifs_given = given.get("ifs") if isinstance(given.get("ifs"), dict) else {}
    legacy_given = any(k in given for k in UL_KEYS)
    ul, old = uplinks(new), uplinks(CFG)
    p = ul[0] if ul else None
    if p and p not in ifs_given:
        if legacy_given:   # old tools: the legacy keys address the primary
            w["ifs"][p] = {k: w[k] for k in UL_KEYS}
        elif p != (old[0] if old else None) and len(old) <= 1 and len(ul) == 1:   # a single WAN moved to another interface
            w["ifs"][p] = {k: CFG["wan"][k] for k in UL_KEYS}
    elif p and legacy_given:
        # both given (a whole document): the legacy keys copy ifs[primary]. Against the running config,
        # a changed copy beside an unchanged ifs[primary] is the primary's new block; a single WAN moved
        # with neither copy changed takes the old WAN's block along (the 1.2.0 page, a read-modify-write
        # script); with both changed, each field comes from where it changed, and one changed
        # differently in both is refused.
        leg, was = {k: w[k] for k in UL_KEYS}, {k: CFG["wan"][k] for k in UL_KEYS}
        u, uw = w["ifs"][p], CFG["wan"]["ifs"][p]
        if (p != (old[0] if old else None) and len(old) <= 1 and len(ul) == 1 and leg == was
                and all(u[k] == uw[k] for k in UL_KEYS)):
            w["ifs"][p] = dict(was)   # the one WAN moved, neither copy changed
        elif leg != was and all(u[k] == uw[k] for k in UL_KEYS):
            w["ifs"][p] = leg   # only the copy changed
        elif leg != was:   # both changed
            for k in UL_KEYS:
                if leg[k] in (was[k], u[k]):
                    continue
                if u[k] != uw[k]:
                    return (f"wan.{k} and wan.ifs.{p}.{k} disagree (the top-level wan keys are a copy of the primary "
                            "uplink's): change only one of them")
                u[k] = leg[k]
    if not p and legacy_given and not ifs_given:
        for x in UL_ORDER:
            w["ifs"][x] = {k: w[k] for k in UL_KEYS}
    if p:
        w.update(w["ifs"][p])
    mx = caps()["max_uplinks"]
    if len(ul) > mx:
        return ("Only one interface can be the WAN (uplink): Ethernet WAN, Wi-Fi client, or HaLow client/mesh point"
                if mx == 1 else f"At most {mx} uplinks")
    if len(ul) > 1 and not new["sys"]["dns_proxy"]:
        return ("Several uplinks need the DNS proxy (sys.dns_proxy): LAN devices must ask the router, because the "
                "upstream DNS changes with the active uplink")
    CFG.clear()
    CFG.update(new)
    return ""


class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def _send(self, body, ctype, code=200):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _json(self, obj, code=200):
        self._send(json.dumps(obj).encode(), "application/json", code)

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = urllib.parse.parse_qs(u.query)
        if u.path == "/":
            self._send((ROOT / "web" / "index.html").read_bytes(), "text/html")
        elif u.path == "/api/status":
            self._json(status())
        elif u.path == "/api/clients":
            self._json(clients())
        elif u.path == "/api/config":
            self._json(CFG)
        elif u.path == "/api/channels":
            self._json({"channels": channels(q.get("region", ["US"])[0])})
        elif u.path == "/api/scan/halow":
            time.sleep(1)
            self._json({"results": [
                {"ssid": "HaLowRouter", "bssid": "7A:72:64:ED:DD:C4", "rssi": -58, "noise": -91, "channel": 28,
                 "bw": 8, "security": "SAE"},
                {"ssid": "farm-gateway", "bssid": "0C:BF:74:12:34:56", "rssi": -84, "noise": -92, "channel": 44,
                 "bw": 8, "security": "SAE"}]})
        elif u.path == "/api/scan/wifi":
            time.sleep(1)
            self._json({"results": [
                {"ssid": "HomeWiFi", "bssid": "CE:F5:74:95:F2:BB", "rssi": -52, "channel": 6, "open": False},
                {"ssid": "Neighbour-5G", "bssid": "A0:11:22:33:44:55", "rssi": -80, "channel": 11, "open": False},
                {"ssid": "CoffeeShop", "bssid": "B0:11:22:33:44:66", "rssi": -86, "channel": 1, "open": True}]})
        elif u.path == "/api/ping":
            host = q.get("host", ["?"])[0]
            ip = host if re.fullmatch(r"[0-9.]+", host) else "142.250.75.14"
            self._json({"ok": True, "ip": ip, "sent": 4, "recv": 4, "min": 18, "avg": 23, "max": 31})
        elif u.path == "/api/log":
            self._send(log_text().encode(), "text/plain")
        else:
            self.send_error(404)

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n)
        u = urllib.parse.urlparse(self.path)
        q = urllib.parse.parse_qs(u.query)
        if u.path == "/api/config":
            try:
                err = apply_config(json.loads(body or b"{}"))
            except ValueError as e:
                return self._json({"ok": False, "error": f"bad JSON: {e}"}, 400)
            if err:
                return self._json({"ok": False, "error": err}, 400)
            MW["pin"] = ""   # a unit restarts to apply
            self._json({"ok": True, "msg": "saved", "reboot": False})
        elif u.path == "/api/uplink/use":
            code, reply = use_uplink(q.get("iface", [""])[0])
            self._json(reply, code)
        elif u.path == "/api/mock/fault":   # mock only: what the serial `uplink fault <if> <mode>` does on a unit
            iface, mode = q.get("iface", [""])[0], q.get("mode", ["none"])[0]
            if iface not in UL_ORDER or mode not in ("none", "link", "gw", "inet"):
                return self._json({"ok": False, "error": "iface eth, halow or wifi; mode none, link, gw or inet"}, 400)
            MW["drill"] = False
            if mode == "none":
                MW["fault"].pop(iface, None)
            else:
                MW["fault"][iface] = mode
            self._json({"ok": True, "fault": MW["fault"]})
        else:
            if u.path == "/api/reboot":
                MW["pin"] = ""
            self._json({"ok": True, "msg": "ok", "reboot": False})


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--board", choices=sorted(CAPS), default="rc32")
    ap.add_argument("--backend", choices=["heltec", "morse"], default="heltec",
                    help="HaLow backend of an rc32 (the XIAO always runs morse)")
    ap.add_argument("--multiwan", action="store_true", help="remote unit with a Wi-Fi backup uplink (rc32, heltec)")
    ap.add_argument("--no-eth", action="store_true", help="the Ethernet chip does not answer")
    a = ap.parse_args()
    BOARD = a.board
    BACKEND = "morse" if BOARD == "xiao" else a.backend
    MULTIWAN, NO_ETH = a.multiwan, a.no_eth
    if MULTIWAN and BACKEND != "heltec":
        ap.error("--multiwan needs an rc32 with the heltec backend (the others run one uplink)")
    if BOARD == "xiao":
        xiao_config()
    elif BACKEND == "morse":   # no HaLow AP on this backend: a HaLow client, Ethernet as a LAN
        CFG["halow"]["mode"] = "sta"
        CFG["eth"]["mode"] = "lan"
        CFG["port_forwards"] = []
    elif MULTIWAN:   # Quick Setup "Remote with Wi-Fi backup", the backup on HomeWiFi (channel 6)
        # --no-eth: Ethernet stays an uplink, one whose chip is missing
        CFG["eth"].update({"mode": "wan" if NO_ETH else "lan", "lan": lan(120)})
        CFG["wifi"].update({"mode": "apsta", "ap_channel": 6, "sta_ssid": "HomeWiFi", "sta_pass": "homewifi-pass",
                            "lan": {**lan(105), "dhcp_end": "192.168.105.150"}})
        CFG["halow"]["mode"] = "sta"
        CFG["sys"]["dns_proxy"] = True
        CFG["port_forwards"] = []
    print(f"mock UI on http://localhost:{a.port}/")
    http.server.ThreadingHTTPServer(("127.0.0.1", a.port), H).serve_forever()
