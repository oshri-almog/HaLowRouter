#pragma once
#include <stdbool.h>
// host test: the fake lwIP (relay_test.cpp) knows which buffers stand for PSRAM
bool esp_ptr_external_ram(const void *p);
