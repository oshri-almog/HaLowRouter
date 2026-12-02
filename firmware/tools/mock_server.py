#!/usr/bin/env python3
"""Serve web/index.html with a fake JSON API so the UI can be developed (and screenshotted) on a PC.

    python firmware/tools/mock_server.py            ->  http://localhost:8080/
    python firmware/tools/mock_server.py --port 9000

The sample data describes a "base" unit: Ethernet (W5500 hat) WAN to a home router, a 2.4 GHz
Wi-Fi AP for phones and laptops, and a HaLow AP with one remote unit associated. Values are modelled
on status output from real RC32 units.
"""
import argparse
import copy
import http.server
import json
import pathlib
import re
import time
import urllib.parse

ROOT = pathlib.Path(__file__).resolve().parent.parent
START = time.time() - 3 * 3600 - 17 * 60


def lan(net, nat=True):
    return {"ip": f"192.168.{net}.1", "mask": "255.255.255.0", "dhcp": True, "dhcp_start": f"192.168.{net}.100",
            "dhcp_end": f"192.168.{net}.199", "lease_min": 120, "nat": nat}


CFG = {
    "sys": {"hostname": "halow-router-ddc4", "admin_user": "admin", "admin_pass": "", "ntp": "pool.ntp.org",
            "tz": "UTC0", "remote_admin": False, "dns_proxy": True, "dns1": "0.0.0.0", "dns2": "0.0.0.0",
            "wan_watchdog_min": 0, "mdns": True},
    "wan": {"dhcp": True, "ip": "192.168.1.2", "mask": "255.255.255.0", "gw": "192.168.1.1", "dns1": "1.1.1.1",
            "dns2": "8.8.8.8"},
    "eth": {"mode": "wan", "chip": "auto", "lan": lan(110),
            "pins": {"cs": 42, "sck": 41, "mosi": 40, "miso": 38, "rst": 39, "int": 4}, "spi_mhz": 20},
    "wifi": {"mode": "ap", "ap_ssid": "HaLowRouter-DDC4", "ap_pass": "halowsetup", "ap_channel": 6,
             "ap_hidden": False, "ap_max_clients": 8, "lan": lan(4), "sta_ssid": "", "sta_pass": "",
             "tx_power_qdbm": 0},
    "halow": {"mode": "ap", "region": "US", "ssid": "HaLowRouter", "pass": "halowrouter", "channel": 28, "bw": 8,
              "max_stas": 8, "tx_power_dbm": 0, "beacon_tu": 0, "dtim": 0, "lan": lan(150),
              "mesh_peers": ["", "", "", ""]},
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


def status():
    up = int(time.time() - START)
    return {
        "sys": {"fw": "1.1.0", "hostname": CFG["sys"]["hostname"], "uptime": up, "heap_free": 126831,
                "heap_min": 66855, "psram_free": 8345552, "cpu_mhz": 240, "reset_reason": "power-on",
                "temp_c": 47.2, "time": int(time.time())},
        "wan": {"iface": "eth", "up": True, "proto": "dhcp", "ip": "192.168.1.57", "mask": "255.255.255.0",
                "gw": "192.168.1.1", "dns1": "192.168.1.1", "dns2": "8.8.8.8", "down_s": 0},
        "eth": {"mode": "wan", "present": True, "chip": "w5500", "link_detect": True, "link": True, "speed": 100, "full_duplex": True,
                "mac": "2A:84:85:9D:DD:C7", "ip": "192.168.1.57"},
        "wifi": {"mode": "ap", "ap_ssid": CFG["wifi"]["ap_ssid"], "ap_mac": "2A:84:85:9D:DD:C4", "ap_ip": "192.168.4.1",
                 "ap_channel": 6, "clients": [{"mac": "DA:64:0C:CC:51:6F", "rssi": -41},
                                              {"mac": "3C:22:FB:10:7A:02", "rssi": -63}]},
        "halow": {"mode": "ap", "started": True, "connected": True, "mac": "7A:72:64:ED:DD:C4",
                  "ip": "192.168.150.1", "region": "US", "morselib": "2.10.4-esp32", "morse_fw": "1.17.6",
                  "ssid": "HaLowRouter", "bssid": "7A:72:64:ED:DD:C4", "channel": 28, "bw": 8, "freq_khz": 916000,
                  "clients": [{"mac": "78:72:64:ED:DD:60", "aid": 1, "state": "authorized", "rssi": -58,
                               "noise": -91, "bw": 8, "last_seen_ms": 40}]},
        "lans": [{"iface": "wifi", "up": True, "ip": "192.168.4.1", "mask": "255.255.255.0", "dhcp": True,
                  "nat": True, "nat_active": True},
                 {"iface": "halow", "up": True, "ip": "192.168.150.1", "mask": "255.255.255.0", "dhcp": True,
                  "nat": True, "nat_active": True}],
        "port_forwards": [
            {"listening": True, "sessions": 1, "conns": 42, "pkts_in": 3810, "pkts_out": 3807, "pkts_back": 5122,
             "errors": 0},
            {"listening": True, "sessions": 0, "conns": 3, "pkts_in": 950, "pkts_out": 950, "pkts_back": 20411,
             "errors": 0},
            {"listening": False, "sessions": 0, "conns": 0, "pkts_in": 0, "pkts_out": 0, "pkts_back": 0, "errors": 0},
        ],
        "leases": [{"iface": "halow", "mac": "78:72:64:ED:DD:60", "ip": "192.168.150.100", "age_s": 2519},
                   {"iface": "wifi", "mac": "DA:64:0C:CC:51:6F", "ip": "192.168.4.100", "age_s": 2055},
                   {"iface": "wifi", "mac": "3C:22:FB:10:7A:02", "ip": "192.168.4.101", "age_s": 611}],
    }


LOG = """12-01 21:18:28 HaLowRouter 1.1.0 booting (reset: 1)
12-01 21:18:29 config: loaded (1275 bytes)
12-01 21:18:29 net: WAN=eth eth=wan wifi=ap halow=ap
12-01 21:18:29 eth: W5500 probe VERSIONR=0x04 (ok)
12-01 21:18:29 eth: WAN DHCP client
12-01 21:18:30 halow: AP 'HaLowRouter' region US ch 28 bw 8 MHz -> ok
12-01 21:18:30 nat: NAPT enabled on halow LAN (192.168.150.1)
12-01 21:18:30 nat: NAPT enabled on wifi LAN (192.168.4.1)
12-01 21:18:30 wifi: AP DHCP server 192.168.4.100 - 192.168.4.199 (ok)
12-01 21:18:30 wifi: AP 'HaLowRouter-DDC4' ch 6, 192.168.4.1/255.255.255.0
12-01 21:18:30 dns: proxy listening on LAN addresses, port 53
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
            self._send(LOG.encode(), "text/plain")
        else:
            self.send_error(404)

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n)
        if self.path.startswith("/api/config"):
            try:
                merge(CFG, json.loads(body or b"{}"))
            except ValueError as e:
                return self._json({"ok": False, "error": f"bad JSON: {e}"}, 400)
            self._json({"ok": True, "msg": "saved", "reboot": False})
        else:
            self._json({"ok": True, "msg": "ok", "reboot": False})


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    a = ap.parse_args()
    print(f"mock UI on http://localhost:{a.port}/")
    http.server.ThreadingHTTPServer(("127.0.0.1", a.port), H).serve_forever()
