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
  groups: api validate validate_morse net dns clients fwd e2e halow wifi sys ota stress usb usbwan multiwan multibase
          meshgw relay mgmt (run only when named)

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
  HIL_USB_IP   router address on the USB LAN (default: read from the unit's console when its port
               is known, HIL_USB_COM here, HIL_XIAO_COM for the XIAO; each unit has its own
               192.168.N.1 by default; else 192.168.170.1)
  HIL_USB_COM  the composite device's CDC-ACM serial port: console checks, and how the group finds
               the USB LAN address; without it (or HIL_USB_IP) a factory-default unit is not found

USB uplink (group "usbwan", skipped unless HIL_USB_WAN=1): an RC32 on the Heltec backend in
usb.mode=wan, its USB-C port plugged into this machine, which plays the phone: this machine's USB
network adapter has the address the unit's uplink gateway is (for a static uplink set up as SegAP
does, e.g. 10.48.1.1/24 with the unit at 10.48.1.2). The group reads the unit over its console
(HIL_USB_COM, required) and, with usb.wan_admin on, over HTTP at its USB uplink address.
  HIL_USB_WAN_GW  the gateway the unit must report for its USB uplink (default: not compared)

Station relay (group "relay", run only when named; serial only, no phone): REMOTE pings another
HaLow station of BASE over its console, with BASE's halow.ap_isolate off (answered) and on (not
answered), then turns isolation off again. Needs a second station associated with BASE (a XIAO).
  HIL_RELAY_PEER    that station's HaLow IP (default: from BASE's status, a XIAO first)

Several BASEs for one HaLow client (group "multibase", the F1 BASE selector). Phoneless: a run of
only this group never calls adb or starts a phone relay. Units are driven over their consoles, plus
HTTP on a local LAN only (the XIAO's USB LAN; REMOTE's W5100 LAN with HIL_ETH=w5100), and BASEs are
changed over their consoles only. Without HIL_MB_TIER the group only reports whether COM5's
firmware has the selector.
  HIL_MB_TIER       the tiers to run, comma-separated, in order:
                      baseline    RAM baseline into tests/ram_baseline.json (git-ignored) on the
                                  image before the selector (F2, 1.3.0): COM5, and the XIAO with
                                  HIL_XIAO_COM. Run it before flashing F1.
                      e0, f       COM5 on the F1 rc32-heltec / rc32-morse build, A = COM18
                      e0c         COM5 on F1 rc32-heltec with multiwan's Wi-Fi backup joined to A's
                                  AP (password HIL_BASE_AP_PASS)
                      two         R = the XIAO (HIL_XIAO_COM, default COM22; USB LAN at HIL_USB_IP)
                                  between A = COM18 and B = COM5, both on F1 rc32-heltec
                      h           R = a third RC32 (HIL_MB_HELTEC_COM); SKIP without one
                      xiao_flash  a manual step: a SKIP that lists the procedure
  HIL_MB_ONLY=E11,M6  tiers e0, f, two, h: only these cases (after the setup; M10 needs M1 and M5)
  HIL_MB_SLOW=1     also the slow cases (F14, e0c d, S1-S5): about two more hours
  HIL_MB_GHOST      the listed BSSID that no BASE has (default 02:11:22:33:44:55)
  HIL_MB_ONLINE=1   e0c: A's uplink reaches the internet (internet probe "auto"; otherwise "off")
  HIL_UPLINK_PASS   tier two: the password of A's upstream Wi-Fi, which B joins (default: read from
                    A's console config, kept in memory)
  HIL_MB_B_IP       tier two: B's static address on that network (default 192.168.8.251)
  HIL_MB_HELTEC_COM, HIL_MB_H_URL  tier h: the third RC32's console and its LAN web address
  HIL_ETH_SRC       with HIL_ETH=w5100: the PC's address on REMOTE's W5100 LAN (default: found from
                    the local 169.254 addresses)
  Passwords read from consoles stay in memory; record() scrubs them from all output.

Signed management (group "mgmt", firmware 1.9, docs/MGMT.md; run by name only, phoneless): a unit under
test reached on its uplink side and on its LAN, with tools/mgmt_ref.py as the signing client. See the
HIL_MGMT_* settings at g_mgmt below (HIL_MGMT_URL, HIL_MGMT_LAN, HIL_MGMT_COM, HIL_MGMT_TIERS, ...).

Several gateways on one 802.11s mesh (group "meshgw", F3; run by name only, it reconfigures BASE and REMOTE):
  tier A: BASE a classic mesh gateway with REMOTE a mesh point (A0, A0b), then BASE numbered gateway 1
  (pool share .100-.124, the DHCP filter on) with REMOTE following it: announcements (A1, A2), the
  selection with its gateway, DNS, web route, pin, kept gateway and undo of foreign writes (A3-A6b),
  the gateway watchdog ladder (A10: a PREQ instead of a restart) and a BASE reboot that keeps
  REMOTE's address (A11; A10b, the restart after the PREQ, A11b, a REMOTE reboot, and A14, the 300 s
  release, only with HIL_MESHGW_SLOW=1) and `mesh inject` test requests (MACs 02:48:4C:52:xx:xx) for the filter (A8, A8b). Tier B: REMOTE numbered
  gateway 2 with a Wi-Fi client uplink on BASE's AP: both gateways hear each other (B1, B2), and REMOTE's
  announcement faults raise conflicts on BASE (B4a-c). Then both units' settings are restored and
  REMOTE rejoins. Units are read over their consoles (`mesh`, `status`); without several-gateway
  firmware (caps.mesh_gw_max) on REMOTE only the BASE-alone legs run.
  HIL_MESHGW_SLOW   1: also the slow cases (A10b, A11b, A14)
  HIL_MESHGW_TIERS  the tiers to run (default ABCD; C and D are not in this firmware yet); the cases of
                    a tier left out are recorded as SKIP
  HIL_MESHGW_REMOTE_UPLINK  tier B: REMOTE's Wi-Fi client uplink. base-ap (default): BASE's AP over
                    DHCP (HIL_BASE_AP_PASS). static: HIL_UPLINK_SSID / HIL_UPLINK_PASS (default: BASE's
                    own wifi.sta_ssid / sta_pass, kept in memory) with HIL_MESHGW_REMOTE_IP (CIDR, e.g.
                    a.b.c.d/24) and HIL_MESHGW_REMOTE_GW; BASE pings that address first and tier B is
                    BLOCKED if something answers
"""
import ipaddress
import math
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

# passwords: the value of a SECRET_KEYS key in any dict, and every value given to secret(), never
# reach the console or results.jsonl (record() runs everything through redact()); they live in this
# process only
SECRET_KEYS = ("sta_pass", "ap_pass", "pass", "admin_pass", "token")   # token: a tunnel lease's (1.10)
_SECRETS = set()


def secret(v):
    """Remember a password (8+ characters, the firmware's minimum) so that redact() scrubs it from any
    text; returns it unchanged."""
    if isinstance(v, str) and len(v) >= 8:
        _SECRETS.add(v)
    return v


def redact(x):
    """x with every password replaced by "***": the value of a SECRET_KEYS key at any depth of a dict,
    and every value given to secret() inside any string."""
    if isinstance(x, dict):
        return {k: ("***" if k in SECRET_KEYS and isinstance(v, str) and v else redact(v)) for k, v in x.items()}
    if isinstance(x, list):
        return [redact(v) for v in x]
    if isinstance(x, tuple):
        return tuple(redact(v) for v in x)
    if isinstance(x, str):
        for s in sorted(_SECRETS, key=len, reverse=True):
            x = x.replace(s, "***")
    return x


for _k in ("HIL_BASE_AP_PASS", "HIL_UPLINK_PASS"):
    secret(os.environ.get(_k))


def record(name, ok, detail=""):
    name, detail = redact(name), redact(detail)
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
        # A native-USB console (the XIAO's TinyUSB CDC) leaves while the unit restarts and comes back
        # under the same name: wait for it to be there again instead of failing at once.
        t_open = time.time() + 20
        while True:
            try:
                s.open()
                break
            except serial.SerialException:
                if time.time() >= t_open:
                    raise
                time.sleep(1)
        s.reset_input_buffer()
        data = (cmd + "\n").encode()
        for i in range(0, len(data), 64):     # paced: small USB-CDC receive buffer
            s.write(data[i:i + 64])
            s.flush()
            time.sleep(0.01)
        out, end = b"", time.time() + wait
        while time.time() < end:
            try:
                out += s.read(4096)
            except serial.SerialException:   # the port left (the unit restarts): keep what came
                break
            if until and until(out):
                break
        try:
            s.close()
        except serial.SerialException:
            pass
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

    def serial_export(self):
        """The config with its secrets: `config export` (1.9 masks them in `config`, as GET /api/config does);
        `config` on older firmware, which printed them."""
        try:
            c = self.serial_json("config export")
            if isinstance(c, dict) and "sys" in c:
                return c
        except ValueError:
            pass
        return self.serial_json("config")

    def serial_apply(self, patch, wait=20):
        out = self.serial("config set " + json.dumps(patch), wait=2)
        if "OK saved" not in out:
            raise RuntimeError(f"{self.name} serial config failed: {out.strip()[-200:]}")
        time.sleep(wait)


BASE = Router("BASE", "COM18", 18082, "192.168.4.1")
REMOTE = Router("REMOTE", "COM5", 18081, "192.168.150.100")


def usb_router_ip(com=None):
    """The router address on the USB LAN: HIL_USB_IP, else what the unit on console port `com` reports
    (status usb.ip, which is there while usb.mode is lan, else config usb.lan.ip; a factory-default
    unit has its own 192.168.N.1, status usb.lan_default), else the old shared 192.168.170.1."""
    ip = os.environ.get("HIL_USB_IP")
    if ip:
        return ip
    if com:
        try:
            u = Router("USB", com, 0, "")
            ip = (u.serial_json("status").get("usb") or {}).get("ip")
            ip = ip or ((u.serial_json("config").get("usb") or {}).get("lan") or {}).get("ip")
            if ip:
                return ip
        except Exception as e:  # noqa: BLE001
            print(f"  (USB LAN address not read from {com}: {e}; using 192.168.170.1)")
    else:
        print("  (HIL_USB_IP/HIL_USB_COM unset: assuming 192.168.170.1; factory-default units use "
              "192.168.N.1, see status usb.lan_default)")
    return "192.168.170.1"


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
    check("BASE status: up to 4 uplinks on the Heltec backend (caps.max_uplinks)",
          lambda: (s["sys"].get("caps", {}).get("max_uplinks") == 4, s["sys"].get("caps", {}).get("max_uplinks")))
    check("BASE status: USB may be off, a LAN or the uplink on the Heltec backend (caps.usb_modes)",
          lambda: (s["sys"].get("caps", {}).get("usb_modes") == ["off", "lan", "wan"], s["sys"].get("caps", {}).get("usb_modes")))
    check("BASE status: sys.mac (the factory STA MAC) and sys.default_pass",
          lambda: (re.fullmatch(r"[0-9A-F]{2}(:[0-9A-F]{2}){5}", s["sys"].get("mac") or "") is not None
                   and isinstance(s["sys"].get("default_pass"), bool),
                   {k: s["sys"].get(k) for k in ("mac", "default_pass")}))
    check("BASE status: up to 4 gateways on one mesh on the Heltec backend (caps.mesh_gw_max)",
          lambda: (s["sys"].get("caps", {}).get("mesh_gw_max") == 4, s["sys"].get("caps", {}).get("mesh_gw_max")))
    check("BASE status: uplinks, routing and sys.last_restart present",
          lambda: (isinstance(s.get("uplinks"), list) and isinstance(s.get("routing"), dict)
                   and isinstance(s["sys"].get("last_restart"), dict),
                   {"uplinks": "uplinks" in s, "routing": "routing" in s, "last_restart": s["sys"].get("last_restart")}))
    check("BASE single uplink: one active uplinks entry, routing.multi false, wraps linked",
          lambda: (len(s.get("uplinks", [])) == 1 and ul(s, s["wan"]["iface"]).get("active") is True
                   and s.get("routing", {}).get("multi") is False and s["routing"].get("wraps") is True
                   and s["wan"].get("multi") is False,
                   {"uplinks": [(u.get("iface"), u.get("state")) for u in s.get("uplinks", [])], "routing": s.get("routing")}))
    cf = R.config()
    check("BASE config has a usb section (mode / offer_gateway / wan_admin / lan)",
          lambda: (lambda u: (u.get("mode") in ("off", "lan", "wan") and isinstance(u.get("offer_gateway"), bool)
                              and isinstance(u.get("wan_admin"), bool) and "ip" in u.get("lan", {}), u))(cf.get("usb", {})))
    # downgrade safety: a unit that never used the USB uplink leaves it out of both, so firmware up
    # to 1.5.0 still reads the config; once it is used, both have it
    check("BASE config: wan.order and wan.ifs name usb together, and do while usb.mode is wan",
          lambda: (lambda w: (("usb" in w.get("order", [])) == ("usb" in w.get("ifs", {}))
                              and (cf["usb"].get("mode") != "wan" or "usb" in w.get("order", [])),
                              {"order": w.get("order"), "ifs": list(w.get("ifs", {})), "usb.mode": cf["usb"].get("mode")}))(cf.get("wan", {})))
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


# the board / backend pairs that a "*" tag stands for (validate_cases.json, check_validate_parity.js)
VALIDATE_VARIANTS = (("rc32", "heltec"), ("rc32", "morse"), ("xiao", "morse"))
# the tag keys of a case and their values; the first value is the default (an untagged case is for
# the bench BASE, over HTTP)
VALIDATE_TAGS = {"board": ("rc32", "xiao", "*"), "backend": ("heltec", "morse", "*"), "unit": ("base", "remote"),
                 "via": ("http", "check")}


def validate_cases(board, backend, unit="base", via="http"):
    """Configs the validation must reject (or, needle null, accept), from validate_cases.json (shared
    with tools/check_validate_parity.js): [name, patch, needle, {"board", "backend", "unit", "via"}?].
    A case is for the unit whose board and HaLow backend match ("*" matches each of VALIDATE_VARIANTS)
    and whose role is `unit` ("base", or "remote": a HaLow client). The defaults (rc32, heltec, base,
    http) stand for the bench BASE, whose running config the untagged cases are patched onto.
    via "http" (POST ?apply=0, or `config set` on a unit reached over its console) or "check" (serial
    `config check`, never saved): those cases as (name, patch, needle). via None: every case of the
    unit as (name, patch, needle, via). A null needle is only valid with via "check"; a case that does
    not follow this format raises ValueError, so that no case is skipped or sent the wrong way."""
    with open(os.path.join(HERE, "validate_cases.json"), encoding="utf-8") as f:
        cases = json.load(f)
    board, backend = str(board or "").lower(), str(backend or "").lower()
    if board == "xiaoe":   # XIAO + Elecrow module: the same validation as the Seeed-module XIAO
        board = "xiao"
    out = []
    for c in cases:
        if not (isinstance(c, list) and len(c) in (3, 4) and isinstance(c[0], str) and isinstance(c[1], dict)
                and (c[2] is None or isinstance(c[2], str)) and (len(c) == 3 or isinstance(c[3], dict))):
            raise ValueError(f"validate_cases.json: {json.dumps(c)[:80]} is not [name, patch, needle, tag?]")
        want = {k: v[0] for k, v in VALIDATE_TAGS.items()}
        for k, v in (c[3] if len(c) > 3 else {}).items():
            if k not in VALIDATE_TAGS or str(v).lower() not in VALIDATE_TAGS[k]:
                raise ValueError(f"validate_cases.json: {c[0]!r} has the tag {k}: {v!r}")
            want[k] = str(v).lower()
        if c[2] is None and want["via"] != "check":
            raise ValueError(f"validate_cases.json: {c[0]!r} has a null needle (must accept) without via \"check\"")
        if want["unit"] != unit or (via is not None and want["via"] != via):
            continue
        if want["board"] not in ("*", board) or want["backend"] not in ("*", backend):
            continue
        if "*" in (want["board"], want["backend"]) and (board, backend) not in VALIDATE_VARIANTS:
            continue
        out.append(tuple(c[:3]) if via is not None else (*c[:3], want["via"]))
    return out


# the halow keys a 1.2.0 export does not have: F3's (several gateways on one mesh) and F1B's (several BASEs)
PRE_F3_HALOW_KEYS = ("mesh_gw_id", "mesh_prio", "mesh_select", "mesh_failback_s",
                     "bases", "base_names", "bases_only", "failback", "fail_s")


def pre_f3_doc(doc):
    """A copy of a whole exported document (GET /api/config?export=1) as firmware without F3 would have
    exported it: no F3 or F1B halow keys. configParse gives such a document the F3 defaults (the pre-F3 rule)."""
    d = json.loads(json.dumps(doc))
    for k in PRE_F3_HALOW_KEYS:
        d.get("halow", {}).pop(k, None)
    return d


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
    # via "check" cases: serial `config check` (validated exactly as `config set`, never saved)
    chk = validate_cases(sy.get("board", "rc32"), sy.get("halow_backend", "heltec"), via="check")
    if chk:
        probe = R.serial_reply("config check {}") or R.serial_reply("config check {}")   # the console can drop a reply
        if not probe.startswith("OK"):
            record(f"validate: {len(chk)} config check cases", "SKIP" if probe.startswith("ERR unknown command") else False,
                   f"BASE `config check {{}}`: {probe or 'no reply'}")
        else:
            for name, patch, needle in chk:
                check(f"validate {'accepts' if needle is None else 'rejects'} (config check): {name}",
                      lambda patch=patch, needle=needle: check_case(R, patch, needle))
            if "mesh_select" in before.get("halow", {}):
                # A 1.2 backup that makes BASE a mesh point with the DNS proxy off: the pre-F3 rule gives it
                # the F3 defaults and the demote rule turns gateway selection off, so it is accepted as 1.2
                # accepted it (config check: parsed exactly as a restore through POST /api/config, never saved)
                doc = pre_f3_doc(before)
                doc["halow"]["mode"], doc["wifi"]["mode"], doc["sys"]["dns_proxy"] = "mesh_point", "ap", False
                check("validate accepts a whole pre-F3 document (config check): 1.2 mesh point without the DNS proxy",
                      lambda doc=doc: check_case(R, doc, None))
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
        # `config check` (F1) parses and validates exactly as `config set` and never saves: every case
        # goes through it when the firmware has it. Without it the must-reject cases go through
        # `config set` as before, and the via "check" ones are skipped (an accepted one would be saved).
        has_check = (U.serial_reply("config check {}") or U.serial_reply("config check {}")).startswith("OK")
        cases = validate_cases(sy.get("board"), sy.get("halow_backend"), via=None)
        if not has_check and any(c[3] == "check" for c in cases):
            record(f"{U.name} validate: the config check cases", "SKIP", "no `config check` on this firmware")
        for name, patch, needle, via in cases:
            if has_check:
                check(f"{U.name} validate {'accepts' if needle is None else 'rejects'} (config check): {name}",
                      lambda patch=patch, needle=needle, U=U: check_case(U, patch, needle))
                continue
            if via == "check":
                continue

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
        check(f"{U.name} status: no several-gateway mesh on the Morse backend (caps.mesh_gw_max 0)",
              lambda st=st: (st["sys"].get("caps", {}).get("mesh_gw_max") == 0, st["sys"].get("caps", {}).get("mesh_gw_max")))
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
          lambda: (("403" in out and "Admin access from the WAN" in out) or ("200 OK" in out and '"hostname"' in out),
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
        REMOTE.serial_apply({"halow": {"open": True}}, wait=2)   # 1.9: open is explicit ("" keeps the password)
        BASE.apply({"halow": {"open": True}})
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

    # the Morse backend has client (STA) mode only: it refuses mesh point
    if REMOTE.serial_json("status")["sys"].get("halow_backend") == "morse":
        record("HaLow 802.11s mesh gateway + mesh point / mesh peer whitelist", "SKIP",
               "REMOTE runs the Morse backend (client mode only)")
        return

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
        REMOTE.apply({"wifi": {"ap_hidden": False, "ap_open": True, "tx_power_qdbm": 0, "ap_channel": 6}}, timeout=150)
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
        name = BASE.status()["sys"]["hostname"]
        BASE.apply({"sys": {"hostname": "base-test"}})
        st = BASE.status()
        r = phone_dns("192.168.4.1", "base-test.lan")
        BASE.apply({"sys": {"hostname": name}})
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
    rip = usb_router_ip(os.environ.get("HIL_USB_COM"))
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
    def host_static():
        # Windows: a manually set address on the USB adapter means the host never asks for a lease
        if not sys.platform.startswith("win"):
            return False
        try:
            o = subprocess.run(["powershell", "-NoProfile", "-Command",
                                f"(Get-NetIPAddress -AddressFamily IPv4 -IPAddress '{me}' -ErrorAction Stop).PrefixOrigin"],
                               capture_output=True, text=True, timeout=30).stdout.strip()
            return o == "Manual"
        except Exception:
            return False
    usb_leases = [l for l in st["leases"] if l["iface"] == "usb"]
    if not any(l["ip"] == me for l in usb_leases) and host_static():
        record("USB lease recorded for this host", "BLOCKED",
               f"this host's USB adapter has a static address {me} (DHCP off), so it never asks for a lease: {usb_leases}")
    else:
        check("USB lease recorded for this host", lambda: (any(l["ip"] == me for l in usb_leases), usb_leases))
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


def g_usbwan():
    """USB uplink (usb.mode wan): the unit gets its internet from the USB host, this machine here."""
    if os.environ.get("HIL_USB_WAN") != "1":
        record("usbwan group", "SKIP", "set HIL_USB_WAN=1 (and HIL_USB_COM) with an RC32 in usb.mode=wan plugged into this machine")
        return
    com = os.environ.get("HIL_USB_COM")
    if not com:
        record("usbwan group", "SKIP", "HIL_USB_COM is needed: the unit is read over its console")
        return
    U = Router("USBWAN", com, 0, "")
    st, cf = U.serial_json("status"), U.serial_json("config")
    sy, u = st.get("sys", {}), st.get("usb", {})
    check("USB uplink: an RC32 on the Heltec backend (caps.usb_modes has wan)",
          lambda: ("wan" in (sy.get("caps") or {}).get("usb_modes", []), {k: sy.get(k) for k in ("board", "halow_backend")}))
    check("USB uplink: config usb.mode wan, usb in wan.order and wan.ifs",
          lambda: (cf["usb"].get("mode") == "wan" and "usb" in cf["wan"].get("order", []) and "usb" in cf["wan"].get("ifs", {}),
                   {"usb": cf.get("usb", {}).get("mode"), "order": cf["wan"].get("order")}))
    if cf.get("usb", {}).get("mode") != "wan":
        return

    def up(s):
        e = next((x for x in s.get("uplinks", []) if x.get("iface") == "usb"), {})
        return s.get("usb", {}).get("link") and e.get("link") and s["usb"].get("ip", "0.0.0.0") != "0.0.0.0"
    t0 = time.time()
    while not up(st) and time.time() - t0 < 60:   # the host side may still be bringing its adapter up
        time.sleep(2)
        st = U.serial_json("status")
    u = st.get("usb", {})
    check("USB status: mode wan, started, mounted, link up",
          lambda: (u.get("mode") == "wan" and u.get("started") and u.get("mounted") and u.get("link"), u))
    check("USB status: the uplink's keys (ip, mask, gw, dhcp, wan_admin, mac, host_mac)",
          lambda: (all(k in u for k in ("ip", "mask", "gw", "dhcp", "wan_admin", "mac", "host_mac"))
                   and "offer_gateway" not in u, sorted(u)))
    # the host-side MAC is made up (locally administered): the phone names the interface after it
    check("USB status: host_mac locally administered, unlike mac",
          lambda: ((int(u.get("host_mac", "00")[:2], 16) & 2) == 2 and u.get("host_mac") != u.get("mac"),
                   {k: u.get(k) for k in ("mac", "host_mac")}))
    e = next((x for x in st.get("uplinks", []) if x.get("iface") == "usb"), None)
    check("USB uplink listed in uplinks[] with the same address, linked",
          lambda: (e is not None and e.get("link") is True and e.get("ip") == u.get("ip") and e.get("gw") == u.get("gw")
                   and e.get("proto") == ("dhcp" if u.get("dhcp") else "static"), e))
    check("USB uplink: no USB LAN and no USB leases",
          lambda: (not any(l.get("iface") == "usb" for l in st.get("lans", []))
                   and not any(l.get("iface") == "usb" for l in st.get("leases", [])), [l.get("iface") for l in st.get("lans", [])]))
    gw = os.environ.get("HIL_USB_WAN_GW")
    if gw:
        check("USB uplink gateway is this machine", lambda: (u.get("gw") == gw, {"gw": u.get("gw"), "want": gw}))
    if st.get("wan", {}).get("iface") == "usb":
        check("USB uplink in use: wan block names it", lambda: (st["wan"].get("up") and st["wan"].get("ip") == u.get("ip"), st["wan"]))
    else:
        record("USB uplink in use", "INFO", f"active uplink {st.get('wan', {}).get('iface')} (USB is {e and e.get('state')})")
    rip = u.get("ip")
    if not rip or rip == "0.0.0.0":
        record("USB uplink over HTTP", "SKIP", "the uplink has no address")
        return
    flag = "-n" if sys.platform.startswith("win") else "-c"
    out = subprocess.run(["ping", flag, "5", rip], capture_output=True, text=True, timeout=60).stdout
    check("ping the unit's USB uplink address x5",
          lambda: (("(0% loss)" in out) or (" 0% packet loss" in out), out.strip().splitlines()[-1] if out.strip() else out))
    W = Router("USBWAN", com, 80, rip)
    W.url = f"http://{rip}"
    if u.get("wan_admin"):
        check("web UI answers the USB host (usb.wan_admin on)",
              lambda: (lambda r: (r.status_code == 200 and r.json().get("usb", {}).get("mode") == "wan", r.status_code))(W.get("/api/status")))
    else:   # a WAN-side request without remote admin is refused, as on any uplink
        def refused():
            try:
                r = W.get("/api/status", timeout=8)
                return (r.status_code != 200, r.status_code)
            except requests.RequestException as ex:
                return (True, type(ex).__name__)
        check("web UI refuses the USB host (usb.wan_admin off, remote admin off)",
              refused if not cf["sys"].get("remote_admin") else lambda: ("SKIP", "remote admin is on"))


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


def _poll(cond, timeout, inv=None, bad=None, period=0.5, src=rs):
    """Sample REMOTE (or src(), another unit's status) until cond(status) holds or timeout s pass;
    inv(status) returns "" or what was wrong with that sample (appended to bad). Returns (last status,
    seconds, cond met)."""
    t0, st = time.time(), None
    while True:
        try:
            s = src()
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


def wait_rs(cond, timeout, what, inv=None, bad=None, src=rs):
    """Poll REMOTE (or src()) until cond(status) holds; returns (status, seconds taken)."""
    st, el, ok = _poll(cond, timeout, inv, bad, src=src)
    if not ok:
        last = "no status" if st is None else (
            f"active {st.get('wan', {}).get('iface')}; "
            + ", ".join(f"{u.get('iface')} {u.get('state')}"
                        + (f" ({u.get('reason')})" if u.get("reason") else "")
                        + (" link down" if u.get("link") is False else "")
                        for u in st.get("uplinks", [])))
        raise TimeoutError(f"REMOTE: {what} not seen within {timeout} s; last: {last}")
    return st, el


def watch(secs, inv=None, bad=None, period=0.5, src=rs):
    """Sample REMOTE (or src()) for secs s (inv/bad as in wait_rs); returns the last status."""
    return _poll(None, secs, inv, bad, period, src)[0]


def delta(st=None, src=rs, counters=COUNTERS):
    """Snapshot the event counters (COUNTERS, or counters) from st, or from a fresh status of REMOTE
    (or of src()); the returned function gives {counter: change since} for a later status."""
    s0 = st or src()
    c0 = {k: f(s0) for k, f in counters.items()}

    def since(s=None):
        s = s or src()
        return {k: f(s) - c0[k] for k, f in counters.items()}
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


def mw_remote_setup(base_ch, base_ssid, online):
    """REMOTE's two-uplink config (group "multiwan"; "multibase" e0c adds its BASE list on top): its
    HaLow client to BASE first, then a Wi-Fi client backup joined to BASE's AP (channel base_ch, SSID
    base_ssid, password HIL_BASE_AP_PASS), the internet probe on only when BASE's uplink reaches the
    internet (online)."""
    return {"eth": REMOTE_ETH, "halow": {"mode": "sta"},
            "wifi": {"mode": "apsta", "ap_channel": base_ch, "sta_ssid": base_ssid,
                     "sta_pass": os.environ.get("HIL_BASE_AP_PASS", "halowsetup"), "lan": REMOTE_AP_LAN},
            "wan": {"order": ["eth", "halow", "wifi"], "ifs": {"halow": {"dhcp": True}, "wifi": {"dhcp": True}},
                    "inet_probe": "auto" if online else "off", "probe_s": 5, "fail_n": 3, "ok_n": 3,
                    "failback_s": 60, "wifi_standby": "hot"},
            # off, so the LAN-side admin requests (T7, T12, T13) also test what counts as the LAN
            "sys": {"dns_proxy": True, "remote_admin": False, "wan_watchdog_min": 0}}


def mw_remote_restore():
    """REMOTE back to one uplink as the bench keeps it (the teardown of "multiwan", and of "multibase"
    e0c with its BASE list cleared on top)."""
    return {"eth": REMOTE_ETH, "halow": {"mode": "sta"},
            "wifi": {"mode": "ap", "ap_channel": 6, "lan": REMOTE_AP_LAN},
            "wan": {"order": ["eth", "halow", "wifi"], "failback_s": 60, "wifi_standby": "hot",
                    "inet_probe": "auto", "ifs": {"halow": {"dhcp": True}}},
            "sys": {"remote_admin": True, "wan_watchdog_min": 0}, "port_forwards": []}


# ---------------------------------------------------------------------------
# Several gateways on one 802.11s mesh (group "meshgw", F3). Units are read over their consoles:
# console `mesh` answers "OK {halow.mesh ... ,"fwd":{..},"udp_pcbs":n}".
# ---------------------------------------------------------------------------

MG_TEST_MAC = "02:48:4C:52:00:"   # test MACs (`mesh inject`): never remembered, never listed


def tmac(n):
    return MG_TEST_MAC + "%02X" % n


def slice_of(k):
    """Gateway k's DHCP pool share (last octets)."""
    lo = 100 + 25 * (k - 1)
    return lo, lo + 24


def in_slice(ip, k):
    lo, hi = slice_of(k)
    return isinstance(ip, str) and ip.startswith("192.168.150.") and lo <= int(ip.rsplit(".", 1)[1]) <= hi


def gw_patch(k, radio, prio=5, net="192.168.150"):
    """The config patch that makes a unit numbered mesh gateway k (radio: its halow region / channel / bw)."""
    lo, hi = slice_of(k)
    return {"halow": {"mode": "mesh_gw", "mesh_gw_id": k, "mesh_prio": prio, **radio,
                      "lan": {"ip": f"{net}.{k}", "mask": "255.255.255.0", "dhcp": True,
                              "dhcp_start": f"{net}.{lo}", "dhcp_end": f"{net}.{hi}", "nat": True}},
            "sys": {"dns_proxy": True}}


def mcmd(R, args, wait=4):
    """Console `mesh <args>`: the parsed JSON (or text) after OK; raises on ERR or no reply.
    The read-only queries (`mesh`, `mesh leases`) are asked again when the reply is missing or
    damaged (the USB-Serial/JTAG console drops bytes when the host stalls); commands that change
    something (inject, fault) are sent once."""
    tries = 3 if args.strip() in ("", "leases") else 1
    for attempt in range(tries):
        line = R.serial_reply(("mesh " + args).strip(), wait=wait)
        if not line.startswith("OK"):
            if attempt < tries - 1 and not line.startswith("ERR"):
                R.serial("", wait=2)   # drop a late reply
                continue
            raise RuntimeError(f"{R.name} mesh {args}: {line or 'no reply'}")
        body = line[2:].strip()
        if not (body[:1] and body[:1] in "{["):
            return body
        try:
            return json.loads(body)
        except ValueError:
            if attempt == tries - 1:
                raise


def inj(R, kind, mac, ip="-", sid="-"):
    return mcmd(R, f"inject {kind} {mac} {ip} {sid}")


def cping(R, host, n=3):
    """Console `ping`: replies received (0 on ERR)."""
    line = R.serial_reply(f"ping {host} {n}", wait=n * 2.5 + 4)
    return json.loads(line[2:])["recv"] if line.startswith("OK") else 0


def msm(R):
    """halow.mesh as console `mesh` reports it."""
    return mcmd(R, "")


MG_KEYS = {"passed": "dhcp.passed", "acks": "dhcp.acks", "naks": "dhcp.naks", "drop_sid": "dhcp.drop_sid",
           "drop_slice": "dhcp.drop_slice", "drop_other": "dhcp.drop_other", "purged": "dhcp.purged",
           "swept": "dhcp.swept", "cb_fail": "announce.cb_fail", "switches": "switches",
           "reasserts": "reasserts", "gw_overwrites": "gw_overwrites", "addr_changes": "addr_changes",
           "dns_reasserts": "dns_reasserts", "keys_erased": "dhcp_keys_erased", "reselects": "wd.reselects",
           "preqs": "wd.preqs", "rep_rx": "report.rx", "rep_rx_nr": "report.rx_nr", "rep_tx": "report.tx",
           "rep_tx_nr": "report.tx_nr", "net_tx": "report.net_tx"}


def _mg_dig(m, path):
    for k in path.split("."):
        m = m.get(k) if isinstance(m, dict) else None
    return m if isinstance(m, (int, float)) and not isinstance(m, bool) else 0


def mdelta(m0):
    """Counter deltas against the snapshot m0 (a missing key counts as 0)."""
    return lambda m: {k: _mg_dig(m, p) - _mg_dig(m0, p) for k, p in MG_KEYS.items()}


def mg_kinds(m):
    return {c.get("kind") for c in m.get("conflicts", [])}


def mg_wait(R, cond, timeout, what, period=0.5):
    """Poll console `mesh` until cond(m); (m, seconds). Raises TimeoutError with the last reading."""
    t0, m = time.time(), None
    while True:
        try:
            m = msm(R)
            if cond(m):
                return m, round(time.time() - t0, 1)
        except (RuntimeError, ValueError):
            pass
        if time.time() - t0 > timeout:
            raise TimeoutError(f"{R.name}: {what} not seen in {timeout} s (last: {json.dumps(m)[:300] if m else m})")
        time.sleep(period)


def base_has_internet():
    """{host: answered} for BASE's /api/ping to both default probe hosts (the phone on BASE's AP).
    any(...) of it is the [inet] preflight of multiwan and meshgw."""
    def recv(host):
        try:
            return BASE.get(f"/api/ping?host={host}&count=2", timeout=40).json().get("recv", 0)
        except Exception:  # noqa: BLE001
            return 0
    return {h: bool(recv(h)) for h in ("1.1.1.1", "8.8.8.8")}


def mg_support(R):
    """(supported, why): the firmware has several-gateway mesh support (caps.mesh_gw_max, else the console)."""
    try:
        st = R.serial_json("status")
    except Exception as e:  # noqa: BLE001
        return False, f"{R.name} console: {type(e).__name__}: {e}"
    caps = (st.get("sys") or {}).get("caps") or {}
    if "mesh_gw_max" in caps:
        return caps["mesh_gw_max"] >= 1, f"caps.mesh_gw_max {caps['mesh_gw_max']}"
    r = R.serial_reply("mesh")
    if r.startswith("OK") or r.startswith("ERR not a several-gateway"):
        return True, "console mesh answers"
    return False, f"console mesh: {r or 'no reply'}"


def mg_a8(R):
    """A8: the DHCP filter of numbered gateway 1, by injection (BASE alone, no point)."""
    gw_ip = "192.168.150.1"
    m0, _ = mg_wait(R, lambda m: (m.get("dhcp") or {}).get("nodes") is not None, 30, "dhcp.nodes")
    d = mdelta(m0)
    nodes0 = m0["dhcp"]["nodes"]
    got = {}

    def vstep(name, kind, mac, ip="-", sid="-", verdict="pass", extra=None, **want):
        def t():
            r = inj(R, kind, mac, ip, sid)
            got[name] = r
            ok = r.get("verdict") == verdict and all(r.get(k) == v for k, v in want.items()) \
                and (extra is None or bool(extra(r)))
            return ok, r
        wants = "".join(f", {k} {json.dumps(v)}" for k, v in want.items())
        check(f"meshgw A8 step {name}: {kind} {mac} ip {ip} sid {sid} -> {verdict}{wants}", t)
        return got.get(name) or {}

    def lease_of(mac):
        return next((x for x in mcmd(R, "leases") if x.get("mac") == mac), None)

    M = {n: tmac(n) for n in range(1, 8)}
    r = vstep("1", "discover", M[1], extra=lambda r: in_slice(r.get("after"), 1))
    ip1 = r.get("after") or "192.168.150.100"
    check("meshgw A8 step 1: the offer is tracked (leases st offer)",
          lambda: (lambda x: ((x or {}).get("st") == "offer", x))(lease_of(M[1])))
    vstep("2", "request", M[1], ip1, "192.168.150.2", "drop_sid", purged=True, after=None, nak=False)
    r = vstep("3a", "discover", M[2], extra=lambda r: in_slice(r.get("after"), 1))
    ip2 = r.get("after") or "192.168.150.101"
    vstep("3", "request", M[2], ip2, gw_ip, "pass", ack=True)
    vstep("4", "rebind", M[3], "192.168.150.130", verdict="drop_slice", after=None)
    vstep("5", "reboot", M[4], "192.168.150.140", verdict="drop_slice")
    vstep("5b", "reboot", M[7], "10.9.8.7", verdict="pass", nak=True, after=None)
    vstep("6", "rebind", M[2], ip2, verdict="pass", ack=True)
    # step 7: a free address of the share, from the top down. dhcpkeep refuses (NAKs) an address it
    # remembers for an older client of BASE even when it is not a lease now; such a refusal is noted
    # (INFO), counted apart in the overall check, and the next lower free address is tried (3 at most).
    used = {x.get("ip") for x in mcmd(R, "leases")}
    cands = [f"192.168.150.{o}" for o in range(124, 99, -1) if f"192.168.150.{o}" not in used][:3] or ["192.168.150.124"]
    refused = []
    ip5 = cands[-1]
    for c in cands[:-1]:
        try:
            r7 = inj(R, "request", M[5], c)
        except Exception:  # noqa: BLE001
            ip5 = c        # vstep below retries it and reports the error
            break
        if r7.get("verdict") == "pass" and r7.get("nak") is True:
            refused.append(c)
            record(f"meshgw A8 step 7: {c} refused (remembered for another device), trying a lower address", "INFO", r7)
            continue
        ip5 = c
        got["7"] = r7
        check(f"meshgw A8 step 7: request {M[5]} ip {c} sid - -> pass, ack true",
              lambda r7=r7: (r7.get("verdict") == "pass" and r7.get("ack") is True, r7))
        break
    if "7" not in got:
        vstep("7", "request", M[5], ip5, verdict="pass", ack=True)
    vstep("8", "inform", M[1], "192.168.150.101", verdict="drop_other")
    vstep("9", "decline", M[6], "192.168.150.130", verdict="drop_slice")
    vstep("10", "release", M[2], ip2, verdict="pass", after=None)
    m1 = msm(R)
    d11 = mdelta(m1)
    vstep("11", "discover", M[6], verdict="pass", extra=lambda r: in_slice(r.get("after"), 1))

    def swept():
        t0 = time.time()
        while time.time() - t0 < 85:
            if lease_of(M[6]) is None:
                break
            time.sleep(3)
        el = round(time.time() - t0, 1)
        gone = lease_of(M[6]) is None
        dd = d11(msm(R))
        return gone and dd["swept"] >= 1 and el >= 50, {"gone after s": el, "swept": dd["swept"]}
    check("meshgw A8 step 11: an offer nobody takes is swept after 60 s", swept)
    try:
        inj(R, "release", M[5], ip5)   # step 12, cleanup
    except Exception as e:  # noqa: BLE001
        record("meshgw A8 step 12: cleanup release", False, f"{type(e).__name__}: {e}")

    def overall():
        m, el = None, 0
        try:
            m, el = mg_wait(R, lambda x: (x.get("dhcp") or {}).get("nodes") == nodes0, 12, f"dhcp.nodes back to {nodes0}")
        except TimeoutError:
            m = msm(R)
        dd = d(m)
        clients = json.dumps(R.serial_json("clients")).upper()
        listed = MG_TEST_MAC.upper()[:11] in clients
        ok = dd["naks"] == 1 + len(refused) and m["dhcp"]["nodes"] == nodes0 and not listed
        return ok, {"naks": dd["naks"], "step 7 refused": refused, "nodes": [nodes0, m["dhcp"]["nodes"]],
                    "test MAC in clients": listed, "deltas": dd}
    check("meshgw A8 overall: one NAK (step 5b), leases back to the start, no test MAC in the client list", overall)


def mg_a8b(R):
    """A8b: 3 requests naming an unannounced server inside the /24 raise foreign_dhcp; `mesh fault none` clears it."""
    def t():
        rs = [inj(R, "request", tmac(0x20 + i), "192.168.150.30", "192.168.150.9") for i in range(3)]
        verdicts = [r.get("verdict") for r in rs]
        m, el = mg_wait(R, lambda x: "foreign_dhcp" in mg_kinds(x), 3, "conflict foreign_dhcp")
        foreign = (m.get("dhcp") or {}).get("foreign")
        mcmd(R, "fault none")
        m2, el2 = mg_wait(R, lambda x: "foreign_dhcp" not in mg_kinds(x), 3, "foreign_dhcp cleared")
        ok = verdicts == ["drop_sid"] * 3 and foreign == "192.168.150.9" and m2.get("conflict") == ""
        return ok, {"verdicts": verdicts, "raised after s": el, "dhcp.foreign": foreign, "cleared after s": el2}
    check("meshgw A8b foreign DHCP server: drop_sid x3, conflict foreign_dhcp, cleared by `mesh fault none`", t)


def smesh(R):
    """halow.mesh as the unit's status reports it (console `status`); None when absent."""
    return (R.serial_json("status").get("halow") or {}).get("mesh")


def http_mesh(R):
    """halow.mesh over HTTP, as the web UI reads it."""
    return (R.status().get("halow") or {}).get("mesh") or {}


def mgw(m, gid):
    """The entry of gateway gid in a mesh object's gws[], or None."""
    return next((g for g in (m or {}).get("gws", []) if g.get("id") == gid), None)


def mg_tx(m):
    return ((m or {}).get("announce") or {}).get("tx", 0)


def mg_rx(m):
    return ((m or {}).get("announce") or {}).get("rx", 0)


def mg_uptime(R):
    return R.serial_json("status")["sys"]["uptime"]


def mg_a0(radio, base_lan, base_ip, apply_base):
    """A0 (legacy unchanged) and A0b (a change without mesh_select): BASE a classic mesh gateway
    (number 0), REMOTE a mesh point with gateway selection off, then auto. Nobody announces."""
    apply_base({"halow": {"mode": "mesh_gw", "mesh_gw_id": 0, **radio, "lan": base_lan}})
    REMOTE.serial_apply({"halow": {"mode": "mesh_point", "mesh_select": "off", **radio}, "sys": {"dns_proxy": True},
                         "eth": REMOTE_ETH}, wait=5)
    remote_link(180)
    sb, sr = BASE.serial_json("status"), REMOTE.serial_json("status")
    record("meshgw A0 RAM baselines (BASE classic gateway, REMOTE point with selection off)", "INFO",
           {"BASE": {"uptime": sb["sys"]["uptime"], "mem": sb.get("mem")},
            "REMOTE": {"uptime": sr["sys"]["uptime"], "mem": sr.get("mem")}})
    check("meshgw A0 step 2: REMOTE with selection off reports {role point, multi false, select off}",
          lambda: (lambda m: (m == {"role": "point", "multi": False, "select": "off"}, m))(sr["halow"].get("mesh")))
    REMOTE.serial_apply({"halow": {"mesh_select": "auto"}}, wait=5)
    st = remote_link(180)

    def a0():
        mb = smesh(BASE)
        m0 = msm(REMOTE)
        time.sleep(30)
        m1 = msm(REMOTE)
        ip = halow_ip(st)
        loss, avg = phone_ping(ip, 10) if ip else (100, None)
        ok = (mb == {"role": "gw", "multi": False} and m1.get("role") == "point" and m1.get("multi") is False
              and m1.get("listening") is True and m1.get("gws") == [] and m1.get("selected") is None
              and m1.get("applied_gw") == base_ip and mg_rx(m1) - mg_rx(m0) == 0
              and m1.get("dhcp_keys_erased") == 0 and loss <= 20)
        return ok, {"BASE mesh": mb, "REMOTE": {k: m1.get(k) for k in ("role", "multi", "select", "listening", "gws",
                                                                        "selected", "applied_gw", "dhcp_keys_erased",
                                                                        "error")},
                    "rx delta 30 s": mg_rx(m1) - mg_rx(m0), "REMOTE ip": ip, "ping loss %": loss, "avg ms": avg}
    check("meshgw A0 legacy unchanged: classic gateway, following point inert (no announcements, gateway .1)", a0)

    def a0b():
        REMOTE.serial_apply({"sys": {"dns_proxy": False}}, wait=5)   # raises unless "OK saved"
        remote_link(180)
        c = REMOTE.serial_json("config")
        s = REMOTE.serial_json("status")
        m = (s.get("halow") or {}).get("mesh")
        ok1 = c["halow"].get("mesh_select") == "off" and m == {"role": "point", "multi": False, "select": "off"} \
            and not s["sys"].get("config_warning")
        REMOTE.serial_apply({"sys": {"dns_proxy": True}, "halow": {"mesh_select": "auto"}}, wait=5)
        remote_link(180)
        m2 = smesh(REMOTE) or {}
        ok2 = m2.get("role") == "point" and m2.get("select") == "auto"
        return ok1 and ok2, {"mesh_select": c["halow"].get("mesh_select"), "mesh": m,
                             "config_warning": s["sys"].get("config_warning"),
                             "restored": {k: m2.get(k) for k in ("role", "select")}}
    check("meshgw A0b change without mesh_select: dns_proxy off accepted, selection demoted to off; restore auto", a0b)


def mg_a1(base_mac):
    """A1: the first announcement of numbered gateway 1, its share and filter; REMOTE leases in slice 1."""
    def t():
        m0 = msm(BASE)
        t0, m = time.time(), m0
        while time.time() - t0 < 8 and mg_tx(m) <= mg_tx(m0):
            time.sleep(1)
            m = msm(BASE)
        if mg_tx(m) <= mg_tx(m0):
            return False, {"error": "numbered gateway does not announce", "announce": m.get("announce")}
        d = m.get("dhcp") or {}
        okb = (m.get("multi") is True and m.get("gw_id") == 1 and m.get("share") == [100, 124]
               and m.get("pool") == [100, 124] and d.get("filter") is True and d.get("layout_ok") is True)
        st = REMOTE.serial_json("status")
        ip = halow_ip(st)
        mr = (st.get("halow") or {}).get("mesh") or {}
        rmac = (st["halow"].get("mac") or "").upper()
        leases = mcmd(BASE, "leases")
        held = any((x.get("mac") or "").upper() == rmac for x in leases)
        okr = in_slice(ip, 1) and mr.get("lease_from") == "192.168.150.1" and held
        return okb and okr, {"tx": [mg_tx(m0), mg_tx(m)], "BASE": {k: m.get(k) for k in ("multi", "gw_id", "share",
                                                                                         "pool")},
                             "dhcp": {k: d.get(k) for k in ("filter", "layout_ok")}, "REMOTE ip": ip,
                             "lease_from": mr.get("lease_from"), "BASE leases hold REMOTE": held}
    check("meshgw A1 slice lease and first announcement: BASE announces, REMOTE leased .100-.124 from .1", t)


def mg_a2(base_mac, base_host):
    """A2: 30 s of announcements from BASE as REMOTE hears them."""
    def t():
        b0 = msm(BASE)
        tb0 = time.time()   # the BASE window runs from this read to the b1 read, retries included
        r0 = msm(REMOTE)
        t0, ages, last = time.time(), [], r0
        while time.time() - t0 < 30:
            time.sleep(2)
            try:
                last = msm(REMOTE)
            except (RuntimeError, ValueError):
                continue
            g = mgw(last, 1)
            ages.append(g.get("age_s") if g else None)
        b1 = msm(BASE)
        span = time.time() - tb0   # upper bound: the b1 reply may take a moment after BASE read its counter
        lo_tx, hi_tx = max(1, math.floor(span / 5.5) - 1), math.ceil(span / 5.0) + 1
        g = mgw(last, 1) or {}
        dtx, drx = mg_tx(b1) - mg_tx(b0), mg_rx(last) - mg_rx(r0)
        fields = (g.get("ip") == "192.168.150.1" and (g.get("mac") or "").upper() == base_mac.upper()
                  and g.get("prio") == 5 and g.get("pool") == [100, 124] and g.get("name") == base_host)
        ok = lo_tx <= dtx <= hi_tx and drx >= 4 and ages and all(a is not None and a <= 12 for a in ages) and fields
        return ok, {"BASE tx delta": dtx, "BASE window s": round(span, 1), "tx bounds": [lo_tx, hi_tx],
                    "REMOTE rx delta": drx, "ages": ages, "loss_pct": g.get("loss_pct"),
                    "gw1": {k: g.get(k) for k in ("ip", "mac", "prio", "pool", "name", "state")}}
    check("meshgw A2 announcements: BASE every ~5 s, REMOTE hears gateway 1 with its address, MAC, pool and name", t)


def mg_up_iface(R):
    """The interface name of R's active uplink, for `uplink fault <iface> ...` (wifi on the bench)."""
    try:
        return R.serial_json("status")["wan"].get("iface") or "wifi"
    except Exception:  # noqa: BLE001
        return "wifi"


def mg_ufault(R, iface, mode, secs=None):
    """`uplink fault` on R's console: (ok, reply). An ERR reply (no probe-only fault) is not ok."""
    r = R.serial_reply(f"uplink fault {iface} {mode}" + (f" {secs}" if secs else ""))
    return r.startswith("OK"), r


def mg_fault_clear(R):
    """`mesh fault none` for a finally block: sent even when the reply that set the fault was lost,
    and never raises (a lost reply here must not hide the case's own error). The reply, for the detail."""
    try:
        return R.serial_reply("mesh fault none") or "no reply"
    except Exception as e:  # noqa: BLE001
        return f"{type(e).__name__}: {e}"


def mg_a4a(online=False):
    """A4a: BASE's `mesh fault inet` announces no internet with basis "fault"; REMOTE sees gateway 1
    without internet (tier 1) within 10 s and keeps it selected (no switch); `mesh fault none` brings
    back the value from before within 10 s; neither unit restarts. The values from before are read
    once BASE's first probe round has settled (basis not "starting") and REMOTE holds a fresh entry
    for gateway 1 that agrees with it; BLOCKED when that state is not reached. Pin leg [inet]:
    `mesh use 1` first (pinned 1); once REMOTE sees no internet the pin is dropped within 2 s with
    gateway 1 kept, and a second `mesh use 1` is refused "(no internet)"."""
    def t():
        try:
            b0, _ = mg_wait(BASE, lambda x: x.get("inet_basis") != "starting", 45,
                            "BASE inet basis settled (not starting)", period=1)
            r0, _ = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("age_s", 99) <= 12, 15,
                            "REMOTE fresh entry for gateway 1", period=1)
        except TimeoutError as e:
            return "BLOCKED", f"pre-fault state not reached: {e}"
        v0 = b0.get("inet")
        try:
            r0, _ = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("inet") == v0, 12,
                            f"REMOTE gw1 inet agreeing with BASE ({v0}) before the fault", period=1)
        except TimeoutError as e:
            return False, {"before": {"BASE inet": v0, "basis": b0.get("inet_basis")}, "error": str(e)}
        rv0 = mgw(r0, 1).get("inet")
        up0, ru0 = mg_uptime(BASE), mg_uptime(REMOTE)
        sw0 = r0.get("switches", 0)
        out = {"before": {"BASE inet": v0, "basis": b0.get("inet_basis"), "REMOTE gw1 inet": rv0}}
        pin_ok, sel_ok = True, True
        pin = online and v0 is True
        try:
            if pin:
                out["use 1"] = mcmd(REMOTE, "use 1")
                pin_ok = msm(REMOTE).get("pinned") == 1
                out["pinned after use 1"] = pin_ok
            out["fault"] = mcmd(BASE, "fault inet 60")
            m, el = mg_wait(BASE, lambda x: x.get("inet") is False and x.get("inet_basis") == "fault"
                            and (x.get("fault") or {}).get("mode") == "inet", 3, "BASE inet false (fault)")
            out["BASE during"] = {"inet": m.get("inet"), "basis": m.get("inet_basis"), "s": el}
            mr, elr = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("inet") is False, 10, "REMOTE gw1 inet false")
            out["REMOTE gw1 false after s"] = elr
            mr2, _ = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("tier") == 1, 3, "REMOTE gw1 tier 1")
            sel_ok = mg_selected_gw1(mr2) and mr2.get("switches", 0) == sw0
            out["during: selected / switches / tier"] = [mr2.get("selected"), mr2.get("switches"),
                                                        (mgw(mr2, 1) or {}).get("tier")]
            if pin:
                mp, elp = mg_wait(REMOTE, lambda x: x.get("pinned") == 0, 2, "pin dropped")
                again = REMOTE.serial_reply("mesh use 1")
                pin_ok = pin_ok and mg_selected_gw1(mp) and again.startswith(
                    "ERR gateway 1 is not usable now (no internet)")
                out["pin dropped after s"], out["second use 1"] = elp, again
        finally:
            out["clear"] = mg_fault_clear(BASE)
        t1 = time.time()
        mr2, el2 = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("inet") == rv0, 10, f"REMOTE gw1 inet back to {rv0}")
        b2 = msm(BASE)
        up1, ru1 = mg_uptime(BASE), mg_uptime(REMOTE)
        out.update({"REMOTE gw1 back after s": round(time.time() - t1, 1), "BASE after": {
            "inet": b2.get("inet"), "basis": b2.get("inet_basis")}, "BASE uptime": [up0, up1],
            "REMOTE uptime": [ru0, ru1]})
        ok = (up1 >= up0 and ru1 >= ru0 and b2.get("inet") == v0 and b2.get("inet_basis") != "fault" and pin_ok
              and sel_ok and mg_selected_gw1(mr2) and mr2.get("switches", 0) == sw0)
        if not pin:
            out["pin leg"] = "BLOCKED: BASE uplink has no internet" if not online else "gateway 1 had no internet before"
        return ok, out
    check("meshgw A4a inet via announcement fault: BASE announces no internet (fault), REMOTE sees it and keeps "
          "gateway 1" + (" (pin dropped)" if online else "") + ", then the value from before", t)


def mg_a4b():
    """A4b [inet]: a real internet-probe fault on BASE's uplink (F2's probe-only engine) makes BASE
    announce no internet with basis "probe"; clearing it brings internet back. ERR -> BLOCKED."""
    iface = mg_up_iface(BASE)
    ok, r = mg_ufault(BASE, iface, "inet", 60)
    if not ok:
        record("meshgw A4b inet via the real probe", "BLOCKED", f"F2 probe-only uplink fault not available: {r}")
        return

    def t():
        out = {"fault": r}
        try:
            m, el = mg_wait(BASE, lambda x: x.get("inet") is False and x.get("inet_basis") == "probe", 30,
                            "BASE inet false (probe)", period=1)
            out["BASE false after s"] = el
            mr, elr = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("inet") is False, max(5, 35 - el),
                              "REMOTE gw1 inet false", period=1)
            out["REMOTE gw1 false after s"] = round(el + elr, 1)
        finally:
            out["clear"] = mg_ufault(BASE, iface, "none")[1]
        m2, el2 = mg_wait(BASE, lambda x: x.get("inet") is True and x.get("inet_basis") == "probe", 30,
                          "BASE inet true again", period=1)
        out["BASE true again after s"] = el2
        return True, out
    check(f"meshgw A4b inet via the real probe: `uplink fault {iface} inet` -> BASE no internet (probe), "
          "REMOTE sees it; cleared -> internet again", t)


def mg_b3(online):
    """B3 [inet]: the internet flag both ways between gateways 1 and 2, by `mesh fault inet`, and the
    real probe path on REMOTE (`uplink fault <iface> inet`, BLOCKED on ERR)."""
    name = "meshgw B3 inet both ways: each gateway sees the other's internet flag follow its faults"
    if not online:
        record(name, "BLOCKED", "BASE uplink has no internet")
        return

    def t():
        out = {}
        mb, el = mg_wait(BASE, lambda x: x.get("inet") is True and (mgw(x, 2) or {}).get("inet") is True, 45,
                         "BASE and its view of gateway 2 with internet", period=1)
        mr, el2 = mg_wait(REMOTE, lambda x: x.get("inet") is True and (mgw(x, 1) or {}).get("inet") is True, 45,
                          "REMOTE and its view of gateway 1 with internet", period=1)
        out["both true after s"] = [el, el2]
        for F, V, gid in ((REMOTE, BASE, 2), (BASE, REMOTE, 1)):
            try:
                mcmd(F, "fault inet 40")
                _, e1 = mg_wait(V, lambda x: (mgw(x, gid) or {}).get("inet") is False, 10,
                                f"{V.name}: gateway {gid} without internet")
            finally:
                out[f"{F.name} clear"] = mg_fault_clear(F)
            try:
                _, e2 = mg_wait(V, lambda x: (mgw(x, gid) or {}).get("inet") is True, 10,
                                f"{V.name}: gateway {gid} with internet again")
            except TimeoutError:
                # both sides, short: the announcer's own flag and basis, and the listener's entry
                fm, vm = msm(F), msm(V)
                g = mgw(vm, gid) or {}
                raise TimeoutError(f"{V.name}: gateway {gid} with internet again not seen in 10 s; "
                                   f"{F.name} inet {fm.get('inet')!r} ({fm.get('inet_basis')!r}), "
                                   f"{V.name} sees inet {g.get('inet')!r} age {g.get('age_s')!r} "
                                   f"state {g.get('state')!r}") from None
            out[f"{F.name} fault inet: seen by {V.name} after s / restored after s"] = [e1, e2]
        iface = mg_up_iface(REMOTE)
        ok, r = mg_ufault(REMOTE, iface, "inet", 40)
        if not ok:
            out["real path"] = f"BLOCKED: F2 probe-only uplink fault not available: {r}"
            record("meshgw B3 real path (REMOTE uplink fault inet)", "BLOCKED",
                   f"F2 probe-only uplink fault not available: {r}")
            return True, out
        try:
            _, e3 = mg_wait(BASE, lambda x: (mgw(x, 2) or {}).get("inet") is False, 35,
                            "BASE: gateway 2 without internet (real probe)", period=1)
            out[f"REMOTE uplink fault {iface} inet: seen by BASE after s"] = e3
        finally:
            mg_ufault(REMOTE, iface, "none")
        _, e4 = mg_wait(BASE, lambda x: (mgw(x, 2) or {}).get("inet") is True, 35,
                        "BASE: gateway 2 with internet again (real probe)", period=1)
        out["real path restored after s"] = e4
        return True, out
    check(name, t)


MG_GW1 = "192.168.150.1"


def mg_routing(R):
    """(wan.gw, wan.dns1, routing.dns_global[0], HaLow IP) from R's console status."""
    st = R.serial_json("status")
    dg = (st.get("routing") or {}).get("dns_global") or [None]
    return st["wan"].get("gw"), st["wan"].get("dns1"), dg[0], halow_ip(st)


def mg_selected_gw1(m):
    return m.get("selected") == MG_GW1 and m.get("selected_id") == 1


def mg_a3(online):
    """A3: REMOTE uses gateway 1: selection, the HaLow netif's gateway and the DNS follow it;
    [inet] REMOTE pings and resolves through it."""
    def t():
        m, el = mg_wait(REMOTE, lambda x: mg_selected_gw1(x) and x.get("active") is True, 45,
                        "REMOTE selects gateway 1", period=1)
        gw, dns1, dg0, ip = mg_routing(REMOTE)
        out = {"selected after s": el, "selected": m.get("selected"), "selected_name": m.get("selected_name"),
               "applied_gw": m.get("applied_gw"), "wan.gw": gw, "wan.dns1": dns1, "dns_global[0]": dg0,
               "last_switch": m.get("last_switch"), "dhcp_keys_erased": m.get("dhcp_keys_erased")}
        ok = m.get("applied_gw") == MG_GW1 and gw == MG_GW1 and dns1 == MG_GW1 and dg0 == MG_GW1
        if online:
            n1, n2 = cping(REMOTE, "1.1.1.1"), cping(REMOTE, "one.one.one.one")
            out["ping 1.1.1.1 / one.one.one.one recv"] = [n1, n2]
            ok = ok and n1 >= 2 and n2 >= 2
        else:
            out["[inet] legs"] = "BLOCKED: BASE uplink has no internet"
        return ok, out
    check("meshgw A3 routes and resolves: REMOTE selects gateway 1; gateway, wan.dns1 and dns_global follow it", t)


def mg_a3b():
    """A3b: POST /api/mesh/use. BASE (a gateway) -> 409. REMOTE over its relay: gw=1 -> 200 when
    gateway 1 is usable by hand (tier >= 2), else 409 "no internet"; gw=auto -> 200; gw=9 -> 400."""
    def code(R, q):
        r = R.post(f"/api/mesh/use?gw={q}")
        return r.status_code, r.text[:160]
    check("meshgw A3b web route: BASE (a gateway) POST /api/mesh/use?gw=1 -> 409",
          lambda: (lambda c: (c[0] == 409, c))(code(BASE, 1)))
    try:
        reach = REMOTE.get("/api/status", timeout=15).status_code == 200
    except Exception:  # noqa: BLE001
        reach = False
    name = "meshgw A3b web route on REMOTE: gw=1, gw=auto, gw=9"
    if not reach:
        record(name, "BLOCKED", "REMOTE's web API is not reachable over its relay (remote admin off?)")
        return

    def t():
        tier = (mgw(msm(REMOTE), 1) or {}).get("tier")
        c1 = code(REMOTE, 1)
        pinned = msm(REMOTE).get("pinned")
        ca = code(REMOTE, "auto")
        pinned2 = msm(REMOTE).get("pinned")
        c9 = code(REMOTE, 9)
        ok1 = (c1[0] == 200 and pinned == 1) if (tier or 0) >= 2 else (c1[0] == 409 and "no internet" in c1[1])
        ok = ok1 and ca[0] == 200 and pinned2 == 0 and c9[0] == 400
        return ok, {"gw1 tier": tier, "gw=1": c1, "pinned": pinned, "gw=auto": ca, "pinned after": pinned2, "gw=9": c9}
    check(name, t)


def mg_a5():
    """A5: a silent gateway 1 goes stale on REMOTE but stays selected (no better one); REMOTE still
    reaches it; fresh again after the fault."""
    def t():
        up0 = mg_uptime(REMOTE)
        m0 = msm(REMOTE)
        sw0 = m0.get("switches", 0)
        out = {}
        bad = []
        try:
            out["fault"] = mcmd(BASE, "fault silent 70")
            t0 = time.time()
            m, el = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("state") == "stale"
                            or not mg_selected_gw1(x) or x.get("switches", 0) != sw0, 55, "REMOTE gw1 stale", period=1)
            if not mg_selected_gw1(m) or m.get("switches", 0) != sw0:
                bad.append({"selected": m.get("selected"), "switches": m.get("switches")})
            out["stale after s"] = el
            out["ping .1 recv (mid-fault)"] = n = cping(REMOTE, MG_GW1)
            left = max(0.0, 70 - (time.time() - t0))
        finally:
            out["clear"] = mg_fault_clear(BASE)
        m2, el2 = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("state") == "selected", 12,
                          "REMOTE gw1 fresh and selected again", period=1)
        up1 = mg_uptime(REMOTE)
        out.update({"fresh again after s": el2, "switches": [sw0, m2.get("switches")], "REMOTE uptime": [up0, up1],
                    "fault left at clear s": round(left, 1), "violations": bad})
        ok = not bad and n >= 2 and m2.get("switches", 0) == sw0 and mg_selected_gw1(m2) and up1 >= up0
        return ok, out
    check("meshgw A5 silent gateway kept: gw1 stale on REMOTE, still selected and reachable, fresh again", t)


def mg_a5b():
    """A5b: BASE announces a wrong address (inside, then outside the /24): REMOTE shows the conflict
    (ip + unannounced, then subnet), keeps gateway 1 (best tier 0 keeps the selection), and clears."""
    def leg(fault, want_kinds):
        up0 = mg_uptime(REMOTE)
        sw0 = msm(REMOTE).get("switches", 0)
        out = {}
        try:
            out["fault"] = mcmd(BASE, f"fault {fault} 30")
            t0 = time.time()
            m, el = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("state") == "conflict"
                            and want_kinds <= mg_kinds(x) and bool(x.get("conflict")), 12,
                            f"REMOTE conflict {sorted(want_kinds)}", period=1)
            out.update({"raised after s": el, "kinds": sorted(mg_kinds(m)), "conflict": m.get("conflict")})
            keep = m.get("selected") == MG_GW1 and m.get("switches", 0) == sw0
            left = max(0.0, 30 - (time.time() - t0))
        finally:
            out["clear"] = mg_fault_clear(BASE)
        m2, el2 = mg_wait(REMOTE, lambda x: x.get("conflicts") == [] and x.get("conflict") == "", 50,
                          "REMOTE conflicts cleared", period=1)
        up1 = mg_uptime(REMOTE)
        out.update({"cleared after s": el2, "selected kept": keep, "switches": [sw0, m2.get("switches")],
                    "REMOTE uptime": [up0, up1], "fault left at clear s": round(left, 1)})
        return keep and m2.get("switches", 0) == sw0 and m2.get("selected") == MG_GW1 and up1 >= up0, out
    check("meshgw A5b conflicts on the point: BASE announces .9 -> ip + unannounced, gateway 1 kept, cleared",
          lambda: leg("ip 192.168.150.9", {"ip", "unannounced"}))
    check("meshgw A5b conflicts on the point: BASE announces 10.0.0.1 -> subnet, gateway 1 kept, cleared",
          lambda: leg("ip 10.0.0.1", {"subnet"}))


def mg_a6a():
    """A6a: a foreign gateway written on REMOTE's HaLow netif is undone at once."""
    def t():
        m0 = msm(REMOTE)
        r = mcmd(REMOTE, "poke gw 192.168.150.77")
        m, el = mg_wait(REMOTE, lambda x: x.get("applied_gw") == MG_GW1
                        and x.get("gw_overwrites", 0) > m0.get("gw_overwrites", 0), 3, "gateway .1 again", period=0.5)
        gw = mg_routing(REMOTE)[0]
        return gw == MG_GW1, {"poke": r, "after s": el, "applied_gw": m.get("applied_gw"), "wan.gw": gw,
                               "gw_overwrites": [m0.get("gw_overwrites"), m.get("gw_overwrites")]}
    check("meshgw A6a foreign gateway undone: `mesh poke gw .77` -> .1 again within 3 s (gw_overwrites)", t)


def mg_a6b():
    """A6b: a DHCP renew from REMOTE is ACKed by BASE and keeps REMOTE's address and gateway."""
    def t():
        b0, r0 = msm(BASE), msm(REMOTE)
        ip0 = mg_routing(REMOTE)[3]
        acks0 = (b0.get("dhcp") or {}).get("acks", 0)
        r = mcmd(REMOTE, "renew")
        mb, el = mg_wait(BASE, lambda x: (x.get("dhcp") or {}).get("acks", 0) > acks0, 10, "BASE acks the renew")
        time.sleep(2)
        r1 = msm(REMOTE)
        ip1 = mg_routing(REMOTE)[3]
        ok = (r1.get("addr_changes", 0) == r0.get("addr_changes", 0) and ip1 == ip0 and ip0
              and r1.get("applied_gw") == MG_GW1)
        return ok, {"renew": r, "BASE acks": [acks0, (mb.get("dhcp") or {}).get("acks")], "after s": el,
                    "REMOTE ip": [ip0, ip1], "addr_changes": [r0.get("addr_changes"), r1.get("addr_changes")],
                    "applied_gw": r1.get("applied_gw")}
    check("meshgw A6b renew keeps the address: BASE ACKs, REMOTE address and gateway unchanged", t)


def mg_a7(base_host, rname):
    """A7: BASE lists REMOTE (following gateway 1, the only gateway) once at its HaLow address with
    BASE as its parent; REMOTE's REPORTs reach BASE with nr 0 only."""
    def t():
        b0, r0 = msm(BASE), msm(REMOTE)
        t0 = time.time()
        ip = halow_ip(REMOTE.serial_json("status"))
        units, el = base_lists_remote(rname, ip, 45)
        u = units[0] if units and len(units) == 1 else {}
        time.sleep(max(0.0, 12 - (time.time() - t0)))   # at least one REPORT period (10 s) in the window
        b1, r1 = msm(BASE), msm(REMOTE)
        db, dr = mdelta(b0)(b1), mdelta(r0)(r1)
        ok = (bool(ip) and u.get("ip") == ip and u.get("parent") == base_host and db["rep_rx"] >= 1
              and db["rep_rx_nr"] == 0 and dr["rep_tx"] >= 1 and dr["rep_tx_nr"] == 0)
        return ok, {"REMOTE ip": ip, "listed": [{k: x.get(k) for k in ("ip", "parent")} for x in units or []],
                    "after s": round(el, 1), "BASE rep_rx/rep_rx_nr": [db["rep_rx"], db["rep_rx_nr"]],
                    "REMOTE rep_tx/rep_tx_nr": [dr["rep_tx"], dr["rep_tx_nr"]]}
    check("meshgw A7 client list: BASE lists REMOTE once at its HaLow IP with parent BASE; REPORTs nr 0 only", t)


MG_NR_MSG = '{"nr":%d,"v":1,"t":"rep","s":"hil-nr","id":%d,"parts":1,"part":0,"u":[]}'


def mg_a7b():
    """A7b: a REPORT from a LAN client (the phone on BASE's AP) with nr 1 is counted as rx_nr and
    gets no NETWORK reply; the same with nr 0 is answered, so the flag, not the source, suppresses
    the reply. REMOTE, while it follows BASE, sends its own nr-0 REPORT every 10 s and BASE answers
    those too, so each leg starts just after one of REMOTE's REPORTs and must see none of REMOTE's
    REPORTs in its window (else it is tried again, at most 3 times): BASE's counter deltas then
    belong to the phone's REPORT alone and are checked exactly. BASE answers to the REPORT's source
    address and port, so the phone's nc (bound to 5356) prints a NETWORK that comes back: one in the
    nr-1 leg fails it; in the nr-0 leg it is shown as extra evidence (required only when REMOTE's
    console cannot be read, so the counters cannot be separated). The counters themselves count a
    REPORT to port 5356 whatever its source port."""
    def send(nr, mid):
        return adb(f"printf '{MG_NR_MSG % (nr, mid)}' | timeout 4 nc -u -p 5356 -w 1 192.168.4.1 5356; true",
                   timeout=20).strip()

    def rem_sent():
        """REPORTs REMOTE has sent (nr 0 + nr 1), or None when its console does not give them."""
        try:
            m = msm(REMOTE)
        except (RuntimeError, ValueError):
            return None
        if not isinstance(m, dict) or not isinstance(m.get("report"), dict):
            return None
        return _mg_dig(m, "report.tx") + _mg_dig(m, "report.tx_nr")

    def wait_d(m0, key, secs):
        t0, d = time.time(), mdelta(m0)(m0)
        while time.time() - t0 < secs:
            try:
                d = mdelta(m0)(msm(BASE))
            except (RuntimeError, ValueError):
                pass
            if d[key] >= 1:
                break
            time.sleep(0.5)
        return d, round(time.time() - t0, 1)

    def leg(nr, mid, key):
        """One REPORT from the phone: (BASE deltas, s, nc output, mode, tries); mode is "quiet"
        (no REMOTE REPORT in the window), "unread" (REMOTE's counters not readable) or "busy"."""
        for n in range(1, 4):
            r0 = rem_sent()
            if r0 is not None:   # start just after one of REMOTE's REPORTs (none in 13 s: REMOTE is quiet)
                t0 = time.time()
                while time.time() - t0 < 13:
                    time.sleep(0.5)
                    r = rem_sent()
                    if r is not None and r != r0:
                        r0 = r
                        break
            b0 = msm(BASE)
            out = send(nr, mid + n)
            d, el = wait_d(b0, key, 5)
            time.sleep(1)   # a NETWORK reply would follow at once
            d = mdelta(b0)(msm(BASE))
            if r0 is None:
                return d, el, out, "unread", n
            r1 = rem_sent()
            if r1 is not None and r1 == r0:
                return d, el, out, "quiet", n
        return d, el, out, "busy", n

    def t():
        try:
            m = msm(BASE)
        except (RuntimeError, ValueError) as e:
            return "BLOCKED", f"BASE `mesh` not readable: {e}"
        if not (m.get("multi") is True and m.get("gw_id") == 1 and isinstance(m.get("report"), dict)):
            return "BLOCKED", {"precondition": "BASE is not numbered gateway 1 with REPORT counters (setup failed?)",
                               "multi": m.get("multi"), "gw_id": m.get("gw_id")}
        try:
            phone_join_base()
        except Exception as e:  # noqa: BLE001
            return "BLOCKED", f"phone not on BASE's AP: {type(e).__name__}: {e}"
        d1, el1, out1, mode1, n1 = leg(1, 70, "rep_rx_nr")
        time.sleep(1.2)   # past BASE's per-sender reply limit (1 s)
        d0, el0, out0, mode0, n0 = leg(0, 80, "net_tx")
        net1, net0 = '"t":"net"' in out1, '"t":"net"' in out0
        detail = {"nr 1": {"rx_nr": d1["rep_rx_nr"], "rx": d1["rep_rx"], "net_tx": d1["net_tx"], "s": el1,
                           "REMOTE": mode1, "tries": n1, "phone got NETWORK": net1},
                  "nr 0": {"rx": d0["rep_rx"], "rx_nr": d0["rep_rx_nr"], "net_tx": d0["net_tx"], "s": el0,
                           "REMOTE": mode0, "tries": n0, "phone got NETWORK": net0},
                  "nc": [out1[:80], out0[:80]]}
        if "busy" in (mode1, mode0):
            return "BLOCKED", dict(detail, why="a REMOTE REPORT fell in every window: the phone's REPORT not separable")
        if mode1 == "quiet":
            ok1 = d1["rep_rx_nr"] == 1 and d1["rep_rx"] == 0 and d1["net_tx"] == 0 and not net1
        else:
            ok1 = d1["rep_rx_nr"] == 1 and not net1
        if mode0 == "quiet":
            ok0 = d0["rep_rx"] == 1 and d0["rep_rx_nr"] == 0 and d0["net_tx"] == 1
        else:
            ok0 = d0["rep_rx"] >= 1 and d0["rep_rx_nr"] == 0 and net0
        return ok1 and ok0, detail
    check("meshgw A7b nr flag from a LAN client: nr 1 counted without a NETWORK reply, nr 0 answered", t)


def mg_a14():
    """A14 (slow): gateway 1 ignored on REMOTE for 330 s: kept at first, released at 300 s (inert,
    back to the DHCP gateway .1), selected again soon after the fault ends."""
    name = "meshgw A14 release and return: gw1 ignored -> kept, released at 300 s, selected again after"
    if os.environ.get("HIL_MESHGW_SLOW") != "1":
        record(name, "SKIP", "slow case: set HIL_MESHGW_SLOW=1")
        return

    def t():
        up0 = mg_uptime(REMOTE)
        sw0 = msm(REMOTE).get("switches", 0)
        out = {}
        try:
            out["fault"] = mcmd(REMOTE, "fault ignore 1 330")
            t0 = time.time()
            m, el = mg_wait(REMOTE, lambda x: (mgw(x, 1) or {}).get("state") == "ignored", 2, "gw1 ignored")
            out["ignored after s"] = el
            kept = m.get("selected") == MG_GW1 and m.get("switches", 0) == sw0
            m2, _ = mg_wait(REMOTE, lambda x: x.get("selected") is None, 320, "released", period=1)
            rel = round(time.time() - t0, 1)
            gw = mg_routing(REMOTE)[0]
            out.update({"kept at first": kept, "released after s": rel, "active": m2.get("active"),
                        "applied_gw": m2.get("applied_gw"), "wan.gw": gw})
            okr = kept and 295 <= rel <= 306 and m2.get("active") is False and m2.get("applied_gw") == MG_GW1 \
                and gw == MG_GW1
            wait_end = max(0.0, 330 - (time.time() - t0))
            time.sleep(wait_end)
        finally:
            mg_fault_clear(REMOTE)
        m3, el3 = mg_wait(REMOTE, lambda x: mg_selected_gw1(x), 8, "gw1 selected again", period=0.5)
        up1 = mg_uptime(REMOTE)
        out.update({"selected again after s": el3, "REMOTE uptime": [up0, up1]})
        return okr and up1 >= up0, out
    check(name, t)

def mg_wd_fails(st):
    return ((st.get("halow") or {}).get("wd") or {}).get("fails")


def mg_a10():
    """A10: `mesh fault unreach 45` on REMOTE: the 4th failed gateway check sends one PREQ (no
    other gateway to move to) instead of restarting; the fault ends before two more checks fail,
    so there is no reboot, and the checks pass again."""
    def t():
        m0 = msm(REMOTE)
        if not mg_selected_gw1(m0):
            return False, {"precondition": "REMOTE has not selected gateway 1", "selected": m0.get("selected")}
        d = mdelta(m0)
        up0 = mg_uptime(REMOTE)
        out = {}
        try:
            out["fault"] = mcmd(REMOTE, "fault unreach 45")
            t0 = time.time()
            m, el = mg_wait(REMOTE, lambda x: d(x)["preqs"] >= 1, 60, "a PREQ (wd.preqs)", period=2)
            out["PREQ after s"] = el
            out["gw1 state at the PREQ"] = (mgw(m, 1) or {}).get("state")
            time.sleep(max(0.0, 80 - (time.time() - t0)))
        finally:
            out["clear"] = mg_fault_clear(REMOTE)
        st, fails = None, None
        for _ in range(6):   # the next passing check (every 10 s) zeroes the count
            try:
                st = REMOTE.serial_json("status")
                fails = mg_wd_fails(st)
                if fails == 0:
                    break
            except Exception:  # noqa: BLE001
                pass
            time.sleep(3)
        el_all = time.time() - t0
        up1 = (st or {}).get("sys", {}).get("uptime", 0) if st else mg_uptime(REMOTE)
        m2 = msm(REMOTE)
        dd = d(m2)
        no_reboot_ = up1 >= up0 + el_all - 10
        out.update({"preqs": dd["preqs"], "reselects": dd["reselects"], "halow.wd.fails at the end": fails,
                    "REMOTE uptime": [up0, up1], "s since the fault": round(el_all, 1),
                    "selected": m2.get("selected"), "gw1 state": (mgw(m2, 1) or {}).get("state")})
        ok = dd["preqs"] >= 1 and dd["reselects"] == 0 and no_reboot_ and fails == 0 and mg_selected_gw1(m2)
        return ok, out
    check("meshgw A10 PREQ before restart: `mesh fault unreach 45` -> a PREQ within 60 s, no reselect, "
          "no reboot over 80 s, link checks pass again", t)


def mg_a10b():
    """A10b (slow): `mesh fault unreach 90` on REMOTE (HaLow its only uplink): one PREQ, then, with
    the PREQ already tried and no other gateway, the watchdog restart 45-70 s after the fault
    starts; REMOTE comes back with gateway 1 selected."""
    name = "meshgw A10b PREQ, then restart: `mesh fault unreach 90` -> PREQ, halow_wd restart at 45-70 s, gw1 again"
    if os.environ.get("HIL_MESHGW_SLOW") != "1":
        record(name, "SKIP", "slow case: set HIL_MESHGW_SLOW=1")
        return
    try:
        st0 = REMOTE.serial_json("status")
    except Exception as e:  # noqa: BLE001
        record(name, "BLOCKED", f"could not read REMOTE status for the wan.multi precondition: {type(e).__name__}: {e}")
        return
    if (st0.get("wan") or {}).get("multi"):
        record(name, "BLOCKED", "REMOTE has several uplinks (wan.multi): the restart would be held for up to 600 s")
        return

    def t():
        m0 = msm(REMOTE)
        if not mg_selected_gw1(m0):
            return False, {"precondition": "REMOTE has not selected gateway 1", "selected": m0.get("selected")}
        d = mdelta(m0)
        out = {}
        up0 = mg_uptime(REMOTE)
        try:
            out["fault"] = mcmd(REMOTE, "fault unreach 90")
            t0 = time.time()
            u_set = up0   # uptime at the fault (read just before it: "at" may run ~2 s long)
            m, el = mg_wait(REMOTE, lambda x: d(x)["preqs"] >= 1, 45, "a PREQ (wd.preqs)", period=2)
            dd = d(m)
            out.update({"PREQ after s": el, "preqs": dd["preqs"], "reselects": dd["reselects"]})
            okp = dd["preqs"] == 1 and dd["reselects"] == 0
            # the restart: REMOTE's uptime goes back (the console is away while it boots)
            last, st, end = up0, None, time.time() + 150
            while time.time() < end:
                try:
                    s_ = REMOTE.serial_json("status", fast=True)
                    u = s_["sys"]["uptime"]
                    if u < last:
                        st = s_
                        break
                    last = u
                except Exception:  # noqa: BLE001
                    pass
                time.sleep(2)
        finally:
            mg_fault_clear(REMOTE)   # gone with the restart anyway
        if st is None:
            out["restart"] = "none within 150 s"
            return False, out
        lr = (st.get("sys") or {}).get("last_restart") or {}
        at = (lr.get("uptime_s") or 0) - u_set
        restarts = ((st.get("halow") or {}).get("wd") or {}).get("restarts")
        out.update({"last_restart": lr, "restart s after the fault": at, "halow.wd.restarts at the first read": restarts})
        okr = lr.get("cause") == "halow_wd" and 45 <= at <= 72 and restarts in (0, 1)
        m2, el2 = mg_wait(REMOTE, mg_selected_gw1, 60, "gw1 selected after the restart", period=2)
        out["gw1 selected s after boot"] = el2
        try:
            remote_link(120)
        except Exception as e:  # noqa: BLE001
            out["remote_link"] = f"{type(e).__name__}: {e}"
        return okp and okr, out
    check(name, t)


def mg_peer_gone(st, mac):
    hl = st.get("halow") or {}
    peers = {(p.get("mac") or "").upper() for p in hl.get("peers") or []}
    return not hl.get("connected") or mac.upper() not in peers


def mg_a11(base_mac):
    """A11: BASE restarts; REMOTE is sampled every ~2 s until BASE answers again. The link drops
    (BASE's MAC leaves REMOTE's peers, or REMOTE disconnects), yet REMOTE keeps its address and
    gateway 1, and a renew afterwards is ACKed by BASE."""
    name = "meshgw A11 link flap keeps the address: BASE restarts -> REMOTE IP, addr_changes, gw1 kept; renew ACKed"

    def t():
        m0 = msm(REMOTE)
        ip0 = mg_routing(REMOTE)[3]
        bup0 = mg_uptime(BASE)
        rup0 = mg_uptime(REMOTE)
        out = {"REMOTE ip before": ip0}
        BASE.serial("reboot", wait=0.5)
        t0, flap, back = time.time(), None, None
        while time.time() - t0 < 180:
            try:
                sr = REMOTE.serial_json("status", fast=True)
                if flap is None and mg_peer_gone(sr, base_mac):
                    flap = round(time.time() - t0, 1)
            except Exception:  # noqa: BLE001
                pass
            if time.time() - t0 > 6:
                try:
                    sb = BASE.serial_json("status", tries=1, fast=True)
                    if sb["sys"]["uptime"] < bup0 and (msm(BASE) or {}).get("multi") is True:
                        back = round(time.time() - t0, 1)
                        break
                except Exception:  # noqa: BLE001
                    pass
            time.sleep(1)
        out.update({"link dropped at s": flap, "BASE back at s": back})
        if back is None:
            return False, out
        m, el = mg_wait(REMOTE, lambda x: mg_selected_gw1(x) and (mgw(x, 1) or {}).get("state") == "selected",
                        60, "gw1 selected and fresh on REMOTE", period=2)
        ip1 = mg_routing(REMOTE)[3]
        ch = mdelta(m0)(m)["addr_changes"]
        # "selected" comes from BASE's group-addressed announcements: unicast to BASE also needs the
        # peer link back (a user's renew right after a restart may still find no mesh path; the
        # firmware then reports "renew pending" and retries for 20 s while it asks for the path)
        t_peer = time.time()
        def peer_gone():   # a console reply lost while REMOTE restarts to re-peer counts as gone
            try:
                return mg_peer_gone(REMOTE.serial_json("status"), base_mac)
            except Exception:  # noqa: BLE001
                return True
        while time.time() - t_peer < 30 and peer_gone():
            time.sleep(2)
        out["BASE peer back after s"] = round(time.time() - t_peer, 1) if not peer_gone() else "not back in 30 s"
        acks0 = (msm(BASE).get("dhcp") or {}).get("acks", 0)
        try:
            out["renew"] = mcmd(REMOTE, "renew")
        except RuntimeError as e:   # REMOTE restarting to re-peer: its boot DHCP is ACKed instead
            out["renew"] = f"not sent: {e}"
        def restarted():   # REMOTE's uptime went back (a restart since the test began)
            try:
                st_ = REMOTE.serial_json("status")
            except Exception:  # noqa: BLE001
                return None
            up_ = st_["sys"]["uptime"]
            return st_ if (up_ < rup0 or up_ + 8 < rup0 + (time.time() - t0)) else False
        # 90 s: with a stale peer link REMOTE restarts to re-peer (2 fresh failed checks, ~30-40 s after
        # it saw BASE restart); its DHCP after that boot (the kept address, A11b's path) is ACKed then
        try:
            mb, el2 = mg_wait(BASE, lambda x: (x.get("dhcp") or {}).get("acks", 0) > acks0, 90, "BASE acks the renew")
        except TimeoutError as e:
            if not restarted():   # what the point saw (diagnosis): the renew's lwIP result, PREQs, memory
                sr = REMOTE.serial_json("status")
                mm = msm(REMOTE) or {}
                raise TimeoutError(f"{e}; REMOTE: " + json.dumps({
                    "renew": mm.get("renew"), "path": mm.get("path"), "wd": mm.get("wd"),
                    "uptime": (sr.get("sys") or {}).get("uptime"), "peers": (sr.get("halow") or {}).get("peers"),
                    "mem": {k: v for k, v in ((sr.get("sys") or {}).get("mem") or {}).items() if "halow" in k or "int_" in k}},
                    default=str)[:1500]) from None
            el2 = None
        out["renew result"] = {k: (msm(REMOTE) or {}).get(k) for k in ("renew", "path")}
        out.update({"gw1 fresh after s": el, "REMOTE ip after": ip1, "addr_changes": ch, "renew ACKed after s": el2})
        # A restart of REMOTE meanwhile: only the re-peer restart (last_restart "mesh_repeer") is
        # right here; the watchdog ladder's (halow_wd) means the re-peer did not run. Counters reset
        # with a boot, and the kept IP then comes from dhcpkeep (A11b's path).
        sr2 = restarted()
        if sr2:
            rup1 = sr2["sys"]["uptime"]
            lr = sr2["sys"].get("last_restart") or {}
            out.update({"REMOTE uptime before/after": [rup0, rup1], "last_restart": lr,
                        "REMOTE restarted s after BASE was back": round(time.time() - rup1 - (t0 + back), 1)})
            if lr.get("cause") != "mesh_repeer":
                return False, dict(out, note=f"REMOTE restarted ({lr.get('cause')}), not the re-peer restart")
            m2, el3 = mg_wait(REMOTE, lambda x: mg_selected_gw1(x) and (mgw(x, 1) or {}).get("state") == "selected",
                              90, "gw1 selected on REMOTE after its re-peer restart", period=3)
            ip2 = mg_routing(REMOTE)[3]
            out.update({"gw1 again after s": el3, "REMOTE ip after re-peer": ip2})
            return (bool(ip0) and ip2 == ip0,
                    dict(out, note="stale mesh peer link after BASE's restart: REMOTE re-peered by restarting"))
        ok = bool(ip0) and ip1 == ip0 and ch == 0 and mg_selected_gw1(m)
        if ok and flap is None:
            return "INFO", dict(out, note="no link flap observed")
        return ok, out
    check(name, t)
    try:
        phone_join_base()
    except Exception as e:  # noqa: BLE001
        record("meshgw A11 phone back on BASE's AP", "INFO", f"{type(e).__name__}: {e}")


def mg_a11b():
    """A11b (slow): REMOTE restarts and keeps its address (dhcpkeep), selects gateway 1 again within
    60 s, and its boot started with DISCOVER: BASE's naks, drop_slice and drop_other stay."""
    name = "meshgw A11b point restart keeps the address: same IP, gw1 within 60 s, BASE naks/drop_slice/drop_other D0"
    if os.environ.get("HIL_MESHGW_SLOW") != "1":
        record(name, "SKIP", "slow case: set HIL_MESHGW_SLOW=1")
        return

    def t():
        ip0 = mg_routing(REMOTE)[3]
        b0 = msm(BASE)
        up0 = mg_uptime(REMOTE)
        REMOTE.serial("reboot", wait=0.5)
        time.sleep(8)
        st = remote_link(180)
        up1 = st["sys"]["uptime"]
        m, el = mg_wait(REMOTE, mg_selected_gw1, 60, "gw1 selected after the restart", period=2)
        ip1 = halow_ip(REMOTE.serial_json("status"))
        db = mdelta(b0)(msm(BASE))
        out = {"REMOTE ip": [ip0, ip1], "REMOTE uptime": [up0, up1], "gw1 selected after s": el,
               "BASE naks / drop_slice / drop_other": [db["naks"], db["drop_slice"], db["drop_other"]]}
        ok = bool(ip0) and ip1 == ip0 and up1 < up0 and db["naks"] == 0 and db["drop_slice"] == 0 and db["drop_other"] == 0
        return ok, out
    check(name, t)


def mg_static_uplink(base_cfg):
    """HIL_MESHGW_REMOTE_UPLINK=static: (settings, None) or (None, why not). Nothing is printed."""
    w = base_cfg.get("wifi") or {}
    ssid = os.environ.get("HIL_UPLINK_SSID") or w.get("sta_ssid") or ""
    pw = secret(os.environ.get("HIL_UPLINK_PASS") or w.get("sta_pass") or "")
    cidr, gw = os.environ.get("HIL_MESHGW_REMOTE_IP", ""), os.environ.get("HIL_MESHGW_REMOTE_GW", "")
    if not ssid:
        return None, "static uplink: set HIL_UPLINK_SSID (BASE has no wifi.sta_ssid to borrow)"
    try:
        itf = ipaddress.ip_interface(cidr)
        ipaddress.ip_address(gw)
    except ValueError:
        return None, "static uplink: set HIL_MESHGW_REMOTE_IP (CIDR, e.g. a.b.c.d/24) and HIL_MESHGW_REMOTE_GW"
    if "/" not in cidr or ipaddress.ip_address(gw) not in itf.network:
        return None, "static uplink: HIL_MESHGW_REMOTE_IP needs a prefix that contains HIL_MESHGW_REMOTE_GW"
    return {"ssid": ssid, "pass": pw, "ip": str(itf.ip), "mask": str(itf.network.netmask), "gw": gw}, None


def mg_setup_b(radio, base_wifi, static=None):
    """Setup B: REMOTE becomes numbered gateway 2 with a Wi-Fi client uplink: on BASE's AP over DHCP,
    or (static: mg_static_uplink's settings) on the upstream network with a fixed address."""
    p = gw_patch(2, radio)
    if static:
        wifi = {"mode": "apsta", "sta_ssid": static["ssid"], "sta_pass": static["pass"]}
        ifw = {"dhcp": False, "ip": static["ip"], "mask": static["mask"], "gw": static["gw"], "dns1": static["gw"]}
    else:
        wifi = {"mode": "apsta", "ap_channel": base_wifi["ap_channel"], "sta_ssid": base_wifi["ap_ssid"],
                "sta_pass": os.environ.get("HIL_BASE_AP_PASS", "halowsetup")}
        ifw = {"dhcp": True}
    p.update({"wifi": wifi, "wan": {"order": ["eth", "halow", "wifi"], "ifs": {"wifi": ifw}}, "eth": REMOTE_ETH})
    p["sys"].update({"dns_proxy": True, "wan_watchdog_min": 0})
    REMOTE.serial_apply(p, wait=30)
    t0 = time.time()
    while True:
        try:
            st = REMOTE.serial_json("status")
            m = (st.get("halow") or {}).get("mesh") or {}
            if m.get("multi") is True and st["wan"].get("up"):
                break
        except Exception:  # noqa: BLE001
            pass
        if time.time() - t0 > 120:
            raise TimeoutError("REMOTE did not come up as numbered gateway 2 with its Wi-Fi uplink in 120 s")
        time.sleep(4)
    mg_wait(BASE, lambda x: (mgw(x, 2) or {}).get("state") == "fresh", 30, "gateway 2 fresh on BASE")


def mg_b1(base_mac, base_host, rem_mac, rem_host):
    def t():
        mb, mr = msm(BASE), msm(REMOTE)
        sb, sr = BASE.serial_json("status"), REMOTE.serial_json("status")
        g2, g1 = mgw(mb, 2) or {}, mgw(mr, 1) or {}

        def is_(g, gid, ip, mac, pool, name):
            return (g.get("id") == gid and g.get("ip") == ip and (g.get("mac") or "").upper() == mac.upper()
                    and g.get("pool") == pool and g.get("name") == name)
        peers_b = {(p.get("mac") or "").upper() for p in sb["halow"].get("peers", [])}
        peers_r = {(p.get("mac") or "").upper() for p in sr["halow"].get("peers", [])}
        hc = http_mesh(BASE).get("conflict")
        ok = (mb.get("share") == [100, 124] and mb.get("pool") == [100, 124] and mr.get("share") == [125, 149]
              and mr.get("pool") == [125, 149]
              and is_(g2, 2, "192.168.150.2", rem_mac, [125, 149], rem_host)
              and is_(g1, 1, "192.168.150.1", base_mac, [100, 124], base_host)
              and mb.get("conflicts") == [] and mr.get("conflicts") == [] and hc == ""
              and rem_mac.upper() in peers_b and base_mac.upper() in peers_r)
        return ok, {"BASE": {"share": mb.get("share"), "pool": mb.get("pool"), "gw2": g2, "conflicts": mb.get("conflicts")},
                    "REMOTE": {"share": mr.get("share"), "pool": mr.get("pool"), "gw1": g1,
                               "conflicts": mr.get("conflicts")},
                    "HTTP conflict": hc, "peered": [rem_mac.upper() in peers_b, base_mac.upper() in peers_r]}
    check("meshgw B1 disjoint pools: gateways 1 and 2 list each other, no conflicts, peered", t)


def mg_b2():
    def t():
        def diag(R):   # send counters and the low-memory guard, to tell lost-in-air from not-sent
            try:
                st = R.serial_json("status")
            except Exception:  # noqa: BLE001
                return {}
            mem = (st.get("sys") or {}).get("mem") or st.get("mem") or {}
            ann = ((st.get("halow") or {}).get("mesh") or {}).get("announce") or {}
            peers = (st.get("halow") or {}).get("peers") or []
            return {"tx": ann.get("tx"), "tx_err": ann.get("tx_err"), "cb_fail": ann.get("cb_fail"),
                    "int_free": mem.get("int_free"), "int_min": mem.get("int_min"),
                    "tx_lowmem": mem.get("halow_tx_dropped_lowmem"), "rx_lowmem": mem.get("halow_rx_dropped_lowmem"),
                    "peer_rssi": [p_.get("rssi") for p_ in peers if isinstance(p_, dict)]}
        d0 = {"BASE": diag(BASE), "REMOTE": diag(REMOTE)}
        b0, r0 = msm(BASE), msm(REMOTE)
        t0, ages = time.time(), []
        while time.time() - t0 < 30:
            time.sleep(5)
            try:
                ages.append(((mgw(msm(BASE), 2) or {}).get("age_s"), (mgw(msm(REMOTE), 1) or {}).get("age_s")))
            except (RuntimeError, ValueError):
                pass
        b1, r1 = msm(BASE), msm(REMOTE)
        drb, drr = mg_rx(b1) - mg_rx(b0), mg_rx(r1) - mg_rx(r0)
        ok = drb >= 4 and drr >= 4 and ages and all(a is not None and a <= 12 for p in ages for a in p)
        d1 = {"BASE": diag(BASE), "REMOTE": diag(REMOTE)}
        return ok, {"BASE rx delta": drb, "REMOTE rx delta": drr, "ages [gw2 on BASE, gw1 on REMOTE]": ages,
                    "loss_pct": [(mgw(b1, 2) or {}).get("loss_pct"), (mgw(r1, 1) or {}).get("loss_pct")],
                    "diag before": d0, "diag after": d1}
    check("meshgw B2 announcements between gateways: both hear each other every ~5 s", t)


def mg_b4(case, fault, kind, dhcp_same=False):
    """B4a-c: a fault on REMOTE's announcement raises a conflict on BASE (status and HTTP), which clears
    within 60 s after the fault expires; BASE does not restart."""
    def t():
        up0 = mg_uptime(BASE)
        m0 = msm(BASE)
        d = mdelta(m0)
        r = mcmd(REMOTE, f"fault {fault} 30")
        t0 = time.time()
        m, el = mg_wait(BASE, lambda x: kind in mg_kinds(x), 15, f"conflict {kind}")
        hc = http_mesh(BASE).get("conflict")
        left = max(0.0, 30 - (time.time() - t0))
        m2, el2 = mg_wait(BASE, lambda x: x.get("conflicts") == [] and x.get("conflict") == "", left + 60,
                          "conflicts cleared")
        hc2 = http_mesh(BASE).get("conflict")
        up1 = mg_uptime(BASE)
        dd = d(m2)
        dh = {k: v for k, v in dd.items() if MG_KEYS.get(k, "").startswith("dhcp.") and v}   # REPORT counters move
        ok = bool(hc) and hc2 == "" and up1 >= up0 and (not dhcp_same or not dh)
        return ok, {"fault": r, "raised after s": el, "kinds": sorted(mg_kinds(m)), "conflict": m.get("conflict"),
                    "HTTP conflict": hc, "cleared after s": round(el + el2, 1), "HTTP after": hc2,
                    "BASE uptime": [up0, up1], "DHCP counter deltas": dh}
    check(f"meshgw {case}", t)


MG_SAVE_HALOW = ("mode", "mesh_gw_id", "mesh_prio", "mesh_select", "mesh_failback_s", "mesh_peers", "lan")
MG_TIER_A = ("A0", "A0b", "A1", "A2", "A3", "A3b", "A4a", "A4b", "A5", "A5b", "A6a", "A6b", "A7", "A10", "A10b",
             "A11", "A11b", "A14")
MG_TIER_A_BASE = ("A7b", "A8", "A8b", "console ping")   # tier A legs that need BASE only (A7b: and the phone)
MG_TIER_B = ("B1", "B2", "B4a", "B4b", "B4c", "B3")


def mg_remote_restore(rc):
    """REMOTE's saved keys (its console config rc, passwords registered as secrets) plus the bench Ethernet."""
    for blk, k in (("wifi", "sta_pass"), ("wifi", "ap_pass"), ("halow", "pass")):
        secret((rc.get(blk) or {}).get(k))
    h, w = rc.get("halow") or {}, rc.get("wifi") or {}
    return {"halow": {k: h[k] for k in MG_SAVE_HALOW + ("region", "channel", "bw", "fail_s") if k in h},
            "wifi": {k: w[k] for k in ("mode", "sta_ssid", "sta_pass", "ap_channel") if k in w},
            "wan": {k: rc["wan"][k] for k in ("order", "ifs") if k in (rc.get("wan") or {})},
            "sys": {k: rc["sys"][k] for k in ("dns_proxy", "wan_watchdog_min", "remote_admin") if k in (rc.get("sys") or {})},
            "eth": REMOTE_ETH}


def g_meshgw():
    """Several gateways on one mesh (F3). Run by name only (it reconfigures BASE and REMOTE).
    Tier A: A0/A0b with BASE a classic mesh gateway and REMOTE a mesh point (selection off, then auto);
    then BASE numbered gateway 1 with REMOTE following it: A1, A2, the selection (A3, A3b over HTTP),
    the internet flag (A4a with the pin leg; A4b needs internet through BASE's uplink), a silent and a
    misannouncing gateway kept (A5, A5b), foreign gateway writes and a renew (A6a, A6b), the client
    list (A7), the gateway watchdog ladder (A10; A10b slow), a BASE restart and (slow) a REMOTE restart
    that keep REMOTE's address (A11, A11b), the release (A14, slow), the REPORT nr flag from the phone
    (A7b), the DHCP filter by injection (A8, A8b) and the console ping. Tier B: REMOTE numbered gateway 2 (Wi-Fi client uplink on BASE's AP, or with
    HIL_MESHGW_REMOTE_UPLINK=static on the upstream network with a fixed address): B1, B2,
    B4a-c, the internet flag both ways (B3, needs internet). Both units are read over their consoles; BASE also over HTTP where a case says so. Without
    several-gateway firmware on REMOTE only the BASE-alone legs run (A8, A8b, ping)."""
    if "meshgw" not in sys.argv[1:]:
        record("meshgw group", "SKIP", "run it by name: python tests/hil.py meshgw (it reconfigures BASE)")
        return
    ok, why = mg_support(BASE)
    if not ok:
        record("meshgw group", "SKIP", f"needs Heltec firmware with several-gateway mesh support on BASE ({why})")
        return
    okr, whyr = mg_support(REMOTE)
    before = BASE.serial_export()
    hl0 = before["halow"]
    radio = {k: hl0[k] for k in ("region", "channel", "bw")}
    restore = {"halow": {k: hl0[k] for k in MG_SAVE_HALOW if k in hl0},
               "sys": {"dns_proxy": before["sys"]["dns_proxy"]}}
    rbefore = REMOTE.serial_export() if okr else None
    rchanged = False
    base_host = before["sys"]["hostname"]
    tiers = (os.environ.get("HIL_MESHGW_TIERS") or "ABCD").upper()
    run_a, run_b = "A" in tiers, "B" in tiers
    for t_, cases in (("A", MG_TIER_A + MG_TIER_A_BASE), ("B", MG_TIER_B)):
        if t_ not in tiers:
            for c in cases:
                record(f"meshgw {c}", "SKIP", f"tier {t_} not in HIL_MESHGW_TIERS={tiers}")
    if not okr:
        for c in (MG_TIER_A if run_a else ()) + (MG_TIER_B if run_b else ()):
            record(f"meshgw {c}", "SKIP",
                   f"needs Heltec firmware with caps.mesh_gw_max >= 2 on BASE and REMOTE (REMOTE: {whyr})")
    uplink = (os.environ.get("HIL_MESHGW_REMOTE_UPLINK") or "base-ap").lower()
    static = None
    if okr and run_b:   # preflight, before anything is changed
        why_b = None
        if uplink == "static":
            static, why_b = mg_static_uplink(before)
            if static and cping(BASE, static["ip"], 2) > 0:
                why_b = "static uplink: something already answers at HIL_MESHGW_REMOTE_IP; pick a free address"
                static = None
        elif uplink != "base-ap":
            why_b = f"HIL_MESHGW_REMOTE_UPLINK must be base-ap or static, not {uplink!r}"
        if why_b:
            record("meshgw tier B preflight", "BLOCKED", why_b)
            for c in MG_TIER_B:
                record(f"meshgw {c}", "SKIP", "tier B preflight blocked")
            run_b = False
    if not (run_a or (okr and run_b)):
        return
    online = False
    if okr:   # [inet] legs (A4b, B3): does BASE's uplink reach the internet? (phone on BASE's AP)
        try:
            phone_join_base()
            online = any(base_has_internet().values())
        except Exception as e:  # noqa: BLE001
            record("meshgw internet preflight", "INFO", f"{type(e).__name__}: {e}")
        if not online:
            record("meshgw internet preflight", "INFO", "BASE uplink has no internet: the [inet] legs are BLOCKED")

    def apply_base(patch):
        # without BASE.apply's wait for REMOTE's HaLow link, which is down while the modes differ
        BASE.apply(patch, wait=False)
        time.sleep(16)
        phone_join_base()
        BASE.wait_up(120)
    try:
        if okr:
            rchanged = True
        if okr and run_a:
            try:
                mg_a0(radio, hl0["lan"], hl0["lan"]["ip"], apply_base)
            except Exception as e:  # noqa: BLE001
                record("meshgw A0 setup: BASE classic mesh gateway, REMOTE a mesh point", False, f"{type(e).__name__}: {e}")
        apply_base(gw_patch(1, radio))
        try:
            m, el = mg_wait(BASE, lambda x: x.get("multi") is True and (x.get("dhcp") or {}).get("layout_ok") is True,
                            60, "numbered gateway with a recognised DHCP server")
            record("meshgw setup: BASE is numbered gateway 1, DHCP filter on, server layout recognised", True,
                   {"s": el, "share": m.get("share"), "pool": m.get("pool"), "udp_pcbs": m.get("udp_pcbs")})
        except TimeoutError as e:
            record("meshgw setup: BASE is numbered gateway 1, DHCP filter on, server layout recognised", False, str(e))
            return
        base_mac = BASE.serial_json("status")["halow"]["mac"]
        if okr and run_a:
            try:
                REMOTE.serial("reboot", wait=1)   # setup A: the point's boot starts with DISCOVER
                time.sleep(10)
                remote_link(180)
                mg_a1(base_mac)
                mg_a2(base_mac, base_host)
                mg_a3(online)
                mg_a3b()
                mg_a4a(online)
                if online:
                    mg_a4b()
                else:
                    record("meshgw A4b inet via the real probe", "BLOCKED", "BASE uplink has no internet")
                mg_a5()
                mg_a5b()
                mg_a6a()
                mg_a6b()
                mg_a7(base_host, rbefore["sys"]["hostname"])
                mg_a10()
                mg_a10b()
                mg_a11(base_mac)
                mg_a11b()
                mg_a14()
            except Exception as e:  # noqa: BLE001
                record("meshgw setup A: REMOTE follows numbered gateway 1", False, f"{type(e).__name__}: {e}")
        if run_a:
            mg_a7b()
            mg_a8(BASE)
            mg_a8b(BASE)
            check("meshgw console ping: BASE pings the phone",
                  lambda: (lambda n: (n >= 2, f"recv {n} of 3"))(cping(BASE, PHONE_IP(), 3)))
            check("meshgw console ping: errors are reported",
                  lambda: (lambda r: (r.startswith("ERR n must be 1-10"), r))(BASE.serial_reply("ping 127.0.0.1 11")))
        if okr and run_b:
            try:
                mg_setup_b(radio, before["wifi"], static)
            except Exception as e:  # noqa: BLE001
                record("meshgw setup B: REMOTE is numbered gateway 2 with a Wi-Fi uplink, heard by BASE", False,
                       f"{type(e).__name__}: {e}")
                for c in MG_TIER_B:
                    record(f"meshgw {c}", "SKIP", "setup B failed")
                return
            rst = REMOTE.serial_json("status")
            rem_mac, rem_host = rst["halow"]["mac"], REMOTE.serial_json("config")["sys"]["hostname"]
            mg_b1(base_mac, base_host, rem_mac, rem_host)
            mg_b2()
            mg_b4("B4a id clash: REMOTE announces number 1, BASE reports it and its DHCP counters stay", "id 1", "id",
                  dhcp_same=True)
            mg_b4("B4b address clash: REMOTE announces 192.168.150.1, BASE reports it", "ip 192.168.150.1", "ip")
            mg_b4("B4c pool overlap: REMOTE announces .110-.130, BASE reports it", "slice 110 130", "slice")
            mg_b3(online)
    finally:
        for R in ((BASE, REMOTE) if okr else (BASE,)):
            for cmd in ("mesh fault none", "uplink fault wifi none", "mesh use auto", "mesh set failback cfg"):
                try:
                    R.serial_reply(cmd)
                except Exception:  # noqa: BLE001
                    pass
        try:
            if rchanged:
                REMOTE.serial_apply(mg_remote_restore(rbefore), wait=5)
            apply_base(restore)
            remote_link(180)
        except Exception as e:  # noqa: BLE001
            record("meshgw teardown: BASE and REMOTE restored, REMOTE linked", False, f"{type(e).__name__}: {e}")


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
    # both default probe hosts: T1 counts every probe, and a host BASE's upstream does not
    # answer caps the share at 2/3 although both uplinks stay healthy
    hosts_ok = base_has_internet()
    online = any(hosts_ok.values())
    if not online:
        record("multiwan", "BLOCKED", "BASE uplink has no internet: reduced subset (T0, T2, T2b, T12, T13), internet probe off")
    sb = BASE.status()
    base_ch, base_ssid = sb["wifi"].get("ap_channel", 6), sb["wifi"].get("ap_ssid", "HaLowRouter-DDC4")
    # one-uplink unit: the web route exists but refuses (checked now, while the BASE relay works)
    check("multiwan T12 BASE (one uplink): POST /api/uplink/use -> 409",
          lambda: (lambda r: (r.status_code == 409, f"{r.status_code} {r.text[:100]}"))(BASE.post("/api/uplink/use?iface=wifi")))

    setup = mw_remote_setup(base_ch, base_ssid, online)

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
            bl = BASE.serial_export() if online else {}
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
            REMOTE.serial_apply(mw_remote_restore(), wait=25)
        except Exception as e:  # noqa: BLE001
            record("multiwan teardown: REMOTE back to one uplink", False, f"{type(e).__name__}: {e}")
        adb(f"cmd wifi forget-network $(cmd wifi list-networks | grep {REMOTE_AP} | head -1 | awk '{{print $1}}')")
        phone_join_base(150)
        remote_link(180)


# ---------------------------------------------------------------------------
# several BASEs for one HaLow client (group "multibase": the BASE selector)
# ---------------------------------------------------------------------------
# Phoneless. Units are reached over their consoles, plus HTTP on a local LAN only: the XIAO's USB
# LAN, and REMOTE's W5100 LAN (HIL_ETH=w5100) with the source address bound. BASE units are changed
# over serial only. Cases assert counters, deltas and status fields, never log text, and every
# timing goes into results.jsonl through record(). Passwords from `config` snapshots stay in memory:
# redact() scrubs them, and record() applies it to everything it prints or stores.

MB_GHOST = os.environ.get("HIL_MB_GHOST", "02:11:22:33:44:55").strip().upper()
MB_BLACKHOLE = "02:48:4C:52:42:48"   # BS_BLACKHOLE: where a `link` test fault pins the driver
MB_ZERO = "00:00:00:00:00:00"
MB_EMPTY4 = ["", "", "", ""]
MB_FW_MIN = (1, 3, 0)
MB_SLACK = 3         # s: one console status sample takes ~1 s, plus the poll period
MB_DRV_GRACE = 4     # s: the driver pin follows within 3 s; uptime and pin_at_s are whole seconds
MB_RAM_FILE = os.path.join(HERE, "ram_baseline.json")
MB_KEYS_FILE = os.path.join(HERE, "halow_base_keys.json")
MB_TIERS = ("baseline", "e0", "e0c", "f", "two", "h", "xiao_flash")
# the selector's default timings (BS_* in basesel.h); a status `k` block overrides them (MbCtx.take_k)
MB_K = {"pin_s": 50, "pin_boot_s": 60, "bl_short_s": 120, "bl_gw_s": 300, "bl_max_s": 1800, "fresh_s": 120,
        "scan_s": 25, "scan_tries": 2, "scan_dwell_ms": 60, "fb_hold_s": 60, "fb_confirm_s": 60,
        "fb_period_s": 300, "reassoc_every_s": 600, "flap_n": 6, "flap_win_s": 600, "flap_pause_s": 300,
        "stuck_reboot_s": 600, "arm_max_s": 70, "guard_clear_s": 600, "rtc_good_s": 60, "dwell_max_s": 300}
SCAN_DONE = ("ok", "terminated", "failed")
MB_SEL_COUNTERS = ("moves", "failovers", "failbacks", "manual_moves", "pin_fails", "retarget_fails", "repins",
                   "reassocs", "no_cand", "cycles", "cycle_pins", "scans", "scan_fails", "scan_busy", "recovered",
                   "paused", "queue_drops")


def _mb_counter(k):
    return lambda s: bs(s).get(k) or 0


# the selector's counters (halow.base) plus the watchdog's, the uplink switches and the DNS flushes,
# compared as deltas
MB_COUNTERS = {k: _mb_counter(k) for k in MB_SEL_COUNTERS}
MB_COUNTERS.update({
    "wd_reassocs": lambda s: ((s.get("halow") or {}).get("wd") or {}).get("reassocs") or 0,
    "switches": lambda s: (s.get("wan") or {}).get("switches") or 0,
    "dns_flushes": lambda s: (s.get("routing") or {}).get("dns_flushes") or 0,
})


class MbSkip(Exception):
    """The case or tier cannot run on this bench or firmware (recorded SKIP)."""


class MbBlocked(Exception):
    """The case needs something this bench run lacks (recorded BLOCKED)."""


def mb_config(U):
    """U's running config over its console, with the Wi-Fi and HaLow passwords in clear (`config export`);
    they are registered with secret() and this copy is never recorded unredacted."""
    c = U.serial_export()
    for blk, k in (("wifi", "sta_pass"), ("wifi", "ap_pass"), ("halow", "pass")):
        secret((c.get(blk) or {}).get(k))
    return c


def mb_factory_halow_creds():
    """The factory HaLow SSID and password (HALOW_DEFAULT_SSID / HALOW_DEFAULT_PASS in config.h), read
    from the firmware source so that no password is written in this file; (None, None) when not found."""
    try:
        with open(os.path.join(HERE, "..", "HaLowRouter", "config.h"), encoding="utf-8") as f:
            t = f.read()
    except OSError:
        return None, None
    m1 = re.search(r'#define\s+HALOW_DEFAULT_SSID\s+"([^"]*)"', t)
    m2 = re.search(r'#define\s+HALOW_DEFAULT_PASS\s+"([^"]*)"', t)
    if not (m1 and m2):
        return None, None
    return m1.group(1), secret(m2.group(1))


# --- units: console always, HTTP only on a local LAN
class _SrcAdapter(requests.adapters.HTTPAdapter):
    """Bind outgoing connections to one local address: several PC adapters can sit on 169.254/16,
    and the OS may pick the wrong one for REMOTE's W5100 LAN."""

    def __init__(self, src, **kw):
        self._src = src
        super().__init__(**kw)

    def init_poolmanager(self, *a, **kw):
        kw["source_address"] = (self._src, 0)
        return super().init_poolmanager(*a, **kw)


def eth_src(ip="169.254.1.1"):
    """The PC's address on the adapter cabled to REMOTE's W5100: HIL_ETH_SRC, else the only local
    169.254 address, else the first local 169.254 address that gets an answer from ip, else the
    OS's choice."""
    if os.environ.get("HIL_ETH_SRC"):
        return os.environ["HIL_ETH_SRC"]
    cands = []
    try:
        for *_, sa in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            if sa[0].startswith("169.254.") and sa[0] not in cands:
                cands.append(sa[0])
    except OSError:
        pass
    if len(cands) == 1:
        return cands[0]
    for c in cands:
        try:
            s = requests.Session()
            s.mount("http://", _SrcAdapter(c))
            s.get(f"http://{ip}/api/status", auth=AUTH, headers=XRW, timeout=4)
            return c
        except requests.RequestException:
            pass
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        u.connect((ip, 9))
        return u.getsockname()[0]
    finally:
        u.close()


class MbUnit(Router):
    """A unit of the multibase group: its console always; HTTP only on a local LAN (url), never
    through the phone relays. http_status: read status over HTTP instead of the console."""

    def __init__(self, name, com, url=None, src=None, http_status=False):
        super().__init__(name, com, 0, "")
        self.http, self.http_status = None, False
        if url:
            self.url = url.rstrip("/")
            self.http = requests.Session()
            if src:
                self.http.mount("http://", _SrcAdapter(src))
            self.http_status = http_status

    def get(self, path, auth=True, timeout=20, csrf=True, **kw):
        if self.http is None:
            raise MbBlocked(f"{self.name}: no HTTP path to this unit on this bench run")
        h = dict(XRW) if csrf else {}
        h.update(kw.pop("headers", {}))
        return self.http.get(self.url + path, auth=self.auth if auth else None, timeout=timeout, headers=h, **kw)

    def post(self, path, data=b"", csrf=True, auth=True, timeout=30, **kw):
        if self.http is None:
            raise MbBlocked(f"{self.name}: no HTTP path to this unit on this bench run")
        h = dict(XRW) if csrf else {}
        h.update(kw.pop("headers", {}))
        return self.http.post(self.url + path, data=data, headers=h, auth=self.auth if auth else None,
                              timeout=timeout, **kw)

    def apply(self, *a, **kw):
        raise RuntimeError("multibase is phoneless: change units with mb_apply (console)")

    def wait_up(self, timeout=90, cond=None):
        return wait_u(self, cond or (lambda s: True), timeout, "status")[0]

    def st(self):
        """One status sample: HTTP when that is this unit's status path, else the console."""
        if self.http_status:
            return self.get("/api/status", timeout=10).json()
        return self.serial_json("status", fast=True)


# --- status fields
def bs(st):
    """The status `halow.base` block ({} when there is none)."""
    return ((st or {}).get("halow") or {}).get("base") or {}


def mac(v):
    return (v or "").strip().upper()


def probe_of(st):
    return bs(st).get("probe") or {}


def wd_of(st):
    return ((st or {}).get("halow") or {}).get("wd") or {}


def crash_guard(st):
    return bs(st).get("crash_guard") or {}


def lr_cause(st):
    return (((st or {}).get("sys") or {}).get("last_restart") or {}).get("cause")


def on_base(st, bssid=None, healthy=False):
    """state on_base (on bssid; with health ok)."""
    b = bs(st)
    return b.get("state") == "on_base" and (bssid is None or mac(b.get("bssid")) == mac(bssid)) \
        and (not healthy or b.get("health") == "ok")


def cand(st, bssid):
    """The cands[] entry of bssid ({} when it is not a candidate)."""
    return next((c for c in bs(st).get("cands") or [] if mac(c.get("bssid")) == mac(bssid)), {})


def _wild(b):
    return mac(b) in ("ALL", "*", "FF:FF:FF:FF:FF:FF")


def fault_on(st, bssid, mode=None):
    """The active faults[] entry that applies to bssid (its own or the `all` one), {} if none."""
    for f in bs(st).get("faults") or []:
        if (mac(f.get("bssid")) == mac(bssid) or _wild(f.get("bssid"))) and (mode is None or f.get("mode") == mode):
            return f
    return {}


def physical(st, pin):
    """Where the driver must be pinned for pin: BLACKHOLE while pin has a `link` test fault (its own or
    `all`), else pin itself."""
    return MB_BLACKHOLE if fault_on(st, pin, "link") else mac(pin)


def last_fail_new(st, lf0, kind):
    """A last_fail of this kind newer than lf0 (the one read before the injection)."""
    lf = bs(st).get("last_fail") or {}
    return lf.get("kind") == kind and lf.get("at_s") != (lf0 or {}).get("at_s")


def scan_gen(st):
    return (bs(st).get("last_scan") or {}).get("gen") or 0


def scan_done(st, g0):
    """A selector-visible scan newer than gen g0 has ended (Morse assigns the gen in its task)."""
    ls = bs(st).get("last_scan") or {}
    return (ls.get("gen") or 0) > g0 and ls.get("state") in SCAN_DONE


def fwv(s):
    m = re.match(r"(\d+)\.(\d+)\.(\d+)", str(s or ""))
    return tuple(int(x) for x in m.groups()) if m else (0, 0, 0)


def mb_brief(st):
    """A one-line summary of a status for failure details."""
    if not st:
        return "no status"
    b, up = bs(st), (st.get("sys") or {}).get("uptime")
    if not b:
        return f"uptime {up} s, no halow.base, connected {(st.get('halow') or {}).get('connected')}"
    return (f"uptime {up} s, {b.get('state')}" + (f" ({b.get('paused_by')})" if b.get("paused_by") else "")
            + f", bssid {b.get('bssid')}, pin {b.get('pin')}, drv_pin {b.get('drv_pin')}, health {b.get('health')},"
            f" bad_s {b.get('bad_s')}, manual {b.get('manual')}")


def mb_nz(d):
    """The non-zero entries of a counter delta."""
    return {k: v for k, v in d.items() if v}


def mb_merge(a, b):
    """a deep-merged with b (b wins); neither is changed."""
    out = dict(a)
    for k, v in b.items():
        out[k] = mb_merge(out[k], v) if isinstance(v, dict) and isinstance(out.get(k), dict) else v
    return out


# --- polling: F2's _poll / watch / delta with a status source per unit
def poll_u(U, cond, timeout, inv=None, bad=None, period=0.5):
    """Sample U until cond(status) holds; returns (last status, seconds, cond met)."""
    if bad is None:
        bad = getattr(inv, "bad", None)
    return _poll(cond, timeout, inv, bad, period, src=U.st)


def wait_u(U, cond, timeout, what, inv=None, bad=None, period=0.5):
    """poll_u that must succeed; returns (status, seconds)."""
    st, el, ok = poll_u(U, cond, timeout, inv, bad, period)
    if not ok:
        raise TimeoutError(f"{U.name}: {what} not seen within {timeout:.0f} s; last: {mb_brief(st)}")
    return st, el


def watch_u(U, secs, inv=None, bad=None, period=0.5):
    """Sample U for secs s; returns the last status."""
    if bad is None:
        bad = getattr(inv, "bad", None)
    return watch(secs, inv, bad, period, src=U.st)


def delta_u(U, st=None):
    """MB_COUNTERS deltas from st (or a fresh sample of U)."""
    return delta(st, src=U.st, counters=MB_COUNTERS)


def mb_wait_uptime(U, target, inv=None, bad=None):
    """Sample U until its uptime reaches target s (a fault's expiry, on the unit's clock); returns the
    last status (after a restart the target is never reached: inv records the restart)."""
    try:
        st = U.st()
    except Exception:  # noqa: BLE001 (one lost sample: poll below)
        st = None
    left = target - st["sys"]["uptime"] if st else 30
    if left > 0:
        st = poll_u(U, lambda s: s["sys"]["uptime"] >= target, left + 15, inv, bad)[0] or st
    return st


def inv_mb(reboot_ok=False):
    """The selector's invariant, one per episode: uptime never goes back (unless reboot_ok); outside
    off and crash-guard paused, pin and drv_pin are never all-zero, and drv_pin == physical(pin) once
    MB_DRV_GRACE s have passed since the later of pin_at_s and the last change of faults[] (held
    exempt, and the release counts as a fault change: a fault set while held applies then); the HaLow
    memory guard drops no frame."""
    m = {"up": -1, "faults": None, "f_up": 0, "state": None, "mg": None}

    def inv(s):
        why = []
        up = s["sys"]["uptime"]
        if up < m["up"]:
            if not reboot_ok:
                why.append(f"rebooted (uptime {m['up']} -> {up} s)")
            m["faults"], m["state"], m["mg"] = None, None, None
        m["up"] = up
        # mem.halow_guard_active only says the guard's wraps are linked and have run (true on every
        # working unit); the guard steps in when its low-memory drop counters move
        mem = s.get("mem") or {}
        mg = tuple(mem.get(k) or 0 for k in ("halow_tx_dropped_lowmem", "halow_rx_dropped_lowmem"))
        if m["mg"] is not None and mg != m["mg"]:
            why.append(f"memory guard dropped HaLow frames (tx/rx {m['mg']} -> {mg})")
        m["mg"] = mg
        b = bs(s)
        if not b:
            return ", ".join(why)
        state = b.get("state")
        flist = b.get("faults") or []
        f = sorted((mac(x.get("bssid")), str(x.get("mode"))) for x in flist)
        if m["faults"] is None:      # first sample of the episode (or of a boot): the latest fault set
            m["f_up"] = max([x.get("set_s") or 0 for x in flist] or [0])
        elif f != m["faults"]:       # a set, expiry or removal seen now (removals carry no time)
            m["f_up"] = up
        m["faults"] = f
        if m["state"] == "held" and state != "held":   # a fault set while held applies at the release
            m["f_up"] = up
        m["state"] = state
        if state == "off" or (state == "paused" and b.get("paused_by") == "crash_guard"):
            return ", ".join(why)
        pin, drv = mac(b.get("pin")), mac(b.get("drv_pin"))
        if pin in ("", MB_ZERO):
            why.append("pin all-zero")
        if drv in ("", MB_ZERO):
            why.append("drv_pin all-zero")
        since = up - max(b.get("pin_at_s") or 0, m["f_up"])
        if state != "held" and since >= MB_DRV_GRACE and pin not in ("", MB_ZERO) and drv != physical(s, pin):
            why.append(f"drv_pin {drv} != physical(pin {pin}) = {physical(s, pin)}, {since} s after the last pin/fault change")
        return ", ".join(why)
    return inv


class Track:
    """An inv for poll_u / watch_u that also collects what one episode showed: the states and pins
    in order, every scan by gen, and inv_mb's violations (in .bad)."""

    def __init__(self, inv=None, extra=None):
        self.inv = inv_mb() if inv is None else inv
        self.extra = extra
        self.bad, self.states, self.pins, self.scans = [], [], [], {}
        self.first, self.last, self.disassoc = {}, None, False

    def __call__(self, s):
        try:
            b = bs(s)
            state, pin = b.get("state"), mac(b.get("pin"))
            if not self.states or self.states[-1] != state:
                self.states.append(state)
            self.first.setdefault(state, s["sys"]["uptime"])
            if pin and (not self.pins or self.pins[-1] != pin):
                self.pins.append(pin)
            ls = b.get("last_scan") or {}
            if ls.get("gen") is not None:
                self.scans[ls["gen"]] = dict(ls)
            if not (s.get("halow") or {}).get("connected"):
                self.disassoc = True
            self.last = s
            why = [w for w in (self.inv(s) if self.inv else "", self.extra(s) if self.extra else "") if w]
            return ", ".join(why)
        except Exception as e:  # noqa: BLE001 (an unexpected status shape is a finding, not a crash)
            return f"bad status sample ({type(e).__name__}: {e})"


# --- console commands
def bcmd(U, args):
    """`halow base <args>` that must answer OK; returns the reply line."""
    r = U.serial_reply("halow base " + args)
    if not r.startswith("OK"):
        raise RuntimeError(f"{U.name} `halow base {args}`: {r or 'no reply'}")
    return r


def bswitch(U, to):
    """`halow base switch <to>`: the reply line (OK {json} or ERR <text>)."""
    return U.serial_reply(f"halow base switch {to}")


def bfault(U, target, mode, secs=None):
    """A BASE-scoped test fault (RAM only). Not fault(): that one is per uplink and follows the station
    to every BASE."""
    return bcmd(U, f"fault {target} {mode}" + (f" {secs}" if secs else ""))


def bclear(U, everything=True):
    """`halow base clear all` (blacklist, strikes, faults, flap ring, seen memory, RTC last-good,
    crash count) or `clear` (blacklist and strikes)."""
    return bcmd(U, "clear all" if everything else "clear")


def bscan(U):
    """`halow base scan`: the reply line (OK {"started":true} or ERR busy: ...)."""
    return U.serial_reply("halow base scan")


def ok_json(r):
    """The JSON object in a console reply line ({} when there is none)."""
    try:
        j = json.loads(r[r.index("{"):])
    except ValueError:
        return {}
    return j if isinstance(j, dict) else {}


def jerr(r):
    """The `error` of an HTTP error reply (sendErr sends {"ok":false,"error":..}), else its text."""
    try:
        return r.json().get("error", "") or ""
    except ValueError:
        return r.text[:200]


def base_probe(U):
    """What `halow base` says on U: "none" (ERR unknown command: no BASE selector in this firmware),
    "unlisted" (built in, no BASEs listed), "ok" (a {"base": ..} line) or "?" (no usable answer)."""
    def done(b):
        return _has_json_line(b) or re.search(rb"(?m)^(OK|ERR)\b.*\n", b) is not None
    for _ in range(2):   # the console can drop a reply; this command is read-only
        try:
            out = U.serial("halow base", wait=2.5, until=done)
        except Exception:  # noqa: BLE001
            continue
        if re.search(r"(?m)^ERR unknown command", out):
            return "none"
        if re.search(r"(?m)^ERR no BASEs are listed", out):
            return "unlisted"
        if any(ln.strip().startswith("{") and ln.strip().endswith("}") and '"base"' in ln for ln in out.splitlines()):
            return "ok"
    return "?"


def mb_selector(U, st):
    """Whether U's firmware has the BASE selector: caps.halow_bases 4 in its status st and a known
    `halow base` command (a build part way there has the caps key alone). Returns (True / False, or
    None when only a console that gave no usable reply stands in the way; what U said)."""
    n = ((st.get("sys") or {}).get("caps") or {}).get("halow_bases")
    p = base_probe(U)
    said = {"none": "ERR unknown command", "unlisted": "ERR no BASEs are listed", "ok": "a status line",
            "?": "no usable reply"}[p]
    said = f"caps.halow_bases {'absent' if n is None else n}, `halow base`: {said}"
    if n != 4:
        return False, said
    return (None if p == "?" else p != "none"), said


def mb_scan(U, timeout=45, inv=None, bad=None):
    """An informational selector scan (`halow base scan`) waited to its end. Returns (last_scan of the
    new gen, or None when it did not start or end, the reply line)."""
    g0 = scan_gen(U.st())
    r = bscan(U)
    if not r.startswith("OK"):
        return None, r
    st, _, ok = poll_u(U, lambda s: scan_done(s, g0), timeout, inv, bad)
    return (bs(st).get("last_scan") if ok else None), r


def config_check(U, patch):
    """`config check {json}`: parsed and validated exactly as `config set`, never saved. The reply line
    ("OK valid", "ERR <msg>", or "ERR unknown command ..." on older firmware).
    A reply later than the read window would be taken as the NEXT case's reply (the console keeps
    it until the port opens again): read longer, and after no reply drain the late line and ask
    again (safe: config check never saves)."""
    cmd = "config check " + json.dumps(patch)
    r = U.serial_reply(cmd, wait=6)
    if not r:
        U.serial("", wait=3)   # collect (and drop) the late reply
        r = U.serial_reply(cmd, wait=8)
    return r


def check_case(U, patch, needle):
    """One validate case through `config check`; needle None means it must be accepted."""
    r = config_check(U, patch)
    if needle is None:
        return r.startswith("OK"), r
    return r.startswith("ERR") and needle.lower() in r.lower(), r


# --- restarts
def mb_after_reboot(U, st0, t0, timeout=150, cond=None, what="back after its restart"):
    """Wait for U's status from a boot that started after host time t0 (st0: a status read before the
    restart was triggered, or None), then until cond(status) holds. Returns (status, seconds).
    Counts the restart in U.expected_restarts first and records the new boot in U.expected_boot
    ((uptime, host time after the read)): MbCtx.run's restart guard re-baselines on it."""
    U.expected_restarts = getattr(U, "expected_restarts", 0) + 1
    U.expected_boot = None
    u0 = ((st0 or {}).get("sys") or {}).get("uptime")
    seen = [u0 is None]

    def newboot(s):
        up, el = s["sys"]["uptime"], time.time() - t0
        if up < u0 or up + 8 < u0 + el:   # it went back, or fell behind the wall clock: it restarted
            return True
        lr = s["sys"].get("last_restart") or {}
        return lr.get("uptime_s") is not None and u0 <= lr["uptime_s"] <= u0 + el + 2 and up <= el + 2

    def c(s):
        if not seen[0]:
            seen[0] = newboot(s)
        return seen[0] and (cond is None or cond(s))
    st, el = wait_u(U, c, timeout, what)
    U.expected_boot = (st["sys"]["uptime"], time.time())
    return st, el


def mb_pre_restart(U, need=20):
    """U's status right before a restart, once its uptime is at least need s: a restart is then seen as
    the uptime falling behind the wall clock even when the firmware leaves no last_restart record (a
    PANIC, `selcrash sw`). None when U does not answer."""
    try:
        st = U.st()
    except Exception:  # noqa: BLE001
        return None
    if st["sys"]["uptime"] < need:
        st = poll_u(U, lambda s: s["sys"]["uptime"] >= need, need + 15)[0] or st
    return st


def mb_apply(U, patch, timeout=150, cond=None, what=None):
    """`config set` over U's console (it saves and reboots), then wait for the new boot (and cond)."""
    st0 = mb_pre_restart(U)
    t0 = time.time()
    what = what or f"back after `config set` ({', '.join(patch)})"
    try:
        U.serial_apply(patch, wait=1)
    except RuntimeError as e:
        if not str(e).rstrip().endswith("failed:"):
            raise   # an ERR reply: the patch was refused
        # No reply at all. On a native-USB console (the XIAO) the "OK saved" line can be lost when
        # the unit restarts at once, or the command itself was lost: a restart within 30 s says the
        # patch was taken; without one, send it once more.
        try:
            mb_after_reboot(U, st0, t0, 30, None, what)
            print(f"  [{U.name}] `config set`: no reply, but the unit restarted (reply lost)")
        except TimeoutError:
            print(f"  [{U.name}] `config set`: no reply and no restart in 30 s: sent again")
            st0, t0 = mb_pre_restart(U), time.time()
            U.serial_apply(patch, wait=1)
    return mb_after_reboot(U, st0, t0, timeout, cond, what)


def mb_reboot(U, timeout=150, cond=None, what="back after `reboot`"):
    """Console `reboot` (no reply line; a USB console vanishes), then wait for the new boot."""
    st0 = mb_pre_restart(U)
    t0 = time.time()
    try:
        U.serial("reboot", wait=0.5)
    except Exception:  # noqa: BLE001
        pass
    return mb_after_reboot(U, st0, t0, timeout, cond, what)


def mb_crash(U, sw=False, timeout=150, cond=None):
    """`halowtest selcrash [sw]`: abort() (PANIC) or a record-less esp_restart() with a selector action
    armed, as the crash guard counts them. Returns (reply line, status after the restart)."""
    st0 = mb_pre_restart(U)
    t0 = time.time()
    cmd = "halowtest selcrash" + (" sw" if sw else "")
    try:
        r = U.serial_reply(cmd, wait=3)
    except Exception:  # noqa: BLE001
        r = ""
    if r.startswith("ERR"):
        raise RuntimeError(f"`{cmd}`: {r}")
    return r, mb_after_reboot(U, st0, t0, timeout, cond, f"back after `{cmd}`")[0]


def wait_on_base_for(U, bssid, secs, timeout=300, inv=None, bad=None):
    """Wait until U has been on_base on bssid with health ok for secs s in a row (host-observed)."""
    since = [None]

    def c(s):
        if on_base(s, bssid, healthy=True):
            if since[0] is None:
                since[0] = s["sys"]["uptime"]
            return s["sys"]["uptime"] - since[0] >= secs
        since[0] = None
        return False
    return wait_u(U, c, timeout, f"{secs} s on_base on {bssid or 'a BASE'}", inv, bad)


# --- preflights: before any config change, so a unit on the wrong image is left as it is
def mb_preflight(U, board, backend, image, http=False, selector=True):
    """Board and backend, then (selector) the BASE selector (caps.halow_bases 4 and `halow base`) and
    fw >= 1.3.0, then (http) /api/status over the unit's LAN. Raises MbSkip naming the image to flash.
    Returns the console status."""
    try:
        st = U.serial_json("status")
    except Exception as e:  # noqa: BLE001
        raise MbSkip(f"{U.name} ({U.com}) console: {type(e).__name__}: {e}")
    sy = st.get("sys") or {}
    want = f"{U.com} must run the F1 {image} build" if selector else f"{U.com} must be an {image} unit"
    if (sy.get("board"), sy.get("halow_backend")) != (board, backend):
        raise MbSkip(f"{want} (it runs {sy.get('board')}/{sy.get('halow_backend')} {sy.get('fw')})")
    if selector:
        has, said = mb_selector(U, st)
        if has is None:
            raise MbSkip(f"{U.com}: no usable reply to `halow base` ({said})")
        if not has:
            raise MbSkip(f"{want}: no BASE selector in this firmware ({said})")
        if fwv(sy.get("fw")) < MB_FW_MIN:
            raise MbSkip(f"{want} (fw {sy.get('fw')})")
    if http:
        try:
            U.get("/api/status", timeout=8).json()
        except Exception as e:  # noqa: BLE001
            raise MbSkip(f"{U.name}: {U.url}/api/status does not answer ({type(e).__name__})")
    return st


def mb_base_ap(U):
    """U must be a HaLow AP (a BASE) with a BSSID: (that BSSID, U's console status)."""
    st = U.serial_json("status")
    h = st.get("halow") or {}
    b = mac(h.get("bssid"))
    if h.get("mode") != "ap" or b in ("", MB_ZERO):
        raise MbSkip(f"{U.name} ({U.com}) must be a HaLow AP (BASE) with a BSSID (mode {h.get('mode')}, bssid {h.get('bssid')})")
    return b, st


# --- the status key fixture: every halow.base path the web UI reads (also checked by the mock and the
# parity script)
def mb_key_paths():
    """The paths of halow_base_keys.json: a JSON list of "state", "crash_guard.tripped",
    "cands[].seen" style strings (or {"paths": [...]}); None while the file does not exist."""
    try:
        with open(MB_KEYS_FILE, encoding="utf-8") as f:
            j = json.load(f)
    except FileNotFoundError:
        return None
    return list(j.get("paths", []) if isinstance(j, dict) else j)


def _mb_path(b, path):
    """True / False: the path exists in b; None: an empty array on the way hides it."""
    objs = [b]
    for part in path.split("."):
        arr = part.endswith("[]")
        key = part[:-2] if arr else part
        nxt = []
        for o in objs:
            if not isinstance(o, dict) or key not in o:
                return False
            v = o[key]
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


def mb_keys_check(ctx, cid, st):
    paths = mb_key_paths()
    if paths is None:
        ctx.rec(cid, "status has every halow_base_keys.json path", "SKIP", "tests/halow_base_keys.json does not exist yet")
        return
    res = {p: _mb_path(bs(st), p) for p in paths}
    miss = [p for p, v in res.items() if v is False]
    ctx.rec(cid, "status has every halow_base_keys.json path", not miss,
            {"paths": len(paths), "missing": miss, "unverified (empty arrays)": [p for p, v in res.items() if v is None]})


def mb_default_creds_check(ctx, cid, st, bases_only=False):
    """default_creds == ((the HaLow SSID or password of the network, as A's console config has them,
    is the factory one) and not bases_only)."""
    ssid, pw = ctx.halow_creds
    dss, dpw = ctx.def_creds
    got = bs(st).get("default_creds")
    if dss is None:
        ctx.rec(cid, "default_creds", "INFO", f"{got} (HALOW_DEFAULT_SSID / _PASS not found in config.h: expectation not computed)")
        return
    want = (ssid == dss or pw == dpw) and not bases_only
    ctx.rec(cid, "default_creds = (factory HaLow SSID or password) and not bases_only", got is want,
            {"default_creds": got, "factory ssid": ssid == dss, "factory password": pw == dpw, "bases_only": bases_only})


# --- RAM baseline and gate
def mb_ram_load():
    try:
        with open(MB_RAM_FILE, encoding="utf-8") as f:
            return json.load(f)
    except (FileNotFoundError, ValueError):
        return {}


def mb_ram_save(key, entry):
    j = mb_ram_load()
    j[key] = entry
    tmp = MB_RAM_FILE + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(j, f, indent=1, sort_keys=True)
    os.replace(tmp, MB_RAM_FILE)


def mb_ram_read(U, ready, at=120, tol=10):
    """Restart U unless its uptime is still below at - tol, then read the first status with uptime
    >= at - tol and ready(status). Returns (status, "") or (None, why) when that took past at + tol."""
    st = U.st()
    if st["sys"]["uptime"] > at - tol - 5:
        st = mb_reboot(U, 150)[0]
    time.sleep(max(0, at - tol - 8 - st["sys"]["uptime"]))
    st, _, ok = poll_u(U, lambda s: s["sys"]["uptime"] >= at - tol and ready(s), 2 * tol + 30, period=1)
    if not ok or st["sys"]["uptime"] > at + tol:
        return None, f"not ready at uptime {at} +/- {tol} s (last: {mb_brief(st)})"
    return st, ""


def ram_gate(ctx, cid, U, key, ready):
    """int_free >= base - 1024, int_min >= base - 1536, int_largest >= base - 2048 at uptime 120 +/- 10 s;
    a missing baseline is SKIP, never PASS."""
    what = f"RAM gate vs {key}"
    base = mb_ram_load().get(key)
    if not base:
        ctx.rec(cid, what, "SKIP", f"no {key} entry in tests/ram_baseline.json (HIL_MB_TIER=baseline records it on the "
                                   "image before the BASE selector)")
        return
    st, why = mb_ram_read(U, ready)
    if st is None:
        ctx.rec(cid, what, False, why)
        return
    m = st.get("mem") or {}
    lim = {"int_free": 1024, "int_min": 1536, "int_largest": 2048}
    got = {k: m.get(k) for k in lim}
    low = {k: {"now": got[k], "floor": base[k] - lim[k]} for k in lim if got[k] is None or got[k] < base[k] - lim[k]}
    if fwv(base.get("fw") or "0") < MB_FW_MIN:
        # recorded on an image older than the Gate 0 (F2, 1.3.0) one: that baseline also holds F2's own
        # cost, so it gates nothing about the selector (spec: the baseline is the Gate 0 image)
        ctx.rec(cid, what + f" (baseline fw {base.get('fw')} predates the Gate 0 image: reading only)", "SKIP",
                {"now": got, "baseline": {k: base.get(k) for k in lim}, "would be below": low,
                 "uptime": st["sys"]["uptime"]})
        return
    ctx.rec(cid, what + " (int_free -1024, int_min -1536, int_largest -2048)", not low,
            {"now": got, "baseline": {k: base.get(k) for k in lim}, "baseline fw": base.get("fw"),
             "uptime": st["sys"]["uptime"], "below": low})


class mb_no_phone:
    """Within it the phone helpers raise instead of driving adb, so a shared function that a tier
    calls (g_usb's Router.wait_up retry, say) never touches a phone during this phoneless group. The
    names are every helper that runs adb itself; the others go through them."""
    NAMES = ("phone_join_base", "relay", "adb", "adb_push_bytes", "bg_ping", "remote_link", "phone_on_remote")

    def __enter__(self):
        g = globals()
        self.saved = {n: g[n] for n in self.NAMES if n in g}

        def refuse(*a, **kw):
            raise RuntimeError("the multibase group is phoneless: no adb / phone relay")
        for n in self.saved:
            g[n] = refuse
        return self

    def __exit__(self, *exc):
        globals().update(self.saved)
        return False


# --- one tier run
MB_RESTART_GUARD = {"e0", "f", "two", "h"}   # tiers whose cases MbCtx.run checks for an unexpected R restart


class MbCtx:
    """One tier run: its units, in-memory config snapshots (never recorded raw), and what the cases
    gather for the P0 INFO lines."""

    def __init__(self, tier, pfx=""):
        self.tier, self.pfx = tier, pfx
        self.slow = os.environ.get("HIL_MB_SLOW") == "1"
        self.snap, self.info, self.changed = {}, {}, set()
        self.k = dict(MB_K)
        self.fail_s, self.probe_s = 20, 5
        self.morse = False
        self.R = self.A = self.B = None
        self.a_bssid = self.b_bssid = ""
        self.halow_creds, self.def_creds = (None, None), (None, None)
        self.unit_of, self.online, self.b_up = {}, {"A": False, "B": False}, False
        self.r_name, self.r_mac, self.ram0 = "", "", {}

    def name(self, cid, what):
        return f"multibase {self.tier} {cid} {what}"

    def rec(self, cid, what, ok, detail=""):
        record(self.name(cid, what), ok, detail)

    def run(self, cid, what, fn):
        """One case: fn() records its own checks; an exception ends the case and is recorded.
        Restart guard (tiers in MB_RESTART_GUARD): R's uptime is read before and after the case, and a
        restart in between (uptime went back, or fell behind the wall clock) is a FAIL 'R restarted
        during the case'. A case that restarts R itself does so through mb_after_reboot (mb_apply,
        mb_reboot, mb_crash, E7's reboot, S1's stuck reboot), which counts it in R.expected_restarts and
        records the new boot in R.expected_boot: when that count moved during the case the guard
        re-baselines on R.expected_boot and keeps checking (it says nothing only when that is missing).
        Timing is conservative: the elapsed time is the second read's start minus the baseline read's
        end, so a slow read never shows up as missing uptime."""
        print(f"--- multibase {self.tier} {cid} {what}", flush=True)
        g0 = self._guard_sample()
        try:
            fn()
        except MbBlocked as e:
            self.rec(cid, what, "BLOCKED", str(e))
        except MbSkip as e:
            self.rec(cid, what, "SKIP", str(e))
        except Exception as e:  # noqa: BLE001
            self.rec(cid, what, False, f"{type(e).__name__}: {e}")
        self._restart_guard(cid, g0)

    def _guard_sample(self):
        """(R's status, host time before the read, host time after the read, R.expected_restarts), or
        None (no guard / no answer)."""
        if self.tier not in MB_RESTART_GUARD or self.R is None:
            return None
        t = time.time()
        try:
            s = self.R.st()
        except Exception:  # noqa: BLE001 (R not answering: the case's own checks say so)
            return None
        return s, t, time.time(), getattr(self.R, "expected_restarts", 0)

    def _restart_guard(self, cid, g0):
        if g0 is None:
            return
        g1 = self._guard_sample()
        if g1 is None:
            return
        try:
            u0, t0, rebased = g0[0]["sys"]["uptime"], g0[2], False
            if g1[3] != g0[3]:   # the case restarted R itself: check from that boot on
                eb = getattr(self.R, "expected_boot", None)
                if eb is None:
                    return
                (u0, t0), rebased = eb, True
            u1 = g1[0]["sys"]["uptime"]
        except (KeyError, TypeError, ValueError):
            return
        el = g1[1] - t0
        if u1 < u0 or u1 + max(15, 0.01 * el) < u0 + el:
            s1 = g1[0]
            self.rec(cid, "R restarted during the case", False,
                     {"uptime before/after": [u0, u1], "case s": round(g1[1] - g0[1], 1),
                      "baseline": "the case's own restart" if rebased else "case start",
                      "reset_reason": s1["sys"].get("reset_reason"), "last_restart": lr_cause(s1),
                      "crash_guard": crash_guard(s1)})

    def take_k(self, st):
        self.k.update({k: v for k, v in (bs(st).get("k") or {}).items() if isinstance(v, (int, float))})


def mb_remote_cases(ctx, cid, U, board, backend):
    """The unit:"remote" validate cases of R's variant, every one through `config check` whatever its
    via (nothing can be saved, and the check validates exactly as `config set`); R's config must read
    the same before and after."""
    what = f"remote validate cases ({board}/{backend}, config check)"
    cases = validate_cases(board, backend, unit="remote", via=None)
    if not cases:
        ctx.rec(cid, what, "SKIP", "no unit:remote cases for this variant in validate_cases.json")
        return
    r = config_check(U, {})
    if not r.startswith("OK"):
        ctx.rec(cid, what, "SKIP" if r.startswith("ERR unknown command") else False, f"`config check {{}}`: {r or 'no reply'}")
        return
    before = mb_config(U)
    for name, patch, needle, _via in cases:
        ok, rep = check_case(U, patch, needle)
        ctx.rec(cid, f"remote {'accepts' if needle is None else 'rejects'} (config check): {name}", ok, rep)
    after = mb_config(U)
    ctx.rec(cid, "config check never saves (R's config unchanged)", before == after,
            {"changed blocks": [k for k in before if before.get(k) != after.get(k)]})


# --- tier baseline: RAM on the image before the BASE selector, for the later tiers' RAM gates
def mb_tier_baseline():
    """RAM baseline on the image before the BASE selector: COM5 always, the XIAO too when HIL_XIAO_COM
    is set. The unit must be a one-uplink HaLow client (the REMOTE config); the settings the later
    tiers run with (DNS proxy on, WAN watchdog off, internet probe off, the XIAO's USB gateway offer
    off) are applied for the reading and restored after it. Restarts the unit."""
    ctx = MbCtx("baseline")
    units = [MbUnit("COM5", REMOTE.com)]
    if os.environ.get("HIL_XIAO_COM"):
        units.append(MbUnit("XIAO", os.environ["HIL_XIAO_COM"], url=f"http://{usb_router_ip(os.environ['HIL_XIAO_COM'])}"))
    for U in units:
        ctx.run(U.name, "RAM baseline", lambda U=U: mb_baseline_unit(ctx, U))


def mb_baseline_unit(ctx, U):
    try:
        st = U.serial_json("status")
    except Exception as e:  # noqa: BLE001
        raise MbSkip(f"{U.com} console: {type(e).__name__}: {e}")
    sy = st.get("sys") or {}
    # the caps key comes with the first BASE changes (config), before the selector itself: an image
    # with it already carries some of their RAM
    n = (sy.get("caps") or {}).get("halow_bases")
    p = "not asked" if n is not None else base_probe(U)
    if n is not None or p in ("ok", "unlisted"):
        raise MbSkip(f"{U.com} runs a build with BASE support (caps.halow_bases {n}, `halow base`: {p}); "
                     "the baseline comes from the image before it")
    if U.http is not None:   # a USB console re-enumerates on every restart: prefer the USB LAN when it answers
        try:
            U.get("/api/status", timeout=8).json()
            U.http_status = True
        except Exception:  # noqa: BLE001
            U.http_status = False
    c = mb_config(U)
    multi = bool((st.get("routing") or {}).get("multi")) or len(st.get("uplinks") or []) > 1
    if (c.get("halow") or {}).get("mode") != "sta" or multi:
        raise MbSkip(f"{U.com} must be a one-uplink HaLow client (the REMOTE config) for its baseline")
    role = "remote-usb" if (c.get("usb") or {}).get("mode") == "lan" else "remote-single"
    key = f"{sy.get('board')}/{sy.get('halow_backend')}/{role}"
    # what e0 / f / two set on R (minus the BASE list, which this image does not know); only the keys
    # this firmware has, so an image without (say) the internet probe is not sent one
    want = {"sys": {"dns_proxy": True, "wan_watchdog_min": 0}, "wan": {"inet_probe": "off"}}
    if role == "remote-usb":
        want["usb"] = {"offer_gateway": False}
    diff = {b: {k: v for k, v in kv.items() if k in (c.get(b) or {}) and c[b][k] != v} for b, kv in want.items()}
    diff = {b: kv for b, kv in diff.items() if kv}
    restore = {b: {k: c[b][k] for k in kv} for b, kv in diff.items()}
    try:
        if diff:
            mb_apply(U, diff, 150, halow_up, "HaLow up with the tier settings")
        st, why = mb_ram_read(U, halow_up)
    finally:
        if diff:
            try:
                mb_apply(U, restore, 150, halow_up, "HaLow up with the settings restored")
            except Exception as e:  # noqa: BLE001
                ctx.rec(U.name, "settings restored after the baseline", False, f"{type(e).__name__}: {e}")
    if st is None:
        ctx.rec(U.name, f"RAM baseline {key}", False, f"nothing written: {why}")
        return
    m = st.get("mem") or {}
    entry = {"int_free": m.get("int_free"), "int_min": m.get("int_min"), "int_largest": m.get("int_largest"),
             "heap_free": st["sys"].get("heap_free"), "fw": st["sys"].get("fw"), "image_tag": st["sys"].get("image_tag"),
             "uptime": st["sys"]["uptime"], "applied": diff, "at": time.strftime("%Y-%m-%d %H:%M:%S")}
    if None in (entry["int_free"], entry["int_min"], entry["int_largest"]):
        ctx.rec(U.name, f"RAM baseline {key}", False, "nothing written: the status has no mem.int_free / int_min / int_largest")
        return
    mb_ram_save(key, entry)
    ctx.rec(U.name, f"RAM baseline {key} written to tests/ram_baseline.json", True, entry)
    if fwv(entry["fw"]) < MB_FW_MIN:
        ctx.rec(U.name, f"RAM baseline {key}: image", "INFO",
                f"fw {entry['fw']}: older than the 1.3.0 image (several uplinks, no BASE selector) the RAM gates compare with")


# --- tiers e0 (rc32-heltec) and f (rc32-morse): R = COM5, one real BASE (A = COM18) plus the ghost
def mb_tier_single(tier):
    morse = tier == "f"
    ctx = MbCtx(tier, "F" if morse else "E")
    ctx.morse = morse
    backend, image = ("morse", "rc32-morse") if morse else ("heltec", "rc32-heltec")
    eth = os.environ.get("HIL_ETH") == "w5100"
    R = MbUnit("R", REMOTE.com, url="http://169.254.1.1" if eth else None, src=eth_src() if eth else None)
    A = MbUnit("A", BASE.com)
    ctx.R, ctx.A = R, A
    mb_preflight(R, "rc32", backend, image)
    mb_preflight(A, "rc32", "heltec", "rc32-heltec", selector=False)
    ctx.a_bssid = mb_base_ap(A)[0]
    c = mb_config(R)
    ctx.snap["R"] = c
    ctx.probe_s = (c.get("wan") or {}).get("probe_s") or 5
    ca = (mb_config(A).get("halow") or {})   # the network's SSID and password, in memory only
    ctx.halow_creds = (ca.get("ssid"), ca.get("pass"))
    ctx.def_creds = mb_factory_halow_creds()
    setup = {"halow": {"mode": "sta", "bases": [ctx.a_bssid, MB_GHOST, "", ""], "base_names": ["A", "ghost", "", ""],
                       "fail_s": ctx.fail_s, "bases_only": False, "failback": False},
             "sys": {"dns_proxy": True, "wan_watchdog_min": 0}, "wan": {"inet_probe": "off"}}
    try:
        ctx.changed.add("R")
        try:
            st = mb_apply(R, setup, 180, lambda s: on_base(s, ctx.a_bssid, healthy=True), "on_base on A after the setup")[0]
        except Exception as e:  # noqa: BLE001
            ctx.rec("setup", "R lists A and the ghost and settles on A", False, f"{type(e).__name__}: {e}")
            return
        ctx.take_k(st)
        P = ctx.pfx
        cases = [("1", "steady state", mb_e1), ("1b", "scan while healthy", mb_e1b), ("2", "ghost pin timeout", mb_e2),
                 ("3", "gateway fault on A", lambda c, i: mb_gw_episode(c, i, "gw", 90)), ("4", "link fault on A", mb_e4),
                 ("5", "internet fault", mb_e5), ("6", "switch texts", mb_e6), ("7", "RTC last-good and boot pin", mb_e7),
                 ("8", "P0 timings", mb_e8),
                 ("9", "RAM gate", lambda c, i: ram_gate(c, i, c.R, f"rc32/{backend}/remote-single", lambda s: on_base(s, healthy=True))),
                 ("10", "HTTP API over the W5100 LAN", mb_e10), ("11", "crash guard", mb_e11)]
        if morse:
            cases += [("12", "validate (g_validate_morse and remote cases)", mb_f12), ("13", "halow queue drops", mb_f13)]
            if ctx.slow:
                cases.append(("14", "crash count cleared by 600 s of active uptime", mb_f14))
            else:
                ctx.rec(f"{P}14", "crash count cleared by 600 s of active uptime", "SKIP", "set HIL_MB_SLOW=1")
        else:
            cases.append(("12", "remote validate cases", lambda c, i: mb_remote_cases(c, i, c.R, "rc32", "heltec")))
        only = {x.strip().upper() for x in os.environ.get("HIL_MB_ONLY", "").split(",") if x.strip()}
        for n, what, fn in cases:
            if only and (P + n).upper() not in only:
                continue
            ctx.run(P + n, what, lambda fn=fn, cid=P + n: fn(ctx, cid))
    finally:
        mb_single_teardown(ctx)


def mb_single_teardown(ctx):
    """Bases cleared, fail_s 40, inet_probe / DNS proxy / WAN watchdog as before the tier, faults cleared."""
    R, c = ctx.R, ctx.snap.get("R")
    if "R" not in ctx.changed or not c:
        return
    try:
        R.serial_reply("halow base clear all")
    except Exception:  # noqa: BLE001
        pass
    sc = c.get("sys") or {}
    patch = {"halow": {"bases": MB_EMPTY4, "base_names": MB_EMPTY4, "fail_s": 40, "bases_only": False, "failback": False},
             "sys": {k: sc[k] for k in ("dns_proxy", "wan_watchdog_min") if k in sc},
             "wan": {"inet_probe": (c.get("wan") or {}).get("inet_probe", "auto")}}
    try:
        mb_apply(R, patch, 180, halow_up, "HaLow up after the teardown")
        ctx.rec("teardown", "R back to one BASE (bases cleared, fail_s 40, inet_probe restored)", True)
    except Exception as e:  # noqa: BLE001
        ctx.rec("teardown", "R back to one BASE", False, f"{type(e).__name__}: {e}")


def mb_healthy_a(ctx, timeout=120):
    """Wait for on_base on A with health ok; returns that status."""
    return wait_u(ctx.R, lambda s: on_base(s, ctx.a_bssid, healthy=True), timeout, "on_base on A, health ok")[0]


def mb_e1(ctx, cid):
    R, A = ctx.R, ctx.a_bssid
    st = mb_healthy_a(ctx)
    b = bs(st)
    ctx.rec(cid, "on_base on A: bssid = pin = drv_pin = A, idx 1, boot first or last_good, health ok",
            mac(b.get("bssid")) == mac(b.get("pin")) == mac(b.get("drv_pin")) == A and b.get("idx") == 1
            and b.get("boot") in ("first", "last_good") and b.get("health") == "ok",
            {k: b.get(k) for k in ("state", "bssid", "pin", "drv_pin", "idx", "boot", "health", "signal")})
    r0 = probe_of(st).get("rounds") or 0
    st2, _, ok = poll_u(R, lambda s: (probe_of(s).get("rounds") or 0) >= r0 + 2, 3 * ctx.probe_s + 10)
    p = probe_of(st2)
    ctx.rec(cid, "probe engine ok, rounds growing", ok and p.get("engine") == "ok",
            {"engine": p.get("engine"), "rounds": [r0, p.get("rounds")], "signal": p.get("signal")})
    g, cg = cand(st2, MB_GHOST), crash_guard(st2)
    nz = {k: MB_COUNTERS[k](st2) for k in MB_SEL_COUNTERS if MB_COUNTERS[k](st2)}
    ctx.rec(cid, "ghost seen unknown, selector counters 0, crash_guard {0, false}",
            g.get("seen") == "unknown" and not nz and cg.get("count") == 0 and cg.get("tripped") is False,
            {"ghost": g.get("seen"), "non-zero counters": nz, "crash_guard": cg})
    mb_default_creds_check(ctx, cid, st2)
    mb_keys_check(ctx, cid, st2)
    others = [(c.get("bssid"), c.get("seen"), c.get("rssi")) for c in bs(st2).get("cands") or []
              if mac(c.get("bssid")) not in (A, MB_GHOST)]
    ctx.rec(cid, "P0: passive same-SSID sightings (scan_rx_cb)", "INFO", {"ghost seen": g.get("seen"), "unlisted cands": others})


def mb_e1b(ctx, cid):
    R = ctx.R
    st0 = mb_healthy_a(ctx)
    d, lf0, g0 = delta_u(R, st0), bs(st0).get("last_fail"), scan_gen(st0)
    pr0 = probe_of(st0).get("paused_rounds") or 0
    tr = Track()
    during, after = [], []

    def extra(s):    # 1 Hz-ish: bad_s while the scan runs must stay 0 (the signal is latched)
        if (bs(s).get("bad_s") or 0) > 0:
            (after if scan_done(s, g0) else during).append((s["sys"]["uptime"], bs(s).get("bad_s")))
        return ""
    tr.extra = extra
    r = bscan(R)
    if not r.startswith("OK"):
        ctx.rec(cid, "`halow base scan` while healthy starts", False, r)
        return
    st, _, ok = poll_u(R, lambda s: scan_done(s, g0), ctx.k["scan_s"] + 15, tr)
    ls = bs(st).get("last_scan") or {}
    ctx.info.setdefault("scan_ms", []).append(ls.get("ms"))
    st2, _, ok2 = poll_u(R, lambda s: bs(s).get("health") == "ok", 15, tr)
    dd = d(st2)
    ctx.rec(cid, "scan while healthy: ends ok, bad_s 0 while it runs, no failure, no move, health ok within 15 s",
            ok and ls.get("state") == "ok" and not during and ok2 and bs(st2).get("last_fail") == lf0
            and dd["moves"] == 0 and not tr.bad,
            {"last_scan": ls, "bad_s while scanning": during[:5], "deltas": mb_nz(dd), "violations": tr.bad[:5]})
    prd = (probe_of(st2).get("paused_rounds") or 0) - pr0
    ctx.rec(cid, "probe rounds paused during the scan", True if prd > 0 else "INFO",
            {"paused_rounds delta": prd} if prd > 0 else "paused_rounds delta 0: the scan fell between rounds")
    if after:
        ctx.rec(cid, "bad_s right after the scan (a lost first reply)", "INFO", after[:5])


def mb_e2(ctx, cid):
    R, A, G = ctx.R, ctx.a_bssid, MB_GHOST
    st0 = mb_healthy_a(ctx)
    d, tr = delta_u(R, st0), Track()
    tr(st0)   # seed inv_mb's uptime with st0: a restart during the switch becomes a violation
    t_sw = time.time()
    r = bswitch(R, "2")
    if not r:
        # no reply line: a lost console line, or R hung / restarted in the synchronous manual retarget
        st, el, ok = poll_u(R, lambda s: True, 40, tr)
        up0, up = st0["sys"]["uptime"], ((st or {}).get("sys") or {}).get("uptime")
        if st is None or up < up0 or up + 10 < up0 + (time.time() - t_sw):
            ctx.rec(cid, "switch 2: R hung/restarted at the manual retarget", False,
                    {"uptime0": up0, "uptime": up, "first status after s": round(el, 1) if ok else None,
                     "reset_reason": (st or {}).get("sys", {}).get("reset_reason"), "last_restart": lr_cause(st),
                     "crash_guard": crash_guard(st), "boot": bs(st).get("boot"), "log": mb_log_tail(R)})
            if st is not None and up is not None and up < up0:   # recorded above: the guard re-baselines
                R.expected_restarts = getattr(R, "expected_restarts", 0) + 1
                R.expected_boot = (up, time.time())
            return
    j = ok_json(r)
    st, el, ok = poll_u(R, lambda s: bs(s).get("state") == "pinned_wait" and mac(bs(s).get("drv_pin")) == G, 3 + MB_SLACK, tr)
    b = bs(st)
    lag = (b.get("drv_pin_at_s") or 0) - (b.get("pin_at_s") or 0)
    ctx.rec(cid, "switch 2 -> OK pinned_wait to the ghost; drv_pin = ghost within 3 s",
            r.startswith("OK") and j.get("state") == "pinned_wait" and mac(j.get("pin")) == G and j.get("manual") is True
            and ok and 0 <= lag <= 3, {"reply": r, "drv_pin_at_s - pin_at_s": lag, "seen after s": round(el, 1) if ok else None})
    lm1 = b.get("last_move") or {}
    lim = ctx.k["pin_s"] + 15
    st, el, ok = poll_u(R, lambda s: d(s)["pin_fails"] >= 1 and on_base(s, A), lim + MB_SLACK, tr)
    dd, b = d(st), bs(st)
    gc = cand(st, G)
    ctx.rec(cid, f"pin timeout: pin_fails +1, ghost blacklisted (pin), back on A, manual false, failovers +1 within {lim} s",
            ok and dd["pin_fails"] == 1 and gc.get("bl_why") == "pin" and b.get("manual") is False
            and dd["failovers"] == 1 and not tr.bad,
            {"took s": round(el, 1), "deltas": mb_nz(dd), "ghost": {k: gc.get(k) for k in ("bl_s", "bl_why", "seen")},
             "last_move": b.get("last_move"), "violations": tr.bad[:5]})
    for m in (lm1, b.get("last_move") or {}):
        if m.get("apply_ms") is not None:
            ctx.info.setdefault("apply_ms", []).append(m["apply_ms"])


def mb_gw_episode(ctx, cid, kind, secs):
    """E3 / F3 (and the E5 on-leg): a `kind` (gw or inet) fault on A, the ghost the only other BASE.
    (a) Two failover scans end ok without the ghost -> no_candidate on A; (b) otherwise the ghost pin."""
    R, A, G = ctx.R, ctx.a_bssid, MB_GHOST
    bclear(R)
    st0 = mb_healthy_a(ctx)
    d, lf0, tr = delta_u(R, st0), bs(st0).get("last_fail"), Track()
    t_inj = R.st()["sys"]["uptime"]
    bfault(R, "current", kind, secs)
    lim = ctx.fail_s + ctx.probe_s + 4
    st, _, ok = poll_u(R, lambda s: last_fail_new(s, lf0, kind), lim + 2 * MB_SLACK, tr)
    lf = bs(st).get("last_fail") or {}
    ctx.rec(cid, f"{kind} fault: last_fail {kind} within fail_s + probe_s + 4 = {lim} s",
            ok and (lf.get("at_s") or 0) - t_inj <= lim,
            {"at_s - t_inject": (lf.get("at_s") or 0) - t_inj if ok else None, "last_fail": lf, "last": mb_brief(st)})
    if not ok:
        return
    scan_lim = ctx.k["scan_tries"] * (ctx.k["scan_s"] + ctx.probe_s + 2) + 10
    st, _, ok = poll_u(R, lambda s: bs(s).get("state") == "no_candidate" or mac(bs(s).get("pin")) == G, scan_lim + MB_SLACK, tr)
    fo = [x for _, x in sorted(tr.scans.items()) if x.get("purpose") == "failover"]
    if not ok:
        ctx.rec(cid, "after the failure: no_candidate or the ghost pin", False, {"last": mb_brief(st), "failover scans": fo})
        return
    if bs(st).get("state") == "no_candidate":
        # the reassocs counter ticks when the re-association starts (the station is briefly
        # unassociated, bssid zero): wait for it to land back on A, not just for the counters
        st, el_r, ok_r = poll_u(R, lambda s: d(s)["reassocs"] >= 1 and d(s)["wd_reassocs"] >= 1
                                and mac(bs(s).get("bssid")) == A, 30, tr)
        dd = d(st)
        ctx.rec(cid, "(a) two failover scans end ok without the ghost -> no_candidate, stays on A, re-associated",
                len(fo) >= 2 and all(x.get("state") == "ok" and (x.get("ms") or 0) <= ctx.k["scan_s"] * 1000 for x in fo[-2:])
                and cand(st, G).get("seen") == "absent" and dd["no_cand"] == 1 and mac(bs(st).get("bssid")) == A
                and mac(bs(st).get("pin")) == A and ok_r and not tr.bad,
                {"failover scans": fo, "ghost": cand(st, G).get("seen"), "deltas": mb_nz(dd),
                 "bssid": bs(st).get("bssid"), "pin": bs(st).get("pin"), "reassoc seen after s": round(el_r, 1),
                 "violations": tr.bad[:5]})
        mb_wait_uptime(R, t_inj + secs, tr)
        st, el, ok = poll_u(R, lambda s: on_base(s, A, healthy=True), 60 + MB_SLACK, tr)
        ctx.rec(cid, "(a) after the fault expires: on_base on A within 60 s, no move, no reboot",
                ok and d(st)["moves"] == 0 and not tr.bad,
                {"took s": round(el, 1), "deltas": mb_nz(d(st)), "violations": tr.bad[:5]})
    else:
        ctx.rec(cid, "branch (b): the ghost pin instead of no_candidate", "INFO",
                {"failover scans": fo, "last_scan": bs(st).get("last_scan")})
        st, el, ok = poll_u(R, lambda s: d(s)["pin_fails"] >= 1 and on_base(s, A), ctx.k["pin_s"] + 60 + secs + MB_SLACK, tr)
        ctx.rec(cid, "(b) ghost pin path: pin_fails +1, back on A, no reboot", ok and not tr.bad,
                {"took s": round(el, 1), "deltas": mb_nz(d(st)), "last": mb_brief(st), "violations": tr.bad[:5]})


def mb_e4(ctx, cid):
    R, A, G = ctx.R, ctx.a_bssid, MB_GHOST
    secs = 150
    bclear(R)
    st0 = mb_healthy_a(ctx)
    d, lf0, tr = delta_u(R, st0), bs(st0).get("last_fail"), Track()
    t_inj = R.st()["sys"]["uptime"]
    bfault(R, "current", "link", secs)
    st, el, ok = poll_u(R, lambda s: mac(bs(s).get("drv_pin")) == MB_BLACKHOLE, 3 + MB_SLACK, tr)
    ctx.rec(cid, "link fault: drv_pin = BLACKHOLE within 3 s, the state unchanged",
            ok and bs(st).get("state") == bs(st0).get("state") and (bs(st).get("drv_pin_at_s") or 0) - t_inj <= 3,
            {"seen after s": round(el, 1), "drv_pin_at_s - t_inject": (bs(st).get("drv_pin_at_s") or 0) - t_inj, "last": mb_brief(st)})
    st, _, ok = poll_u(R, lambda s: (bs(s).get("unassoc_at_s") or -1) >= t_inj, 10 + MB_SLACK, tr)
    ua = bs(st).get("unassoc_at_s")
    ctx.rec(cid, "the black-hole pin drops the station at once (unassoc_at_s - t_inject <= 5)",
            ok and ua - t_inj <= 5, {"unassoc_at_s - t_inject": (ua - t_inj) if ok else None})
    if not ok:
        ua = t_inj
    st, _, ok = poll_u(R, lambda s: last_fail_new(s, lf0, "link") and cand(s, A).get("bl_why") == "link",
                       ctx.fail_s + 2 + 5 + MB_SLACK, tr)
    lf = bs(st).get("last_fail") or {}
    ctx.rec(cid, "LINK failure within fail_s + 2 of the drop; A blacklisted for link",
            ok and (lf.get("at_s") or 0) - ua <= ctx.fail_s + 2,
            {"at_s - unassoc_at_s": (lf.get("at_s") or 0) - ua, "A": {k: cand(st, A).get(k) for k in ("bl_s", "bl_why")}})
    rem = t_inj + secs - R.st()["sys"]["uptime"]
    st, _, ok = poll_u(R, lambda s: bs(s).get("state") == "no_candidate" and not (s.get("halow") or {}).get("connected"),
                       max(5, rem), tr)
    if ok:   # P0: is an engine scan accepted while the station runs its connection scans?
        ls, r = mb_scan(R, 40, tr)
        ctx.rec(cid, "P0: a selector scan while unassociated", "INFO", {"reply": r, "last_scan": ls})
    mb_wait_uptime(R, t_inj + secs, tr)
    st = R.st()
    left = bs(st).get("pin_left_s") or 0
    st, el, ok = poll_u(R, lambda s: on_base(s, A), left + 60 + MB_SLACK, tr)
    dd = d(st)
    cyc_ok = dd["cycles"] > 0 if dd["cycle_pins"] > 2 else True   # 2 listed (A, ghost): cycles counts at the 3rd cycle pin
    ctx.rec(cid, "ghost pin, then no_candidate cycling; pin/drv_pin never zero, BLACKHOLE while pinned to A; "
                 "on_base on A within the dwell + 60 s after expiry; no reboot",
            ok and G in tr.pins and "no_candidate" in tr.states and cyc_ok and not tr.bad,
            {"pins": tr.pins, "states": tr.states, "pin_left_s at expiry": left, "took s": round(el, 1),
             "deltas": mb_nz(dd), "violations": tr.bad[:5]})


def mb_e5(ctx, cid):
    R = ctx.R
    bclear(R)
    st0 = mb_healthy_a(ctx)
    lf0 = bs(st0).get("last_fail") or {}
    tr = Track()
    flat = []

    def extra(s):
        if (bs(s).get("bad_s") or 0) or bs(s).get("health") != "ok":
            flat.append((s["sys"]["uptime"], bs(s).get("bad_s"), bs(s).get("health")))
        return ""
    tr.extra = extra
    bfault(R, "current", "inet", 60)
    st = watch_u(R, 60, tr) or R.st()
    lf1 = bs(st).get("last_fail") or {}
    new_lf = (lf1.get("kind"), lf1.get("at_s")) != (lf0.get("kind"), lf0.get("at_s"))
    max_bad = max([x[1] or 0 for x in flat] or [0])
    bad_h = [x for x in flat if x[2] == "bad"]
    down = [x for x in flat if x[2] == "down"]
    chk = [x for x in flat if x[2] == "checking" or (x[2] == "ok" and (x[1] or 0) > 0)]
    # the property: the fault swallows nothing the selector judges by. A short gateway-reply gap
    # (bad_s below fail_s, health 'checking') is radio noise on the bench, not the inet fault: INFO
    ctx.rec(cid, "inet_probe off: an inet fault for 60 s -> no new last_fail, bad_s < fail_s, health never bad or down",
            not new_lf and max_bad < ctx.fail_s and not bad_h and not down and not tr.bad,
            {"last_fail before/after": [lf0 or None, lf1 or None], "max bad_s": max_bad, "fail_s": ctx.fail_s,
             "health bad samples": bad_h[:5], "health down samples": down[:5], "violations": tr.bad[:5]})
    if chk and not bad_h:
        ctx.rec(cid, "inet_probe off: sub-threshold gateway gap during the inet fault (health checking)", "INFO",
                {"samples": len(chk), "first/last uptime": [chk[0][0], chk[-1][0]],
                 "max bad_s": max([x[1] or 0 for x in chk])})
    try:
        mb_apply(R, {"wan": {"inet_probe": "on"}}, 180, lambda s: on_base(s, ctx.a_bssid, healthy=True), "on_base with inet_probe on")
        st, _, ok = poll_u(R, lambda s: probe_of(s).get("inet_ok") == 1, 30)
        if not ok:
            ctx.rec(cid, "inet_probe on: the internet leg", "BLOCKED", f"A has no internet (probe.inet_ok {probe_of(st).get('inet_ok')})")
            return
        mb_gw_episode(ctx, cid, "inet", 90)
    finally:
        mb_apply(R, {"wan": {"inet_probe": "off"}}, 180, lambda s: on_base(s, healthy=True), "on_base with inet_probe off again")


def mb_e6(ctx, cid):
    R, A, G = ctx.R, ctx.a_bssid, MB_GHOST
    for to, needle in (("9", "to must be"), ("zz", "to must be"), ("4", "BASE 4 is empty")):
        r = bswitch(R, to)
        ctx.rec(cid, f"switch {to} -> ERR {needle!r}", r.startswith("ERR") and needle in r, r)
    bclear(R)
    mb_healthy_a(ctx)
    scans = [mb_scan(R, 45) for _ in range(2)]
    st = R.st()
    if any((ls or {}).get("state") != "ok" for ls, _ in scans):
        ctx.rec(cid, "switch next with the ghost absent", "INFO", {"skipped: a scan did not end ok": [x for x in scans]})
    elif cand(st, G).get("seen") != "absent":
        ctx.rec(cid, "switch next with the ghost absent", "INFO", f"skipped: after two ok scans the ghost is {cand(st, G).get('seen')}")
    else:
        d = delta_u(R, st)
        r = bswitch(R, "next")
        st2 = R.st()
        ctx.rec(cid, "switch next with the ghost absent -> ERR no other BASE is available; nothing moves, A not blacklisted",
                r.startswith("ERR") and "no other BASE is available" in r and d(st2)["moves"] == 0 and not cand(st2, A).get("bl_s"),
                {"reply": r, "deltas": mb_nz(d(st2)), "A": {k: cand(st2, A).get(k) for k in ("bl_s", "bl_why")}})
    bclear(R)     # the ghost is unknown again
    st0 = mb_healthy_a(ctx)
    d, tr = delta_u(R, st0), Track()
    r = bswitch(R, "next")
    j = ok_json(r)
    st, el, ok = poll_u(R, lambda s: d(s)["pin_fails"] >= 1 and on_base(s, A), ctx.k["pin_s"] + 60 + MB_SLACK, tr)
    ctx.rec(cid, "switch next (ghost unknown) -> OK pinned_wait to the ghost, pin_fails +1, back on A, manual false",
            r.startswith("OK") and j.get("state") == "pinned_wait" and mac(j.get("pin")) == G and ok
            and bs(st).get("manual") is False and not tr.bad,
            {"reply": r, "took s": round(el, 1), "deltas": mb_nz(d(st)), "violations": tr.bad[:5]})
    lm = bs(st).get("last_move") or {}
    if lm.get("apply_ms") is not None:
        ctx.info.setdefault("apply_ms", []).append(lm["apply_ms"])
    r = bswitch(R, "auto")
    ctx.rec(cid, "switch auto -> OK, manual false", r.startswith("OK") and ok_json(r).get("manual") is False, r)


def mb_e7(ctx, cid):
    R, A, G = ctx.R, ctx.a_bssid, MB_GHOST
    wait_on_base_for(R, A, 65, 300)      # last-good A written again since E6's `clear all`
    try:
        st = mb_apply(R, {"halow": {"bases": [G, A, "", ""], "base_names": ["ghost", "A", "", ""]}}, 180,
                      lambda s: on_base(s, A), "on_base on A with the ghost listed first")[0]
        b = bs(st)
        ctx.rec(cid, "bases [ghost, A]: boots straight to A (boot last_good, pin_fails 0)",
                b.get("boot") == "last_good" and (b.get("pin_fails") or 0) == 0 and b.get("idx") == 2,
                {k: b.get(k) for k in ("boot", "pin_fails", "idx", "bssid")})
        bclear(R)
        st0 = mb_pre_restart(R)
        t0 = time.time()
        try:
            R.serial("reboot", wait=0.5)
        except Exception:  # noqa: BLE001
            pass
        st, _ = mb_after_reboot(R, st0, t0, 150, lambda s: bool(bs(s)) and bs(s).get("state") != "off", "the selector after `reboot`")
        b = bs(st)
        first = b.get("boot") == "first" and mac(b.get("pin")) == G
        st, el, ok = poll_u(R, lambda s: on_base(s, A), ctx.k["pin_boot_s"] + 40 + MB_SLACK, Track())
        ctx.rec(cid, "clear all + reboot: boot first (the ghost), then A after the boot pin wait, pin_fails 1",
                first and ok and (bs(st).get("pin_fails") or 0) == 1,
                {"boot": b.get("boot"), "boot pin": b.get("pin"), "took s": round(el, 1), "pin_fails": bs(st).get("pin_fails")})
    finally:
        mb_apply(R, {"halow": {"bases": [A, G, "", ""], "base_names": ["A", "ghost", "", ""]}}, 180,
                 lambda s: on_base(s, A), "on_base on A with [A, ghost] again")


def mb_e8(ctx, cid):
    R = ctx.R
    am = ctx.info.get("apply_ms") or []
    if ctx.morse:
        ctx.rec(cid, "apply_ms ~ 0 on the halow task (Morse)", (max(am) <= 50) if am else "INFO", am or "no move recorded one")
    else:
        ctx.rec(cid, "P0: last_move.apply_ms (synchronous ApplyTarget)", "INFO", am)
    ctx.rec(cid, "P0: selector scan time while associated (E1b)", "INFO", ctx.info.get("scan_ms"))
    st0 = mb_healthy_a(ctx)
    p0 = probe_of(st0)
    st = watch_u(R, 60, Track())
    p1 = probe_of(st)
    sent, okn = (p1.get("sent") or 0) - (p0.get("sent") or 0), (p1.get("ok") or 0) - (p0.get("ok") or 0)
    ctx.rec(cid, "P0: probe loss over 60 s", "INFO",
            {"sent": sent, "ok": okn, "loss %": round(100 * (sent - okn) / sent, 1) if sent else None})
    if ctx.morse:
        ctx.rec(cid, "queue_drops", "INFO", bs(st).get("queue_drops"))


def mb_e10(ctx, cid):
    R, A = ctx.R, ctx.a_bssid
    if R.http is None:
        raise MbBlocked("needs HIL_ETH=w5100: REMOTE's W5100 LAN at http://169.254.1.1 is the only phoneless HTTP path to COM5")
    try:
        R.get("/api/status", timeout=8).json()
    except Exception as e:  # noqa: BLE001
        raise MbBlocked(f"http://169.254.1.1 does not answer ({type(e).__name__}): cable, PC adapter or HIL_ETH_SRC")
    st0 = mb_healthy_a(ctx)
    g0 = scan_gen(st0)
    r = bscan(R)
    t = time.time()
    j = R.get("/api/scan/halow", timeout=75).json()
    el = time.time() - t
    st1 = R.st()
    ctx.rec(cid, "legacy GET /api/scan/halow during a selector scan -> busy error JSON, no reset",
            r.startswith("OK") and bool(j.get("error")) and j.get("results") == [] and st1["sys"]["uptime"] >= st0["sys"]["uptime"],
            {"scan": r, "reply": j, "s": round(el, 1)})
    if scan_done(st1, g0):        # that scan already ended: start another one for the async check
        g0 = scan_gen(st1)
        bscan(R)
    r2 = R.get("/api/scan/halow?async=1&start=1", timeout=15)
    ctx.rec(cid, "async start during a selector scan -> 409", r2.status_code == 409 and "BASE selector" in jerr(r2),
            f"{r2.status_code} {jerr(r2)}")
    poll_u(R, lambda s: scan_done(s, g0), 45)
    t = time.time()
    j = R.get("/api/scan/halow", timeout=75).json()
    el2 = time.time() - t
    try:   # diagnostics: did the engine web scan end at once (a driver reject) or after a full scan?
        ls2 = bs(R.st()).get("last_scan")
    except Exception as e:  # noqa: BLE001
        ls2 = f"{type(e).__name__}: {e}"
    res = j.get("results") or []
    a = next((x for x in res if mac(x.get("bssid")) == A), {})
    keys = {"ssid", "bssid", "rssi", "noise", "channel", "security", "bw", "freq_khz"}
    ctx.rec(cid, "legacy GET, selector idle: today's keys plus bw / freq_khz, A with a non-zero channel",
            bool(res) and all(keys <= set(x) for x in res) and a.get("channel") not in (None, 0),
            {"n": len(res), "A": a, "missing keys": sorted(keys - set(res[0])) if res else None, "error": j.get("error"),
             "s": round(el2, 1), "last_scan after": ls2})
    try:
        r3 = R.get("/api/scan/halow?async=1&start=1", timeout=15)
        r4 = R.get("/api/scan/halow?async=1&start=1", timeout=15)
        t, last = time.time(), {}
        while time.time() - t < 70:
            last = R.get("/api/scan/halow?async=1", timeout=15).json()
            if last.get("state") in SCAN_DONE:
                break
            time.sleep(2)
        j3, j4 = (r3.json() if r3.status_code == 200 else {}), (r4.json() if r4.status_code == 200 else {})
        ctx.rec(cid, "async start -> running, a second start -> 200 running, ok within 70 s",
                j3.get("state") == "running" and r4.status_code == 200 and j4.get("state") == "running" and last.get("state") == "ok",
                {"start": [r3.status_code, j3], "again": [r4.status_code, j4],
                 "end": {k: last.get(k) for k in ("state", "owner", "gen", "directed", "age_s")}, "results": len(last.get("results") or []),
                 "s": round(time.time() - t, 1)})
        for to, code, needle in (("9", 400, "to must be"), ("zz", 400, "to must be"), ("4", 409, "BASE 4 is empty")):
            rr = R.post(f"/api/halow/switch?to={to}")
            ctx.rec(cid, f"POST /api/halow/switch?to={to} -> {code} {needle!r}", rr.status_code == code and needle in jerr(rr),
                    f"{rr.status_code} {jerr(rr)}")
        rr = R.post("/api/halow/switch?to=auto", csrf=False)
        ctx.rec(cid, "switch without X-Requested-With -> 400", rr.status_code == 400, f"{rr.status_code} {rr.text[:80]}")
        rr = R.post("/api/halow/switch?to=auto")
        jj = rr.json() if rr.status_code == 200 else {}
        ctx.rec(cid, "switch to=auto -> 200 {ok, manual false}", rr.status_code == 200 and jj.get("ok") is True and jj.get("manual") is False,
                f"{rr.status_code} {rr.text[:120]}")
    except (requests.ConnectionError, requests.Timeout):
        ctx.rec(cid, "HTTP over the W5100 LAN lost: R over the console", "INFO", mb_e10_diag(R))
        raise


def mb_e10_diag(R):
    """After a lost HTTP connection to R: a reboot (uptime, last_restart) or a LAN-only drop (the
    W5100 status, its recovery lines), read over the console."""
    out = {}
    try:
        st = R.serial_json("status")
        out = {"uptime": st["sys"]["uptime"], "reset_reason": st["sys"].get("reset_reason"),
               "last_restart": st["sys"].get("last_restart")}
        eth = st.get("eth") or {}
        out["eth"] = {k: eth.get(k) for k in ("present", "chip", "link", "w5100") if k in eth}
    except Exception as e:  # noqa: BLE001
        out["status"] = f"{type(e).__name__}: {e}"
    try:
        lines = R.serial("log", wait=5).splitlines()
        out["log"] = [x for x in lines if "eth:" in x or "halow: web scan" in x][-12:]
    except Exception as e:  # noqa: BLE001
        out["log"] = f"{type(e).__name__}: {e}"
    return out


def mb_ready_crash(ctx):
    """on_base with uptime > 45 s: the HaLow bring-up guard (HLW1) is disarmed before a crash."""
    wait_u(ctx.R, lambda s: on_base(s, healthy=True) and s["sys"]["uptime"] > 45, 150, "on_base with uptime > 45 s")


def mb_e11(ctx, cid):
    R = ctx.R
    up = lambda s: bool(bs(s)) and bs(s).get("state") != "off"   # noqa: E731
    mb_ready_crash(ctx)
    r, st = mb_crash(R, False, 150, up)
    cg, lr = crash_guard(st), lr_cause(st)
    st, _, ok = poll_u(R, lambda s: on_base(s, ctx.a_bssid), 90)
    ctx.rec(cid, "selcrash -> crash_guard.count 1, selector active, on_base",
            cg.get("count") == 1 and cg.get("tripped") is False and ok,
            {"reply": r, "crash_guard": cg, "last": mb_brief(st), "last_restart": lr})
    mb_ready_crash(ctx)
    pre = R.st()   # the boot the second crash comes from: a reset in between would zero the count
    pre_info = {"uptime": pre["sys"]["uptime"], "reset_reason": pre["sys"].get("reset_reason"),
                "crash_guard": crash_guard(pre), "last_restart": lr_cause(pre)}
    r, st = mb_crash(R, False, 150, lambda s: bool(bs(s)))
    st, _, ok = poll_u(R, lambda s: mac((s.get("halow") or {}).get("bssid")) not in ("", MB_ZERO)
                       and (s.get("halow") or {}).get("connected"), 90)
    b, cg = bs(st), crash_guard(st)
    if cg.get("count") != 2:
        ctx.rec(cid, "second selcrash: the boot before it, and the reply", "INFO",
                {"before": pre_info, "reply": r, "after": {"uptime": st["sys"]["uptime"],
                 "reset_reason": st["sys"].get("reset_reason"), "last_restart": lr_cause(st)}})
    ctx.rec(cid, "second selcrash -> tripped: paused (crash_guard) for the boot, unpinned, HaLow associated",
            cg.get("tripped") is True and b.get("state") == "paused" and b.get("paused_by") == "crash_guard"
            and b.get("boot") == "unpinned" and ok,
            {"crash_guard": cg, "state": b.get("state"), "paused_by": b.get("paused_by"), "boot": b.get("boot"),
             "halow.bssid": (st.get("halow") or {}).get("bssid"), "drv_pin": b.get("drv_pin")})
    st = mb_reboot(R, 150, lambda s: on_base(s, healthy=True))[0]
    ctx.rec(cid, "reboot -> crash count 0, on_base", crash_guard(st).get("count") == 0 and crash_guard(st).get("tripped") is False,
            crash_guard(st))
    mb_ready_crash(ctx)
    r, st = mb_crash(R, True, 150, up)
    c1 = crash_guard(st)
    mb_ready_crash(ctx)
    r, st = mb_crash(R, True, 150, lambda s: bool(bs(s)))
    c2 = crash_guard(st)
    ctx.rec(cid, "selcrash sw twice -> count 1, then tripped", c1.get("count") == 1 and c1.get("tripped") is False
            and c2.get("tripped") is True, {"first": c1, "second": c2, "last_restart": lr_cause(st)})
    st = mb_reboot(R, 150, lambda s: on_base(s, healthy=True))[0]
    ctx.rec(cid, "reboot -> clean (count 0, on_base)", crash_guard(st).get("count") == 0 and crash_guard(st).get("tripped") is False,
            crash_guard(st))


def mb_f12(ctx, cid):
    n0 = len(RESULTS)
    x = os.environ.pop("HIL_XIAO_COM", None)     # COM5 only here: the XIAO belongs to tier two
    try:
        g_validate_morse()
    except Exception as e:  # noqa: BLE001 (the remote cases below still run)
        record(f"multibase {ctx.tier} {cid} g_validate_morse aborted", False, f"{type(e).__name__}: {e}")
    finally:
        if x is not None:
            os.environ["HIL_XIAO_COM"] = x
    fails = [r[0] for r in RESULTS[n0:] if r[1] == "FAIL"]
    ctx.rec(cid, "g_validate_morse on COM5 (config check when the firmware has it)", not fails,
            {"results": len(RESULTS) - n0, "failed": fails})
    mb_remote_cases(ctx, cid, ctx.R, "rc32", "morse")


def mb_f13(ctx, cid):
    R, A = ctx.R, ctx.a_bssid
    st0 = mb_healthy_a(ctx)
    d, tr, down = delta_u(R, st0), Track(), []

    def extra(s):
        if not (s.get("halow") or {}).get("connected") or not (s.get("wan") or {}).get("up"):
            down.append(s["sys"]["uptime"])
        return ""
    tr.extra = extra
    r = R.serial_reply("halowtest qdrop")
    st, _, ok = poll_u(R, lambda s: d(s)["queue_drops"] >= 1, 10, tr)
    st = watch_u(R, 10, tr)
    ctx.rec(cid, "halowtest qdrop -> queue_drops +1, halow.connected stays true, WAN up",
            r.startswith("OK") and ok and not down and not tr.bad,
            {"reply": r, "queue_drops delta": d(st)["queue_drops"], "down at": down[:5], "violations": tr.bad[:5]})
    bclear(R)
    st0 = mb_healthy_a(ctx)
    lf0, tr = bs(st0).get("last_fail"), Track()
    t_inj = R.st()["sys"]["uptime"]
    r = R.serial_reply("halowtest qdrop 2")
    bfault(R, "current", "link", 60)
    st, el, ok = poll_u(R, lambda s: not (s.get("halow") or {}).get("connected"), 3 + MB_SLACK, tr)
    ctx.rec(cid, "qdrop 2 + link fault -> halow.connected false within 3 s (the link reconcile)", r.startswith("OK") and ok,
            {"reply": r, "seen after s": round(el, 1)})
    st, _, ok = poll_u(R, lambda s: last_fail_new(s, lf0, "link"), ctx.fail_s + 10 + MB_SLACK, tr)
    ctx.rec(cid, "the selector sees LINK", ok, bs(st).get("last_fail"))
    mb_wait_uptime(R, t_inj + 60, tr)
    left = bs(R.st()).get("pin_left_s") or 0
    st, el, ok = poll_u(R, lambda s: on_base(s, A), left + 60 + MB_SLACK, tr)
    ctx.rec(cid, "after the fault expires: on_base on A", ok and not tr.bad, {"took s": round(el, 1), "violations": tr.bad[:5]})


def mb_f14(ctx, cid):
    R = ctx.R
    up = lambda s: bool(bs(s)) and bs(s).get("state") != "off"   # noqa: E731
    mb_ready_crash(ctx)
    st = mb_crash(R, False, 150, up)[1]
    c1 = crash_guard(st)
    st, el, ok = poll_u(R, lambda s: crash_guard(s).get("count") == 0, ctx.k["guard_clear_s"] + 150, Track(), period=5)
    mb_ready_crash(ctx)
    st = mb_crash(R, False, 150, up)[1]
    c3 = crash_guard(st)
    ctx.rec(cid, "selcrash -> count 1; 600 s of active uptime -> 0; selcrash -> count 1, not tripped",
            c1.get("count") == 1 and ok and c3.get("count") == 1 and c3.get("tripped") is False,
            {"after crash 1": c1, "cleared after s": round(el, 1) if ok else None, "after crash 2": c3})
    st = mb_reboot(R, 150, lambda s: on_base(s, healthy=True))[0]
    ctx.rec(cid, "reboot -> clean", crash_guard(st).get("count") == 0, crash_guard(st))


# --- tier e0c: the BASE selector and F2's uplinks together on COM5 rc32-heltec, the Wi-Fi backup
# joined to A's AP
def mb_tier_e0c():
    ctx = MbCtx("e0c", "")
    R, A = MbUnit("R", REMOTE.com), MbUnit("A", BASE.com)
    ctx.R, ctx.A = R, A
    st = mb_preflight(R, "rc32", "heltec", "rc32-heltec")
    if ((st.get("sys") or {}).get("caps") or {}).get("max_uplinks", 1) < 2:
        raise MbSkip("COM5's firmware runs one uplink (caps.max_uplinks): e0c needs F2's engine (rc32-heltec)")
    mb_preflight(A, "rc32", "heltec", "rc32-heltec", selector=False)
    ctx.a_bssid, sa = mb_base_ap(A)
    base_ch, base_ssid = (sa.get("wifi") or {}).get("ap_channel", 6), (sa.get("wifi") or {}).get("ap_ssid", "")
    if not base_ssid:
        raise MbSkip("A reports no Wi-Fi AP SSID (wifi.ap_ssid): the Wi-Fi backup has nothing to join")
    c = mb_config(R)
    ctx.snap["R"] = c
    # without the phone there is no internet check before the setup: inet_probe "off" unless
    # HIL_MB_ONLINE=1 says A's uplink reaches the internet (with "auto", two uplinks probe the
    # internet and healthy_pair never holds without it). The Wi-Fi backup's password is
    # HIL_BASE_AP_PASS, as in g_multiwan.
    online = os.environ.get("HIL_MB_ONLINE") == "1"
    setup = mw_remote_setup(base_ch, base_ssid, online)
    setup = mb_merge(setup, {"halow": {"mode": "sta", "bases": [ctx.a_bssid, MB_GHOST, "", ""], "base_names": ["A", "ghost", "", ""],
                                       "fail_s": ctx.fail_s, "bases_only": False, "failback": False}})
    w = setup.get("wan") or {}
    ctx.probe_s, fail_n, ok_n, failback_s = w.get("probe_s", 5), w.get("fail_n", 3), w.get("ok_n", 3), w.get("failback_s", 60)
    rest = lambda s: healthy_pair(s) and on_base(s, ctx.a_bssid, healthy=True)   # noqa: E731
    try:
        ctx.changed.add("R")
        try:
            st = mb_apply(R, setup, 180, rest, "both uplinks healthy, HaLow active, on_base on A")[0]
        except Exception as e:  # noqa: BLE001
            ctx.rec("setup", "F2 REMOTE setup plus the BASE list", False, f"{type(e).__name__}: {e}")
            return
        ctx.take_k(st)
        ctx.run("a", "scan while healthy", lambda: mb_e0c_a(ctx, rest))
        ctx.run("b", "gateway fault on A", lambda: mb_e0c_b(ctx, rest, fail_n, ok_n, failback_s))
        ctx.run("c", "F2 link hold", lambda: mb_e0c_c(ctx, rest))
        if ctx.slow:
            ctx.run("d", "HaLow not the top uplink: no stuck reboot", lambda: mb_e0c_d(ctx, rest))
        else:
            ctx.rec("d", "HaLow not the top uplink: no stuck reboot", "SKIP", "set HIL_MB_SLOW=1 (about 20 min)")
    finally:
        mb_e0c_teardown(ctx)


def mb_e0c_teardown(ctx):
    """F2's REMOTE restore (as g_multiwan's teardown) plus the BASE list cleared; no phone steps."""
    R = ctx.R
    if "R" not in ctx.changed:
        return
    for cmd in ("uplink fault halow none", "uplink fault wifi none", "uplink use auto", "halow base clear all"):
        try:
            R.serial_reply(cmd)
        except Exception:  # noqa: BLE001
            pass
    patch = mb_merge(mw_remote_restore(), {"halow": {"bases": MB_EMPTY4, "base_names": MB_EMPTY4, "fail_s": 40,
                                                     "bases_only": False, "failback": False}})
    try:
        mb_apply(R, patch, 180, halow_up, "HaLow up after the teardown")
        ctx.rec("teardown", "R back to one uplink, bases cleared", True)
    except Exception as e:  # noqa: BLE001
        ctx.rec("teardown", "R back to one uplink, bases cleared", False, f"{type(e).__name__}: {e}")


def mb_e0c_a(ctx, rest):
    R = ctx.R
    st0 = wait_u(R, rest, 150, "the resting state")[0]
    d, lf0, pr0 = delta_u(R, st0), bs(st0).get("last_fail"), probe_of(st0).get("paused_rounds") or 0
    states = set()

    def extra(s):
        states.add(ul(s, "halow").get("state"))
        return ""
    tr = Track(extra=extra)
    ls, r = mb_scan(R, ctx.k["scan_s"] + 15, tr)
    st = wait_u(R, lambda s: bs(s).get("health") == "ok", 20, "health ok after the scan", tr)[0]
    dd = d(st)
    ctx.rec("a", "scan while healthy: no switch, F2's HaLow stays healthy, no failure",
            bool(ls) and ls.get("state") == "ok" and dd["switches"] == 0 and states <= {"healthy"}
            and bs(st).get("last_fail") == lf0 and not tr.bad,
            {"reply": r, "last_scan": ls, "F2 halow states": sorted(str(x) for x in states), "deltas": mb_nz(dd), "violations": tr.bad[:5]})
    prd = (probe_of(st).get("paused_rounds") or 0) - pr0
    ctx.rec("a", "shared HaLow probe rounds paused during the scan", True if prd > 0 else "INFO",
            {"paused_rounds delta": prd} if prd > 0 else "paused_rounds delta 0: the scan fell between rounds")


def mb_e0c_b(ctx, rest, fail_n, ok_n, failback_s):
    R, A, G = ctx.R, ctx.a_bssid, MB_GHOST
    bclear(R)
    st0 = wait_u(R, rest, 150, "the resting state")[0]
    n0, tr = switches(st0), Track()
    t_inj = R.st()["sys"]["uptime"]
    secs = 120
    bfault(R, "current", "gw", secs)
    lim = fail_n * ctx.probe_s + ctx.probe_s + 5
    st, _, ok = poll_u(R, lambda s: switched(s, n0, "wifi"), lim + 2 * MB_SLACK, tr)
    ctx.rec("b", f"F2 moves to Wi-Fi within fail_n*probe_s + probe_s + 5 = {lim} s (the BASE fault swallows the shared probes)",
            ok and st["sys"]["uptime"] - t_inj <= lim + 1, {"s": (st["sys"]["uptime"] - t_inj) if st else None, "last_switch": last_switch(st or {})})
    st, _, ok = poll_u(R, lambda s: bs(s).get("state") == "no_candidate" or mac(bs(s).get("pin")) == G,
                       ctx.k["scan_tries"] * (ctx.k["scan_s"] + ctx.probe_s + 2) + ctx.fail_s + 20, tr)
    branch = "no_candidate" if bs(st).get("state") == "no_candidate" else ("ghost pin" if ok else None)
    ctx.rec("b", "the selector: no_candidate, or the ghost pin path", True if branch == "no_candidate" else ("INFO" if branch else False),
            {"branch": branch, "last_fail": bs(st).get("last_fail"), "last": mb_brief(st)})
    st = mb_wait_uptime(R, t_inj + secs, tr)
    extra_s = (bs(st).get("pin_left_s") or 0) if branch == "ghost pin" else 0
    lim2 = ok_n * ctx.probe_s + failback_s + 30 + extra_s
    st, el, ok = poll_u(R, lambda s: (s.get("wan") or {}).get("iface") == "halow" and on_base(s, A), lim2 + MB_SLACK, tr)
    ctx.rec("b", f"after the fault expires F2 fails back to HaLow within ok_n*probe_s + failback_s + 30 = {lim2} s",
            ok and not tr.bad, {"took s": round(el, 1), "violations": tr.bad[:5]})


def mb_e0c_c(ctx, rest):
    R, A = ctx.R, ctx.a_bssid
    bclear(R)
    st0 = wait_u(R, rest, 150, "the resting state")[0]
    d, lf0, tr = delta_u(R, st0), bs(st0).get("last_fail"), Track()
    uplink_cmd("fault halow link 30", R)
    st, el, ok = poll_u(R, lambda s: bs(s).get("state") == "held", 3 + MB_SLACK, tr)
    ctx.rec("c", "uplink fault halow link -> state held within 3 s", ok, {"seen after s": round(el, 1), "last": mb_brief(st)})
    held_st = st
    st, _, rel = poll_u(R, lambda s: bs(s).get("state") not in ("held", None), 30 + 15, tr)
    after_hold = len(tr.states)
    st, el, ok = poll_u(R, lambda s: on_base(s, A, healthy=True), ctx.k["pin_s"] + MB_SLACK + 15, tr)
    seq = tr.states[max(0, after_hold - 1):]
    dd = d(st)
    blk = [(x.get("bssid"), x.get("bl_why")) for x in bs(st).get("cands") or [] if x.get("bl_s") or x.get("bl_why")]
    ctx.rec("c", "release -> pinned_wait -> on_base; no blacklist entry, no move, no refused retarget",
            rel and ok and set(seq) <= {"pinned_wait", "assoc_wait", "on_base"} and not blk and dd["moves"] == 0
            and dd["retarget_fails"] == 0 and not tr.bad,
            {"states after the hold": seq, "blacklist": blk, "deltas": mb_nz(dd), "held": mb_brief(held_st), "violations": tr.bad[:5]})
    st = watch_u(R, ctx.fail_s, tr)
    ctx.rec("c", "no last_fail within fail_s after on_base", bs(st).get("last_fail") == lf0, bs(st).get("last_fail"))


def mb_e0c_d(ctx, rest):
    R, A = ctx.R, ctx.a_bssid
    try:
        mb_apply(R, {"wan": {"order": ["eth", "wifi", "halow"]}}, 180,
                 lambda s: on_base(s, A, healthy=True) and ul(s, "wifi").get("state") == "healthy", "Wi-Fi healthy, on_base on A")
        bclear(R)
        mx, tr = [0], Track()

        def extra(s):
            w = wd_of(s)
            mx[0] = max(mx[0], w.get("stuck_s") or 0)
            return f"reboot_in_s {w.get('reboot_in_s')}" if w.get("reboot_in_s") is not None else ""
        tr.extra = extra
        t_inj = R.st()["sys"]["uptime"]
        bfault(R, "all", "gw", 900)
        mb_wait_uptime(R, t_inj + 900, tr)
        ctx.rec("d", "wd.stuck_s passes 600 while reboot_in_s stays null; no reboot in 900 s", mx[0] >= 600 and not tr.bad,
                {"max stuck_s": mx[0], "violations": tr.bad[:5]})
    finally:
        try:
            R.serial_reply("halow base clear all")
        except Exception:  # noqa: BLE001
            pass
        mb_apply(R, {"wan": {"order": ["eth", "halow", "wifi"]}}, 180, rest, "the resting state with the order restored")


# --- tiers two (R = the XIAO) and h (R = a third RC32): A = COM18 and B = COM5 are the BASEs
def mb_b_upstream(ca, sa):
    """B's static settings on A's upstream network: A's own when its Wi-Fi uplink is static, else what
    A's status shows for that WAN."""
    w = ((ca.get("wan") or {}).get("ifs") or {}).get("wifi") or {}
    if w.get("dhcp") is False and w.get("gw"):
        return {"mask": w.get("mask") or "255.255.255.0", "gw": w["gw"], "dns1": w.get("dns1") or w["gw"]}
    s = sa.get("wan") or {}
    if s.get("iface") == "wifi" and s.get("gw"):
        return {"mask": s.get("mask") or "255.255.255.0", "gw": s["gw"], "dns1": s.get("dns1") or s["gw"]}
    raise MbSkip("cannot derive B's upstream settings: A's Wi-Fi uplink is neither static nor up")


def mb_lists(U, rname):
    """U's console client list has rname as a unit under U (parent = U); None when U does not answer."""
    try:
        k = U.serial_json("clients")
    except Exception:  # noqa: BLE001
        return None
    return any(u.get("name") == rname and u.get("parent") == k.get("self") for u in k.get("units") or [])


def mb_wait_lists(U, rname, want, timeout):
    """Poll U's client list until it lists rname (want True) or not (want False); (ok, seconds)."""
    t0 = time.time()
    while True:
        if mb_lists(U, rname) is want:
            return True, time.time() - t0
        if time.time() - t0 > timeout:
            return False, time.time() - t0
        time.sleep(3)


def mb_ping(ctx, host, count=10):
    """R's /api/ping (count <= 10; it blocks R's loop task, so only before an injection or after
    on_base). Returns the reply JSON."""
    if ctx.R.http is None:
        raise MbBlocked("needs HTTP to R (tier h: HIL_MB_H_URL)")
    return ctx.R.get(f"/api/ping?host={host}&count={min(count, 10)}", timeout=20 + 3 * count).json()


def mb_on_any(s):
    return on_base(s, healthy=True)


def mb_tier_two(tier):
    ctx = MbCtx(tier, "M")
    if tier == "h":
        hcom = os.environ.get("HIL_MB_HELTEC_COM")
        if not hcom:
            raise MbSkip("needs a third RC32 (none on this bench yet): set HIL_MB_HELTEC_COM (and HIL_MB_H_URL for the HTTP legs)")
        R = MbUnit("H", hcom, url=os.environ.get("HIL_MB_H_URL"))
        board, backend, image, ram_key, usb = "rc32", "heltec", "rc32-heltec", "rc32/heltec/remote-single", False
    else:
        xcom = os.environ.get("HIL_XIAO_COM", "COM22")
        R = MbUnit("R", xcom, url=f"http://{usb_router_ip(xcom)}",
                   http_status=True)
        board, backend, image, ram_key, usb = "xiao", "morse", "xiao-morse", "xiao/morse/remote-usb", True
    A, B = MbUnit("A", BASE.com), MbUnit("B", REMOTE.com)
    ctx.R, ctx.A, ctx.B = R, A, B
    ctx.morse = backend == "morse"
    mb_preflight(A, "rc32", "heltec", "rc32-heltec")
    mb_preflight(B, "rc32", "heltec", "rc32-heltec")
    sr = mb_preflight(R, board, backend, image, http=tier == "two")
    ctx.a_bssid, sa = mb_base_ap(A)
    ca, cb, cr = mb_config(A), mb_config(B), mb_config(R)
    ctx.snap.update(A=ca, B=cb, R=cr)
    up_ssid = (ca.get("wifi") or {}).get("sta_ssid") or ""
    up_pass = secret(os.environ.get("HIL_UPLINK_PASS") or (ca.get("wifi") or {}).get("sta_pass") or "")
    if not up_ssid:
        raise MbSkip("A has no Wi-Fi client uplink (wifi.sta_ssid) for B to share")
    bnet = mb_b_upstream(ca, sa)
    b_ip = os.environ.get("HIL_MB_B_IP", "192.168.8.251")
    ctx.r_name, ctx.r_mac = (sr.get("sys") or {}).get("hostname"), mac((sr.get("halow") or {}).get("mac"))
    ctx.probe_s = (cr.get("wan") or {}).get("probe_s") or 5
    ctx.halow_creds = ((ca.get("halow") or {}).get("ssid"), (ca.get("halow") or {}).get("pass"))
    ctx.def_creds = mb_factory_halow_creds()
    ctx.online = {"A": False, "B": False}
    try:
        try:
            ctx.changed.add("A")
            mb_apply(A, {"halow": {"lan": {"dhcp_start": "192.168.150.100", "dhcp_end": "192.168.150.149"}}}, 120,
                     lambda s: (s.get("halow") or {}).get("started"), "A's HaLow AP back with the pool .100-.149")
            ctx.changed.add("B")
            bpatch = {"halow": {"mode": "ap", "channel": 44, "bw": 8,
                                "lan": {"ip": "192.168.150.1", "mask": "255.255.255.0", "dhcp": True,
                                        "dhcp_start": "192.168.150.150", "dhcp_end": "192.168.150.199"}},
                      "wifi": {"mode": "sta", "sta_ssid": up_ssid, "sta_pass": up_pass},
                      "wan": {"ifs": {"wifi": {"dhcp": False, "ip": b_ip, **bnet}}},
                      "eth": REMOTE_ETH, "sys": {"dns_proxy": True}}
            stb = mb_apply(B, bpatch, 150, lambda s: (s.get("halow") or {}).get("mode") == "ap"
                           and mac((s.get("halow") or {}).get("bssid")) not in ("", MB_ZERO), "B up as a HaLow AP")[0]
            ctx.b_bssid = mac(stb["halow"]["bssid"])
            ctx.unit_of = {ctx.a_bssid: A, ctx.b_bssid: B}
            stb, _, ctx.b_up = poll_u(B, lambda s: (s.get("wan") or {}).get("up") and s["wan"].get("ip") == b_ip, 60)
            if not ctx.b_up:
                ctx.rec("setup", "B's upstream (Wi-Fi client of A's uplink network)", "BLOCKED",
                        f"not up at {b_ip}: the internet cases through B are BLOCKED ({mb_brief(stb)})")
            ctx.changed.add("R")
            rpatch = {"halow": {"mode": "sta", "bases": [ctx.a_bssid, ctx.b_bssid, MB_GHOST, ""], "base_names": ["A", "B", "ghost", ""],
                                "fail_s": ctx.fail_s, "failback": False, "bases_only": False},
                      "wan": {"inet_probe": "off"}, "sys": {"dns_proxy": True, "wan_watchdog_min": 0}}
            if usb:
                rpatch["usb"] = {"offer_gateway": False}
            st = mb_apply(R, rpatch, 180, lambda s: on_base(s, ctx.a_bssid, healthy=True), "R on_base on A")[0]
            ctx.take_k(st)
            ctx.ram0 = dict(st.get("mem") or {})
        except Exception as e:  # noqa: BLE001
            ctx.rec("setup", "A's pool, B as a BASE, R listing A, B and the ghost", False, f"{type(e).__name__}: {e}")
            return
        cases = [("M1", "steady state", mb_m1), ("M2", "link failover", mb_m2), ("M3", "no return", mb_m3), ("M4", "BASE blip", mb_m4),
                 ("M5", "HTTP switch", mb_m5), ("M6", "scans", mb_m6), ("M7", "pin timeout", mb_m7),
                 ("M8", "gateway fault scoped to one BASE", mb_m8), ("M9", "internet failover", mb_m9),
                 ("M10", "both BASEs without internet", mb_m10), ("M11", "static IP across a move", mb_m11),
                 ("M12", "all links gone", mb_m12), ("M13", "listed BASEs only", mb_m13), ("M14", "failback", mb_m14),
                 ("M15", "RTC last-good", mb_m15), ("M16", "flap limiter", mb_m16),
                 ("M17", "single-BASE regression", lambda c, i: mb_m17(c, i, ram_key, usb)),
                 ("M18", "remote validate cases", lambda c, i: mb_remote_cases(c, i, c.R, board, backend))]
        if ctx.slow:
            cases += [("S1", "stuck reboot and boot rotation", mb_s1), ("S2", "real outage of both BASEs", mb_s2),
                      ("S3", "default fail_s 40", mb_s3), ("S4", "strike doubling", mb_s4), ("S5", "stress", mb_s5)]
        else:
            ctx.rec("S1-S5", "slow cases", "SKIP", "set HIL_MB_SLOW=1 (about 90 min)")
        only = {x.strip().upper() for x in os.environ.get("HIL_MB_ONLY", "").split(",") if x.strip()}
        for cid, what, fn in cases:
            if only and cid.upper() not in only:
                continue
            ctx.run(cid, what, lambda fn=fn, cid=cid: fn(ctx, cid))
    finally:
        mb_two_teardown(ctx)


def mb_two_teardown(ctx):
    """From the in-memory snapshots: R first (so it stops pinning B), then B back to a REMOTE, then A;
    then wait (phoneless) for B and R to associate again."""
    R, A, B = ctx.R, ctx.A, ctx.B
    out = {}
    if "R" in ctx.changed:
        c = ctx.snap["R"]
        try:
            R.serial_reply("halow base clear all")
        except Exception:  # noqa: BLE001
            pass
        w, sc = c.get("wan") or {}, c.get("sys") or {}
        p = {"halow": {"bases": MB_EMPTY4, "base_names": MB_EMPTY4, "fail_s": 40, "failback": False, "bases_only": False},
             "sys": {k: sc[k] for k in ("dns_proxy", "wan_watchdog_min") if k in sc},
             "wan": {"inet_probe": w.get("inet_probe", "auto")}}
        if (w.get("ifs") or {}).get("halow"):
            p["wan"]["ifs"] = {"halow": w["ifs"]["halow"]}
        if "usb" in c:
            p["usb"] = {"offer_gateway": (c.get("usb") or {}).get("offer_gateway")}
        try:
            mb_apply(R, p, 180)
            out["R"] = True
        except Exception as e:  # noqa: BLE001
            out["R"] = f"{type(e).__name__}: {e}"
    if "B" in ctx.changed:
        c = ctx.snap["B"]
        p = {"halow": {k: c["halow"][k] for k in ("mode", "channel", "bw", "lan") if k in c.get("halow", {})},
             "wifi": {k: c["wifi"][k] for k in ("mode", "sta_ssid", "sta_pass") if k in c.get("wifi", {})},
             "eth": c.get("eth", REMOTE_ETH), "sys": {"dns_proxy": (c.get("sys") or {}).get("dns_proxy", True)}}
        # both blocks: B's single WAN moves from Wi-Fi back to HaLow here, and a block the patch does
        # not give moves along with it (config.cpp), so without wan.ifs.halow B's HaLow would inherit
        # the static Wi-Fi address of the tier (seen: e0 then probed 192.168.8.1 over HaLow)
        ifs = {k: v for k, v in (((c.get("wan") or {}).get("ifs")) or {}).items() if k in ("halow", "wifi") and v}
        if ifs:
            p["wan"] = {"ifs": ifs}
        try:
            mb_apply(B, p, 150)
            out["B"] = True
        except Exception as e:  # noqa: BLE001
            out["B"] = f"{type(e).__name__}: {e}"
    if "A" in ctx.changed:
        c = ctx.snap["A"]
        p = {"halow": {k: c["halow"][k] for k in ("mode", "lan") if k in c.get("halow", {})}}
        if ((c.get("wan") or {}).get("ifs") or {}).get("wifi"):
            p["wan"] = {"ifs": {"wifi": c["wan"]["ifs"]["wifi"]}}
        try:
            mb_apply(A, p, 150, lambda s: (s.get("halow") or {}).get("started"))
            out["A"] = True
        except Exception as e:  # noqa: BLE001
            out["A"] = f"{type(e).__name__}: {e}"
    if "B" in ctx.changed:      # a HaLow client of A again
        out["B associated"] = poll_u(B, halow_up, 180)[2]
    if "R" in ctx.changed:
        out["R associated"] = poll_u(R, halow_up, 180)[2]
    ctx.rec("teardown", "A, B and R restored from the snapshots", all(v is True for v in out.values()), out)


def mb_m1(ctx, cid):
    R, A, B, G = ctx.R, ctx.a_bssid, ctx.b_bssid, MB_GHOST
    st = wait_u(R, lambda s: on_base(s, A, healthy=True), 150, "on_base on A")[0]
    have = {mac(c.get("bssid")) for c in bs(st).get("cands") or []}
    ctx.rec(cid, "on_base on A; cands A, B and the ghost", {A, B, G} <= have, {"cands": sorted(have), "last": mb_brief(st)})
    mb_keys_check(ctx, cid, st)
    mb_default_creds_check(ctx, cid, st)
    if ctx.R.http is None:
        ctx.rec(cid, "pings over R's API", "BLOCKED", "no HTTP to R (tier h: HIL_MB_H_URL)")
        return
    p0 = probe_of(st)
    pings = [mb_ping(ctx, "192.168.150.1", 10) for _ in range(2)]
    p1 = probe_of(R.st())
    ctx.rec(cid, "P0: ping the BASE x20, probe sent / ok", "INFO",
            {"ping": [(j.get("recv"), j.get("sent"), j.get("avg")) for j in pings],
             "probe": {"sent": (p1.get("sent") or 0) - (p0.get("sent") or 0), "ok": (p1.get("ok") or 0) - (p0.get("ok") or 0)}})
    j = mb_ping(ctx, "1.1.1.1", 2)
    ctx.online["A"] = bool(j.get("ok") and j.get("recv"))
    ctx.rec(cid, "online_A (ping 1.1.1.1 through A)", "INFO", {"online_A": ctx.online["A"], "reply": j})


def mb_m2(ctx, cid):
    R, A, B = ctx.R, ctx.a_bssid, ctx.b_bssid
    st0 = wait_u(R, lambda s: on_base(s, A, healthy=True), 150, "on_base on A")[0]
    d, tr, ip0 = delta_u(R, st0), Track(), halow_ip(st0)
    t_inj = R.st()["sys"]["uptime"]
    ctx.A.serial_apply({"halow": {"mode": "off"}}, wait=1)
    st, el, ok = poll_u(R, lambda s: on_base(s, B), 150, tr)
    b, dd = bs(st), d(st)
    lm, ua = b.get("last_move") or {}, b.get("unassoc_at_s") or 0
    ctx.rec(cid, "A's HaLow off -> R moves to B: failovers +1, why link, fail_at_s - unassoc_at_s <= fail_s + 2",
            ok and dd["failovers"] == 1 and lm.get("why") == "link" and (lm.get("fail_at_s") or 0) - ua <= ctx.fail_s + 2 and not tr.bad,
            {"took s": round(el, 1), "last_move": lm, "deltas": mb_nz(dd), "violations": tr.bad[:5]})
    ctx.rec(cid, "P0: the driver's link-loss detection and the move", "INFO",
            {"unassoc_at_s - t_inject": ua - t_inj, "took_ms": lm.get("took_ms"), "ip before": ip0, "ip after": halow_ip(st or {})})
    if ok and R.http is not None:
        j = mb_ping(ctx, "192.168.150.1", 4)
        ctx.rec(cid, "ping the BASE after on_base", bool(j.get("recv")), j)
    lok, el = mb_wait_lists(ctx.B, ctx.r_name, True, 45)
    ctx.rec(cid, "B's client list has R within 45 s", lok, {"s": round(el, 1)})


def mb_m3(ctx, cid):
    R, B = ctx.R, ctx.b_bssid
    mb_apply(ctx.A, {"halow": {"mode": "ap"}}, 120, lambda s: (s.get("halow") or {}).get("started"), "A's HaLow AP back")
    st0 = R.st()
    d, tr = delta_u(R, st0), Track()
    st = watch_u(R, 180, tr)
    ctx.rec(cid, "A back: 180 s later R is still on B, no move", on_base(st, B) and d(st)["moves"] == 0 and not tr.bad,
            {"deltas": mb_nz(d(st)), "last": mb_brief(st), "violations": tr.bad[:5]})


def mb_m4(ctx, cid):
    R = ctx.R
    st0 = R.st()
    was, tr = mac(bs(st0).get("bssid")), Track()
    try:
        ctx.B.serial("reboot", wait=0.5)
    except Exception:  # noqa: BLE001
        pass
    poll_u(R, lambda s: not on_base(s), 30, tr)
    st, el, ok = poll_u(R, lambda s: on_base(s, healthy=True), 150, tr)
    ctx.rec(cid, "B reboots: invariants hold, on_base within 150 s", ok and not tr.bad,
            {"took s": round(el, 1), "violations": tr.bad[:5]})
    ctx.rec(cid, "stayed on B or moved", "INFO", {"was": was, "now": bs(st).get("bssid"), "states": tr.states})
    poll_u(ctx.B, lambda s: (s.get("halow") or {}).get("started"), 120)


def mb_m5(ctx, cid):
    R, A, B = ctx.R, ctx.a_bssid, ctx.b_bssid
    if R.http is None:
        raise MbBlocked("needs HTTP to R (tier h: HIL_MB_H_URL)")
    wait_u(R, lambda s: on_base(s, healthy=True), 150, "on_base")
    r = R.post("/api/halow/switch?to=1")
    st, el, ok = poll_u(R, lambda s: on_base(s, A), 60 + MB_SLACK, Track())
    ctx.rec(cid, "to=1 -> 200, on A within 60 s, manual true", r.status_code == 200 and ok and bs(st).get("manual") is True,
            {"reply": f"{r.status_code} {r.text[:120]}", "took s": round(el, 1)})
    for to, code, needle in (("9", 400, "to must be"), ("zz", 400, "to must be"), ("4", 409, "BASE 4 is empty")):
        rr = R.post(f"/api/halow/switch?to={to}")
        ctx.rec(cid, f"to={to} -> {code} {needle!r}", rr.status_code == code and needle in jerr(rr), f"{rr.status_code} {jerr(rr)}")
    rr = R.post("/api/halow/switch?to=auto", csrf=False)
    ctx.rec(cid, "no X-Requested-With -> 400", rr.status_code == 400, f"{rr.status_code} {rr.text[:80]}")
    wait_u(R, lambda s: on_base(s, A, healthy=True), 60, "healthy on A")
    bfault(R, "current", "gw", 60)
    st, _, hit = poll_u(R, lambda s: bs(s).get("state") in ("pinned_wait", "assoc_wait", "probing_alt"),
                        ctx.fail_s + ctx.probe_s + 4 + 2 * MB_SLACK, period=0.2)
    if hit:
        rr = R.post("/api/halow/switch?to=2")
        e = jerr(rr)
        busy = "a BASE move is in progress" in e or "busy: scanning for BASEs" in e
        ctx.rec(cid, "a switch during the forced move or scan -> 409 with a busy text", rr.status_code == 409 and busy,
                {"state": bs(st).get("state"), "reply": f"{rr.status_code} {e}"})
    else:
        ctx.rec(cid, "a switch during the forced move or scan", "INFO", f"window missed ({mb_brief(st)})")
    bclear(R)
    wait_u(R, lambda s: on_base(s, healthy=True), 150, "on_base after clear all")
    if ctx.b_up:
        R.post("/api/halow/switch?to=2")
        wait_u(R, lambda s: on_base(s, B, healthy=True), 90, "healthy on B")
        j = mb_ping(ctx, "1.1.1.1", 2)
        ctx.online["B"] = bool(j.get("ok") and j.get("recv"))
        ctx.rec(cid, "online_B (ping 1.1.1.1 through B)", "INFO", {"online_B": ctx.online["B"], "reply": j})
        R.post("/api/halow/switch?to=1")
        wait_u(R, lambda s: on_base(s, A, healthy=True), 90, "healthy on A")
    else:
        ctx.rec(cid, "online_B", "BLOCKED", "B's upstream did not come up")
    rr = R.post("/api/halow/switch?to=auto")
    ctx.rec(cid, "to=auto -> 200, manual false", rr.status_code == 200 and (rr.json() if rr.status_code == 200 else {}).get("manual") is False,
            f"{rr.status_code} {rr.text[:120]}")


def mb_m6(ctx, cid):
    R, A, B = ctx.R, ctx.a_bssid, ctx.b_bssid
    if R.http is None:
        raise MbBlocked("needs HTTP to R (tier h: HIL_MB_H_URL)")
    # Morse does not report the BSS it is associated to in a scan (the selector treats the current BASE
    # as fresh for the same reason): require the BASE R is NOT on, on its configured channel, and
    # record whether the associated one was listed. A second scan from the other BASE covers both.
    chan = {A: ((ctx.snap["A"].get("halow") or {}).get("channel")), B: 44}

    def async_scan():
        r1 = R.get("/api/scan/halow?async=1&start=1", timeout=15)
        r2 = R.get("/api/scan/halow?async=1&start=1", timeout=15)
        t, last = time.time(), {}
        while time.time() - t < 70:
            last = R.get("/api/scan/halow?async=1", timeout=15).json()
            if last.get("state") in SCAN_DONE:
                break
            time.sleep(2)
        return r1, r2, last, round(time.time() - t, 1)

    def entry(res, b):
        return next((x for x in res if mac(x.get("bssid")) == b), {})

    def scans_until(b, first=None):
        # one 10 s Morse scan can miss a BSS (seen on the bench): up to 3 scans, the hit rate recorded
        runs, hit = [], {}
        for i in range(3):
            r = first if (i == 0 and first) else async_scan()
            res_i = r[2].get("results") or []
            e = entry(res_i, b)
            runs.append([mac(x.get("bssid"))[-5:] for x in res_i])
            if e and not hit:
                hit = e
            if hit:
                return r, hit, runs
        return r, hit, runs

    st = wait_u(R, lambda s: on_base(s, healthy=True), 150, "on_base")[0]
    cur = mac(bs(st).get("bssid"))
    other = B if cur == A else A
    first = async_scan()
    r1, r2 = first[0], first[1]
    (_, _, last, secs), eo, runs1 = scans_until(other, first)
    res = first[2].get("results") or []
    ec = entry(res, cur)
    j1, j2 = (r1.json() if r1.status_code == 200 else {}), (r2.json() if r2.status_code == 200 else {})
    ctx.rec(cid, "async scan: running, a second start -> 200 running, ok within 70 s; the other BASE on its channel in 1 of <= 3 scans",
            j1.get("state") == "running" and r2.status_code == 200 and j2.get("state") == "running" and last.get("state") == "ok"
            and eo.get("channel") == chan[other],
            {"start": [r1.status_code, j1], "again": [r2.status_code, j2], "end": last.get("state"), "cur": cur,
             "other": eo, "expected channel": chan[other], "s": secs, "scans (bssid tails)": runs1})
    ctx.rec(cid, "the associated BASE listed in the async scan", "INFO", {"cur": cur, "entry": ec or None})
    # the second leg: from the other BASE, so both channel mappings are checked on the async path
    bswitch(R, "2" if other == B else "1")
    try:
        wait_u(R, lambda s: on_base(s, other, healthy=True), 90, "healthy on the other BASE")
        (_, _, last2, secs2), e2, runs2 = scans_until(cur)
        ctx.rec(cid, "async scan from the other BASE: the first one listed on its channel in 1 of <= 3 scans",
                last2.get("state") == "ok" and e2.get("channel") == chan[cur],
                {"end": last2.get("state"), "entry": e2, "expected channel": chan[cur], "s": secs2,
                 "scans (bssid tails)": runs2})
    finally:
        bswitch(R, "auto")
    g0 = scan_gen(R.st())
    r = bscan(R)
    rr = R.get("/api/scan/halow?async=1&start=1", timeout=15)
    ctx.rec(cid, "an async start while the selector scans -> 409", r.startswith("OK") and rr.status_code == 409,
            {"selector scan": r, "reply": f"{rr.status_code} {jerr(rr)}"})
    poll_u(R, lambda s: scan_done(s, g0), 45)
    j = R.get("/api/scan/halow", timeout=75).json()
    res = j.get("results") or []
    keys = {"ssid", "bssid", "rssi", "noise", "channel", "security", "bw", "freq_khz"}
    ctx.rec(cid, "the legacy GET: the 1.2.0 key set plus bw / freq_khz", bool(res) and all(keys <= set(x) for x in res),
            {"n": len(res), "bssids": [mac(x.get("bssid")) for x in res],
             "missing": sorted(keys - set(res[0])) if res else None, "error": j.get("error")})


def mb_m7(ctx, cid):
    R, G = ctx.R, MB_GHOST
    st0 = wait_u(R, lambda s: on_base(s, healthy=True), 150, "on_base")[0]
    d, tr = delta_u(R, st0), Track()
    if R.http is not None:     # to=3 over the API; the console's `switch 3` on tier h without HTTP
        rr = R.post("/api/halow/switch?to=3")
        r, started = f"{rr.status_code} {rr.text[:120]}", rr.status_code == 200
    else:
        r = bswitch(R, "3")
        started = r.startswith("OK")
    st, el, ok = poll_u(R, lambda s: d(s)["pin_fails"] >= 1 and on_base(s) and mac(bs(s).get("bssid")) != G,
                        ctx.k["pin_s"] + 60 + MB_SLACK, tr)
    ctx.rec(cid, "switch 3 (the ghost) -> pin_fails +1, back on a real BASE within pin_s + 60 s, manual false",
            started and ok and bs(st).get("manual") is False and not tr.bad,
            {"reply": r, "took s": round(el, 1), "now": bs(st).get("bssid"), "violations": tr.bad[:5]})


def mb_m8(ctx, cid):
    R = ctx.R
    bclear(R)
    st0 = wait_u(R, lambda s: on_base(s, healthy=True), 150, "on_base")[0]
    old = mac(bs(st0).get("bssid"))
    d, tr = delta_u(R, st0), Track()
    t_inj = R.st()["sys"]["uptime"]
    bfault(R, "current", "gw", 120)
    st, _, ok = poll_u(R, lambda s: d(s)["moves"] >= 1 and mac(bs(s).get("pin")) != old, 150, tr)
    lm = bs(st).get("last_move") or {}
    lim = ctx.fail_s + ctx.probe_s + 4 + (lm.get("scan_ms") or 0) / 1000 + (lm.get("scans") or 0) * (ctx.probe_s + 2)
    ctx.rec(cid, "a move with why gw within fail_s + probe_s + 4 + the failover scans",
            ok and lm.get("why") == "gw" and (lm.get("at_s") or 0) - t_inj <= lim,
            {"at_s - t_inject": (lm.get("at_s") or 0) - t_inj, "limit": round(lim, 1), "last_move": lm})
    new = mac(lm.get("to"))
    st, _, ok = poll_u(R, lambda s: on_base(s, new, healthy=True), 60 + MB_SLACK, tr)
    oc = cand(st, old)
    ctx.rec(cid, "on_base on the new BASE with health ok within 60 s; the old one blacklisted (gw, strikes 1)",
            ok and st["sys"]["uptime"] - (lm.get("at_s") or 0) <= 60 + MB_SLACK and oc.get("bl_why") == "gw" and oc.get("strikes") == 1
            and not tr.bad, {"old": {k: oc.get(k) for k in ("bl_s", "bl_why", "strikes")}, "violations": tr.bad[:5]})
    un, uo = ctx.unit_of.get(new), ctx.unit_of.get(old)
    if un is not None and uo is not None:
        l1, e1 = mb_wait_lists(un, ctx.r_name, True, 45)
        l2, e2 = mb_wait_lists(uo, ctx.r_name, False, 60)
        ctx.rec(cid, "the new BASE lists R within 45 s, the old one drops it within 60 s", l1 and l2,
                {"listed after s": round(e1, 1), "dropped after s": round(e2, 1)})


def mb_m9(ctx, cid):
    R, B = ctx.R, ctx.b_bssid
    if not (ctx.online["A"] and ctx.online["B"]):
        raise MbBlocked(f"needs internet through both BASEs (online_A {ctx.online['A']}, online_B {ctx.online['B']})")
    mb_apply(R, {"wan": {"inet_probe": "on"}}, 180, mb_on_any, "on_base with inet_probe on")
    bswitch(R, "2")
    wait_u(R, lambda s: on_base(s, B, healthy=True), 90, "healthy on B")
    bswitch(R, "auto")
    ca = ctx.snap["A"]
    w = ((ca.get("wan") or {}).get("ifs") or {}).get("wifi") or {}
    sa = ctx.A.serial_json("status")
    gw0 = w.get("gw") or (sa.get("wan") or {}).get("gw") or "192.168.8.1"
    dead = gw0.rsplit(".", 1)[0] + ".9"
    if w.get("dhcp") is False:
        patch = {"wan": {"ifs": {"wifi": {"gw": dead}}}}
    else:   # a gw patch alone does nothing on a DHCP uplink: dhcp false, its current address, the dead gateway
        sw = sa.get("wan") or {}
        patch = {"wan": {"ifs": {"wifi": {"dhcp": False, "ip": sw.get("ip"), "mask": sw.get("mask"), "gw": dead,
                                          "dns1": sw.get("dns1") or gw0}}}}
    try:
        mb_apply(ctx.A, patch, 120, lambda s: (s.get("halow") or {}).get("started"), "A's HaLow back with a dead gateway")
        st0 = R.st()
        t0 = st0["sys"]["uptime"]
        r = bswitch(R, "1")
        lim = ctx.k["pin_s"] + ctx.fail_s + ctx.probe_s + 4 + 2 * (ctx.k["scan_s"] + ctx.probe_s + 2)
        st, el, ok = poll_u(R, lambda s: on_base(s, B) and (bs(s).get("last_move") or {}).get("why") == "inet"
                            and ((bs(s).get("last_move") or {}).get("at_s") or 0) >= t0, lim + MB_SLACK, Track())
        ctx.rec(cid, f"A without internet: switch 1 -> R back on B with why inet within {lim} s, manual false",
                r.startswith("OK") and ok and bs(st).get("manual") is False,
                {"reply": r, "took s": round(el, 1), "last_move": bs(st).get("last_move")})
        j = mb_ping(ctx, "1.1.1.1", 2)
        ctx.rec(cid, "internet through B", bool(j.get("recv")), j)
    finally:
        mb_apply(ctx.A, {"wan": {"ifs": {"wifi": w}}} if w else {"wan": {"ifs": {"wifi": {"dhcp": True}}}}, 120,
                 lambda s: (s.get("halow") or {}).get("started"), "A's HaLow back with its gateway restored")


def mb_m10(ctx, cid):
    R = ctx.R
    if not (ctx.online["A"] and ctx.online["B"]):
        raise MbBlocked(f"needs internet through both BASEs (online_A {ctx.online['A']}, online_B {ctx.online['B']})")
    try:
        if (mb_config(R).get("wan") or {}).get("inet_probe") != "on":
            mb_apply(R, {"wan": {"inet_probe": "on"}}, 180, mb_on_any, "on_base with inet_probe on")
        bclear(R)
        st0 = wait_u(R, mb_on_any, 150, "on_base")[0]
        d, flat = delta_u(R, st0), []
        # One lost gateway echo (or the no_candidate re-association) leaves a few seconds without
        # data-ok, so stuck_s may show 1-2 s; what must not happen is a build-up toward the reboot.
        lim, peak, run = 2 * ctx.probe_s + 2, [0], [None]

        def extra(s):
            w = wd_of(s)
            ss, ri, up = w.get("stuck_s") or 0, w.get("reboot_in_s"), s["sys"]["uptime"]
            peak[0] = max(peak[0], ss)
            run[0] = (run[0] if run[0] is not None else up) if ss else None
            if ss > lim or (ri is not None and ri < 600 - lim) or (run[0] is not None and up - run[0] > lim):
                flat.append((up, ss, ri))
            return ""
        tr = Track(extra=extra)
        t_inj = R.st()["sys"]["uptime"]
        bfault(R, "all", "inet", 240)
        st, el, ok = poll_u(R, lambda s: bs(s).get("state") == "no_candidate" and (s.get("halow") or {}).get("connected"), 230, tr)
        st2, _, ok2 = poll_u(R, lambda s: d(s)["reassocs"] >= 1, 20, tr)
        ctx.rec(cid, "both BASEs fail inet: no_candidate, associated, reassocs +1", ok and ok2,
                {"reached after s": round(el, 1), "deltas": mb_nz(d(st2)), "last": mb_brief(st2)})
        mb_wait_uptime(R, t_inj + 240, tr)
        last, el, ok = poll_u(R, mb_on_any, 120, tr)
        ctx.rec(cid, f"stuck_s never builds up (<= {lim} s and back to 0; reboot_in_s null or >= {600 - lim}); "
                "on_base after expiry; no reboot",
                ok and not flat and (wd_of(last).get("stuck_s") or 0) == 0 and not tr.bad,
                {"stuck samples": flat[:5], "max stuck_s": peak[0], "took s": round(el, 1), "violations": tr.bad[:5]})
    finally:
        mb_apply(R, {"wan": {"inet_probe": "off"}}, 180, mb_on_any, "on_base with inet_probe off")


def mb_m11(ctx, cid):
    R = ctx.R
    w0 = (((ctx.snap["R"].get("wan") or {}).get("ifs") or {}).get("halow")) or {"dhcp": True}
    try:
        mb_apply(R, {"wan": {"ifs": {"halow": {"dhcp": False, "ip": "192.168.150.50", "mask": "255.255.255.0",
                                               "gw": "192.168.150.1", "dns1": "192.168.150.1"}}}}, 180, mb_on_any, "on_base with a static IP")
        bclear(R)
        st0 = wait_u(R, mb_on_any, 150, "on_base")[0]
        old, tr = mac(bs(st0).get("bssid")), Track()
        bfault(R, "current", "gw", 90)
        st, el, ok = poll_u(R, lambda s: on_base(s, healthy=True) and mac(bs(s).get("bssid")) != old, 150, tr)
        res = {"ip": halow_ip(st or {}), "took s": round(el, 1)}
        good = ok and halow_ip(st) == "192.168.150.50" and not tr.bad
        if ok and R.http is not None:
            j = mb_ping(ctx, "192.168.150.1", 4)
            res["ping"] = j
            good = good and bool(j.get("recv"))
        ctx.rec(cid, "static 192.168.150.50: a gw move keeps the address and the BASE answers", good, res)
    finally:
        try:
            R.serial_reply("halow base clear all")
        except Exception:  # noqa: BLE001
            pass
        mb_apply(R, {"wan": {"ifs": {"halow": w0}}}, 180, mb_on_any, "on_base with the HaLow address restored")


def mb_m12(ctx, cid):
    R = ctx.R
    bclear(R)
    st0 = wait_u(R, mb_on_any, 150, "on_base")[0]
    d, tr = delta_u(R, st0), Track()
    t_inj = R.st()["sys"]["uptime"]
    # long enough for one full no_candidate cycle: fail_s + two pin waits (B, ghost) + one dwell per
    # listed BASE (cycles counts when the 4th cycle pin is taken) + slack
    secs = 330
    bfault(R, "all", "link", secs)
    mb_wait_uptime(R, t_inj + secs, tr)
    dd = d(R.st())
    ctx.rec(cid, "all links gone: disassociated, no_candidate cycling (cycles > 0, cycle_pins >= 4), drv_pin BLACKHOLE, "
            "pin never zero, no reboot",
            tr.disassoc and "no_candidate" in tr.states and dd["cycles"] >= 1 and dd["cycle_pins"] >= 4 and not tr.bad,
            {"states": tr.states, "deltas": mb_nz(dd), "violations": tr.bad[:5]})
    _, el, ok = poll_u(R, mb_on_any, ctx.k["dwell_max_s"] + 60 + MB_SLACK, tr)
    ctx.rec(cid, "after expiry: on_base within 300 + 60 s", ok, {"took s": round(el, 1)})


def mb_m13(ctx, cid):
    R, A, B, G = ctx.R, ctx.a_bssid, ctx.b_bssid, MB_GHOST
    try:
        st = mb_apply(R, {"halow": {"bases": [A, G, "", ""], "base_names": ["A", "ghost", "", ""], "bases_only": True}}, 180,
                      lambda s: on_base(s, A, healthy=True), "on_base on A, listed BASEs only")[0]
        mb_default_creds_check(ctx, cid, st, bases_only=True)
        t_inj = st["sys"]["uptime"]

        def extra(s):
            b, why = bs(s), []
            if mac(b.get("bssid")) == B:
                why.append("associated to B (unlisted)")
            if s["sys"]["uptime"] - t_inj >= MB_DRV_GRACE and mac(b.get("drv_pin")) not in (MB_BLACKHOLE, G):
                why.append(f"drv_pin {b.get('drv_pin')}")
            return ", ".join(why)
        tr = Track(extra=extra)
        t_inj = R.st()["sys"]["uptime"]
        bfault(R, A, "link", 200)
        mb_wait_uptime(R, t_inj + 200, tr)
        ctx.rec(cid, "listed only, A link fault: never B, drv_pin BLACKHOLE or ghost, no_candidate",
                "no_candidate" in tr.states and not tr.bad, {"states": tr.states, "violations": tr.bad[:5]})
        left = bs(R.st()).get("pin_left_s") or 0
        poll_u(R, lambda s: on_base(s, A, healthy=True), left + 60 + MB_SLACK)
        mb_apply(R, {"halow": {"bases_only": False}}, 180, lambda s: on_base(s, A, healthy=True), "on_base on A, any BASE allowed")
        scans = [mb_scan(R, 45)[0] for _ in range(2)]
        st = R.st()
        if any((x or {}).get("state") != "ok" for x in scans):
            raise MbBlocked(f"a scan did not end ok: {scans}; counters {mb_nz({k: MB_COUNTERS[k](st) for k in MB_SEL_COUNTERS})}")
        lf = {"B": cand(st, B).get("seen"), "ghost": cand(st, G).get("seen")}
        tr = Track()
        t_inj = st["sys"]["uptime"]
        bfault(R, A, "link", 200)
        lim = ctx.fail_s + ctx.probe_s + 5 + 60
        st, el, ok = poll_u(R, lambda s: mac(bs(s).get("bssid")) == B and bs(s).get("idx") is None
                            and not cand(s, B).get("listed"), lim + MB_SLACK, tr)
        lm = bs(st).get("last_move") or {}
        ctx.rec(cid, f"any BASE allowed: A link fault -> on B (unlisted: idx null, why link) within {lim} s",
                ok and lm.get("why") == "link" and (lm.get("at_s") or 1e9) - t_inj <= ctx.fail_s + ctx.probe_s + 5,
                {"seen before": lf, "took s": round(el, 1), "idx": bs(st).get("idx"),
                 "at_s - t_inject": (lm.get("at_s") or 0) - t_inj, "last_move": lm})
    finally:
        try:
            R.serial_reply("halow base clear all")
        except Exception:  # noqa: BLE001
            pass
        mb_apply(R, {"halow": {"bases": [A, B, G, ""], "base_names": ["A", "B", "ghost", ""], "bases_only": False}}, 180,
                 mb_on_any, "on_base with [A, B, ghost] again")


def mb_m14(ctx, cid):
    R, A, B = ctx.R, ctx.a_bssid, ctx.b_bssid
    try:
        mb_apply(R, {"halow": {"failback": True}}, 180, mb_on_any, "on_base with failback on")
        bswitch(R, "2")
        wait_u(R, lambda s: on_base(s, B, healthy=True), 90, "healthy on B")
        bswitch(R, "auto")
        st0 = R.st()
        d = delta_u(R, st0)
        k = ctx.k
        # hold, a scan that sees A, the confirm scan: about 150 s. A scan that misses A defers the next
        # one by fb_period_s, so allow exactly one miss; the failback scans are recorded either way.
        lim = k["fb_hold_s"] + k["fb_period_s"] + k["fb_confirm_s"] + 3 * (k["scan_s"] + ctx.probe_s + 2)
        scans = {}

        def seen(s):
            ls = bs(s).get("last_scan") or {}
            if ls.get("gen") is not None and ls.get("state") in SCAN_DONE:
                # A's sighting right when that scan is first seen done (later polls would show it aged)
                scans.setdefault(ls["gen"], (ls.get("purpose"), ls.get("state"), ls.get("n"), cand(s, A).get("seen")))
            return on_base(s, A) and d(s)["failbacks"] >= 1
        tr = Track()
        st, el, ok = poll_u(R, seen, lim + MB_SLACK, tr)
        lm, more = bs(st).get("last_move") or {}, None
        if not ok and lm.get("why") == "pin" and mac(lm.get("from")) == mac(A):
            # the failback move happened but the association to A failed (BS_PIN_S, Morse): A is
            # pin-blacklisted for bl_short_s, then failback scans run again (one may miss A)
            more = k["bl_short_s"] + k["fb_confirm_s"] + k["fb_period_s"] + 2 * (k["scan_s"] + ctx.probe_s + 2)
            st, el2, ok = poll_u(R, seen, more + MB_SLACK, tr)
            el += el2
        ok = ok and (bs(st).get("last_move") or {}).get("why") == "failback"
        ctx.rec(cid, f"failback on: back on A within {lim} s (one missed scan allowed), failbacks +1, why failback",
                ok, {"took s": round(el, 1), "last_move": bs(st).get("last_move"), "deltas": mb_nz(d(st)),
                     "extended by s (failed failback association)": more,
                     "scans (purpose, state, n, A seen)": [scans[g] for g in sorted(scans)]})
        if more is not None:
            ctx.rec(cid, "failback association to A failed once (Morse)", "INFO",
                    {"pin move": lm, "back on A": ok, "took s": round(el, 1)})
        elif ok and el > k["fb_hold_s"] + k["fb_confirm_s"] + 2 * (k["scan_s"] + ctx.probe_s + 2) + MB_SLACK:
            ctx.rec(cid, "failback needed the fb_period_s retry (a scan missed A)", "INFO", {"took s": round(el, 1)})
    finally:
        mb_apply(R, {"halow": {"failback": False}}, 180, mb_on_any, "on_base with failback off")


def mb_m15(ctx, cid):
    R, A, B = ctx.R, ctx.a_bssid, ctx.b_bssid
    bswitch(R, "2")
    wait_u(R, lambda s: on_base(s, B, healthy=True), 90, "healthy on B")
    bswitch(R, "auto")
    wait_on_base_for(R, B, 65, 300)
    st = mb_reboot(R, 180, lambda s: on_base(s, healthy=True))[0]
    b = bs(st)
    ctx.rec(cid, "reboot after 60 s healthy on B -> boot last_good, on B, pin_fails 0",
            b.get("boot") == "last_good" and mac(b.get("bssid")) == B and (b.get("pin_fails") or 0) == 0,
            {k: b.get(k) for k in ("boot", "bssid", "pin_fails")})
    bclear(R)
    st = mb_reboot(R, 180, lambda s: on_base(s, healthy=True))[0]
    b = bs(st)
    ctx.rec(cid, "clear all + reboot -> boot first, A", b.get("boot") == "first" and mac(b.get("bssid")) == A,
            {k: b.get(k) for k in ("boot", "bssid")})


def mb_m16(ctx, cid):
    R = ctx.R
    bclear(R)
    # the spec's precondition "moves go direct": the other BASE fresh. `clear all` just wiped the
    # sightings, so without a scan the first failure takes the scan path and the 40 s fault can
    # expire before the move ("recovered", no move).
    st = wait_u(R, lambda s: on_base(s, healthy=True), 150, "on_base")[0]
    other = ctx.b_bssid if mac(bs(st).get("bssid")) == mac(ctx.a_bssid) else ctx.a_bssid
    ls, r = mb_scan(R, 45)
    if not ls or cand(R.st(), other).get("seen") != "fresh":
        ctx.rec(cid, "the 7th automatic gw move within 600 s -> paused (flap), pin kept", "BLOCKED",
                {"scan": ls or r, "other seen": cand(R.st(), other).get("seen")})
        return
    # A move whose why is 'link' (R's own link dropped while the gw fault built up) is not a direct gw
    # move: record it as INFO and repeat that failure (at most 3 times). It still entered the flap
    # ring (moveTo pushes every automatic move), so the pause comes after 6 moves of either kind.
    log, paused, bad, links, i = [], None, None, [], 0
    while i < 8:
        st = wait_u(R, lambda s: on_base(s, healthy=True), 150, "on_base")[0]
        R.serial_reply("halow base clear")      # blacklist and strikes; the flap ring stays
        cur, d = mac(bs(st).get("bssid")), delta_u(R, st)
        other = ctx.b_bssid if cur == mac(ctx.a_bssid) else ctx.a_bssid
        if cand(st, other).get("seen") != "fresh":
            mb_scan(R, 45)
        bfault(R, "current", "gw", 40)
        st, el, ok = poll_u(R, lambda s: d(s)["moves"] >= 1 or bs(s).get("state") == "paused", 120, Track())
        if bs(st).get("state") == "paused":
            paused = (i, st, cur, d(st))
            break
        lm = bs(st).get("last_move") or {}
        if not ok:
            bad = {"no move at failure": i + 1, "deltas": mb_nz(d(st)), "last": mb_brief(st)}
            break
        if lm.get("why") == "link" and len(links) < 3:
            links.append({"at failure": i + 1, "scans": lm.get("scans"), "s": round(el, 1), "reason": lm.get("reason")})
            continue
        log.append((lm.get("why"), lm.get("scans"), round(el, 1)))
        i += 1
    if links:
        ctx.rec(cid, "link moves (R's link dropped during the gw fault), repeated", "INFO", links)
    direct = all(w == "gw" and sc == 0 for w, sc, _ in log)
    ok = paused is not None and paused[0] + len(links) == 6 and direct and bad is None
    if paused:
        i, st, cur, dd = paused
        b = bs(st)
        ok = ok and b.get("paused_by") == "flap" and dd["paused"] == 1 and mac(b.get("pin")) == cur
    ctx.rec(cid, "the 7th automatic gw move within 600 s -> paused (flap), pin kept (6 direct gw moves first)", ok,
            {"moves (why, scans, s)": log, "repeated link moves": len(links), "paused at failure": paused[0] + 1 if paused else None,
             "last": mb_brief(paused[1]) if paused else None, "stopped": bad})
    bclear(R)


def mb_m17(ctx, cid, ram_key, usb):
    R, A, B = ctx.R, ctx.a_bssid, ctx.b_bssid
    try:
        st = mb_apply(R, {"halow": {"bases": MB_EMPTY4, "base_names": MB_EMPTY4}}, 180, lambda s: not bs(s) and halow_up(s),
                      "associated with no BASE list")[0]
        w = wd_of(st)
        ctx.rec(cid, "bases cleared: no halow.base, associated (bssid 0), halow.wd with F2's keys",
                not bs(st) and halow_up(st) and {"fails", "reassocs", "stuck_s", "restarts", "reboot_in_s"} <= set(w),
                {"bssid": (st.get("halow") or {}).get("bssid"), "wd": w})
        on = mac((st.get("halow") or {}).get("bssid"))
        U = ctx.unit_of.get(on)
        if U is None:
            ctx.rec(cid, "re-association flushes the DNS cache", "INFO", f"R is on {on}, neither A nor B")
        else:      # the BASE R is on reboots, so R re-associates (halowAssocCheck flushes the DNS proxy)
            d = delta_u(R, st)
            try:
                U.serial("reboot", wait=0.5)
            except Exception:  # noqa: BLE001
                pass
            poll_u(R, lambda s: not (s.get("halow") or {}).get("connected"), 60)
            st, el, ok = poll_u(R, lambda s: halow_up(s) and d(s)["dns_flushes"] >= 1, 150)
            ctx.rec(cid, f"{U.name} reboots -> R re-associates, routing.dns_flushes +1", ok,
                    {"took s": round(el, 1), "dns_flushes delta": d(st)["dns_flushes"] if st else None})
            poll_u(U, lambda s: (s.get("halow") or {}).get("started"), 120)
        if usb:
            n0 = len(RESULTS)
            keep = {k: os.environ.get(k) for k in ("HIL_USB", "HIL_USB_IP", "HIL_USB_COM")}
            os.environ.update({"HIL_USB": "1", "HIL_USB_IP": R.url.split("//", 1)[1], "HIL_USB_COM": R.com})
            try:
                g_usb()
            except Exception as e:  # noqa: BLE001 (the RAM gate below still runs)
                record(f"multibase {ctx.tier} {cid} g_usb aborted", False, f"{type(e).__name__}: {e}")
            finally:
                for k, v in keep.items():
                    if v is None:
                        os.environ.pop(k, None)
                    else:
                        os.environ[k] = v
            fails = [r[0] for r in RESULTS[n0:] if r[1] == "FAIL"]
            ctx.rec(cid, "the g_usb subset is green", not fails, {"results": len(RESULTS) - n0, "failed": fails})
        ram_gate(ctx, cid, R, ram_key, halow_up)
    finally:
        mb_apply(R, {"halow": {"bases": [A, B, MB_GHOST, ""], "base_names": ["A", "B", "ghost", ""]}}, 180,
                 mb_on_any, "on_base with [A, B, ghost] again")


def mb_s1(ctx, cid):
    R = ctx.R
    bclear(R)
    st0 = wait_u(R, mb_on_any, 150, "on_base")[0]
    d, tr = delta_u(R, st0), Track()
    t0 = time.time()
    bfault(R, "all", "gw", 1200)
    st, _, ok = poll_u(R, lambda s: (wd_of(s).get("stuck_s") or 0) >= 590, 1200, tr, period=2)
    if not ok:
        ctx.rec(cid, "wd.stuck_s reaches 590 with uptime monotonic", False, {"last": mb_brief(st), "violations": tr.bad[:5]})
        return
    at = mac(bs(st).get("bssid"))
    rea = d(st)["reassocs"]
    st2, el2 = mb_after_reboot(R, st, time.time(), 40 + 60, lambda s: bool(bs(s)), "the stuck reboot")
    lr = (st2["sys"].get("last_restart") or {}).get("uptime_s")
    ctx.rec(cid, "reassocs >= 1 before it, no reboot until stuck_s >= 590, then a reboot within 40 s",
            rea >= 1 and lr is not None and lr - st["sys"]["uptime"] <= 40 and not tr.bad,
            {"reassocs": rea, "restart uptime - uptime at 590": (lr - st["sys"]["uptime"]) if lr is not None else None,
             "status back after s": round(el2, 1), "violations": tr.bad[:5]})
    ctx.rec(cid, "P0: wall time from the injection to the reboot", "INFO", round(time.time() - t0, 1))
    b = bs(st2)
    ctx.rec(cid, "last_restart halow_wd, wd.restarts in {0, 1} at the first read (cleared by the first good probe), boot rotated to a BASE other than the one at the restart",
            lr_cause(st2) == "halow_wd" and wd_of(st2).get("restarts") in (0, 1) and b.get("boot") == "rotated" and mac(b.get("pin")) != at,
            {"cause": lr_cause(st2), "restarts": wd_of(st2).get("restarts"), "boot": b.get("boot"), "pin": b.get("pin"), "at restart": at})
    _, el3, ok3 = poll_u(R, lambda s: on_base(s, healthy=True) and wd_of(s).get("restarts") == 0, 120)
    ctx.rec(cid, "on_base and wd.restarts 0 within 120 s (faults are RAM-only)", ok3, {"took s": round(el3, 1)})


def mb_s2(ctx, cid):
    R, A = ctx.R, ctx.a_bssid
    flat = []

    def extra(s):
        if wd_of(s).get("stuck_s"):
            flat.append((s["sys"]["uptime"], wd_of(s).get("stuck_s")))
        return ""
    st0 = wait_u(R, mb_on_any, 150, "on_base")[0]
    d, tr = delta_u(R, st0), Track(extra=extra)
    try:
        ctx.A.serial_apply({"halow": {"mode": "off"}}, wait=1)
        ctx.B.serial_apply({"halow": {"mode": "off"}}, wait=1)
        watch_u(R, 720, tr, period=2)
        dd = d(R.st())
        ctx.rec(cid, "12 min without BASEs: no reboot, stuck_s 0, no_candidate cycling, pin / drv_pin never zero",
                not flat and "no_candidate" in tr.states and dd["cycle_pins"] > 0 and not tr.bad,
                {"stuck samples": flat[:5], "deltas": mb_nz(dd), "violations": tr.bad[:5]})
        ctx.A.serial_apply({"halow": {"mode": "ap"}}, wait=1)
        _, el, ok = poll_u(R, lambda s: on_base(s, A), 360 + MB_SLACK, tr)
        ctx.rec(cid, "A back -> on_base on A within 360 s", ok, {"took s": round(el, 1)})
    finally:
        for U in (ctx.A, ctx.B):
            try:
                if (U.serial_json("config").get("halow") or {}).get("mode") != "ap":
                    mb_apply(U, {"halow": {"mode": "ap"}}, 120, lambda s: (s.get("halow") or {}).get("started"))
            except Exception as e:  # noqa: BLE001
                ctx.rec(cid, f"{U.name} HaLow AP restored", False, f"{type(e).__name__}: {e}")


def mb_s3(ctx, cid):
    R = ctx.R
    try:
        mb_apply(R, {"halow": {"fail_s": 40}}, 180, mb_on_any, "on_base with fail_s 40")
        bclear(R)
        st0 = wait_u(R, mb_on_any, 150, "on_base")[0]
        lf0 = bs(st0).get("last_fail")
        t_inj = R.st()["sys"]["uptime"]
        bfault(R, "current", "gw", 120)
        st, _, ok = poll_u(R, lambda s: last_fail_new(s, lf0, "gw"), 60 + MB_SLACK, Track())
        dt = ((bs(st).get("last_fail") or {}).get("at_s") or 0) - t_inj
        ctx.rec(cid, "fail_s 40: last_fail gw at 40-49 s after the injection", ok and 40 <= dt <= 49, {"at_s - t_inject": dt})
    finally:
        try:
            R.serial_reply("halow base clear all")
        except Exception:  # noqa: BLE001
            pass
        mb_apply(R, {"halow": {"fail_s": ctx.fail_s}}, 180, mb_on_any, "on_base with fail_s 20")


def mb_s4(ctx, cid):
    R, A, B = ctx.R, ctx.a_bssid, ctx.b_bssid
    bclear(R)
    st = wait_u(R, mb_on_any, 150, "on_base")[0]
    if not on_base(st, A):
        bswitch(R, "1")
        wait_u(R, lambda s: on_base(s, A, healthy=True), 90, "healthy on A")
        bswitch(R, "auto")
    tr = Track()
    t_inj = R.st()["sys"]["uptime"]
    # A stays faulted until R leaves it the second time (at most about t + 1130 s, see below)
    bfault(R, A, "gw", 1300)
    st, _, ok = poll_u(R, lambda s: on_base(s, B), 150, tr)
    s1 = cand(st, A).get("strikes")
    mb_wait_uptime(R, t_inj + 330, tr)
    # B's fault strikes B (300 s blacklist) and sends R back to A. A's strike-1 blacklist (from the
    # move at about t + 43) ends at about t + 343, before B's failure is detected (about t + 356), but
    # A is no longer fresh: the usual path is failover scans, and a direct move once one sees A. If
    # both miss A (a Morse miss), R waits in no_candidate on B, whose rescan sees A; B stays faulted
    # until R has left it, so that exit still blacklists B (gw), and the fault is then cleared so B
    # is healthy at its blacklist end. Back on A, A fails again with B blacklisted: no_candidate on
    # A, which writes no strike. B's blacklist end brings an extra rescan (>= 60 s after the
    # previous one, not within 30 s of a re-association); an OK scan that misses B once is followed
    # by one more 60 s later. Seeing B moves R off A: A's strike 2.
    bfault(R, B, "gw", 300)
    st_off, el_off, off = poll_u(R, lambda s: mac(bs(s).get("pin")) != mac(B) or (cand(s, B).get("bl_s") or 0) > 0, 300, tr)
    bfault(R, B, "none")
    a_off = {k: cand(st_off, A).get(k) for k in ("seen", "misses")}
    fo = [(x.get("at_s"), x.get("state"), x.get("n")) for _, x in sorted(tr.scans.items()) if x.get("purpose") == "failover"]
    if (not off and bs(st_off).get("state") == "no_candidate" and mac(bs(st_off).get("pin")) == mac(B)
            and (cand(st_off, A).get("misses") or 0) >= 2):
        ctx.rec(cid, "A fails twice: no_candidate on A, then strikes 2 (bl_s 560-600) within B's blacklist end + 200 s",
                "BLOCKED", {"why": "Morse missed A in both failover scans", "A": a_off, "failover scans (at_s, state, n)": fo,
                            "states": tr.states[-8:], "last": mb_brief(st_off)})
        bclear(R)
        return
    st_nc, el_nc, nc = poll_u(R, lambda s: bs(s).get("state") == "no_candidate" and mac(bs(s).get("bssid")) == mac(A),
                              300, tr)
    bl_b = cand(st_nc, B).get("bl_s") or 0
    b_end = st_nc["sys"]["uptime"] + bl_b
    # B's end + the 60 s floor + the 30 s re-association gap + scan (25) + the miss follow-up (60) + scan (25)
    lim = bl_b + 200 + MB_SLACK
    ok2, el, st = False, None, st_nc
    if nc:
        st, el, ok2 = poll_u(R, lambda s: (cand(s, A).get("strikes") or 0) >= 2, lim, tr)
    ac, bc = cand(st, A), cand(st, B)
    post = sorted((x for x in tr.scans.values() if x.get("purpose") == "rescan" and (x.get("at_s") or 0) >= b_end),
                  key=lambda x: x.get("at_s") or 0)
    res = bool(ok and s1 == 1 and nc and ok2 and 560 <= (ac.get("bl_s") or 0) <= 600)
    if not res and ok and s1 == 1 and nc and not ok2 and len(post) >= 2 and all(x.get("state") == "ok" for x in post[:2]) \
            and (bc.get("misses") or 0) >= 1:
        res = "BLOCKED"   # bench RF: Morse missed B (present) in both rescans after its blacklist ended
    ctx.rec(cid, "A fails twice: no_candidate on A, then strikes 2 (bl_s 560-600) within B's blacklist end + 200 s",
            res,
            {"strikes after the first move": s1, "A": {k: ac.get(k) for k in ("strikes", "bl_s", "bl_why")},
             "no_candidate on A after s": round(el_nc, 1) if nc else None, "B bl_s at no_candidate": bl_b,
             "left A after s (limit)": (round(el, 1) if el is not None else None, lim),
             "B": {k: bc.get(k) for k in ("strikes", "seen", "misses", "seen_s")},
             "R left B after s": round(el_off, 1) if off else None, "A when R left B (seen, misses)": a_off,
             "failover scans (at_s, state, n)": fo[:6],
             "rescans after B's end (at_s, state, n)": [(x.get("at_s"), x.get("state"), x.get("n")) for x in post][:4],
             "states": tr.states[-8:], "last": mb_brief(st)})
    if not res:
        ctx.rec(cid, "S4: R's log", "INFO", {"log": mb_log_tail(R)})
    bclear(R)


def mb_log_tail(U, n=40):
    """The last n selector / HaLow lines of the unit's log (diagnostics for a failed wait)."""
    try:
        out = U.serial("log", wait=5)
    except Exception as e:  # noqa: BLE001
        return [f"log: {type(e).__name__}: {e}"]
    return [x for x in out.splitlines() if "halow" in x or "BASE" in x][-n:]


MB_S5_LEAK = 1024        # B: int_free (median at rest) may fall at most this much over the 10 moves (~100 B/move)
MB_S5_FLOOR = 65536      # B: int_min health floor (memguard's TX floor 49152 + 16 K); the regression bound is gate #28 (M17)


def mb_mem_settled(U, inv, secs=12, period=1.0):
    """U's RAM at rest: int_free and int_largest as the median of secs s of samples (they move with
    pbufs, sockets and the status reply itself), int_min as the last sample (a low-water mark since
    boot). Every sample goes through inv (a Track), so a restart inside the window is caught."""
    fr, lg, st = [], [], None
    end = time.time() + secs
    while time.time() < end:
        try:
            s = U.st()
            w = inv(s)
            if w:
                inv.bad.append(w)
            m = s.get("mem") or {}
            if m.get("int_free") is not None:
                fr.append(m["int_free"])
            if m.get("int_largest") is not None:
                lg.append(m["int_largest"])
            st = s
        except Exception:  # noqa: BLE001 (one lost sample)
            pass
        time.sleep(period)
    med = lambda v: sorted(v)[len(v) // 2] if v else None  # noqa: E731
    m = (st or {}).get("mem") or {}
    return {"int_free": med(fr), "int_largest": med(lg), "int_min": m.get("int_min"), "n": len(fr),
            "uptime": ((st or {}).get("sys") or {}).get("uptime"), "bssid": mac(bs(st).get("bssid")) if st else None}


def mb_s5(ctx, cid):
    R = ctx.R
    try:
        st0 = wait_u(R, mb_on_any, 150, "on_base")[0]
    except TimeoutError:
        ctx.rec(cid, "S5 start: R's log at the timeout", "INFO",
                {"base": R.serial_reply("halow base", wait=5)[:1500], "log": mb_log_tail(R)})
        raise
    tr = Track()
    watch_u(R, 10, tr)                 # the same polling load before both readings
    r0 = mb_mem_settled(R, tr)         # S5's own baseline: this boot, R at rest, after every earlier case
    d, took, retried = delta_u(R, st0), [], []
    # each iteration: exactly one move, to a healthy on_base on the other BASE. A timeout or extra
    # moves (a pin-failure detour, e.g. through the ghost) is logged and the iteration retried once.
    for it in range(10):
        res = None
        for attempt in range(2):
            bclear(R)
            st = wait_u(R, mb_on_any, 150, "healthy on_base", tr)[0]
            cur, d1 = mac(bs(st).get("bssid")), delta_u(R, st)
            other = mac(ctx.b_bssid) if cur == mac(ctx.a_bssid) else mac(ctx.a_bssid)
            bfault(R, "current", "gw", 60)
            st, el, ok = poll_u(R, lambda s: d1(s)["moves"] >= 1 and on_base(s, other, healthy=True), 180, tr)
            n = d1(st)["moves"] if st else None
            if ok and n == 1:
                res = round(el, 1)
                break
            ctx.rec(cid, f"S5 iteration {it + 1} attempt {attempt + 1}: not one move to a healthy {other}", "INFO",
                    {"moves": n, "took s": round(el, 1), "last": mb_brief(st), "last_move": bs(st).get("last_move"),
                     "states": tr.states[-10:],
                     "scans (gen, purpose, state, n)": [(g, x.get("purpose"), x.get("state"), x.get("n"))
                                                        for g, x in sorted(tr.scans.items())][-4:],
                     "log": mb_log_tail(R)})
            retried.append(it + 1)
        took.append(res)
    bclear(R)
    wait_u(R, lambda s: on_base(s, healthy=True), 150, "healthy on_base after the last move", tr)
    moves = d(R.st())["moves"]
    good = sum(1 for x in took if x is not None)
    ctx.rec(cid, "10 gw moves: each iteration one move to the other BASE (one retry allowed), no reboot",
            good == 10 and not tr.bad,
            {"successful iterations": good, "took s": took, "retried iterations": retried,
             "moves delta (retried attempts included)": moves, "violations": tr.bad[:5]})
    # the leak reading compares the same boot at the same BASE: back to the start BASE with one more move
    back = None
    st = R.st()
    if r0["bssid"] and mac(bs(st).get("bssid")) != r0["bssid"]:
        d2 = delta_u(R, st)
        bfault(R, "current", "gw", 60)
        st, el, ok = poll_u(R, lambda s: d2(s)["moves"] >= 1 and on_base(s, r0["bssid"], healthy=True), 180, tr)
        back = {"ok": ok, "s": round(el, 1), "moves": d2(st)["moves"] if st else None}
        bclear(R)
        wait_u(R, lambda s: on_base(s, healthy=True), 150, "healthy on_base after the move back", tr)
    watch_u(R, 10, tr)                 # the last move's DHCP / ARP / DNS traffic drains
    r1 = mb_mem_settled(R, tr)
    st = R.st()
    keys = ("int_free", "int_min", "int_largest")
    have = all(r0.get(k) is not None and r1.get(k) is not None for k in keys)
    # same boot: uptime monotonic and no restart seen in between (other violations are the moves' record)
    same = (r0["uptime"] is not None and r1["uptime"] is not None and r1["uptime"] >= r0["uptime"]
            and not any("rebooted (uptime" in w for w in tr.bad))
    leak = (r0["int_free"] - r1["int_free"]) if have else None
    ctx.rec(cid, f"no leak: median int_free at rest drops <= {MB_S5_LEAK} B over the moves (same boot)",
            bool(have and same and leak <= MB_S5_LEAK),
            {"start": {k: r0.get(k) for k in keys}, "end": {k: r1.get(k) for k in keys}, "int_free drop": leak,
             "uptime start/end": [r0["uptime"], r1["uptime"]], "BASE start/end": [r0["bssid"], r1["bssid"]],
             "move back to the start BASE": back, "samples": [r0["n"], r1["n"]], "violations": tr.bad[:3]})
    ctx.rec(cid, f"int_min (low-water mark) stays >= {MB_S5_FLOOR} (health floor)", bool(have and r1["int_min"] >= MB_S5_FLOOR),
            {"int_min end": r1.get("int_min")})
    ctx.rec(cid, "int_min deepening over the 10 moves and vs the setup reading (watermark)", "INFO",
            {"over S5": (r0["int_min"] - r1["int_min"]) if have else None,
             "vs setup (early in the boot, maybe another boot)": ((ctx.ram0 or {}).get("int_min") or 0) - (r1.get("int_min") or 0)})
    ctx.rec(cid, "queue_drops", "INFO", bs(st).get("queue_drops"))


# --- the XIAO flash step: a manual step, never run from here
def mb_tier_xiao_flash():
    record("multibase xiao_flash", "SKIP",
           "manual step, never run by hil.py: (1) only after tier f is green, and with the user's approval "
           "confirmed first; (2) HIL_MB_TIER=baseline with HIL_XIAO_COM set records the XIAO baseline before the flash; "
           "(3) preferred: web OTA over the USB LAN (/api/ota at the XIAO's USB LAN address, NVS kept, PSRAM staging); (4) fallback: "
           "/api/usb/flashmode (or console `dfu`), then esptool 4.14 on COM20 with boot_app0 at 0xe000 and the app at "
           "0x10000 only: never the merged image, never erase, never a bootloader or partition write; (5) stop and ask "
           "on any anomaly; nothing whose recovery needs the BOOT/RESET buttons")


MB_TIER_FN = {"baseline": mb_tier_baseline, "e0": lambda: mb_tier_single("e0"), "e0c": mb_tier_e0c,
              "f": lambda: mb_tier_single("f"), "two": lambda: mb_tier_two("two"), "h": lambda: mb_tier_two("h"),
              "xiao_flash": mb_tier_xiao_flash}


def g_multibase():
    """The BASE selector on the bench, one or more tiers per run (HIL_MB_TIER=e0 or e0,e0c ...)."""
    tiers = [t.strip() for t in os.environ.get("HIL_MB_TIER", "").split(",") if t.strip()]
    unknown = [t for t in tiers if t not in MB_TIER_FN]
    if unknown:
        record("multibase group", "SKIP", f"unknown tier {unknown}; HIL_MB_TIER is one of {', '.join(MB_TIERS)}")
        return
    with mb_no_phone():
        if not tiers:
            # no tier: only say whether COM5's firmware has the selector (nothing is changed)
            U = MbUnit("REMOTE", REMOTE.com)
            try:
                st = U.serial_json("status")
                has, said = mb_selector(U, st)
                pre = ((st.get("sys") or {}).get("caps") or {}).get("halow_bases") is None
            except Exception as e:  # noqa: BLE001
                has, said, pre = None, f"console: {type(e).__name__}: {e}", False
            if has is False:   # the baseline tier takes only an image without the caps key
                record("multibase group", "SKIP", f"no BASE selector in this firmware (COM5: {said})"
                       + ("; HIL_MB_TIER=baseline records the RAM baseline on this image" if pre else ""))
            else:
                record("multibase group", "SKIP", f"set HIL_MB_TIER to one of {', '.join(MB_TIERS)} (COM5: {said})")
            return
        for t in tiers:
            print(f"\n--- multibase tier {t} ---", flush=True)
            try:
                MB_TIER_FN[t]()
            except MbSkip as e:
                record(f"multibase {t}", "SKIP", str(e))
            except MbBlocked as e:
                record(f"multibase {t}", "BLOCKED", str(e))
            except Exception as e:  # noqa: BLE001
                record(f"multibase {t} aborted", False, f"{type(e).__name__}: {e}")


# ---------------------------------------------------------------------------
# relay: HaLow stations of BASE reach each other (halow_relay.cpp), serial only
# ---------------------------------------------------------------------------

RELAY_KEYS = ("on", "isolate", "stas", "ucast", "bcast", "tx_err", "drop_post", "drop_nomem", "drop_busy",
              "drop_off", "unknown_da", "skipped")


def relay_json(R, cmd, tries=4):
    """A read-only console command answered with one JSON line, asked again when the reply is damaged
    or missing (the USB-Serial/JTAG console drops bytes)."""
    err = None
    for _ in range(tries):
        try:
            return R.serial_json(cmd)
        except Exception as e:  # noqa: BLE001
            err = e
            time.sleep(1)
    raise RuntimeError(f"{R.name} `{cmd}`: no JSON reply ({err})")


def relay_ping(R, ip, count=5):
    """R's console `ping <ip> <count>` (`OK {json}` or `ERR ...`). Side-effect free, so a lost reply is asked again."""
    err = None
    for _ in range(3):
        out = R.serial(f"ping {ip} {count}", wait=count * 2.5 + 8,
                       until=lambda b: _has_json_line(b) or re.search(rb"(?m)^(OK|ERR)\b.*\n", b) is not None)
        for line in reversed(out.splitlines()):
            line = line.strip()
            if line.startswith("OK "):          # console replies are "OK {json}"
                line = line[3:].strip()
            if line.startswith("{") and line.endswith("}"):
                try:
                    j = json.loads(line)
                except ValueError:
                    continue
                if "recv" in j or "error" in j:
                    return j
        err = out.strip()[-200:]
        time.sleep(1)
    raise RuntimeError(f"{R.name} ping {ip}: no reply ({err})")


def relay_set_isolate(on):
    """`config set {"halow":{"ap_isolate":on}}` on BASE's console. A change of this key alone applies
    without a restart ("OK saved, applied"). The reply line can be lost, and sending the same value
    again would be a no-change save, which reboots: so a missing reply is settled by reading the
    config, never by sending again. Returns (applied live, detail)."""
    r = BASE.serial_reply("config set " + json.dumps({"halow": {"ap_isolate": on}}), wait=6)
    if r.startswith("OK saved, rebooting"):
        relay_wait_base(150)
        return False, f"BASE rebooted to apply ({r})"
    if r and not r.startswith("OK saved"):
        raise RuntimeError(f"BASE refused ap_isolate={on}: {r}")
    cur = relay_json(BASE, "config")["halow"].get("ap_isolate")
    if cur is not on:
        raise RuntimeError(f"BASE ap_isolate is {cur} after setting {on} (reply: {r!r})")
    return True, r or "reply lost, config shows the new value"


def relay_wait_base(timeout):
    """BASE back after a reboot: its console answers status with the HaLow AP running, and REMOTE is
    associated again."""
    time.sleep(8)
    end = time.time() + timeout
    while time.time() < end:
        try:
            if relay_json(BASE, "status", tries=1)["halow"].get("connected") and \
                    halow_up(relay_json(REMOTE, "status", tries=1)):
                time.sleep(5)
                return
        except Exception:  # noqa: BLE001
            pass
        time.sleep(4)
    raise TimeoutError("BASE / REMOTE not back after the reboot")


def relay_counters(st):
    r = st["halow"].get("relay") or {}
    return {k: r.get(k) for k in RELAY_KEYS}


def g_relay():
    """REMOTE (COM5, a HaLow station of BASE) pings another station of BASE across the BASE's HaLow AP:
    answered with halow.ap_isolate off (the station relay), not answered with it on. Serial only, no
    phone. Run by name only (python tests/hil.py relay). HIL_RELAY_PEER: the station's HaLow IP to
    ping (default: an authorized station of BASE with a HaLow lease that is not REMOTE, a XIAO first)."""
    bst = relay_json(BASE, "status")
    if bst["halow"].get("mode") != "ap" or "relay" not in bst["halow"]:
        record("relay group", "SKIP", f"BASE is not a HaLow AP with the station relay (mode "
               f"{bst['halow'].get('mode')}, relay {'present' if 'relay' in bst['halow'] else 'missing'})")
        return
    check("relay: BASE status has every halow.relay key", lambda: (
        all(k in bst["halow"]["relay"] for k in RELAY_KEYS), relay_counters(bst)))
    rst = relay_json(REMOTE, "status")
    if not halow_up(rst):
        record("relay group", "SKIP", "REMOTE is not associated with BASE over HaLow")
        return
    rmac, rip = (rst["halow"].get("mac") or "").upper(), halow_ip(rst)
    peer = os.environ.get("HIL_RELAY_PEER", "")
    if not peer:
        auth = {(c.get("mac") or "").upper(): c for c in bst["halow"].get("clients", [])
                if c.get("state") == "authorized"}
        cands = [l for l in bst.get("leases", []) if l.get("iface") == "halow" and
                 (l.get("mac") or "").upper() in auth and (l.get("mac") or "").upper() != rmac and l.get("ip") != rip]
        cands.sort(key=lambda l: "xiao" not in (l.get("host") or "").lower())
        if not cands:
            record("relay group", "SKIP", f"no other authorized HaLow station of BASE with a lease (REMOTE {rip}); "
                   "associate a second station (a XIAO) or set HIL_RELAY_PEER")
            return
        peer = cands[0]["ip"]
        print(f"relay: REMOTE {rip} -> peer {peer} ({cands[0].get('host') or cands[0].get('mac')})", flush=True)
    with mb_no_phone():
        try:
            if relay_json(BASE, "config")["halow"].get("ap_isolate") is True:
                live, d = relay_set_isolate(False)
                print(f"relay: ap_isolate was on, turned off first ({d})", flush=True)
            before = relay_counters(relay_json(BASE, "status"))
            check("relay: relay on with isolation off", lambda: (
                before["on"] is True and before["isolate"] is False and (before["stas"] or 0) >= 2, before))
            j = relay_ping(REMOTE, peer)
            check(f"relay: REMOTE pings station {peer} across BASE (ap_isolate off)",
                  lambda: ((j.get("recv") or 0) >= 2, j))
            after = relay_counters(relay_json(BASE, "status"))
            check("relay: BASE counted relayed unicast frames",
                  lambda: ((after["ucast"] or 0) >= (before["ucast"] or 0) + 2, {"before": before, "after": after}))

            live, d = relay_set_isolate(True)
            check("relay: ap_isolate=true applies without a restart", lambda: (live, d))
            time.sleep(2)
            iso = relay_counters(relay_json(BASE, "status"))
            check("relay: relay off with isolation on", lambda: (iso["on"] is False and iso["isolate"] is True, iso))
            j = relay_ping(REMOTE, peer)
            check(f"relay: REMOTE cannot ping station {peer} (ap_isolate on)", lambda: (j.get("recv") == 0, j))
            iso2 = relay_counters(relay_json(BASE, "status"))
            check("relay: nothing relayed while isolated",
                  lambda: (iso2["ucast"] == iso["ucast"] and iso2["bcast"] == iso["bcast"], {"on": iso, "after": iso2}))
        finally:
            try:   # only when on: the same value again would be a no-change save, which reboots BASE
                if relay_json(BASE, "config")["halow"].get("ap_isolate") is not False:
                    live, d = relay_set_isolate(False)
                    check("relay: ap_isolate=false restored without a restart", lambda: (live, d))
            except Exception as e:  # noqa: BLE001
                record("relay: ap_isolate=false restored", False, f"{type(e).__name__}: {e}")
        time.sleep(2)
        j = relay_ping(REMOTE, peer)
        check(f"relay: REMOTE pings station {peer} again after the restore", lambda: ((j.get("recv") or 0) >= 2, j))
        end = relay_counters(relay_json(BASE, "status"))
        check("relay: no relay drops", lambda: (
            not any(end[k] for k in ("tx_err", "drop_post", "drop_nomem", "drop_busy")), end))
        record("relay: counters", "INFO", end)


# ---------------------------------------------------------------------------
# signed management (firmware 1.9, docs/MGMT.md): group "mgmt", run by name only
# ---------------------------------------------------------------------------
#
# The unit under test (UUT) is reached twice: from its uplink side (HIL_MGMT_URL: through its parent,
# e.g. a TCP port forward on a HaLow AP to the station's HaLow address, so the UUT sees the AP's
# address, an uplink-side peer) and on its own LAN (HIL_MGMT_LAN, e.g. a XIAO's USB LAN), plus its
# console (HIL_MGMT_COM). tools/mgmt_ref.py is the signing client (the same code the shared vectors
# come from). The UUT must not be on the factory HaLow credentials (the parent-pairing window
# refuses those) and its HaLow uplink must be the only way the HIL_MGMT_URL path works.
#
#   HIL_MGMT_URL     uplink-side base URL of the UUT (required)
#   HIL_MGMT_LAN     LAN base URL of the UUT (required)
#   HIL_MGMT_COM     the UUT's console port (required)
#   HIL_MGMT_PASS    a non-default admin password the group sets for the parent-pairing cases and
#                    restores to "admin" at the end (default: hil-mgmt-pass)
#   HIL_MGMT_TIERS   comma-separated, in order (default: basic,attacks,secrets,config,confirm):
#                      basic    /api/mgmt, caps, the pairing paths and their refusals, re-key, unpair
#                      attacks  replay, unknown / evicted nonces, wrong kid, bad signature, forms,
#                               "plain", NUL bytes, duplicate / empty keys, tampering, Host, CSRF,
#                               the Basic-failure block (a signature is never blocked), heap
#                      secrets  masking, *_set / open flags, "" = unchanged, encrypted fields, exports
#                      config   rev, if_rev 409, ?saved=1, merge while a restart is pending, /api/config/check
#                      confirm  commit-confirm: live keep / live revert, reboot keep, revert endpoint,
#                               refusals while pending, apply=0 then confirm after the reboot
#                      slow     nonce expiry (125 s), a wrong halow.pass with confirm_s=120 (the station
#                               drops and comes back by itself), revert after 3 boots without a confirm
#                      window   the 30-minute parent-pairing window expiring (sets a non-default admin
#                               password first, then waits for uptime 1800 s) and POST /api/mgmt/arm
#                      factory  a signed POST /api/factory: answered signed with the erased key, the unit
#                               unpaired with factory settings; then the LAN export from before is restored
#                      ota      HIL_MGMT_OTA_BIN uploaded on the LAN: pending verify, kept after 60 s;
#                               HIL_MGMT_BROKEN_BIN (a build that keeps HaLow off): rolled back by itself;
#                               an upload with confirm_s: kept only after POST /api/fwup/confirm
#   HIL_MGMT_AP_LAN  the parent AP's LAN URL (slow tier: it lists the station again after the revert)

MGMT_PASS = os.environ.get("HIL_MGMT_PASS", "hil-mgmt-pass")
secret(MGMT_PASS)


def _mref():
    sys.path.insert(0, os.path.join(HERE, "..", "tools"))
    import mgmt_ref  # noqa: E402  (tools/mgmt_ref.py, the reference implementation)
    return mgmt_ref


def _mg_http(method, url, **kw):
    """requests.request, retried when the connection is refused or reset before an answer: the bench's
    uplink path is a TCP port forward on the parent AP, whose relay now and then refuses a connection
    under rapid churn (counted in its status port_forwards[].errors); such a request never reached the
    unit under test, so its nonce is still unused."""
    for i in range(4):
        try:
            return requests.request(method, url, **kw)
        except requests.ConnectionError:
            if i == 3:
                raise
            time.sleep(2)


class MgmtUnit:
    """A unit reached on its uplink side (signed) and on its LAN (Basic)."""

    def __init__(self):
        self.url = os.environ["HIL_MGMT_URL"].rstrip("/")
        self.lan = os.environ["HIL_MGMT_LAN"].rstrip("/")
        self.com = os.environ.get("HIL_MGMT_COM", "")
        self.M = _mref()
        self.key = None
        self.fm = None
        self.nxt = None
        self.pw = "admin"
        self.console = Router("UUT", self.com, 0, "")

    # --- open endpoint / LAN Basic
    def info(self, base=None, c=None):
        return _mg_http("GET", (base or self.url) + "/api/mgmt" + (f"?c={c}" if c else ""), timeout=15)

    def nonce(self):
        return self.info().json()["nonce"]

    def lget(self, path, auth=None, **kw):
        return requests.get(self.lan + path, auth=auth or ("admin", self.pw), headers=XRW, timeout=30, **kw)

    def lpost(self, path, body=b"", auth=None, headers=None, **kw):
        h = dict(XRW)
        h.update(headers or {})
        return requests.post(self.lan + path, data=body, auth=auth or ("admin", self.pw), headers=h, timeout=30, **kw)

    def lstatus(self):
        return self.lget("/api/status").json()

    # --- signed requests
    def sreq(self, method, path, args=(), body=None, ctype=None, nonce=None, headers=None, key=None, fm=None,
             sign_args=None, sign_body=None, sign_method=None, sign_path=None, base=None, csrf=True, raw_query=None):
        """One signed request; returns (response, reply signature valid). sign_*: sign other values than
        those sent (tampering cases). The X-HLR-Next nonce of the reply is kept for the next request."""
        from urllib.parse import quote, urlencode
        key = key or self.key
        n = nonce or self.nxt or self.nonce()
        self.nxt = None
        b = body.encode() if isinstance(body, str) else body
        ct = ctype if ctype is not None else ("application/json" if b is not None else "")
        sb = b if sign_body is None else (sign_body.encode() if isinstance(sign_body, str) else sign_body)
        auth = self.M.sign_request(key, sign_method or method, sign_path or path, list(sign_args if sign_args is not None else args),
                                   ct, sb or b"", n, fm or self.fm)
        q = raw_query if raw_query is not None else urlencode(list(args), quote_via=quote)
        h = {"X-HLR-Auth": auth}
        if csrf:
            h.update(XRW)
        if ct:
            h["Content-Type"] = ct
        h.update(headers or {})
        r = _mg_http(method, (base or self.url) + path + ("?" + q if q else ""), data=b, headers=h, timeout=60)
        nx, rs = r.headers.get("X-HLR-Next"), r.headers.get("X-HLR-RSig")
        ok = bool(nx and rs) and rs == self.M.reply_sig(key, n, r.status_code, nx, r.content)
        if nx and self.M.NONCE_RE.match(nx):
            self.nxt = nx
        return r, ok

    def sget(self, path, args=(), **kw):
        return self.sreq("GET", path, args, **kw)

    def spost(self, path, body=None, args=(), **kw):
        return self.sreq("POST", path, args, body=body if body is not None else None, **kw)

    def supload(self, image, args=None, sign_args=None, nonce=None, key=None, base=None, ctype=None, csrf=True,
                filename="firmware.bin", timeout=900, sock_req=None):
        """A signed upload (MGMT.md §12): POST /api/ota with the image as the file part of multipart/form-data,
        signed over the query (size, sha256[, confirm_s], sorted) with fields 5-7 fixed. sign_args: sign other
        arguments than those sent. sock_req: send it with this function (method, path, query, headers, body) ->
        (status, headers, body) instead of requests (a tunnel). Returns (status, json-or-text, reply sig valid)."""
        import uuid
        from urllib.parse import quote, urlencode
        key = key or self.key
        args = list(args if args is not None else self.M.upload_args(image))
        n = nonce or self.nxt or self.nonce()
        self.nxt = None
        auth = self.M.sign_upload(key, "/api/ota", list(sign_args if sign_args is not None else args), n, self.fm)
        b = uuid.uuid4().hex
        body = (f"--{b}\r\nContent-Disposition: form-data; name=\"firmware\"; filename=\"{filename}\"\r\n"
                "Content-Type: application/octet-stream\r\n\r\n").encode() + image + f"\r\n--{b}--\r\n".encode()
        h = {"X-HLR-Auth": auth, "Content-Type": ctype or f"multipart/form-data; boundary={b}"}
        if csrf:
            h.update(XRW)
        q = urlencode(args, quote_via=quote)
        if sock_req:
            st, rh, rb = sock_req("POST", "/api/ota", q, h, body)
        else:
            r = _mg_http("POST", (base or self.url) + "/api/ota?" + q, data=body, headers=h, timeout=timeout)
            st, rh, rb = r.status_code, {k.lower(): v for k, v in r.headers.items()}, r.content
        nx, rs = rh.get("x-hlr-next"), rh.get("x-hlr-rsig")
        ok = bool(nx and rs) and rs == self.M.reply_sig(key, n, st, nx, rb)
        if nx and self.M.NONCE_RE.match(nx):
            self.nxt = nx
        try:
            j = json.loads(rb)
        except ValueError:
            j = rb[:200].decode("utf-8", "replace")
        return st, j, ok

    def sstatus(self):
        r, ok = self.sget("/api/status")
        if r.status_code != 200 or not ok:
            raise RuntimeError(f"signed status: {r.status_code} sig {ok} {r.text[:120]}")
        return r.json()

    # --- pairing helpers
    def pair_body(self):
        from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey
        from cryptography.hazmat.primitives import serialization
        priv = X25519PrivateKey.generate()
        pub = priv.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
        return priv, pub.hex()

    def finish_pair(self, priv, pub_hex, j):
        """Derive the key from the unit's answer and check its proof, kid and fm; adopt the key."""
        from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PublicKey
        shared = priv.exchange(X25519PublicKey.from_public_bytes(bytes.fromhex(j["pub"])))
        key = self.M.pair_key(shared, pub_hex, j["pub"], j["fm"])
        ok = bool(j.get("ok") is True and j["proof"] == self.M.pair_proof(key, pub_hex, j["pub"], j["fm"]) and
                  j["kid"] == self.M.kid_of(key) and self.M.FM_RE.match(j["fm"]))
        if ok:
            self.key, self.fm, self.nxt = key, j["fm"], None
        return ok

    def lan_pair(self):
        priv, pub = self.pair_body()
        r = self.lpost("/api/mgmt/pair", json.dumps({"pub": pub}))
        return r, (r.status_code == 200 and self.finish_pair(priv, pub, r.json()))

    def unpair_lan(self):
        r = self.lpost("/api/mgmt/unpair")
        self.key = None
        return r

    def wait_lan(self, timeout=120, cond=None):
        end = time.time() + timeout
        while time.time() < end:
            try:
                s = self.lstatus()
                if cond is None or cond(s):
                    return s
            except Exception:  # noqa: BLE001
                pass
            time.sleep(3)
        raise TimeoutError("UUT not back on its LAN")

    def wait_signed(self, timeout=150, cond=None):
        end = time.time() + timeout
        while time.time() < end:
            try:
                self.nxt = None
                s = self.sstatus()
                if cond is None or cond(s):
                    return s
            except Exception:  # noqa: BLE001
                pass
            time.sleep(4)
        raise TimeoutError("UUT not reachable signed on its uplink side")

    def lan_apply(self, patch, timeout=120):
        """POST a config change on the LAN (reboots unless live) and wait until it is back. A new
        sys.admin_pass in the patch is used from then on."""
        up0 = self.lstatus()["sys"]["uptime"]
        r = self.lpost("/api/config", json.dumps(patch))
        if r.status_code != 200:
            raise RuntimeError(f"config rejected: {r.status_code} {r.text[:200]}")
        self.pw = (patch.get("sys") or {}).get("admin_pass") or self.pw
        j = r.json()
        if j.get("reboot"):
            time.sleep(8)
            return self.wait_lan(timeout, cond=lambda s: s["sys"]["uptime"] < up0 or s["sys"]["uptime"] < 60), j
        return self.lstatus(), j


def mg_basic(U):
    M = U.M
    st = U.lstatus()
    caps = (st["sys"].get("caps") or {}).get("mgmt") or {}
    p2 = "ota" in caps   # 1.10: tunnels and signed uploads (Phase 2)
    check("mgmt: sys.caps.mgmt is api 1 with every capability (1.9: tunnel false; 1.10: tunnel and ota true)", lambda: (
        caps == dict({"api": 1, "sign": True, "enc": True, "confirm": True, "check": True, "rev": True, "mask": True,
                      "fw_verify": True, "tunnel": p2}, **({"ota": True} if p2 else {})), caps))
    check("mgmt: console selftest reproduces the shared vectors", lambda: (
        U.console.serial_reply("mgmt selftest", wait=6).startswith("OK"), U.console.serial_reply("mgmt selftest", wait=6)))
    U.unpair_lan()
    r = U.info()
    j = r.json()
    check("mgmt: GET /api/mgmt open from the uplink side, unpaired", lambda: (
        r.status_code == 200 and j["api"] == 1 and j["paired"] is False and j["kid"] is None and M.NONCE_RE.match(j["nonce"])
        and M.FM_RE.match(j["fm"]) and re.fullmatch(r"[0-9a-f]{8}", j["boot"]) and j["fw"] == st["sys"]["fw"] and
        set(j["parent_pair"]) == {"enabled", "open", "remaining_s"} and "X-HLR-RSig" not in r.headers, j))
    U.fm = j["fm"]
    check("mgmt: fm is the factory MAC", lambda: (U.fm == st["sys"]["mac"].replace(":", ""), (U.fm, st["sys"]["mac"])))
    r = requests.get(U.url + "/api/status", auth=("admin", U.pw), headers=XRW, timeout=15)
    check("mgmt: unsigned admin from the uplink side is refused (403)", lambda: (r.status_code == 403, r.status_code))
    U.key = bytes(range(32))
    r, ok = U.sget("/api/status")
    check("mgmt: signed request to an unpaired unit: 401 unpaired with a fresh X-HLR-Next", lambda: (
        r.status_code == 401 and r.json().get("code") == "unpaired" and M.NONCE_RE.match(r.headers.get("X-HLR-Next", "")) and
        "X-HLR-RSig" not in r.headers, (r.status_code, r.text[:120], dict(r.headers))))
    # parent pairing (uplink side, Basic): refused with the default admin password
    if st["sys"].get("default_pass"):
        priv, pub = U.pair_body()
        r = requests.post(U.url + "/api/mgmt/pair", data=json.dumps({"pub": pub}), auth=("admin", "admin"), headers=XRW, timeout=30)
        check("mgmt: parent pairing refused while the admin password is the default (403 default_pass)", lambda: (
            r.status_code == 403 and "default_pass" in r.text, (r.status_code, r.text[:160])))
        U.lan_apply({"sys": {"admin_pass": MGMT_PASS}})
    else:
        U.pw = MGMT_PASS
        record("mgmt: default_pass refusal", "SKIP", "the admin password is not the default one")
    st = U.lstatus()
    pp = st["sys"]["mgmt"]["parent_pair"]
    check("mgmt: status sys.mgmt (paired, kid, auth_fail, last_ok_s, parent_pair)", lambda: (
        {"paired", "kid", "auth_fail", "last_ok_s", "parent_pair"} <= set(st["sys"]["mgmt"]) and st["sys"]["mgmt"]["paired"] is False,
        st["sys"]["mgmt"]))
    if st["sys"].get("halow_default_creds"):
        check("mgmt: parent pairing closed on the factory HaLow credentials", lambda: (pp["blocked"] == "default_halow", pp))
        record("mgmt: parent pairing", "SKIP", "the UUT uses the factory HaLow credentials")
        return
    # refused with sys.mgmt_parent_pair off
    U.lan_apply({"sys": {"mgmt_parent_pair": False}})
    priv, pub = U.pair_body()
    r = requests.post(U.url + "/api/mgmt/pair", data=json.dumps({"pub": pub}), auth=("admin", U.pw), headers=XRW, timeout=30)
    check("mgmt: parent pairing refused with sys.mgmt_parent_pair off (403 disabled)", lambda: (
        r.status_code == 403 and "disabled" in r.text, (r.status_code, r.text[:160])))
    j = U.info().json()
    check("mgmt: /api/mgmt parent_pair enabled false, closed", lambda: (
        j["parent_pair"] == {"enabled": False, "open": False, "remaining_s": 0}, j["parent_pair"]))
    U.lan_apply({"sys": {"mgmt_parent_pair": True}})
    j = U.info().json()
    check("mgmt: /api/mgmt parent_pair open after the boot (non-default password and HaLow credentials)", lambda: (
        j["parent_pair"]["enabled"] and j["parent_pair"]["open"] and 1700 < j["parent_pair"]["remaining_s"] <= 1800, j["parent_pair"]))
    r = requests.post(U.url + "/api/mgmt/pair", data=json.dumps({"pub": pub}), auth=("admin", "wrong-pass"), headers=XRW, timeout=30)
    check("mgmt: parent pairing needs the admin login (401)", lambda: (r.status_code == 401, r.status_code))
    r = requests.post(U.url + "/api/mgmt/pair", data=json.dumps({"pub": pub}), auth=("admin", U.pw), timeout=30)
    check("mgmt: parent pairing needs X-Requested-With (400)", lambda: (r.status_code == 400, r.status_code))
    r = requests.post(U.url + "/api/mgmt/pair", data=json.dumps({"pub": pub}), auth=("admin", U.pw), headers=XRW, timeout=30)
    ok = r.status_code == 200 and U.finish_pair(priv, pub, r.json())
    check("mgmt: parent pairing from the uplink side inside the window (proof, kid, fm check out)", lambda: (ok, r.text[:200]))
    if not ok:
        return
    r, sig = U.sget("/api/status")
    check("mgmt: signed GET /api/status from the uplink side: 200 with a valid reply signature", lambda: (
        r.status_code == 200 and sig and r.json()["sys"]["mgmt"]["paired"] and r.json()["sys"]["mgmt"]["kid"] == M.kid_of(U.key),
        (r.status_code, sig)))
    r2, sig2 = U.sget("/api/config")
    check("mgmt: X-HLR-Next chains the next signed request (no GET /api/mgmt in between)", lambda: (
        r2.status_code == 200 and sig2 and "rev" in r2.json(), (r2.status_code, sig2)))
    priv2, pub2 = U.pair_body()
    r = requests.post(U.url + "/api/mgmt/pair", data=json.dumps({"pub": pub2}), auth=("admin", U.pw), headers=XRW, timeout=30)
    check("mgmt: parent pairing refused once paired (403 paired)", lambda: (r.status_code == 403 and "paired" in r.text, (r.status_code, r.text[:120])))
    c = "0123456789abcdef0123456789abcdef"
    r = U.info(c=c)
    check("mgmt: GET /api/mgmt?c= is signed with the key when paired (HLR1M)", lambda: (
        r.headers.get("X-HLR-RSig") == M.mgmt_sig(U.key, c, r.content) and r.json()["kid"] == M.kid_of(U.key), dict(r.headers)))
    r = U.info(c="xyz")
    check("mgmt: GET /api/mgmt?c= with a bad challenge: 400", lambda: (r.status_code == 400, r.status_code))
    # signed re-key: the reply is signed with the old key, the proof with the new one
    old = U.key
    priv3, pub3 = U.pair_body()
    r, sig = U.spost("/api/mgmt/pair", json.dumps({"pub": pub3}))
    okk = r.status_code == 200 and sig and U.finish_pair(priv3, pub3, r.json())
    check("mgmt: signed re-key (reply signed with the old key, proof with the new one)", lambda: (okk and U.key != old, (r.status_code, sig, r.text[:160])))
    r, sig = U.sget("/api/status", key=old)
    check("mgmt: the old key is refused after the re-key (401 kid)", lambda: (r.status_code == 401 and r.json().get("code") == "kid", r.text[:120]))
    # LAN pairing while paired (the local admin may re-pair)
    r, ok = U.lan_pair()
    check("mgmt: LAN pairing with Basic while paired (re-pair)", lambda: (ok, r.text[:160]))
    # console pairing
    priv4, pub4 = U.pair_body()
    out = U.console.serial(f"mgmt pair {pub4}", wait=4, until=lambda b: b'"proof"' in b and b"}" in b.split(b'"proof"')[-1])
    line = next((ln.strip() for ln in out.splitlines() if ln.strip().startswith('{"ok":true')), "")
    okc = bool(line) and U.finish_pair(priv4, pub4, json.loads(line))
    check("mgmt: console `mgmt pair <pub>` prints the same answer and pairs", lambda: (okc, line[:160] or out[-200:]))
    st = U.sstatus()
    check("mgmt: signed status after console pairing", lambda: (st["sys"]["mgmt"]["kid"] == M.kid_of(U.key), st["sys"]["mgmt"]))
    # unpair (signed), then pair again on the LAN for the next tiers
    r, sig = U.spost("/api/mgmt/unpair")
    check("mgmt: signed unpair (reply signed with the erased key)", lambda: (r.status_code == 200 and sig, (r.status_code, sig)))
    r, sig = U.sget("/api/status")
    check("mgmt: after unpair: 401 unpaired", lambda: (r.status_code == 401 and r.json().get("code") == "unpaired", r.text[:120]))
    r = requests.post(U.url + "/api/mgmt/unpair", auth=("admin", U.pw), headers=XRW, timeout=15)
    check("mgmt: unpair with Basic from the uplink side refused (403)", lambda: (r.status_code == 403, r.status_code))
    r, ok = U.lan_pair()
    check("mgmt: paired again on the LAN", lambda: (ok, r.text[:120]))


def mg_attacks(U):
    M = U.M
    # replay: the same nonce twice
    n = U.nonce()
    r1, s1 = U.sget("/api/status", nonce=n)
    r2, s2 = U.sget("/api/status", nonce=n)
    check("mgmt: replay (the same nonce twice): 200 then 401 nonce", lambda: (
        r1.status_code == 200 and s1 and r2.status_code == 401 and r2.json().get("code") == "nonce", (r1.status_code, r2.status_code, r2.text[:100])))
    r, _ = U.sget("/api/status", nonce="00" * 12)
    check("mgmt: an unknown nonce: 401 nonce", lambda: (r.status_code == 401 and r.json().get("code") == "nonce", r.text[:100]))
    # wrong kid: refused before the nonce is looked at, so that nonce still works
    n = U.nonce()
    r, _ = U.sget("/api/status", nonce=n, key=os.urandom(32))
    r2, s2 = U.sget("/api/status", nonce=n)
    check("mgmt: wrong kid: 401 kid, the nonce is not consumed", lambda: (
        r.status_code == 401 and r.json().get("code") == "kid" and r2.status_code == 200 and s2, (r.text[:100], r2.status_code)))
    # bad signature: consumes the nonce, counts in auth_fail
    af0 = U.sstatus()["sys"]["mgmt"]["auth_fail"]
    n = U.nonce()
    r, _ = U.sget("/api/status", nonce=n, sign_path="/api/config")
    r2, _ = U.sget("/api/status", nonce=n)
    af1 = U.sstatus()["sys"]["mgmt"]["auth_fail"]
    check("mgmt: bad signature: 401 signature, nonce consumed, sys.mgmt.auth_fail + 1", lambda: (
        r.status_code == 401 and r.json().get("code") == "signature" and r2.json().get("code") == "nonce" and af1 == af0 + 1,
        (r.text[:80], r2.text[:80], af0, af1)))
    # evicted: a fifth nonce evicts the oldest of the same peer
    ns = [U.nonce() for _ in range(5)]
    r, _ = U.sget("/api/status", nonce=ns[0])
    r2, s2 = U.sget("/api/status", nonce=ns[4])
    check("mgmt: at most 4 outstanding nonces (the 5th evicts the 1st)", lambda: (
        r.status_code == 401 and r.json().get("code") == "nonce" and r2.status_code == 200, (r.status_code, r2.status_code)))
    # canonicalisation refusals (400 before the signature is looked at)
    r, _ = U.spost("/api/config/check", "a=1&b=2", ctype="application/x-www-form-urlencoded")
    check("mgmt: form-urlencoded body refused (400 canonical)", lambda: (r.status_code == 400 and r.json().get("code") == "canonical", r.text[:120]))
    check("mgmt: a 400 canonical refusal carries a fresh X-HLR-Next, unsigned", lambda: (
        M.NONCE_RE.match(r.headers.get("X-HLR-Next", "")) is not None and "X-HLR-RSig" not in r.headers and r.json().get("ok") is False,
        dict(r.headers)))
    bnd = "hilboundary"
    mp = f"--{bnd}\r\nContent-Disposition: form-data; name=\"x\"\r\n\r\n1\r\n--{bnd}--\r\n"
    r, _ = U.spost("/api/config/check", mp, ctype=f"multipart/form-data; boundary={bnd}")
    check("mgmt: multipart body refused (400 canonical)", lambda: (r.status_code == 400 and r.json().get("code") == "canonical", r.text[:120]))
    r, _ = U.sget("/api/log", raw_query="plain=x", sign_args=[])
    check("mgmt: a query argument named plain refused (400)", lambda: (r.status_code == 400 and "plain" in r.text, r.text[:120]))
    r, _ = U.spost("/api/config/check", b'{"sys":{}}\x00{"x":1}')
    check("mgmt: a NUL byte in the body refused (400: shorter than Content-Length)", lambda: (r.status_code == 400 and r.json().get("code") == "canonical", r.text[:120]))
    r, _ = U.sget("/api/log", raw_query="a=1&a=2", sign_args=[("a", "1")])
    check("mgmt: duplicate argument refused (400)", lambda: (r.status_code == 400 and "duplicate" in r.text, r.text[:120]))
    r, _ = U.sget("/api/log", raw_query="=x", sign_args=[])
    check("mgmt: empty argument name refused (400)", lambda: (r.status_code == 400 and "empty" in r.text, r.text[:120]))
    r, _ = U.sget("/api/log", raw_query="a=1%002", sign_args=[("a", "1")])
    check("mgmt: a NUL byte in an argument refused (400)", lambda: (r.status_code == 400 and "NUL" in r.text, r.text[:120]))
    r, _ = U.sget("/api/sta~tus", sign_path="/api/status")   # "~" is not in [A-Za-z0-9/_.-]
    check("mgmt: a path that is not signable refused (400)", lambda: (r.status_code == 400, (r.status_code, r.text[:100])))
    r = requests.get(U.url + "/api/status", headers={"X-HLR-Auth": "v1 kid=ABC nonce=1 sig=2"}, timeout=15)
    check("mgmt: malformed X-HLR-Auth refused (400 canonical)", lambda: (r.status_code == 400 and r.json().get("code") == "canonical", r.text[:120]))
    # tampering (401 signature)
    r, _ = U.sget("/api/log", args=[("since", "2")], sign_args=[("since", "1")])
    check("mgmt: a tampered argument: 401 signature", lambda: (r.status_code == 401 and r.json().get("code") == "signature", r.text[:100]))
    r, _ = U.spost("/api/config/check", '{"sys":{"ntp":"b"}}', sign_body='{"sys":{"ntp":"a"}}')
    check("mgmt: a tampered body: 401 signature", lambda: (r.status_code == 401 and r.json().get("code") == "signature", r.text[:100]))
    r, _ = U.sreq("POST", "/api/log/clear", sign_method="GET")
    check("mgmt: another method than signed: 401 signature", lambda: (r.status_code == 401 and r.json().get("code") == "signature", r.text[:100]))
    r, _ = U.sget("/api/status", fm="000000000000")
    check("mgmt: signed for another unit (fm): 401 signature", lambda: (r.status_code == 401 and r.json().get("code") == "signature", r.text[:100]))
    # CSRF and Host stay; their refusals are signed replies
    r, sig = U.spost("/api/log/clear", csrf=False)
    check("mgmt: signed POST without X-Requested-With: 400, reply signed", lambda: (r.status_code == 400 and sig, (r.status_code, sig)))
    r, sig = U.sget("/api/status", headers={"Host": "attacker.example"})
    check("mgmt: signed request with a foreign Host: 403, reply signed", lambda: (r.status_code == 403 and sig, (r.status_code, sig)))
    r, sig = U.sget("/api/no-such-thing")
    check("mgmt: signed 404 is a signed reply too", lambda: (r.status_code == 404 and sig, (r.status_code, sig)))
    r, sig = U.spost("/api/log/clear", body=b"", ctype="application/json")
    check("mgmt: a bodyless POST with Content-Type application/json and Content-Length 0 (as the relays send)", lambda: (
        r.status_code == 200 and sig, (r.status_code, r.text[:100])))
    r0, sig0 = U.sget("/", headers={"Accept-Encoding": "identity"})
    check("mgmt: a signed reply is never compressed (GET / answers a signed request with 406, signed)", lambda: (
        r0.status_code == 406 and sig0 and "Content-Encoding" not in r0.headers, (r0.status_code, dict(r0.headers))))
    r, sig = U.sget("/api/ping", args=[("count", "1"), ("host", "127.0.0.1")])
    check("mgmt: arguments with values (signed GET /api/ping)", lambda: (r.status_code == 200 and sig, (r.status_code, r.text[:80])))
    r, sig = U.spost("/api/config/check", json.dumps({"sys": {"ntp": "a b.example"}}), args=[("note", "\u05e9\u05dc\u05d5\u05dd a+b")])
    check("mgmt: UTF-8 and space in an argument (percent-encoded) verify", lambda: (r.status_code == 200 and sig, (r.status_code, r.text[:100])))
    # Basic failures are blocked per peer, a valid signature never
    for _ in range(5):
        requests.get(U.lan + "/api/status", auth=("admin", "wrong-pass"), headers=XRW, timeout=15)
    r = requests.get(U.lan + "/api/status", auth=("admin", U.pw), headers=XRW, timeout=15)
    check("mgmt: 5 failed Basic logins block that peer (429 with Retry-After, also with the right password)", lambda: (
        r.status_code == 429 and int(r.headers.get("Retry-After", "0")) > 0, (r.status_code, dict(r.headers))))
    r, sig = U.sget("/api/status", base=U.lan)
    check("mgmt: a valid signature from the blocked peer is admitted (never 429)", lambda: (r.status_code == 200 and sig, r.status_code))
    time.sleep(31)
    r = requests.get(U.lan + "/api/status", auth=("admin", U.pw), headers=XRW, timeout=15)
    check("mgmt: the block ends after 30 s", lambda: (r.status_code == 200, r.status_code))
    # heap: a burst of signed requests
    h0 = U.sstatus()["sys"]
    for _ in range(40):
        U.sget("/api/status")
    h1 = U.sstatus()["sys"]
    check("mgmt: 40 signed status requests: no heap leak (heap_free within 8 KB)", lambda: (
        h1["heap_free"] > h0["heap_free"] - 8192, {"before": (h0["heap_free"], h0["heap_min"]), "after": (h1["heap_free"], h1["heap_min"])}))
    record("mgmt: heap", "INFO", {"heap_free": h1["heap_free"], "heap_min": h1["heap_min"]})


def mg_secrets(U):
    M = U.M
    r, sig = U.sget("/api/config")
    c = r.json()
    h, w, ll = c["halow"], c["wifi"], c["lora"]["link"]
    check("mgmt: GET /api/config masks every secret, with *_set and open flags", lambda: (
        c["sys"]["admin_pass"] == "" and h["pass"] == "" and w["ap_pass"] == "" and w["sta_pass"] == "" and ll["key"] == "" and
        isinstance(h.get("pass_set"), bool) and isinstance(w.get("ap_pass_set"), bool) and isinstance(w.get("sta_pass_set"), bool) and
        isinstance(ll.get("key_set"), bool) and h["open"] is (not h["pass_set"]) and w["ap_open"] is (not w["ap_pass_set"]),
        {"halow": {k: h.get(k) for k in ("pass", "pass_set", "open")}, "wifi": {k: w.get(k) for k in ("ap_pass_set", "ap_open", "sta_pass_set")}}))
    lx = U.lget("/api/config?export=1").json()
    check("mgmt: LAN export with Basic has the secrets in clear", lambda: (
        lx["halow"]["pass"] != "" and lx["sys"]["admin_pass"] == U.pw and "pass_set" not in lx["halow"], {"admin": lx["sys"]["admin_pass"] == U.pw}))
    r, sig = U.sget("/api/config", args=[("export", "1")])
    sx = r.json()
    dec = {}
    try:
        for path in M.SECRET_PATHS:
            a, b = path.rsplit(".", 1)
            o = sx
            for p in a.split("."):
                o = o[p]
            dec[path] = M.dec_field(U.key, path, o[b])
    except Exception as e:  # noqa: BLE001
        dec["error"] = repr(e)
    check("mgmt: signed export: every secret encrypted, decrypts to the LAN export's value", lambda: (
        sig and dec.get("halow.pass") == lx["halow"]["pass"] and dec.get("sys.admin_pass") == lx["sys"]["admin_pass"] and
        dec.get("wifi.ap_pass") == lx["wifi"]["ap_pass"] and dec.get("lora.link.key") == lx["lora"]["link"]["key"], list(dec)))
    # encrypted secrets in a signed /api/config/check
    iv = os.urandom(12)
    body = {"halow": {"pass": M.enc_field(U.key, "halow.pass", "fresh-halow-pass", iv)}}
    r, sig = U.spost("/api/config/check", json.dumps(body))
    check("mgmt: signed /api/config/check with an encrypted halow.pass: ok", lambda: (r.status_code == 200 and sig and r.json()["ok"], r.text[:160]))
    body = {"halow": {"pass": M.enc_field(U.key, "wifi.ap_pass", "fresh-halow-pass", iv)}}
    r, sig = U.spost("/api/config/check", json.dumps(body))
    check("mgmt: an encrypted value under another field's AAD is refused", lambda: (
        r.status_code == 200 and r.json()["ok"] is False and "cannot decrypt" in r.json()["errors"][0], r.text[:160]))
    body = {"halow": {"pass": M.enc_field(os.urandom(32), "halow.pass", "fresh-halow-pass", iv)}}
    r, sig = U.spost("/api/config", json.dumps(body), args=[("apply", "0")])
    check("mgmt: a value encrypted under another key: 400, nothing saved", lambda: (r.status_code == 400 and "cannot decrypt" in r.text, r.text[:160]))
    r = U.lpost("/api/config/check", json.dumps({"halow": {"pass": M.enc_field(U.key, "halow.pass", "x" * 9, iv)}}))
    check("mgmt: an encrypted value without a signature: refused (must be a string)", lambda: (
        r.status_code == 200 and r.json()["ok"] is False and "must be a string" in r.json()["errors"][0], r.text[:160]))
    # open flags and "" = unchanged (check only: nothing saved)
    check("mgmt: wifi.sta_open in GET /api/config (open Wi-Fi uplink network)", lambda: (
        isinstance(w.get("sta_open"), bool) and w["sta_open"] is (not w["sta_pass_set"]), {k: w.get(k) for k in ("sta_pass_set", "sta_open")}))
    for patch, ok, needle in (({"halow": {"pass": ""}}, True, None),
                              ({"wifi": {"sta_open": True, "sta_pass": "something1"}}, False, "wifi.sta_open is true"),
                              ({"lora": {"link": {"key_clear": True, "key": "something1"}}}, False, "lora.link.key_clear is true"),
                              ({"lora": {"link": {"key_clear": True}}}, True, None),
                              ({"halow": {"open": True, "pass": "something1"}}, False, "halow.open is true"),
                              ({"wifi": {"ap_open": True, "ap_pass": "something1"}}, False, "wifi.ap_open is true"),
                              ({"wifi": {"ap_open": True}}, True, None)):
        r, sig = U.spost("/api/config/check", json.dumps(patch))
        j = r.json()
        check(f"mgmt: check {json.dumps(patch)} -> {'ok' if ok else needle}", lambda j=j, ok=ok, needle=needle: (
            j["ok"] is ok and (ok or needle in j["errors"][0]), j))
    # the LAN web UI's round trip: it posts back what GET gave it (masked, with the flags): nothing changes
    rev0 = U.lget("/api/config").json()["rev"]
    form = U.lget("/api/config").json()
    r = U.lpost("/api/config/check", json.dumps(form))
    check("mgmt: the web form's round trip (GET, post the same document back) validates", lambda: (r.json()["ok"], r.text[:160]))
    r = U.lpost("/api/config?apply=0", json.dumps(form))
    after = U.lget("/api/config?export=1").json()
    check("mgmt: posting the masked document back keeps every secret (export unchanged)", lambda: (
        r.status_code == 200 and all(after[a][b] == lx[a][b] for a, b in (("halow", "pass"), ("wifi", "ap_pass"), ("wifi", "sta_pass"), ("sys", "admin_pass"))),
        r.text[:120]))
    rev1 = U.lget("/api/config").json()["rev"]
    record("mgmt: rev after a no-change round trip", "INFO", {"before": rev0, "after": rev1})


def mg_config(U):
    r, sig = U.sget("/api/config")
    c = r.json()
    st = U.sstatus()
    check("mgmt: GET /api/config has rev (16 hex) = status sys.rev", lambda: (
        re.fullmatch(r"[0-9a-f]{16}", c.get("rev", "")) and c["rev"] == st["sys"]["rev"], (c.get("rev"), st["sys"].get("rev"))))
    rev = c["rev"]
    r, sig = U.spost("/api/config", json.dumps({"sys": {"update_hour": c["sys"]["update_hour"]}}), args=[("if_rev", "0" * 16)])
    check("mgmt: POST ?if_rev= with a stale rev: 409 conflict with the current rev", lambda: (
        r.status_code == 409 and r.json() == {"ok": False, "error": "conflict", "rev": rev} and sig, (r.status_code, r.text)))
    r, sig = U.spost("/api/config/check", json.dumps({"halow": {"max_stas": 9}}))
    j = r.json()
    check("mgmt: POST /api/config/check with an invalid value: ok false, the validator's message", lambda: (
        r.status_code == 200 and j["ok"] is False and "between 1 and 8" in j["errors"][0] and isinstance(j["warnings"], list), j))
    r, sig = U.spost("/api/config/check", json.dumps({"sys": {"ntp": "time.example"}}))
    j = r.json()
    check("mgmt: POST /api/config/check with a valid change: ok true, nothing saved", lambda: (
        j["ok"] is True and j["errors"] == [] and U.sstatus()["sys"]["rev"] == rev, j))
    # live key with if_rev: applied without a restart, new rev
    hour = (c["sys"]["update_hour"] + 1) % 24
    up0 = st["sys"]["uptime"]
    r, sig = U.spost("/api/config", json.dumps({"sys": {"update_hour": hour}}), args=[("if_rev", rev)])
    j = r.json()
    check("mgmt: POST with the current if_rev: saved, a live key applies without a restart, new rev in the reply", lambda: (
        r.status_code == 200 and j["live"] and not j["reboot"] and j["rev"] != rev, j))
    rev2 = j.get("rev")
    st = U.sstatus()
    check("mgmt: the running config has the live change, no restart", lambda: (
        st["sys"]["rev"] == rev2 and st["sys"]["uptime"] >= up0 and st["sys"]["restart_pending"] is False, st["sys"].get("restart_pending")))
    # apply=0: saved, restart pending; ?saved=1 shows it; the next POST merges onto it
    ntp0 = c["sys"]["ntp"]
    r, sig = U.spost("/api/config", json.dumps({"sys": {"ntp": "hil-a.example"}}), args=[("apply", "0")])
    r2, sig = U.spost("/api/config", json.dumps({"sys": {"tz": "CET-1CEST,M3.5.0,M10.5.0/3"}}), args=[("apply", "0")])
    run = U.sget("/api/config")[0].json()
    sav = U.sget("/api/config", args=[("saved", "1")])[0].json()
    st = U.sstatus()
    check("mgmt: apply=0 twice: restart pending, ?saved=1 has both changes, the running config neither", lambda: (
        r.status_code == 200 and r2.status_code == 200 and st["sys"]["restart_pending"] is True and
        sav["sys"]["ntp"] == "hil-a.example" and sav["sys"]["tz"].startswith("CET") and run["sys"]["ntp"] == ntp0 and run["rev"] == sav["rev"],
        {"saved": (sav["sys"]["ntp"], sav["sys"]["tz"]), "running": (run["sys"]["ntp"], run["sys"]["tz"])}))
    # put them back (saved again = running): restart no longer pending
    r, sig = U.spost("/api/config", json.dumps({"sys": {"ntp": ntp0, "tz": c["sys"]["tz"]}}), args=[("apply", "0")])
    st = U.sstatus()
    check("mgmt: saving the running values again: no restart pending", lambda: (st["sys"]["restart_pending"] is False, st["sys"]["rev"]))
    r, sig = U.spost("/api/config", json.dumps({"sys": {"update_hour": c["sys"]["update_hour"]}}))
    check("mgmt: live key back", lambda: (r.json().get("live") is True, r.text[:100]))


def mg_confirm(U):
    c = U.sget("/api/config")[0].json()
    hour = c["sys"]["update_hour"]
    st0 = U.sstatus()
    check("mgmt: nothing pending: sys.config_pending null", lambda: (st0["sys"]["config_pending"] is None, st0["sys"]["config_pending"]))
    r, sig = U.spost("/api/config", json.dumps({"sys": {"update_hour": (hour + 2) % 24}}), args=[("confirm_s", "30")])
    check("mgmt: confirm_s below 60 refused (400)", lambda: (r.status_code == 400 and "confirm_s" in r.text, r.text[:100]))
    # live change kept
    r, sig = U.spost("/api/config", json.dumps({"sys": {"update_hour": (hour + 2) % 24}}), args=[("confirm_s", "60")])
    j = r.json()
    p = U.sstatus()["sys"]["config_pending"]
    check("mgmt: live change with confirm_s=60: applied, pending (started, live) with the new rev", lambda: (
        j["live"] and j["confirm_s"] == 60 and p and p["rev"] == j["rev"] and p["started"] and p["live"] and 50 <= p["remaining_s"] <= 60
        and p["prev_rev"] == c["rev"], (j, p)))
    r, sig = U.spost("/api/config", json.dumps({"sys": {"ntp": "x.example"}}))
    check("mgmt: another change while one waits: 409 pending_confirm", lambda: (r.status_code == 409 and r.json()["error"] == "pending_confirm", r.text[:120]))
    r, sig = U.spost("/api/config/confirm", args=[("rev", "0" * 16)])
    check("mgmt: confirm with another rev: 409", lambda: (r.status_code == 409, r.text[:120]))
    r, sig = U.spost("/api/config/confirm", args=[("rev", j["rev"])])
    st = U.sstatus()
    check("mgmt: confirm with the new rev: kept, nothing pending", lambda: (
        r.status_code == 200 and sig and st["sys"]["config_pending"] is None and st["sys"]["rev"] == j["rev"], (r.text[:100], st["sys"]["config_pending"])))
    r, sig = U.spost("/api/config/confirm", args=[("rev", j["rev"])])
    check("mgmt: a repeated confirm of the kept rev: 200 (idempotent)", lambda: (r.status_code == 200, r.text[:100]))
    # live change not confirmed: reverts live
    rev1 = st["sys"]["rev"]
    up0 = st["sys"]["uptime"]
    r, sig = U.spost("/api/config", json.dumps({"sys": {"update_hour": (hour + 3) % 24}}), args=[("confirm_s", "60")])
    time.sleep(70)
    st = U.sstatus()
    cc = U.sget("/api/config")[0].json()
    check("mgmt: live change without a confirm reverts live after confirm_s (no restart)", lambda: (
        st["sys"]["config_pending"] is None and st["sys"]["rev"] == rev1 and cc["sys"]["update_hour"] == (hour + 2) % 24 and
        st["sys"]["uptime"] > up0, (st["sys"]["config_pending"], cc["sys"]["update_hour"], st["sys"]["uptime"])))
    # revert endpoint (a live change: no restart)
    r, sig = U.spost("/api/config", json.dumps({"sys": {"update_hour": hour}}), args=[("confirm_s", "120")])
    r2, sig2 = U.spost("/api/config/revert")
    cc = U.sget("/api/config")[0].json()
    check("mgmt: POST /api/config/revert reverts now (live: no restart)", lambda: (
        r2.status_code == 200 and r2.json()["reboot"] is False and cc["sys"]["update_hour"] == (hour + 2) % 24 and
        U.sstatus()["sys"]["config_pending"] is None, r2.text[:120]))
    r, sig = U.spost("/api/config/revert")
    check("mgmt: revert with nothing pending: 409", lambda: (r.status_code == 409, r.status_code))
    # a change that needs a restart, kept after it
    ntp0 = cc["sys"]["ntp"]
    r, sig = U.spost("/api/config", json.dumps({"sys": {"ntp": "hil-confirm.example", "update_hour": hour}}), args=[("confirm_s", "90")])
    j = r.json()
    time.sleep(10)
    st = U.wait_signed(150, cond=lambda s: s["sys"]["uptime"] < 120)
    p = st["sys"]["config_pending"]
    check("mgmt: a change with a restart and confirm_s=90: after the restart it waits (boot 1, started)", lambda: (
        j["reboot"] and p and p["rev"] == j["rev"] and p["boots"] == 1 and p["started"] and not p["live"], (j, p)))
    r, sig = U.spost("/api/config/confirm", args=[("rev", j["rev"])])
    cc = U.sget("/api/config")[0].json()
    check("mgmt: confirmed after the restart: the change stays", lambda: (
        r.status_code == 200 and cc["sys"]["ntp"] == "hil-confirm.example" and U.sstatus()["sys"]["config_pending"] is None, r.text[:100]))
    # apply=0 with confirm_s: the trial starts at the next restart
    r, sig = U.spost("/api/config", json.dumps({"sys": {"ntp": ntp0}}), args=[("apply", "0"), ("confirm_s", "90")])
    j = r.json()
    p = U.sstatus()["sys"]["config_pending"]
    check("mgmt: apply=0 with confirm_s: pending but not started (remaining = confirm_s)", lambda: (
        p and not p["started"] and p["remaining_s"] == 90 and not j["reboot"], p))
    r, sig = U.spost("/api/reboot")
    time.sleep(10)
    st = U.wait_signed(150, cond=lambda s: s["sys"]["uptime"] < 120)
    p = st["sys"]["config_pending"]
    check("mgmt: after the restart the apply=0 change is on trial (boot 1)", lambda: (p and p["started"] and p["boots"] == 1, p))
    r, sig = U.spost("/api/config/confirm", args=[("rev", j["rev"])])
    check("mgmt: and confirmed", lambda: (r.status_code == 200 and U.sget("/api/config")[0].json()["sys"]["ntp"] == ntp0, r.text[:100]))


def mg_slow(U):
    M = U.M
    n = U.nonce()
    time.sleep(125)
    r, _ = U.sget("/api/status", nonce=n)
    check("mgmt: an expired nonce (125 s old): 401 nonce", lambda: (r.status_code == 401 and r.json().get("code") == "nonce", r.text[:100]))
    # revert after 3 boots without a confirm
    c = U.sget("/api/config")[0].json()
    r, sig = U.spost("/api/config", json.dumps({"sys": {"ntp": "hil-boots.example"}}), args=[("confirm_s", "900")])
    j = r.json()
    boots = []
    for i in range(3):
        time.sleep(10)
        st = U.wait_signed(150, cond=lambda s: s["sys"]["uptime"] < 120)
        boots.append((st["sys"]["config_pending"] or {}).get("boots"))
        if i < 2:
            U.spost("/api/reboot")
    U.spost("/api/reboot")
    time.sleep(10)
    st = U.wait_signed(150, cond=lambda s: s["sys"]["uptime"] < 120)
    cc = U.sget("/api/config")[0].json()
    check("mgmt: a change never confirmed is reverted on the 4th boot (boots 1, 2, 3, then reverted)", lambda: (
        boots == [1, 2, 3] and st["sys"]["config_pending"] is None and cc["sys"]["ntp"] == c["sys"]["ntp"] and cc["rev"] == c["rev"],
        {"boots": boots, "ntp": cc["sys"]["ntp"], "pending": st["sys"]["config_pending"]}))
    # T4: a wrong halow.pass with confirm_s=120: the station drops, reverts by itself, comes back
    t0 = time.time()
    body = {"halow": {"pass": M.enc_field(U.key, "halow.pass", "wrong-pass-123", os.urandom(12))}}
    r, sig = U.spost("/api/config", json.dumps(body), args=[("confirm_s", "120")])
    check("mgmt: wrong halow.pass (encrypted) with confirm_s=120 accepted", lambda: (r.status_code == 200 and r.json()["reboot"], r.text[:120]))
    time.sleep(45)
    gone = True
    try:
        U.nxt = None
        U.sstatus()
        gone = False
    except Exception:  # noqa: BLE001
        pass
    check("mgmt: the station is cut off with the wrong password", lambda: (gone, "still reachable over the uplink"))
    st = U.wait_signed(300)
    dt = time.time() - t0
    lr = st["sys"]["last_restart"]
    check("mgmt: it reverts by itself and comes back over HaLow (restart cause config_revert)", lambda: (
        st["sys"]["config_pending"] is None and lr["cause"] == "config_revert" and dt < 330, {"after_s": round(dt), "last_restart": lr}))
    ap = os.environ.get("HIL_MGMT_AP_LAN")
    if ap:
        kk = requests.get(ap.rstrip("/") + "/api/clients", auth=AUTH, headers=XRW, timeout=20).json()
        u = next((x for x in kk.get("units", []) if x.get("fm") == U.fm), None)
        check("mgmt: the parent lists the station again, with fm and mg in its sharing record", lambda: (
            u is not None and u.get("mg") == 2, u))


def mg_window(U):
    # the 30-minute window: closed once the unit has been up that long (unpaired for the check); the
    # admin password must not be the factory one, else the window is closed for that reason instead
    if U.pw == "admin":
        U.lan_apply({"sys": {"admin_pass": MGMT_PASS}})
        U.wait_signed(150)
    up = U.sstatus()["sys"]["uptime"]
    if up < 1805:
        time.sleep(1805 - up)
    U.unpair_lan()
    j = U.info().json()
    priv, pub = U.pair_body()
    r = requests.post(U.url + "/api/mgmt/pair", data=json.dumps({"pub": pub}), auth=("admin", U.pw), headers=XRW, timeout=30)
    check("mgmt: 30 minutes after the boot the parent-pairing window is closed (403 expired)", lambda: (
        r.status_code == 403 and "expired" in r.text and j["parent_pair"]["open"] is False, (r.status_code, r.text[:120], j["parent_pair"])))
    r = U.lpost("/api/mgmt/arm")
    j2 = U.info().json()
    check("mgmt: the local admin re-arms it (POST /api/mgmt/arm on the LAN): open for 30 min", lambda: (
        r.status_code == 200 and j2["parent_pair"]["open"] and j2["parent_pair"]["remaining_s"] > 1790, (r.text[:120], j2["parent_pair"])))
    r = requests.post(U.url + "/api/mgmt/pair", data=json.dumps({"pub": pub}), auth=("admin", U.pw), headers=XRW, timeout=30)
    check("mgmt: parent pairing works again in the armed window", lambda: (r.status_code == 200 and U.finish_pair(priv, pub, r.json()), r.text[:120]))
    r = requests.post(U.url + "/api/mgmt/arm", auth=("admin", U.pw), headers=XRW, timeout=15)
    check("mgmt: arming from the uplink side is refused", lambda: (r.status_code == 403, r.status_code))


def mg_factory(U):
    keep = U.lget("/api/config?export=1").json()
    key = U.key
    r, sig = U.spost("/api/factory")
    check("mgmt: signed POST /api/factory: 200, the reply signed with the key that admitted it", lambda: (
        r.status_code == 200 and sig, (r.status_code, sig, r.text[:80])))
    time.sleep(20)
    U.pw = "admin"
    st = U.wait_lan(180)
    check("mgmt: after the factory reset the unit is unpaired with the factory admin password", lambda: (
        st["sys"]["mgmt"]["paired"] is False and st["sys"]["default_pass"], st["sys"]["mgmt"]))
    r2, _ = U.sget("/api/status", key=key, base=U.lan)
    check("mgmt: the erased key is refused (401 unpaired)", lambda: (r2.status_code == 401 and r2.json()["code"] == "unpaired", r2.text[:80]))
    keep.pop("rev", None)
    r3 = U.lpost("/api/config", json.dumps(keep))
    U.pw = keep["sys"]["admin_pass"] or "admin"
    time.sleep(20)
    st = U.wait_lan(180)
    check("mgmt: the LAN export restores every setting (secrets included)", lambda: (
        r3.status_code == 200 and U.lget("/api/config?export=1").json()["halow"]["pass"] == keep["halow"]["pass"], r3.text[:100]))


def mg_ota(U):
    def upload(path, extra=""):
        data = open(path, "rb").read()
        r = requests.post(U.lan + f"/api/ota?size={len(data)}{extra}", files={"firmware": (os.path.basename(path), data)},
                          auth=("admin", U.pw), headers=XRW, timeout=900)
        return r
    good = os.environ.get("HIL_MGMT_OTA_BIN")
    broken = os.environ.get("HIL_MGMT_BROKEN_BIN")
    # /api/fwup/install: version, force and confirm_s (signed or LAN callers); without internet the job fails
    r, sig = U.spost("/api/fwup/install", args=[("version", "1.9.0"), ("force", "1"), ("confirm_s", "30")])
    check("mgmt: fwup install with confirm_s below 60: 400", lambda: (r.status_code == 400 and sig, r.text[:100]))
    r, sig = U.spost("/api/fwup/install", args=[("version", "1.9.0")])
    check("mgmt: fwup install without force of a version that is not the newest found: refused", lambda: (
        r.status_code in (400, 409) and sig, r.text[:120]))
    r, sig = U.spost("/api/fwup/install", args=[("confirm_s", "300"), ("force", "1"), ("version", "1.9.0")])
    check("mgmt: signed fwup install with force and confirm_s starts (the job then needs internet)", lambda: (
        r.status_code == 200 and sig and r.json()["state"] in ("downloading", "error"), r.text[:160]))
    end = time.time() + 120
    f = {}
    while time.time() < end:
        f = U.lget("/api/fwup").json()
        if f["state"] in ("error", "idle"):
            break
        time.sleep(3)
    record("mgmt: fwup install outcome on this bench", "INFO", {k: f.get(k) for k in ("state", "error", "installing")})
    if not good:
        record("mgmt: ota", "SKIP", "HIL_MGMT_OTA_BIN not set")
        return
    r = upload(good)
    time.sleep(15)
    st = U.wait_lan(180, cond=lambda s: s["sys"]["uptime"] < 120)
    f = U.lget("/api/fwup").json()
    check("mgmt: after an upload the new image is on trial (pending_verify, rollback by the bootloader)", lambda: (
        r.status_code == 200 and f["pending_verify"] and f["verify"]["rollback"] in ("bootloader", "app") and f["remaining_s"] > 0, f.get("verify")))
    r2 = U.lpost("/api/config", json.dumps({"sys": {"ntp": "x.example"}}))
    check("mgmt: config changes wait while the firmware is on trial (409 fw_pending_verify)", lambda: (
        r2.status_code == 409 and "fw_pending_verify" in r2.text, r2.text[:120]))
    end = time.time() + 150
    while time.time() < end and U.lget("/api/fwup").json()["pending_verify"]:
        time.sleep(5)
    f = U.lget("/api/fwup").json()
    check("mgmt: kept after 60 s healthy", lambda: (not f["pending_verify"] and f["verify_note"].startswith("kept"), f["verify_note"]))
    # an upload that asks for a confirm
    r = upload(good, "&confirm_s=200")
    time.sleep(15)
    U.wait_lan(180, cond=lambda s: s["sys"]["uptime"] < 120)
    time.sleep(70)
    f = U.lget("/api/fwup").json()
    check("mgmt: an upload with confirm_s waits for the confirm after 60 s healthy", lambda: (
        f["pending_verify"] and f["verify"]["confirm"] and not f["verify"]["confirmed"] and f["verify"]["healthy_s"] >= 60, f.get("verify")))
    r = U.lpost("/api/fwup/confirm")
    f = U.lget("/api/fwup").json()
    check("mgmt: POST /api/fwup/confirm keeps it", lambda: (r.status_code == 200 and not f["pending_verify"], (r.text[:100], f["verify_note"])))
    r = U.lpost("/api/fwup/confirm")
    check("mgmt: confirm with no firmware on trial: 409", lambda: (r.status_code == 409, r.status_code))
    if not broken:
        record("mgmt: broken image rollback", "SKIP", "HIL_MGMT_BROKEN_BIN not set")
        return
    fw0 = U.lstatus()["sys"]["fw"]
    r = upload(broken)
    time.sleep(15)
    st = U.wait_lan(180, cond=lambda s: s["sys"]["uptime"] < 120)
    f = U.lget("/api/fwup").json()
    check("mgmt: the broken image (HaLow off) boots on trial", lambda: (f["pending_verify"], f.get("verify")))
    t0 = time.time()
    st = U.wait_lan(800, cond=lambda s: s["sys"]["last_restart"]["cause"] == "fw_rollback")
    record("mgmt: broken image rolled back after", "INFO", f"{round(time.time() - t0)} s")
    f = U.lget("/api/fwup").json()
    check("mgmt: the broken image rolls back by itself (cause fw_rollback, previous image, not on trial)", lambda: (
        st["sys"]["last_restart"]["cause"] == "fw_rollback" and not f["pending_verify"] and st["sys"]["fw"] == fw0, st["sys"]["last_restart"]))


# ---- 1.10: tunnels and signed uploads (docs/MGMT.md §12) -------------------------------------------------------
# HIL_MGMT_URL is the via unit (paired with the test key). Tunnel settings:
#   HIL_MGMT_TUN_DEST      a unit in the via unit's clients tree (or its HaLow uplink's gateway), e.g. 192.168.160.100
#   HIL_MGMT_TUN_DEST_KEY  that unit's management key (hex), for signed requests and an upload through the tunnel;
#                          without it the destination is only read openly (GET /api/mgmt) and asked signed with the
#                          test key (it answers 401, which still proves the bytes went through)
#   HIL_MGMT_TUN_HOST      the via unit's address for the lease port (default: HIL_MGMT_URL's host)
#   HIL_MGMT_TUN_PORTS     lease port -> local port when the client reaches the via unit through forwards, e.g.
#                          "8080=18080,8081=18081" (default: the same port)
#   HIL_MGMT_TUN_DENY      an address the via unit must refuse (default 8.8.8.8)
#   HIL_MGMT_TUN_SLOW=1    also the 35 s idle timeout and a lease that runs out (ttl 60 s)

def _tun_cfg(U):
    from urllib.parse import urlparse
    host = os.environ.get("HIL_MGMT_TUN_HOST") or urlparse(U.url).hostname
    ports = {}
    for kv in os.environ.get("HIL_MGMT_TUN_PORTS", "").split(","):
        if "=" in kv:
            a, b = kv.split("=", 1)
            ports[int(a)] = int(b)
    return host, ports


def _tun_lease(U, ttl=None, body=None):
    b = body if body is not None else (json.dumps({"ttl_s": ttl}) if ttl is not None else None)
    r, sig = U.spost("/api/mgmt/tunnel", b)
    j = {}
    try:
        j = r.json()
    except ValueError:
        pass
    if isinstance(j.get("token"), str):
        secret(j["token"])
    return r, sig, j


def _tun_open(U, lease, dest, port=80, timeout=6.0):
    host, ports = _tun_cfg(U)
    return U.M.tunnel_connect(host, ports.get(lease["port"], lease["port"]), lease["token"], dest, port, timeout=timeout)


def _tun_refusal(U, lease, dest, port=80, token=None, line=None, timeout=8.0):
    """The via unit's answer to a tunnel request that should be refused: (code, text) or ("ok", "") / ("via", why)."""
    import socket
    host, ports = _tun_cfg(U)
    lp = ports.get(lease["port"], lease["port"])
    if line is not None:   # a raw request line
        s = socket.create_connection((host, lp), timeout=timeout)
        try:
            s.settimeout(timeout)
            if line:
                s.sendall(line)
            buf = b""
            while not buf.endswith(b"\n"):
                c = s.recv(1)
                if not c:
                    break
                buf += c
            ln = buf.decode("ascii", "replace").strip()
            m = re.fullmatch(r"HLRT1 ERR (\S+) ?(.*)", ln)
            return (m.group(1), m.group(2)) if m else (("ok", "") if ln == "HLRT1 OK" else ("via", ln or "closed"))
        finally:
            s.close()
    try:
        s = U.M.tunnel_connect(host, lp, token or lease["token"], dest, port, timeout=timeout)
        s.close()
        return "ok", ""
    except U.M.TunnelRefused as e:
        return e.code, e.text
    except OSError as e:
        return "via", str(e)


def _tun_http(U, lease, dest, method, path, query="", headers=None, body=b"", timeout=60):
    s = _tun_open(U, lease, dest)
    try:
        return U.M.http_over(s, method, path, query, headers=headers, body=body, host=dest, timeout=timeout)
    finally:
        s.close()


class _DestUnit:
    """The destination unit, reached only through the tunnel, as a MgmtUnit-like signer."""

    def __init__(self, U, lease, dest, key):
        self.U, self.lease, self.dest, self.key, self.M = U, lease, dest, key, U.M
        self.fm, self.nxt = None, None

    def req(self, method, path, args=(), body=None, ctype=None):
        from urllib.parse import quote, urlencode
        st, h, b = _tun_http(self.U, self.lease, self.dest, "GET", "/api/mgmt") if self.fm is None else (None, None, None)
        if st is not None:
            self.fm = json.loads(b)["fm"]
        if not self.nxt:   # the open GET /api/mgmt for the first nonce (the relays' agents use a 401 instead)
            st, h, b = _tun_http(self.U, self.lease, self.dest, "GET", "/api/mgmt")
            self.nxt = json.loads(b)["nonce"]
        n, self.nxt = self.nxt, None
        bb = body.encode() if isinstance(body, str) else (body or b"")
        ct = ctype if ctype is not None else ("application/json" if method == "POST" else "")
        hdr = {"X-HLR-Auth": self.M.sign_request(self.key, method, path, list(args), ct, bb, n, self.fm), "X-Requested-With": "hil"}
        if ct:
            hdr["Content-Type"] = ct
        st, h, rb = _tun_http(self.U, self.lease, self.dest, method, path, urlencode(list(args), quote_via=quote), hdr, bb)
        nx, rs = h.get("x-hlr-next"), h.get("x-hlr-rsig")
        ok = bool(nx and rs) and rs == self.M.reply_sig(self.key, n, st, nx, rb)
        if nx:
            self.nxt = nx
        return st, rb, ok


def mg_tunnel(U):
    M = U.M
    dest = os.environ.get("HIL_MGMT_TUN_DEST")
    deny = os.environ.get("HIL_MGMT_TUN_DENY", "8.8.8.8")
    st = U.sstatus()
    caps = st["sys"]["caps"]["mgmt"]
    check("tunnel: caps.mgmt.tunnel and caps.mgmt.ota are true (1.10)", lambda: (caps.get("tunnel") is True and caps.get("ota") is True, caps))
    info = U.info().json()
    check("tunnel: sys.boot in the signed status is GET /api/mgmt's boot id", lambda: (st["sys"].get("boot") == info["boot"], (st["sys"].get("boot"), info["boot"])))
    t0 = st["sys"]["mgmt"].get("tunnel") or {}
    check("tunnel: sys.mgmt.tunnel has leases, conns, refused, bytes_in, bytes_out", lambda: (
        {"leases", "conns", "refused", "bytes_in", "bytes_out"} <= set(t0), t0))
    if "refused_by" in t0:   # 1.10.1
        check("tunnel: refused_by counts every refusal per code", lambda: (
            set(t0["refused_by"]) == {"token", "dest", "busy", "memory", "connect"} and sum(t0["refused_by"].values()) == t0["refused"],
            t0["refused_by"]))
    heap0 = st["mem"]["int_free"] if "mem" in st else st["sys"].get("heap_free")
    # who may open one
    r = U.lpost("/api/mgmt/tunnel", json.dumps({"ttl_s": 120}))
    check("tunnel: a lease needs a signed request (LAN Basic: 403)", lambda: (r.status_code == 403, (r.status_code, r.text[:100])))
    for bad in ({"ttl_s": 30}, {"ttl_s": 601}, {"ttl_s": 120.5}, {"ttl_s": "300"}, [1]):
        r, sig, j = _tun_lease(U, body=json.dumps(bad))
        check(f"tunnel: lease with {json.dumps(bad)}: 400, signed", lambda: (r.status_code == 400 and sig, (r.status_code, j)))
    r, sig, L = _tun_lease(U)
    check("tunnel: bodyless signed lease: 300 s, port, 32-hex token, max_conns 4, signed", lambda: (
        r.status_code == 200 and sig and L.get("ok") is True and L["ttl_s"] == 300 and L["expires_s"] == 300 and L["max_conns"] == 4 and
        isinstance(L.get("port"), int) and 1 <= L["port"] <= 65535 and re.fullmatch(r"[0-9a-f]{32}", L.get("token", "")) is not None,
        (r.status_code, sig, L)))
    if r.status_code != 200:
        return
    s1 = U.sstatus()["sys"]["mgmt"]["tunnel"]
    check("tunnel: status lists one lease (from the opener's address)", lambda: (
        s1["leases"] == 1 and len(s1.get("list", [])) == 1 and 290 <= s1["list"][0]["expires_s"] <= 300 and s1.get("port") == L["port"], s1))
    opener = s1["list"][0]["from"] if s1.get("list") else None
    # refusals: token, malformed, dest
    bad_tok = "0" * 32 if L["token"] != "0" * 32 else "1" * 32
    check("tunnel: a wrong token: ERR token", lambda: (_tun_refusal(U, L, dest or deny, token=bad_tok)[0] == "token", None))
    check("tunnel: a malformed line: ERR token", lambda: (_tun_refusal(U, L, None, line=b"HELLO there\r\n")[0] == "token", None))
    check("tunnel: a line over 128 bytes: ERR token", lambda: (_tun_refusal(U, L, None, line=b"HLRT1 " + b"a" * 140)[0] == "token", None))
    t = time.time()
    rr = _tun_refusal(U, L, None, line=b"")
    check("tunnel: no request line: ERR token after about 5 s", lambda: (rr[0] == "token" and 4.5 <= time.time() - t <= 7.5, (rr, round(time.time() - t, 1))))
    tk = L["token"]
    check("tunnel: a malformed destination: ERR dest", lambda: (
        _tun_refusal(U, L, None, line=f"HLRT1 {tk} 192.168.1 80\r\n".encode())[0] == "dest", None))
    check(f"tunnel: {deny}:80 (not a unit): ERR dest", lambda: (_tun_refusal(U, L, deny)[0] == "dest", None))
    own = next((a for a in ((st.get("halow") or {}).get("ip"), (st.get("wan") or {}).get("ip")) if a and a != "0.0.0.0"), None)
    if own:
        check(f"tunnel: the via unit's own address ({own}): ERR dest", lambda: (_tun_refusal(U, L, own)[0] == "dest", None))
    if not dest:
        record("tunnel: through the tunnel", "SKIP", "HIL_MGMT_TUN_DEST not set")
    else:
        check(f"tunnel: {dest}:81 (port 80 only): ERR dest", lambda: (_tun_refusal(U, L, dest, 81)[0] == "dest", None))
        stt, h, b = _tun_http(U, L, dest, "GET", "/api/mgmt")
        dj = json.loads(b) if stt == 200 else {}
        check("tunnel: GET /api/mgmt of the destination through the tunnel (HLRT1 OK, then HTTP)", lambda: (
            stt == 200 and M.FM_RE.match(dj.get("fm", "")) and dj.get("api") == 1, (stt, dj)))
        dkey = os.environ.get("HIL_MGMT_TUN_DEST_KEY")
        if dkey:
            D = _DestUnit(U, L, dest, bytes.fromhex(dkey))
            sc, rb, ok = D.req("GET", "/api/status")
            check("tunnel: a signed status of the destination through the tunnel (reply signature checks out)", lambda: (
                sc == 200 and ok and json.loads(rb)["sys"]["mgmt"]["paired"], (sc, ok)))
        else:
            n = dj.get("nonce")
            auth = M.sign_request(U.key, "GET", "/api/status", [], "", b"", n, dj["fm"])
            sc, h, rb = _tun_http(U, L, dest, "GET", "/api/status", headers={"X-HLR-Auth": auth, "X-Requested-With": "hil"})
            check("tunnel: a signed request with another unit's key reaches the destination (401 kid/unpaired, fresh X-HLR-Next)", lambda: (
                sc == 401 and json.loads(rb).get("code") in ("kid", "unpaired") and M.NONCE_RE.match(h.get("x-hlr-next", "")), (sc, rb[:120])))
        # a bigger answer (the clients list) and the counters
        a = U.sstatus()["sys"]["mgmt"]["tunnel"]
        stt, h, b = _tun_http(U, L, dest, "GET", "/api/mgmt")
        z = U.sstatus()["sys"]["mgmt"]["tunnel"]
        check("tunnel: counters: opened +1, bytes_in and bytes_out grow", lambda: (
            z["opened"] == a["opened"] + 1 and z["bytes_in"] > a["bytes_in"] and z["bytes_out"] > a["bytes_out"], (a, z)))
        # 4 per lease, the 5th busy
        socks = []
        try:
            for i in range(4):
                socks.append(_tun_open(U, L, dest))
            check("tunnel: a 5th connection on one lease: ERR busy", lambda: (_tun_refusal(U, L, dest)[0] == "busy", None))
            z = U.sstatus()["sys"]["mgmt"]["tunnel"]
            check("tunnel: status counts the 4 open connections", lambda: (z["conns"] >= 4 and z["list"][0]["conns"] >= 4, z))
            # a new lease from the same address replaces the old one and closes its connections
            r, sig, L2 = _tun_lease(U, ttl=120)
            check("tunnel: a second lease from the same address replaces the first (ttl_s 120)", lambda: (
                r.status_code == 200 and sig and L2["ttl_s"] == 120 and L2["token"] != L["token"], (r.status_code, L2)))
            time.sleep(1)
            closed = 0
            for s in socks:
                try:
                    s.settimeout(5)
                    closed += s.recv(1) == b""
                except OSError:
                    closed += 1
            z = U.sstatus()["sys"]["mgmt"]["tunnel"]
            check("tunnel: ... and closes the old lease's connections", lambda: (closed == 4 and z["conns"] == 0 and z["leases"] == 1, (closed, z)))
            check("tunnel: the old token is refused (ERR token)", lambda: (_tun_refusal(U, L2, dest, token=L["token"])[0] == "token", None))
            L = L2
        finally:
            for s in socks:
                s.close()
        stt, h, b = _tun_http(U, L, dest, "GET", "/api/mgmt")
        check("tunnel: the new lease works", lambda: (stt == 200, stt))
        # bulk through the tunnel (1.10.1): a 2 MB multipart body to the destination's /api/ota, signed with the
        # via unit's key (wrong there: answered 401 only after the whole body went through, nothing written)
        junk = os.urandom(2 * 1024 * 1024)
        dj = json.loads(_tun_http(U, L, dest, "GET", "/api/mgmt")[2])
        nonce, fm0 = dj["nonce"], U.fm
        U.fm = dj["fm"]

        def via_tunnel(method, path, query, hdr, body):
            return _tun_http(U, L, dest, method, path, query, headers=hdr, body=body, timeout=400)
        t = time.time()
        try:
            stt, j, ok = U.supload(junk, nonce=nonce, sock_req=via_tunnel)
        finally:
            U.fm, U.nxt = fm0, None
        dt = time.time() - t
        z = U.sstatus()["sys"]
        check("tunnel: 2 MB through the tunnel reach the destination, its answer comes back (401: another unit's key)", lambda: (
            stt == 401 and isinstance(j, dict) and j.get("code") in ("kid", "unpaired"),
            (stt, j if isinstance(j, dict) else str(j)[:80], f"{round(dt)} s", f"via heap_min {z.get('heap_min')}")))
        if os.environ.get("HIL_MGMT_TUN_SLOW") == "1":
            s = _tun_open(U, L, dest)
            t = time.time()
            try:
                s.settimeout(45)
                d = s.recv(1)
            except OSError:
                d = b""
            s.close()
            check("tunnel: an idle tunnelled connection is closed after 30 s", lambda: (d == b"" and 29 <= time.time() - t <= 38, round(time.time() - t, 1)))
    # leak check, then close
    for i in range(10):
        if dest:
            _tun_http(U, L, dest, "GET", "/api/mgmt")
        else:
            _tun_refusal(U, L, deny)
    time.sleep(3)
    st2 = U.sstatus()
    heap1 = st2["mem"]["int_free"] if "mem" in st2 else st2["sys"].get("heap_free")
    check("tunnel: internal heap steady over 10 more tunnelled connections (within 8 KB)", lambda: (heap1 > heap0 - 8192, (heap0, heap1)))
    r, sig = U.spost("/api/mgmt/tunnel/close")
    check("tunnel: signed close ends the caller's lease ({closed: 1})", lambda: (r.status_code == 200 and sig and r.json().get("closed") == 1, r.text[:80]))
    check("tunnel: after the close: ERR token (the listener stays up while paired)", lambda: (_tun_refusal(U, L, dest or deny)[0] == "token", None))
    r, sig = U.spost("/api/mgmt/tunnel/close")
    check("tunnel: closing again: {closed: 0}", lambda: (r.status_code == 200 and r.json().get("closed") == 0, r.text[:80]))
    time.sleep(2)
    z = U.sstatus()["sys"]["mgmt"]["tunnel"]
    check("tunnel: no lease left, the listener still up (paired), refusals counted", lambda: (
        z["leases"] == 0 and z["port"] == L["port"] and z["refused"] > t0.get("refused", 0), z))
    # the local admin closes every lease
    r, sig, L3 = _tun_lease(U, ttl=60)
    r2 = U.lpost("/api/mgmt/tunnel/close")
    check("tunnel: a LAN admin (Basic) closes every lease", lambda: (r2.status_code == 200 and r2.json().get("closed") == 1, r2.text[:80]))
    if os.environ.get("HIL_MGMT_TUN_SLOW") == "1":
        r, sig, L4 = _tun_lease(U, ttl=60)
        time.sleep(63)
        rr = _tun_refusal(U, L4, dest or deny)
        z = U.sstatus()["sys"]["mgmt"]["tunnel"]
        check("tunnel: a lease that ran out (ttl 60 s): ERR token, gone from the status", lambda: (
            rr[0] == "token" and z["leases"] == 0, (rr, z)))
    _ = opener


def mg_sota(U):
    """Signed uploads to /api/ota (MGMT.md §12): refusals with small bodies first, then the real image."""
    M = U.M
    junk = os.urandom(8192)
    st0 = U.sstatus()
    up0, boot0 = st0["sys"]["uptime"], st0["sys"].get("boot")
    # before the signature: canonical refusals with a fresh nonce, unsigned
    args = M.upload_args(junk)
    stt, j, ok = U.supload(junk, args=[a for a in args if a[0] != "sha256"], sign_args=args)
    check("sota: no sha256 argument: 400 canonical, not signed", lambda: (stt == 400 and isinstance(j, dict) and j.get("code") == "canonical" and not ok, (stt, j)))
    stt, j, ok = U.supload(junk, args=[("sha256", "AB" * 32), ("size", str(len(junk)))], sign_args=args)
    check("sota: an upper-case sha256: 400 canonical", lambda: (stt == 400 and j.get("code") == "canonical", (stt, j)))
    stt, j, ok = U.supload(junk, args=[("sha256", M.sha256_hex(junk)), ("size", "0")], sign_args=args)
    check("sota: size 0: 400 canonical", lambda: (stt == 400 and j.get("code") == "canonical", (stt, j)))
    # tampering: signed with another hash than the one sent
    stt, j, ok = U.supload(junk, args=M.upload_args(junk), sign_args=M.upload_args(junk + b"x"))
    check("sota: arguments other than those signed: 401 signature", lambda: (stt == 401 and j.get("code") == "signature", (stt, j)))
    n = U.nonce()
    U.supload(junk, args=M.upload_args(junk[:100] + b"\0" * (len(junk) - 100)), nonce=n)
    stt, j, ok = U.supload(junk, nonce=n)
    check("sota: a nonce used twice: 401 nonce", lambda: (stt == 401 and j.get("code") == "nonce", (stt, j)))
    # after the signature: signed answers, nothing switched
    wrong = M.upload_args(junk[::-1])   # the right length, another hash
    stt, j, ok = U.supload(junk, args=wrong)
    check("sota: a SHA-256 that does not match: 400 image hash mismatch, signed", lambda: (
        stt == 400 and ok and j == {"ok": False, "error": "image hash mismatch"}, (stt, j, ok)))
    stt, j, ok = U.supload(junk, args=[("sha256", M.sha256_hex(junk)), ("size", str(len(junk) + 1))])
    check("sota: one byte short of size: 400 image hash mismatch, signed", lambda: (stt == 400 and ok and j.get("error") == "image hash mismatch", (stt, j)))
    stt, j, ok = U.supload(junk + b"!", args=M.upload_args(junk))
    check("sota: one byte more than size: 400 image hash mismatch, signed", lambda: (stt == 400 and ok and j.get("error") == "image hash mismatch", (stt, j)))
    stt, j, ok = U.supload(junk)
    check("sota: not a firmware image (right hash): 500 update failed, signed", lambda: (
        stt == 500 and ok and "bad magic" in str(j.get("error")), (stt, j)))
    stt, j, ok = U.supload(junk, args=sorted(M.upload_args(junk) + [("confirm_s", "30")]))
    check("sota: confirm_s 30: 400, signed", lambda: (stt == 400 and ok and "confirm_s" in str(j.get("error")), (stt, j)))
    big = M.upload_args(b"\xe9" * 100)
    big = [("sha256", dict(big)["sha256"]), ("size", "9999999")]
    stt, j, ok = U.supload(b"\xe9" * 100, args=big)
    check("sota: size above the OTA partition: 400 signed", lambda: (stt == 400 and ok and "larger" in str(j.get("error")), (stt, j)))
    stt, j, ok = U.supload(junk, csrf=False)
    check("sota: without X-Requested-With: 400, signed", lambda: (stt == 400 and ok, (stt, j)))
    r, sig = U.spost("/api/ota", "{}")
    check("sota: a signed JSON POST /api/ota (no file part): 400 canonical", lambda: (r.status_code == 400 and r.json().get("code") == "canonical", r.text[:120]))
    st1 = U.sstatus()
    check("sota: none of these restarted the unit or switched images", lambda: (
        st1["sys"].get("boot") == boot0 and st1["sys"]["uptime"] >= up0, (boot0, st1["sys"].get("boot"))))
    f = U.sget("/api/fwup")[0].json()
    check("sota: nothing on trial after the refusals", lambda: (not f.get("pending_verify"), f.get("verify")))
    good = os.environ.get("HIL_MGMT_OTA_BIN")
    if not good:
        record("sota: the real image", "SKIP", "HIL_MGMT_OTA_BIN not set")
        return
    image = open(good, "rb").read()
    t = time.time()
    stt, j, ok = U.supload(image, args=M.upload_args(image, 300))
    dt = time.time() - t
    check("sota: the real image, signed, confirm_s 300: 200 firmware updated, signed reply", lambda: (
        stt == 200 and ok and j.get("ok") is True and j.get("reboot") is True, (stt, j, ok, f"{len(image)} B in {round(dt)} s")))
    if stt != 200:
        return
    time.sleep(15)
    st = U.wait_signed(240, cond=lambda s: s["sys"].get("boot") != boot0)
    f = U.sget("/api/fwup")[0].json()
    check("sota: it boots on trial, waiting for the confirm", lambda: (f["pending_verify"] and f["verify"]["confirm"] and not f["verify"]["confirmed"], f.get("verify")))
    end = time.time() + 120
    while time.time() < end and U.sget("/api/fwup")[0].json()["verify"]["healthy_s"] < 60:
        time.sleep(5)
    r, sig = U.spost("/api/fwup/confirm")
    f = U.sget("/api/fwup")[0].json()
    check("sota: a signed POST /api/fwup/confirm keeps it", lambda: (r.status_code == 200 and sig and not f["pending_verify"], (r.text[:100], f.get("verify_note"))))


def _raw_http(base, raw, read=True, hold=0.0, timeout=60):
    """Send raw bytes to the unit's web port; optionally keep the connection silent for `hold` s, then read the
    answer (b"" when it closed without one). Returns (answer bytes, seconds until the answer or close)."""
    import socket
    from urllib.parse import urlparse
    u = urlparse(base)
    s = socket.create_connection((u.hostname, u.port or 80), timeout=timeout)
    t0 = time.time()
    try:
        s.sendall(raw)
        if hold:
            time.sleep(hold)
        if not read:
            return b"", time.time() - t0
        s.settimeout(timeout)
        data = b""
        while True:
            try:
                c = s.recv(4096)
            except OSError:
                break
            if not c:
                break
            data += c
        return data, time.time() - t0
    finally:
        s.close()


def mg_parser(U):
    """The web server's form parser (libraries/HLR_WebServer, 1.10): a multipart body that stops after its first
    boundary (the client closes, or stays silent) must not hold the web server or the console, and a form that did
    not complete must leave nothing for the next request."""
    from urllib.parse import urlparse
    host = urlparse(U.lan).hostname
    auth = "Basic " + base64.b64encode(f"admin:{U.pw}".encode()).decode()

    def head(path, n, ctype="multipart/form-data; boundary=XyZ"):
        return (f"POST {path} HTTP/1.1\r\nHost: {host}\r\nAuthorization: {auth}\r\nX-Requested-With: hil\r\n"
                f"Content-Type: {ctype}\r\nContent-Length: {n}\r\n\r\n").encode()

    def alive(within=30):
        t = time.time()
        r = requests.get(U.lan + "/api/status", auth=("admin", U.pw), headers=XRW, timeout=within)
        return r.status_code == 200, round(time.time() - t, 1)

    up0 = U.lstatus()["sys"]["uptime"]
    # 1. the headers and the first boundary line, then the client closes
    for path in ("/api/ota", "/api/config"):
        _raw_http(U.lan, head(path, 100000) + b"--XyZ\r\n", read=False)
        ok, dt = alive()
        check(f"parser: {path}: headers + first boundary, then closed: the web server answers again ({dt} s)", lambda: (ok and dt < 25, dt))
    # 2. ... then silent: answered 400 after the stall limit (20 s), the next request served right after
    data, dt = _raw_http(U.lan, head("/api/ota", 100000) + b"--XyZ\r\n", hold=0, timeout=60)
    check("parser: headers + first boundary, then silent: 400 after about 20 s", lambda: (
        data.startswith(b"HTTP/1.1 400") and 18 <= dt <= 30, (data[:40], round(dt, 1))))
    ok, dt = alive()
    check("parser: ... and the next request is served at once", lambda: (ok and dt < 5, dt))
    # 3. silent inside a part header and inside a text field
    for what, body in (("a part header", b"--XyZ\r\nContent-Disposition: form-data; name=\"a\"\r\n"),
                       ("a text field", b"--XyZ\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nvalue")):
        data, dt = _raw_http(U.lan, head("/api/ota", 100000) + body, timeout=60)
        check(f"parser: silent in {what}: 400, not a hang ({round(dt, 1)} s)", lambda: (data.startswith(b"HTTP/1.1 400") and dt <= 30, data[:40]))
    # 4. the console still answers (when we have it)
    if U.com:
        out = U.console.serial_reply("status", wait=4)
        check("parser: the console answers after the stalled forms", lambda: ('"sys"' in out, out[:80]))
    # 5. a form that did not complete leaves nothing behind: its text field "plain" must not stand in for the
    #    next request's body (before 1.10 arg("plain") found it)
    stale = b'{"sys":{"wan_watchdog_min":99999}}'
    body = (b"--XyZ\r\nContent-Disposition: form-data; name=\"plain\"\r\n\r\n" + stale + b"\r\n--XyZ\r\n"
            b'Content-Disposition: form-data; name="firmware"; filename="x.bin"\r\nContent-Type: application/octet-stream\r\n\r\n'
            + b"\x00" * 2000)
    _raw_http(U.lan, head("/api/ota", 100000) + body, read=False)
    time.sleep(2)
    r = U.lpost("/api/config/check", b"{}", headers={"Content-Type": "application/json"})
    j = r.json() if r.status_code == 200 else {}
    check("parser: an aborted form's fields do not reach the next request (config check of {} is ok)", lambda: (
        j.get("ok") is True, (r.status_code, r.text[:160])))
    # 6. a body over the limit is refused, the server goes on
    data, dt = _raw_http(U.lan, head("/api/config", 300 * 1024, "application/json") + b"{", timeout=30)
    check("parser: a JSON body over 256 KB is refused (400)", lambda: (data.startswith(b"HTTP/1.1 400"), data[:40]))
    ok, dt = alive()
    st = U.lstatus()
    check("parser: no restart through all of it", lambda: (ok and st["sys"]["uptime"] >= up0, (up0, st["sys"]["uptime"])))


def g_mgmt():
    """Signed management (firmware 1.9, docs/MGMT.md). Run by name: python tests/hil.py mgmt"""
    tiers = [t.strip() for t in os.environ.get("HIL_MGMT_TIERS", "basic,attacks,secrets,config,confirm").split(",") if t.strip()]
    need = ("HIL_MGMT_URL", "HIL_MGMT_LAN") + (("HIL_MGMT_COM",) if "basic" in tiers else ())   # the console: basic only
    missing = [k for k in need if not os.environ.get(k)]
    if missing:
        record("mgmt group", "SKIP", "set " + ", ".join(missing))
        return
    U = MgmtUnit()
    try:
        if U.info(U.lan).json().get("api") != 1:
            raise ValueError("no api 1")
    except Exception as e:  # noqa: BLE001
        record("mgmt group", "SKIP", f"the UUT has no signed management (firmware before 1.9?): {e}")
        return
    st = U.lstatus() if requests.get(U.lan + "/api/status", auth=("admin", "admin"), headers=XRW, timeout=15).status_code == 200 else None
    if st is None:
        U.pw = MGMT_PASS
    fns = {"basic": mg_basic, "attacks": mg_attacks, "secrets": mg_secrets, "config": mg_config, "confirm": mg_confirm,
           "slow": mg_slow, "window": mg_window, "factory": mg_factory, "ota": mg_ota, "tunnel": mg_tunnel, "sota": mg_sota,
           "parser": mg_parser}
    try:
        for t in tiers:
            print(f"--- mgmt tier {t}", flush=True)
            try:
                if t != "basic" and (U.key is None or not U.info().json().get("paired")):
                    r, ok = U.lan_pair()   # the other tiers need a key
                    if not ok:
                        raise RuntimeError(f"pairing on the LAN failed: {r.status_code} {r.text[:120]}")
                fns[t](U)
            except Exception as e:  # noqa: BLE001
                record(f"mgmt tier {t} aborted", False, f"{type(e).__name__}: {e}")
    finally:
        try:   # leave it unpaired with the factory admin password, as it came
            for pw in (U.pw, MGMT_PASS, "admin"):
                if requests.get(U.lan + "/api/status", auth=("admin", pw), headers=XRW, timeout=15).status_code == 200:
                    U.pw = pw
                    break
            U.unpair_lan()
            if U.pw != "admin":
                U.lan_apply({"sys": {"admin_pass": "admin"}})
        except Exception as e:  # noqa: BLE001
            record("mgmt: restore (unpaired, admin password)", False, f"{type(e).__name__}: {e}")


ALL = {"api": g_api, "validate": g_validate, "validate_morse": g_validate_morse, "net": g_net, "dns": g_dns,
       "clients": g_clients, "fwd": g_fwd, "e2e": g_e2e, "halow": g_halow, "wifi": g_wifi, "sys": g_sys, "ota": g_ota,
       "stress": g_stress, "usb": g_usb, "usbwan": g_usbwan, "multiwan": g_multiwan, "multibase": g_multibase,
       "meshgw": g_meshgw, "relay": g_relay, "mgmt": g_mgmt}
# groups that never use the phone (adb, its relays): a run of only these skips the phone preflight
PHONELESS = {"multibase", "relay", "usbwan", "mgmt"}
# groups that run only when named (they change BASE's settings and need a second HaLow station; mgmt its own bench)
BY_NAME = {"relay", "mgmt"}


def main():
    groups = sys.argv[1:] or [g for g in ALL if g not in BY_NAME]
    if not set(groups) <= PHONELESS:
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
            if g not in PHONELESS:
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
