// HaLowRouter shim, not rweather's RNG.h: Curve25519.cpp and Ed25519.cpp only call RNG.rand() (key
// generation). rweather's RNGClass (noise sources, EEPROM/NVS seed store) is not needed: the ESP32's
// hardware RNG fills the buffer.
#pragma once
#include <stddef.h>
#include <stdint.h>

class RNGClass {
public:
  void rand(uint8_t *data, size_t len);
};
extern RNGClass RNG;
