/*
 * HaLowRouter - a small router firmware for the Heltec HT-RC3268 (RC32 with
 * MM6108 Wi-Fi HaLow) + W5500 Ethernet hat.
 *
 * Interfaces:   W5500/W5100 Ethernet (SPI3), 2.4 GHz Wi-Fi, Wi-Fi HaLow (SPI2),
 *               optional USB network adapter (CDC-NCM on the USB-C port)
 * Roles:        any one interface can be the WAN (DHCP/static client);
 *               the others are routed LANs with their own subnet + DHCP server
 * Router:       NAPT, port forwarding, DNS proxy with local names, NTP, mDNS,
 *               WAN watchdog, web UI, OTA update, config backup/restore,
 *               network-wide client list shared between units (UDP 5356)
 *
 * Board: "HT-RC3268" from the Heltec ESP_HaLow Arduino core (RC32), or the
 *        Seeed XIAO ESP32S3 + Wi-Fi HaLow Module (build.ps1 -Board xiao, HaLow client
 *        on the Morse backend, USB network LAN, 2.4 GHz radio off).
 * Recovery: hold the BOOT button (GPIO0) for 6 s at runtime -> factory reset.
 */
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include <WiFi.h>
#include <ESPmDNS.h>
#include <esp_sntp.h>

#include "config.h"
#include "logbuf.h"
#include "netmgr.h"
#include "dnsproxy.h"
#include "portfwd.h"
#include "clients.h"
#include "dhcpkeep.h"
#include "webui.h"
#include "usbnet.h"
#include "imgtag.h"

static const int RESET_BUTTON_PIN = 0;   // BOOT button
static const uint32_t RESET_HOLD_MS = 6000;

static void checkResetButton() {
  static uint32_t pressedAt = 0;
  if (digitalRead(RESET_BUTTON_PIN) == LOW) {
    if (!pressedAt) pressedAt = millis() | 1;
    else if (millis() - pressedAt > RESET_HOLD_MS) {
      logf("button: factory reset");
      configErase();
      delay(300);
      ESP.restart();
    }
  } else {
    pressedAt = 0;
  }
}

static void timeAndMdnsLoop() {
  static bool ntpStarted = false, mdnsStarted = false;
  if (!ntpStarted && netWanUp() && cfg.sys.ntpServer[0]) {
    configTzTime(cfg.sys.tz, cfg.sys.ntpServer);
    ntpStarted = true;
    logf("ntp: syncing with %s", cfg.sys.ntpServer);
  }
  if (!mdnsStarted && cfg.sys.mdns && millis() > 5000) {
    if (MDNS.begin(cfg.sys.hostname)) {
      MDNS.addService("http", "tcp", 80);
      logf("mdns: http://%s.local/", cfg.sys.hostname);
    }
    mdnsStarted = true;
  }
}

// Serial console (115200): recovery and provisioning without the web UI. It is the
// USB-Serial/JTAG port, or the new USB serial port while USB networking is on.
//   help | status | clients | config | config set {json} | log | reboot | dfu | factory
static void serialConsole() {
  static String line;
  Stream &con = consoleStream();
  while (con.available()) {
    char ch = con.read();
    if (ch == '\r') continue;
    if (ch != '\n') {
      if (line.length() < 6000) line += ch;
      continue;
    }
    line.trim();
    String cmd = line;
    line = "";
    if (cmd.isEmpty()) continue;
    if (cmd == "help") {
      con.println("commands: status | clients | config | config set {json} | log | reboot | dfu | factory");
      if (usbnetActive())
        con.println("USB networking is on. To flash: `dfu` (or open this port at 1200 baud, or upload with "
                    "UploadMode=cdc) reboots once with USB networking paused; then flash on the USB-Serial/JTAG port.");
    } else if (cmd == "status") {
      con.println(netStatusJson());
    } else if (cmd == "clients") {
      con.println(clientsJson());
    } else if (cmd == "config") {
      con.println(configToJson(false));
    } else if (cmd.startsWith("config set ")) {
      String err;
      if (configSaveJson(cmd.c_str() + 11, err)) {
        con.println("OK saved, rebooting");
        delay(300);
        ESP.restart();
      } else {
        con.printf("ERR %s\n", err.c_str());
      }
    } else if (cmd == "log") {
      con.print(logDump());
    } else if (cmd == "reboot") {
      ESP.restart();
    } else if (cmd == "dfu") {
      if (usbnetRequestFlashMode())
        con.println("OK rebooting with USB networking paused for one boot; flash on the USB-Serial/JTAG port");
      else
        con.println("OK USB networking is not running: this is the USB-Serial/JTAG port, flash as usual");
#if HLR_HALOW_MORSE
    } else if (cmd == "halowtest guard") {   // tests the HaLow bring-up guard (3 in a row -> paused)
      con.println("OK arming the HaLow bring-up guard and restarting");
      con.flush();
      HalowM.testArmGuardAndRestart();
#endif
    } else if (cmd == "crashtest") {   // for testing the boot-loop safe mode (3 in a row)
      con.println("OK crashing (abort)");
      con.flush();
      delay(200);
      abort();
    } else if (cmd == "factory") {
      configErase();
      con.println("OK factory defaults, rebooting");
      delay(300);
      ESP.restart();
    } else {
      con.println("ERR unknown command (try: help)");
    }
  }
}

void setup() {
  // Before anything else: the USB PHY belongs to USB-Serial/JTAG unless USB
  // networking takes it later (a crash while it was on can leave it switched).
  bool phyFixed = usbPhyBootGuard();
  Serial.setRxBufferSize(4096);   // `config set {json}` lines can be a few KB
  Serial.begin(115200);
  delay(200);
  logInit();
  logf("%s %s booting (reset: %d) %s", FW_NAME, FW_VERSION, (int)esp_reset_reason(), hlr_image_tag);
  if (phyFixed) logf("usb: PHY was still on USB-OTG after the reset, handed back to USB-Serial/JTAG");
  pinMode(RESET_BUTTON_PIN, INPUT_PULLUP);

  // Early recovery, before any interface starts: hold BOOT for 3 s right after
  // reset (press it after releasing RST; holding it during reset enters the ROM
  // bootloader instead). This works even if a saved config crashes the network.
  if (digitalRead(RESET_BUTTON_PIN) == LOW || (delay(1500), digitalRead(RESET_BUTTON_PIN) == LOW)) {
    uint32_t t0 = millis();
    while (digitalRead(RESET_BUTTON_PIN) == LOW && millis() - t0 < 3000) delay(10);
    if (millis() - t0 >= 3000) {
      logf("button: factory reset at boot");
      configErase();
      while (digitalRead(RESET_BUTTON_PIN) == LOW) delay(10);
    }
  }

  configLoad();
  dhcpKeepBegin();
  netBegin();
  dnsProxyBegin();
  portFwdBegin();
  clientsBegin();
  webBegin();
}

void loop() {
  netLoop();
  usbnetLoop();
  clientsLoop();
  dhcpKeepLoop();
  webLoop();
  timeAndMdnsLoop();
  checkResetButton();
  serialConsole();
  delay(2);
}
