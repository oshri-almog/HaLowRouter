"""
Ethernet (W5500 hat) test matrix for HaLowRouter.

Bench (2026-12-20):
  ddc4  RC32 + W5500 hat, eth LAN -> PC "Ethernet 2"; USB LAN 192.168.172.1 (mgmt, console COM30);
        HaLow STA of ed28.
  dd60  RC32 without hat, console COM5, HaLow STA of ed28.
  ed28  RC32 HaLow AP 192.168.150.1 + internet gateway, USB-tethered to a phone.

Every test that can break the PC's route over Ethernet 2 restores the bench before it returns.
Usage: python eth_matrix.py [test-id ...]    (no args = all; E-21 runs all three link speeds, E-21..E-23)
"""
import base64, gzip, http.client as httpc, json, os, re, socket, struct, subprocess, sys, threading, time

# The board under test, from the environment (defaults: the 2026-12-20 bench's ddc4):
#   ETHM_MGMT / ETHM_MGMT_SRC  router address + PC source address for management HTTP (its USB LAN;
#                              a board without USB LAN can use its Ethernet LAN address and the PC's lease)
#   ETHM_PC_ETH                the PC adapter cabled to the board's W5500     ETHM_CONSOLE  its console port
#   ETHM_PEER                  another HaLow station's address (E-14)          ETHM_AP       the HaLow AP
#   ETHM_NOHAT_COM             console of a board WITHOUT a hat (E-04; skipped when unset)
#   ETHM_TAG                   name used in the results file
E = os.environ.get
MGMT, MGMT_SRC = E("ETHM_MGMT", "192.168.172.1"), E("ETHM_MGMT_SRC", "192.168.172.100")
ED28, PC_ETH = E("ETHM_AP", "192.168.150.1"), E("ETHM_PC_ETH", "Ethernet 2")
CONSOLE, PEER, NOHAT_COM = E("ETHM_CONSOLE", "COM30"), E("ETHM_PEER", ""), E("ETHM_NOHAT_COM", "")
TAG = E("ETHM_TAG", "ddc4")
AUTH = "Basic " + base64.b64encode(b"admin:admin").decode()
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "eth_results.jsonl")
PC_MAC = ""   # filled from the PC adapter at start
ETH_GW = ""   # the board's Ethernet LAN address (the PC adapter's gateway)
RESULTS = []

# ------------------------------------------------------------------ helpers
def ps(cmd):
    return subprocess.run(["powershell", "-NoProfile", "-Command", cmd], capture_output=True, text=True).stdout.strip()

def pc_eth():
    j = ps(f"$a=Get-NetAdapter -Name '{PC_ETH}'; $i=(Get-NetIPAddress -AddressFamily IPv4 -InterfaceAlias '{PC_ETH}' -ErrorAction SilentlyContinue | Select-Object -First 1).IPAddress;"
           " @{status=$a.Status; speed=$a.LinkSpeed; full=$a.FullDuplex; ip=$i} | ConvertTo-Json -Compress")
    try: return json.loads(j)
    except Exception: return {}

def http(host, path, src, method="GET", body=None, auth=True, timeout=10, raw=False):
    c = httpc.HTTPConnection(host, 80, timeout=timeout, source_address=(src, 0))
    h = {"X-Requested-With": "x", "Connection": "close"}
    if auth: h["Authorization"] = AUTH
    if body is not None: h["Content-Type"] = "application/json"; body = json.dumps(body)
    c.request(method, path, body=body, headers=h)
    r = c.getresponse(); data = r.read(); c.close()
    if raw: return r.status, dict(r.getheaders()), data
    try: return r.status, json.loads(data)
    except Exception: return r.status, data

def mg(path, **kw): return http(MGMT, path, MGMT_SRC, **kw)

def ping(dst, src, n=10, size=32, w=1000):
    out = subprocess.run(["ping", "-S", src, "-n", str(n), "-l", str(size), "-w", str(w), dst], capture_output=True, text=True).stdout
    m = re.search(r"Sent = (\d+), Received = (\d+)", out); a = re.search(r"Average = (\d+)ms", out); mx = re.search(r"Maximum = (\d+)ms", out)
    sent, recv = (int(m.group(1)), int(m.group(2))) if m else (n, 0)
    # Windows counts "Destination host unreachable" replies as received: count real echo replies
    real = len(re.findall(r"Reply from [\d.]+: bytes=", out))
    return {"sent": sent, "recv": real, "avg": int(a.group(1)) if a else None, "max": int(mx.group(1)) if mx else None}

def wait(pred, timeout, step=2):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            v = pred()
            if v: return time.time() - t0, v
        except Exception: pass
        time.sleep(step)
    return None, None

def wait_mgmt(timeout=120, min_uptime_drop=None):
    def ok():
        s, d = mg("/api/status", timeout=3)
        return d if s == 200 and isinstance(d, dict) else None
    return wait(ok, timeout)

def reboot_ddc4():
    try: mg("/api/reboot", method="POST")
    except Exception: pass
    time.sleep(8)
    return wait_mgmt(150)

def set_cfg(patch):
    s, d = mg("/api/config", method="POST", body=patch, timeout=15)
    if s == 200 and isinstance(d, dict) and d.get("reboot"):
        time.sleep(8); wait_mgmt(150)
    return s, d

def eth_ip_ready(timeout=120):
    def ok():
        e = pc_eth(); ip = e.get("ip") or ""
        return e if e.get("status") == "Up" and ip.startswith(ETH_GW.rsplit(".", 1)[0] + ".") else None
    return wait(ok, timeout)

def logtext(host=MGMT, src=MGMT_SRC):
    s, h, d = http(host, "/api/log", src, raw=True)
    t = d.decode(errors="replace")
    try:
        j = json.loads(t); t = j.get("log", t) if isinstance(j, dict) else t
        if isinstance(t, list): t = "\n".join(map(str, t))
    except Exception: pass
    return t

def dns_query(server, src, name, timeout=4):
    q = struct.pack(">HHHHHH", 0x1234, 0x0100, 1, 0, 0, 0) + b"".join(bytes([len(p)]) + p.encode() for p in name.split(".")) + b"\0" + struct.pack(">HH", 1, 1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind((src, 0)); s.settimeout(timeout)
    try:
        s.sendto(q, (server, 53)); r, _ = s.recvfrom(1500)
    finally: s.close()
    an = struct.unpack(">H", r[6:8])[0]; rcode = r[3] & 0xF
    i = 12
    while r[i]: i += r[i] + 1
    i += 5; ips = []
    for _ in range(an):
        if r[i] & 0xC0 == 0xC0: i += 2
        else:
            while r[i]: i += r[i] + 1
            i += 1
        typ, cls, ttl, rdl = struct.unpack(">HHIH", r[i:i + 10]); i += 10
        if typ == 1 and rdl == 4: ips.append(socket.inet_ntoa(r[i:i + 4]))
        i += rdl
    return {"rcode": rcode, "answers": an, "a": ips}

def console(port, *cmds, wait_s=4):
    import serial
    s = serial.Serial(); s.port = port; s.baudrate = 115200; s.timeout = 0.3; s.dtr = False; s.rts = False
    s.open(); time.sleep(0.4); s.read(100000); out = {}
    for c in cmds:
        s.write((c + "\r\n").encode()); buf = b""; t = time.time()
        while time.time() - t < wait_s:
            try: d = s.read(8192)
            except Exception: d = b""; break
            if d: buf += d; t = time.time() - wait_s + 1.0
        out[c] = buf.decode(errors="replace")
    s.close(); return out

def console_json(port, cmd):
    t = console(port, cmd)[cmd]; i = t.find("{")
    return json.loads(t[i:t.rfind("}") + 1])

def record(tid, name, verdict, **detail):
    r = {"board": TAG, "id": tid, "name": name, "verdict": verdict, "t": time.strftime("%H:%M:%S"), **detail}
    RESULTS.append(r); print(json.dumps(r), flush=True)
    with open(OUT, "a") as f: f.write(json.dumps(r) + "\n")

_SRC = [None, 0]
def src():
    # PowerShell is slow: cache the PC address for 5 s
    if not _SRC[0] or time.time() - _SRC[1] > 5: _SRC[0], _SRC[1] = pc_eth().get("ip"), time.time()
    return _SRC[0]

# ------------------------------------------------------------------ tests
def t_detect():
    s, d = mg("/api/status"); e = d["eth"]; log = logtext()
    ok = e.get("present") and e.get("chip") == "w5500" and "VERSIONR=0x00" not in log
    record("E-01", "W5500 detected at boot", "PASS" if ok else "FAIL", eth=e, probe_line="VERSIONR=0x04" in log)

def t_link_report():
    s, d = mg("/api/status"); e = d["eth"]; p = pc_eth()
    ok = e.get("link") and p.get("status") == "Up" and str(e.get("speed")) in p.get("speed", "") and bool(e.get("full_duplex")) == bool(p.get("full"))
    record("E-03", "Link state/speed/duplex agree with the PC", "PASS" if ok else "FAIL", router=e, pc=p)

def t_dhcp():
    s, d = mg("/api/status"); p = pc_eth()
    lease = [l for l in d.get("leases", []) if l.get("mac", "").upper() == PC_MAC]
    ok = bool(lease) and lease[0]["ip"] == p.get("ip") and p["ip"].startswith(ETH_GW.rsplit(".", 1)[0] + ".")
    record("E-05", "DHCP lease to the PC (in pool, listed with its MAC)", "PASS" if ok else "FAIL", lease=lease, pc_ip=p.get("ip"))

def t_ping_gw():
    r = ping(ETH_GW, src(), n=100)
    record("E-07", "Ping router over Ethernet x100", "PASS" if r["recv"] == 100 else "FAIL", **r)

def t_ping_big():
    a = ping(ETH_GW, src(), n=20, size=1472); b = ping(ETH_GW, src(), n=20, size=4000)
    ok = a["recv"] == 20 and b["recv"] == 20
    record("E-08", "Ping router 1472 B (full frame) and 4000 B (fragmented) x20", "PASS" if ok else "FAIL", full=a, frag=b)

def t_frag_paths():
    # fragmented datagrams must be reassembled before NAT on every router they cross (ipfrag.cpp)
    s0 = mg("/api/status")[1].get("ipfrag", {})
    dd = PEER
    r = {"router_12000": ping(ETH_GW, src(), n=5, size=12000, w=3000),
         "usb_router_4000": ping(MGMT, MGMT_SRC, n=5, size=4000, w=3000),
         "ap_ed28_4000": ping(ED28, src(), n=5, size=4000, w=3000),
         "station_4000": ping(dd, src(), n=5, size=4000, w=3000),
         "internet_1.1.1.1_3000": ping("1.1.1.1", src(), n=5, size=3000, w=3000)}
    over = ping(ETH_GW, src(), n=2, size=20000, w=2000)
    s1 = mg("/api/status")[1].get("ipfrag", {})
    ok = all(v["recv"] >= 4 for v in r.values()) and over["recv"] == 0 and s1.get("drop_oversize", 0) >= s0.get("drop_oversize", 0) + 2
    ok = ok and s1.get("active") and mg("/api/status")[1]["eth"]["link"]
    record("E-28", "Fragmented IPv4 through the router on every path (+ >16 KB dropped and counted)", "PASS" if ok else "FAIL",
           **{k: f'{v["recv"]}/{v["sent"]}' for k, v in r.items()}, oversize=f'{over["recv"]}/{over["sent"]}',
           ipfrag={k: s1.get(k) for k in ("reassembled", "drop_oversize", "drop_nomem", "drop_bad", "timeouts")})

def t_web():
    s1, h, body = http(ETH_GW, "/", src(), raw=True)
    s2, _ = http(ETH_GW, "/api/status", src(), auth=False)
    s3, d = http(ETH_GW, "/api/status", src())
    html = gzip.decompress(body) if h.get("Content-Encoding") == "gzip" else body
    ok = s1 == 200 and s2 == 401 and s3 == 200 and b"<html" in html.lower()
    record("E-09", "Web UI and API over Ethernet (401 without login)", "PASS" if ok else "FAIL", index=s1, noauth=s2, auth=s3, bytes=len(body))
    has = b'data-k="eth.speed"' in html
    record("E-25", "Web UI has the Ethernet link-speed selector", "PASS" if has else "FAIL")

def t_http_tput():
    sp = []
    for _ in range(10):
        t0 = time.time(); s, h, b = http(ETH_GW, "/", src(), raw=True); sp.append(len(b) / (time.time() - t0))
    avg = sum(sp) / len(sp)
    record("E-10", "HTTP download router->PC x10 (42 KB page)", "PASS" if avg > 200e3 else "FAIL", avg_kBps=round(avg / 1e3), min_kBps=round(min(sp) / 1e3))

def t_dns():
    try:
        r = dns_query(ETH_GW, src(), "example.com")
        ok = r["rcode"] == 0 and r["a"]
    except Exception as e:
        r, ok = {"error": str(e)}, False
    record("E-11", "DNS proxy answers on the Ethernet LAN", "PASS" if ok else "FAIL", **r)

def t_clients():
    s, d = mg("/api/clients")
    lst = d if isinstance(d, list) else d.get("clients", d)
    txt = json.dumps(lst)
    mine = PC_MAC.lower() in txt.lower()
    s2, d2 = http(ED28, "/api/clients", src())
    shared = PC_MAC.lower() in json.dumps(d2).lower()
    record("E-12", "PC listed as an Ethernet client, and shared to the HaLow AP", "PASS" if mine and shared else "FAIL",
           on_ddc4=mine, on_ed28=shared, sample=[c for c in (lst if isinstance(lst, list) else []) if PC_MAC.lower() in json.dumps(c).lower()][:1])

def t_halow_route():
    a = ping(ED28, src(), n=20)
    record("E-13", "PC (Ethernet) -> HaLow AP ed28 x20", "PASS" if a["recv"] >= 19 else "FAIL", **a)
    dd = PEER
    b = ping(dd, src(), n=20)
    try:
        s, d = http(dd, "/api/status", src()); okh = s in (200, 403)   # 403: dd60 refuses admin from its HaLow (WAN) side by design
    except Exception as e: okh = False
    record("E-14", "PC (Ethernet) -> another HaLow station (ping x20 + web UI)", "PASS" if b["recv"] >= 19 and okh else "FAIL", ip=dd, ping=b, http_ok=okh)

def t_internet():
    a = ping("8.8.8.8", src(), n=20)
    try: dn = dns_query(ETH_GW, src(), "speed.cloudflare.com")
    except Exception as e: dn = {"error": str(e)}
    r = subprocess.run(["curl", "-s", "-m", "60", "--interface", src(), "-o", "NUL", "-w", "%{http_code} %{size_download} %{speed_download}",
                        "https://speed.cloudflare.com/__down?bytes=5000000"], capture_output=True, text=True).stdout.split()
    code, size, spd = (r + ["0", "0", "0"])[:3]
    ok = a["recv"] >= 19 and dn.get("a") and code == "200" and int(size) == 5000000
    record("E-15", "Internet from the Ethernet PC through HaLow (ping, DNS, 5 MB HTTPS)", "PASS" if ok else "FAIL",
           ping=a, dns=dn, http=code, mbit_s=round(float(spd) * 8 / 1e6, 2))

def t_concurrent():
    res = {}
    def go(k, s): res[k] = ping("8.8.8.8", s, n=20)
    th = [threading.Thread(target=go, args=("eth", src())), threading.Thread(target=go, args=("usb", MGMT_SRC))]
    [t.start() for t in th]; [t.join() for t in th]
    ok = res["eth"]["recv"] >= 19 and res["usb"]["recv"] >= 19
    record("E-16", "Ethernet LAN and USB LAN in use at the same time (internet ping x20 each)", "PASS" if ok else "FAIL", **res)

def t_reboot():
    before = src()
    t0 = time.time(); reboot_ddc4()
    t_mgmt = time.time() - t0
    dt, e = eth_ip_ready(150)
    t_ip = time.time() - t0
    p = ping(ETH_GW, src() or before, n=5)
    s, d = mg("/api/status")
    ok = e is not None and e.get("ip") == before and p["recv"] == 5 and d["eth"]["link"]
    record("E-06", "Same PC address after a router reboot", "PASS" if e and e.get("ip") == before else "FAIL", before=before, after=(e or {}).get("ip"))
    record("E-17", "Router reboot: Ethernet LAN back and serving", "PASS" if ok else "FAIL", mgmt_back_s=round(t_mgmt), pc_ip_back_s=round(t_ip), ping=p)

def t_stress():
    s, d0 = mg("/api/status"); up0 = d0["sys"]["uptime"]
    errs, n, byts = 0, 300, 0
    stop = threading.Event(); pres = {}
    def pinger(): pres["p"] = ping(ETH_GW, src(), n=120, size=1400)
    th = threading.Thread(target=pinger); th.start()
    t0 = time.time()
    for _ in range(n):
        try:
            s, h, b = http(ETH_GW, "/", src(), raw=True); byts += len(b)
            if s != 200: errs += 1
        except Exception: errs += 1
    dt = time.time() - t0; th.join()
    s, d1 = mg("/api/status"); log = logtext()
    downs = log.count("eth: link down")
    ok = errs == 0 and pres["p"]["recv"] >= 118 and d1["sys"]["uptime"] > up0 and d1["eth"]["link"] and d1["sys"]["heap_min"] > 20000
    record("E-18", "Load: 300 x 42 KB HTTP + 120 x 1400 B pings in parallel", "PASS" if ok else "FAIL", http_errors=errs, MB=round(byts / 1e6, 1),
           kBps=round(byts / dt / 1e3), ping=pres["p"], heap_min=d1["sys"]["heap_min"], rebooted=d1["sys"]["uptime"] <= up0, link_downs_in_log=downs)

def t_halow_outage():
    # HaLow off on ddc4: the Ethernet LAN must keep serving locally; then restore.
    set_cfg({"halow": {"mode": "off"}}); eth_ip_ready(120)
    p_gw = ping(ETH_GW, src(), n=10); p_in = ping("8.8.8.8", src(), n=5, w=800)
    try: s, _ = http(ETH_GW, "/api/status", src()); web = s == 200
    except Exception: web = False
    set_cfg({"halow": {"mode": "sta"}}); eth_ip_ready(120)
    dt, _ = wait(lambda: ping("8.8.8.8", src(), n=2)["recv"] > 0, 120, 3)
    ok = p_gw["recv"] == 10 and web and p_in["recv"] == 0 and dt is not None
    record("E-19", "HaLow uplink down: Ethernet LAN keeps working locally, internet returns after", "PASS" if ok else "FAIL",
           gw_ping=p_gw, web=web, inet_while_down=p_in, inet_back_s=round(dt) if dt else None)

def t_speed():
    for spd, want_mb, want_full in (("10", "10 Mbps", False), ("100", "100 Mbps", False), ("auto", "100 Mbps", True)):
        set_cfg({"eth": {"speed": spd}}); eth_ip_ready(120)
        time.sleep(3); p = pc_eth(); s, d = mg("/api/status"); log = logtext()
        pg = ping(ETH_GW, src(), n=20, size=1400)
        sp = []
        for _ in range(5):
            t0 = time.time(); s2, h, b = http(ETH_GW, "/", src(), raw=True); sp.append(len(b) / (time.time() - t0))
        forced_line = f"link forced to {spd} Mbps" in log if spd != "auto" else "link forced" not in log
        ok = p.get("speed") == want_mb and bool(p.get("full")) == want_full and pg["recv"] == 20 and forced_line
        tid = {"10": "E-21", "100": "E-22", "auto": "E-23"}[spd]
        record(tid, f"eth.speed={spd}: PC sees {want_mb} {'full' if want_full else 'half'} duplex, traffic OK", "PASS" if ok else "FAIL",
               pc=p, router_eth=d["eth"], ping=pg, http_kBps=round(sum(sp) / len(sp) / 1e3), log_ok=forced_line)

def t_speed_invalid():
    s, d0 = mg("/api/config"); up0 = mg("/api/status")[1]["sys"]["uptime"]
    s, r = mg("/api/config", method="POST", body={"eth": {"speed": "1000"}})
    s1, d1 = mg("/api/config"); up1 = mg("/api/status")[1]["sys"]["uptime"]
    ok = s != 200 or (isinstance(r, dict) and not r.get("ok"))
    ok = ok and "eth.speed" in json.dumps(r) and d1["eth"]["speed"] == d0["eth"]["speed"] and up1 >= up0
    record("E-24", "Invalid eth.speed rejected, config unchanged, no reboot", "PASS" if ok else "FAIL", status=s, reply=r)

def t_chip_auto():
    set_cfg({"eth": {"chip": "auto"}}); eth_ip_ready(120)
    s, d = mg("/api/status"); log = logtext()
    ok1 = d["eth"].get("present") and d["eth"].get("chip") == "w5500" and "VERSIONR=0x04" in log and "W5100 probe" not in log
    set_cfg({"eth": {"chip": "w5500"}}); eth_ip_ready(120)
    s, d2 = mg("/api/status")
    record("E-02", "Chip auto-detect finds the W5500 (and explicit w5500 still works)", "PASS" if ok1 and d2["eth"].get("present") else "FAIL",
           auto=d["eth"], explicit=d2["eth"])

def t_no_hat():
    if not NOHAT_COM:
        record("E-04", "Board without a hat, eth enabled", "SKIP", reason="no board without a hat on this bench (ETHM_NOHAT_COM unset)"); return
    DD60_COM = NOHAT_COM
    console(DD60_COM, 'config set {"eth":{"mode":"lan"}}', wait_s=6); time.sleep(25)
    st = console_json(DD60_COM, "status"); lg = console(DD60_COM, "log", wait_s=5)["log"]
    ok = (not st["eth"].get("present")) and st["halow"]["connected"] and "no Ethernet chip answered" in lg and "panic" not in st["sys"].get("reset_reason", "")
    console(DD60_COM, 'config set {"eth":{"mode":"off"}}', wait_s=6); time.sleep(25)
    st2 = console_json(DD60_COM, "status")
    record("E-04", "Board without a hat, eth enabled: clear log message, everything else keeps working", "PASS" if ok and st2["halow"]["connected"] else "FAIL",
           eth=st["eth"], halow_connected=st["halow"]["connected"], reset_reason=st["sys"].get("reset_reason"))

def t_validate():
    cases = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "validate_cases.json")))
    cases = [c for c in cases if "eth" in json.dumps(c[1])]
    bad = []
    for c in cases:
        name, patch, expect = c[0], c[1], c[2]
        out = console(CONSOLE, "config check " + json.dumps(patch, separators=(",", ":")), wait_s=3)
        txt = list(out.values())[0]
        good = (expect is None and ("OK" in txt or '"ok":true' in txt)) or (expect is not None and expect.lower() in txt.lower())
        if not good: bad.append({"case": name, "expect": expect, "got": txt.strip()[-200:]})
    record("E-29", f"Config validation cases touching eth ({len(cases)})", "PASS" if not bad else "FAIL", failures=bad)

def t_latency():
    e = ping(ETH_GW, src(), n=30); u = ping(MGMT, MGMT_SRC, n=30)
    record("E-27", "Latency: Ethernet LAN vs USB LAN to the router", "PASS" if e["avg"] is not None and e["avg"] <= 3 else "FAIL", eth=e, usb=u)

ORDER = [("E-01", t_detect), ("E-03", t_link_report), ("E-05", t_dhcp), ("E-07", t_ping_gw), ("E-08", t_ping_big), ("E-28", t_frag_paths),
         ("E-09", t_web), ("E-10", t_http_tput), ("E-11", t_dns), ("E-12", t_clients), ("E-13", t_halow_route),
         ("E-15", t_internet), ("E-16", t_concurrent), ("E-27", t_latency), ("E-24", t_speed_invalid), ("E-29", t_validate),
         ("E-18", t_stress), ("E-06", t_reboot), ("E-02", t_chip_auto), ("E-21", t_speed), ("E-19", t_halow_outage), ("E-04", t_no_hat)]

if __name__ == "__main__":
    j = ps(f"$a=Get-NetAdapter -Name '{PC_ETH}'; $g=(Get-NetRoute -InterfaceAlias '{PC_ETH}' -DestinationPrefix 0.0.0.0/0 -ErrorAction SilentlyContinue | Select-Object -First 1).NextHop; @{{mac=$a.MacAddress; gw=$g}} | ConvertTo-Json -Compress")
    info = json.loads(j); PC_MAC = info["mac"].replace("-", ":"); ETH_GW = info["gw"]
    if not ETH_GW: raise SystemExit(f"{PC_ETH} has no gateway: is the board's Ethernet LAN up?")
    if not PEER: raise SystemExit("set ETHM_PEER to another HaLow station address")
    want = set(sys.argv[1:])
    for tid, fn in ORDER:
        if want and tid not in want: continue
        try: fn()
        except Exception as ex:
            record(tid, fn.__name__, "ERROR", error=repr(ex))
