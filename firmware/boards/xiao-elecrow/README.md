# Board files: Seeed XIAO ESP32S3 + Elecrow Wireless Module for Wi-Fi HaLow

Used by `build.ps1 -Board xiao -XiaoModule elecrow` (output `build\xiao-elecrow\`). Only the
variant header lives here: the partition table and the BCF (`mf16858`) come from
[`../xiao/`](../xiao/README.md), and the firmware behaves exactly like the Seeed-module XIAO
build (HaLow client uplink, USB network LAN, 2.4 GHz Wi-Fi off, regions US/CA/AU).

The Elecrow module (marked *Wireless Module for Wi-Fi HaLow V1.0*, Quectel FGH100M, MM6108) is
sold for Elecrow's CrowPanel Advance screens. It fits the XIAO's two 7-pin rows, but its signals
sit on different pins than on Seeed's module, so a Seeed-module image cannot start its MM6108
("MM6108 boot failed (status 1)") and the other way round.

**OTA board tag `xiaoe`.** The images carry `HLRBOARD=xiaoe`, so the web upload of a unit with
one module refuses the other module's image (`HaLowRouter-xiao.bin` on an Elecrow unit, or
`HaLowRouter-xiao-elecrow.bin` on a Seeed unit). The first flash, or a switch between the two,
is done over USB with esptool: write `build\xiao-elecrow\HaLowRouter-xiao-elecrow-merged.bin`
at `0x0`.

## MM6108 wiring

The module plugged on with its 5V / GND / 3V3 pins on the XIAO's 5V / GND / 3V3:

| Signal | Module pin | XIAO pad | GPIO | Note |
|---|---|---|---|---|
| RESET_N | RESET_N | D2 | 3 | |
| WAKE | WAKEUP_IN | D1 | 2 | wired; power save stays off |
| BUSY | BUSY | D3 | 4 | wired; power save stays off |
| SPI IRQ | INT | D6 | 43 | U0TXD: the ROM bootloader prints on it for a few ms at reset |
| SPI CS | CS | D7 | 44 | U0RXD |
| SPI SCK | CLK | D8 | 7 | |
| SPI MISO | MISO | D9 | 8 | |
| SPI MOSI | MOSI | D10 | 9 | |
| — | NC | D0, D4, D5 | 1, 5, 6 | not connected on the module |

Elecrow publishes the module's pinout but no XIAO mapping; this table is read off the module's
pin labels and confirmed on one unit (MM6108A2 booted, joined an RC32 base station). The console is USB (USB-Serial/JTAG, then TinyUSB CDC), and the firmware never starts
UART0, so GPIO43/44 are free for the module.
