#!/usr/bin/env python3
"""Serve web/index.html with a fake JSON API so the UI can be developed (and screenshotted) on a PC.
Not yet modelled from 1.8.0: the TFT display (caps.display, display config, /api/display*), eth.speed,
and the status objects ipfrag, udpnat, traffic and cpu; the GitHub Pages demo (docs/demo) has them.
From 1.9.0 (signed management, docs/MGMT.md): the masked secrets (*_set, halow.open, wifi.ap_open, "" keeps
a secret), rev, sys.caps.mgmt, sys.mgmt, sys.config_pending with /api/config/confirm and /api/config/revert,
/api/mgmt/arm, /api/mgmt/unpair and /api/mgmt/tunnel/close (1.10); not the signatures themselves.

    python firmware/tools/mock_server.py            ->  http://localhost:8080/
    python firmware/tools/mock_server.py --port 9000
    python firmware/tools/mock_server.py --board xiao   ->  XIAO ESP32S3 + HaLow module (Morse backend)
    python firmware/tools/mock_server.py --backend morse  ->  RC32 with the Morse HaLow backend
    python firmware/tools/mock_server.py --multiwan     ->  remote unit with a Wi-Fi backup uplink
    python firmware/tools/mock_server.py --no-eth       ->  no Ethernet chip on the board
    python firmware/tools/mock_server.py --multibase    ->  remote unit that moves between two BASEs
    python firmware/tools/mock_server.py --bignet       ->  several routers and devices in /api/clients
    python firmware/tools/mock_server.py --mesh gw      ->  numbered mesh gateway 1 of several
    python firmware/tools/mock_server.py --mesh point   ->  mesh point that follows several gateways
    python firmware/tools/mock_server.py --usb-wan      ->  RC32 whose uplink is a phone on its USB port (SegAP)
    python firmware/tools/mock_server.py --mgmt         ->  paired with a management server, a change waiting
                                                            for its confirm (the "Keep these settings?" banner)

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

--multibase describes a HaLow client that lists two BASEs of the sample network, House (ch 28) and
Barn (ch 44, a second AP with the same SSID, also in the scans), with Ethernet as a LAN (any board;
it combines with --multiwan). Every 120 s the BASE in use stops answering its gateway and the
selector moves to the other one (failback off). "Use", "Next BASE" and "Automatic" (POST
/api/halow/switch) answer as on a unit and end that drill; POST /api/mock/base?paused=<crash_guard|
flap|none> (mock only) pauses the selector as its crash guard or flap limiter would. HaLow scans of a
client run in the background (GET /api/scan/halow?async=1[&start=1], about 6 s). At startup the mock
checks that its halow.base has every path of tests/halow_base_keys.json (the keys the UI reads).

--bignet makes /api/clients a larger network for the Clients & Leases map and table: besides the
remote unit, a XIAO adapter (HaLow station of this unit, a laptop on its USB network) and a HaLow
sensor, and behind the remote unit's Ethernet LAN a third router (halow-router-a1b2) with Wi-Fi
devices, plus a few more end devices (and one with a hostname that is not a DNS label).

--mesh gw describes gateway 1 of several on one HaLow mesh (Ethernet WAN, HaLow LAN filled for
number 1: .1, pool .100-.124, DNS proxy on). It hears gateway 2 (internet) and gateway 3 (no
internet); its DHCP filter counters tick and its one uplink is probed (wan.probe_only). --mesh point
describes a mesh point (Ethernet LAN + Wi-Fi AP) that follows the gateways: 1 (selected, it leased
from it), 2 (standby) and 3 (not heard for 55 s, stale); wan.gw and the DNS follow the selection.
"Use" / "Auto" (POST /api/mesh/use?gw=<1-4|auto>) answer as on a unit. --mesh-conflict adds a
conflict: gateway 3 announces number 1.

--usb-wan describes an RC32 (Heltec backend) set up by SegAP with "Phone is the router": usb.mode
"wan" with the static uplink address 10.48.1.2/24 via the phone at 10.48.1.1, Ethernet off (no hat),
so the USB host is its one uplink. With --multiwan the USB uplink is added after HaLow and Wi-Fi.
GET /api/config leaves an unused USB uplink out of wan.order / wan.ifs, as the firmware does
(downgrade safety), so the UI's own fill-in is exercised in every world.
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
MULTIBASE = False   # --multibase
BIGNET = False   # --bignet
MESH = None   # --mesh: "gw" or "point"
MESH_CONFLICT = False   # --mesh-conflict
USB_WAN = False   # --usb-wan
ADMIN_PASS = ["admin"]   # the running admin password (GET /api/config hides it): the factory one until changed
FW = "1.11.0"
MGMT_WORLD = False   # --mgmt
# signed management (mgmt.cpp): paired or not, and a change waiting for its confirm (cfgsafe.cpp)
MGMT = {"paired": False, "kid": None, "auth_fail": 0, "armed": 0.0, "pending": None, "rev": "3f9a1c0d5b7e2a64"}
BOOT_ID = "5eedb007"   # sys.boot (1.10)
# sys.mgmt.tunnel (1.10, tunnel.cpp): none open (--mgmt: one lease from an agent on the USB link, one connection open)
TUNNEL_STATUS = {"leases": 0, "conns": 0, "refused": 0, "bytes_in": 0, "bytes_out": 0, "opened": 0, "port": 0, "list": []}
SECRETS = [("wifi", "ap_pass", "ap_open"), ("wifi", "sta_pass", "sta_open"), ("halow", "pass", "open")]   # + lora.link.key

# sys.caps per board (what /api/status reports; the UI hides what the board cannot do)
CAPS = {
    "rc32": {"halow_modes": ["off", "ap", "sta", "mesh_gw", "mesh_point"], "regions": None, "wifi": True,
             "eth": True, "halow_scan": True, "max_uplinks": 4, "halow_bases": 4, "halow_scan_async": True,
             "mesh_gw_max": 4, "lora": True, "lora_chip": "LR2021", "gps": True, "usb_modes": ["off", "lan", "wan"],
             "gps_set": True, "lan_isolate": True, "wifi_blocked": True,
             "mgmt": {"api": 1, "sign": True, "enc": True, "confirm": True, "check": True, "rev": True, "mask": True,
                      "fw_verify": True, "tunnel": True, "ota": True}},
    "xiao": {"halow_modes": ["off", "sta"], "regions": ["US", "CA", "AU"], "wifi": False, "eth": False,
             "halow_scan": True, "max_uplinks": 1, "halow_bases": 4, "halow_scan_async": True, "mesh_gw_max": 0,
             "lora": True, "lora_chip": "SX1262", "gps": True, "usb_modes": ["off", "lan"],
             "gps_set": True, "lan_isolate": True, "wifi_blocked": False,
             "mgmt": {"api": 1, "sign": True, "enc": True, "confirm": True, "check": True, "rev": True, "mask": True,
                      "fw_verify": True, "tunnel": True, "ota": True}},
}


def caps():
    """sys.caps of this board and HaLow backend: the Morse backend is a station only, with one uplink and no
    USB uplink (configUsbModeAllowed)."""
    c = dict(CAPS[BOARD])
    if BACKEND == "morse":
        c.update({"halow_modes": ["off", "sta"], "max_uplinks": 1, "mesh_gw_max": 0, "usb_modes": ["off", "lan"]})
    return c


def lan(net, nat=True):
    return {"ip": f"192.168.{net}.1", "mask": "255.255.255.0", "dhcp": True, "dhcp_start": f"192.168.{net}.100",
            "dhcp_end": f"192.168.{net}.199", "lease_min": 120, "nat": nat, "isolate": False}


# the sample units' factory MACs (ESP_MAC_WIFI_STA, as docs/demo/hlr-status.js)
SAMPLE_MAC = {"rc32": "2A:84:85:9D:DD:C4", "xiao": "2A:84:85:6A:5E:10"}


def usb_default_third(mac):
    """N of a unit's default USB LAN 192.168.N.0/24 (config.cpp configUsbThirdForMac): 170 + FNV-1a 32
    of the 6 MAC bytes % 80, with 178 (the Fritz!Box LAN) moved to 179."""
    h = 0x811C9DC5
    for b in bytes.fromhex(mac.replace(":", "")):
        h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    n = 170 + h % 80
    return 179 if n == 178 else n


def usb_lan_default():
    return f"192.168.{usb_default_third(SAMPLE_MAC[BOARD])}.1"


UL_ORDER = ["eth", "halow", "wifi", "usb"]   # the default wan.order
UL_KEYS = ("dhcp", "ip", "mask", "gw", "dns1", "dns2")   # one uplink's addressing
WAN_ADDR = {"dhcp": True, "ip": "192.168.1.2", "mask": "255.255.255.0", "gw": "192.168.1.1", "dns1": "1.1.1.1",
            "dns2": "8.8.8.8"}


CFG = {
    "sys": {"hostname": "halow-router-ddc4", "admin_user": "admin", "admin_pass": "", "ntp": "pool.ntp.org",
            "tz": "UTC0", "remote_admin": False, "dns_proxy": True, "dns1": "0.0.0.0", "dns2": "0.0.0.0",
            "wan_watchdog_min": 0, "mdns": True, "share_clients": True, "auto_update": False, "update_hour": 4,
            "mgmt_parent_pair": True, "remote_admin_from": []},
    # the legacy keys mirror the primary uplink's block in "ifs"
    "wan": {**WAN_ADDR, "order": list(UL_ORDER), "ifs": {k: dict(WAN_ADDR) for k in ("eth", "wifi", "halow", "usb")},
            "inet_probe": "auto", "probe": ["1.1.1.1", "8.8.8.8"], "probe_s": 5, "fail_n": 3, "ok_n": 3,
            "failback_s": 60, "wifi_standby": "hot"},
    "eth": {"mode": "wan", "chip": "auto", "lan": lan(110),
            "pins": {"cs": 42, "sck": 41, "mosi": 40, "miso": 38, "rst": 39, "int": 4}, "spi_mhz": 20},
    "wifi": {"mode": "ap", "ap_ssid": "HaLowRouter-DDC4", "ap_pass": "halowsetup", "ap_channel": 6,
             "ap_hidden": False, "ap_max_clients": 8, "lan": lan(4), "sta_ssid": "", "sta_pass": "",
             "tx_power_qdbm": 0, "blocked": []},
    "halow": {"mode": "ap", "region": "US", "ssid": "HaLowRouter", "pass": "halowrouter", "channel": 28, "bw": 8,
              "max_stas": 8, "tx_power_dbm": 0, "beacon_tu": 0, "dtim": 0, "ap_isolate": False, "lan": lan(150),
              "mesh_peers": ["", "", "", ""],
              # several BASEs (a HaLow client keeps to the BSSIDs it lists): none listed by default
              "bases": ["", "", "", ""], "base_names": ["", "", "", ""], "bases_only": False, "failback": False,
              "fail_s": 40,
              # several gateways on one mesh: the only gateway; a mesh point follows them when several announce
              "mesh_gw_id": 0, "mesh_prio": 5, "mesh_select": "auto", "mesh_failback_s": 60},
    # USB network adapter (CDC-NCM); set mode to "lan" to see the connected-host sample, "wan" (or --usb-wan)
    # for a phone as the uplink. wan_admin: the USB host itself may use the web UI in "wan" mode
    "usb": {"mode": "off", "offer_gateway": True, "lan": lan(usb_default_third(SAMPLE_MAC["rc32"])), "wan_admin": True},
    # optional LoRa module (RC32: LR2021, XIAO: SX1262): set enabled to see the detected-module sample of the chosen mode
    "lora": {"enabled": False, "mode": "ping", "freq_khz": 0, "tx_dbm": 14, "sf": 9, "bw_khz": 125, "cr": 5, "sync_word": 18,
             "spi_mhz": 8, "irq_dio": 11,
             "pins": {"nss": 5, "rst": 6, "busy": 16, "irq": 17, "sck": 41, "mosi": 40, "miso": 38, "rxen": -1},
             "link": {"modem": "auto", "flrc_kbps": 260, "key": "", "beacon_s": 10, "remote_cmds": True},
             "meshcore": {"freq_khz": 0, "bw_khz": 0, "sf": 0, "cr": 0, "bridge": True, "advert_h": 12, "name": ""}},
    # optional GPS receiver (gps.cpp): found on GPIO 44 at 9600 baud, a 3D fix at a made-up spot
    "gps": {"enabled": True, "pins": {"rx": 44, "tx": -1, "en": 45}, "en_high": True, "baud": 0, "set_clock": True},
    # battery monitor (battery.cpp): the RC32's VBAT divider on GPIO 7 (switched by GPIO 15); pin -1 = off
    "battery": {"pin": 7, "divider": 4.9, "ctrl_pin": 15, "ctrl_high": True},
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
# usb.mode "wan": the host-side MAC is the unit's BT MAC made locally administered (the phone names it usbN)
USB_WAN_HOST_MAC = "2A:84:85:9D:DD:C6"


def usb_status():
    mode = CFG.get("usb", {}).get("mode")
    if mode not in ("lan", "wan"):
        return {"mode": "off", "started": False, "mounted": False, "suspended": False, "link": False,
                "lan_default": usb_lan_default(),
                "rx_frames": 0, "tx_frames": 0, "rx_drops": 0, "tx_drops": 0, "stall_resets": 0}
    up = int(time.time() - START)
    st = {"mode": mode, "started": True, "mounted": True, "suspended": False, "link": True,
          "lan_default": usb_lan_default(),
          "mac": "2E:84:85:9D:DD:C4", "host_mac": USB_HOST_MAC if mode == "lan" else USB_WAN_HOST_MAC}
    if mode == "lan":
        st.update({"ip": CFG["usb"]["lan"]["ip"], "offer_gateway": CFG["usb"]["offer_gateway"]})
    else:   # the uplink's live address (uplinks_status fills it in), its protocol and the admin rule
        st.update({"ip": "0.0.0.0", "mask": "0.0.0.0", "gw": "0.0.0.0", "dhcp": CFG["wan"]["ifs"]["usb"]["dhcp"],
                   "wan_admin": CFG["usb"].get("wan_admin", True)})
    st.update({"rx_frames": 1200 + up, "tx_frames": 1500 + 2 * up, "rx_drops": 0, "tx_drops": 3, "stall_resets": 0})
    return st


def status():
    s = rc32_status()
    s["sys"].update({"board": BOARD, "halow_backend": BACKEND,
                     "image_tag": f"HLRBOARD={BOARD};HLRHALOW={BACKEND};", "caps": caps(),
                     # the factory STA MAC (the unit's identity) and whether the password is still "admin"
                     "mac": SAMPLE_MAC[BOARD], "default_pass": ADMIN_PASS[0] == "admin",
                     "halow_default_creds": CFG["halow"]["ssid"] == "HaLowRouter" or CFG["halow"]["pass"] == "halowrouter"})
    s["sys"].update(mgmt_status())
    s["wifi"]["radio_init"] = BOARD != "xiao"
    if BOARD == "xiao":
        xiao_status(s)
    elif BACKEND == "morse":
        morse_status(s)
    elif MULTIWAN or MULTIBASE or MESH == "point":
        remote_status(s)
    elif BIGNET:   # the extra stations and clients of /api/clients on this unit's HaLow AP and Wi-Fi AP
        s["halow"]["clients"] += [
            {"mac": "7A:72:64:ED:3F:10", "aid": 2, "state": "authorized", "rssi": -66, "noise": -92, "bw": 8,
             "last_seen_ms": 120, "host": "halow-xiao-3f10"},
            {"mac": "7A:72:64:ED:51:0E", "aid": 3, "state": "authorized", "rssi": -74, "noise": -92, "bw": 8,
             "last_seen_ms": 900, "host": "soil-sensor"}]
        s["wifi"]["clients"].append({"mac": "3C:22:FB:10:7A:09", "rssi": -70, "host": "Living Room TV"})
        s["leases"] += [
            {"iface": "halow", "mac": "7A:72:64:ED:3F:10", "ip": "192.168.150.101", "age_s": 1280, "host": "halow-xiao-3f10"},
            {"iface": "halow", "mac": "7A:72:64:ED:51:0E", "ip": "192.168.150.102", "age_s": 402, "host": "soil-sensor"},
            {"iface": "wifi", "mac": "3C:22:FB:10:7A:09", "ip": "192.168.4.102", "age_s": 1500, "host": "Living Room TV"}]
    hr = s["halow"].get("relay")
    if hr and hr["on"]:   # the relay serves every authorized station (the --bignet ones too)
        hr["stas"] = sum(1 for c in s["halow"].get("clients", []) if c.get("state") == "authorized")
        hr["ucast"] = 0 if hr["stas"] < 2 else 40 + s["sys"]["uptime"] // 5
    if NO_ETH or CFG["eth"]["mode"] == "off":   # the driver is not started for "off" either
        s["eth"] = {"mode": CFG["eth"]["mode"], "present": False, "chip": "", "link_detect": True, "link": False}
    uplinks_status(s)
    base_status(s)
    mesh_status(s)
    lora_status(s)
    gps_status(s)
    for x in s["lans"]:
        x["isolate"] = CFG[x["iface"]]["lan"].get("isolate", False)
    b = CFG.get("battery", {})
    on = b.get("pin", -1) >= 0
    s["battery"] = {"enabled": on, "pin": b.get("pin", -1), "divider": b.get("divider", 2), "ctrl_pin": b.get("ctrl_pin", -1),
                    "state": "ok" if on else "off",
                    "voltage": 3.95 if on else None, "percent": 74 if on else None}
    return s


GPS_HOST = {}   # the position from the host, in RAM only
GPS_HOST_KEYS = {"lat": (-90, 90, None), "lon": (-180, 180, None), "alt_m": (-1000, 100000, None), "acc_m": (0, 1000000, None),
                 "age_s": (0, 31536000, 0), "ttl_s": (1, 86400, 120)}


def gps_host_set(o):
    """POST /api/gps/position (gps.cpp hostSet): "" or the error."""
    if not isinstance(o, dict):
        return 'send {"lat":..,"lon":..} or {"clear":true}'
    if o.get("clear") is True:
        GPS_HOST.clear()
        return ""
    pos = {"at": time.time(), "src": o.get("src", "host")}
    for k, (lo, hi, dflt) in GPS_HOST_KEYS.items():
        v = o.get(k)
        if v is None and k not in ("lat", "lon"):
            pos[k] = dflt
        elif isinstance(v, bool) or not isinstance(v, (int, float)) or not lo <= v <= hi:
            return f"{k} must be a number between {lo} and {hi}"
        else:
            pos[k] = int(v) if k.endswith("_s") else v
    if not isinstance(pos["src"], str):
        return "src must be a text"
    pos["src"] = pos["src"][:15]
    GPS_HOST["pos"] = pos
    return ""


def gps_status(s):
    """status.gps as gps.cpp reports it: off, or the sample receiver with a 3D fix (Golden Gate Park, made up)."""
    g = CFG.get("gps", {})
    on = bool(g.get("enabled"))
    rx = g.get("pins", {}).get("rx", -1)
    st = {"enabled": on, "state": "running" if on else "off", "detected": on, "auto_pins": rx < 0,
          "rx_pin": (rx if rx >= 0 else 44) if on else rx, "tx_pin": g.get("pins", {}).get("tx", -1) if rx >= 0 else -1,
          "baud": (g.get("baud") or 9600) if on else g.get("baud", 0), "fix": on, "fix_type": "3d" if on else "none",
          "quality": 1 if on else 0}
    if on:
        st.update({"lat": 37.7694, "lon": -122.4862, "alt_m": 64.0, "speed_kmh": 0.0, "course_deg": None, "fix_age_s": 0,
                   "hdop": 0.9, "sats_used": 9, "sats_view": 15, "utc": int(time.time()), "antenna": "ok"})
    else:
        st.update({k: None for k in ("lat", "lon", "alt_m", "speed_kmh", "course_deg", "fix_age_s", "hdop", "utc", "antenna")})
        st.update({"sats_used": 0, "sats_view": 0})
    st.update({"set_clock": bool(g.get("set_clock", True)), "clock_set": False, "sentences": s["sys"]["uptime"] * 6 if on else 0,
               "checksum_errors": 0})
    h = GPS_HOST.get("pos")   # POST /api/gps/position
    age = int(time.time() - h["at"]) if h else 0
    st["host"] = {**{k: h[k] for k in ("lat", "lon", "alt_m", "acc_m")}, "age_s": h["age_s"] + age, "src": h["src"]} \
        if h and age < h["ttl_s"] else None
    s["gps"] = st


def lora_status(s):
    """status.lora as lora.cpp reports it, per lora.mode: a detected module (ping: one packet heard; link: two
    peers, one with HaLow down; meshcore: two neighbours, one bridge peer), or off / unsupported."""
    lc = CFG.get("lora", {})
    sx = BOARD == "xiao"
    on = bool(lc.get("enabled"))
    mode = lc.get("mode", "ping")
    st = {"enabled": on, "mode": mode, "state": "ready" if on else "off", "detected": on, "chip": "SX1262" if sx else "LR2021",
          "node_id": "61B3F0" if sx else "9DDD60", "region": CFG["halow"]["region"], "tx_dbm": lc.get("tx_dbm", 14), "halow_overlap": False}
    if mode == "meshcore":
        mc = lc.get("meshcore", {})
        st.update({"modem": "lora", "freq_khz": mc.get("freq_khz") or 910525, "bw_khz": mc.get("bw_khz") or 62.5,
                   "sf": mc.get("sf") or 7, "cr": mc.get("cr") or 5})
        if not (mc.get("freq_khz") and mc.get("bw_khz") and mc.get("sf") and mc.get("cr")):
            st["preset"] = "MeshCore USA/Canada"
        if on:
            st["meshcore"] = {
                "name": mc.get("name") or CFG["sys"]["hostname"], "public_key": "5c1f0a9e" + "00" * 28,
                "rx_packets": 41, "rx_errors": 1, "tx_packets": 17, "tx_errors": 0, "forwarded": 15, "flood_rx": 30,
                "direct_rx": 11, "flood_tx": 14, "direct_tx": 3, "adverts_sent": 2, "air_time_s": 9,
                "duty_cycle_pct": 50.0, "free_packets": 16, "stack_free_b": 3120, "next_advert_s": 41000,
                "bridge": {"enabled": bool(mc.get("bridge", True)), "port": 5357, "tx": 12, "rx": 9, "dup": 3, "drop": 0,
                           "peers": [{"ip": "192.168.150.1", "age_s": 8, "rx": 9}] if mc.get("bridge", True) else []},
                "neighbours": [
                    {"name": "Hilltop RPT", "key": "a1b2c3d4e5f6", "type": "repeater", "hops": 0, "via_bridge": False,
                     "rssi": -97.0, "snr": 4.25, "age_s": 640, "adverts": 3},
                    {"name": "Dana's T-Deck", "key": "77e01c9a4410", "type": "companion", "hops": 2, "via_bridge": True,
                     "age_s": 95, "adverts": 1}]}
    else:
        lk = lc.get("link", {})
        flrc = mode == "link" and (lk.get("modem") == "flrc" or (lk.get("modem", "auto") == "auto" and not sx))
        st.update({"modem": "flrc" if flrc else "lora", "freq_khz": lc.get("freq_khz") or (902322 if flrc else 902162)})
        if flrc:
            st.update({"flrc_kbps": lk.get("flrc_kbps", 260), "bw_khz": 444})
        else:
            st.update({"bw_khz": lc.get("bw_khz", 125), "sf": lc.get("sf", 9), "cr": lc.get("cr", 5)})
        st.update({"rx_packets": 4 if on else 0, "rx_errors": 0, "tx_packets": 3 if on else 0,
                   "pings_answered": 1 if on else 0, "last_rssi": -48.5 if on else None,
                   "last_snr": None if flrc or not on else 11.25, "ping": {"sent": 0, "ok": 0}})
        if on:
            st.update({"last_rx_age_s": 6 if flrc else 12, "last_from": "halow-router-9a1c"})
        if mode == "link" and on:
            st["link"] = {"key": "own" if lk.get("key") else "halow", "remote_cmds": lk.get("remote_cmds", True),
                          "beacon_s": lk.get("beacon_s", 10), "beacons_tx": 88, "beacons_rx": 170, "auth_fail": 0,
                          "cmds_rx": 0, "cmds_tx": 1,
                          "peers": [
                              {"node_id": "4E9A1C", "name": "halow-router-9a1c", "role": "base", "fw": "1.3.0", "online": True,
                               "age_s": 6, "rssi": -48.5, "halow_up": True, "wan_up": True, "wan": "ethernet",
                               "remote_cmds": True, "uptime_s": 86400 * 3 + 7200},
                              {"node_id": "77C4A1", "name": "barn-remote", "role": "remote", "fw": "1.3.0", "online": True,
                               "age_s": 3, "rssi": -91.0, "halow_up": False, "wan_up": False, "wan": "none",
                               "remote_cmds": True, "uptime_s": 5400}]}
    s["lora"] = st


def xiao_config():
    """Defaults of a XIAO unit: HaLow station uplink, USB network LAN, Wi-Fi and Ethernet off."""
    CFG["sys"]["hostname"] = "halow-xiao-5e10"
    CFG["eth"].update({"mode": "off", "pins": {k: -1 for k in CFG["eth"]["pins"]}})
    CFG["wifi"]["mode"] = "off"
    CFG["halow"].update({"mode": "sta", "region": "US"})
    CFG["usb"].update({"mode": "lan", "lan": lan(usb_default_third(SAMPLE_MAC["xiao"]))})   # its own subnet
    CFG["port_forwards"] = []
    CFG["lora"]["pins"] = {"nss": 41, "rst": 42, "busy": 40, "irq": 39, "sck": 7, "mosi": 9, "miso": 8, "rxen": 38}
    CFG["gps"].update({"enabled": False, "pins": {"rx": 44, "tx": -1, "en": -1}})
    CFG["battery"].update({"pin": -1, "ctrl_pin": -1})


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
                               "noise": -91, "bw": 8, "last_seen_ms": 40, "host": "halow-router-dd60"}],
                  # station-to-station relay (halow_relay.cpp): on unless halow.ap_isolate
                  "relay": {"on": not CFG["halow"]["ap_isolate"], "isolate": CFG["halow"]["ap_isolate"],
                            "stas": 0 if CFG["halow"]["ap_isolate"] else 1, "ucast": 0,
                            "bcast": 0 if CFG["halow"]["ap_isolate"] else 12 + up // 30, "tx_err": 0,
                            "drop_post": 0, "drop_nomem": 0, "drop_busy": 0, "drop_off": 0, "unknown_da": 0,
                            "skipped": 0 if CFG["halow"]["ap_isolate"] else 2 + up // 300}},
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
                  ([{"iface": "usb", "mac": USB_HOST_MAC, "ip": CFG["usb"]["lan"]["dhcp_start"], "age_s": 95, "host": "usb-pc"}]
                   if usb_on else []),
    }


def dev(mac, ip, iface, host, unit, rssi=None, noise=None, state=None, aid=None, kind="client", dhcp=True,
        seen=0, lease=None, local=False, rtt=None, loss=None):
    return {"mac": mac, "ip": ip, "iface": iface, "host": host, "rssi": rssi, "noise": noise, "state": state,
            "aid": aid, "unit": unit, "kind": kind, "dhcp": dhcp, "active": True, "last_seen_s": seen,
            "lease_s": lease, "local": local, "rtt_ms": rtt, "loss": loss}


def link_now():
    """Link status that changes every second, so the UI's 4 s refresh patches the map: (rtt of a healthy HaLow
    link 4-10 ms, of a Wi-Fi client 3-8 ms, of a wired device 1-2 ms, the weak XIAO's (rtt, loss): clean,
    20 % lost, or no reply (no time))."""
    t = int(time.time())
    xl = 100 if t % 5 == 0 else 20 if t % 3 == 0 else 0
    return 4 + t % 7, 3 + t % 6, 1 + t % 2, (None if xl == 100 else 30 + (t % 8) * 4, xl)


def up_link(rssi, rtt, loss, age):
    """A unit's own readings of the link to its parent (/api/clients units[] up_*)."""
    return {"up_rssi": rssi, "up_rtt_ms": rtt, "up_loss": loss, "up_age_s": age}


def clients():
    """/api/clients: this unit (base) plus the remote unit's devices, as shared over UDP 5356."""
    me, rem = CFG["sys"]["hostname"], "halow-router-dd60"
    share = CFG["sys"].get("share_clients", True)
    hl, wf, wd, (xr, xl) = link_now()   # this unit is the top of the network: no up_* fields
    up = int(time.time() - T0)
    usb = CFG.get("usb", {}).get("mode", "off")
    units = [{"name": me, "ip": "192.168.1.57", "mac": "2A:84:85:9D:DD:C7", "parent": "", "gw": "192.168.1.1",
              "fw": FW, "self": True, "age_s": 0,
              # map details (1.8.1): enabled interfaces [iface, role, up], battery %, GPS, uptime
              "ifs": [["halow", "ap", True], ["wifi", "ap", True], ["eth", "wan", True]] + ([["usb", usb, True]] if usb != "off" else []),
              "battery": None, "gps": None, "uptime_s": 86400 * 2 + 3600 * 5 + up}]
    devices = [
        dev("78:72:64:ED:DD:60", "192.168.150.100", "halow", rem, me, -58, -91, "authorized", 1, kind="router",
            lease=2519, local=True, rtt=hl + 1, loss=0),
        dev("DA:64:0C:CC:51:6F", "192.168.4.100", "wifi", "phone", me, -41, lease=2055, local=True, rtt=wf, loss=0),
        dev("3C:22:FB:10:7A:02", "192.168.4.101", "wifi", "laptop", me, -63, lease=611, local=True, rtt=wf + 1, loss=0),
    ]
    if CFG.get("usb", {}).get("mode") == "lan":
        devices.append(dev(USB_HOST_MAC, CFG["usb"]["lan"]["dhcp_start"], "usb", "usb-pc", me, state="associated", lease=95,
                           local=True, rtt=wd, loss=0))
    if share:
        units.append({"name": rem, "ip": "192.168.150.100", "mac": "78:72:64:ED:DD:60", "parent": me,
                      "gw": "192.168.150.1", "fw": FW, "self": False, "age_s": 4, **up_link(-61, hl, 0, 7),
                      "ifs": [["halow", "sta", True], ["wifi", "ap", True], ["eth", "lan", True]],
                      "battery": max(5, 87 - up // 120), "gps": {"state": "fix", "sats": 9}, "uptime_s": 3600 * 7 + 1260 + up})
        devices += [
            dev("02:1A:7D:30:44:10", "192.168.120.100", "eth", "camera", rem, seen=6, rtt=wd, loss=0),
            dev("02:1A:7D:30:44:11", "192.168.120.20", "eth", "nas", rem, dhcp=False, seen=4, rtt=1, loss=0),
            dev("5E:21:9A:0B:C3:77", "192.168.105.100", "wifi", "tablet", rem, -55, seen=4, rtt=wf + 2, loss=0),
        ]
    if BIGNET:   # --bignet: a XIAO and a sensor on our HaLow AP, a third router behind the remote unit
        xiao, a1b2 = "halow-xiao-3f10", "halow-router-a1b2"
        devices += [
            dev("7A:72:64:ED:3F:10", "192.168.150.101", "halow", xiao, me, -66, -92, "authorized", 2, kind="router",
                lease=1280, local=True, rtt=xr and xr + 2, loss=xl),
            dev("7A:72:64:ED:51:0E", "192.168.150.102", "halow", "soil-sensor", me, -74, -92, "authorized", 3,
                lease=402, local=True, rtt=hl + 6, loss=0),
            dev("3C:22:FB:10:7A:09", "192.168.4.102", "wifi", "Living Room TV", me, -70, lease=1500, local=True,
                rtt=wf + 3, loss=0),
        ]
        if share:   # a1b2 runs 1.2.0: its readings and pings are not sent (no up_*, no rtt_ms on its devices)
            units += [{"name": xiao, "ip": "192.168.150.101", "mac": "7A:72:64:ED:3F:10", "parent": me,
                       "gw": "192.168.150.1", "fw": FW, "self": False, "age_s": 3, **up_link(-82, xr, xl, 5),
                       "ifs": [["halow", "sta", True], ["wifi", "apsta", False], ["usb", "lan", True]],
                       "battery": 18, "gps": {"state": "no fix", "sats": 2}, "uptime_s": 540 + up},
                      {"name": a1b2, "ip": "192.168.120.101", "mac": "02:1A:7D:30:A1:B2", "parent": rem,
                       "gw": "192.168.120.1", "fw": "1.2.0", "self": False, "age_s": 7}]
            devices += [
                dev("02:5C:11:0A:00:01", f"192.168.{usb_default_third('7A:72:64:ED:3F:10')}.100", "usb", "field-laptop", xiao,
                    state="associated", seen=3, rtt=wd, loss=0),   # the XIAO's own USB subnet (.191)
                dev("02:1A:7D:30:A1:B2", "192.168.120.101", "eth", a1b2, rem, kind="router", seen=5, rtt=2, loss=0),
                dev("5E:21:9A:0B:C3:80", "192.168.105.101", "wifi", "doorbell", rem, -61, seen=5, rtt=wf + 1, loss=0),
                dev("AE:10:22:33:44:01", "192.168.106.100", "wifi", "thermostat", a1b2, -48, seen=8),
                dev("AE:10:22:33:44:02", "192.168.106.101", "wifi", "barn-cam", a1b2, -67, seen=8),
                dev("AE:10:22:33:44:03", "192.168.106.102", "wifi", "", a1b2, -80, dhcp=False, seen=9),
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
    roles = {"eth": ("wan",), "wifi": ("sta", "apsta"), "halow": ("sta", "mesh_point"), "usb": ("wan",)}
    return [w for w in c["wan"]["order"] if c[w]["mode"] in roles[w]]


# Several uplinks (netmgr.cpp, uplinks.cpp). Runtime state, RAM only as on a unit: the "Use now" choice,
# its switches, mock faults and whether the --multiwan drill runs.
MW = {"pin": "", "fault": {}, "drill": True, "switches": 0, "last": None}
# by DHCP: /24, gw = DNS = .1 (usb: a phone's USB tethering subnet)
UL_LEASE = {"eth": "192.168.1.57", "halow": "192.168.150.101", "wifi": "192.168.1.64", "usb": "10.48.1.2"}
UL_RTT = {"eth": (2, 21), "halow": (14, 61), "wifi": (4, 27), "usb": (2, 41)}   # probe round trips in ms: gateway, internet
UL_LABEL = {"eth": "Ethernet", "wifi": "Wi-Fi client", "halow": "HaLow client", "usb": "USB host (phone)"}   # wanIfLabel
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
    # usb: the CDC-NCM function starts in "wan" mode and the sample phone is plugged in
    has = {"eth": caps()["eth"] and not NO_ETH, "wifi": caps()["wifi"], "halow": True, "usb": "wan" in caps()["usb_modes"]}
    present = [x for x in ul if has[x]]
    multi = caps()["max_uplinks"] > 1 and len(present) >= 2
    # configMeshGwNumbered: a mesh gateway with a number (halow.mesh_gw_id 1-4), Heltec only
    numbered = caps()["max_uplinks"] > 1 and c["halow"]["mode"] == "mesh_gw" and c["halow"].get("mesh_gw_id", 0) >= 1
    probe = w["inet_probe"] == "on" or w["inet_probe"] == "auto" and (len(ul) >= 2 or numbered)   # configInetProbeOn
    dr = drill(probe) if MULTIWAN and MW["drill"] and multi and "halow" in present and "wifi" in present else None
    fault = dr[0] if dr else MW["fault"]
    wi = c["wifi"]
    ch = WIFI_CH.get(wi["sta_ssid"])
    # netWifiStaReason(): the client looks for its network on the AP's channel only in AP + client mode
    reason = "" if ch and (wi["mode"] != "apsta" or ch == wi["ap_channel"]) else \
        f"not found on channel {wi['ap_channel']}" if wi["mode"] == "apsta" else "not found"
    probe_only = numbered and not multi and len(present) >= 1   # uplinksProbeOnly
    st, linked = {}, {}
    for x in ul:
        linked[x] = x in present and fault.get(x) != "link" and not (x == "wifi" and reason)
        st[x] = "absent" if x not in present else "down" if not linked[x] else \
            "failed" if (multi or probe_only) and (fault.get(x) == "gw" or fault.get(x) == "inet" and probe) else "healthy"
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
    return {"ul": ul, "present": present, "multi": multi, "probe_only": probe_only, "probe": probe, "fault": fault, "st": st,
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
        if x == "usb" and s["usb"]["mode"] == "wan":
            s["usb"].update(dict(zip(("ip", "mask", "gw"), addr(x))))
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
                "multi": m["multi"], "probe_only": m["probe_only"], "default_if": act if wan_up else "none"}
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
        if not (m["multi"] or m["probe_only"]):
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
                    "dns_blocked": 0, "cb_fail": 0, "eth_parked": False, "eth_reparks": 0, "dns_flushes": 0}
    if "halow" in m["ul"]:
        s["halow"]["wd"] = {"fails": 0, "reassoc_tried": False, "reassocs": 0, "stuck_s": 0, "restarts": 0,
                            "gave_up": False, "reboot_in_s": None, "down_s": 0, "down_reassocs": 0, "down_restarts": 0}
    s["sys"]["last_restart"] = {"cause": s["sys"]["reset_reason"], "uptime_s": None}


def use_uplink(iface):
    """POST /api/uplink/use (webui.cpp, uplinksUse): (HTTP status, reply)."""
    i = iface.lower()
    if i != "auto" and i not in UL_ORDER:
        return 400, {"ok": False, "error": f"unknown interface '{iface}' (eth, halow, wifi, usb or auto)"}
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


# Several BASEs on a HaLow client (config.cpp): the halow keys of the BASE list, with the firmware's rules and texts
HLR_BASES = 4   # config.h
BASE_KEYS = ("bases", "base_names", "bases_only", "failback", "fail_s")
BSSID_RE = re.compile(r"[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}")


def base_name(s):
    """A BASE label as baseNameCpy() keeps it: control characters dropped, then cut to 15 UTF-8 bytes
    without splitting a character."""
    s, out, n = re.sub(r"[\x01-\x1f\x7f]", "", s.split("\0")[0]), "", 0
    for ch in s:
        w = len(ch.encode("utf-8", "surrogatepass"))
        if n + w > 15:
            break
        out, n = out + ch, n + w
    return out


def parse_bases(post, h):
    """parseInto()'s halow.bases, base_names, bases_only, failback and fail_s. post: the posted halow object;
    h: the merged halow block, whose five keys go back to the running config's before the posted ones are
    read (a list replaces all its entries, missing ones become empty). Returns the error text, or ""."""
    if not isinstance(h, dict):
        return ""
    for k in [k for k in h if k.lower() in BASE_KEYS and k not in BASE_KEYS]:
        del h[k]   # other spellings never stay: bases / base_names are found case-insensitively below
    h.update({k: copy.deepcopy(CFG["halow"][k]) for k in BASE_KEYS})
    if not isinstance(post, dict):
        return ""

    def find(k):   # (value,) of the first key that matches case-insensitively, as cJSON_GetObjectItem
        return next(((v,) for kk, v in post.items() if kk.lower() == k), None)

    def strs(v):
        return isinstance(v, list) and len(v) <= HLR_BASES and all(isinstance(x, str) for x in v)

    b = find("bases")
    if b:
        if not strs(b[0]):
            return f"halow.bases must be an array of up to {HLR_BASES} BSSID strings"
        out = []
        for i in range(HLR_BASES):
            s = b[0][i].split("\0")[0] if i < len(b[0]) else ""
            if s and (not BSSID_RE.fullmatch(s) or int(s[:2], 16) & 1 or not s.strip("0:")):
                return f"HaLow BASE {i + 1}: BSSID must look like AA:BB:CC:DD:EE:FF (unicast, not all zero)"
            out.append(s.upper())
        h["bases"] = out
    n = find("base_names")
    if n:
        if not strs(n[0]):
            return f"halow.base_names must be an array of up to {HLR_BASES} strings"
        h["base_names"] = [base_name(n[0][i]) if i < len(n[0]) else "" for i in range(HLR_BASES)]
    for k in ("bases_only", "failback"):   # getBool: only a JSON boolean changes them
        if isinstance(post.get(k), bool):
            h[k] = post[k]
    if "fail_s" in post:
        f = post["fail_s"]
        if (isinstance(f, bool) or not isinstance(f, (int, float)) or isinstance(f, float) and not f.is_integer()
                or not 20 <= f <= 600):
            return "fail_s must be a whole number between 20 and 600"
        h["fail_s"] = int(f)
    return ""


def bases_rules(c):
    """validate()'s BASE rules: no BSSID twice while HaLow is on; a station that lists BASEs needs the DNS
    proxy and a WAN watchdog that is off or long enough for a move between BASEs. Returns the error text,
    or ""."""
    h, s = c["halow"], c["sys"]
    if h["mode"] == "off":
        return ""
    b = h["bases"]
    for i in range(HLR_BASES):
        for j in range(i):
            if b[i] and b[i] == b[j]:
                return f"HaLow BASE {j + 1} and BASE {i + 1} have the same BSSID"
    if h["mode"] != "sta":
        return ""
    wd = s["wan_watchdog_min"] if isinstance(s["wan_watchdog_min"], (int, float)) else 0
    n, need = sum(1 for x in b if x), max(5, (h["fail_s"] + 110 + 59) // 60)   # configBaseWdMinMinutes
    if h["bases_only"] and not n:
        return "Listed BASEs only needs at least one BASE BSSID (halow.bases)"
    if n and not s["dns_proxy"]:
        return ("Several BASEs need the DNS proxy (sys.dns_proxy): LAN devices must ask the router, because the "
                "upstream DNS can change with the BASE")
    if n and 0 < wd < need:
        return (f"WAN watchdog (sys.wan_watchdog_min) must be off or at least {need} minutes with BASEs listed: a "
                "move between BASEs can take fail_s + 110 s")
    return ""


# The BASE selector of a HaLow client that lists BASEs (basesel.cpp): halow.base in the status, POST
# /api/halow/switch and the background scan. The air holds the sample network's BASE, plus a second one on
# channel 44 with --multibase. RAM state as on a unit: the drill, a move made by hand, the mock's pause.
AIR_SSID = "HaLowRouter"
AIR = [{"bssid": "7A:72:64:ED:DD:C4", "channel": 28, "rssi": -58, "freq_khz": 916000},
       {"bssid": "7A:72:64:ED:B7:E2", "channel": 44, "rssi": -67, "freq_khz": 924000}]
ZERO_MAC = "00:00:00:00:00:00"
BS_K = {"pin_s": 50, "pin_boot_s": 60, "bl_short_s": 120, "bl_gw_s": 300, "bl_max_s": 1800, "fresh_s": 120,
        "scan_s": 25, "scan_tries": 2, "scan_dwell_ms": 60, "fb_hold_s": 60, "fb_confirm_s": 60, "fb_period_s": 300,
        "reassoc_every_s": 600, "flap_n": 6, "flap_win_s": 600, "flap_pause_s": 300, "stuck_reboot_s": 600,
        "arm_max_s": 70}
# The drill, every 120 s: the BASE in use stops answering its gateway at 90 s (bad after 4 s), a failover
# scan runs from 102 s, then the move to the other BASE: pinned 5 s, associating 3 s. The BASE left behind
# is blacklisted for 90 s (shortened from 300 s, so the next round can move back to it).
DRILL_S, BAD_AT, SCAN_AT, PIN_AT, ASSOC_AT, DRILL_BL_S = 120, 90, 102, 112, 117, 90
MOVE_PIN_S, MOVE_ASSOC_S = 5, 3   # a move by hand to a BASE on the air: pinned_wait, then assoc_wait
MB = {"drill": True, "cur": "", "move": None, "manual": False, "failovers": 0, "manual_moves": 0, "pin_fails": 0,
      "last": None, "paused": "", "bl": {}}
SCAN = {"gen": 0, "at": 0.0}   # the latest background scan
SCAN_S = 6
MB_KEYS = ROOT / "tests" / "halow_base_keys.json"


def mb_reset():
    """A restart: the selector's state is RAM only."""
    MB.update({"drill": True, "cur": "", "move": None, "manual": False, "failovers": 0, "manual_moves": 0,
               "pin_fails": 0, "last": None, "paused": "", "bl": {}})


def air():
    """The APs on the air with the running HaLow SSID."""
    if CFG["halow"]["ssid"] != AIR_SSID:
        return []
    return AIR if MULTIBASE else AIR[:1]


def bases_on():
    """baseSelConfigured(): a HaLow client that lists at least one BASE."""
    h = CFG["halow"]
    return h["mode"] == "sta" and any(h["bases"])


def usable():
    """Where the selector may go, in its order: listed BASEs on the air in config order, then (listed BASEs
    only off) the other same-SSID APs by signal."""
    h, on = CFG["halow"], [a["bssid"] for a in air()]
    out = [b for b in h["bases"] if b in on]
    if not h["bases_only"]:
        out += [a["bssid"] for a in sorted(air(), key=lambda a: -a["rssi"]) if a["bssid"] not in out]
    return out


def mv(frm, to, why, reason, at, fail_at=None):
    """A last_move record (uptimes in s)."""
    up = int(at - START)
    d = {"from": frm, "to": to, "why": why, "reason": reason, "at_s": up,
         "fail_at_s": int(fail_at - START) if fail_at else None, "detect_ms": int((at - fail_at) * 1000) if fail_at else 0,
         "scans": 1 if fail_at else 0, "scan_ms": (PIN_AT - SCAN_AT) * 1000 if fail_at else 0, "apply_ms": 180,
         "assoc_ms": (MOVE_PIN_S if why == "manual" else ASSOC_AT - PIN_AT) * 1000}
    d["took_ms"] = d["detect_ms"] + d["assoc_ms"] + 3000
    return d


def base_snap(now):
    """Where the selector is at time now: state, pin, the associated BSSID, health and the drill's records."""
    u, on = usable(), [a["bssid"] for a in air()]
    MB["bl"] = {b: v for b, v in MB["bl"].items() if v[0] > now}
    sn = {"state": "on_base", "pin": "", "assoc": ZERO_MAC, "health": "ok", "bad_s": 0, "why": "", "left": None,
          "scan": False, "bl": dict(MB["bl"]), "fail": None, "last": MB["last"], "failovers": MB["failovers"]}
    if MB["drill"] and len(u) >= 2:
        n, p = divmod(now - T0, DRILL_S)
        n = int(n)
        a, b = u[n % 2], u[(n + 1) % 2]
        moves = n + (p >= PIN_AT)
        sn["failovers"] = moves
        if moves:
            k0 = T0 + (moves - 1) * DRILL_S
            sn["last"] = mv(u[(moves - 1) % 2], u[moves % 2], "gw", f"gateway not answering for {SCAN_AT - BAD_AT} s",
                            k0 + PIN_AT, k0 + BAD_AT)
            sn["bl"].setdefault(u[(moves - 1) % 2], (k0 + PIN_AT + DRILL_BL_S, "gw"))
            sn["bl"] = {x: v for x, v in sn["bl"].items() if v[0] > now}
        if p >= BAD_AT:
            sn["fail"] = {"kind": "gw", "at_s": int(T0 + n * DRILL_S + BAD_AT - START),
                          "detect_ms": int((min(p, SCAN_AT) - BAD_AT) * 1000), "action": "move" if p >= PIN_AT else "scan"}
        if p < SCAN_AT:
            sn.update(pin=a, assoc=a, why="failover" if moves else "first BASE in the list")
            if p >= BAD_AT:
                sn.update(health="checking" if p < BAD_AT + 4 else "bad", bad_s=int(p - BAD_AT))
        elif p < PIN_AT:
            sn.update(state="probing_alt", pin=a, assoc=a, health="bad", bad_s=int(p - BAD_AT), scan=True,
                      why="gateway not answering: scanning for another BASE")
        elif p < ASSOC_AT:
            sn.update(state="pinned_wait", pin=b, health="down", left=int(BS_K["pin_s"] - (p - PIN_AT)),
                      why="failover (gateway)")
        else:
            sn.update(state="assoc_wait", pin=b, assoc=b, health="checking", why="failover (gateway)")
        sn["last"] = MB["last"] if MB["last"] and (not sn["last"] or MB["last"]["at_s"] >= sn["last"]["at_s"]) else sn["last"]
    else:
        m = MB["move"]
        if m:
            e, there = now - m["at"], m["to"] in on
            if not there and e >= BS_K["pin_s"]:   # pin timeout: blacklisted, and the next move is automatic again
                MB["bl"][m["to"]] = (m["at"] + BS_K["pin_s"] + BS_K["bl_short_s"], "pin")
                MB.update(move=None, manual=False, pin_fails=MB["pin_fails"] + 1)
                sn["bl"], m = dict(MB["bl"]), None
            elif there and e >= MOVE_PIN_S + MOVE_ASSOC_S:
                MB.update(cur=m["to"], move=None)
                m = None
        cur = MB["cur"] if MB["cur"] in u else u[0] if u else ""
        if m:
            e = now - m["at"]
            if e < MOVE_PIN_S or m["to"] not in on:
                sn.update(state="pinned_wait", pin=m["to"], health="down", left=int(BS_K["pin_s"] - e), why="moved by hand")
            else:
                sn.update(state="assoc_wait", pin=m["to"], assoc=m["to"], health="checking", why="moved by hand")
        elif cur:
            sn.update(pin=cur, assoc=cur, why="moved by hand" if MB["manual"] else "first BASE in the list")
        else:   # nothing to move to: the pin cycles through the listed BASEs
            lst = [b for b in CFG["halow"]["bases"] if b]
            sn.update(state="no_candidate", pin=lst[int(now) // BS_K["pin_s"] % len(lst)] if lst else ZERO_MAC,
                      health="down", why="no BASE of this network is on the air")
    if MB["paused"] == "crash_guard":   # this boot runs unpinned: any AP with the SSID
        a = air()[0]["bssid"] if air() else ZERO_MAC
        sn.update(state="paused", pin=ZERO_MAC, assoc=a, health="ok" if air() else "down", bad_s=0, left=None,
                  why="crash guard: 2 crashes in a row with a BASE action armed")
    elif MB["paused"] == "flap" and sn["state"] in ("on_base", "probing_alt", "no_candidate"):
        sn.update(state="paused", why="6 moves in 10 min: moves paused for 300 s")
    return sn


def mesh_inet():
    """(inet, inet_basis) of a numbered gateway (meshgw.cpp mgInetEval): no WAN link -> False "link";
    the internet probe off -> None "off"; else whether any present uplink passes its probes
    (the probe-only engine has no other state here: an uplink `inet` or `gw` fault fails it)."""
    m = uplink_model()
    if not m["linked"].get(m["act"]):
        return False, "link"
    if not m["probe"] or not (m["multi"] or m["probe_only"]):
        return None, "off"
    ok = any(m["linked"][x] and m["fault"].get(x) not in ("gw", "inet") for x in m["present"])
    return ok, "probe"


# --mesh: the other gateways of the mesh (their announcements), as this unit hears them. Gateway 3 has no
# internet; a mesh point has not heard it for 55 s (stale). --mesh-conflict: gateway 3 announces number 1.
MESH_GWS = [  # id, name, MAC, prio, inet, pool, up_s at the mock's start
    (1, "halow-router-1a20", "7A:72:64:ED:1A:20", 5, True, (100, 124), 86400),
    (2, "halow-router-2b31", "7A:72:64:ED:2B:31", 5, True, (125, 149), 51200),
    (3, "halow-router-3c42", "7A:72:64:ED:3C:42", 5, False, (150, 174), 7300)]
MG = {"pin": 0, "sel": 0, "switches": 0, "last": None}   # the point's selection (RAM, as on a unit)
CONF_KIND = ("id", "ip", "subnet", "slice")


def mesh_heard():
    """gws[] before states: the gateways announcing on the mesh, without this unit (--mesh only)."""
    h, up = CFG["halow"], int(time.time() - START)
    if not MESH or h["mode"] not in ("mesh_gw", "mesh_point"):
        return []
    gw, net = h["mode"] == "mesh_gw", ".".join(h["lan"]["ip"].split(".")[:3]) if h["mode"] == "mesh_gw" else "192.168.150"
    out = []
    for k, name, mac, prio, inet, pool, up0 in MESH_GWS:
        aid = 1 if MESH_CONFLICT and k == 3 else k
        if gw and k == h["mesh_gw_id"]:
            continue
        age = (up + k) % 5 if k != 3 else 3 if MESH_CONFLICT else 7 if gw else 55
        out.append({"id": aid, "name": name, "ip": f"{net}.{k}", "mac": mac, "prio": prio, "inet": inet,
                    "pool": list(pool), "age_s": age, "up_s": up0 + up, "rx": (up0 + up) // 5, "loss_pct": 0,
                    "reboots": 0, "conf": []})
    return out


def mesh_conflicts(gws, gw):
    """mgConflicts over the fresh entries (the subnet rule never fires: every gateway is in our /24)."""
    h, fs = CFG["halow"], CFG["halow"]["fail_s"]
    own = int(h["lan"]["ip"].split(".")[3]) if gw else 0
    plo, phi = ip_u32(h["lan"]["dhcp_start"]) & 0xFF, ip_u32(h["lan"]["dhcp_end"]) & 0xFF
    fresh = [e for e in gws if e["age_s"] < fs]
    for e in fresh:
        lo, ip8 = 100 + 25 * (e["id"] - 1), int(e["ip"].split(".")[3])
        others = [o for o in fresh if o is not e]
        bits = set()
        if gw and e["id"] == h["mesh_gw_id"] or any(o["id"] == e["id"] for o in others):
            bits.add("id")
        if ip8 != e["id"] or ip8 == own or any(o["ip"] == e["ip"] for o in others):
            bits.add("ip")
        p = e["pool"]
        if p[0] < lo or p[1] > lo + 24 or gw and p[0] <= phi and plo <= p[1] or \
                any(p[0] <= o["pool"][1] and o["pool"][0] <= p[1] for o in others):
            bits.add("slice")
        e["conf"] = [k for k in CONF_KIND if k in bits]


def mesh_conf_text(e, k):
    """confText()."""
    if k == "id":
        return f"gateway number {e['id']} is also announced by {e['name']} ({e['ip']}); give every gateway its own number"
    if k == "ip":
        return f"gateway {e['id']} ({e['name']}) announces {e['ip']}, which does not match its number or is used by another unit"
    return (f"gateway {e['id']} ({e['name']}) hands out .{e['pool'][0]}-.{e['pool'][1]}, which overlaps another "
            f"gateway's pool or lies outside gateway {e['id']}'s share")


def mesh_tier(e):
    """mgTierOf(): 0 stale or in an id/ip conflict, 1 no internet, 2 unknown, 3 internet."""
    if e["age_s"] >= CFG["halow"]["fail_s"] or {"id", "ip"} & set(e["conf"]):
        return 0
    return 3 if e["inet"] else 1 if e["inet"] is False else 2


def mesh_rank(e):
    """mgBetter() as a sort key (smaller ranks higher): tier, the mesh_select preference, prio, number."""
    pref = CFG["halow"]["mesh_select"]
    return (-mesh_tier(e), 0 if pref == str(e["id"]) else 1, e["prio"], e["id"])


def mesh_select(gws):
    """mgSelect() without its timers: the pinned gateway while usable, else the best usable one."""
    up = int(time.time() - START)
    if MG["pin"] and not any(e["id"] == MG["pin"] and mesh_tier(e) >= 2 for e in gws):
        MG["pin"] = 0   # dropped, as the selector does
    usable = sorted((e for e in gws if mesh_tier(e) > 0), key=mesh_rank)
    want = next((e for e in usable if e["id"] == MG["pin"]), None) if MG["pin"] else usable[0] if usable else None
    cur = next((e for e in gws if e["id"] == MG["sel"]), None)
    if want and want is not cur:
        why = f"manual choice of gw{want['id']}" if MG["pin"] else "first selection" if not cur else \
            f"gw{cur['id']} in conflict" if mesh_tier(cur) == 0 and cur["conf"] else \
            f"priority: gw{want['id']} preferred"
        MG["last"] = {"from": cur["ip"] if cur else "", "to": want["ip"], "reason": why,
                      "at_s": 41 if not cur else up}
        MG.update(sel=want["id"], switches=MG["switches"] + 1)
    return next((e for e in gws if e["id"] == MG["sel"]), None)


def mesh_use(arg):
    """POST /api/mesh/use (meshgwUse): (HTTP status, reply)."""
    a = arg.strip().lower()
    if a != "auto" and a not in ("1", "2", "3", "4"):
        return 400, {"ok": False, "error": "gw must be 1-4 or auto"}
    h = CFG["halow"]
    if caps().get("mesh_gw_max", 0) < 1:
        return 409, {"ok": False, "error": "not available on this firmware (no mesh)"}
    if h["mode"] != "mesh_point" or h["mesh_select"] == "off":
        return 409, {"ok": False, "error": "this unit is not a mesh point with gateway selection"}
    if a == "auto":
        MG["pin"] = 0
        return 200, {"ok": True, "msg": "automatic gateway choice"}
    gws = mesh_heard()
    mesh_conflicts(gws, False)
    e = next((x for x in gws if x["id"] == int(a)), None)
    if not e:
        return 409, {"ok": False, "error": f"unknown gateway {a}"}
    t = mesh_tier(e)
    if t < 2:
        why = "not heard" if e["age_s"] >= h["fail_s"] else "conflict" if e["conf"] and t == 0 else "no internet"
        return 409, {"ok": False, "error": f"gateway {a} is not usable now ({why})"}
    MG["pin"] = int(a)
    mesh_select(gws)
    return 200, {"ok": True, "msg": f"using gateway {a} ({e['ip']}) until auto or a restart"}


def mesh_halow(s):
    """--mesh: the HaLow block of a unit in a mesh mode (the sample's is an AP), with its mesh peers."""
    h, up, gw = CFG["halow"], int(time.time() - START), CFG["halow"]["mode"] == "mesh_gw"
    hl = {"mode": h["mode"], "started": True, "connected": True, "mac": "7A:72:64:ED:DD:C4" if gw else "78:72:64:ED:DD:60",
          "ip": h["lan"]["ip"] if gw else UL_LEASE["halow"], "region": h["region"], "morselib": "2.10.4-esp32",
          "morse_fw": "1.17.6", "ssid": h["ssid"], "channel": h["channel"], "bw": h["bw"], "freq_khz": 916000}
    peers = [(mac, name) for k, name, mac, *_r in MESH_GWS if not (gw and k == h["mesh_gw_id"])]
    if gw:
        peers.append(("78:72:64:ED:DD:60", "halow-router-dd60"))
    hl["peers"] = [{"mac": m, "rssi": -58 - 4 * i, "rx_bytes": 1843200 + up * 410, "tx_ok": 9100 + up * 3,
                    "tx_fail": 12 + up // 900, "host": n} for i, (m, n) in enumerate(peers)]
    if "wd" in s["halow"]:
        hl["wd"] = s["halow"]["wd"]
    s["halow"] = hl
    s["lans"] = [l for l in s["lans"] if l["iface"] != "halow" or gw]
    if not gw:
        s["leases"] = [l for l in s["leases"] if l["iface"] != "halow"]


def mesh_status(s):
    """halow.mesh (meshgwStatusJson) in the Heltec mesh modes. Without --mesh no other gateway is heard."""
    h = CFG["halow"]
    if caps().get("mesh_gw_max", 0) < 1 or h["mode"] not in ("mesh_gw", "mesh_point") or "halow" not in s:
        return
    if MESH:
        mesh_halow(s)
    gw, up = h["mode"] == "mesh_gw", int(time.time() - START)
    fault = {"mode": "none", "arg": "", "left_s": 0}
    if gw and h.get("mesh_gw_id", 0) < 1:
        s["halow"]["mesh"] = {"role": "gw", "multi": False}
        return
    if not gw and h.get("mesh_select", "auto") == "off":
        s["halow"]["mesh"] = {"role": "point", "multi": False, "select": "off"}
        return
    gws = mesh_heard()
    mesh_conflicts(gws, gw)
    sel = None if gw else mesh_select(gws)
    conflicts = []
    for k in CONF_KIND:   # most severe kind first, as mgFillTable lists them
        conflicts += [{"kind": k, "text": mesh_conf_text(e, k), "since_s": int(time.time() - T0) + 12}
                      for e in gws if k in e["conf"]]
    for e in gws:
        hard = {"id", "ip"} & set(e["conf"])
        e["state"] = "conflict" if hard else "stale" if e["age_s"] >= h["fail_s"] else "fresh" if gw else \
            "selected" if e is sel else "standby"
        if not gw:
            e["tier"] = mesh_tier(e)
        e["conflict"] = mesh_conf_text(e, e["conf"][0]) if e["conf"] else ""
    rows = [{k: e[k] for k in ("id", "name", "ip", "mac", "prio", "inet", "pool", "age_s", "up_s", "rx", "loss_pct",
                               "reboots") + (() if gw else ("tier",)) + ("state", "conflict")} for e in gws]
    table = {"gws": rows, "conflict": conflicts[0]["text"] if conflicts else "", "conflicts": conflicts, "fault": fault}
    n = len(gws)
    if gw:
        k, l = h["mesh_gw_id"], h["lan"]
        lo = 100 + 25 * (k - 1)
        inet, basis = mesh_inet()
        s["halow"]["mesh"] = {
            "role": "gw", "multi": True, "gw_id": k, "prio": h.get("mesh_prio", 5), "share": [lo, lo + 24],
            "pool": [ip_u32(l["dhcp_start"]) & 0xFF, ip_u32(l["dhcp_end"]) & 0xFF], "inet": inet,
            "inet_basis": basis, "listening": True, "error": "",
            "announce": {"tx": up // 5, "tx_err": 0, "rx": n * (up // 5), "bad": 0, "self": 0, "rx_drop": 0, "cb_fail": 0},
            **table,
            "dhcp": {"filter": True, "layout_ok": True, "nodes": 1, "offers": 3 + up // 600, "passed": 9 + up // 120,
                     "acks": 3 + up // 600, "naks": 0, "drop_sid": n and up // 300, "drop_slice": 0,
                     "drop_other": 0, "purged": n and up // 900, "swept": 0, "foreign": ""},
            "report": {"rx": up // 30 if MESH else 0, "rx_nr": n and up // 60, "net_tx": 0}}
        return
    # a point: inactive (applied_gw = the HaLow netif's DHCP gateway) until a gateway is selected
    hg = next((u["gw"] for u in s.get("uplinks", []) if u["iface"] == "halow"), "0.0.0.0")
    if sel:   # the selection is the HaLow netif's gateway and its DNS (meshgwApplyGwT, meshgwDns)
        d2 = next((e["ip"] for e in sorted(gws, key=mesh_rank) if e is not sel and mesh_tier(e) >= 2), "0.0.0.0")
        hg = sel["ip"]
        for u in s.get("uplinks", []):
            if u["iface"] == "halow":
                u["gw"], u["dns1"], u["dns2"] = hg, hg, d2 if d2 != "0.0.0.0" else u["dns2"]
        if s["wan"]["iface"] == "halow":
            s["wan"].update(gw=hg, dns1=hg, dns2=d2 if d2 != "0.0.0.0" else s["wan"]["dns2"])
            s["routing"]["dns_global"] = [s["wan"]["dns1"], s["wan"]["dns2"]]
    s["halow"]["mesh"] = {
        "role": "point", "multi": bool(sel), "select": str(h.get("mesh_select", "auto")), "listening": True,
        "active": bool(sel), "error": "", "failback_s": h.get("mesh_failback_s", 60), "fail_s": h.get("fail_s", 40),
        "selected": sel["ip"] if sel else None, "selected_id": sel["id"] if sel else 0,
        "selected_name": sel["name"] if sel else "", "pinned": MG["pin"],
        "applied_gw": "" if hg == "0.0.0.0" else hg, "lease_from": "192.168.150.1" if gws else "",
        "failback_in_s": None, "switches": MG["switches"] if sel else 0, "last_switch": MG["last"] if sel else None,
        "reasserts": 0, "gw_overwrites": 0, "addr_changes": 0, "dns_reasserts": 0, "dhcp_keys_erased": 1 if sel else 0,
        "wd": {"reselects": 0, "preqs": 0}, "path": {"preqs": 1 if sel else 0, "last_why": "gateway switch" if sel else "", "repeer_armed": False, "repeer_fails": 0},
        "renew": {"pending": False, "last_err": 0, "retried": 0, "gave_up": 0},
        "announce": {"rx": n * (up // 5), "bad": 0, "self": 0, "rx_drop": 0, "cb_fail": 0},
        "report": {"tx": up // 30 if sel else 0, "tx_nr": n and up // 60}, **table}


def base_status(s, now=None):
    """halow.base (baseSelStatusJson) of a client that lists BASEs, and the HaLow block's link to it."""
    if not bases_on() or not s["halow"].get("started"):
        return
    now = now or time.time()
    sn, h, on = base_snap(now), CFG["halow"], {a["bssid"]: a for a in air()}
    cg = MB["paused"] == "crash_guard"
    shown = sn["assoc"] if sn["assoc"] != ZERO_MAC else sn["pin"]
    li = h["bases"].index(shown) + 1 if shown in h["bases"] else None
    sa = on.get(shown)
    up = int(now - START)
    ok = sn["health"] == "ok"
    gen = int((now - T0) // DRILL_S) + 1 if MB["drill"] and len(usable()) >= 2 else 0
    last_scan = None
    if SCAN["gen"]:
        last_scan = {"purpose": "web", "owner": "web", "state": "running" if now - SCAN["at"] < SCAN_S else "ok",
                     "ms": SCAN_S * 1000, "n": len(air()), "at_s": int(SCAN["at"] + SCAN_S - START), "gen": SCAN["gen"]}
    if sn["scan"] or sn["failovers"] and MB["drill"]:
        last_scan = {"purpose": "failover", "owner": "sel", "state": "running" if sn["scan"] else "ok",
                     "ms": (PIN_AT - SCAN_AT) * 1000, "n": len(air()), "at_s": up, "gen": SCAN["gen"] + gen}
    misses = "absent" if SCAN["gen"] >= 2 else "missed1" if SCAN["gen"] else "unknown"
    cands = []
    for i, b in [(i + 1, b) for i, b in enumerate(h["bases"]) if b] + \
            [(None, a["bssid"]) for a in air() if a["bssid"] not in h["bases"]]:
        a, bl = on.get(b), sn["bl"].get(b)
        cands.append({"idx": i, "bssid": b, "name": h["base_names"][i - 1] if i else "", "listed": i is not None,
                      "current": b == (sn["assoc"] if cg else sn["pin"]), "seen": "fresh" if a else misses,
                      "seen_s": int(now) % 20 if a else None, "misses": 0 if a else min(SCAN["gen"], 2),
                      "rssi": a["rssi"] if a else None, "chan": a["channel"] if a else None,
                      "bl_s": int(bl[0] - now) if bl else 0, "bl_why": bl[1] if bl else None,
                      "strikes": 1 if bl and bl[1] == "gw" else 0})
    probing = sn["assoc"] != ZERO_MAC
    s["halow"]["base"] = {
        "state": sn["state"], "paused_by": MB["paused"] if sn["state"] == "paused" else None, "why": sn["why"],
        "boot": "unpinned" if cg else "first", "pin": sn["pin"], "pin_at_s": sn["last"]["at_s"] if sn["last"] else 0,
        "drv_pin": sn["pin"], "drv_pin_at_s": sn["last"]["at_s"] if sn["last"] else 0, "bssid": sn["assoc"],
        "name": h["base_names"][li - 1] if li else "", "idx": li, "chan": sa["channel"] if sa else None,
        "rssi": sa["rssi"] if sa else None, "health": sn["health"], "signal": "gw", "bad_s": sn["bad_s"],
        "fail_s": h["fail_s"], "bases_only": h["bases_only"], "bases_only_suspended": cg and h["bases_only"],
        "failback": h["failback"], "manual": MB["manual"] and not cg,
        "default_creds": (h["ssid"] == AIR_SSID or h["pass"] == "halowrouter") and not h["bases_only"],
        "stuck_s": 0, "pin_left_s": sn["left"], "next_try_s": None, "failback_in_s": None,
        "unassoc_at_s": sn["last"]["at_s"] if sn["last"] else None,
        "crash_guard": {"count": 2 if cg else 0, "tripped": cg},
        "probe": {"engine": "ok", "signal": "gw", "gw_ok": (1 if ok else 0) if probing else -1, "inet_ok": -1,
                  "gw_rtt_ms": 38 if ok and probing else None, "inet_rtt_ms": None,
                  "gw_age_ms": 2100 if ok and probing else None, "inet_age_ms": None, "rounds": up // 5,
                  "paused_rounds": SCAN["gen"], "sent": up // 5 + 3, "ok": up // 5 - sn["failovers"] * 4,
                  "quiet": sn["scan"]},
        "moves": sn["failovers"] + MB["manual_moves"], "failovers": sn["failovers"], "failbacks": 0,
        "manual_moves": MB["manual_moves"], "pin_fails": MB["pin_fails"], "retarget_fails": 0, "repins": 0,
        "reassocs": 0, "no_cand": 1 if sn["state"] == "no_candidate" else 0, "cycles": 0, "cycle_pins": 0,
        "scans": sn["failovers"] + (1 if sn["scan"] else 0), "scan_fails": 0, "scan_busy": 0, "recovered": 0,
        "paused": 1 if MB["paused"] else 0, "queue_drops": 0,
        "last_scan": last_scan, "last_fail": sn["fail"],
        "last_move": sn["last"],
        "cands": cands, "faults": [], "k": dict(BS_K)}
    hl = s["halow"]
    hl["connected"] = probing
    for k in ("bssid", "rssi", "noise", "bw", "freq_khz"):
        hl.pop(k, None)
    if probing:
        hl.update({"bssid": sn["assoc"], "rssi": sa["rssi"] - 3 if sa else -70, "noise": -92, "bw": 8,
                   "freq_khz": sa["freq_khz"] if sa else 916000})


def base_switch(to):
    """POST /api/halow/switch (baseSelSwitch): (HTTP status, reply)."""
    now, h, t = time.time(), CFG["halow"], to.strip()
    tl = t.lower()
    if not (t in ("1", "2", "3", "4") or BSSID_RE.fullmatch(t) or tl in ("next", "auto")):
        return 400, {"ok": False, "error": "to must be 1-4, a BSSID, next or auto"}
    if not bases_on():
        return 409, {"ok": False, "error": "no BASEs are listed (halow.bases)"}
    if MB["paused"] == "crash_guard":
        return 409, {"ok": False, "error": "the BASE selector is paused for this boot (crash guard)"}
    if tl == "auto":
        MB["manual"] = False
        return 200, {"ok": True, "manual": False}
    sn, on = base_snap(now), [a["bssid"] for a in air()]
    if sn["state"] in ("pinned_wait", "assoc_wait"):
        if MB["drill"]:
            left = DRILL_S - (now - T0) % DRILL_S
        elif MB["move"]["to"] not in on:   # pinned to a BASE that is not on the air: until the pin timeout
            left = sn["left"]
        else:
            left = MOVE_PIN_S + MOVE_ASSOC_S - (now - MB["move"]["at"])
        return 409, {"ok": False, "error": f"a BASE move is in progress, try again in {max(1, math.ceil(left))} s"}
    if sn["state"] == "probing_alt":
        return 409, {"ok": False, "error": f"busy: scanning for BASEs, try again in {int(PIN_AT - (now - T0) % DRILL_S) + 1} s"}
    cur = sn["assoc"] if sn["assoc"] != ZERO_MAC else sn["pin"]
    if tl == "next":
        nxt = [b for b in usable() + [b for b in h["bases"] if b] if b != cur and b not in sn["bl"]]
        if not nxt:
            return 409, {"ok": False, "error": "no other BASE is available"}
        dst = nxt[0]
        MB["bl"][cur] = (now + BS_K["bl_short_s"], "manual")
    elif len(t) == 1:
        dst = h["bases"][int(t) - 1]
        if not dst:
            return 409, {"ok": False, "error": f"BASE {t} is empty"}
    else:
        dst = t.upper()
        if dst not in h["bases"] and h["bases_only"]:
            return 409, {"ok": False, "error": f"{dst} is not a listed BASE (listed BASEs only is on)"}
        if dst not in h["bases"] and dst not in on:
            return 409, {"ok": False, "error": f"{dst} has not been seen recently; scan first"}
    if dst == cur and sn["state"] == "on_base":
        return 200, {"ok": True, "state": "on_base", "note": "already on this BASE"}
    MB["bl"].pop(dst, None)
    MB.update(drill=False, cur=cur, move={"to": dst, "at": now}, manual=True, failovers=sn["failovers"],
              manual_moves=MB["manual_moves"] + 1, last=mv(cur, dst, "manual", "moved by hand", now))
    li = h["bases"].index(dst) if dst in h["bases"] else -1
    return 200, {"ok": True, "state": "pinned_wait", "pin": dst, "name": h["base_names"][li] if li >= 0 else "",
                 "manual": True}


def halow_scan_rows(morse_keys):
    """The HaLow networks a scan finds: the BASEs of the sample network on the air, and farm-gateway."""
    rows = [{"ssid": AIR_SSID, "bssid": a["bssid"], "rssi": a["rssi"], "noise": -91, "channel": a["channel"], "bw": 8,
             "freq_khz": a["freq_khz"], "security": "SAE"} for a in (AIR if MULTIBASE else AIR[:1])]
    rows.append({"ssid": "farm-gateway", "bssid": "0C:BF:74:12:34:56", "rssi": -84, "noise": -92, "channel": 44,
                 "bw": 8, "freq_khz": 924000, "security": "SAE"})
    if not morse_keys:
        for r in rows:
            del r["freq_khz"]
    return rows


def base_move_busy(now):
    """baseSelBusy(): a move or the failover scan; both HaLow scan routes answer MOVE_BUSY then."""
    return bases_on() and base_snap(now)["state"] in ("pinned_wait", "assoc_wait", "probing_alt")


MOVE_BUSY = "a BASE move is in progress, try again"


def scan_async(start):
    """GET /api/scan/halow?async=1[&start=1] (netHalowScanAsyncJson): (HTTP status, reply)."""
    now = time.time()
    if start:
        if CFG["halow"]["mode"] != "sta":
            return 200, {"state": "failed", "results": [],
                         "error": "the background HaLow scan works in client (STA) mode only"}
        if base_move_busy(now):
            return 409, {"ok": False, "error": MOVE_BUSY}
        if not (SCAN["gen"] and now - SCAN["at"] < SCAN_S):
            SCAN.update(gen=SCAN["gen"] + 1, at=now)
        return 200, {"state": "running", "gen": SCAN["gen"]}
    if not SCAN["gen"]:
        return 200, {"state": "idle", "owner": "none", "gen": 0, "directed": False, "age_s": None, "results": []}
    age = now - SCAN["at"]
    run = age < SCAN_S
    return 200, {"state": "running" if run else "ok", "owner": "web", "gen": SCAN["gen"], "directed": False,
                 "age_s": int(age if run else age - SCAN_S), "results": [] if run else halow_scan_rows(True)}


def key_path(o, path):
    """hil.py _mb_path: True / False whether path is in o, None when an empty array hides it."""
    objs = [o]
    for part in path.split("."):
        arr = part.endswith("[]")
        key = part[:-2] if arr else part
        nxt = []
        for x in objs:
            if not isinstance(x, dict) or key not in x:
                return False
            v = x[key]
            if arr:
                if not isinstance(v, list):
                    return False
                nxt.extend(v)
            else:
                nxt.append(v)
        if arr and not nxt:
            return None
        objs = nxt
    return True


def mb_keys_assert():
    """The keys the UI reads (tests/halow_base_keys.json) must be in halow.base in every drill phase,
    paused or not."""
    j = json.loads(MB_KEYS.read_text(encoding="utf-8"))
    paths = j.get("paths", []) if isinstance(j, dict) else j
    saved, miss = copy.deepcopy(MB), set()
    for paused in ("", "flap", "crash_guard"):
        for p in range(0, 2 * DRILL_S, 3):
            MB.clear()
            MB.update(copy.deepcopy(saved), paused=paused)
            s = {"halow": {"started": True}}
            base_status(s, T0 + p)
            miss |= {x for x in paths if key_path(s["halow"].get("base"), x) is not True}
    MB.clear()
    MB.update(saved)
    if miss:
        raise SystemExit(f"mock: halow.base lacks {sorted(miss)} (tests/halow_base_keys.json)")
    return len(paths)


# Several gateways on one mesh (config.cpp): the halow keys, the pre-F3 and demote rules, the mesh rules and texts
MESHGW_PORT = 5357
MESH_KEYS = ("mesh_gw_id", "mesh_prio", "mesh_select", "mesh_failback_s")
MESH_RANGES = (("mesh_gw_id", 0, 4), ("mesh_prio", 1, 9), ("mesh_failback_s", 0, 3600))


def whole(v, lo, hi):
    """getNum(): a JSON number that is whole and inside [lo, hi]."""
    return not isinstance(v, bool) and isinstance(v, (int, float)) and float(v).is_integer() and lo <= v <= hi


def mesh_select_from(v):
    """meshSelectFrom(): "auto", "off" or "1"-"4" (any case), or the number 1-4 -> the stored string, or None."""
    if not isinstance(v, bool) and isinstance(v, (int, float)):
        return str(int(v)) if float(v).is_integer() and 1 <= v <= 4 else None
    if not isinstance(v, str):
        return None
    l = v.split("\0")[0].lower()
    return l if l in ("auto", "off", "1", "2", "3", "4") else None


def cjson_print(v):
    """cJSON_PrintUnformatted() of a parsed value (numbers as cJSON prints them, raw UTF-8)."""
    if v is None:
        return "null"
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, (int, float)):
        d = float(v)
        if d != d or d in (float("inf"), float("-inf")):
            return "null"
        if d == int(d) and abs(d) <= 2147483647:
            return str(int(d))
        g = "%.15g" % d
        return g if float(g) == d else "%.17g" % d
    if isinstance(v, str):
        return json.dumps(v.split("\0")[0], ensure_ascii=False)
    if isinstance(v, list):
        return "[" + ",".join(cjson_print(x) for x in v) + "]"
    return "{" + ",".join(json.dumps(k, ensure_ascii=False) + ":" + cjson_print(x) for k, x in v.items()) + "}"


def scpy_text(s, size):
    """scpy(dst, size, s) as the error text shows it: at most size-1 UTF-8 bytes, a split character as U+FFFD."""
    b = s.encode("utf-8")
    if len(b) <= size - 1:
        return s
    out = b[:size - 1].decode("utf-8", errors="ignore")
    return out + "\ufffd" if len(out.encode("utf-8")) < size - 1 else out


def json_val_text(v):
    """jsonValText(): a string's text, a number as %g, else the JSON text cut to 20 bytes."""
    if isinstance(v, str):
        return v.split("\0")[0]
    if not isinstance(v, bool) and isinstance(v, (int, float)):
        return "%g" % v
    return scpy_text(cjson_print(v), 21)


def pre_f3_doc(body):
    """configPreF3Doc(): a whole exported document from firmware without F3."""
    if not all(isinstance(body.get(k), dict) for k in ("sys", "wan", "wifi", "halow")):
        return False
    h = body["halow"]
    return all(k in h for k in ("mode", "lan", "mesh_peers")) and not any(k in h for k in MESH_KEYS)


def udp_forward(c, port):
    """hasEnabledUdpForward()."""
    return any(p.get("enabled", True) and p.get("proto") == "udp" and p.get("ext_port") == port
               for p in c.get("port_forwards") or [])


def parse_mesh(body, new):
    """parseInto()'s mesh keys of the halow block, then (on the result) the pre-F3 and demote rules.
    Returns the error text, or ""."""
    post, h = body.get("halow"), new["halow"]
    for k in MESH_KEYS:   # the merge copied the posted values: parse them from the running config's
        h[k] = copy.deepcopy(CFG["halow"].get(k, h.get(k)))
    post = post if isinstance(post, dict) else {}
    for k, lo, hi in MESH_RANGES:
        if k in post:
            if not whole(post[k], lo, hi):
                return f"{k} must be a whole number between {lo} and {hi}"
            h[k] = int(post[k])
    if "mesh_select" in post:
        v = mesh_select_from(post["mesh_select"])
        if v is None:
            return (f"halow.mesh_select: unknown value '{json_val_text(post['mesh_select'])}' "
                    "(auto, off or a gateway number 1-4)")
        h["mesh_select"] = v
    if pre_f3_doc(body):
        h.update({"mesh_gw_id": 0, "mesh_prio": 5, "mesh_failback_s": 60, "mesh_select": "auto"})
        if "fail_s" not in post:
            h["fail_s"] = 40
    if "mesh_select" not in post and h["mode"] == "mesh_point" and (
            not new["sys"]["dns_proxy"] or udp_forward(new, MESHGW_PORT)):
        h["mesh_select"] = "off"
    return ""


def ip_u32(s):
    try:
        a = [int(x) for x in str(s).split(".")]
        return (a[0] << 24) | (a[1] << 16) | (a[2] << 8) | a[3] if len(a) == 4 else 0
    except ValueError:
        return 0


def mesh_rules(c):
    """validate()'s mesh block and the UDP 5357 reserved port. Returns the error text, or ""."""
    h, s = c["halow"], c["sys"]
    heltec = caps()["max_uplinks"] > 1   # configMeshGwMax()
    numbered = heltec and h["mode"] == "mesh_gw" and h["mesh_gw_id"] >= 1
    follows = heltec and h["mode"] == "mesh_point" and h["mesh_select"] != "off"
    if numbered:
        k, l = h["mesh_gw_id"], h["lan"]
        lo, hi, pre = 100 + 25 * (k - 1), 124 + 25 * (k - 1), f"Mesh gateway {k}: "
        if ip_u32(l["mask"]) != 0xFFFFFF00:
            return pre + "the HaLow LAN must be a /24 (netmask 255.255.255.0)"
        if ip_u32(l["ip"]) & 0xFF != k:
            return pre + f"the router IP must end in .{k}"
        if not l["dhcp"]:
            return pre + "the HaLow DHCP server must be on"
        if ip_u32(l["dhcp_start"]) & 0xFF < lo or ip_u32(l["dhcp_end"]) & 0xFF > hi:
            return pre + f"the DHCP pool must lie inside .{lo}-.{hi}, this gateway's share of the mesh subnet"
        if not l["nat"]:
            return pre + "NAT must be on (mesh points reach the internet through this gateway)"
        if not s["dns_proxy"]:
            return ("Several mesh gateways need the DNS proxy (sys.dns_proxy): mesh points send their DNS queries to "
                    "the gateway they use")
    if follows and not s["dns_proxy"]:
        return ("A mesh point that follows several gateways needs the DNS proxy (sys.dns_proxy), or set "
                "halow.mesh_select to off")
    if (numbered or follows) and udp_forward(c, MESHGW_PORT):
        return (f"port forward: external port {MESHGW_PORT}/udp is used by the router itself (web UI, DNS, DHCP, "
                "mDNS, client-list sharing or mesh gateway announcements)")
    return ""


# Online update (fwupdate.cpp): a check takes 1.5 s; an install downloads for 8 s, writes for 2 s,
# then "restarts" into the new version. --fwup newer|current|offline picks what GitHub answers.
FWUP = {"mode": "newer", "state": "idle", "t": 0.0, "latest": "", "checked": None, "ver": "", "err": "",
        "auto": "", "total": 2_183_424, "board": "rc32"}
FWUP_ASSET = {"rc32": "HaLowRouter-v{}.bin", "xiao": "HaLowRouter-xiao-v{}.bin", "xiaoe": "HaLowRouter-xiao-elecrow-v{}.bin"}


def ver_tuple(v):
    return tuple(int(x) for x in v.split("."))


def fwup_status():
    global FW, START
    f, now = FWUP, time.time()
    if f["state"] == "checking" and now - f["t"] > 1.5:
        if f["mode"] == "offline":
            f.update(state="error", err="cannot connect to GitHub (no internet on the uplink, DNS or TLS failure)")
        else:
            a, b, c = ver_tuple(FW)
            f.update(state="idle", latest=f"{a}.{b}.{c + 1}" if f["mode"] == "newer" else FW, checked=now, err="")
    if f["state"] == "downloading" and now - f["t"] > 8:
        f.update(state="flashing", t=now)
    if f["state"] == "flashing" and now - f["t"] > 2:
        f.update(state="rebooting", t=now)
    elif f["state"] == "rebooting" and now - f["t"] > 3:
        FW, START = f["ver"], now   # back up on the new firmware
        f.update(state="idle")
    done = 0
    if f["state"] == "downloading":
        done = min(f["total"], int(f["total"] * (now - f["t"]) / 8))
    elif f["state"] in ("flashing", "rebooting"):
        done = f["total"]
    newer = bool(f["latest"]) and ver_tuple(f["latest"]) > ver_tuple(FW)
    return {"installed": FW, "board": f["board"], "state": f["state"], "latest": f["latest"], "newer": newer,
            "asset": FWUP_ASSET[f["board"]].format(f["latest"]) if f["latest"] else "",
            "checked_s": None if f["checked"] is None else int(now - f["checked"]),
            "error": f["err"] if f["state"] == "error" else "",
            "installing": f["ver"] if f["state"] in ("downloading", "flashing", "rebooting") else "",
            "done": done, "total": f["total"] if done else 0,
            "auto": {"on": CFG["sys"]["auto_update"], "hour": CFG["sys"]["update_hour"], "clock": True,
                     "last": f["auto"], "skip": ""}}


def fwup_busy():
    return fwup_status()["state"] in ("checking", "downloading", "flashing", "rebooting")


def fwup_check():
    if fwup_busy():
        return 409, {"ok": False, "error": "an update check or install is already running"}
    FWUP.update(state="checking", t=time.time())
    return 200, fwup_status()


def fwup_install(ver):
    s = fwup_status()
    if not re.fullmatch(r"\d+\.\d+\.\d+", ver or ""):
        return 400, {"ok": False, "error": "version must look like 1.3.1"}
    if not s["latest"]:
        return 409, {"ok": False, "error": "check for updates first"}
    if ver != s["latest"]:
        return 409, {"ok": False, "error": f"v{ver} is not the newest stable release ({s['latest']})"}
    if ver_tuple(ver) <= ver_tuple(FW):
        return 409, {"ok": False, "error": f"v{ver} is not newer than this firmware ({FW})"}
    if fwup_busy():
        return 409, {"ok": False, "error": "an update check or install is already running"}
    FWUP.update(state="downloading", t=time.time(), ver=ver)
    return 200, fwup_status()


def blocked_rules(c):
    """wifi.blocked (config.cpp getBlocked): up to 32 MAC addresses, upper case, repeated ones once."""
    a = c["wifi"].get("blocked", [])
    if not isinstance(a, list):
        return "wifi.blocked must be a list of MAC addresses"
    if len(a) > 32:
        return "wifi.blocked: at most 32 devices"
    for m in a:
        if not isinstance(m, str) or not re.fullmatch(r"[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}", m) or int(m[:2], 16) & 1 or not re.search("[1-9A-Fa-f]", m):
            return f"wifi.blocked: {json_val_text(m)} is not a device's MAC address (AA:BB:CC:DD:EE:FF)"
    c["wifi"]["blocked"] = list(dict.fromkeys(m.upper() for m in a))
    return ""


def isolate_rules(c):
    """*.lan.isolate: a boolean (getBool: anything else keeps what was), and one way to the web UI must stay (validate())."""
    on = {"eth": ("lan",), "wifi": ("ap", "apsta"), "halow": ("ap", "mesh_gw"), "usb": ("lan",)}
    for k in on:
        if not isinstance(c[k]["lan"].get("isolate", False), bool):
            c[k]["lan"]["isolate"] = CFG[k]["lan"].get("isolate", False)
    lans = [c[k]["lan"] for k, m in on.items() if c[k]["mode"] in m]
    if lans and all(x.get("isolate") for x in lans) and not (uplinks(c) and c["sys"]["remote_admin"]) and \
            not (c["usb"]["mode"] == "wan" and c["usb"].get("wan_admin")):
        return "Every LAN is isolated and remote admin is off: the web UI would be unreachable"
    return ""


def apply_config(body):
    """POST /api/config: the body merged onto the running config, the firmware's legacy-key
    precedence (configParse), its uplink-count rules, the BASE list's rules and the mesh gateway rules.
    Returns the error text, or "" when saved."""
    new = copy.deepcopy(CFG)
    merge(new, body)
    new.pop("rev", None)   # GET's rev names the saved config; a document posted back carries it, ignored
    # secrets (config.cpp netPassIn / plainSecretIn): "" keeps the saved one, the open flags say open
    for sec, k, ok in SECRETS + [("lora.link", "key", None)]:
        bo, no, co = body, new, CFG
        for part in sec.split("."):
            bo = bo.get(part) if isinstance(bo, dict) else None
            no, co = no.get(part, {}), co.get(part, {})
        bo = bo if isinstance(bo, dict) else {}
        v, open_ = bo.get(k), bo.get(ok) if ok else None
        if v is not None and not isinstance(v, str):
            return f"{sec}.{k} must be a string (an encrypted value needs a signed request)"
        for x in (k + "_set", k + "_clear", ok):
            no.pop(x, None)
        if v:
            if open_ is True:
                return f"{sec}.{ok} is true but {sec}.{k} is set: send one of them"
            if not ok and bo.get(k + "_clear") is True:
                return f"{sec}.{k}_clear is true but {sec}.{k} is set: send one of them"
            no[k] = v
        elif open_ is True:
            no[k] = ""
        elif open_ is False and not co.get(k):
            return f"{sec}.{k} is required: the network is open now (send a password, or {sec}.{ok} true)"
        elif not ok and bo.get(k + "_clear") is True:   # lora.link.key_clear: back to "derived from the HaLow network"
            no[k] = ""
        else:
            no[k] = co.get(k, "")
    err = parse_bases(body.get("halow"), new["halow"])   # parseInto reads halow before the legacy wan keys
    if err:
        return err
    err = parse_mesh(body, new)
    if err:
        return err
    ub = body.get("usb") if isinstance(body.get("usb"), dict) else {}
    if "mode" in ub:   # usbModeFrom: case-insensitive
        if not isinstance(ub["mode"], str):
            return "usb.mode must be a string"
        if ub["mode"].lower() not in ("off", "lan", "wan"):
            return f"usb.mode: unknown value '{ub['mode']}' (off, lan or wan)"
        new["usb"]["mode"] = ub["mode"].lower()
    for k in ("offer_gateway", "wan_admin"):   # getBool: only a JSON boolean changes it
        if not isinstance(ub.get(k, False), bool):
            new["usb"][k] = CFG["usb"].get(k, True)
    if new["usb"]["mode"] not in caps()["usb_modes"]:   # validate(): configUsbModeAllowed, before the uplink count
        return "USB uplink needs the Heltec HaLow backend"
    hb = body.get("halow")
    if isinstance(new.get("halow"), dict) and isinstance(hb, dict) and not isinstance(hb.get("ap_isolate", False), bool):
        new["halow"]["ap_isolate"] = CFG["halow"]["ap_isolate"]   # getBool: only a JSON boolean changes it
    err = blocked_rules(new) or isolate_rules(new)
    if err:
        return err
    w, given = new["wan"], body.get("wan") if isinstance(body.get("wan"), dict) else {}
    w["order"] += [x for x in UL_ORDER if x not in w["order"]]
    ifs_given = given.get("ifs") if isinstance(given.get("ifs"), dict) else {}
    legacy_given = any(k in given for k in UL_KEYS)
    ul, old = uplinks(new), uplinks(CFG)
    p = ul[0] if ul else None
    # the running config's legacy block is the USB uplink's, also after the unit had no uplink for a while (1.10.2)
    from_usb = old[0] == "usb" if old else (not CFG["wan"]["dhcp"] and all(CFG["wan"][k] == CFG["wan"]["ifs"]["usb"][k] for k in UL_KEYS))
    if p and p not in ifs_given:
        if legacy_given:   # old tools: the legacy keys address the primary (not the USB link's block handed back)
            if p == "usb" or not from_usb or any(w[k] != CFG["wan"][k] for k in UL_KEYS):
                w["ifs"][p] = {k: w[k] for k in UL_KEYS}
        # a single WAN moved to another interface; never onto USB (the phone's subnet is its own)
        elif p != (old[0] if old else None) and len(old) <= 1 and len(ul) == 1 and p != "usb" and not from_usb:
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
            if p != "usb" and not from_usb:
                w["ifs"][p] = dict(was)   # the one WAN moved, neither copy changed (USB keeps its own)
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
            if x != "usb":   # not for USB, as the move-along above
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
    sb = body.get("sys") if isinstance(body.get("sys"), dict) else {}
    if "update_hour" in sb:
        if not whole(sb["update_hour"], 0, 23):
            return "update_hour must be a whole number between 0 and 23"
        new["sys"]["update_hour"] = int(sb["update_hour"])
    if not isinstance(sb.get("auto_update", False), bool):
        new["sys"]["auto_update"] = CFG["sys"]["auto_update"]   # getBool: only a JSON boolean changes it
    err = bases_rules(new) or mesh_rules(new)
    if err:
        return err
    if isinstance(sb.get("admin_pass"), str) and sb["admin_pass"]:   # empty = unchanged
        ADMIN_PASS[0] = sb["admin_pass"]
    new["sys"]["admin_pass"] = ""
    if isinstance(sb.get("mgmt_parent_pair"), bool):
        new["sys"]["mgmt_parent_pair"] = sb["mgmt_parent_pair"]
    CFG.clear()
    CFG.update(new)
    MGMT["rev"] = "%016x" % (int(MGMT["rev"], 16) * 6364136223846793005 % (1 << 64))   # a new rev for a new saved config
    return ""


USB_TEMPLATE = dict(WAN_ADDR)   # wanTemplate()


def mgmt_status():
    """sys.mgmt, sys.config_pending, sys.restart_pending and sys.rev (mgmt.cpp, cfgsafe.cpp)."""
    up = time.time() - START
    left = max(0, int(30 * 60 - up)) if not MGMT["armed"] else max(0, int(MGMT["armed"] + 1800 - time.time()))
    blocked = ("paired" if MGMT["paired"] else "disabled" if not CFG["sys"].get("mgmt_parent_pair", True) else
               "expired" if not left else "default_pass" if ADMIN_PASS[0] == "admin" else
               "default_halow" if CFG["halow"]["ssid"] == "HaLowRouter" or CFG["halow"]["pass"] == "halowrouter" else "")
    p = MGMT["pending"]
    if p and p["started"] and time.time() >= p["due"]:   # no confirm in time: reverted (the mock keeps the values)
        MGMT["pending"] = p = None
    return {"mgmt": {"paired": MGMT["paired"], "kid": MGMT["kid"], "auth_fail": MGMT["auth_fail"],
                     "last_ok_s": 7 if MGMT["paired"] else None, "fm": SAMPLE_MAC[BOARD].replace(":", ""),
                     "parent_pair": {"enabled": CFG["sys"].get("mgmt_parent_pair", True), "open": not blocked,
                                     "remaining_s": left, "blocked": blocked},
                     "tunnel": TUNNEL_STATUS},
            "config_pending": None if not p else {"rev": p["rev"], "prev_rev": p["prev_rev"], "boots": 1, "confirm_s": p["confirm_s"],
                                                  "remaining_s": max(0, int(p["due"] - time.time())), "live": False, "started": True},
            "restart_pending": False, "rev": MGMT["rev"], "boot": BOOT_ID}


def config_json(export=False):
    """GET /api/config as configToJson() writes it: a USB uplink that was never used (USB not in "wan" mode,
    last in wan.order, its address block the template) is left out of wan.order and wan.ifs, so that
    firmware up to 1.5.0, which knows three uplinks, still reads a backup or a downgraded unit's config.
    The secrets are "" with their *_set flags unless export (a LAN export); "rev" names the saved config."""
    c, w = copy.deepcopy(CFG), CFG["wan"]
    if c["usb"]["mode"] != "wan" and w["order"][-1:] == ["usb"] and \
            all(w["ifs"]["usb"].get(k) == v for k, v in USB_TEMPLATE.items()):
        c["wan"]["order"] = [x for x in w["order"] if x != "usb"]
        c["wan"]["ifs"].pop("usb")
    for sec, k, ok in SECRETS + [("lora.link", "key", None)]:
        o = c
        for part in sec.split("."):
            o = o.get(part, {})
        v = o.get(k, "")
        if not export:
            o[k], o[k + "_set"] = "", v != ""
        if ok:
            o[ok] = v == ""
    if export:
        c["sys"]["admin_pass"] = ADMIN_PASS[0]
    return {"rev": MGMT["rev"], **c}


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
        elif u.path == "/api/gps":
            self._json(status()["gps"])
        elif u.path == "/api/gps/raw":
            on = CFG.get("gps", {}).get("enabled")
            self._json({"lines": ["$GNRMC,120000.000,A,3746.16400,N,12229.17200,W,0.00,,081226,,,A,V*01",
                                  "$GPTXT,01,01,01,ANTENNA OK*35"] if on else []})
        elif u.path == "/api/lora/ping":   # one peer answers every ping (lora.cpp's reply format)
            if not CFG.get("lora", {}).get("enabled"):
                self._json({"error": "LoRa is disabled (lora.enabled)"}, 400)
            else:
                n = int(q.get("count", ["1"])[0])
                self._json({"replies": [{"seq": i + 1, "from": "halow-router-9a1c", "rtt_ms": 402 + 7 * i, "rssi": -48.5,
                                         "snr": 11.25, "peer_rssi": -47, "peer_snr": 11.5} for i in range(n)],
                            "sent": n, "received": n, "avg_rtt_ms": 409})
        elif u.path == "/api/config":
            self._json(config_json(q.get("export", [""])[0] == "1"))
        elif u.path == "/api/mgmt":   # open: the unit's identity and a nonce (signatures are not modelled)
            st = mgmt_status()["mgmt"]
            pp = st["parent_pair"]
            self._json({"api": 1, "fw": FW, "board": BOARD, "fm": st["fm"], "paired": st["paired"], "kid": st["kid"],
                        "boot": "1a2b3c4d", "nonce": "%024x" % int(time.time() * 1e6),
                        "parent_pair": {"enabled": pp["enabled"], "open": pp["open"], "remaining_s": pp["remaining_s"] if pp["open"] else 0}})
        elif u.path == "/api/fwup":
            self._json(fwup_status())
        elif u.path == "/api/channels":
            self._json({"channels": channels(q.get("region", ["US"])[0])})
        elif u.path == "/api/scan/halow" and q.get("async", [""])[0] == "1":
            code, reply = scan_async(q.get("start", [""])[0] == "1")
            self._json(reply, code)
        elif u.path == "/api/scan/halow":
            if base_move_busy(time.time()):
                self._json({"results": [], "error": MOVE_BUSY})
            else:
                time.sleep(1)
                self._json({"results": halow_scan_rows(False)})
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
        if u.path == "/api/gps/probe":   # gps.cpp gpsProbe
            if not CFG.get("gps", {}).get("enabled"):
                return self._json({"error": "GPS is off (gps.enabled)"}, 409)
            return self._json({"ok": True})
        if u.path == "/api/gps/position":
            try:
                err = gps_host_set(json.loads(body or b"null"))
            except ValueError:
                err = gps_host_set(None)
            return self._json({"ok": False, "error": err} if err else {"ok": True}, 400 if err else 200)
        if u.path in ("/api/lora/cmd", "/api/lora/advert"):   # lora.cpp's link command / MeshCore advert
            lc = CFG.get("lora", {})
            want = "link" if u.path == "/api/lora/cmd" else "meshcore"
            if not lc.get("enabled") or lc.get("mode", "ping") != want:
                return self._json({"error": f"needs lora.mode {want}"}, 409)
            if want == "meshcore":
                return self._json({"ok": True})
            f = urllib.parse.parse_qs(body.decode())
            peer, cmd = f.get("peer", [""])[0], f.get("cmd", [""])[0]
            reply = {"status": "HaLow down, uplink down, up 5400 s, fw 1.3.0", "reboot": "rebooting",
                     "halow": "HaLow reconnecting"}.get(cmd)
            if not reply:
                return self._json({"error": "command must be status, reboot or halow"}, 409)
            return self._json({"peer": "barn-remote" if peer == "77C4A1" else "halow-router-9a1c", "node_id": peer,
                               "command": cmd, "ok": True, "reply": reply, "rtt_ms": 38, "rssi": -91.0})
        if u.path == "/api/config/confirm":   # cfgsafe.cpp cfgsafeConfirm
            p, rev = MGMT["pending"], q.get("rev", [""])[0]
            if not rev:
                return self._json({"ok": False, "error": "rev missing (POST /api/config/confirm?rev=<the new rev>)"}, 400)
            if not p:
                ok = rev == MGMT["rev"]
                return self._json({"ok": ok, ("msg" if ok else "error"): "nothing pending: this config is already kept" if ok else "nothing to confirm", "rev": MGMT["rev"]}, 200 if ok else 409)
            if rev != p["rev"]:
                return self._json({"ok": False, "error": "rev mismatch: the pending change is " + p["rev"], "rev": MGMT["rev"]}, 409)
            MGMT["pending"] = None
            return self._json({"ok": True, "msg": "confirmed", "rev": MGMT["rev"]})
        if u.path == "/api/config/revert":
            if not MGMT["pending"]:
                return self._json({"ok": False, "error": "nothing pending"}, 409)
            MGMT["rev"] = MGMT["pending"]["prev_rev"]
            MGMT["pending"] = None
            return self._json({"ok": True, "msg": "reverted", "reboot": False, "rev": MGMT["rev"]})
        if u.path == "/api/config/check":   # configCheckJson: the same parse and rules, nothing saved
            keep = (copy.deepcopy(CFG), ADMIN_PASS[0], MGMT["rev"])
            try:
                err = apply_config(json.loads(body or b"{}"))
            except ValueError as e:
                err = f"malformed JSON ({e})"
            CFG.clear()
            CFG.update(keep[0])
            ADMIN_PASS[0], MGMT["rev"] = keep[1], keep[2]
            return self._json({"ok": not err, "errors": [err] if err else [], "warnings": [], "rev": MGMT["rev"]})
        if u.path == "/api/mgmt/arm":
            MGMT["armed"] = time.time()
            st = mgmt_status()["mgmt"]["parent_pair"]
            return self._json({"ok": True, "open": st["open"], "remaining_s": st["remaining_s"], "blocked": st["blocked"]})
        if u.path == "/api/mgmt/unpair":
            MGMT.update(paired=False, kid=None)
            TUNNEL_STATUS.update(leases=0, conns=0, port=0, list=[])
            return self._json({"ok": True, "msg": "unpaired", "reboot": False})
        if u.path == "/api/mgmt/tunnel/close":   # a LAN admin: every lease (1.10)
            n = TUNNEL_STATUS["leases"]
            TUNNEL_STATUS.update(leases=0, conns=0, port=0, list=[])
            return self._json({"ok": True, "closed": n})
        if u.path == "/api/mgmt/tunnel":
            return self._json({"ok": False, "error": "only a signed request opens a tunnel"}, 403)
        if u.path == "/api/config":
            if MGMT["pending"]:
                return self._json({"ok": False, "error": "pending_confirm", "rev": MGMT["pending"]["rev"],
                                   "msg": "a config change waits for its confirm (POST /api/config/confirm or /api/config/revert)"}, 409)
            was = copy.deepcopy(CFG)
            try:
                err = apply_config(json.loads(body or b"{}"))
            except ValueError as e:
                return self._json({"ok": False, "error": f"bad JSON: {e}"}, 400)
            if err:
                return self._json({"ok": False, "error": err}, 400)
            # only live settings changed (halow.ap_isolate, wifi.blocked, sys.auto_update, sys.update_hour): applied at
            # once, no restart (configSaveJson)
            live = [("halow", "ap_isolate"), ("wifi", "blocked"), ("sys", "auto_update"), ("sys", "update_hour")]
            if any(was[s][k] != CFG[s][k] for s, k in live):
                for s, k in live:
                    was[s][k] = CFG[s][k]
                if was == CFG:
                    return self._json({"ok": True, "msg": "saved and applied", "reboot": False})
            MW["pin"] = ""   # a unit restarts to apply
            MG.update(pin=0, sel=0, switches=0, last=None)
            mb_reset()
            self._json({"ok": True, "msg": "saved", "reboot": False})
        elif u.path == "/api/fwup/check":
            code, reply = fwup_check()
            self._json(reply, code)
        elif u.path == "/api/fwup/install":
            code, reply = fwup_install(q.get("version", [""])[0])
            self._json(reply, code)
        elif u.path == "/api/uplink/use":
            code, reply = use_uplink(q.get("iface", [""])[0])
            self._json(reply, code)
        elif u.path == "/api/mesh/use":
            code, reply = mesh_use(q.get("gw", [""])[0])
            self._json(reply, code)
        elif u.path == "/api/halow/switch":
            code, reply = base_switch(q.get("to", [""])[0])
            self._json(reply, code)
        elif u.path == "/api/mock/base":   # mock only: the selector paused by its crash guard or flap limiter
            paused = q.get("paused", ["none"])[0]
            if paused not in ("crash_guard", "flap", "none"):
                return self._json({"ok": False, "error": "paused must be crash_guard, flap or none"}, 400)
            MB["paused"] = "" if paused == "none" else paused
            self._json({"ok": True, "paused": MB["paused"] or None})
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
                MG.update(pin=0, sel=0, switches=0, last=None)
                mb_reset()
            self._json({"ok": True, "msg": "ok", "reboot": False})


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--board", choices=sorted(CAPS), default="rc32")
    ap.add_argument("--backend", choices=["heltec", "morse"], default="heltec",
                    help="HaLow backend of an rc32 (the XIAO always runs morse)")
    ap.add_argument("--fwup", choices=["newer", "current", "offline"], default="newer",
                    help="what the online update check finds: a newer release, this version, or no internet")
    ap.add_argument("--multiwan", action="store_true", help="remote unit with a Wi-Fi backup uplink (rc32, heltec)")
    ap.add_argument("--no-eth", action="store_true", help="the Ethernet chip does not answer")
    ap.add_argument("--multibase", action="store_true", help="remote unit (HaLow client) with two BASEs (any board)")
    ap.add_argument("--bignet", action="store_true", help="larger network in /api/clients (several routers, every link type)")
    ap.add_argument("--mesh", choices=["gw", "point"], help="several gateways on one mesh: numbered gateway 1, or a mesh point")
    ap.add_argument("--mesh-conflict", action="store_true", help="with --mesh: gateway 3 announces number 1")
    ap.add_argument("--mgmt", action="store_true",
                    help="paired with a management server, a change waiting for its confirm (the Keep these settings? banner)")
    ap.add_argument("--usb-wan", action="store_true",
                    help="the uplink is a phone on the USB port (usb.mode wan, static 10.48.1.2/24), Ethernet off (rc32, heltec)")
    a = ap.parse_args()
    BOARD = a.board
    FWUP.update(mode=a.fwup, board=BOARD)
    BACKEND = "morse" if BOARD == "xiao" else a.backend
    MULTIWAN, NO_ETH, MULTIBASE, BIGNET = a.multiwan, a.no_eth, a.multibase, a.bignet
    MESH, MESH_CONFLICT = a.mesh, a.mesh_conflict
    USB_WAN = a.usb_wan
    MGMT_WORLD = a.mgmt
    if MGMT_WORLD:   # paired; the server's last change (rev 7c41...) waits for its confirm, 4 minutes left
        MGMT.update(paired=True, kid="ba7d4e6aec199216", pending={"rev": "7c41e09ab2d35f18", "prev_rev": MGMT["rev"],
                                                                   "confirm_s": 300, "started": True, "due": time.time() + 240})
        MGMT["rev"] = "7c41e09ab2d35f18"
        ADMIN_PASS[0] = "not-the-default"
        CFG["halow"].update({"ssid": "FarmNet", "pass": "farmnet-halow-key"})
        TUNNEL_STATUS.update(leases=1, conns=1, refused=2, bytes_in=48211, bytes_out=1270233, opened=9, port=8080,
                             list=[{"from": "192.168.170.100", "expires_s": 212, "conns": 1}])
    if USB_WAN and BACKEND != "heltec":
        ap.error("--usb-wan needs an rc32 with the heltec backend (USB uplink needs the Heltec HaLow backend)")
    if MESH and (BACKEND != "heltec" or MULTIWAN or MULTIBASE):
        ap.error("--mesh needs an rc32 with the heltec backend, without --multiwan / --multibase")
    if MESH_CONFLICT and not MESH:
        ap.error("--mesh-conflict needs --mesh")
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
    if MESH == "gw":   # Quick Setup "Mesh gateway", gateway 1 with Fill IP and pool
        CFG["halow"].update({"mode": "mesh_gw", "mesh_gw_id": 1, "mesh_prio": 5})
        CFG["halow"]["lan"].update({"ip": "192.168.150.1", "mask": "255.255.255.0", "dhcp": True,
                                    "dhcp_start": "192.168.150.100", "dhcp_end": "192.168.150.124", "nat": True})
        CFG["sys"]["dns_proxy"] = True
        CFG["port_forwards"] = [{"enabled": True, "name": "camera", "proto": "tcp", "ext_port": 8554,
                                 "ip": "192.168.150.20", "port": 554}]
    elif MESH == "point":   # Quick Setup "Mesh point": HaLow mesh uplink, Ethernet LAN + Wi-Fi AP
        CFG["sys"].update({"hostname": "halow-router-dd60", "dns_proxy": True})
        CFG["eth"].update({"mode": "lan", "lan": lan(120)})
        CFG["wifi"]["lan"] = {**lan(105), "dhcp_end": "192.168.105.150"}
        CFG["halow"].update({"mode": "mesh_point", "mesh_select": "auto"})
        CFG["port_forwards"] = []
    if USB_WAN:   # SegAP "Phone is the router": USB is the uplink with the phone's static link address
        if not MULTIWAN:
            CFG["eth"]["mode"] = "off"
        CFG["usb"].update({"mode": "wan", "wan_admin": True})
        CFG["wan"]["ifs"]["usb"] = {**WAN_ADDR, "dhcp": False, "ip": "10.48.1.2", "mask": "255.255.255.0",
                                    "gw": "10.48.1.1", "dns1": "1.1.1.1", "dns2": "8.8.8.8"}
        if not MULTIWAN:   # the one uplink: the top-level wan keys are its copy
            CFG["wan"].update(CFG["wan"]["ifs"]["usb"])
        CFG["sys"]["dns_proxy"] = True
    if MULTIBASE:   # a HaLow client of House (ch 28) and Barn (ch 44), Ethernet as a LAN
        if BOARD == "rc32" and BACKEND == "heltec" and not MULTIWAN:
            CFG["eth"].update({"mode": "lan", "lan": lan(120)})
            CFG["wifi"]["lan"] = {**lan(105), "dhcp_end": "192.168.105.150"}
            CFG["port_forwards"] = []
        CFG["halow"].update({"mode": "sta", "bases": [AIR[0]["bssid"], AIR[1]["bssid"], "", ""],
                             "base_names": ["House", "Barn", "", ""]})
        CFG["sys"]["dns_proxy"] = True
        print(f"mock: halow.base has the {mb_keys_assert()} paths of tests/halow_base_keys.json")
    print(f"mock UI on http://localhost:{a.port}/")
    http.server.ThreadingHTTPServer(("127.0.0.1", a.port), H).serve_forever()
