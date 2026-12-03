// USB networking on the ESP32-S3 OTG port (cfg.usb.mode = "lan").
//
// When enabled, the OTG controller takes the USB PHY over from the built-in
// USB-Serial/JTAG (USJ) port and the board enumerates as a composite device:
//   - CDC-NCM network adapter: a routed LAN segment (static router IP, DHCP,
//     NAPT, DNS proxy) handled by netmgr like the other LANs,
//   - CDC-ACM serial port: the console (log output + serial commands).
// TinyUSB runs in its own task ("usbd"); every tud_* call is made there.
// Flashing while it is on: the 1200-baud touch on the new serial port (or the
// esptool DTR/RTS sequence, the `dfu` console command, the web UI) reboots once
// with USB networking paused, so the board is flashed on USJ as usual.
// Boot-loop safe mode: after 3 crash resets in a row USB networking stays off
// for one boot. With mode "off" (the default) only usbPhyBootGuard() runs.
#pragma once
#include <Arduino.h>

struct netif;

// First thing in setup(), always: make sure USJ owns the PHY (a crash or watchdog
// reset while OTG was active leaves the RTC PHY-select bits set). Returns true if
// the PHY had been left on OTG (worth a log line once logging is up).
bool usbPhyBootGuard();

// After the other interfaces are up (HaLow first: it needs contiguous internal
// RAM). Starts the usbd task when cfg.usb.mode == USB_LAN.
void usbnetBegin();
// From loop(): applies link changes to lwIP and tells netmgr.
void usbnetLoop();

bool usbnetActive();                 // OTG owns the USB port (console = TinyUSB CDC-ACM)
// "maintenance" or "safe_mode" while USB networking is held off for this boot, else nullptr
const char *usbnetPaused();
// Reboot once with USB networking paused (flash on USJ). False if USB networking is not running.
bool usbnetRequestFlashMode();
bool usbnetLinkUp();                 // host attached, configured, NCM data interface selected
struct netif *usbnetNetif();         // lwIP netif of the USB LAN, nullptr if not created
bool usbnetHostMac(uint8_t mac[6]);  // MAC the host uses for its USB network interface

struct UsbNetStatus {
  bool started;      // usbd task running
  bool mounted;      // configured by a host
  bool suspended;
  bool dataActive;   // NCM data interface alt setting 1
  bool linkUp;       // link state applied to lwIP
  uint8_t mac[6];    // our (router) side
  uint8_t hostMac[6];
  uint32_t rxFrames, txFrames, rxDrops, txDrops, stallResets;
  const char *error; // start failure, nullptr if none
  const char *paused; // "maintenance" / "safe_mode" / nullptr
};
void usbnetGetStatus(UsbNetStatus &st);

// Console: Serial (USJ) while OTG is off, the TinyUSB CDC-ACM port while it is on.
Stream &consoleStream();
// Non-blocking console output for log lines (any task, drops when the buffer is full).
void consoleWrite(const char *s, size_t n);
