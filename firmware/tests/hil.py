#!/usr/bin/env python3
"""Hardware-in-the-loop tests for HaLowRouter.

Topology:
  PC --USB serial--> BASE (COM18) and REMOTE (COM5)
  PC --adb--> Android phone joined to BASE's 2.4 GHz AP (192.168.4.x)
  BASE: Wi-Fi client uplink (WAN) + Wi-Fi AP 192.168.4.1 + HaLow AP 192.168.150.1
  REMOTE: HaLow client uplink (WAN, DHCP from BASE, e.g. 192.168.150.100) + Wi-Fi AP 192.168.5.1
  phone relays (started by this script: `adb shell nc -L ...` + `adb forward`):
                 PC:18082 -> 192.168.4.1:80    (BASE web)
                 PC:18081 -> <REMOTE's HaLow IP>:80 (REMOTE web, across HaLow; the IP is read from
                             REMOTE's console, other HaLow stations may hold .100)
  With more than one adb device, set ANDROID_SERIAL to the phone joined to BASE's AP.

  python tests/hil.py [group ...]
  groups: api validate net dns clients fwd halow wifi sys ota stress usb

Bench settings (environment):
  ANDROID_SERIAL    the phone, when more than one adb device is connected
  HIL_BASE_AP_PASS  BASE's Wi-Fi AP password for the phone's shell join (default: the factory one)
  HIL_ETH=w5100     a W5100 module is wired to REMOTE (checked in "net", restored at 8 MHz SPI
                    on a 169.254.1.1/16 LAN after the factory-reset test)

USB network adapter (group "usb", skipped unless HIL_USB=1): the unit under test has
usb.mode=lan and its USB-C port is plugged into the machine running this script.
  HIL_USB_IP   router address on the USB LAN (default 192.168.170.1)
  HIL_USB_COM  optional: the composite device's CDC-ACM serial port (console checks)
"""
import socket
import base64
import gzip
import json
import os
import random
import re
import struct
import subprocess
import sys
import time

import requests
import serial

AUTH = ("admin", "admin")
XRW = {"X-Requested-With": "hil"}
RESULTS = []
HERE = os.path.dirname(os.path.abspath(__file__))


# ---------------------------------------------------------------------------
# infrastructure
# ---------------------------------------------------------------------------

def record(name, ok, detail=""):
    RESULTS.append((name, "PASS" if ok is True else ("FAIL" if ok is False else ok), detail))
    tag = {True: "PASS", False: "FAIL"}.get(ok, ok)
    print(f"[{tag:7}] {name}" + (f"  -- {detail}" if detail != "" else ""), flush=True)


def check(name, fn):
    try:
        r = fn()
        if isinstance(r, tuple):
            record(name, r[0], r[1])
        else:
            record(name, bool(r))
    except Exception as e:  # noqa: BLE001
        record(name, False, f"{type(e).__name__}: {e}")


class Router:
    def __init__(self, name, com, port, lan_ip):
        self.name, self.com, self.port, self.lan_ip = name, com, port, lan_ip
        self.url = f"http://127.0.0.1:{port}"
        self.auth = AUTH

    # --- HTTP through the phone relay (always with the CSRF header, like the UI)
    def get(self, path, auth=True, timeout=20, csrf=True, **kw):
        h = dict(XRW) if csrf else {}
        h.update(kw.pop("headers", {}))
        return requests.get(self.url + path, auth=self.auth if auth else None, timeout=timeout, headers=h, **kw)

    def post(self, path, data=b"", csrf=True, auth=True, timeout=30, **kw):
        h = dict(XRW) if csrf else {}
        h.update(kw.pop("headers", {}))
        return requests.post(self.url + path, data=data, headers=h, auth=self.auth if auth else None,
                             timeout=timeout, **kw)

    def status(self):
        return self.get("/api/status").json()

    def config(self):
        return self.get("/api/config").json()

    def apply(self, patch, wait=True, timeout=90):
        """POST a partial config (reboots) and wait until the web API answers again."""
        r = self.post("/api/config", json.dumps(patch))
        if r.status_code != 200:
            raise RuntimeError(f"{self.name} config rejected: {r.text}")
        if wait:
            time.sleep(6)
            if self is BASE:
                time.sleep(10)
                phone_join_base()
                st = self.wait_up(timeout)
                # REMOTE re-associates over HaLow after every BASE reboot; tests that go
                # through it must not start before that (as a real user would wait)
                try:
                    if REMOTE.serial_json("config")["halow"]["mode"] in ("sta", "mesh_point"):
                        remote_link(120)
                        time.sleep(5)
                except Exception:  # noqa: BLE001
                    pass
                return st
            return self.wait_up(timeout)
        return True

    def wait_up(self, timeout=90, cond=None):
        end = time.time() + timeout
        fails = 0
        while time.time() < end:
            try:
                s = self.status()
                if cond is None or cond(s):
                    return s
            except Exception:  # noqa: BLE001
                fails += 1
                if fails % 5 == 0:      # relay path down: the phone may have left BASE's AP
                    try:
                        phone_join_base(60)
                    except Exception:  # noqa: BLE001
                        pass
            time.sleep(3)
        raise TimeoutError(f"{self.name} not reachable / condition not met in {timeout}s")

    # --- serial console
    def serial(self, cmd, wait=2.5):
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = self.com, 115200, 0.2
        s.dtr = s.rts = False
        s.open()
        s.reset_input_buffer()
        data = (cmd + "\n").encode()
        for i in range(0, len(data), 64):     # paced: small USB-CDC receive buffer
            s.write(data[i:i + 64])
            s.flush()
            time.sleep(0.01)
        out, end = b"", time.time() + wait
        while time.time() < end:
            out += s.read(4096)
        s.close()
        return out.decode("utf-8", "replace")

    def serial_json(self, cmd, tries=3):
        """The reply is one JSON line. Log lines (on the USB CDC console also a backlog
        buffered before the port was opened) may come before or after it. The
        USB-Serial/JTAG console drops bytes when the host stalls for >100 ms, so a
        damaged reply is requested again."""
        for attempt in range(tries):
            t = self.serial(cmd)
            for line in reversed(t.splitlines()):
                line = line.strip()
                if line.startswith("{") and line.endswith("}"):
                    try:
                        return json.loads(line)
                    except ValueError:
                        pass
            try:
                return json.loads(t[t.index("{"): t.rindex("}") + 1])
            except ValueError:
                if attempt == tries - 1:
                    raise

    def serial_apply(self, patch, wait=20):
        out = self.serial("config set " + json.dumps(patch), wait=2)
        if "OK saved" not in out:
            raise RuntimeError(f"{self.name} serial config failed: {out.strip()[-200:]}")
        time.sleep(wait)


BASE = Router("BASE", "COM18", 18082, "192.168.4.1")
REMOTE = Router("REMOTE", "COM5", 18081, "192.168.150.100")
# REMOTE's Ethernet as the bench has it, restored after the factory-reset test: off, or with
# HIL_ETH=w5100 the W5100 module on a link-local LAN without DHCP (cabled to a PC adapter)
REMOTE_ETH = {"mode": "off"}
if os.environ.get("HIL_ETH") == "w5100":
    REMOTE_ETH = {"mode": "lan", "chip": "auto", "spi_mhz": 8,   # jumper-wired module: 13 MHz gives bit errors
                  "lan": {"ip": "169.254.1.1", "mask": "255.255.0.0", "dhcp": False, "nat": True}}


RELAYS = {}   # PC port -> (target ip, Popen of the adb shell running the phone's listener)


def relay(port, ip):
    """(Re)start the phone relay PC:port -> ip:80 when its target changed."""
    if port in RELAYS and RELAYS[port][0] == ip and RELAYS[port][1].poll() is None:
        return
    if port in RELAYS:
        RELAYS[port][1].kill()
    adb(f"pkill -f 'nc -L -p {port} '; true")
    p = subprocess.Popen(["adb", "shell", f"nc -L -p {port} nc {ip} 80"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["adb", "forward", f"tcp:{port}", f"tcp:{port}"], capture_output=True, timeout=30)
    RELAYS[port] = (ip, p)
    time.sleep(1)


def adb(cmd, timeout=60):
    r = subprocess.run(["adb", "shell", cmd], capture_output=True, text=True, timeout=timeout)
    return r.stdout + r.stderr


def PHONE_IP():
    return adb("ip -4 addr show wlan0").split("inet ")[1].split("/")[0]


SHELL_JOIN_OK = None   # did `cmd wifi connect-network` route shell traffic on this phone?


def phone_join_base(timeout=90):
    """Make the phone (re)join BASE's AP. Newer Android routes shell traffic over a network
    joined with `cmd wifi connect-network` (that also works behind a locked screen); older
    versions (the S10's Android 12) only do so for a network picked in the Settings UI, so
    tap it there when the shell join is not enough."""
    def joined():
        return '"HaLowRouter-DDC4"' in adb("cmd wifi status") and "192.168.4." in adb("ip -4 addr show wlan0") \
            and "dev wlan0" in adb("ip route get 192.168.4.1")
    global SHELL_JOIN_OK
    end = time.time() + timeout
    if joined():
        return True
    if SHELL_JOIN_OK is not False:     # skipped on a phone where it did not work before
        adb(f"cmd wifi connect-network HaLowRouter-DDC4 wpa2 {os.environ.get('HIL_BASE_AP_PASS', 'halowsetup')}")
        shell_end = min(end, time.time() + 25)
        while time.time() < shell_end:
            time.sleep(3)
            if joined():
                SHELL_JOIN_OK = True
                return True
        if SHELL_JOIN_OK is None:
            SHELL_JOIN_OK = False
    while time.time() < end:
        if joined():
            return True
        # make sure the screen is on and unlocked, or the taps land on the lock screen
        subprocess.run(["adb", "shell", "input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard; cmd statusbar collapse"], capture_output=True)
        subprocess.run(["adb", "shell", "am", "start", "-a", "android.settings.WIFI_SETTINGS"], capture_output=True)
        time.sleep(3)
        subprocess.run(["adb", "shell", "uiautomator", "dump", "/sdcard/ui.xml"], capture_output=True)
        x = subprocess.run(["adb", "exec-out", "cat", "/sdcard/ui.xml"], capture_output=True).stdout.decode("utf-8", "replace")
        m = re.search(r'text="HaLowRouter-DDC4"[^>]*?bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"', x)
        if m:
            x0, y0, x1, y1 = map(int, m.groups())
            subprocess.run(["adb", "shell", "input", "tap", str((x0 + x1) // 2), str((y0 + y1) // 2)], capture_output=True)
        time.sleep(12)
    raise TimeoutError("phone could not rejoin BASE AP")


def adb_push_bytes(data, remote):
    p = os.path.join(HERE, "_tmp.bin")
    with open(p, "wb") as f:
        f.write(data)
    subprocess.run(["adb", "push", p, remote], capture_output=True, timeout=30)
    os.remove(p)


def dns_query(name, qtype=1):
    tid = random.randint(0, 65535)
    q = struct.pack(">HHHHHH", tid, 0x0100, 1, 0, 0, 0)
    for part in name.split("."):
        q += bytes([len(part)]) + part.encode()
    return tid, q + b"\x00" + struct.pack(">HH", qtype, 1)


def phone_dns(server, name, port=53, qtype=1):
    """Send a DNS query from the phone; returns (rcode, [A records]) or None on timeout."""
    tid, q = dns_query(name, qtype)
    adb_push_bytes(q, "/data/local/tmp/q.bin")
    out = adb(f"timeout 6 nc -u -w 3 {server} {port} < /data/local/tmp/q.bin | xxd -p", timeout=20)
    hexs = "".join(out.split())
    try:
        resp = bytes.fromhex(hexs)
    except ValueError:
        return None
    if len(resp) < 12 or struct.unpack(">H", resp[:2])[0] != tid:
        return None
    rcode = resp[3] & 0x0F
    an = struct.unpack(">H", resp[6:8])[0]
    ips = []
    if an and len(resp) >= 4:
        ips.append(".".join(str(b) for b in resp[-4:]))
    return rcode, ips


def phone_http(ip, port, path="/", auth=True, timeout=8):
    hdr = f"GET {path} HTTP/1.0\\r\\nX-Requested-With: hil\\r\\n"
    if auth:
        hdr += "Authorization: Basic " + base64.b64encode(b"admin:admin").decode() + "\\r\\n"
    hdr += "\\r\\n"
    return adb(f"printf '{hdr}' | timeout {timeout + 2} nc -w {timeout} {ip} {port} | head -c 600", timeout=timeout + 15)


def remote_admin_on():
    """REMOTE is managed across its WAN (HaLow) in these tests -> allow remote admin."""
    try:
        if REMOTE.get("/api/status", timeout=10).status_code == 200:
            return
    except Exception:  # noqa: BLE001
        pass
    REMOTE.serial_apply({"sys": {"remote_admin": True}}, wait=5)
    remote_link()
    REMOTE.wait_up(120)


def remote_link(timeout=120):
    """Wait until REMOTE is associated over HaLow with its WAN up.
    (The STA-side "bw" is the bandwidth of the last received frame - beacons use the
    1/2 MHz primary - so configured bandwidth is always checked on the AP side.)"""
    end = time.time() + timeout
    # After a BASE reboot REMOTE can report its old DHCP address for ~30 s before it
    # re-associates and gets a new one: on DHCP, wait (a while) until BASE holds the lease.
    lease_wait_end = time.time() + min(45, timeout / 2)
    while time.time() < end:
        try:
            st = REMOTE.serial_json("status")
            if st["halow"].get("connected") and st["wan"]["up"]:
                ip = st["wan"].get("ip")
                if ip and st["wan"].get("proto") == "dhcp" and time.time() < lease_wait_end \
                        and not base_has_lease(st["halow"].get("mac", ""), ip):
                    time.sleep(4)
                    continue
                if ip:
                    REMOTE.lan_ip = ip   # DHCP: another HaLow station may hold .100
                    relay(REMOTE.port, REMOTE.lan_ip)
                return st
        except Exception:  # noqa: BLE001
            pass
        time.sleep(4)
    raise TimeoutError("REMOTE HaLow link not up")


def base_has_lease(mac, ip):
    """BASE has a HaLow DHCP lease for this MAC at this address (True when BASE cannot be asked)."""
    try:
        leases = BASE.get("/api/status", timeout=8).json().get("leases", [])
    except Exception:  # noqa: BLE001
        return True
    return any(l.get("iface") == "halow" and l.get("ip") == ip and l.get("mac", "").lower() == mac.lower()
               for l in leases)


def throughput(R, n=8):
    """Download the ~12 KB gzipped UI n times through R's web server; returns kbit/s."""
    t0, total = time.time(), 0
    for _ in range(n):
        r = requests.get(R.url + "/", auth=AUTH, timeout=60, headers={"Accept-Encoding": "gzip"}, stream=True)
        total += len(r.raw.read())
    return total * 8 / 1000 / (time.time() - t0)


def phone_ping(ip, n=20):
    out = adb(f"ping -c {n} -i 0.3 -W 3 {ip} | tail -2", timeout=n * 4 + 20)
    loss = int(out.split("% packet loss")[0].split()[-1]) if "% packet loss" in out else 100
    avg = out.split("=")[-1].split("/")[1] if "rtt" in out else "-"
    return loss, avg


# ---------------------------------------------------------------------------
# groups
# ---------------------------------------------------------------------------

def g_api():
    R = BASE
    s = R.status()
    check("BASE status: all sections present",
          lambda: (all(k in s for k in ("sys", "wan", "eth", "wifi", "halow", "usb", "lans", "leases")), list(s)))
    check("BASE status: usb object has its fields",
          lambda: (all(k in s["usb"] for k in ("mode", "started", "mounted", "suspended", "link", "rx_frames",
                                                "tx_frames", "rx_drops", "tx_drops", "stall_resets")), s["usb"]))
    check("BASE status: board rc32, Heltec backend, image tag and caps",
          lambda: (lambda y: (y.get("board") == "rc32" and y.get("halow_backend") == "heltec"
                              and y.get("image_tag") == "HLRBOARD=rc32;HLRHALOW=heltec;"
                              and y.get("caps", {}).get("halow_modes") == ["off", "ap", "sta", "mesh_gw", "mesh_point"]
                              and y["caps"].get("regions") is None and y["caps"].get("wifi") is True
                              and y["caps"].get("eth") is True and isinstance(s["wifi"].get("radio_init"), bool),
                              {k: y.get(k) for k in ("board", "halow_backend", "image_tag", "caps")}))(s["sys"]))
    check("BASE config has a usb section (mode / offer_gateway / lan)",
          lambda: (lambda u: (u.get("mode") in ("off", "lan") and isinstance(u.get("offer_gateway"), bool)
                              and "ip" in u.get("lan", {}), u))(R.config().get("usb", {})))
    check("BASE auth: no credentials -> 401", lambda: R.get("/api/status", auth=False).status_code == 401)
    check("BASE auth: wrong password -> 401",
          lambda: requests.get(R.url + "/api/status", auth=("admin", "nope"), timeout=15).status_code == 401)

    def idx():
        r = requests.get(R.url + "/", auth=AUTH, timeout=20, headers={"Accept-Encoding": "gzip"}, stream=True)
        raw = r.raw.read()
        body = gzip.decompress(raw).decode()
        return (r.headers.get("Content-Encoding") == "gzip" and "<title>HaLow Router</title>" in body,
                f"{len(raw)} B gzip -> {len(body)} B")
    check("BASE web UI served gzipped", idx)
    check("BASE unknown path -> 404", lambda: R.get("/nope").status_code == 404)
    check("BASE CSRF: POST without X-Requested-With -> 400", lambda: R.post("/api/log/clear", csrf=False).status_code == 400)
    check("BASE CSRF: POST with header -> 200", lambda: R.post("/api/log/clear").status_code == 200)
    check("BASE CSRF: scan/ping GET without X-Requested-With -> 400",
          lambda: (R.get("/api/scan/wifi", csrf=False).status_code, R.get("/api/ping?host=1.2.3.4", csrf=False).status_code) == (400, 400))
    check("BASE DNS rebinding: foreign Host header -> 403",
          lambda: R.get("/api/status", headers={"Host": "attacker.example"}).status_code == 403)
    check("BASE Host header: <hostname>.lan and IP literal accepted",
          lambda: (R.get("/api/status", headers={"Host": s["sys"]["hostname"] + ".lan"}).status_code,
                   R.get("/api/status", headers={"Host": "192.168.4.1"}).status_code) == (200, 200))

    def cfgmask():
        c = R.config()
        e = R.get("/api/config?export=1")
        return (c["sys"]["admin_pass"] == "" and e.json()["sys"]["admin_pass"] == "admin"
                and "attachment" in e.headers.get("Content-Disposition", ""), "password masked / exported")
    check("BASE config GET masks password, export includes it", cfgmask)

    def chans(region, expect_bws, expect_ch=None):
        j = R.get(f"/api/channels?region={region}").json()
        ch = {(c["ch"], c["bw"]) for c in j["channels"]}
        bws = {c["bw"] for c in j["channels"]}
        return ((expect_ch is None or expect_ch in ch) and bws == expect_bws, f"{len(ch)} channels, bw {sorted(bws)}")
    check("BASE channels US (ch28/8MHz present)", lambda: chans("US", {1, 2, 4, 8}, (28, 8)))
    check("BASE channels EU (1/2 MHz only)", lambda: chans("EU", {1, 2}, (1, 1)))
    check("BASE channels JP (1/2/4 MHz)", lambda: chans("JP", {1, 2, 4}))
    check("BASE channels unknown region -> error", lambda: "error" in R.get("/api/channels?region=XX").json())

    def log():
        R.post("/api/log/clear")
        R.get("/api/status")
        t = R.get("/api/log").text
        return (len(t) < 400, f"{len(t)} bytes after clear")
    check("BASE log clear", log)

    def badjson():
        r = R.post("/api/config?apply=0", json.dumps({"wan": {"ip": "1.2.3.4\n"}}))
        r.json()   # must parse even though the error echoes a control character
        return (r.status_code == 400, r.text[:90])
    check("BASE error JSON stays valid with control characters in input", badjson)

    # REMOTE: admin from its WAN side, with both settings of remote_admin
    REMOTE.serial_apply({"sys": {"remote_admin": False}}, wait=12)
    remote_link()
    check("REMOTE admin from WAN side refused (403) while remote_admin=off",
          lambda: REMOTE.get("/api/status").status_code == 403)
    REMOTE.serial_apply({"sys": {"remote_admin": True}}, wait=12)
    remote_link()
    check("REMOTE admin from WAN side allowed with remote_admin=on",
          lambda: REMOTE.wait_up(60) is not None and REMOTE.get("/api/status").status_code == 200)


def g_validate():
    R = BASE
    before = R.get("/api/config?export=1").json()
    cases = [
        ("two WANs", {"eth": {"mode": "wan"}, "wifi": {"mode": "apsta"}}, "Only one interface"),
        ("LAN overlap", {"halow": {"lan": {"ip": "192.168.4.254", "dhcp_start": "192.168.4.10", "dhcp_end": "192.168.4.20"}}}, "overlaps"),
        ("bad netmask", {"wifi": {"lan": {"mask": "255.0.255.0"}}}, "netmask"),
        ("DHCP range outside subnet", {"wifi": {"lan": {"dhcp_start": "10.0.0.5"}}}, "not inside"),
        ("DHCP range includes router", {"wifi": {"lan": {"dhcp_start": "192.168.4.1"}}}, "includes the router"),
        ("DHCP start > end", {"wifi": {"lan": {"dhcp_start": "192.168.4.200", "dhcp_end": "192.168.4.150"}}}, "below the end"),
        ("router IP = network addr", {"wifi": {"lan": {"ip": "192.168.4.0"}}}, "network/broadcast"),
        ("invalid IP string", {"wan": {"ip": "300.1.1.1"}}, "invalid IPv4"),
        ("short HaLow password", {"halow": {"pass": "1234"}}, "HaLow password"),
        ("short Wi-Fi AP password", {"wifi": {"ap_pass": "1234"}}, "8-63"),
        ("Wi-Fi channel 12", {"wifi": {"ap_channel": 12}}, "between 1 and 11"),
        ("HaLow bandwidth 3", {"halow": {"bw": 3}}, "bandwidth"),
        ("HaLow max stations 9", {"halow": {"max_stas": 9}}, "between 1 and 8"),
        ("HaLow DTIM 3", {"halow": {"dtim": 3}}, "between 0 and 1"),
        ("SPI 50 MHz", {"eth": {"spi_mhz": 50}}, "between 1 and 40"),
        ("empty hostname", {"sys": {"hostname": ""}}, "hostname"),
        ("empty HaLow SSID", {"halow": {"ssid": ""}}, "SSID"),
        ("empty Wi-Fi client SSID", {"wifi": {"sta_ssid": ""}}, "client SSID"),
        ("port forward on port 80", {"port_forwards": [{"proto": "tcp", "ext_port": 80, "ip": "192.168.4.5", "port": 80}]}, "used by the router"),
        ("port forward on udp 53", {"port_forwards": [{"proto": "udp", "ext_port": 53, "ip": "192.168.4.5", "port": 53}]}, "used by the router"),
        ("duplicate port forward", {"port_forwards": [{"proto": "tcp", "ext_port": 81, "ip": "192.168.4.5", "port": 80},
                                                      {"proto": "tcp", "ext_port": 81, "ip": "192.168.4.6", "port": 80}]}, "duplicate"),
        ("17 port forwards", {"port_forwards": [{"proto": "tcp", "ext_port": 1000 + i, "ip": "192.168.4.5", "port": 80} for i in range(17)]}, "too many"),
        ("port 0", {"port_forwards": [{"proto": "tcp", "ext_port": 0, "ip": "192.168.4.5", "port": 80}]}, "1-65535"),
        ("port 70000 (no wrap-around)", {"port_forwards": [{"proto": "tcp", "ext_port": 70000, "ip": "192.168.4.5", "port": 80}]}, "between"),
        ("ap_channel 257 (no wrap-around)", {"wifi": {"ap_channel": 257}}, "between"),
        ("watchdog 65537 (no wrap-around)", {"sys": {"wan_watchdog_min": 65537}}, "between"),
        ("non-integer number", {"halow": {"dtim": 1.5}}, "whole number"),
        ("unknown mode string", {"halow": {"mode": "accesspoint"}}, "unknown value"),
        ("IPv6 address", {"wifi": {"lan": {"ip": "c0a8:401::"}}}, "IPv4"),
        ("W5500 pin on HaLow SPI", {"eth": {"mode": "lan", "pins": {"sck": 11}}}, "reserved"),
        ("W5500 pin on BOOT", {"eth": {"mode": "lan", "pins": {"cs": 0}}}, "reserved"),
        ("W5500 duplicate pins", {"eth": {"mode": "lan", "pins": {"miso": 40}}}, "same GPIO"),
        ("unknown HaLow region", {"halow": {"region": "XX"}}, "regulatory database"),
        ("HaLow channel not in region", {"halow": {"region": "EU", "channel": 28, "bw": 8}}, "does not exist"),
        ("HaLow mesh peer bad MAC", {"halow": {"mode": "mesh_gw", "mesh_peers": ["zz", "", "", ""]}}, "MAC"),
        ("DHCP pool > 100 addresses", {"wifi": {"lan": {"dhcp_start": "192.168.4.2", "dhcp_end": "192.168.4.250"}}}, "at most 100"),
        ("DHCP pool outside router /24", {"wifi": {"lan": {"ip": "10.0.0.1", "mask": "255.255.0.0", "dhcp_start": "10.0.5.10", "dhcp_end": "10.0.5.50"}}}, "same /24"),
        ("lockout: no LAN and remote admin off", {"wifi": {"mode": "sta"}, "halow": {"mode": "off"}, "sys": {"remote_admin": False}}, "unreachable"),
        ("static WAN gateway outside subnet", {"wan": {"gw": "10.9.9.9"}}, "gateway"),
        ("static WAN IP 0.0.0.0", {"wan": {"ip": ""}}, "static IP"),
        ("port forward to router itself", {"port_forwards": [{"proto": "udp", "ext_port": 5300, "ip": "192.168.4.1", "port": 53}]}, "router itself"),
        ("port forward to non-LAN host", {"port_forwards": [{"proto": "tcp", "ext_port": 2222, "ip": "8.8.8.8", "port": 22}]}, "not inside any LAN"),
        ("hostname with dot", {"sys": {"hostname": "a.b"}}, "hostname may only"),
        ("unknown Ethernet chip", {"eth": {"chip": "enc28j60"}}, "eth.chip"),
        ("Ethernet chip not a string", {"eth": {"chip": 5100}}, "must be a string"),
        ("unknown USB mode", {"usb": {"mode": "wan"}}, "usb.mode"),
        ("USB mode not a string", {"usb": {"mode": 1}}, "usb.mode"),
        ("USB LAN overlaps Wi-Fi LAN", {"usb": {"mode": "lan", "lan": {"ip": "192.168.4.254", "dhcp_start": "192.168.4.10",
                                                                         "dhcp_end": "192.168.4.20"}}}, "overlaps"),
        ("USB LAN DHCP range outside subnet", {"usb": {"mode": "lan", "lan": {"dhcp_start": "10.0.0.5"}}}, "USB LAN"),
        ("USB LAN bad netmask", {"usb": {"mode": "lan", "lan": {"mask": "255.0.255.0"}}}, "USB LAN"),
    ]
    for name, patch, needle in cases:
        def t(patch=patch, needle=needle):
            r = R.post("/api/config?apply=0", json.dumps(patch))
            msg = r.json().get("error", "")
            return (r.status_code == 400 and needle.lower() in msg.lower(), f"{r.status_code}: {msg}")
        check(f"validate rejects: {name}", t)
    check("validate rejects malformed JSON",
          lambda: R.post("/api/config?apply=0", "{not json").json().get("error") == "malformed JSON")
    check("rejected configs leave saved config untouched",
          lambda: R.get("/api/config?export=1").json() == before)

    def chip_roundtrip():
        # GET /api/config shows the running config, so each value is applied (reboot)
        # before it is read back. BASE has Ethernet off, so the chip value is harmless.
        seen = []
        for v in ("W5100", "w5500", before["eth"].get("chip", "auto")):
            R.apply({"eth": {"chip": v}})
            seen.append((v, R.get("/api/config?export=1").json()["eth"].get("chip")))
        ok = [x[1] for x in seen] == ["w5100", "w5500", before["eth"].get("chip", "auto")]
        return ok and R.get("/api/config?export=1").json() == before, seen
    check("eth.chip accepts auto / w5500 / w5100 (case-insensitive) and round-trips", chip_roundtrip)


def g_net():
    sb, sr = BASE.status(), REMOTE.serial_json("status")
    check("HaLow link: REMOTE STA connected to BASE AP",
          lambda: (sr["halow"]["connected"] and sr["halow"]["bssid"] == sb["halow"]["bssid"],
                   f"rssi {sr['halow'].get('rssi')} dBm, noise {sr['halow'].get('noise')} dBm, AP {sb['halow']['bw']} MHz "
                   f"@ {sb['halow'].get('freq_khz', 0) / 1000} MHz"))
    check("BASE HaLow station list shows REMOTE (authorized)",
          lambda: any(c["mac"] == sr["halow"]["mac"] and c["state"] == "authorized" for c in sb["halow"]["clients"]))
    check("REMOTE got its HaLow IP from BASE DHCP (pool .100-.199)",
          lambda: (sr["wan"]["up"] and sr["wan"]["ip"].startswith("192.168.150.") and sr["wan"]["gw"] == "192.168.150.1",
                   sr["wan"]["ip"]))
    check("BASE lease table has REMOTE on halow",
          lambda: any(l["iface"] == "halow" and l["ip"] == sr["wan"]["ip"] for l in sb["leases"]))
    phone_ip = PHONE_IP()
    check("phone got Wi-Fi AP lease from BASE pool", lambda: (phone_ip.startswith("192.168.4.1"), phone_ip))
    check("BASE lease table has phone on wifi",
          lambda: any(l["iface"] == "wifi" and l["ip"] == phone_ip for l in sb["leases"]))
    check("BASE Wi-Fi client list has phone with RSSI", lambda: (len(sb["wifi"]["clients"]) >= 1, sb["wifi"]["clients"]))
    check("BASE LAN segments up with NAT active",
          lambda: (all(l["up"] and l["nat_active"] for l in sb["lans"]), [l["iface"] for l in sb["lans"]]))

    def pingr(R, host, need):
        j = R.get(f"/api/ping?host={host}&count=4", timeout=40).json()
        ok = j.get("ok") and (j["recv"] >= 1) == need
        return (ok, f"{j.get('recv')}/{j.get('sent')} avg {j.get('avg')} ms" if j.get("ok") else j.get("error"))
    check("BASE ping REMOTE across HaLow (API ping tool)", lambda: pingr(BASE, sr["wan"]["ip"], True))
    check("BASE ping phone on Wi-Fi LAN", lambda: pingr(BASE, phone_ip, True))
    check("BASE ping tool: unresolvable host -> error",
          lambda: "cannot resolve" in BASE.get("/api/ping?host=no.such.host.invalid&count=1", timeout=40).json().get("error", ""))
    out = adb(f"ping -c 20 -i 0.2 -W 2 {sr['wan']['ip']} | tail -2")
    check("phone -> REMOTE ping x20 through BASE + HaLow (crosses two NAT-enabled LANs)",
          lambda: (" 0% packet loss" in out, out.strip().splitlines()[-1] if out.strip() else out))
    out = adb(f"ping -c 30 -s 1400 -W 3 {sr['wan']['ip']} | tail -2")
    loss = int(out.split("% packet loss")[0].split()[-1]) if "% packet loss" in out else 100
    check("phone -> REMOTE large ICMP (1400 B) x30 across HaLow, <=10% loss", lambda: (loss <= 10, " | ".join(out.strip().splitlines())))
    if os.environ.get("HIL_ETH") == "w5100":   # a W5100 module is wired to REMOTE (COM5)
        check("Ethernet: REMOTE detects the W5100 and reports it",
              lambda: (sr["eth"]["present"] and sr["eth"]["chip"] == "w5100" and sr["eth"]["link_detect"] is False
                       and sr["eth"]["w5100"]["alive"], sr["eth"]))
    else:
        check("Ethernet absent: status reports no chip present",
              lambda: sb["eth"]["present"] is False and sr["eth"]["present"] is False and sr["eth"]["chip"] == "")


def g_dns():
    r = phone_dns("192.168.4.1", "router.lan")
    check("DNS proxy answers router.lan with LAN IP", lambda: (r is not None and r[1] == ["192.168.4.1"], r))
    host = BASE.status()["sys"]["hostname"]
    r = phone_dns("192.168.4.1", host + ".lan")
    check("DNS proxy answers <hostname>.lan", lambda: (r is not None and r[1] == ["192.168.4.1"], r))
    r = phone_dns("192.168.4.1", "ROUTER.LAN")
    check("DNS proxy name match is case-insensitive", lambda: (r is not None and r[1] == ["192.168.4.1"], r))
    r = phone_dns("192.168.4.1", "router.lan", qtype=28)
    check("DNS proxy AAAA for router.lan -> empty NOERROR", lambda: (r is not None and r[0] == 0 and r[1] == [], r))
    r = phone_dns("192.168.4.1", "example.com")
    check("DNS proxy forwards unknown names upstream (needs internet)",
          lambda: (r is not None and r[0] == 0 and bool(r[1]), r) if r else ("BLOCKED", "no answer: uplink has no internet"))
    r = phone_dns(REMOTE.lan_ip, "router.lan")
    check("REMOTE DNS proxy ignores queries arriving on its WAN", lambda: (r is None, r))
    r = phone_dns("192.168.4.1", host + ".local", port=5353)
    check("mDNS: BASE answers <hostname>.local (unicast query on Wi-Fi)", lambda: (r is not None and r[1] == ["192.168.4.1"], r))


def clients_of(R, cond=None, timeout=60):
    """GET /api/clients, polling until cond(json) holds (sharing reports every 10 s)."""
    end = time.time() + timeout
    while True:
        k = R.get("/api/clients", timeout=20).json()
        if cond is None or cond(k) or time.time() > end:
            return k
        time.sleep(3)


def g_clients():
    remote_admin_on()
    remote_link()
    sb, sr = BASE.status(), REMOTE.status()
    bname, rname = sb["sys"]["hostname"], sr["sys"]["hostname"]
    for R in (BASE, REMOTE):    # sharing is on by default; turn it on if a previous run left it off
        if R.config()["sys"].get("share_clients") is False:
            R.apply({"sys": {"share_clients": True}})
    remote_link()
    sr = REMOTE.status()        # again: a BASE reboot above can change REMOTE's HaLow address

    def unit(k, name):
        return next((u for u in k["units"] if u["name"] == name), None)

    kb = clients_of(BASE, lambda k: unit(k, rname) is not None, 60)
    kr = clients_of(REMOTE, lambda k: unit(k, bname) is not None, 60)
    check("BASE /api/clients: shape and self",
          lambda: (kb["self"] == bname and kb["share"] is True and isinstance(kb["devices"], list), list(kb)))
    check("BASE lists REMOTE as a unit whose parent is BASE",
          lambda: ((unit(kb, rname) or {}).get("parent") == bname, unit(kb, rname)))
    check("REMOTE lists BASE as a unit and itself under BASE",
          lambda: (unit(kr, bname) is not None and (unit(kr, rname) or {}).get("parent") == bname,
                   [(u["name"], u["parent"]) for u in kr["units"]]))
    check("BASE marks REMOTE's HaLow MAC as a router named after REMOTE",
          lambda: (any(d["mac"] == sr["halow"]["mac"] and d["iface"] == "halow" and d["kind"] == "router"
                       and d["host"] == rname and d["unit"] == bname for d in kb["devices"]),
                   [d for d in kb["devices"] if d["mac"] == sr["halow"]["mac"]]))

    def shared(src, dst, name):
        own = {(d["iface"], d["mac"]) for d in src["devices"] if d["local"]}
        seen = {(d["iface"], d["mac"]) for d in dst["devices"] if d["unit"] == name}
        if not own:
            return "SKIP", f"{name} has no devices"
        return own <= seen, f"{len(own & seen)}/{len(own)} of {name}'s devices listed"
    kb = clients_of(BASE, lambda k: shared(kr, k, rname)[0] in (True, "SKIP"), 30)
    check("REMOTE's devices appear on BASE with unit = REMOTE", lambda: shared(kr, kb, rname))
    kr = clients_of(REMOTE, lambda k: shared(kb, k, bname)[0] in (True, "SKIP"), 30)
    check("BASE's devices appear on REMOTE with unit = BASE", lambda: shared(kb, kr, bname))

    phone_ip = PHONE_IP()
    phone = next((d for d in kb["devices"] if d["iface"] == "wifi" and d["ip"] == phone_ip and d["local"]), None)
    check("BASE lists the phone on wifi with its IP", lambda: (phone is not None, phone))
    host = (phone or {}).get("host", "")
    check("DHCP hostname captured for the phone",
          lambda: (True, host) if host else ("SKIP", "the phone sent no hostname option"))
    if host:
        r = phone_dns("192.168.4.1", host + ".lan")
        check("DNS: <phone hostname>.lan resolves on BASE", lambda: (r is not None and r[1] == [phone_ip], r))
    r = phone_dns("192.168.4.1", rname + ".lan")
    check("DNS: <REMOTE unit name>.lan resolves on BASE to REMOTE's WAN IP",
          lambda: (r is not None and r[1] == [sr["wan"]["ip"]], r))
    r = phone_dns("192.168.4.1", rname.upper() + ".LAN")
    check("DNS: unit names match case-insensitively", lambda: (r is not None and r[1] == [sr["wan"]["ip"]], r))
    r = phone_dns("192.168.4.1", rname + ".lan", qtype=28)
    check("DNS: AAAA for a unit name -> empty NOERROR", lambda: (r is not None and r[0] == 0 and r[1] == [], r))

    BASE.apply({"sys": {"share_clients": False}})
    k = BASE.get("/api/clients").json()
    check("share_clients=false: BASE lists only itself and its own devices",
          lambda: (k["share"] is False and [u["name"] for u in k["units"]] == [bname]
                   and all(d["unit"] == bname for d in k["devices"]), [u["name"] for u in k["units"]]))
    k = clients_of(REMOTE, lambda j: unit(j, bname) is None, 60)
    check("share_clients=false on BASE: REMOTE drops BASE's data within ~35 s",
          lambda: (unit(k, bname) is None and all(d["unit"] == rname for d in k["devices"]),
                   [u["name"] for u in k["units"]]))
    BASE.apply({"sys": {"share_clients": True}})
    k = clients_of(BASE, lambda j: unit(j, rname) is not None, 60)
    check("share_clients=true again: REMOTE reappears on BASE", lambda: (unit(k, rname) is not None, k["share"]))


def g_fwd():
    # TCP: BASE :8080 -> REMOTE web (REMOTE's HaLow IP :80); UDP: BASE :5300 -> REMOTE :5353
    remote_link()
    # applying reboots BASE, which can move REMOTE to another HaLow address: repeat until
    # the rules point at the address REMOTE has afterwards (else they may hit another station)
    for _ in range(3):
        target = REMOTE.lan_ip
        BASE.apply({"port_forwards": [
            {"enabled": True, "name": "remote-web", "proto": "tcp", "ext_port": 8080, "ip": target, "port": 80},
            {"enabled": True, "name": "udp", "proto": "udp", "ext_port": 5300, "ip": target, "port": 5353},
            {"enabled": False, "name": "off", "proto": "tcp", "ext_port": 8081, "ip": "192.168.4.9", "port": 80}]})
        remote_link()
        if REMOTE.lan_ip == target:
            break
    check("port forwards target REMOTE's current HaLow address",
          lambda: (BASE.config()["port_forwards"][0]["ip"] == REMOTE.lan_ip, f"rule {target}, REMOTE {REMOTE.lan_ip}"))
    time.sleep(4)
    st = BASE.status()
    check("port forwards listening (enabled rules only)",
          lambda: ([p["listening"] for p in st["port_forwards"]] == [True, True, False], st["port_forwards"]))
    out = phone_http("192.168.4.1", 8080, "/api/status")
    check("TCP forward :8080 reaches REMOTE web server",
          lambda: (("403" in out and "Admin access from the WAN" in out) or ("200 OK" in out and "halow-router" in out),
                   out[:80].replace("\r", " ").replace("\n", " ")))
    ok = 0
    for _ in range(15):
        if "HTTP/1.0 " in phone_http("192.168.4.1", 8080, "/api/status", timeout=6):
            ok += 1
    check("TCP forward: 15 sequential connections", lambda: (ok == 15, f"{ok}/15"))
    import concurrent.futures as cf

    def one(_):
        return "HTTP/1.0 " in phone_http("192.168.4.1", 8080, "/api/status", timeout=10)
    with cf.ThreadPoolExecutor(6) as ex:
        okc = sum(ex.map(one, range(12)))
    time.sleep(10)
    st = BASE.status()["port_forwards"][0]
    check("TCP forward: 12 connections, 6 concurrent; all slots released",
          lambda: (okc >= 11 and st["sessions"] == 0, f"{okc}/12 ok; {st}"))
    # UDP relay mechanics (counters). REMOTE's mDNS does not answer on its HaLow side,
    # so the reply leg is tested in the wifi group against REMOTE's Wi-Fi-side mDNS.
    phone_dns("192.168.4.1", "x.local", port=5300)
    st = BASE.status()["port_forwards"][1]
    check("UDP forward: datagram relayed to target", lambda: (st["pkts_in"] >= 1 and st["pkts_out"] >= 1, st))
    out = phone_http("192.168.4.1", 8081, "/")
    check("disabled rule does not listen", lambda: ("HTTP" not in out, out[:60]))
    BASE.apply({"port_forwards": []})


def g_halow():
    remote_admin_on()
    remote_link()
    check("REMOTE reachable across HaLow with remote admin enabled", lambda: REMOTE.get("/api/status").status_code == 200)

    def scan():
        j = REMOTE.get("/api/scan/halow", timeout=90).json()
        res = j.get("results", [])
        return (any(r["ssid"] == "HaLowRouter" for r in res), [(r["ssid"], r["channel"], r["rssi"], r["security"]) for r in res] or j)
    check("HaLow scan from STA finds BASE AP", scan)
    j = BASE.get("/api/scan/halow", timeout=90).json()
    check("HaLow scan in AP mode refused immediately with a clear message", lambda: ("client" in j.get("error", ""), str(j)[:160]))

    chans = BASE.get("/api/channels?region=US").json()["channels"]
    plan = []
    for bw in (8, 4, 2, 1):
        c = [x["ch"] for x in chans if x["bw"] == bw]
        plan.append((c[len(c) // 2], bw))
    plan.append((44, 8))
    for ch, bw in plan:
        def t(ch=ch, bw=bw):
            BASE.apply({"halow": {"channel": ch, "bw": bw}})
            s2 = remote_link(180)
            sb = BASE.status()
            loss, avg = phone_ping(REMOTE.lan_ip, 20)
            try:
                kbps = round(throughput(REMOTE, 6 if bw >= 4 else 3))
            except Exception as e:  # noqa: BLE001
                kbps = f"err {e}"
            ok = sb["halow"]["channel"] == ch and sb["halow"]["bw"] == bw and s2["halow"]["connected"] and loss <= 10
            return (ok, f"AP ch{sb['halow']['channel']}/{sb['halow']['bw']}MHz @{sb['halow']['freq_khz']/1000}MHz; "
                        f"STA rssi {s2['halow'].get('rssi')} noise {s2['halow'].get('noise')}; ping loss {loss}% avg {avg} ms; "
                        f"HTTP {kbps} kbit/s")
        check(f"HaLow channel {ch} / {bw} MHz: link, ping, throughput", t)
    BASE.apply({"halow": {"channel": 28, "bw": 8}})
    remote_link(180)

    def open_net():
        REMOTE.serial_apply({"halow": {"pass": ""}}, wait=2)
        BASE.apply({"halow": {"pass": ""}})
        s2 = remote_link(180)
        sc = REMOTE.get("/api/scan/halow", timeout=90).json().get("results", [])
        sec = [r["security"] for r in sc if r["ssid"] == "HaLowRouter"]
        return (s2["halow"]["connected"], f"connected open (STA did not crash); scan security {sec}")
    check("HaLow open (no password) AP + STA", open_net)

    def wrong_pw():
        BASE.apply({"halow": {"pass": "halowrouter"}})
        REMOTE.serial_apply({"halow": {"pass": "wrongpassword"}}, wait=40)
        st2 = REMOTE.serial_json("status")
        return (not st2["halow"].get("connected") and not st2["wan"]["up"], f"connected={st2['halow'].get('connected')}")
    check("HaLow STA with wrong password does not connect", wrong_pw)
    REMOTE.serial_apply({"halow": {"pass": "halowrouter"}}, wait=5)
    remote_link(180)

    def knobs():
        # as many stations as are associated now (REMOTE, plus e.g. a XIAO adapter on the bench):
        # with 1, another station that reconnects first would take REMOTE's only slot
        n = max(1, len(BASE.status()["halow"].get("clients", [])))
        BASE.apply({"halow": {"beacon_tu": 200, "dtim": 1, "max_stas": n}})
        s2 = remote_link(180)
        loss, avg = phone_ping(REMOTE.lan_ip, 10)
        return (s2["halow"]["connected"] and loss <= 10, f"beacon 200 TU, DTIM 1, max_stas {n}: ping loss {loss}% avg {avg} ms")
    check("HaLow AP beacon/DTIM/max-stations settings", knobs)
    BASE.apply({"halow": {"beacon_tu": 0, "dtim": 0, "max_stas": 8}})
    remote_link(180)

    def mesh():
        REMOTE.serial_apply({"halow": {"mode": "mesh_point"}}, wait=2)
        BASE.apply({"halow": {"mode": "mesh_gw"}}, timeout=120)
        s2 = remote_link(180)
        time.sleep(5)
        sb = BASE.status()
        loss, avg = phone_ping(s2["wan"]["ip"], 10)
        return (bool(sb["halow"].get("peers")) and loss <= 20,
                f"gw peers {[(p['mac'], p['rssi']) for p in sb['halow'].get('peers', [])]}; point ip {s2['wan']['ip']}; ping loss {loss}% avg {avg}")
    check("HaLow 802.11s mesh gateway + mesh point", mesh)

    def whitelist_block():
        REMOTE.serial_apply({"halow": {"mesh_peers": ["02:11:22:33:44:55", "", "", ""]}}, wait=45)
        st2 = REMOTE.serial_json("status")
        return (not st2["wan"]["up"], f"wan up={st2['wan']['up']} peers={st2['halow'].get('peers')}")
    check("mesh peer whitelist blocks a non-listed peer", whitelist_block)

    def whitelist_allow():
        gw_mac = BASE.status()["halow"]["mac"]
        REMOTE.serial_apply({"halow": {"mesh_peers": [gw_mac, "", "", ""]}}, wait=5)
        s2 = remote_link(180)
        return (s2["wan"]["up"], f"whitelisted {gw_mac}: wan {s2['wan']['ip']}")
    check("mesh peer whitelist allows the listed peer", whitelist_allow)
    REMOTE.serial_apply({"halow": {"mode": "sta", "mesh_peers": ["", "", "", ""]}}, wait=2)
    BASE.apply({"halow": {"mode": "ap"}}, timeout=120)
    remote_link(180)


def g_wifi():
    remote_admin_on()

    def ap_props():
        REMOTE.apply({"wifi": {"ap_channel": 11, "ap_hidden": True, "tx_power_qdbm": 34, "ap_max_clients": 2}}, timeout=150)
        remote_link()
        sc = BASE.get("/api/scan/wifi", timeout=60).json()["results"]
        named = [r for r in sc if r["ssid"] == "HaLowRouter-DD60"]
        hidden = [r for r in sc if r["ssid"] == "" and r["channel"] == 11]
        st = REMOTE.status()
        return (not named and st["wifi"]["ap_channel"] == 11, f"named entries {len(named)}, hidden on ch11 {[(r['bssid'], r['rssi']) for r in hidden]}")
    check("Wi-Fi AP: hidden SSID, channel 11, TX power 8.5 dBm", ap_props)

    def ap_open():
        REMOTE.apply({"wifi": {"ap_hidden": False, "ap_pass": "", "tx_power_qdbm": 0, "ap_channel": 6}}, timeout=150)
        remote_link()
        sc = BASE.get("/api/scan/wifi", timeout=60).json()["results"]
        e = [r for r in sc if r["ssid"] == "HaLowRouter-DD60"]
        return (bool(e) and e[0]["open"] and e[0]["channel"] == 6, e)
    check("Wi-Fi AP: open network visible on ch 6 at default TX power", ap_open)
    REMOTE.apply({"wifi": {"ap_pass": "halowsetup"}}, timeout=150)
    remote_link()

    def sta_dhcp():
        REMOTE.serial_apply({"halow": {"mode": "off"}, "wifi": {"mode": "apsta", "sta_ssid": "HaLowRouter-DDC4", "sta_pass": "halowsetup"},
                             "wan": {"dhcp": True}}, wait=25)
        st = REMOTE.serial_json("status")
        ip = st["wan"]["ip"]
        loss, avg = phone_ping(ip, 10) if st["wan"]["up"] else (100, "-")
        return (st["wan"]["iface"] == "wifi" and st["wan"]["up"] and ip.startswith("192.168.4.") and loss <= 10,
                f"wan wifi {ip} gw {st['wan']['gw']} rssi {st['wifi'].get('sta_rssi')}; AP ch {st['wifi'].get('ap_channel')}; phone ping loss {loss}%")
    check("Wi-Fi client uplink (DHCP) + AP on same radio", sta_dhcp)

    def sta_static():
        REMOTE.serial_apply({"wan": {"dhcp": False, "ip": "192.168.4.77", "mask": "255.255.255.0", "gw": "192.168.4.1",
                                     "dns1": "192.168.4.1", "dns2": "0.0.0.0"}}, wait=20)
        st = REMOTE.serial_json("status")
        loss, _ = phone_ping("192.168.4.77", 10)
        return (st["wan"]["ip"] == "192.168.4.77" and loss <= 10, f"{st['wan']} loss {loss}%")
    check("Wi-Fi client uplink with static IP", sta_static)

    def udp_fwd_real():
        st = REMOTE.serial_json("status")
        rip = "192.168.4.77"   # REMOTE's static Wi-Fi WAN address (survives BASE reboots)
        BASE.apply({"port_forwards": [{"enabled": True, "name": "mdns", "proto": "udp", "ext_port": 5300, "ip": rip, "port": 5353}]})
        time.sleep(8)
        r = phone_dns("192.168.4.1", st["sys"]["hostname"] + ".local", port=5300)
        c = BASE.status()["port_forwards"][0]
        BASE.apply({"port_forwards": []})
        return (r is not None and r[1] == [rip], f"answer {r}; counters {c}")
    check("UDP forward :5300 -> REMOTE mDNS (on Wi-Fi) answers through the relay", udp_fwd_real)

    def sta_wrongpw_and_watchdog():
        REMOTE.serial_apply({"wifi": {"sta_pass": "wrong-password"}, "wan": {"dhcp": True}, "sys": {"wan_watchdog_min": 1}}, wait=5)
        time.sleep(100)
        log = REMOTE.serial("log", wait=3)
        st = REMOTE.serial_json("status")
        rebooted = "watchdog" in log or st["sys"]["uptime"] < 60
        return (rebooted and st["sys"]["reset_reason"] == "software",
                f"uptime {st['sys']['uptime']} s, reset {st['sys']['reset_reason']}; log mentions disconnect reason: {'disconnected (reason' in log}")
    check("Wi-Fi client wrong password -> WAN down -> watchdog reboot after 1 min", sta_wrongpw_and_watchdog)
    REMOTE.serial_apply({"halow": {"mode": "sta"}, "wifi": {"mode": "ap", "sta_pass": "halowsetup"}, "wan": {"dhcp": True},
                         "sys": {"wan_watchdog_min": 0}}, wait=5)
    remote_link(180)

    def halow_static():
        REMOTE.serial_apply({"wan": {"dhcp": False, "ip": "192.168.150.20", "mask": "255.255.255.0", "gw": "192.168.150.1",
                                     "dns1": "192.168.150.1", "dns2": "0.0.0.0"}}, wait=5)
        st = remote_link(180)
        loss, _ = phone_ping("192.168.150.20", 10)
        return (st["wan"]["ip"] == "192.168.150.20" and loss <= 10, f"{st['wan']['ip']} loss {loss}%")
    check("HaLow client uplink with static IP", halow_static)

    def static_wan_link_state():
        BASE.apply({"halow": {"mode": "off"}}, timeout=120)
        time.sleep(20)
        st = REMOTE.serial_json("status")
        BASE.apply({"halow": {"mode": "ap"}}, timeout=120)
        return (not st["wan"]["up"], f"static HaLow WAN with AP gone: up={st['wan']['up']} down_s={st['wan']['down_s']}")
    check("static HaLow WAN reports DOWN when the AP disappears", static_wan_link_state)
    REMOTE.serial_apply({"wan": {"dhcp": True}}, wait=5)
    remote_link(180)


def g_sys():
    remote_admin_on()

    def pw():
        REMOTE.post("/api/config", json.dumps({"sys": {"admin_pass": "s3cret-pass"}}))
        time.sleep(8)
        REMOTE.auth = ("admin", "s3cret-pass")
        remote_link()
        REMOTE.wait_up(120)
        old = requests.get(REMOTE.url + "/api/status", auth=AUTH, timeout=20).status_code
        new = REMOTE.get("/api/status").status_code
        REMOTE.post("/api/config", json.dumps({"sys": {"admin_pass": "admin"}}))
        time.sleep(8)
        REMOTE.auth = AUTH
        remote_link()
        REMOTE.wait_up(120)
        return (old == 401 and new == 200, f"old creds {old}, new creds {new}")
    check("admin password change (old rejected, new accepted, reverted)", pw)

    def host():
        BASE.apply({"sys": {"hostname": "base-test"}})
        st = BASE.status()
        r = phone_dns("192.168.4.1", "base-test.lan")
        BASE.apply({"sys": {"hostname": "halow-router-ddc4"}})
        return (st["sys"]["hostname"] == "base-test" and r and r[1] == ["192.168.4.1"], f"status {st['sys']['hostname']}, dns {r}")
    check("hostname change (status + DNS name)", host)

    def backup():
        cfg = REMOTE.get("/api/config?export=1").json()
        mod = json.loads(json.dumps(cfg))
        mod["sys"]["tz"] = "CET-1CEST,M3.5.0,M10.5.0/3"
        REMOTE.post("/api/config", json.dumps(mod))
        time.sleep(8)
        remote_link()
        REMOTE.wait_up(150)
        got = REMOTE.get("/api/config?export=1").json()
        REMOTE.post("/api/config", json.dumps(cfg))
        time.sleep(8)
        remote_link()
        REMOTE.wait_up(150)
        back = REMOTE.get("/api/config?export=1").json()
        return (got["sys"]["tz"] == mod["sys"]["tz"] and back == cfg, "restore round-trip identical")
    check("config backup -> restore round trip", backup)

    def save_no_apply():
        before = REMOTE.get("/api/config?export=1").json()
        r = REMOTE.post("/api/config?apply=0", json.dumps({"sys": {"tz": "EST5EDT"}})).json()
        running = REMOTE.get("/api/config?export=1").json()
        REMOTE.post("/api/config?apply=0", json.dumps({"sys": {"tz": before["sys"]["tz"]}}))
        return (r.get("ok") and not r.get("reboot") and running["sys"]["tz"] == before["sys"]["tz"],
                f"{r.get('msg')}; running tz unchanged: {running['sys']['tz']}")
    check("save with apply=0 does not change the running config", save_no_apply)

    def reboot():
        # compare boot timestamps (wall clock - uptime): plain uptime can coincide
        s0 = REMOTE.status()["sys"]
        boot0 = (s0["time"] or time.time()) - s0["uptime"]
        r = REMOTE.post("/api/reboot").json()
        time.sleep(10)
        remote_link()
        st = REMOTE.wait_up(150)["sys"]
        boot1 = (st["time"] or time.time()) - st["uptime"]
        return (r.get("reboot") and boot1 - boot0 > 5 and st["reset_reason"] == "software",
                f"boot time moved by {boot1 - boot0:.0f} s, uptime now {st['uptime']} s")
    check("reboot API", reboot)

    def serial_cmds():
        h = REMOTE.serial("help")
        u = REMOTE.serial("frobnicate")
        c = REMOTE.serial_json("config")
        lg = REMOTE.serial("log", wait=3)
        bad = REMOTE.serial('config set {"wifi":{"ap_channel":99}}')
        return ("commands:" in h and "ERR unknown" in u and c["sys"]["admin_pass"] == "" and "booting" in lg and "ERR" in bad,
                "help/unknown/config(masked)/log/invalid set")
    check("serial console commands", serial_cmds)

    def factory():
        r = REMOTE.post("/api/factory").json()
        time.sleep(15)
        c = REMOTE.serial_json("config")
        ok = r.get("ok") and c["halow"]["mode"] == "ap" and c["eth"]["mode"] == "wan" and c["sys"]["remote_admin"] is False
        REMOTE.serial_apply({"eth": REMOTE_ETH, "halow": {"mode": "sta"}, "sys": {"remote_admin": True},
                             "wifi": {"mode": "ap", "lan": {"ip": "192.168.5.1", "mask": "255.255.255.0", "dhcp": True,
                                                            "dhcp_start": "192.168.5.100", "dhcp_end": "192.168.5.150"}}}, wait=5)
        remote_link(180)
        return (ok, f"after reset: halow {c['halow']['mode']}, eth {c['eth']['mode']}; re-provisioned over serial")
    check("factory reset API + re-provision over serial", factory)
    st = BASE.status()
    check("NTP time sync (needs internet)",
          lambda: (st["sys"]["time"] > 0, "synced") if st["sys"]["time"] else ("BLOCKED", "uplink has no internet"))


def phone_join(ssid, password, timeout=60):
    """Join an arbitrary network from the shell (used for the end-to-end test)."""
    adb(f"cmd wifi connect-network {ssid} wpa2 {password}")
    end = time.time() + timeout
    while time.time() < end:
        if f'"{ssid}"' in adb("cmd wifi status") and "inet " in adb("ip -4 addr show wlan0"):
            return PHONE_IP()
        time.sleep(3)
    raise TimeoutError(f"phone could not join {ssid}")


def g_e2e():
    """Client on REMOTE's LAN -> REMOTE -> HaLow -> BASE -> Wi-Fi uplink -> internet."""
    remote_link()
    try:
        ip = phone_join("HaLowRouter-DD60", "halowsetup", 90)
        time.sleep(8)
        check("phone on REMOTE's AP got a lease from REMOTE (192.168.5.x)", lambda: (ip.startswith("192.168.5."), ip))
        out = adb("ip route get 8.8.8.8")
        check("phone routes internet traffic via REMOTE's Wi-Fi (Android validated the chain)",
              lambda: ("wlan0" in out, out.strip().splitlines()[0] if out.strip() else out))
        r = phone_dns("192.168.5.1", "router.lan")
        check("REMOTE DNS proxy: router.lan -> 192.168.5.1", lambda: (r is not None and r[1] == ["192.168.5.1"], r))
        r = phone_dns("192.168.5.1", "example.com")
        check("REMOTE DNS proxy resolves internet names via BASE (two proxies chained)", lambda: (r is not None and r[0] == 0 and bool(r[1]), r))
        loss, avg = phone_ping("8.8.8.8", 20)
        check("ping 8.8.8.8 from REMOTE's LAN (double NAT across HaLow)", lambda: (loss <= 10, f"loss {loss}% avg {avg} ms"))
        # resolve through REMOTE's DNS proxy, then connect by IPv4 (toybox nc may try IPv6 first)
        g = phone_dns("192.168.5.1", "www.google.com")
        gip = g[1][0] if g and g[1] else "142.250.75.110"
        page = adb(rf"printf 'GET / HTTP/1.0\r\nHost: www.google.com\r\n\r\n' | timeout 20 nc -w 15 {gip} 80 | head -c 200", timeout=40)
        check("HTTP GET http://www.google.com/ from REMOTE's LAN (TCP through two NATs)",
              lambda: ("HTTP/1.0 200" in page or "HTTP/1.0 30" in page, page[:60].replace("\r", " ").replace("\n", " ")))
        # bulk download: public file hosts only serve HTTPS now and the phone shell has no TLS
        # client, so download the full google.com page body over plain HTTP instead
        t0 = time.time()
        n = adb(rf"printf 'GET / HTTP/1.0\r\nHost: www.google.com\r\nUser-Agent: Mozilla/5.0\r\n\r\n' | timeout 60 nc -w 20 {gip} 80 | wc -c", timeout=120)
        dt = time.time() - t0
        try:
            nbytes = int(n.strip().splitlines()[-1])
        except Exception:  # noqa: BLE001
            nbytes = 0
        check("download a full web page from the internet on REMOTE's LAN (via HaLow)",
              lambda: (nbytes > 20000, f"{nbytes} bytes in {dt:.1f} s = {nbytes*8/1000/max(dt,0.1):.0f} kbit/s"))
        st = REMOTE.serial_json("status")
        check("REMOTE NTP synced through the HaLow link", lambda: (st["sys"]["time"] > 1700000000, time.strftime("%H:%M:%S UTC", time.gmtime(st["sys"]["time"]))))
    finally:
        adb("cmd wifi forget-network $(cmd wifi list-networks | grep HaLowRouter-DD60 | head -1 | awk '{print $1}')")
        phone_join_base(150)


def g_ota():
    remote_admin_on()
    binp = os.path.join(HERE, "..", "build", "HaLowRouter.ino.bin")
    data = open(binp, "rb").read()
    check("OTA without CSRF header rejected",
          lambda: requests.post(REMOTE.url + "/api/ota", files={"firmware": ("x.bin", b"\x00" * 1024)}, auth=AUTH, timeout=60).status_code == 400)

    def garbage():
        r = requests.post(REMOTE.url + "/api/ota?size=4096", files={"firmware": ("x.bin", os.urandom(4096))}, auth=AUTH, headers=XRW, timeout=60)
        time.sleep(3)
        alive = REMOTE.get("/api/status").status_code == 200
        return (r.status_code == 500 and alive, f"{r.status_code} {r.text[:100]}; still running: {alive}")
    check("OTA with garbage image rejected, device keeps running", garbage)

    # an image built for the XIAO (build.ps1 -Board xiao) must be refused by an RC32 before
    # anything is switched; compile-only artefact, skipped when it has not been built
    xiao = os.path.join(HERE, "..", "build", "xiao", "HaLowRouter-xiao.bin")

    def wrong_board():
        if not os.path.exists(xiao):
            return (True, "skipped: build/xiao/HaLowRouter-xiao.bin not built")
        x = open(xiao, "rb").read()
        r = requests.post(REMOTE.url + f"/api/ota?size={len(x)}", files={"firmware": ("HaLowRouter-xiao.bin", x)},
                          auth=AUTH, headers=XRW, timeout=900)
        time.sleep(3)
        st = REMOTE.get("/api/status")
        alive = st.status_code == 200 and st.json()["sys"]["board"] == "rc32"
        return (r.status_code == 500 and "wrong firmware for this board" in r.text and alive,
                f"{r.status_code} {r.text[:120]}; still running rc32: {alive}")
    check("OTA with a XIAO image rejected by an RC32 (board tag), device keeps running", wrong_board)
    for R, label in ((REMOTE, "REMOTE over HaLow"), (BASE, "BASE over its own Wi-Fi AP")):
        def ota(R=R):
            t0 = time.time()
            r = requests.post(R.url + f"/api/ota?size={len(data)}", files={"firmware": ("HaLowRouter.ino.bin", data)},
                              auth=AUTH, headers=XRW, timeout=900)
            dt = time.time() - t0
            time.sleep(12)
            if R is BASE:
                phone_join_base()
            else:
                remote_link(180)
            st = R.wait_up(180)
            return (r.status_code == 200 and st["sys"]["uptime"] < 150,
                    f"HTTP {r.status_code}; {len(data)/1e6:.2f} MB in {dt:.0f} s = {len(data)*8/1000/dt:.0f} kbit/s incl. erase; "
                    f"rebooted, uptime {st['sys']['uptime']} s")
        check(f"OTA firmware upload {label}", ota)


def g_stress():
    import concurrent.futures as cf
    h0 = BASE.status()["sys"]

    def one(_):
        try:
            return requests.get(BASE.url + "/api/status", auth=AUTH, headers=XRW, timeout=30).status_code
        except Exception:  # noqa: BLE001
            return 0
    with cf.ThreadPoolExecutor(20) as ex:
        codes = list(ex.map(one, range(100)))
    time.sleep(3)
    h1 = BASE.status()["sys"]
    ok = codes.count(200)
    check("100 status requests, 20 in parallel: server survives",
          lambda: (ok >= 80 and h1["uptime"] >= h0["uptime"], f"{ok}/100 OK; heap {h0['heap_free']} -> {h1['heap_free']}, min {h1['heap_min']}"))
    loss, avg = phone_ping(REMOTE.lan_ip, 300)
    check("300 pings phone -> REMOTE across HaLow", lambda: (loss <= 5, f"loss {loss}% avg {avg} ms"))
    remote_admin_on()
    t0 = time.time()
    n, errs = 0, 0
    while time.time() - t0 < 120:
        try:
            REMOTE.get("/api/status", timeout=20).json()
            n += 1
        except Exception:  # noqa: BLE001
            errs += 1
    st = REMOTE.status()["sys"]
    check("2 min continuous API polling of REMOTE over HaLow",
          lambda: (errs <= n * 0.05, f"{n} ok, {errs} errors; REMOTE heap {st['heap_free']} min {st['heap_min']}, uptime {st['uptime']} s"))


def g_usb():
    """USB network adapter, tested from the USB host itself (this machine)."""
    if os.environ.get("HIL_USB") != "1":
        record("usb group", "SKIP", "set HIL_USB=1 with a unit in usb.mode=lan plugged into this machine")
        return
    rip = os.environ.get("HIL_USB_IP", "192.168.170.1")
    U = Router("USB", os.environ.get("HIL_USB_COM", ""), 80, rip)
    U.url = f"http://{rip}"

    def local_ip():
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect((rip, 9))
            return s.getsockname()[0]
        finally:
            s.close()
    me = local_ip()
    net = rip.rsplit(".", 1)[0] + "."
    check("USB host has an address in the USB LAN (DHCP)", lambda: (me.startswith(net), me))
    st = U.wait_up(60)
    u = st.get("usb", {})
    check("USB status: mode lan, started, link up",
          lambda: (u.get("mode") == "lan" and u.get("started") and u.get("mounted") and u.get("link"), u))
    check("USB LAN listed as up in lans[]",
          lambda: any(l["iface"] == "usb" and l["up"] for l in st["lans"]))
    check("USB lease recorded for this host",
          lambda: (any(l["iface"] == "usb" and l["ip"] == me for l in st["leases"]), [l for l in st["leases"] if l["iface"] == "usb"]))
    flag = "-n" if sys.platform.startswith("win") else "-c"
    out = subprocess.run(["ping", flag, "10", rip], capture_output=True, text=True, timeout=60).stdout
    check("ping router over USB x10", lambda: (("(0% loss)" in out) or (" 0% packet loss" in out), out.strip().splitlines()[-1] if out.strip() else out))
    # 1374 / 1438 B: the reply NTB (56 B header + frame) is an exact multiple of 64 B, which needs a ZLP
    # from the router; the others are neighbours and the largest unfragmented payload
    for size in (1374, 1375, 1438, 1439, 1472):
        o = subprocess.run(["ping", flag, "5", "-l" if flag == "-n" else "-s", str(size), rip],
                           capture_output=True, text=True, timeout=60).stdout
        check(f"ping router over USB, {size} B payload", lambda o=o: (("(0% loss)" in o) or (" 0% packet loss" in o), o.strip().splitlines()[-1] if o.strip() else o))

    def dns():
        tid, q = dns_query("example.com")
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(5)
        try:
            s.sendto(q, (rip, 53))
            r = s.recv(512)
        finally:
            s.close()
        return (struct.unpack(">H", r[:2])[0] == tid and (r[3] & 0x0F) == 0, f"{len(r)} B answer")
    if st["sys"].get("dns_proxy", True) is not False:
        check("DNS proxy answers on the USB LAN", dns)

    def internet():
        if not st["wan"]["up"]:
            return ("SKIP", "router WAN is down")
        if u.get("offer_gateway") is False:
            return ("SKIP", "offer_gateway is off")
        c = socket.create_connection(("1.1.1.1", 443), timeout=10, source_address=(me, 0))
        c.close()
        return (True, "TCP 1.1.1.1:443 from " + me)
    check("internet through the router's WAN from the USB address", internet)
    check("web UI throughput over USB (informational)", lambda: (True, f"{throughput(U, 6):.0f} kbit/s"))
    st2 = U.status()["usb"]
    check("USB counters move, no stall resets",
          lambda: (st2["rx_frames"] > u["rx_frames"] and st2["tx_frames"] > u["tx_frames"] and st2["stall_resets"] == u["stall_resets"], st2))
    if U.com:
        check("CDC-ACM console answers 'status' with usb.link true",
              lambda: (lambda j: (j["usb"]["link"] is True, j["usb"]))(U.serial_json("status")))


ALL = {"api": g_api, "validate": g_validate, "net": g_net, "dns": g_dns, "clients": g_clients, "fwd": g_fwd, "e2e": g_e2e,
       "halow": g_halow, "wifi": g_wifi, "sys": g_sys, "ota": g_ota, "stress": g_stress, "usb": g_usb}


def main():
    groups = sys.argv[1:] or list(ALL)
    phone_join_base()          # preflight: phone on BASE's AP, routing over Wi-Fi
    relay(BASE.port, BASE.lan_ip)
    try:
        remote_link()          # REMOTE's HaLow IP -> its relay (groups that need REMOTE fail on their own)
    except Exception as e:  # noqa: BLE001
        print(f"preflight: REMOTE not linked ({e})", flush=True)
    BASE.wait_up(120)
    for g in groups:
        print(f"\n===== {g} =====", flush=True)
        try:
            # BASE reboots (OTA, reboot API) clear its DHCP leases and REMOTE may come back on
            # another HaLow address: start every group with REMOTE's current one
            relay(BASE.port, BASE.lan_ip)   # no-op while the BASE relay is alive
            try:
                if REMOTE.serial_json("config")["halow"]["mode"] in ("sta", "mesh_point"):
                    remote_link(120)
            except Exception:  # noqa: BLE001
                pass
            ALL[g]()
        except Exception as e:  # noqa: BLE001
            record(f"group {g} aborted", False, f"{type(e).__name__}: {e}")
    p = sum(1 for r in RESULTS if r[1] == "PASS")
    f = sum(1 for r in RESULTS if r[1] == "FAIL")
    print(f"\n{p} passed, {f} failed, {len(RESULTS) - p - f} other")
    with open(os.path.join(HERE, "results.jsonl"), "a", encoding="utf-8") as fh:
        for r in RESULTS:
            fh.write(json.dumps({"t": time.strftime("%H:%M:%S"), "test": r[0], "result": r[1], "detail": str(r[2])}) + "\n")


if __name__ == "__main__":
    main()
