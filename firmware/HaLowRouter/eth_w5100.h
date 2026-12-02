// WIZnet W5100 support for the Arduino ETH library (ESP-IDF esp_eth).
//
// The Arduino core only knows the W5500, DM9051 and KSZ8851. To keep everything
// else (ETH events, esp_netif, DHCP client/server, link handling) shared with the
// W5500 path, netmgr still calls ETH.begin(ETH_PHY_W5500, ...). The build links
// with
//     -Wl,--wrap=esp_eth_mac_new_w5500 -Wl,--wrap=esp_eth_phy_new_w5500
// (build.ps1 sets these through build.extra_libs), so those two constructor calls
// land in eth_w5100.cpp. When the W5100 is selected they build the W5100 MAC/PHY
// pair; otherwise they forward to the real W5500 driver.
//
// The W5100 runs socket 0 in MACRAW mode and is polled (the common W5100 modules
// do not bring out INT). It has no PHY status register, so the PHY reports the
// link as up while the chip answers on SPI; speed and duplex are nominal.
#pragma once
#include <Arduino.h>
#include <SPI.h>

// Must be called before ETH.begin(ETH_PHY_W5500, ...). spiHz is clamped to
// 13 MHz (the W5100's SCLK period must be >= 70 ns). rstPin may be -1.
void w5100Select(bool enable, SPIClass *spi, int csPin, int rstPin, uint32_t spiHz);
bool w5100Selected();

// True if the firmware was linked with the --wrap flags (checked once with a
// harmless call through the constructor; safe before ETH.begin()). If it is false,
// ETH.begin() would build the real W5500 driver and Ethernet cannot work on a W5100.
bool w5100WrapActive();

// Raw probe before the driver starts (the bus must already be begun): soft-reset
// the chip through MR and check the RTR (0x07D0) and RCR (W5100 0x08, W5100S 0x07)
// reset values. Returns true if a W5100 or W5100S answered. Leaves the chip in its
// reset state.
bool w5100Probe(SPIClass &spi, int csPin);

struct W5100Stats {
  uint32_t rxFrames, txFrames;   // frames passed up / sent
  uint32_t rxErrors;             // bad RX headers, allocation failures, dropped frames
  uint32_t txErrors;             // TX timeouts / no buffer space
  uint32_t resets;               // socket re-opens after an error
  bool alive;                    // the last register check succeeded
};
void w5100GetStats(W5100Stats *out);
