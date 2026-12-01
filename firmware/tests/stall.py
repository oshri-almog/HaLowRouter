"""Reboot the AP (BASE) repeatedly and check that traffic to the HaLow station (REMOTE)
always comes back on its own (link watchdog recovers 'associated but no data' stalls)."""
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__file__))
import hil  # noqa: E402

CYCLES = int(sys.argv[1]) if len(sys.argv) > 1 else 6
ok_cycles = 0
for c in range(1, CYCLES + 1):
    hil.BASE.post("/api/reboot")
    t0 = time.time()
    time.sleep(25)
    hil.phone_join_base(150)
    recovered = None
    while time.time() - t0 < 150:
        loss, avg = hil.phone_ping(hil.REMOTE.lan_ip, 3)
        if loss < 100:
            recovered = time.time() - t0
            break
        time.sleep(3)
    r = hil.REMOTE.serial_json("status")
    log = hil.REMOTE.serial("log", wait=3)
    wd = log.count("restarting to recover the link")
    print(f"cycle {c}: traffic to REMOTE {'back after %.0f s' % recovered if recovered else 'NOT back within 150 s'}; "
          f"REMOTE uptime {r['sys']['uptime']} s, watchdog restarts in log: {wd}", flush=True)
    ok_cycles += recovered is not None
print(f"{ok_cycles}/{CYCLES} cycles recovered")
