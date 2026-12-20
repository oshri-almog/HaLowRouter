# RC32 W5500 Ethernet Hat (v1.0)

A 2-layer, 23.82 × 31.0 mm hat that plugs into the **top side** of a Heltec RadioCore **RC32-68**
(ESP32-S3R8 + MM6108Q Wi-Fi HaLow) and carries an **NXG-W5500-MOD** (W5500 + RJ45) Ethernet module.
Everything is through-hole or 0805/SOT-23 so it can be hand soldered.

**Status: built, tested and working.** The v1.0 board was fabricated by JLCPCB (SMD parts assembled there
from `fab/jlc/`) and works on three RC32s with 1.8.0 pre-release builds: W5500 detected, 100 Mbit/s full-duplex
link, DHCP to a PC, and internet over HaLow. **JP1 must be bridged (1–2)**, otherwise the module is
unpowered. Tested with JP1 on 1–2 (RC32 3V3); the LDO option (2–3) has not been tested.

![top](docs/hat_top_render.png)

## Files

| Path | What |
|---|---|
| `fab/rc32_w5500_hat_gerbers.zip` | Gerbers + drill, ready to upload to JLCPCB / PCBWay etc. (2 layers, 1.6 mm, any colour) |
| `rc32_w5500_hat/` | KiCad 10 project (schematic, PCB, custom footprint library) |
| `docs/schematic.pdf` | Schematic |
| `docs/assembly_top.pdf` | Part placement with reference designators |
| `docs/print_1to1_fit_check.pdf` | Print at 100 % to test-fit on the RC32 before ordering |
| `scripts/build_hat.py` | Generator for the whole project, so you can tweak a dimension and rebuild (see below) |

## Orientation

* Seen from the **top**, the hat's top edge is the RC32's **antenna end**. The hat stops about 9 mm short of the USB-C end, so the USB-C port and the BOOT/RST buttons stay accessible.
* The Heltec pin map is drawn from the **bottom**, so seen from the top the columns are swapped:
  * **Left column** (antenna → USB): pins 11–20 = IO44, IO43, IO42, IO41, IO40, IO39, IO38, RST, 3V3, GND
  * **Right column** (antenna → USB): pins 10–1 = IO4, IO5, IO6, IO16, IO17, IO0, 5V, GND, VBAT, GND
  * RC32 pin 1 (GND) is the **square pad, bottom-right**.
* The W5500 module sits rotated 90° with the **RJ45 facing right**, overhanging the side by about 6 mm. It can't sit straight because its two pin rows (20.32 mm apart) would land on top of the RC32's rows (20.12 mm apart).

## Wiring

| W5500 module | Net | RC32 pin | ESP32-S3 GPIO |
|---|---|---|---|
| 5 nSS  | ETH_CS   | 13 | **GPIO42** |
| 4 SCLK | ETH_SCK  | 14 | **GPIO41** |
| 3 MOSI | ETH_MOSI | 15 | **GPIO40** |
| 12 MISO| ETH_MISO | 17 | **GPIO38** |
| 11 nRESET | ETH_RST | 16 | **GPIO39** |
| 6 nINT | ETH_INT  | 10 | **GPIO4** |
| 8, 9 VIN | ETH_3V3 | via JP1 | – |
| 1, 2, 7 GND | GND | 1, 3, 20 | – |

The HaLow module already uses GPIO 1, 3, 8, 9, 10, 11, 12, 13 and 14 (it sits on SPI2 / FSPI), so none of those are used here. The W5500 uses the second SPI controller (SPI3) through the GPIO matrix. The UART0 console (GPIO43/44) and the BOOT pin (GPIO0) are left free.

### Power select (JP1, solder jumper)

* **1–2 bridged (recommended; JP1 is open on a new board, bridge it yourself):** the W5500 runs from the RC32's own 3V3 (pin 19). In this case **U1, C1 and C2 are not fitted.**
* **2–3 bridged:** the W5500 runs from the onboard AP2112K-3.3 LDO (U1), fed from the RC32's 5V pin. Use this if the RC32's 3V3 rail browns out under HaLow + Ethernet load. This option only works when the RC32 is powered over USB/5V, not from VBAT alone.
* Bridge **only one** side.

## BOM

| Ref | Qty | Part | Notes |
|---|---|---|---|
| J1 | 2 | 1×10 male pin header, 2.54 mm, straight | Plastic on top of the hat, pins pointing **down** into the RC32 |
| J2 | 1 | NXG-W5500-MOD (comes with its 2× 1×6 headers) | |
| C3 | 1 | 10 µF 0805 X5R/X7R ≥6.3 V | |
| JP1 | – | solder blob on pads 1–2 (or 2–3) | |
| U1 | 0/1 | AP2112K-3.3TRG1 (SOT-23-5) | Optional, LDO option only |
| C1, C2 | 0/2 | 1 µF 0805 ≥10 V | Optional, LDO option only |

## JLCPCB assembly of the SMD parts

`fab/jlc/BOM_JLC.csv` and `fab/jlc/CPL_JLC.csv` cover C1, C2, C3 and U1 (top side). Regenerate them with
`python hardware/scripts/export_jlc.py`, or add `--no-ldo` to assemble C3 only.
J1, J2 (through-hole) and the JP1 solder bridge are left for you to do by hand.

## Assembly order

1. **Test the fit first.** Print `docs/print_1to1_fit_check.pdf` at **100 % / actual size**, push the two 1×10 headers through the paper into the RC32 top sockets, and check that the pad circles line up.
2. Solder C3 (and U1/C1/C2 if you use the LDO). Make the JP1 bridge.
3. **Solder the RC32 headers (J1) before the module**, because the module covers them. Plug the headers into the RC32, lay the hat over them, solder from the top, then **trim the pin ends flush**: the W5500's underside sits right above them.
4. Fit the W5500 module on top (RJ45 facing right, its pin 1 at the square pad marked "1"). Make sure nothing on its underside touches the trimmed J1 joints. Then solder it.
5. Before you plug it in, check with a meter that 3V3, 5V and GND are not shorted to each other.

## Firmware (Arduino-ESP32 3.x)

```cpp
#include <ETH.h>
#include <SPI.h>

#define ETH_CS   42
#define ETH_SCK  41
#define ETH_MOSI 40
#define ETH_MISO 38
#define ETH_RST  39
#define ETH_INT   4

void setup() {
  Serial.begin(115200);
  ETH.begin(ETH_PHY_W5500, 1, ETH_CS, ETH_INT, ETH_RST,
            SPI3_HOST, ETH_SCK, ETH_MISO, ETH_MOSI, 20 /* MHz */);
}
void loop() {}
```

In ESP-IDF, use `esp_eth_mac_new_w5500` on `SPI3_HOST` with the same pins. The HaLow driver keeps SPI2.

## Things to check before ordering

These dimensions came from the vendor drawings, not from a caliper on your parts:

* **RC32 header position** along the length (header centre 17.1 mm from the antenna-end edge) and the **20.12 mm** row spacing come from the RC32-68 datasheet drawing. The paper fit check (step 1) will catch any error.
* **W5500 module row spacing (20.32 mm)** and its pin order come from the NXG photo and pin list. Measure your module. If the rows differ, change `MOD_ROW_GAP` in `scripts/build_hat.py` and rebuild. Also confirm that pins 1/2/7 are GND by checking continuity to the RJ45 shield/GND.
* **Stack height:** the hat rides on the J1 header plastic (about 2.5 mm) above the RC32. The HaLow antenna pigtail exits at the antenna end and should pass under the hat.

## Rebuilding after a change

```powershell
& "$env:LOCALAPPDATA\Programs\KiCad\10.0\bin\python.exe" hardware\scripts\build_hat.py
```

Then open `rc32_w5500_hat/rc32_w5500_hat.kicad_pro` in KiCad (or use `kicad-cli`) to run DRC and plot Gerbers. The current build passes ERC with 0 violations, and DRC with 0 violations, 0 unconnected items and 0 schematic-parity issues.
