#!/usr/bin/env python3
"""Talk to the HaLowRouter serial console.

    python console.py COM5                 # print output for 10 s
    python console.py COM5 status          # send a command, print the reply
    python console.py COM5 "config set {...}" --wait 4
"""
import argparse
import sys
import time

import serial


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("command", nargs="?")
    ap.add_argument("--wait", type=float, default=None, help="seconds to read after sending")
    a = ap.parse_args()

    # Do not toggle DTR/RTS: on the ESP32-S3 USB port that can reset the chip.
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = a.port, 115200, 0.2
    s.dtr = False
    s.rts = False
    s.open()
    if a.command:
        s.reset_input_buffer()
        # pace long commands: the board's USB-CDC receive buffer is small
        data = (a.command + "\n").encode()
        for i in range(0, len(data), 64):
            s.write(data[i:i + 64])
            s.flush()
            time.sleep(0.01)
    end = time.time() + (a.wait if a.wait is not None else (3 if a.command else 10))
    while time.time() < end:
        data = s.read(4096)
        if data:
            sys.stdout.write(data.decode("utf-8", "replace"))
            sys.stdout.flush()
    s.close()


if __name__ == "__main__":
    main()
