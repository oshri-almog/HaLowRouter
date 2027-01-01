#!/usr/bin/env python3
"""Smoke test of the web UI against mock_server.py: the mesh gateway pieces (several gateways on one
mesh), and the USB uplink, Location and Battery pieces.

Starts tools/mock_server.py on a free port in each world and drives the UI in Microsoft Edge
(or Chrome) through Playwright, as screenshots.py does:

  1. --mesh gw --mesh-conflict: the overview shows the conflict banner ("is also announced by") and
     two gateway rows; on the HaLow page, gateway number 2 and "Fill IP and pool" set the HaLow LAN
     to .2 with the pool .125-.149, DHCP and NAT on, and turn the DNS proxy on.
  2. --mesh point: "Use" in gateway 2's row posts /api/mesh/use?gw=2 (200); the HaLow card then
     says "pinned" and gateway 2 is "selected". "Auto" posts gw=auto (200) and the card says "auto".
  3. --usb-wan: the WAN card names USB; the USB card shows the uplink with its gateway 10.48.1.1;
     the Location and Battery cards are shown; the USB page offers "Uplink (WAN)"; WAN / Uplinks
     has the USB row with the static address 10.48.1.2. 1.11: a position posted to /api/gps/position shows as
     "From the host" on the overview and on the Location page, beside the receiver's own, and goes with "clear";
     on the Wi-Fi page "Keep apart" and "Blocked devices" are saved (wifi.lan.isolate, wifi.blocked as a list).
  4. --board xiao: the USB page has no "Uplink (WAN)" (caps.usb_modes) and POST usb.mode "wan" is
     refused (400).
  5. --bignet: the Clients page asks for /api/clients?watch=1 (the mock answers it), its map shows link status
     (dBm, ms, a weak or dead link marked, the legend line, the Internet box as tall as a unit's),
     the table has the Signal (both sides) and Ping columns, and a focused, hovered box is the same element
     after a refresh that changed the values (patched in place, not rebuilt).
  6. --mgmt (signed management, 1.9): the "Keep these settings?" banner counts down and Keep posts
     /api/config/confirm?rev=<the pending rev> (the banner goes); the System page's Management card says
     paired with the key id; on the HaLow page the masked password says "unchanged (set)", the open-network
     box disables it, and Save posts halow.open true with an empty password (the mock's GET then reports
     an open network); posting the masked document back unchanged keeps the password (LAN export). 1.10: the
     card lists the tunnel lease with its counters, Close tunnels posts /api/mgmt/tunnel/close and the lease goes;
     Only from (remote admin) posts sys.remote_admin_from as a list and shows it again after a reload.

One PASS/FAIL line per check; exits 0 only if every check passed.

    pip install playwright
    python firmware/tools/ui_smoke.py                    # uses the installed Edge
    python firmware/tools/ui_smoke.py --channel chrome
"""
import argparse
import pathlib
import re
import socket
import subprocess
import sys
import time
import urllib.request

from playwright.sync_api import sync_playwright

HERE = pathlib.Path(__file__).resolve().parent
RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append(bool(ok))
    print(f"{'PASS' if ok else 'FAIL'} {name}" + (f" ({detail})" if detail and not ok else ""))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def mock(args):
    """Starts the mock server in a world; returns (process, base URL) once /api/status answers."""
    port = free_port()
    srv = subprocess.Popen([sys.executable, "-I", str(HERE / "mock_server.py"), "--port", str(port)] + args,
                           stdout=subprocess.DEVNULL)
    url = f"http://127.0.0.1:{port}"
    for _ in range(50):
        try:
            urllib.request.urlopen(url + "/api/status", timeout=1)
            return srv, url
        except OSError:
            time.sleep(0.2)
    srv.terminate()
    raise SystemExit(f"mock server {' '.join(args)} did not start")


def open_ui(br, url, mesh=True):
    pg = br.new_context(viewport={"width": 1280, "height": 900}).new_page()
    pg.goto(url + "/")
    pg.wait_for_selector("#p-status:not(.hide)")
    if mesh:
        pg.wait_for_function("typeof S !== 'undefined' && S && S.halow && S.halow.mesh")
    return pg


def gw_world(br):
    srv, url = mock(["--mesh", "gw", "--mesh-conflict"])
    try:
        pg = open_ui(br, url)
        pg.wait_for_selector("#meshWarn:not(.hide)", timeout=5000)
        txt = pg.text_content("#meshWarnTxt") or ""
        check("gw: conflict banner shows the id conflict", "is also announced by" in txt, txt)
        n = pg.locator("#stMeshGw tr").count() - 1   # the header row
        check("gw: gateway table has 2 rows", n == 2, f"{n} rows")
        pg.evaluate("go('halow')")
        pg.wait_for_selector("#p-halow:not(.hide)")
        pg.select_option('[data-k="halow.mesh_gw_id"]', "2")
        pg.click("#meshFillBtn")
        r = pg.evaluate("({l: C.halow.lan, p: C.sys.dns_proxy, k: C.halow.mesh_gw_id})")
        l = r["l"]
        check("gw: Fill IP and pool for gateway 2",
              r["k"] == 2 and l["ip"].endswith(".2") and l["dhcp_start"].endswith(".125") and
              l["dhcp_end"].endswith(".149") and l["dhcp"] is True and l["nat"] is True and r["p"] is True, str(r))
    finally:
        srv.terminate()


def point_world(br):
    srv, url = mock(["--mesh", "point"])
    try:
        pg = open_ui(br, url)
        pg.wait_for_selector("#stMeshCard:not(.hide)")
        row2 = pg.locator("#stMeshGw tr", has=pg.locator("td:first-child", has_text=re.compile(r"^2 ")))
        with pg.expect_response(lambda r: "/api/mesh/use?gw=2" in r.url and r.request.method == "POST") as ri:
            row2.locator("button", has_text="Use").click()
        check("point: Use posts /api/mesh/use?gw=2 -> 200", ri.value.status == 200, str(ri.value.status))
        pg.wait_for_function("document.querySelector('#stHalow').innerText.includes('pinned')", timeout=5000)
        check("point: the HaLow card says pinned", "pinned" in pg.inner_text("#stHalow"))
        st = row2.locator("td").nth(5).inner_text().strip()
        check("point: gateway 2 is selected", st == "selected", st)
        with pg.expect_response(lambda r: "/api/mesh/use?gw=auto" in r.url and r.request.method == "POST") as ri:
            pg.locator("#stMeshGw button", has_text="Auto").click()
        check("point: Auto posts /api/mesh/use?gw=auto -> 200", ri.value.status == 200, str(ri.value.status))
        pg.wait_for_function("document.querySelector('#stHalow').innerText.includes(', auto;')", timeout=5000)
        check("point: the HaLow card says auto", ", auto;" in pg.inner_text("#stHalow"))
    finally:
        srv.terminate()


def usb_wan_world(br):
    srv, url = mock(["--usb-wan"])
    try:
        pg = open_ui(br, url, mesh=False)
        pg.wait_for_function("document.querySelector('#stUsb').innerText.includes('10.48.1.1')", timeout=5000)
        check("usb-wan: the WAN card names USB", "USB" in pg.inner_text("#stWan"), pg.inner_text("#stWan"))
        check("usb-wan: the USB card shows the uplink", "wan" in pg.inner_text("#stUsb"), pg.inner_text("#stUsb"))
        check("usb-wan: the Location card shows a position", "Position" in pg.inner_text("#stGps"), pg.inner_text("#stGps"))
        check("usb-wan: the Battery card is shown", pg.is_visible("#stBatCard") and "V" in pg.inner_text("#stBat"),
              pg.inner_text("#stBat"))
        pg.evaluate("go('usb')")
        pg.wait_for_selector("#p-usb:not(.hide)")
        v = pg.eval_on_selector('[data-k="usb.mode"]', "e => e.value")
        check("usb-wan: the USB page is on Uplink (WAN)", v == "wan", v)
        pg.evaluate("go('wan')")
        pg.wait_for_selector("#p-wan:not(.hide)")
        ip = pg.eval_on_selector('[data-k="wan.ifs.usb.ip"]', "e => e.value")
        check("usb-wan: WAN / Uplinks has the USB row", ip == "10.48.1.2", ip)
        send = "p => api('/api/gps/position', {method: 'POST', body: JSON.stringify(p)}).then(refresh)"
        pg.evaluate(send, {"lat": 12.5, "lon": -45.25, "acc_m": 8, "age_s": 3, "ttl_s": 120, "src": "segap"})
        pg.evaluate("go('gps')")
        pg.wait_for_selector("#gpsHostRow:not(.hide)", timeout=5000)
        row, card = pg.inner_text("#gpsHost"), pg.inner_text("#stGps") or pg.text_content("#stGps")
        check("usb-wan: the host's position on the Location page", "12.500000, -45.250000" in row and "within 8 m, from segap" in row, row)
        check("usb-wan: ... and on the overview, beside the receiver's own", "From the host" in card and "37.7694" in card, card)
        pg.evaluate(send, {"clear": True})
        pg.wait_for_selector("#gpsHostRow", state="hidden", timeout=5000)
        check("usb-wan: clear takes it away", not pg.is_visible("#gpsHostRow"))
        bad = pg.evaluate("api('/api/gps/position', {method: 'POST', body: '{\"lat\": 91, \"lon\": 0}'}).then(() => '', e => e.message)")
        check("usb-wan: a wrong latitude is refused", bad == "lat must be a number between -90 and 90", bad)
        pg.evaluate("go('wifi')")
        pg.wait_for_selector("#p-wifi:not(.hide)")
        pg.check('[data-k="wifi.lan.isolate"]')
        pg.fill('[data-k="wifi.blocked"]', "02:00:5e:10:00:01, 02:00:5E:10:00:02")
        with pg.expect_request(lambda r: r.url.endswith("/api/config") and r.method == "POST") as rq:
            pg.locator("#saveBar button", has_text=re.compile("save", re.I)).first.click()
        w = rq.value.post_data_json.get("wifi", {})
        check("usb-wan: Save posts Keep apart and the blocked devices", w.get("lan", {}).get("isolate") is True and
              w.get("blocked") == ["02:00:5e:10:00:01", "02:00:5E:10:00:02"], str(w))
    finally:
        srv.terminate()


def xiao_world(br):
    srv, url = mock(["--board", "xiao"])
    try:
        pg = open_ui(br, url, mesh=False)
        pg.evaluate("go('usb')")
        pg.wait_for_selector("#p-usb:not(.hide)")
        opts = pg.eval_on_selector_all('[data-k="usb.mode"] option', "o => o.map(x => x.value)")
        check("xiao: no Uplink (WAN) on the USB page", "wan" not in opts, str(opts))
        st = pg.evaluate("""fetch('/api/config', {method: 'POST', headers: {'Content-Type': 'application/json'},
                            body: JSON.stringify({usb: {mode: 'wan'}})}).then(r => r.status)""")
        check("xiao: POST usb.mode wan -> 400", st == 400, str(st))
    finally:
        srv.terminate()


def bignet_world(br):
    srv, url = mock(["--bignet"])
    try:
        pg = open_ui(br, url, mesh=False)
        asked = []
        pg.on("request", lambda r: "/api/clients" in r.url and asked.append(r.url.split("/api/", 1)[1]))
        pg.evaluate("go('clients')")
        pg.wait_for_selector("#clTopo .lq", state="attached", timeout=5000)
        check("bignet: the page asks for clients?watch=1", bool(asked) and all(u == "clients?watch=1" for u in asked), str(asked))
        txt = pg.inner_text("#clTopo")
        check("bignet: the map shows signal and ping", "dBm" in txt and " ms" in txt, txt[:200])
        check("bignet: the map shows both signal sides", re.search(r"-\d+/-\d+ dBm", txt) is not None, txt[:200])
        pg.wait_for_selector("#clTopo .lk.warn, #clTopo .lk.bad", state="attached", timeout=8000)
        check("bignet: a weak or dead link is marked", True)
        check("bignet: the legend explains link status", pg.is_visible("#clLk"))
        hs = pg.evaluate("[...document.querySelectorAll('#clTopo g.tn')].map(g => [g.querySelector('text.b').textContent, "
                         "+g.querySelector('rect').getAttribute('height'), g.classList.contains('rt')])")
        inet = [h for n, h, rt in hs if n == "Internet"]
        units = {h for n, h, rt in hs if rt}
        check("bignet: the Internet box is as tall as a unit box", len(inet) == 1 and units == set(inet), str(hs[:4]))
        th = pg.inner_text("#clDev tr:first-child")
        check("bignet: Signal (both sides) and Ping columns", "Signal (both sides)" in th and "Ping" in th, th)
        box = '#clTopo [data-rk="u:halow-xiao-3f10"]'
        pg.hover(box)
        pg.focus(box)
        pg.evaluate("b => { document.querySelector(b)._mark = 1; window._lv = document.querySelector('#clTopo')._h; }", box)
        pg.wait_for_function("document.querySelector('#clTopo')._h !== window._lv", timeout=12000)   # a refresh with new values
        same = pg.evaluate("b => { const e = document.querySelector(b); return !!e && e._mark === 1 && "
                           "document.activeElement === e && e.matches(':hover'); }", box)
        check("bignet: the focused, hovered box survives a refresh", same)
    finally:
        srv.terminate()


def mgmt_world(br):
    srv, url = mock(["--mgmt"])
    try:
        pg = open_ui(br, url, mesh=False)
        pg.wait_for_selector("#pendCard:not(.hide)", timeout=6000)
        t1 = pg.inner_text("#pendTxt")
        pg.wait_for_timeout(1300)
        t2 = pg.inner_text("#pendTxt")
        check("mgmt: the Keep these settings? banner counts down", "7c41e09ab2d35f18" in t1 and t1 != t2, f"{t1!r} / {t2!r}")
        with pg.expect_response(lambda r: "/api/config/confirm?rev=7c41e09ab2d35f18" in r.url and r.request.method == "POST") as ri:
            pg.click("#pendCard .btn.pri")
        check("mgmt: Keep posts /api/config/confirm?rev=<pending rev> -> 200", ri.value.status == 200, str(ri.value.status))
        pg.wait_for_selector("#pendCard.hide", state="attached", timeout=6000)
        check("mgmt: the banner goes once kept", True)
        pg.evaluate("go('system')")
        pg.wait_for_selector("#p-system:not(.hide)")
        pg.wait_for_function("document.querySelector('#mgmtKv').innerText.includes('ba7d4e6aec199216')", timeout=6000)
        check("mgmt: the Management card says paired with the key id", "yes" in pg.inner_text("#mgmtKv") and pg.is_visible("#mgmtUnpairB"),
              pg.inner_text("#mgmtKv"))
        kvt = pg.inner_text("#mgmtKv")
        check("mgmt: the card lists the tunnel lease and its counters (1.10)", "from 192.168.170.100" in kvt and "9 opened, 2 refused" in kvt
              and pg.is_visible("#mgmtTunCloseB"), kvt)
        pg.once("dialog", lambda d: d.accept())
        with pg.expect_response(lambda r: r.url.endswith("/api/mgmt/tunnel/close") and r.request.method == "POST") as ri:
            pg.click("#mgmtTunCloseB")
        check("mgmt: Close tunnels posts /api/mgmt/tunnel/close -> 200", ri.value.status == 200, str(ri.value.status))
        pg.wait_for_function("!document.querySelector('#mgmtKv').innerText.includes('from 192.168.170.100')", timeout=6000)
        check("mgmt: the lease is gone from the card, the button hidden", not pg.is_visible("#mgmtTunCloseB"), pg.inner_text("#mgmtKv"))
        # remote admin limited to networks (sys.remote_admin_from, 1.10), on the port forwards page
        pg.evaluate("go('fw')")
        pg.wait_for_selector("#p-fw:not(.hide)")
        pg.check('[data-k="sys.remote_admin"]')
        pg.fill('[data-k="sys.remote_admin_from"]', "192.168.81.0/24, 100.64.0.0/10")
        with pg.expect_request(lambda r: r.url.endswith("/api/config") and r.method == "POST") as rq:
            pg.click("#saveBar .btn.pri")
        sb = (rq.value.post_data_json or {}).get("sys", {})
        check("mgmt: Only from posts sys.remote_admin_from as a list", sb.get("remote_admin_from") == ["192.168.81.0/24", "100.64.0.0/10"],
              str(sb.get("remote_admin_from")))
        pg.wait_for_timeout(1500)
        pg.evaluate("loadCfg()")
        pg.wait_for_timeout(800)
        v = pg.input_value('[data-k="sys.remote_admin_from"]')
        check("mgmt: ... and shows it again after a reload", v == "192.168.81.0/24, 100.64.0.0/10", repr(v))
        pg.evaluate("go('halow')")
        pg.wait_for_selector("#p-halow:not(.hide)")
        ph = pg.eval_on_selector('[data-pw="halow"]', "e => [e.placeholder, e.value, e.disabled]")
        check("mgmt: the masked HaLow password says unchanged (set)", ph == ["unchanged (set)", "", False], str(ph))
        pg.check('[data-k="halow.open"]')
        dis = pg.eval_on_selector('[data-pw="halow"]', "e => [e.disabled, e.placeholder]")
        check("mgmt: the open-network box disables the password", dis == [True, "open network"], str(dis))
        with pg.expect_request(lambda r: r.url.endswith("/api/config") and r.method == "POST") as rq:
            pg.click("#saveBar .btn.pri")
        body = rq.value.post_data_json or {}
        h = body.get("halow", {})
        check("mgmt: Save posts halow.open true with an empty password", h.get("open") is True and h.get("pass") == "", str({k: h.get(k) for k in ("open", "pass")}))
        c = pg.evaluate("fetch('/api/config').then(r => r.json())")
        check("mgmt: the network is open afterwards (GET: open, pass_set false)", c["halow"]["open"] is True and c["halow"]["pass_set"] is False,
              str({k: c["halow"].get(k) for k in ("open", "pass_set")}))
        ap0 = pg.evaluate("fetch('/api/config?export=1').then(r => r.json())")["wifi"]["ap_pass"]
        st = pg.evaluate("fetch('/api/config').then(r => r.json()).then(c => fetch('/api/config', {method: 'POST', "
                         "headers: {'Content-Type': 'application/json', 'X-Requested-With': 'fetch'}, body: JSON.stringify(c)}).then(r => r.status))")
        ap1 = pg.evaluate("fetch('/api/config?export=1').then(r => r.json())")["wifi"]["ap_pass"]
        check("mgmt: posting the masked document back keeps the Wi-Fi AP password", st == 200 and ap0 and ap0 == ap1, f"{st} {bool(ap0)} {ap0 == ap1}")
    finally:
        srv.terminate()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--channel", default="msedge", help="installed browser to drive: msedge or chrome")
    a = ap.parse_args()
    with sync_playwright() as p:
        br = p.chromium.launch(channel=a.channel)
        for world in (gw_world, point_world, usb_wan_world, xiao_world, bignet_world, mgmt_world):
            try:
                world(br)
            except Exception as e:   # a timeout or a missing element fails the world, not the run
                check(f"{world.__name__}: ran to the end", False, str(e).splitlines()[0])
        br.close()
    print(f"ui_smoke: {sum(RESULTS)}/{len(RESULTS)} checks passed")
    return 0 if RESULTS and all(RESULTS) else 1


if __name__ == "__main__":
    sys.exit(main())
