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
  groups: api validate validate_morse net dns clients fwd halow wifi sys ota stress usb multiwan

Bench settings (environment):
  ANDROID_SERIAL    the phone, when more than one adb device is connected
  HIL_BASE_AP_PASS  BASE's Wi-Fi AP password for the phone's shell join (default: the factory one)
  HIL_ETH=w5100     a W5100 module is wired to REMOTE (checked in "net", restored at 8 MHz SPI
                    on a 169.254.1.1/16 LAN after the factory-reset test)
  HIL_XIAO_COM      a XIAO's console port: "validate_morse" also checks the one-uplink rules there

Several uplinks (group "multiwan", skipped unless REMOTE's firmware switches between uplinks:
caps.max_uplinks > 1 and an `uplink` console command):
  REMOTE keeps its HaLow client uplink and adds a Wi-Fi client backup joined to BASE's AP; the
  phone moves to REMOTE's AP (HaLowRouter-DD60) for the data-path checks and back afterwards.
  HIL_MW_SLOW=1     also the slow cases (HaLow watchdog reboot, WAN watchdog, cold standby,
                    subnet-overlap refusal): about one more hour
  HIL_MW_ETH=1      also the Ethernet-uplink case: REMOTE's W5100 cabled to a PC adapter set
                    to a static 169.254.1.2/16 that answers ping (HIL_MW_ETH_GW: another address;
                    not 169.254.1.1, REMOTE's own W5100 LAN address in the other groups)
  HIL_MANUAL=1      also the steps that need a person (an Ethernet cable pull)
  HIL_MW_ONLY=T8,T12  only these cases (after T0 and the setup); the slow / Ethernet ones still
                    need their own switch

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


def _has_json_line(out):
    """A complete console line holding a JSON object has arrived."""
    return any(ln.strip().startswith(b"{") and ln.strip().endswith(b"}") for ln in out.split(b"\n")[:-1])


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
    def serial(self, cmd, wait=2.5, until=None):
        """Send one console line and collect the output for `wait` s, or until `until(bytes)` holds."""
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
            if until and until(out):
                break
        s.close()
        return out.decode("utf-8", "replace")

    def serial_json(self, cmd, tries=3, fast=False):
        """The reply is one JSON line. Log lines (on the USB CDC console also a backlog
        buffered before the port was opened) may come before or after it. The
        USB-Serial/JTAG console drops bytes when the host stalls for >100 ms, so a
        damaged reply is requested again. fast: stop reading at the first complete
        JSON line (status polling in the multiwan group)."""
        for attempt in range(tries):
            t = self.serial(cmd, until=_has_json_line if fast else None)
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

    def serial_reply(self, cmd, wait=2.5):
        """A command answered with one `OK ...` / `ERR ...` line (log lines around it are skipped);
        "" when no such line came."""
        out = self.serial(cmd, wait=wait, until=lambda b: re.search(rb"(?m)^(OK|ERR)\b.*\n", b) is not None)
        return next((ln.strip() for ln in out.splitlines() if re.match(r"(OK|ERR)\b", ln.strip())), "")

    def serial_apply(self, patch, wait=20):
        out = self.serial("config set " + json.dumps(patch), wait=2)
        if "OK saved" not in out:
            raise RuntimeError(f"{self.name} serial config failed: {out.strip()[-200:]}")
        time.sleep(wait)


BASE = Router("BASE", "COM18", 18082, "192.168.4.1")
REMOTE = Router("REMOTE", "COM5", 18081, "192.168.150.100")
# T14 (several uplinks): the PC on REMOTE's W5100 cable as the Ethernet uplink's gateway, and
# REMOTE's address there; both unlike REMOTE_ETH's LAN address below
ETH_PC_GW = os.environ.get("HIL_MW_ETH_GW", "169.254.1.2")
ETH_UPLINK_IP = "169.254.1.3" if ETH_PC_GW != "169.254.1.3" else "169.254.1.4"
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
    versions (such as Android 12) only do so for a network picked in the Settings UI, so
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


def phone_http(ip, port, path="/", auth=True, timeout=8, method="GET"):
    hdr = f"{method} {path} HTTP/1.0\\r\\nX-Requested-With: hil\\r\\n"
    if auth:
        hdr += "Authorization: Basic " + base64.b64encode(b"admin:admin").decode() + "\\r\\n"
    if method == "POST":
        hdr += "Content-Length: 0\\r\\n"
    hdr += "\\r\\n"
    return adb(f"printf '{hdr}' | timeout {timeout + 2} nc -w {timeout} {ip} {port} | head -c 600", timeout=timeout + 15)


def phone_post(ip, path, port=80, timeout=8):
    """POST without a body from the phone (CSRF header + Basic auth, like the UI); the raw reply."""
    return phone_http(ip, port, path, timeout=timeout, method="POST")


def http_code(raw):
    """Status code of a raw HTTP reply (0 when there was none)."""
    m = re.match(r"HTTP/1\.[01] (\d{3})", raw.strip())
    return int(m.group(1)) if m else 0


def http_json(raw):
    """JSON body of a raw HTTP reply (None when absent or cut off)."""
    # adb may hand each CRLF back as LF, CR CR LF or (CR CR LF read in text mode) LF LF, so blank
    # lines also sit between the headers: the body is the part after the blank run that is
    # followed by "{" or "[" (no header line starts with either)
    t = raw.replace("\r", "")
    if not http_code(t):
        return None
    m = re.search(r"\n[ \t]*\n\s*(?=[\[{])", t)
    try:
        return json.loads(t[m.end():]) if m else None
    except ValueError:
        return None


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


def ul(st, i):
    """The status `uplinks` entry of interface i; {} on firmware without it or when i is no uplink."""
    return next((u for u in st.get("uplinks", []) if u.get("iface") == i), {})


def halow_ip(st):
    """The unit's HaLow client address: its uplink entry, or the WAN block while HaLow is the
    WAN (firmware without `uplinks`). With several uplinks the WAN block follows the active one."""
    ip = st["halow"].get("ip") or ul(st, "halow").get("ip") \
        or (st["wan"].get("ip") if st["wan"].get("iface") == "halow" else "")
    return "" if ip in (None, "0.0.0.0") else ip


def halow_up(st):
    """HaLow associated with an address (its uplink link state, or the WAN's on older firmware)."""
    h = ul(st, "halow")
    return bool(st["halow"].get("connected")) and bool(h.get("link") if h else st["wan"]["up"]) and bool(halow_ip(st))


def remote_link(timeout=120):
    """Wait until REMOTE is associated over HaLow with its HaLow uplink up.
    (The STA-side "bw" is the bandwidth of the last received frame - beacons use the
    1/2 MHz primary - so configured bandwidth is always checked on the AP side.)"""
    end = time.time() + timeout
    # After a BASE reboot REMOTE can report its old DHCP address for ~30 s before it
    # re-associates and gets a new one: on DHCP, wait (a while) until BASE holds the lease.
    lease_wait_end = time.time() + min(45, timeout / 2)
    while time.time() < end:
        try:
            st = REMOTE.serial_json("status")
            if halow_up(st):
                ip = halow_ip(st)
                if ul(st, "halow").get("proto", st["wan"].get("proto")) == "dhcp" and time.time() < lease_wait_end \
                        and not base_has_lease(st["halow"].get("mac", ""), ip):
                    time.sleep(4)
                    continue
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
    check("BASE status: up to 3 uplinks on the Heltec backend (caps.max_uplinks)",
          lambda: (s["sys"].get("caps", {}).get("max_uplinks") == 3, s["sys"].get("caps", {}).get("max_uplinks")))
    check("BASE status: uplinks, routing and sys.last_restart present",
          lambda: (isinstance(s.get("uplinks"), list) and isinstance(s.get("routing"), dict)
                   and isinstance(s["sys"].get("last_restart"), dict),
                   {"uplinks": "uplinks" in s, "routing": "routing" in s, "last_restart": s["sys"].get("last_restart")}))
    check("BASE single uplink: one active uplinks entry, routing.multi false, wraps linked",
          lambda: (len(s.get("uplinks", [])) == 1 and ul(s, s["wan"]["iface"]).get("active") is True
                   and s.get("routing", {}).get("multi") is False and s["routing"].get("wraps") is True
                   and s["wan"].get("multi") is False,
                   {"uplinks": [(u.get("iface"), u.get("state")) for u in s.get("uplinks", [])], "routing": s.get("routing")}))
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


def validate_cases(board, backend):
    """The configs validation must reject, from validate_cases.json (shared with
    tools/check_validate_parity.js): [name, patch, needle, {"board": .., "backend": ..}?].
    A case is for the unit whose board and HaLow backend match; the defaults (rc32, heltec)
    stand for the bench BASE, whose running config the untagged cases are patched onto."""
    with open(os.path.join(HERE, "validate_cases.json"), encoding="utf-8") as f:
        cases = json.load(f)
    out = []
    for c in cases:
        want = {"board": "rc32", "backend": "heltec", **(c[3] if len(c) > 3 else {})}
        if (want["board"], want["backend"]) == (board, backend):
            out.append(tuple(c[:3]))
    return out


def g_validate():
    R = BASE
    before = R.get("/api/config?export=1").json()
    sy = R.status()["sys"]
    cases = validate_cases(sy.get("board", "rc32"), sy.get("halow_backend", "heltec"))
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

    def legacy_edit():
        # A whole document (a backup, GET /api/config) carries the legacy wan keys as a copy of
        # wan.ifs.<primary>. A tool that knows only those keys edits the copy, and the change must
        # reach the primary uplink instead of being dropped. Posting the saved document again (both
        # places back to the old value) restores it.
        p = R.status()["wan"]["iface"]
        doc = json.loads(json.dumps(before))
        dns2 = "9.9.9.9" if before["wan"].get("dns2") != "9.9.9.9" else "8.8.4.4"
        doc["wan"]["dns2"] = dns2
        R.apply(doc)
        w = R.get("/api/config?export=1").json()["wan"]
        R.apply(before)
        restored = R.get("/api/config?export=1").json() == before
        got = w.get("ifs", {}).get(p, {}).get("dns2")
        return (w.get("dns2") == dns2 and got == dns2 and restored,
                {"primary": p, "wan.dns2": w.get("dns2"), f"wan.ifs.{p}.dns2": got, "restored": restored})
    check("a whole document changed only in its legacy wan keys changes the primary uplink", legacy_edit)

    def wan_move():
        # The 1.2.0 page (cached across the OTA) or a read-modify-write script moves the one WAN by
        # posting the whole document back with only the modes changed: its legacy keys still copy
        # the old WAN's block, which must move along, as it does when a document has no wan.ifs.
        # For one boot BASE's Ethernet (no hat fitted) is the WAN and its Wi-Fi client is off, so
        # the result is read and the config restored over the console.
        legacy = {k: before["wan"].get(k) for k in ("dhcp", "ip", "mask", "gw", "dns1", "dns2")}
        if [u.get("iface") for u in R.status().get("uplinks", [])] != ["wifi"] or legacy["dhcp"] is not False \
                or before["wan"].get("ifs", {}).get("eth") == legacy:
            return "SKIP", "needs BASE on its Wi-Fi client alone, with a static address unlike wan.ifs.eth"
        doc = json.loads(json.dumps(before))
        doc["eth"]["mode"], doc["wifi"]["mode"] = "wan", "ap"
        restore = {"eth": {"mode": before["eth"]["mode"]}, "wifi": {"mode": before["wifi"]["mode"]},
                   "wan": {"ifs": before["wan"]["ifs"]}}

        def booted():   # BASE answers on its console again (it reboots after a save)
            end = time.time() + 60
            while time.time() < end:
                try:
                    return R.serial_json("config")
                except Exception:  # noqa: BLE001
                    time.sleep(3)
            return None

        def matches(c):
            return c is not None and c["eth"]["mode"] == before["eth"]["mode"] and \
                c["wifi"]["mode"] == before["wifi"]["mode"] and c["wan"].get("ifs") == before["wan"]["ifs"]
        applied, got = None, None
        try:
            # inside the try: a reply lost on the relay (BASE saved and reboots anyway) still restores
            r = R.post("/api/config", json.dumps(doc))
            applied = r.status_code == 200
            if not applied:
                return False, f"{r.status_code}: {r.text[:200]}"
            time.sleep(8)
            c = booted()
            got = {k: v for k, v in c["wan"]["ifs"]["eth"].items() if k in legacy} if c else None
        finally:
            if applied is not False:
                # every block given, read back, a few tries: a firmware that got it wrong (or a
                # dropped "OK saved" line) must not leave BASE without its uplink for the rest of the run
                ok = False
                for _ in range(3):
                    try:
                        R.serial("config set " + json.dumps(restore), wait=2)
                    except Exception:  # noqa: BLE001
                        pass
                    time.sleep(8)
                    if matches(booted()):
                        ok = True
                        break
                if not ok:
                    record("validate: BASE NOT RESTORED after the WAN move (eth / wifi modes, wan.ifs)", False,
                           "fix BASE's config by hand before running more groups")
                for step in (phone_join_base, lambda: R.wait_up(120)):
                    try:
                        step()
                    except Exception:  # noqa: BLE001
                        pass
                try:
                    if REMOTE.serial_json("config")["halow"]["mode"] in ("sta", "mesh_point"):
                        remote_link(120)
                except Exception:  # noqa: BLE001
                    pass
        restored = R.get("/api/config?export=1").json() == before
        return got == legacy and restored, {"wan.ifs.eth": got, "old WAN block": legacy, "restored": restored}
    check("a whole document moving the one WAN with no address edited takes its block along", wan_move)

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


def g_validate_morse():
    """One-uplink firmware (Morse HaLow backend): REMOTE while it runs rc32-morse, and the XIAO
    (HIL_XIAO_COM). Over serial only; every case is one the firmware must reject, so nothing is saved."""
    units = []
    try:
        if REMOTE.serial_json("status")["sys"].get("halow_backend") == "morse":
            units.append(REMOTE)
    except Exception:  # noqa: BLE001
        pass
    if os.environ.get("HIL_XIAO_COM"):
        units.append(Router("XIAO", os.environ["HIL_XIAO_COM"], 0, ""))
    if not units:
        record("validate_morse group", "SKIP", "no rc32-morse unit (REMOTE runs the Heltec backend) and HIL_XIAO_COM not set")
        return
    for U in units:
        st = U.serial_json("status")
        sy = st["sys"]
        for name, patch, needle in validate_cases(sy.get("board"), sy.get("halow_backend")):
            def t(patch=patch, needle=needle, U=U):
                r = U.serial_reply("config set " + json.dumps(patch))
                return (r.startswith("ERR") and needle.lower() in r.lower(), r)
            check(f"{U.name} validate rejects: {name}", t)
        check(f"{U.name} serial 'uplink' is refused on one-uplink firmware",
              lambda U=U: (lambda r: (r.startswith("ERR not available on this firmware"), r))(U.serial_reply("uplink")))
        check(f"{U.name} status: one uplink (caps.max_uplinks 1, routing.multi false, wraps linked)",
              lambda st=st: (st["sys"].get("caps", {}).get("max_uplinks") == 1 and len(st.get("uplinks", [])) == 1
                             and st.get("routing", {}).get("multi") is False and st["routing"].get("wraps") is True,
                             {"max_uplinks": st["sys"].get("caps", {}).get("max_uplinks"),
                              "uplinks": [u.get("iface") for u in st.get("uplinks", [])], "routing": st.get("routing")}))
        if st["wan"].get("iface") == "halow" and st["wan"].get("up") and st["wan"].get("proto") == "dhcp":
            check(f"{U.name} learns its DNS server from BASE's HaLow DHCP",
                  lambda st=st: (st["wan"].get("dns1") == "192.168.150.1", st["wan"].get("dns1")))


def g_net():
    sb, sr = BASE.status(), REMOTE.serial_json("status")
    check("HaLow link: REMOTE STA connected to BASE AP",
          lambda: (sr["halow"]["connected"] and sr["halow"]["bssid"] == sb["halow"]["bssid"],
                   f"rssi {sr['halow'].get('rssi')} dBm, noise {sr['halow'].get('noise')} dBm, AP {sb['halow']['bw']} MHz "
                   f"@ {sb['halow'].get('freq_khz', 0) / 1000} MHz"))
    check("BASE HaLow station list shows REMOTE (authorized)",
          lambda: any(c["mac"] == sr["halow"]["mac"] and c["state"] == "authorized" for c in sb["halow"]["clients"]))
    rip = halow_ip(sr)
    rgw = ul(sr, "halow").get("gw", sr["wan"]["gw"])
    check("REMOTE got its HaLow IP from BASE DHCP (pool .100-.199)",
          lambda: (halow_up(sr) and rip.startswith("192.168.150.") and rgw == "192.168.150.1", rip))
    check("BASE lease table has REMOTE on halow",
          lambda: any(l["iface"] == "halow" and l["ip"] == rip for l in sb["leases"]))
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
    check("BASE ping REMOTE across HaLow (API ping tool)", lambda: pingr(BASE, rip, True))
    check("BASE ping phone on Wi-Fi LAN", lambda: pingr(BASE, phone_ip, True))
    check("BASE ping tool: unresolvable host -> error",
          lambda: "cannot resolve" in BASE.get("/api/ping?host=no.such.host.invalid&count=1", timeout=40).json().get("error", ""))
    out = adb(f"ping -c 20 -i 0.2 -W 2 {rip} | tail -2")
    got = re.search(r"(\d+) received", out)
    # forwarding works when the echoes come back; one frame lost on the radio is not a routing fault
    check("phone -> REMOTE ping x20 through BASE + HaLow (crosses two NAT-enabled LANs), at most 1 lost",
          lambda: (got is not None and int(got.group(1)) >= 19, " | ".join(out.strip().splitlines())))
    out = adb(f"ping -c 30 -s 1400 -W 3 {rip} | tail -2")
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
    # the group before may have rebooted BASE: its web API answers before its uplink is up, and
    # every check here crosses that uplink
    BASE.wait_up(90, cond=lambda s: s.get("wan", {}).get("up") is True)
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
    # HIL_OTA_BIN / HIL_XIAO_BIN: frozen copies, so a build running meanwhile cannot change them
    binp = os.environ.get("HIL_OTA_BIN") or os.path.join(HERE, "..", "build", "HaLowRouter.ino.bin")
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
    xiao = os.environ.get("HIL_XIAO_BIN") or os.path.join(HERE, "..", "build", "xiao", "HaLowRouter-xiao.bin")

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


# ---------------------------------------------------------------------------
# several uplinks on REMOTE (group "multiwan")
# ---------------------------------------------------------------------------

REMOTE_AP, REMOTE_AP_PASS = "HaLowRouter-DD60", "halowsetup"
REMOTE_AP_LAN = {"ip": "192.168.5.1", "mask": "255.255.255.0", "dhcp": True,
                 "dhcp_start": "192.168.5.100", "dhcp_end": "192.168.5.150"}
# event counters, compared as deltas from the start of a case (never log text: logs wrap)
COUNTERS = {
    "switches": lambda s: s["wan"].get("switches") or 0,
    "reassocs": lambda s: (s["halow"].get("wd") or {}).get("reassocs") or 0,
    "default_foreign": lambda s: s.get("routing", {}).get("default_foreign") or 0,
    "dns_foreign": lambda s: s.get("routing", {}).get("dns_foreign") or 0,
    "dns_recorded": lambda s: s.get("routing", {}).get("dns_recorded") or 0,
    "default_blocked": lambda s: s.get("routing", {}).get("default_blocked") or 0,
    "dns_blocked": lambda s: s.get("routing", {}).get("dns_blocked") or 0,
}


def rs():
    """REMOTE's status over its console: the phone sits on REMOTE's AP for most of the group,
    so the web relays (which need it on BASE's AP) are not used."""
    return REMOTE.serial_json("status", fast=True)


def _poll(cond, timeout, inv=None, bad=None, period=0.5):
    """Sample REMOTE until cond(status) holds or timeout s pass; inv(status) returns "" or what was
    wrong with that sample (appended to bad). Returns (last status, seconds, cond met)."""
    t0, st = time.time(), None
    while True:
        try:
            s = rs()
        except Exception:  # noqa: BLE001 (rebooting, or a damaged reply: sample again)
            s = None
        if s is not None:
            st = s
            if inv is not None:
                why = inv(s)
                if why and bad is not None:
                    bad.append(f"{time.time() - t0:.0f}s: {why}")
            try:
                if cond is not None and cond(s):
                    return s, time.time() - t0, True
            except (KeyError, TypeError, IndexError):   # a field this firmware does not report
                pass
        if time.time() - t0 >= timeout:
            return st, time.time() - t0, False
        time.sleep(period)


def wait_rs(cond, timeout, what, inv=None, bad=None):
    """Poll REMOTE until cond(status) holds; returns (status, seconds taken)."""
    st, el, ok = _poll(cond, timeout, inv, bad)
    if not ok:
        last = "no status" if st is None else (
            f"active {st.get('wan', {}).get('iface')}; "
            + ", ".join(f"{u.get('iface')} {u.get('state')}"
                        + (f" ({u.get('reason')})" if u.get("reason") else "")
                        + (" link down" if u.get("link") is False else "")
                        for u in st.get("uplinks", [])))
        raise TimeoutError(f"REMOTE: {what} not seen within {timeout} s; last: {last}")
    return st, el


def watch(secs, inv=None, bad=None, period=0.5):
    """Sample REMOTE for secs s (inv/bad as in wait_rs); returns the last status."""
    return _poll(None, secs, inv, bad, period)[0]


def delta(st=None):
    """Snapshot the event counters (from st, or a fresh status); the returned function gives
    {counter: change since} for a later status."""
    s0 = st or rs()
    c0 = {k: f(s0) for k, f in COUNTERS.items()}

    def since(s=None):
        s = s or rs()
        return {k: f(s) - c0[k] for k, f in COUNTERS.items()}
    return since


def no_reboot():
    """An invariant for wait_rs/watch: REMOTE's uptime never goes back."""
    last = [0]

    def inv(s):
        u, prev = s["sys"]["uptime"], last[0]
        last[0] = u
        return f"rebooted (uptime {prev} -> {u} s)" if u < prev else ""
    return inv


def dns0(st):
    """lwIP's first DNS server (what the router itself resolves with)."""
    return (st.get("routing", {}).get("dns_global") or [""])[0]


def expect_route(iface, dns):
    """Invariant: the default route is on iface and lwIP's first DNS server is dns."""
    def inv(s):
        why = []
        if s["wan"].get("default_if") != iface:
            why.append(f"default_if {s['wan'].get('default_if')}")
        if dns0(s) != dns:
            why.append(f"dns_global[0] {dns0(s)}")
        return ", ".join(why)
    return inv


def switches(st):
    return st["wan"].get("switches") or 0


def switched(st, n0, to):
    """A switch happened since the counter read n0, and `to` is active now."""
    return switches(st) > n0 and st["wan"].get("iface") == to


def last_switch(st):
    return st["wan"].get("last_switch") or {}


def healthy_pair(st):
    """Both uplinks healthy with HaLow active (the group's resting state)."""
    return ul(st, "halow").get("state") == "healthy" and ul(st, "wifi").get("state") == "healthy" \
        and st["wan"].get("iface") == "halow"


def wifi_ip(st):
    ip = ul(st, "wifi").get("ip") or st["wifi"].get("sta_ip") or ""
    return "" if ip == "0.0.0.0" else ip


def uplink_cmd(args, R=None):
    """A serial `uplink ...` command that must succeed; returns its OK line."""
    r = (R or REMOTE).serial_reply("uplink " + args)
    if not r.startswith("OK"):
        raise RuntimeError(f"`uplink {args}`: {r or 'no reply'}")
    return r


def fault(iface, mode, secs=None):
    """Inject a RAM-only test fault on one uplink (auto-expires after secs; `none` clears)."""
    return uplink_cmd(f"fault {iface} {mode}" + (f" {secs}" if secs else ""))


def use(iface):
    """Pin the active uplink (`auto` returns to automatic selection)."""
    return uplink_cmd(f"use {iface}")


def phone_ip():
    m = re.search(r"inet (\d+\.\d+\.\d+\.\d+)/", adb("ip -4 addr show wlan0"))
    return m.group(1) if m else ""


def phone_on_remote(timeout=120, net="192.168.5.", inet=True):
    """Put the phone on REMOTE's AP and wait for a REMOTE lease and, with inet, its internet route
    over Wi-Fi (Android validated the path through REMOTE). Returns the phone's IP. Needed after
    every reboot of either unit: the phone may have moved to another saved network."""
    end, asked, ip = time.time() + timeout, 0, ""
    while time.time() < end:
        ip = phone_ip()
        if f'"{REMOTE_AP}"' in adb("cmd wifi status") and ip.startswith(net):
            if not inet or "wlan0" in adb("ip route get 8.8.8.8"):
                return ip
        elif time.time() - asked > 30:
            adb(f"cmd wifi connect-network {REMOTE_AP} wpa2 {REMOTE_AP_PASS}")
            asked = time.time()
        time.sleep(3)
    raise TimeoutError(f"phone not on {REMOTE_AP} with a {net}x address" + (" and an internet route" if inet else "")
                       + f" (wlan0 {ip or 'none'})")


def bg_ping(target, secs):
    """Start `ping -i 1 -W 1 -c secs target` on the phone in the background. Returns a function
    that waits for it and gives (loss %, longest outage in s). The outage is the longest run of
    lost sequence numbers: a loss rate over the whole run would hide how long traffic stopped."""
    p = subprocess.Popen(["adb", "shell", f"ping -i 1 -W 1 -c {secs} {target}"],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def result():
        try:
            out = p.communicate(timeout=secs + 60)[0]
        except subprocess.TimeoutExpired:
            p.kill()
            out = p.communicate()[0]
        got = {int(m) for m in re.findall(r"icmp_seq=(\d+)", out)}
        run = longest = lost = 0
        for seq in range(1, secs + 1):
            run = 0 if seq in got else run + 1
            lost += seq not in got
            longest = max(longest, run)
        return round(100 * lost / secs), longest
    return result


def base_lists_remote(rname, ip, timeout=45):
    """Poll BASE's client list (console) until REMOTE's unit appears once at ip; (units, seconds)."""
    t0, units = time.time(), None
    while True:
        try:
            units = [u for u in BASE.serial_json("clients")["units"] if u.get("name") == rname]
        except Exception:  # noqa: BLE001
            units = None
        if (units and len(units) == 1 and units[0].get("ip") == ip) or time.time() - t0 > timeout:
            return units, time.time() - t0
        time.sleep(3)


def g_multiwan():
    """REMOTE with two uplinks: HaLow client to BASE (first) and a Wi-Fi client backup joined to
    BASE's AP. BASE stays single-uplink and is only changed over its console here, because a web
    apply moves the phone back to BASE's AP."""
    try:
        st = rs()
    except Exception as e:  # noqa: BLE001
        record("multiwan group", False, f"REMOTE console: {type(e).__name__}: {e}")
        return
    mx = st["sys"].get("caps", {}).get("max_uplinks", 1)
    if mx < 2:
        record("multiwan group", "SKIP", f"REMOTE's firmware supports one uplink (caps.max_uplinks {mx})")
        return
    # caps.max_uplinks (what the config accepts) comes before the switching engine and its console
    # command: without them two uplinks never both report healthy, and the setup below would only
    # reconfigure and reboot REMOTE. Probed before anything is changed. With the engine, REMOTE on
    # one uplink (as here, before the setup) answers "ERR only one uplink is configured".
    eng = REMOTE.serial_reply("uplink") or REMOTE.serial_reply("uplink")   # the console can drop a reply
    if eng.startswith("ERR unknown command"):
        record("multiwan group", "SKIP", f"REMOTE's firmware has no uplink engine yet (`uplink`: {eng})")
        return
    if not eng:
        record("multiwan group", False, "REMOTE console: no reply to `uplink`")
        return
    slow, eth_case = os.environ.get("HIL_MW_SLOW") == "1", os.environ.get("HIL_MW_ETH") == "1"

    # --- preflight (phone still on BASE's AP): does BASE's uplink reach the internet?
    phone_join_base()

    def recv(host):
        try:
            return BASE.get(f"/api/ping?host={host}&count=2", timeout=40).json().get("recv", 0)
        except Exception:  # noqa: BLE001
            return 0
    # both default probe hosts: T1 counts every probe, and a host BASE's upstream does not
    # answer caps the share at 2/3 although both uplinks stay healthy
    hosts_ok = {h: bool(recv(h)) for h in ("1.1.1.1", "8.8.8.8")}
    online = any(hosts_ok.values())
    if not online:
        record("multiwan", "BLOCKED", "BASE uplink has no internet: reduced subset (T0, T2, T2b, T12, T13), internet probe off")
    sb = BASE.status()
    base_ch, base_ssid = sb["wifi"].get("ap_channel", 6), sb["wifi"].get("ap_ssid", "HaLowRouter-DDC4")
    # one-uplink unit: the web route exists but refuses (checked now, while the BASE relay works)
    check("multiwan T12 BASE (one uplink): POST /api/uplink/use -> 409",
          lambda: (lambda r: (r.status_code == 409, f"{r.status_code} {r.text[:100]}"))(BASE.post("/api/uplink/use?iface=wifi")))

    setup = {"eth": REMOTE_ETH, "halow": {"mode": "sta"},
             "wifi": {"mode": "apsta", "ap_channel": base_ch, "sta_ssid": base_ssid,
                      "sta_pass": os.environ.get("HIL_BASE_AP_PASS", "halowsetup"), "lan": REMOTE_AP_LAN},
             "wan": {"order": ["eth", "halow", "wifi"], "ifs": {"halow": {"dhcp": True}, "wifi": {"dhcp": True}},
                     "inet_probe": "auto" if online else "off", "probe_s": 5, "fail_n": 3, "ok_n": 3,
                     "failback_s": 60, "wifi_standby": "hot"},
             # off, so the LAN-side admin requests (T7, T12, T13) also test what counts as the LAN
             "sys": {"dns_proxy": True, "remote_admin": False, "wan_watchdog_min": 0}}

    def settle(timeout=180):
        """Clear faults and the pin, then wait for the resting state."""
        for i in ("halow", "wifi"):
            REMOTE.serial_reply(f"uplink fault {i} none")
        REMOTE.serial_reply("uplink use auto")
        return wait_rs(healthy_pair, timeout, "both uplinks healthy with HaLow active")[0]

    def apply_remote(patch):
        """Config change on REMOTE (reboot), back to the resting state, phone on REMOTE's AP."""
        REMOTE.serial_apply(patch, wait=25)
        st = wait_rs(healthy_pair, 150, "both uplinks healthy after the reboot")[0]
        phone_on_remote(inet=online)
        return st

    # --- T0: the single-uplink config as stored before any multi-uplink setting
    def t0():
        c, s = REMOTE.serial_json("config"), rs()
        w = c["wan"]
        legacy = {k: w.get(k) for k in ("dhcp", "ip", "mask", "gw", "dns1", "dns2")}
        check("multiwan T0 compatibility: wan.ifs.halow mirrors the legacy wan block, default order",
              lambda: (w.get("ifs", {}).get("halow") == legacy and w.get("order") == ["eth", "halow", "wifi"],
                       {"legacy": legacy, "ifs.halow": w.get("ifs", {}).get("halow"), "order": w.get("order")}))
        check("multiwan T0 compatibility: one uplink, routing.multi false, wraps linked",
              lambda: (len(s.get("uplinks", [])) == 1 and s.get("routing", {}).get("multi") is False
                       and s["routing"].get("wraps") is True, {"uplinks": len(s.get("uplinks", [])), "routing": s.get("routing")}))
        r = REMOTE.serial_reply('config set {"wan":{"dhcp":true}}')
        check("multiwan T0 compatibility: a legacy-only wan patch is accepted", lambda: (r.startswith("OK saved"), r))
        if r.startswith("OK"):
            time.sleep(20)   # it reboots; the setup below reboots it once more

    # --- fast cases
    def t1():
        st = settle()
        h, w, wan, rt = ul(st, "halow"), ul(st, "wifi"), st["wan"], st.get("routing", {})
        check("multiwan T1 steady state: HaLow active, Wi-Fi a healthy standby, default route on HaLow",
              lambda: (wan.get("multi") is True and wan.get("iface") == "halow" and wan.get("default_if") == "halow"
                       and rt.get("present") == ["halow", "wifi"] and h.get("active") is True
                       and w.get("state") == "healthy" and w.get("active") is False,
                       {"wan": {k: wan.get(k) for k in ("multi", "iface", "default_if", "health")},
                        "present": rt.get("present"), "states": (h.get("state"), w.get("state"))}))
        check("multiwan T1 internet probe AUTO resolves to on with two uplinks",
              lambda: (wan.get("inet_probe") is True, wan.get("inet_probe")))
        check("multiwan T1 both uplinks answer the gateway and internet probes",
              lambda: (all(u.get("gw_ok") is True and u.get("inet_ok") is True for u in (h, w)),
                       [(u.get("iface"), u.get("gw_ok"), u.get("gw_rtt_ms"), u.get("inet_ok"), u.get("inet_rtt_ms")) for u in (h, w)]))
        check("multiwan T1 each uplink keeps the DNS server of its own lease",
              lambda: (h.get("dns1") == "192.168.150.1" and w.get("dns1") == "192.168.4.1", (h.get("dns1"), w.get("dns1"))))
        check("multiwan T1 the router resolves through the active uplink's DNS; wraps linked",
              lambda: (wan.get("dns1") == "192.168.150.1" and dns0(st) == "192.168.150.1" and rt.get("wraps") is True,
                       {"wan.dns1": wan.get("dns1"), "dns_global": rt.get("dns_global"), "wraps": rt.get("wraps")}))
        # Both uplinks reach the internet through BASE's NAPT, which tracks echoes by their id: ids
        # shared between the targets or the uplinks lose replies or hand them to the other uplink.
        # The verdicts above hold with one answer per round, so count every probe. Over 120 s
        # (~72 probes per uplink; a round still open at either sample moves the ratio by at most
        # 3) the bench's 5-15 % HaLow loss stays above 0.75, while shared or stolen ids lose a
        # third of the probes or more (<= 0.67, <= 0.71 with an open round).
        st1, st2 = rs(), watch(120, period=5)
        # halow_guard_active only says the memory guard's wraps are linked and have run; the guard
        # is idle when its low-memory drop counters stand still. Its bulk-TX floor is 48 KB:
        # demand 16 KB of headroom above it.
        m1, m2 = st1.get("mem", {}), st2.get("mem", {})
        drops = {k: (m2.get(k) or 0) - (m1.get(k) or 0) for k in ("halow_tx_dropped_lowmem", "halow_rx_dropped_lowmem")}
        check("multiwan T1 internal RAM with two hot uplinks (memory guard idle over 120 s)",
              lambda: ((m2.get("int_free") or 0) >= 65536 and not any(drops.values()),
                       {**{k: m2.get(k) for k in ("int_free", "int_min", "int_largest")}, "lowmem_drops": drops,
                        "heap_free": st2["sys"].get("heap_free")}))

        def answered():
            out = {}
            for i in ("halow", "wifi"):
                a, b = ul(st1, i), ul(st2, i)
                sent = (b.get("probes_sent") or 0) - (a.get("probes_sent") or 0)
                ok = (b.get("probes_ok") or 0) - (a.get("probes_ok") or 0)
                out[i] = round(ok / sent, 2) if sent > 0 else None
            return all(v is not None and v >= 0.75 for v in out.values()), f"answered share over 120 s: {out}"
        if all(hosts_ok.values()):
            check("multiwan T1 every probe is answered through BASE's NAT (both internet targets)", answered)
        else:
            record("multiwan T1 every probe is answered through BASE's NAT (both internet targets)", "BLOCKED",
                   f"BASE's own ping does not reach every probe host: {hosts_ok}")

    def t2():
        st0 = settle()
        d, bad, inv = delta(st0), [], expect_route("halow", "192.168.150.1")
        fault("wifi", "link", 15)
        wait_rs(lambda s: ul(s, "wifi").get("state") != "healthy", 30, "Wi-Fi leaving healthy", inv, bad)
        st, el = wait_rs(lambda s: ul(s, "wifi").get("state") == "healthy", 150, "Wi-Fi healthy again", inv, bad)
        dd = d(st)
        check("multiwan T2 a reconnecting hot standby (Wi-Fi) takes neither the default route nor DNS",
              lambda: (not bad and dd["default_foreign"] == 0 and dd["dns_foreign"] == 0 and dd["switches"] == 0,
                       f"Wi-Fi healthy again after {el:.0f} s; deltas {dd}; bad samples {bad[:5]}"))

    def t2b():
        settle()
        use("wifi")
        st, _ = wait_rs(lambda s: s["wan"].get("iface") == "wifi", 10, "Wi-Fi active after `uplink use wifi`")
        d, bad, inv = delta(st), [], expect_route("wifi", "192.168.4.1")
        fault("halow", "link", 15)
        wait_rs(lambda s: ul(s, "halow").get("state") != "healthy", 30, "HaLow leaving healthy", inv, bad)
        st, el = wait_rs(lambda s: ul(s, "halow").get("state") == "healthy", 120, "HaLow healthy again", inv, bad)
        dd = d(st)
        check("multiwan T2b a reconnecting HaLow standby takes neither the default route nor DNS",
              lambda: (not bad and dd["default_foreign"] == 0 and dd["dns_foreign"] == 0,
                       f"HaLow healthy again after {el:.0f} s; deltas {dd}; bad samples {bad[:5]}"))
        n0 = switches(st)
        use("auto")
        st, el = wait_rs(lambda s: switched(s, n0, "halow"), 90, "failback to HaLow after `uplink use auto`")
        ls, hs = last_switch(st), ul(st, "halow").get("healthy_s")
        check("multiwan T2b back to automatic: failback once HaLow has been healthy for the hold (not at once)",
              lambda: ("failback" in ls.get("reason", "") and el <= 75 and (hs or 0) >= 59,
                       f"after {el:.0f} s, HaLow healthy {hs} s: {ls.get('reason')}"))

    def t3():
        settle()
        phone_on_remote()
        st0 = rs()
        rname, n0 = st0["sys"]["hostname"], switches(st0)
        ping_done = bg_ping("8.8.8.8", 150)
        time.sleep(3)
        fault("halow", "link", 45)
        st, _ = wait_rs(lambda s: switched(s, n0, "wifi"), 20, "switch to Wi-Fi")
        ls, fs = last_switch(st), ul(st, "halow").get("fault_set_s")
        check("multiwan T3 HaLow link lost: switch to Wi-Fi within 5 s",
              lambda: ("link down" in ls.get("reason", "") and fs is not None and ls.get("at_s", 1e9) - fs <= 5,
                       f"{ls.get('at_s', 0) - (fs or 0)} s after the fault: {ls.get('reason')}"))
        wip = wifi_ip(st)
        units, el = base_lists_remote(rname, wip)
        check("multiwan T3 BASE's client list shows REMOTE once, at its Wi-Fi address",
              lambda: (bool(units) and len(units) == 1 and units[0].get("ip") == wip,
                       f"after {el:.0f} s: {[(u.get('ip'), u.get('parent')) for u in units or []]}, Wi-Fi {wip}"))
        st, el = wait_rs(lambda s: switched(s, n0 + 1, "halow"), 240, "failback to HaLow")
        hs = ul(st, "halow").get("healthy_s")
        check("multiwan T3 failback after HaLow has been healthy for the 60 s hold",
              lambda: ("failback" in last_switch(st).get("reason", "") and hs is not None and 59 <= hs <= 75,
                       f"{el:.0f} s after the switch, HaLow healthy {hs} s: {last_switch(st).get('reason')}"))
        loss, outage = ping_done()
        check("multiwan T3 phone's ping to 8.8.8.8 stops for at most 5 s at a hard switch",
              lambda: (outage <= 5, f"longest outage {outage} s, loss {loss}% over 150 s"))
        hip = halow_ip(st)
        units, el = base_lists_remote(rname, hip)
        check("multiwan T3 after failback BASE lists REMOTE at its HaLow address",
              lambda: (bool(units) and len(units) == 1 and units[0].get("ip") == hip,
                       f"after {el:.0f} s: {[u.get('ip') for u in units or []]}, HaLow {hip}"))

    def t4():
        settle()
        phone_on_remote()
        st0 = rs()
        d, n0, up, bad = delta(st0), switches(st0), no_reboot(), []
        up(st0)
        ping_done = bg_ping("8.8.8.8", 120)
        time.sleep(3)
        fault("halow", "gw", 90)
        t_set = time.time()
        st, _ = wait_rs(lambda s: switched(s, n0, "wifi"), 40, "switch to Wi-Fi", up, bad)
        ls, fs = last_switch(st), ul(st, "halow").get("fault_set_s")
        check("multiwan T4 HaLow gateway dead: switch to Wi-Fi within 25 s, HaLow still associated",
              lambda: (fs is not None and ls.get("at_s", 1e9) - fs <= 25 and st["halow"].get("connected") is True,
                       f"{ls.get('at_s', 0) - (fs or 0)} s after the fault: {ls.get('reason')}; "
                       f"connected {st['halow'].get('connected')}"))
        seen = {"tried": False, "reboot_in": []}

        def obs(s):
            wd = s["halow"].get("wd") or {}
            seen["tried"] |= wd.get("reassoc_tried") is True
            if wd.get("reboot_in_s") is not None:
                seen["reboot_in"].append(wd["reboot_in_s"])
            return up(s)
        st = watch(max(0, t_set + 88 - time.time()), obs, bad)
        dd, ri = d(st), seen["reboot_in"]
        check("multiwan T4 HaLow watchdog re-associates once, plans its restart 400-600 s out, no reboot",
              lambda: (dd["reassocs"] == 1 and seen["tried"] and bool(ri) and all(400 <= x <= 600 for x in ri) and not bad,
                       f"reassocs +{dd['reassocs']}, tried {seen['tried']}, reboot_in_s {min(ri) if ri else None}.."
                       f"{max(ri) if ri else None}; {bad[:3]}"))
        drops = ul(st, "halow").get("fault_drops") or 0
        # the filter wraps tcpip_input, which the HaLow driver calls for every received frame
        check("multiwan T4 the gateway fault also drops HaLow data-plane frames",
              lambda: (drops > 0, f"{drops} frames dropped"))
        st, el = wait_rs(lambda s: switched(s, n0 + 1, "halow"), 150, "failback to HaLow", up, bad)
        check("multiwan T4 failback within 120 s after the fault ends; watchdog calm again",
              lambda: (el <= 120 and (st["halow"].get("wd") or {}).get("stuck_s") == 0 and not bad,
                       f"{el:.0f} s: {last_switch(st).get('reason')}; wd {st['halow'].get('wd')}"))
        loss, outage = ping_done()
        check("multiwan T4 phone's ping to 8.8.8.8 stops for at most 25 s at a gateway failure",
              lambda: (outage <= 25, f"longest outage {outage} s, loss {loss}% over 120 s"))

    def t5():
        st0 = settle()
        d, n0 = delta(st0), switches(st0)
        fault("halow", "inet", 60)
        t_set = time.time()
        st, el = wait_rs(lambda s: ul(s, "halow").get("state") == "failed" and s["wan"].get("iface") == "wifi", 40,
                         "HaLow failed with Wi-Fi active")
        h = ul(st, "halow")
        check("multiwan T5 internet lost behind a live gateway: HaLow failed, switch to Wi-Fi",
              lambda: (h.get("gw_ok") is True and h.get("inet_ok") is False and switches(st) > n0,
                       f"after {el:.0f} s: gw_ok {h.get('gw_ok')}, inet_ok {h.get('inet_ok')}; {last_switch(st).get('reason')}"))
        st = watch(max(0, t_set + 55 - time.time()))
        dd = d(st)
        check("multiwan T5 HaLow watchdog stays quiet while the gateway answers",
              lambda: (dd["reassocs"] == 0, f"reassocs +{dd['reassocs']}"))
        n1 = switches(st)
        fault("halow", "none")
        st, el = wait_rs(lambda s: switched(s, n1, "halow"), 120, "failback to HaLow")
        check("multiwan T5 failback 60-90 s after the internet returns",
              lambda: (60 <= el <= 90, f"{el:.0f} s: {last_switch(st).get('reason')}"))

    def t6():
        st = settle()
        d, failed = delta(st), []
        for _ in range(3):
            fault("halow", "gw", 20)   # 20 s dead, then 40 s fine: shorter than the failback hold
            t0, seen = time.time(), [False]

            def obs(s, seen=seen):
                seen[0] |= ul(s, "halow").get("state") == "failed"
                return ""
            st = watch(max(0, t0 + 60 - time.time()), obs)
            failed.append(seen[0])
        dd = d(st)
        check("multiwan T6 flapping HaLow: failed in every cycle, one switch to Wi-Fi, no failback in between",
              lambda: (all(failed) and dd["switches"] == 1 and st["wan"].get("iface") == "wifi",
                       f"failed per cycle {failed}; switches +{dd['switches']}; on {st['wan'].get('iface')}"))
        st, el = wait_rs(lambda s: d(s)["switches"] >= 2, 90, "failback once the flapping stops")
        check("multiwan T6 failback once HaLow stays healthy",
              lambda: (d(st)["switches"] == 2 and st["wan"].get("iface") == "halow",
                       f"{el:.0f} s after the last cycle: {last_switch(st).get('reason')}"))

    def t6b():
        st0 = settle()
        d, bad = delta(st0), []
        fault("halow", "inet", 60)
        fault("wifi", "inet", 60)
        t_set = time.time()
        st = watch(50, lambda s: "" if s["wan"].get("up") else "WAN down", bad)
        dd = d(st)
        check("multiwan T6b nothing healthy: at most one switch, the WAN stays up, health failed",
              lambda: (dd["switches"] <= 1 and not bad and st["wan"].get("health") == "failed",
                       f"switches +{dd['switches']}, health {st['wan'].get('health')}; {bad[:3]}"))
        rest = max(0, t_set + 60 - time.time())   # until the faults expire
        st, el = wait_rs(lambda s: s["wan"].get("iface") == "halow" and ul(s, "halow").get("state") == "healthy",
                         rest + 150, "HaLow active and healthy")
        check("multiwan T6b back on HaLow within 150 s after the faults end",
              lambda: (True, f"{max(0, el - rest):.0f} s after they expired"))

    def t7():
        settle()
        phone_on_remote()
        n0 = switches(rs())
        fault("halow", "gw", 120)
        wait_rs(lambda s: switched(s, n0, "wifi"), 40, "switch to Wi-Fi")
        # 192.168.150.1 stays on-link on the data-dead HaLow: an answer proves the proxy uses Wi-Fi
        r = phone_dns("192.168.5.1", "example.com")
        check("multiwan T7 REMOTE's DNS proxy answers through Wi-Fi while HaLow passes no data",
              lambda: (r is not None and r[0] == 0 and bool(r[1]), r))
        check("multiwan T7 the router's resolver is on Wi-Fi's DNS (wan.dns1 = lwIP's first = 192.168.4.1)",
              lambda: (lambda s: (True, s["wan"].get("dns1")))(
                  wait_rs(lambda s: s["wan"].get("dns1") == dns0(s) == "192.168.4.1", 10, "resolver on 192.168.4.1")[0]))
        j = http_json(phone_http("192.168.5.1", 80, "/api/ping?host=example.com&count=2", timeout=20))
        check("multiwan T7 the router's own lookups work (ping tool resolves example.com)",
              lambda: (bool(j) and (j.get("recv") or 0) >= 1, j))
        fault("halow", "none")
        wait_rs(lambda s: switched(s, n0 + 1, "halow"), 150, "failback to HaLow")
        check("multiwan T7 after failback the resolver is back on HaLow's DNS",
              lambda: (lambda s: (True, s["wan"].get("dns1")))(
                  wait_rs(lambda s: s["wan"].get("dns1") == dns0(s) == "192.168.150.1", 10, "resolver on 192.168.150.1")[0]))

    def t7b():
        settle()
        use("wifi")
        st, _ = wait_rs(lambda s: s["wan"].get("iface") == "wifi", 10, "Wi-Fi active after `uplink use wifi`")
        d, bad = delta(st), []
        inv = lambda s: "" if dns0(s) == "192.168.4.1" else f"dns_global[0] {dns0(s)}"   # noqa: E731
        fault("halow", "link", 10)
        wait_rs(lambda s: ul(s, "halow").get("state") != "healthy", 30, "HaLow leaving healthy", inv, bad)
        st, el = wait_rs(lambda s: ul(s, "halow").get("state") == "healthy", 120, "HaLow healthy again", inv, bad)
        dd = d(st)
        check("multiwan T7b a standby's new DHCP lease records its DNS without touching the resolver",
              lambda: (not bad and dd["dns_foreign"] == 0 and dd["dns_recorded"] >= 1
                       and ul(st, "halow").get("dns1") == "192.168.150.1",
                       f"deltas {dd}; HaLow dns1 {ul(st, 'halow').get('dns1')}; bad samples {bad[:5]}"))
        use("auto")

    def t8():
        st = settle()
        lr0, wip, up, bad = st["sys"].get("last_restart"), wifi_ip(st), no_reboot(), []
        up(st)

        def base_rule(ip):
            BASE.serial_apply({"port_forwards": [{"enabled": True, "name": "mw-standby", "proto": "tcp",
                                                  "ext_port": 8080, "ip": ip, "port": 8080}]}, wait=25)
        lst = None
        try:
            # BASE's reboot drops both of REMOTE's uplinks at once: REMOTE must ride it out
            base_rule(wip)
            # Wi-Fi is back first and carries the traffic; HaLow takes over only after it has been
            # healthy for the 60 s failback hold: BASE boot ~25 s + re-association + 3 probe rounds
            # + 60 s can pass 175 s
            st, el = wait_rs(healthy_pair, 300, "both uplinks healthy after BASE's reboot", up, bad)
            check("multiwan T8 BASE reboot (both uplinks down): REMOTE recovers without rebooting",
                  lambda: (not bad and st["sys"].get("last_restart") == lr0, f"healthy after {el:.0f} s; {bad[:3]}"))
            if wifi_ip(st) != wip:
                wip = wifi_ip(st)
                base_rule(wip)
                wait_rs(healthy_pair, 300, "both uplinks healthy after BASE's reboot")
            for _ in range(2):   # the rule names the phone's lease, which REMOTE's reboot may move
                ip = phone_on_remote()
                apply_remote({"port_forwards": [{"enabled": True, "name": "mw-phone", "proto": "tcp",
                                                 "ext_port": 8080, "ip": ip, "port": 9000}]})
                if phone_ip() == ip:
                    break
            st = rs()
            if wifi_ip(st) != wip:   # REMOTE's reboot moved its Wi-Fi lease
                wip = wifi_ip(st)
                base_rule(wip)
                wait_rs(healthy_pair, 300, "both uplinks healthy after BASE's reboot")
                phone_on_remote()
            adb("pkill -f 'nc -L -p 9000'; true")
            lst = subprocess.Popen(["adb", "shell", "nc -L -p 9000 cat"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(2)
            out = adb("printf hello | timeout 15 nc -w 5 192.168.150.1 8080", timeout=40)
            check("multiwan T8 a TCP forward reaches REMOTE through its standby (Wi-Fi) uplink and the reply returns",
                  lambda: ("hello" in out, f"{out.strip()[:60]!r}: BASE :8080 -> {wip}:8080 -> phone {ip}:9000"))
        finally:
            if lst is not None:
                adb("pkill -f 'nc -L -p 9000'; true")
                lst.kill()
            try:
                BASE.serial_apply({"port_forwards": []}, wait=25)
            except Exception as e:  # noqa: BLE001
                record("multiwan T8 cleanup: BASE port forward removed", False, f"{type(e).__name__}: {e}")
            apply_remote({"port_forwards": []})

    def t12():
        st0 = settle()
        n0 = switches(st0)
        use("wifi")
        st, el = wait_rs(lambda s: switched(s, n0, "wifi"), 10, "switch after `uplink use wifi`")
        check("multiwan T12 use wifi: switch within 5 s, pinned",
              lambda: (el <= 5 and st["wan"].get("pinned") == "wifi" and "manual" in last_switch(st).get("reason", ""),
                       f"{el:.0f} s, pinned {st['wan'].get('pinned')!r}: {last_switch(st).get('reason')}"))
        bad = []
        st = watch(60, lambda s: "" if s["wan"].get("iface") == "wifi" else f"on {s['wan'].get('iface')}", bad)
        check("multiwan T12 the pin holds for 60 s although HaLow is healthy",
              lambda: (not bad, bad[:3] or "stayed on Wi-Fi"))
        n1 = switches(st)
        use("auto")
        st, el = wait_rs(lambda s: switched(s, n1, "halow"), 30, "failback after `uplink use auto`")
        check("multiwan T12 use auto: failback at once (HaLow has been healthy longer than the hold)",
              lambda: (el <= 20 and "failback" in last_switch(st).get("reason", "") and not st["wan"].get("pinned"),
                       f"{el:.0f} s: {last_switch(st).get('reason')}"))
        phone_on_remote(inet=online)
        raw = phone_post("192.168.5.1", "/api/uplink/use?iface=wifi")
        check("multiwan T12 POST /api/uplink/use?iface=wifi from REMOTE's LAN -> 200",
              lambda: (http_code(raw) == 200 and (http_json(raw) or {}).get("active") == "wifi", raw.strip()[:120]))
        use("auto")
        r = BASE.serial_reply("uplink use wifi")
        check("multiwan T12 BASE (one uplink): serial `uplink use wifi` refused",
              lambda: (r.startswith("ERR only one uplink"), r))
        r = REMOTE.serial_reply("uplink use eth")
        check("multiwan T12 REMOTE: `uplink use eth` -> not a configured uplink",
              lambda: (r.startswith("ERR") and "not a configured uplink" in r, r))

    # --- slow cases
    def t9():
        st = settle()
        u_set, d, up, bad = st["sys"]["uptime"], delta(st), no_reboot(), []
        up(st)
        fault("halow", "gw", 700)
        st = watch(540, up, bad, period=60)
        check("multiwan T9 HaLow stuck while it is the top uplink: no reboot in the first 9 min",
              lambda: (not bad, f"reassocs +{d(st)['reassocs']}; {bad[:3]}"))
        last = st["sys"]["uptime"]
        st, _ = wait_rs(lambda s: s["sys"]["uptime"] < last, 360, "the HaLow watchdog reboot")
        lr = st["sys"].get("last_restart") or {}
        at = (lr.get("uptime_s") or 0) - u_set
        check("multiwan T9 ... then the HaLow watchdog reboots 10 min into the episode",
              lambda: (lr.get("cause") == "halow_wd" and 590 <= at <= 720, f"{lr}; {at} s after the fault"))
        r0 = (st["halow"].get("wd") or {}).get("restarts")
        st, el = wait_rs(lambda s: (s["halow"].get("wd") or {}).get("restarts") == 0, 120, "restart counter reset")
        check("multiwan T9 restart counter 0-1 after the reboot, 0 once HaLow passes data again",
              lambda: (r0 in (0, 1), f"first read {r0}, 0 after {el:.0f} s"))
        phone_on_remote()

    def t15():
        settle()
        try:
            REMOTE.serial_apply({"wan": {"order": ["eth", "wifi", "halow"], "inet_probe": "off", "failback_s": 0}}, wait=25)
            st, _ = wait_rs(lambda s: s["sys"]["uptime"] >= 120, 180, "uptime 120 s")
            record("multiwan T15d active uplink 120 s after boot (informational, expect wifi)", "INFO", st["wan"].get("iface"))
            st, _ = wait_rs(lambda s: ul(s, "wifi").get("state") == "healthy" and ul(s, "halow").get("state") == "healthy",
                            150, "both uplinks healthy")
            if st["wan"].get("iface") != "wifi":
                # HaLow won the boot: past the boot window failback_s 0 never moves back by itself, so
                # T15a-c's starting point (Wi-Fi active, automatic selection) is set by hand; `use auto`
                # keeps the healthy Wi-Fi because it is ahead in wan.order (T15c asserts the same)
                n = switches(st)
                use("wifi")
                wait_rs(lambda s: switched(s, n, "wifi"), 10, "switch after `uplink use wifi`")
                use("auto")
                st, _ = wait_rs(lambda s: s["wan"].get("iface") == "wifi" and not s["wan"].get("pinned"), 10,
                                "Wi-Fi active, automatic")
            # T15a: with the internet probe off only the gateway decides
            d, bad = delta(st), []
            fault("wifi", "inet", 60)
            st = watch(30, lambda s: "" if s["wan"].get("iface") == "wifi" and ul(s, "wifi").get("state") == "healthy"
                       else f"{s['wan'].get('iface')} active, Wi-Fi {ul(s, 'wifi').get('state')}", bad)
            check("multiwan T15a internet probe off: an internet-only fault changes nothing",
                  lambda: (not bad and d(st)["switches"] == 0 and ul(st, "wifi").get("inet_ok") is None,
                           f"inet_ok {ul(st, 'wifi').get('inet_ok')}; {bad[:3]}"))
            fault("wifi", "none")
            # T15b: a dead gateway still fails it over
            n0 = switches(st)
            fault("wifi", "gw", 60)
            t_set = time.time()
            st, _ = wait_rs(lambda s: switched(s, n0, "halow"), 40, "switch to HaLow")
            ls, fs = last_switch(st), ul(st, "wifi").get("fault_set_s")
            check("multiwan T15b internet probe off: Wi-Fi gateway dead -> HaLow within 25 s",
                  lambda: (fs is not None and ls.get("at_s", 1e9) - fs <= 25, f"{ls.get('at_s', 0) - (fs or 0)} s: {ls.get('reason')}"))
            # T15c: failback_s 0 never moves back by itself
            wait_rs(lambda s: ul(s, "wifi").get("state") == "healthy", max(0, t_set + 60 - time.time()) + 60, "Wi-Fi healthy again")
            bad = []
            st = watch(120, lambda s: "" if s["wan"].get("iface") == "halow" and s["wan"].get("failback_in_s") is None
                       and ul(s, "wifi").get("failback_in_s") is None else
                       f"{s['wan'].get('iface')} active, failback_in_s {s['wan'].get('failback_in_s')}", bad)
            check("multiwan T15c failback_s 0: stays on HaLow with Wi-Fi healthy, no failback planned",
                  lambda: (not bad, bad[:3] or "120 s on HaLow"))
            n1 = switches(st)
            use("wifi")
            st, el = wait_rs(lambda s: switched(s, n1, "wifi"), 10, "switch after `uplink use wifi`")
            use("auto")
            bad = []
            st = watch(20, lambda s: "" if s["wan"].get("iface") == "wifi" else f"on {s['wan'].get('iface')}", bad)
            check("multiwan T15c `use wifi` moves back by hand and `use auto` stays there",
                  lambda: (el <= 5 and not bad, f"switched in {el:.0f} s; {bad[:3]}"))
            # T9b: HaLow is a backup here, so a stuck HaLow never reboots the unit
            st = rs()
            d, up, bad = delta(st), no_reboot(), []
            up(st)
            fault("halow", "gw", 700)

            def no_plan(s):
                ri = (s["halow"].get("wd") or {}).get("reboot_in_s")
                return "; ".join(w for w in (up(s), "" if ri is None else f"reboot_in_s {ri}") if w)
            st = watch(720, no_plan, bad, period=60)
            check("multiwan T9b stuck HaLow as a backup: no reboot in 12 min, re-associated every 10 min",
                  lambda: (not bad and d(st)["reassocs"] >= 2, f"reassocs +{d(st)['reassocs']}; {bad[:3]}"))
            fault("halow", "none")
        finally:
            apply_remote(setup)

    def t10():
        settle()
        try:
            st = apply_remote({"sys": {"wan_watchdog_min": 1}})
            up, bad = no_reboot(), []
            up(st)
            fault("halow", "link", 100)
            st = watch(105, up, bad, period=5)
            check("multiwan T10 WAN watchdog: HaLow down 100 s with Wi-Fi up -> no reboot",
                  lambda: (not bad, bad[:3] or f"on {st['wan'].get('iface')}"))
            u_set = rs()["sys"]["uptime"]
            fault("halow", "link", 120)
            fault("wifi", "link", 120)
            st, _ = wait_rs(lambda s: s["sys"]["uptime"] < u_set, 150, "the WAN watchdog reboot")
            lr = st["sys"].get("last_restart") or {}
            at = (lr.get("uptime_s") or 0) - u_set
            check("multiwan T10 no uplink up for 1 min -> WAN watchdog reboot 60-90 s after both went down",
                  lambda: (lr.get("cause") == "wan_wd" and 60 <= at <= 90, f"{lr}; {at} s"))
        finally:
            apply_remote({"sys": {"wan_watchdog_min": 0}})

    def t11():
        settle()
        try:
            REMOTE.serial_apply({"wan": {"wifi_standby": "cold"}}, wait=25)
            st, el = wait_rs(lambda s: ul(s, "wifi").get("state") == "cold" and s["wifi"].get("sta_connected") is False
                             and s["wan"].get("iface") == "halow" and ul(s, "halow").get("state") == "healthy", 150,
                             "Wi-Fi in cold standby")
            check("multiwan T11 cold standby: Wi-Fi client parked while HaLow is healthy", lambda: (True, f"after {el:.0f} s"))
            n0 = switches(st)
            fault("halow", "link", 60)
            st, _ = wait_rs(lambda s: switched(s, n0, "wifi"), 40, "switch to the cold Wi-Fi standby")
            ls, fs = last_switch(st), ul(st, "halow").get("fault_set_s")
            check("multiwan T11 HaLow lost: the cold Wi-Fi standby carries traffic within 25 s",
                  lambda: (fs is not None and ls.get("at_s", 1e9) - fs <= 25, f"{ls.get('at_s', 0) - (fs or 0)} s: {ls.get('reason')}"))
            wait_rs(lambda s: switched(s, n0 + 1, "halow"), 240, "failback to HaLow")
            st, el = wait_rs(lambda s: ul(s, "wifi").get("state") == "cold" and s["wifi"].get("sta_connected") is False,
                             30, "Wi-Fi parked again")
            check("multiwan T11 after failback the Wi-Fi client is parked again within 15 s",
                  lambda: (el <= 15, f"{el:.0f} s"))
        finally:
            apply_remote({"wan": {"wifi_standby": "hot"}})

    def t13():
        settle()
        lan4 = dict(REMOTE_AP_LAN, ip="192.168.4.1", dhcp_start="192.168.4.100", dhcp_end="192.168.4.150")
        try:
            REMOTE.serial_apply({"wifi": {"lan": lan4}}, wait=25)
            ip = phone_on_remote(net="192.168.4.", inet=online)
            st, el = wait_rs(lambda s: ul(s, "wifi").get("state") == "refused" and s["wifi"].get("sta_connected") is False,
                             60, "Wi-Fi uplink refused and parked")
            w = ul(st, "wifi")
            check("multiwan T13 a Wi-Fi uplink inside the AP LAN's subnet is refused and parked; HaLow active",
                  lambda: (w.get("overlap") == "Wi-Fi AP LAN" and st["wan"].get("iface") == "halow",
                           f"after {el:.0f} s: overlap {w.get('overlap')!r}, active {st['wan'].get('iface')}"))
            r = phone_dns("192.168.4.1", "router.lan")
            check("multiwan T13 LAN DNS still answers: router.lan -> 192.168.4.1", lambda: (r is not None and r[1] == ["192.168.4.1"], r))
            if online:
                r2 = phone_dns("192.168.4.1", "example.com")
                check("multiwan T13 LAN DNS still forwards (example.com)", lambda: (r2 is not None and r2[0] == 0 and bool(r2[1]), r2))
            else:
                record("multiwan T13 LAN DNS still forwards (example.com)", "BLOCKED", "BASE uplink has no internet")
            out = phone_http("192.168.4.1", 80, "/api/status")
            check("multiwan T13 LAN admin still allowed: GET /api/status from the phone -> 200",
                  lambda: (http_code(out) == 200, out.strip()[:60]))
            k = REMOTE.serial_json("clients")
            check("multiwan T13 REMOTE lists the phone on its Wi-Fi LAN",
                  lambda: (any(dv.get("ip") == ip and dv.get("iface") == "wifi" for dv in k["devices"]), ip))
            # ... but a peer inside that subnet is not on the LAN when it comes in over the uplink:
            # the phone on BASE's AP (192.168.4.x too, routed to REMOTE's HaLow address) is refused
            # with remote_admin off
            name = "multiwan T13 admin on REMOTE's HaLow address from BASE's AP (peer inside REMOTE's LAN subnet) -> 403"
            bl = BASE.serial_json("config") if online else {}
            if not online:   # the phone may then send traffic beyond BASE's AP over mobile data
                record(name, "BLOCKED", "BASE uplink has no internet")
            elif not (bl["halow"]["lan"].get("nat") is True or bl["wifi"]["lan"].get("nat") is False):
                # esp-lwip NATs a forwarded packet only out of a netif without NAT: here the HaLow LAN
                record(name, "BLOCKED", "BASE NATs its AP LAN into its HaLow LAN (halow.lan.nat off): REMOTE would see 192.168.150.1")
            else:
                phone_join_base()
                relay(REMOTE.port, halow_ip(rs()))
                check(name, lambda: (lambda r: (r.status_code == 403 and "Admin access from the WAN" in r.text,
                                                f"{r.status_code} {r.text[:80]}"))(REMOTE.get("/api/status", timeout=15)))
        finally:
            REMOTE.serial_apply({"wifi": {"lan": REMOTE_AP_LAN}}, wait=25)
            wait_rs(healthy_pair, 150, "both uplinks healthy after the reboot")
            phone_on_remote(inet=online)

    def t14():
        settle()
        eth = {"mode": "wan", "chip": REMOTE_ETH.get("chip", "auto"), "spi_mhz": REMOTE_ETH.get("spi_mhz", 8)}
        try:
            # not REMOTE_ETH's LAN address (169.254.1.1): two owners of one address on this cable
            # make Windows mark the PC's address duplicate
            REMOTE.serial_apply({"eth": eth, "wan": {"order": ["eth", "halow", "wifi"], "ifs": {"eth": {
                "dhcp": False, "ip": ETH_UPLINK_IP, "mask": "255.255.0.0", "gw": ETH_PC_GW}}}}, wait=25)
            # a PC that does not answer leaves the uplink "down" (parked as dead after 30 s silent)
            st, el = wait_rs(lambda s: ul(s, "eth").get("state") in ("failed", "healthy", "down")
                             and s["wan"].get("iface") == "halow" and s["sys"]["uptime"] >= 40,
                             150, "Ethernet probed, HaLow active")
            e = ul(st, "eth")
            if e.get("state") == "down" or e.get("gw_ok") is not True:
                record("multiwan T14 Ethernet uplink parking", "BLOCKED",
                       f"the PC ({ETH_PC_GW}) does not answer ping: eth {e.get('state')}, gw_ok {e.get('gw_ok')}")
                return
            check("multiwan T14 Ethernet uplink without internet: failed, HaLow carries the traffic",
                  lambda: (e.get("state") == "failed" and e.get("inet_ok") is False, f"{e.get('state')}, inet_ok {e.get('inet_ok')}"))
            # uplinks[].link is down for a link fault whether or not it is parked: routing.eth_parked
            # tells whether the routing pass really holds the lwIP link down
            def parked(s):
                return ul(s, "eth").get("link") is False and s["routing"].get("eth_parked") is True

            def unparked(s):
                return ul(s, "eth").get("link") is True and s["routing"].get("eth_parked") is False
            fault("eth", "link", 40)
            st, el = wait_rs(parked, 10, "Ethernet link down and parked")
            check("multiwan T14 eth link fault parks the W5100 uplink within 5 s",
                  lambda: (el <= 5, f"{el:.0f} s; eth_reparks {st['routing'].get('eth_reparks')}"))
            wait_rs(lambda s: ul(s, "eth").get("fault") == "none", 50, "the link fault expiring")
            st, el = wait_rs(unparked, 60, "Ethernet unparked, link back")
            check("multiwan T14 unparked with its link back within 15 s of the fault expiring", lambda: (el <= 15, f"{el:.0f} s"))
            if os.environ.get("HIL_MANUAL") == "1":
                input("T14: pull REMOTE's Ethernet cable, then press Enter ")
                st, el = wait_rs(parked, 45, "Ethernet parked after the cable pull")
                check("multiwan T14 MANUAL cable pull: dead W5100 standby parked within 45 s",
                      lambda: (True, f"{el:.0f} s; eth_reparks {st['routing'].get('eth_reparks')}"))
                input("T14: plug the cable back in, then press Enter ")
                st, el = wait_rs(unparked, 90, "Ethernet unparked after re-plugging")
                check("multiwan T14 MANUAL re-plug: unparked, link back", lambda: (True, f"{el:.0f} s"))
            else:
                record("multiwan T14 MANUAL cable pull", "SKIP", "set HIL_MANUAL=1")
        finally:
            apply_remote({"eth": REMOTE_ETH, "wan": {"order": ["eth", "halow", "wifi"]}})

    def run(name, fn, needs_inet):
        if needs_inet and not online:
            record(f"multiwan {name}", "BLOCKED", "BASE uplink has no internet")
            return
        print(f"--- multiwan {name}", flush=True)
        try:
            fn()
        except Exception as e:  # noqa: BLE001
            record(f"multiwan {name} aborted", False, f"{type(e).__name__}: {e}")

    cases = [("T1", t1, True), ("T2", t2, False), ("T2b", t2b, False), ("T3", t3, True), ("T4", t4, True),
             ("T5", t5, True), ("T6", t6, True), ("T6b", t6b, True), ("T7", t7, True), ("T7b", t7b, True),
             ("T8", t8, True), ("T12", t12, False)]
    if slow:
        cases += [("T9", t9, True), ("T15+T9b", t15, True), ("T10", t10, True), ("T11", t11, True), ("T13", t13, False)]
    else:
        record("multiwan slow cases (T9, T15, T9b, T10, T11, T13)", "SKIP", "set HIL_MW_SLOW=1")
    if eth_case:
        cases.append(("T14", t14, True))
    else:
        record("multiwan T14 Ethernet uplink parking", "SKIP", f"set HIL_MW_ETH=1 (W5100 cabled to a PC at {ETH_PC_GW}/16)")
    only = {x.strip() for x in os.environ.get("HIL_MW_ONLY", "").split(",") if x.strip()}
    if only:   # a rerun of named cases ("T8,T12"; "T9b" picks "T15+T9b")
        cases = [c for c in cases if c[0] in only or set(c[0].split("+")) & only]
    try:
        run("T0", t0, False)
        try:
            REMOTE.serial_apply(setup, wait=25)
            wait_rs(healthy_pair, 120, "both uplinks healthy with HaLow active")
            phone_on_remote(inet=online)
        except Exception as e:  # noqa: BLE001
            record("multiwan setup", False, f"{type(e).__name__}: {e}")
            return
        for name, fn, needs_inet in cases:
            run(name, fn, needs_inet)
    finally:
        try:
            REMOTE.serial_apply({"eth": REMOTE_ETH, "halow": {"mode": "sta"},
                                 "wifi": {"mode": "ap", "ap_channel": 6, "lan": REMOTE_AP_LAN},
                                 "wan": {"order": ["eth", "halow", "wifi"], "failback_s": 60, "wifi_standby": "hot",
                                         "inet_probe": "auto", "ifs": {"halow": {"dhcp": True}}},
                                 "sys": {"remote_admin": True, "wan_watchdog_min": 0}, "port_forwards": []}, wait=25)
        except Exception as e:  # noqa: BLE001
            record("multiwan teardown: REMOTE back to one uplink", False, f"{type(e).__name__}: {e}")
        adb(f"cmd wifi forget-network $(cmd wifi list-networks | grep {REMOTE_AP} | head -1 | awk '{{print $1}}')")
        phone_join_base(150)
        remote_link(180)


ALL = {"api": g_api, "validate": g_validate, "validate_morse": g_validate_morse, "net": g_net, "dns": g_dns,
       "clients": g_clients, "fwd": g_fwd, "e2e": g_e2e, "halow": g_halow, "wifi": g_wifi, "sys": g_sys, "ota": g_ota,
       "stress": g_stress, "usb": g_usb, "multiwan": g_multiwan}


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
