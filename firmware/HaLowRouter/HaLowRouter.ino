/*
 * HaLowRouter - a small router firmware for the Heltec HT-RC3268 (RC32 with
 * MM6108 Wi-Fi HaLow) + W5500 Ethernet hat.
 *
 * Interfaces:   W5500 Ethernet (SPI3), 2.4 GHz Wi-Fi, Wi-Fi HaLow (SPI2)
 * Roles:        any one interface can be the WAN (DHCP/static client);
 *               the others are routed LANs with their own subnet + DHCP server
 * Router:       NAPT, port forwarding, DNS proxy with local names, NTP, mDNS,
 *               WAN watchdog, web UI, OTA update, config backup/restore
 *
 * Board: "HT-RC3268" from the Heltec ESP_HaLow Arduino core.
 * Recovery: hold the BOOT button (GPIO0) for 6 s at runtime -> factory reset.
 */
#include <HaLow.h>   // must be the first include (lwIP struct layout)
#include <WiFi.h>
#include <ESPmDNS.h>
#include <esp_sntp.h>

#include "config.h"
#include "logbuf.h"
#include "netmgr.h"
#include "dnsproxy.h"
#include "portfwd.h"
#include "webui.h"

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

// Serial console (USB CDC, 115200): recovery and provisioning without the web UI.
//   help | status | config | config set {json} | log | reboot | factory
static void serialConsole() {
  static String line;
  while (Serial.available()) {
    char ch = Serial.read();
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
      Serial.println("commands: status | config | config set {json} | log | reboot | factory");
    } else if (cmd == "status") {
      Serial.println(netStatusJson());
    } else if (cmd == "config") {
      Serial.println(configToJson(false));
    } else if (cmd.startsWith("config set ")) {
      String err;
      if (configSaveJson(cmd.c_str() + 11, err)) {
        Serial.println("OK saved, rebooting");
        delay(300);
        ESP.restart();
      } else {
        Serial.printf("ERR %s\n", err.c_str());
      }
    } else if (cmd == "log") {
      Serial.print(logDump());
    } else if (cmd == "reboot") {
      ESP.restart();
    } else if (cmd == "factory") {
      configErase();
      Serial.println("OK factory defaults, rebooting");
      delay(300);
      ESP.restart();
    } else {
      Serial.println("ERR unknown command (try: help)");
    }
  }
}

void setup() {
  Serial.setRxBufferSize(4096);   // `config set {json}` lines can be a few KB
  Serial.begin(115200);
  delay(200);
  logInit();
  logf("%s %s booting (reset: %d)", FW_NAME, FW_VERSION, (int)esp_reset_reason());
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
  netBegin();
  dnsProxyBegin();
  portFwdBegin();
  webBegin();
}

void loop() {
  netLoop();
  webLoop();
  timeAndMdnsLoop();
  checkResetButton();
  serialConsole();
  delay(2);
}
