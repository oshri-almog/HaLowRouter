#!/usr/bin/env python3
"""Capture a desktop screenshot of every page of the web UI.

Starts tools/mock_server.py, opens each page in Microsoft Edge (or Chrome) through Playwright and
writes full-page PNGs to docs/screenshots/.

    pip install playwright
    python firmware/tools/screenshots.py                 # uses the installed Edge
    python firmware/tools/screenshots.py --channel chrome
"""
import argparse
import pathlib
import subprocess
import sys
import time
import urllib.request

from playwright.sync_api import sync_playwright

HERE = pathlib.Path(__file__).resolve().parent
OUT = HERE.parent.parent / "docs" / "screenshots"
PORT = 8765

# (file name, page id, optional action before the shot)
PAGES = [
    ("01-overview", "status", None),
    ("02-clients", "clients", None),
    ("03-quick-setup", "wizard", None),
    ("04-halow", "halow", None),
    ("05-wifi", "wifi", None),
    ("06-ethernet", "eth", None),
    ("07-wan", "wan", None),
    ("08-dhcp-dns", "dhcp", None),
    ("09-port-forwarding", "fw", None),
    ("10-system", "system", None),
    ("11-backup-firmware", "maint", "fwcheck"),
    ("12-diagnostics", "tools", "ping+scan"),
    ("13-log", "log", None),
    ("14-usb-network", "usb", None),
    ("15-location", "gps", None),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--channel", default="msedge", help="installed browser to drive: msedge or chrome")
    ap.add_argument("--width", type=int, default=1440)
    ap.add_argument("--height", type=int, default=900)
    a = ap.parse_args()

    OUT.mkdir(parents=True, exist_ok=True)
    srv = subprocess.Popen([sys.executable, "-I", str(HERE / "mock_server.py"), "--port", str(PORT)])
    try:
        for _ in range(50):
            try:
                urllib.request.urlopen(f"http://127.0.0.1:{PORT}/api/status", timeout=1)
                break
            except OSError:
                time.sleep(0.2)
        with sync_playwright() as p:
            br = p.chromium.launch(channel=a.channel)
            for scheme in ("light", "dark"):
                ctx = br.new_context(viewport={"width": a.width, "height": a.height}, color_scheme=scheme,
                                     device_scale_factor=1)
                pg = ctx.new_page()
                pg.goto(f"http://127.0.0.1:{PORT}/")
                pg.wait_for_selector("#p-status:not(.hide)")
                pages = PAGES if scheme == "light" else PAGES[:1]
                for name, pid, action in pages:
                    pg.evaluate(f"go('{pid}')")   # the UI routes on go(), not on hashchange
                    pg.wait_for_selector(f"#p-{pid}:not(.hide)")
                    pg.wait_for_timeout(900)
                    if action == "fwcheck":   # the page checks for updates when it opens (mock: 1.5 s)
                        pg.wait_for_selector("#fwInstB:not(.hide)")
                        pg.wait_for_timeout(300)
                    if action == "ping+scan":
                        pg.click("button[onclick='doPing()']")
                        pg.click("button[onclick='scanHalow()']")
                        pg.wait_for_selector("#halowScan tr:nth-child(2)")
                        pg.wait_for_timeout(300)
                    suffix = "" if scheme == "light" else "-dark"
                    path = OUT / f"{name}{suffix}.png"
                    pg.screenshot(path=str(path), full_page=True)
                    print("wrote", path.relative_to(OUT.parent.parent))
                ctx.close()
            br.close()
    finally:
        srv.terminate()


if __name__ == "__main__":
    main()
