// Web admin UI + JSON API on port 80 (HTTP Basic auth).
#pragma once
#include <Arduino.h>

void webBegin();
void webLoop();
// Ping host (an IP or a name) count times (1-10; 0 or less = 4), blocking the caller (loop task)
// for up to count * 2.5 + 3 s. true: json is {"ok":true,"ip","sent","recv","min","avg","max"};
// false: the reason in err. Used by POST /api/ping and the serial `ping`.
bool pingRun(const char *host, int count, String &json, String &err);
