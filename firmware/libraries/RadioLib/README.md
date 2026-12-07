# RadioLib

A pruned copy of [RadioLib](https://github.com/jgromes/RadioLib) by Jan Gromeš, used by HaLowRouter's
optional LoRa module (`HaLowRouter/lora.cpp`, Semtech LR2021 / Waveshare Core2021-HF-M). MIT licence,
see `LICENSE` (upstream `license.txt`, unchanged).

## Source

- Upstream: https://github.com/jgromes/RadioLib
- Pinned tag: **8.0.0** (commit `72be77dafe64ed10d8ade01b59744f684accf21c`, 2026-11-07), the first
  release line with the `LR2021` class (LoRa, GFSK, OOK, LR-FHSS, FLRC).

## What was kept

`library.properties`, `license.txt` (as `LICENSE`) and `src/`, unchanged, except:

- Removed `src/modules/LR11x0/firmware/` (9.6 MB of LR1110/LR1120/LR1121 transceiver firmware
  images). Only `LR11x0_firmware.h` includes them, and only when a sketch defines
  `RADIOLIB_LR11X0_FIRMWARE_*` for a firmware update, which HaLowRouter never does.
- Removed `examples/`, `extras/` and the CMake / PlatformIO / ESP-IDF component files.

No source file was changed. To update: copy `src/` and `library.properties` from a newer tag, then
delete `src/modules/LR11x0/firmware/` again.
