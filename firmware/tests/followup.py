"""Follow-up checks for the three failures of the final HIL run."""
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__file__))
import hil  # noqa: E402


def download_test():
    ip = hil.phone_join("HaLowRouter-DD60", "halowsetup", 90)
    time.sleep(8)
    print("phone on REMOTE LAN:", ip)
    for host, path in (("proof.ovh.net", "/files/1Mb.dat"),
                       ("ipv4.download.thinkbroadband.com", "/1MB.zip"),
                       ("speedtest.tele2.net", "/1MB.zip")):
        r = hil.phone_dns("192.168.5.1", host)
        hip = r[1][0] if r and r[1] else None
        if not hip:
            print(f"  {host}: DNS failed {r}")
            continue
        t0 = time.time()
        req = f"GET {path} HTTP/1.0\\r\\nHost: {host}\\r\\n\\r\\n"
        out = hil.adb(f"printf '{req}' | timeout 90 nc -w 20 {hip} 80 | wc -c", timeout=150)
        dt = time.time() - t0
        try:
            n = int(out.strip().splitlines()[-1])
        except Exception:  # noqa: BLE001
            n = 0
        print(f"  {host} ({hip}): {n} bytes in {dt:.1f} s = {n * 8 / 1000 / max(dt, 0.1):.0f} kbit/s")
        if n > 1000000:
            break
    hil.adb("cmd wifi forget-network $(cmd wifi list-networks | grep HaLowRouter-DD60 | head -1 | awk '{print $1}')")
    hil.phone_join_base(150)


def knob(patch, label):
    hil.BASE.apply({"halow": patch})
    st = hil.remote_link(150)
    loss, avg = hil.phone_ping(hil.REMOTE.lan_ip, 20)
    j = hil.BASE.get(f"/api/ping?host={hil.REMOTE.lan_ip}&count=4", timeout=40).json()
    print(f"  {label:28} STA connected {st['halow']['connected']}  phone->REMOTE loss {loss}% avg {avg}  BASE->REMOTE {j.get('recv')}/{j.get('sent')}")


def knobs():
    defaults = {"beacon_tu": 0, "dtim": 0, "max_stas": 8}
    for patch, label in (({"beacon_tu": 200, "dtim": 0, "max_stas": 8}, "beacon 200 TU only"),
                         ({"beacon_tu": 0, "dtim": 3, "max_stas": 8}, "DTIM 3 only"),
                         ({"beacon_tu": 0, "dtim": 0, "max_stas": 1}, "max stations 1 only"),
                         ({"beacon_tu": 500, "dtim": 1, "max_stas": 8}, "beacon 500 TU, DTIM 1")):
        knob(patch, label)
    knob(defaults, "defaults")


if __name__ == "__main__":
    what = sys.argv[1:] or ["download", "knobs", "sys"]
    if "download" in what:
        print("== download from REMOTE's LAN")
        download_test()
    if "knobs" in what:
        print("== HaLow AP knobs, one at a time")
        knobs()
    if "sys" in what:
        print("== sys group (with fixed reboot test)")
        hil.g_sys()
