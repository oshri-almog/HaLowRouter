# TinyUSB_HaLow

A pruned copy of the [TinyUSB](https://github.com/hathach/tinyusb) USB device stack, used by
HaLowRouter's optional USB networking (`usb.mode = "lan"`): a composite CDC-ACM console + CDC-NCM
network adapter on the ESP32-S3 OTG port. MIT licence, see `LICENSE` (upstream, unchanged).

## Source

- Upstream: https://github.com/hathach/tinyusb
- Pinned commit: **`9adcc9304f92321432676690a86f895f832700e4`** (master, 2026-12-01,
  "Merge pull request #4632"). It is newer than the 0.21.0 tag and contains
  - 16bedd9018: NCM `wNdbIn/OutDivisor` = 4 (current Windows 11 `UsbNcm.sys` rejects 1 with Code 10),
  - 3a59707bca / 0d35397e2e: NCM link-state handling in the usbd task,
  - the DWC2 locking fixes.
- `version=0.21.0` in library.properties only names the last release this commit builds on.

## What was kept

```
src/tusb.c, tusb.h, tusb_option.h
src/common/*                      (all)
src/device/dcd.h, usbd.c, usbd.h, usbd_pvt.h
src/osal/osal.h, osal_freertos.h, osal_none.h
src/class/cdc/cdc.h, cdc_device.c, cdc_device.h
src/class/net/ncm.h, net_device.h, ncm_device.c
src/portable/synopsys/dwc2/dcd_dwc2.c, dwc2_common.c, dwc2_common.h, dwc2_type.h, dwc2_esp32.h
src/tusb_config.h                 (ours)
```

Removed: the host stack (`src/host`, `hcd_dwc2.c`, `cdc_host.*`), Type-C, every other class
(incl. `ecm_rndis_device.c` and `class/cdc/serial`), all other ports and the non-ESP32 DWC2
vendor headers, the other OS adapters, and the build-system files (CMake / make).

## Local change

One read-only accessor was added (marked "HaLowRouter local addition"):

- `bool tud_network_data_active(void)` in `class/net/ncm_device.c` (prototype in `net_device.h`):
  true while the host has selected alternate setting 1 of the NCM data interface. The firmware uses
  it to report link state and to gate its transmit queue.

## Updating

1. Check out the new upstream commit, copy the files listed above over `src/`, keep `tusb_config.h`.
2. Re-apply the local accessor.
3. Re-check the NCM ZLP handling (`xmit_insert_required_zlp`) and `ntb_parameters` divisors, then
   update the SHA here, in `library.properties`, in `firmware/README.md` and in the CHANGELOG.

## Use

`firmware/build.ps1` passes `--libraries firmware/libraries`, so nothing has to be installed.
For the Arduino IDE, copy this folder into your sketchbook's `libraries` folder
(e.g. `Documents/Arduino/libraries/TinyUSB_HaLow`). It must not be mixed with the
Adafruit TinyUSB library, which defines the same symbols.
