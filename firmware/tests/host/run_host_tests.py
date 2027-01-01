#!/usr/bin/env python3
"""Host tests (no board): the TCP relay of the port forwards and tunnels (HaLowRouter/tcprelay.cpp) on a fake
lwIP, the filter that keeps networks apart (HaLowRouter/lanfilter.h), the NAT for UDP (HaLowRouter/udpnat.h), and the web
server's request parser (libraries/HLR_WebServer) with a scripted client.

    python firmware/tests/host/run_host_tests.py [--original]

Needs a host g++ (C++17). --original also runs the cases against the core's own Parsing.cpp (from the SDK, as
build.ps1 installs it) to show what the vendored copy fixes: there the stalled and closed forms never return
(each counted as hung after an hour of fake time) and the aborted form's field reaches the next request."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
FW = HERE.parents[1]
LIB = FW / "libraries" / "HLR_WebServer" / "src"
SDK_WS = pathlib.Path(os.environ.get("LOCALAPPDATA", "")) / "HaLowRouter-sdk" / "hardware" / "heltec" / "esp_halow" / "libraries" / "WebServer" / "src"


def build_run(parsing, extra, out):
    cmd = ["g++", "-std=gnu++17", "-O1", "-w", f"-I{HERE / 'shim'}", f"-I{LIB}", f"-I{LIB / 'detail'}"] + extra + \
          [str(HERE / "webserver_form_test.cpp"), str(parsing), str(LIB / "detail" / "mimetable.cpp"), "-o", str(out)]
    subprocess.run(cmd, check=True)
    return subprocess.run([str(out)]).returncode


def relay_run(out):
    """tcprelay.cpp on a fake lwIP (relay_test.cpp)."""
    # copied next to nothing else, so its "halow_if.h" is the shim's, not the firmware's
    src = out.parent / "relay_src"
    src.mkdir(exist_ok=True)
    for f in ("tcprelay.cpp", "tcprelay.h"):
        shutil.copy(FW / "HaLowRouter" / f, src / f)
    cmd = ["g++", "-std=gnu++17", "-O1", "-w", f"-I{HERE / 'shim_lwip'}", f"-I{src}",
           str(HERE / "relay_test.cpp"), str(src / "tcprelay.cpp"), "-o", str(out)]
    subprocess.run(cmd, check=True)
    return subprocess.run([str(out)]).returncode


def lanfilter_run(out):
    """lanfilter.h: what an isolated LAN reaches (lanfilter_test.cpp)."""
    subprocess.run(["g++", "-std=gnu++17", "-O1", "-Wall", "-Wextra", f"-I{FW / 'HaLowRouter'}", str(HERE / "lanfilter_test.cpp"),
                    "-o", str(out)], check=True)
    return subprocess.run([str(out)]).returncode


def udpnat_run(out):
    """udpnat.h: mappings, filtering, ports, time-outs and checksums of the NAT for UDP (udpnat_test.cpp)."""
    subprocess.run(["g++", "-std=gnu++17", "-O1", "-Wall", "-Wextra", "-D_GLIBCXX_ASSERTIONS", f"-I{FW / 'HaLowRouter'}",
                    str(HERE / "udpnat_test.cpp"), "-o", str(out)], check=True)
    return subprocess.run([str(out)]).returncode


def main():
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="hlr-host-"))
    try:
        print("== TCP relay (tcprelay.cpp)", flush=True)
        rc = relay_run(tmp / "r.exe")
        print("\n== networks kept apart (lanfilter.h)", flush=True)
        rc = lanfilter_run(tmp / "f.exe") or rc
        print("\n== NAT for UDP (udpnat.h)", flush=True)
        rc = udpnat_run(tmp / "n.exe") or rc
        print("\n== HLR_WebServer (vendored)", flush=True)
        rc = build_run(LIB / "Parsing.cpp", [], tmp / "t.exe") or rc
        if "--original" in sys.argv:
            print("\n== the core's original Parsing.cpp (expected to fail)", flush=True)
            orig = tmp / "Parsing.cpp"
            src = (SDK_WS / "Parsing.cpp").read_text(encoding="utf-8").replace('#include "WebServer.h"', '#include "HlrWebServer.h"')
            # the original has no _formArgsDrop/_formFail: give it empty ones so it links against the same header
            src += "\nvoid WebServer::_formArgsDrop() {}\nbool WebServer::_formFail(const char *) { return false; }\n" \
                   "void (*hlrWebServerProgress)() = nullptr;\n"
            orig.write_text(src, encoding="utf-8")
            build_run(orig, ["-DHLR_ORIGINAL"], tmp / "o.exe")
        return rc
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
