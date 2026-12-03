// Small in-RAM system log, shown in the web UI and mirrored to the serial console
// (USB-Serial/JTAG, or the TinyUSB CDC port while USB networking is on).
#pragma once
#include <Arduino.h>

void logInit();
void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
String logDump();   // whole buffer, oldest first
void logClear();

// Debug aid (build with -ExtraDefines "-DHLR_HEAPWATCH"): logs the internal-heap
// low-water mark at named points, and from netLoop whenever it has dropped.
#ifdef HLR_HEAPWATCH
void heapWatch(const char *where);
#define HEAPWATCH(w) heapWatch(w)
#else
#define HEAPWATCH(w) ((void)0)
#endif
