// HaLowRouter board variant: Seeed Studio XIAO ESP32S3 (8 MB flash, 8 MB octal PSRAM)
// stacked with the Elecrow "Wireless Module for Wi-Fi HaLow V1.0" (Quectel FGH100M, MM6108).
//
// Used by build.ps1 -Board xiao -XiaoModule elecrow through build.variant.path. Everything
// but the MM6108 pin map is the same as boards/xiao (Seeed module): same partitions, same
// BCF (mf16858), same XIAO firmware behaviour (HLR_BOARD_XIAO). The OTA board tag is "xiaoe",
// so a Seeed-module image and an Elecrow-module image cannot be swapped by web OTA.
//
// Deliberately NOT defined here: HT_RC3268 and HALOW_LDO_CTRL / HALOW_LDO_ENABLE (GPIO3 is
// the MM6108 reset line on this module). board.h refuses to build if either appears.
#ifndef Pins_Arduino_h
#define Pins_Arduino_h

#include <stdint.h>
#include "soc/soc_caps.h"

#define HLR_BOARD_XIAO 1
#define HLR_XIAO_ELECROW 1   // Elecrow module pin map (board tag "xiaoe")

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

// MM6108 on the Elecrow Wireless Module for Wi-Fi HaLow V1.0, plugged onto the XIAO with the
// module's 5V / GND / 3V3 pins on the XIAO's 5V / GND / 3V3. Module header (bottom view):
//   INT  NC  NC  BUSY  RESET_N  WAKEUP_IN  NC      (lands on XIAO D6 D5 D4 D3 D2 D1 D0)
//   CS  CLK  MISO  MOSI  3V3  GND  5V              (lands on XIAO D7 D8 D9 D10 3V3 GND 5V)
// Derived from Elecrow's pinout picture (Elecrow publishes no XIAO mapping); confirmed on the
// bench when the MM6108 boots. IRQ / CS sit on GPIO43 / 44 (U0TXD / U0RXD): the console is
// USB, UART0 is never started by the firmware, and the driver's gpio_config takes both pins
// over as plain GPIOs. The ROM bootloader still prints on GPIO43 for a few ms at reset.
// WAKE and BUSY are wired on this module, but 802.11 power save stays off (halow_morse.cpp).
#define CONFIG_MM_RESET_N  3    // D2 (ESP32-S3 strapping pin, only relevant if STRAP_JTAG_SEL is burned)
#define CONFIG_MM_WAKE     2    // D1
#define CONFIG_MM_BUSY     4    // D3
#define CONFIG_MM_SPI_SCK  7    // D8
#define CONFIG_MM_SPI_MOSI 9    // D10
#define CONFIG_MM_SPI_MISO 8    // D9
#define CONFIG_MM_SPI_CS   44   // D7 (U0RXD)
#define CONFIG_MM_SPI_IRQ  43   // D6 (U0TXD)

#endif /* Pins_Arduino_h */
