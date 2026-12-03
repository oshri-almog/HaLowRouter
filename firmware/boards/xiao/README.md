# Board files: Seeed XIAO ESP32S3 + Wi-Fi HaLow Module for XIAO

Used by `build.ps1 -Board xiao`. The script copies these files to
`%LOCALAPPDATA%\HaLowRouter-sdk\boards\xiao\` (a path without spaces) and points the
build there with `build.variant.path`, `build.bcf_lib` and `-L`; the Heltec core itself
is not modified. The FQBN stays `heltec:esp_halow:HT-RC3268` (8 MB DIO 80 MHz flash,
octal PSRAM, USB-Serial/JTAG), which matches the XIAO ESP32S3.

| File | What it is |
|---|---|
| `pins_arduino.h` | Variant header: XIAO pin names (`LED_BUILTIN` 21, active low), the MM6108 pins (`CONFIG_MM_*`), `HLR_BOARD_XIAO`. It does **not** define `HT_RC3268` or `HALOW_LDO_*` (GPIO3 is the module's IRQ line; `board.h` refuses to build if they appear). |
| `partitions.csv` | Byte copy of the RC32 variant's table (md5 `b5fdf9a27b40a17ede8282397c35d37d`): same NVS / otadata / app slot offsets, ends at 8 MB. `key_data` (0x7D0000) is unused on the XIAO. |
| `bcf_mf16858.mbin` | Morse Micro board configuration file for the MF16858 module (= Quectel FGH100M-H), 2132 bytes, md5 `aa4de729b133e92d8886e85d7713e7e9`, sha256 `5e85bc78bd6a2a99e38fbd1569c791d816605e2c8d0a448f8a9ac52e1efd96e7`. From MorseMicro/mm-iot-esp32 tag 2.10.4, `framework/morsefirmware/mm6108/bcfs/bcf_mf16858.mbin` (the same SDK release as the core's MM6108 firmware 1.17.6). Metadata: module `mm6108-mf16858`, regulatory certified US/CA, compliant AU: **regions US, CA and AU only**. |
| `libbcf_mf16858.a` | The blob as a linkable archive (sha256 `8ed1a7e5724f4d601004f6cd3d1e6f62f6ce848380c1618684d37b8167ed9f05`): member `bcf_mf16858.mbin.o`, section `.rodata._fw_mbin` (0x854 bytes), symbols `bcf_binary_start/end/size`. Rebuild with `make_bcf_lib.ps1`. |
| `make_bcf_lib.ps1` | Reproducible objcopy + ar of the archive. `-Mbin` takes another blob (fallback: Seeed's `bcf_mf16858_us.mbin`). |

## MM6108 wiring on the module

| Signal | XIAO pad | GPIO | Note |
|---|---|---|---|
| RESET_N | D0 | 1 | 10k pull-down on the module |
| WAKE | D1 | 2 | **not fitted** (R10 DNP); keep D1 free |
| SPI IRQ | D2 | 3 | never drive this pin |
| SPI CS | D3 | 4 | |
| BUSY | D4 | 5 | **not fitted** (R17 DNP); keep D4 free |
| SPI SCK | D8 | 7 | 22R series |
| SPI MISO | D9 | 8 | 22R series |
| SPI MOSI | D10 | 9 | 22R series |

Free for other uses: GPIO6 (D5), GPIO43 (D6), GPIO44 (D7). Reserved: 0 (BOOT), 1-5 and 7-9
(module), 19/20 (USB), 21 (LED), 26-37 (flash + octal PSRAM).

Without WAKE/BUSY the MM6108's 802.11 power save stalls the driver, so the firmware keeps
it off. The module's PA (VDD_FEM) is fed from the XIAO's 5 V pin: run it from USB power;
on battery only it receives but transmits about 40 dB weak. Never transmit without an
antenna on the U.FL connector.

## License

The BCF is Morse Micro material under the Morse Micro Binary Distribution License
([LICENSE-MorseMicroBDL.txt](LICENSE-MorseMicroBDL.txt), copied from Heltec's ESP_HaLow core). It
may be redistributed complete and unmodified, only for use with hardware that has a Morse Micro
HaLow chip (the module has an MM6108), with a copy of the license. The XIAO release images contain
it, and the license is attached to each release.
