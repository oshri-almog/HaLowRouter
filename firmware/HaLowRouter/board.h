// Board and HaLow backend selection (macros only).
//
//   HLR_BOARD_XIAO   defined by the XIAO variants' pins_arduino.h (build.ps1 -Board xiao)
//   HLR_XIAO_ELECROW also defined by boards/xiao-elecrow (-XiaoModule elecrow): Elecrow module pins
//   HLR_HALOW_MORSE  comes ONLY from the compiler command line: build.ps1 adds -DHLR_HALOW_MORSE=1
//                    for -HalowBackend morse, and always for -Board xiao. Never define it in a
//                    variant header: halow_if.h tests it before <Arduino.h> pulls the variant in,
//                    so a variant define would give a mixed Heltec / Morse build. The #error below
//                    catches a XIAO build without it.
//
// The RC32 default build defines neither and uses Heltec's HaLow library as before.
#pragma once
#include <Arduino.h>   // pulls in the variant's pins_arduino.h

#if defined(HLR_BOARD_XIAO) && defined(HLR_XIAO_ELECROW)
  #define HLR_BOARD_NAME "xiaoe"   // XIAO + Elecrow HaLow module (boards/xiao-elecrow)
#elif defined(HLR_BOARD_XIAO)
  #define HLR_BOARD_NAME "xiao"    // XIAO + Seeed HaLow module (boards/xiao)
#else
  #define HLR_BOARD_NAME "rc32"
#endif

#if defined(HLR_BOARD_XIAO)
  #if !HLR_HALOW_MORSE
    #error "XIAO builds need the Morse HaLow backend (build.ps1 -Board xiao)"
  #endif
  #if defined(HT_RC3268) || defined(HALOW_LDO_CTRL)
    #error "XIAO variant must not define HT_RC3268 / HALOW_LDO_CTRL (GPIO3 is the MM6108 IRQ)"
  #endif
  #if defined(HLR_XIAO_ELECROW)
    #if CONFIG_MM_SPI_IRQ != 43 || CONFIG_MM_RESET_N != 3 || CONFIG_MM_SPI_CS != 44 || CONFIG_MM_SPI_SCK != 7 || \
        CONFIG_MM_SPI_MOSI != 9 || CONFIG_MM_SPI_MISO != 8 || CONFIG_MM_BUSY != 4 || CONFIG_MM_WAKE != 2
      #error "XIAO + Elecrow MM6108 pin map mismatch"
    #endif
  #elif CONFIG_MM_SPI_IRQ != 3 || CONFIG_MM_RESET_N != 1 || CONFIG_MM_SPI_CS != 4 || CONFIG_MM_SPI_SCK != 7 || \
      CONFIG_MM_SPI_MOSI != 9 || CONFIG_MM_SPI_MISO != 8
    #error "XIAO MM6108 pin map mismatch"
  #endif
#endif

#if HLR_HALOW_MORSE
  #define HLR_HALOW_NAME "morse"
#else
  #define HLR_HALOW_NAME "heltec"
#endif

// OTA image tag: every image carries exactly one copy (imgtag.cpp); the web OTA
// upload refuses an image whose tag names another board (see imgtag.h).
#define HLR_IMAGE_TAG "HLRBOARD=" HLR_BOARD_NAME ";HLRHALOW=" HLR_HALOW_NAME ";"
