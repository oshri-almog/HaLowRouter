// host test shim of the firmware's first include (on the unit it brings in Arduino.h: the C library and
// the C++ headers the code below it relies on)
#pragma once
#include <cstring>
#include <initializer_list>
