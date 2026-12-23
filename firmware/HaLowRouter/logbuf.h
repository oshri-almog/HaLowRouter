// Small in-RAM system log, shown in the web UI and mirrored to the serial console
// (USB-Serial/JTAG, or the TinyUSB CDC port while USB networking is on).
#pragma once
#include <Arduino.h>

void logInit();
void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
String logDump();   // whole buffer, oldest first
void logClear();
// A line for the next boot only (RTC memory; no lock, no console): for an assert or a restart path.
// logf's lines go there too; the next boot after a restart that was not a power-on prints them first.
void logLastWords(const char *text);

// Debug aid (build with -ExtraDefines "-DHLR_HEAPWATCH"): logs the internal-heap
// low-water mark at named points, and from netLoop whenever it has dropped.
#ifdef HLR_HEAPWATCH
void heapWatch(const char *where);
#define HEAPWATCH(w) heapWatch(w)
#else
#define HEAPWATCH(w) ((void)0)
#endif
