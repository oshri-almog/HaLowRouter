// HaLowRouter shim, see RNG.h.
#include "RNG.h"
#include <esp_random.h>

RNGClass RNG;

void RNGClass::rand(uint8_t *data, size_t len) { esp_fill_random(data, len); }
