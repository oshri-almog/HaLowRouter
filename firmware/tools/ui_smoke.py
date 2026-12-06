#!/usr/bin/env python3
"""Smoke test of the web UI's mesh gateway pieces (several gateways on one mesh) against mock_server.py.

Starts tools/mock_server.py on a free port in each mesh world and drives the UI in Microsoft Edge
(or Chrome) through Playwright, as screenshots.py does:

  1. --mesh gw --mesh-conflict: the overview shows the conflict banner ("is also announced by") and
     two gateway rows; on the HaLow page, gateway number 2 and "Fill IP and pool" set the HaLow LAN
     to .2 with the pool .125-.149, DHCP and NAT on, and turn the DNS proxy on.
  2. --mesh point: "Use" in gateway 2's row posts /api/mesh/use?gw=2 (200); the HaLow card then
     says "pinned" and gateway 2 is "selected". "Auto" posts gw=auto (200) and the card says "auto".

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


def open_ui(br, url):
    pg = br.new_context(viewport={"width": 1280, "height": 900}).new_page()
    pg.goto(url + "/")
    pg.wait_for_selector("#p-status:not(.hide)")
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--channel", default="msedge", help="installed browser to drive: msedge or chrome")
    a = ap.parse_args()
    with sync_playwright() as p:
        br = p.chromium.launch(channel=a.channel)
        for world in (gw_world, point_world):
            try:
                world(br)
            except Exception as e:   # a timeout or a missing element fails the world, not the run
                check(f"{world.__name__}: ran to the end", False, str(e).splitlines()[0])
        br.close()
    print(f"ui_smoke: {sum(RESULTS)}/{len(RESULTS)} checks passed")
    return 0 if RESULTS and all(RESULTS) else 1


if __name__ == "__main__":
    sys.exit(main())
