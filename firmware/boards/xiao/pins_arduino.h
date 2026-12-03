// HaLowRouter board variant: Seeed Studio XIAO ESP32S3 (8 MB flash, 8 MB octal PSRAM)
// stacked with the Seeed "Wi-Fi HaLow Module for XIAO" (Quectel FGH100M-H, MM6108).
//
// Used by build.ps1 -Board xiao through build.variant.path (the Heltec core is not
// modified). Pin names follow arduino-esp32 3.0.x variants/XIAO_ESP32S3.
//
// Deliberately NOT defined here: HT_RC3268 and HALOW_LDO_CTRL / HALOW_LDO_ENABLE.
// On the RC32, GPIO3 enables the HaLow LDO; on the XIAO, GPIO3 is the MM6108 SPI IRQ
// line and must never be driven. board.h refuses to build if either appears.
#ifndef Pins_Arduino_h
#define Pins_Arduino_h

#include <stdint.h>
#include "soc/soc_caps.h"

#define HLR_BOARD_XIAO 1

#define USB_VID 0x303a   // USB-Serial/JTAG identity (usbnet.cpp has its own descriptors)
#define USB_PID 0x1001

#define EXTERNAL_NUM_INTERRUPTS 46
#define NUM_DIGITAL_PINS        48
#define NUM_ANALOG_INPUTS       20

static const uint8_t LED_BUILTIN = 21;   // user LED, active low
#define BUILTIN_LED  LED_BUILTIN         // backward compatibility
#define LED_BUILTIN LED_BUILTIN

#define analogInputToDigitalPin(p)  (((p)<20)?(analogChannelToDigitalPin(p)):-1)
#define digitalPinToInterrupt(p)    (((p)<49)?(p):-1)
#define digitalPinHasPWM(p)         (p < 46)

static const uint8_t TX = 43;
static const uint8_t RX = 44;

static const uint8_t SDA = 5;
static const uint8_t SCL = 6;

static const uint8_t SS    = 44;
static const uint8_t MOSI  = 9;
static const uint8_t MISO  = 8;
static const uint8_t SCK   = 7;

static const uint8_t A0 = 1;
static const uint8_t A1 = 2;
static const uint8_t A2 = 3;
static const uint8_t A3 = 4;
static const uint8_t A4 = 5;
static const uint8_t A5 = 6;
static const uint8_t A8 = 7;
static const uint8_t A9 = 8;
static const uint8_t A10 = 9;

static const uint8_t D0 = 1;
static const uint8_t D1 = 2;
static const uint8_t D2 = 3;
static const uint8_t D3 = 4;
static const uint8_t D4 = 5;
static const uint8_t D5 = 6;
static const uint8_t D6 = 43;
static const uint8_t D7 = 44;
static const uint8_t D8 = 7;
static const uint8_t D9 = 8;
static const uint8_t D10 = 9;

static const uint8_t T1 = 1;
static const uint8_t T2 = 2;
static const uint8_t T3 = 3;
static const uint8_t T4 = 4;
static const uint8_t T5 = 5;
static const uint8_t T6 = 6;
static const uint8_t T7 = 7;
static const uint8_t T8 = 8;
static const uint8_t T9 = 9;

// MM6108 on the Wi-Fi HaLow Module for XIAO (Seeed mm-iot-esp32 Kconfig + schematic).
// The library's wlan_hal.c / mmhal.c (compiled per sketch) take these through halow_config.h.
// WAKE (D1/GPIO2) and BUSY (D4/GPIO5) are NOT fitted on the module (R10/R17 DNP):
// wlan_hal.c still drives GPIO2 as an output and reads GPIO5 with a pull-down, so keep
// D1/D4 free. Without WAKE/BUSY, 802.11 power save must stay off (halow_morse.cpp does that).
#define CONFIG_MM_RESET_N  1   // D0, 10k pull-down on the module
#define CONFIG_MM_WAKE     2   // D1, not connected
#define CONFIG_MM_BUSY     5   // D4, not connected
#define CONFIG_MM_SPI_SCK  7   // D8, 22R
#define CONFIG_MM_SPI_MOSI 9   // D10, 22R
#define CONFIG_MM_SPI_MISO 8   // D9, 22R
#define CONFIG_MM_SPI_CS   4   // D3
#define CONFIG_MM_SPI_IRQ  3   // D2 (ESP32-S3 strapping pin, only relevant if STRAP_JTAG_SEL is burned)

#endif /* Pins_Arduino_h */
