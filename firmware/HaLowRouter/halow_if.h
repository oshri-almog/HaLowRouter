// HaLow backend interface. Must be the FIRST include of every file that touches
// struct netif: LWIP_NETIF_LINK_CALLBACK has to be set before any lwIP header so
// the struct layout matches the precompiled lwIP / mmipal libraries.
//
// Heltec build (default): Heltec's HaLow library, HLR_HALOW == HaLow (identical code).
// Morse build (HLR_HALOW_MORSE=1): HaLowRouter's own station backend on the Morse
// Micro API (halow_morse.cpp); Heltec's HaLow.h is not included at all, so a
// forgotten HaLow. call is a compile error.
#pragma once
#ifndef LWIP_NETIF_LINK_CALLBACK
#define LWIP_NETIF_LINK_CALLBACK 1
#endif

#if HLR_HALOW_MORSE
  #include <Arduino.h>
  #include <WiFiType.h>   // wl_status_t
  #include "mmwlan.h"
  #include "mmipal.h"
  #include "mmregdb.h"
  #include "halow_morse.h"
  #define HLR_HALOW HalowM
  #ifndef HALOW_AP_MAX_STAS
  #define HALOW_AP_MAX_STAS 8   // keeps clients.cpp array sizes unchanged
  #endif
#else
  #include <HaLow.h>
  #define HLR_HALOW HaLow
#endif
#include "board.h"
