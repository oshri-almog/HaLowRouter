// Traffic and CPU-load counters (for the status page and the TFT display).
//
// Traffic: the prebuilt lwIP keeps no byte counters, so the linker wraps ethernet_input and
// ethernet_output (build.ps1: -Wl,--wrap=...) and counts every Ethernet-type frame each netif
// receives or sends: Wi-Fi (STA and AP), HaLow, Ethernet and USB networking. Frames the HaLow
// station relay hands straight to the driver bypass ethernet_output and are not counted.
// Counted per interface kind (halow / wifi / eth / usb; Wi-Fi STA and AP together), and for the
// active WAN uplink, as bytes since boot and a rate smoothed over a few seconds.
//
// CPU load: a hardware timer samples about 1000 times a second whether each core runs its idle
// task; the busy share is the load (the IDF's run-time statistics are not compiled in).
#pragma once
#include <Arduino.h>

enum NsKind : uint8_t { NS_HALOW = 0, NS_WIFI, NS_ETH, NS_USB, NS_WAN, NS_KINDS };

void netstatsBegin();
void netstatsLoop();                              // once a second: rates, CPU load, netif mapping
void netstatsStatusJson(void *cjsonParent);       // adds "traffic" and "cpu" to the status object
uint64_t netstatsBytes(NsKind k, bool tx);        // since boot
uint32_t netstatsRate(NsKind k, bool tx);         // bytes per second (smoothed)
int netstatsCpuLoad(int core);                    // 0-100, -1 = not measured yet; core 2 = the mean
