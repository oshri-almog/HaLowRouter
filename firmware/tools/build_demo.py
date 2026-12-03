#!/usr/bin/env python3
"""Build the web UI demo for GitHub Pages: docs/demo/index.html.

    python firmware/tools/build_demo.py

Copies firmware/web/index.html (the real UI) and loads the demo scripts before the UI's own
script runs: hlr-config.js (config defaults, parsing and validation ported from config.cpp),
hlr-status.js (status, clients, channels, scans, ping and boot log that follow the config) and
demo.js (answers the UI's /api/* requests in the browser, simulates reboots and uploads).
Run it after every change to the UI; keep the two hlr-*.js files in step with the firmware.
"""
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC = ROOT / "firmware" / "web" / "index.html"
OUT = ROOT / "docs" / "demo" / "index.html"

html = SRC.read_text(encoding="utf-8")
inject = ('<!-- Demo build of firmware/web/index.html (firmware/tools/build_demo.py): do not edit here. -->\n'
          '<meta name="description" content="Live demo of the HaLowRouter web UI with a simulated router">\n'
          '<script src="hlr-config.js"></script>\n<script src="hlr-status.js"></script>\n<script src="demo.js"></script>\n')
html, n = re.subn(r"</head>", lambda m: inject + m.group(0), html, count=1)
if n != 1:
    raise SystemExit("no </head> in " + str(SRC))
html = html.replace("<title>HaLow Router</title>", "<title>HaLow Router (demo)</title>", 1)
OUT.parent.mkdir(parents=True, exist_ok=True)
OUT.write_text(html, encoding="utf-8", newline="\n")
print(f"wrote {OUT.relative_to(ROOT)} ({len(html)} bytes)")
