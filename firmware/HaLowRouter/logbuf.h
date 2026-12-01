// Small in-RAM system log, shown in the web UI and mirrored to Serial.
#pragma once
#include <Arduino.h>

void logInit();
void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
String logDump();   // whole buffer, oldest first
void logClear();
