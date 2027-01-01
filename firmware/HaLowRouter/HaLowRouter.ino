/*
 * HaLowRouter - a small router firmware for the Heltec HT-RC3268 (RC32 with
 * MM6108 Wi-Fi HaLow) + W5500 Ethernet hat.
 *
 * Interfaces:   W5500/W5100 Ethernet (SPI3), 2.4 GHz Wi-Fi, Wi-Fi HaLow (SPI2),
 *               optional USB network adapter (CDC-NCM on the USB-C port: a LAN, or
 *               an uplink through a phone or PC on the RC32's Heltec builds),
 *               optional LoRa module (LR2021 on SPI3 beside Ethernet, RC32 only),
 *               optional GPS receiver (NMEA on UART1: position, GPS time)
 *               optional TFT status display (Heltec RS-T108 on the RC32 header)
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
#include <esp_heap_caps.h>
#include "cJSON.h"

#include "config.h"
#include "logbuf.h"
#include "netmgr.h"
#include "dnsproxy.h"
#include "portfwd.h"
#include "clients.h"
#include "fwupdate.h"
#include "uplinks.h"
#include "basesel.h"
#include "dhcpkeep.h"
#include "webui.h"
#include "meshgw.h"
#include "usbnet.h"
#include "imgtag.h"
#include "lora.h"
#include "gps.h"
#include "battery.h"
#include "display.h"
#include "netstats.h"
#include "halow_log.h"
#include "halow_sta.h"   // halowtest stall
#include "mgmt.h"
#include "cfgsafe.h"
#include "tunnel.h"
#include "loopwd.h"

static const int RESET_BUTTON_PIN = 0;   // BOOT button
static const uint32_t RESET_HOLD_MS = 6000;

// cJSON trees (status, config, received client-list datagrams) are many small blocks, each below
// CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL (4 KB), so with plain malloc a whole tree sits in internal
// RAM: one status build takes 10-19 KB of it at once (that dip is what sets mem.int_min), RAM the
// HaLow / Wi-Fi data paths need. PSRAM first, internal RAM only without it; free() releases either.
static void *jsonAlloc(size_t n) {
  return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

static void checkResetButton() {
  static uint32_t pressedAt = 0;
  if (digitalRead(RESET_BUTTON_PIN) == LOW) {
    if (!pressedAt) pressedAt = millis() | 1;
    else if (millis() - pressedAt > RESET_HOLD_MS) {
      logf("button: factory reset");
      configErase();
      netRestart(RST_FACTORY);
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
//   help | status | clients | config | config export | config set {json} | config check {json} | log | log clear | uplink ... |
//   mgmt [pair <hex> | unpair | arm | selftest] |
//   halow base ... | mesh ... | ping <host> [n] | lora [ping [n] [timeout_ms] | cmd <peer> <status|reboot|halow> | mesh [advert|neighbours]] | gps [probe|raw|set ...|clear] | battery [scan] | display [next|page <n>|test|wake|sleep] | halowtest selcrash [sw] | halowtest stall | reboot | dfu | factory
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
      con.println("commands: status | clients | config | config export | config set {json} | config check {json} | log | log clear | "
                  "mgmt [pair <server pub hex> | unpair | arm | selftest] | "
                  "uplink | halow base [switch|fault|clear|scan] | mesh [use|set|fault|leases|inject|poke|renew] ... | "
                  "ping <host> [n] | update [check|install <ver> [force]] | lora [ping [n] [timeout_ms] | cmd <peer> <status|reboot|halow> | mesh [advert|neighbours]] | gps [probe|raw|set <lat> <lon> [alt_m|-] [acc_m|-] [age_s]|clear] | battery [scan] | display [next|page <n>|test|wake|sleep] | halowtest selcrash [sw] | halowtest stall | reboot | dfu | factory");
      if (usbnetActive())
        con.println("USB networking is on. To flash: `dfu` (or open this port at 1200 baud, or upload with "
                    "UploadMode=cdc) reboots once with USB networking paused; then flash on the USB-Serial/JTAG port.");
    } else if (cmd == "status") {
      con.println(netStatusJson());
    } else if (cmd == "clients") {
      con.println(clientsJson());
    } else if (cmd == "config") {   // secrets masked, as GET /api/config
      con.println(configToJson(false));
    } else if (cmd == "config export") {   // with the secrets, as a LAN export (the console is local)
      con.println(configToJson(true));
    } else if (cmd == "mgmt" || cmd.startsWith("mgmt ")) {   // signed management: state, pairing (docs/MGMT.md)
      con.println(mgmtConsole(cmd.substring(4)));
    } else if (cmd.startsWith("config set ")) {
      String err;
      bool live = false;
      if (fwupPendingVerify()) {
        con.println("ERR the new firmware is on trial (pending verify): config changes wait until it is kept");
      } else if (cfgsafePending()) {
        con.printf("ERR a config change waits for its confirm (rev %s): POST /api/config/confirm or /api/config/revert first\n",
                   cfgsafePendingRev());
      } else if (configSaveJson(cmd.c_str() + 11, err, &live)) {
        if (live) {   // only halow.ap_isolate changed: applied without a restart
          con.println("OK saved, applied");
          continue;
        }
        con.println("OK saved, rebooting");
        con.flush();   // a native-USB console (TinyUSB CDC) loses an unsent reply at the restart
        netRestart(RST_CONFIG);
      } else {
        con.printf("ERR %s\n", err.c_str());
      }
    } else if (cmd.startsWith("config check ")) {   // parse and validate as `config set` does, never saved
      String err;
      if (configCheckJson(cmd.c_str() + 13, err)) con.println("OK valid");
      else con.printf("ERR %s\n", err.c_str());
    } else if (cmd == "log") {
      con.print(logDump());
    } else if (cmd == "log clear") {
      logClear();
      con.println("OK");
    } else if (cmd == "reboot") {
      netRestart(RST_REBOOT);
    } else if (cmd == "dfu") {
      if (usbnetRequestFlashMode())
        con.println("OK rebooting with USB networking paused for one boot; flash on the USB-Serial/JTAG port");
      else
        con.println("OK USB networking is not running: this is the USB-Serial/JTAG port, flash as usual");
#if HLR_HALOW_MORSE
    } else if (cmd == "uplink" || cmd.startsWith("uplink ")) {   // one uplink on this backend (configMaxUplinks)
      con.println("ERR not available on this firmware (one uplink only)");
    } else if (cmd == "halowtest stall") {
      con.println("ERR not available on this firmware (Heltec HaLow backend only)");
    } else if (cmd == "halowtest guard") {   // tests the HaLow bring-up guard (3 in a row -> paused)
      con.println("OK arming the HaLow bring-up guard and restarting");
      con.flush();
      HalowM.testArmGuardAndRestart();
    } else if (cmd == "halowtest qdrop" || cmd.startsWith("halowtest qdrop ")) {
      // tests the state re-read after lost driver events: one synthetic drop, or drop the next n
      String a = cmd.substring(15);
      a.trim();
      long n = a.isEmpty() ? 0 : a.toInt();
      if (HalowM.state() != HalowMorseClass::RUNNING) {
        con.println("ERR HaLow is not running");
      } else if (!a.isEmpty() && (n < 1 || n > 255 || String(n) != a)) {
        con.println("ERR n must be 1-255");
      } else {
        HalowM.testDrop((uint8_t)n);
        con.printf("OK {\"queue_drops\":%u,\"drop_next\":%ld}\n", (unsigned)HalowM.queueDrops(), n);
      }
#else
    } else if (cmd == "uplink" || cmd.startsWith("uplink ")) {   // several uplinks: status, use, test faults
      con.println(uplinksCommand(cmd.c_str() + 6));
    } else if (cmd == "halowtest chip" || cmd == "halowtest chip restart") {   // tests a dead radio chip: the driver's health check; the limit of a station restart
      if (cfg.halow.mode != HALOW_STA) con.println("ERR HaLow is not a client (STA)");
      else {
        con.println("OK resetting the radio chip without telling the driver");
        con.flush();
        if (!halowStaTestChip(cmd.endsWith(" restart"))) con.println("ERR the HaLow station is not running or held off");
      }
    } else if (cmd == "halowtest stall") {   // tests the no-link ladder (netmgr.cpp halowDownCheck)
      enum mmwlan_status st = MMWLAN_SUCCESS;
      if (cfg.halow.mode != HALOW_STA) con.println("ERR HaLow is not a client (STA)");
      else if (halowStaHeld()) con.println("ERR the HaLow station is held off (link test fault)");
      else if ((st = halowStaTestStall()) == MMWLAN_UNAVAILABLE) con.println("ERR the HaLow station is not running");
      else if (st != MMWLAN_SUCCESS) con.printf("ERR mmwlan_sta_disable failed (status %d)\n", (int)st);
      else if (baseSelActive()) con.println("OK HaLow station switched off without telling the firmware; the BASE selector recovers it");
      else con.println("OK HaLow station switched off without telling the firmware; the no-link watchdog re-associates it after 3 min");
#endif
    } else if (cmd == "mesh" || cmd.startsWith("mesh ")) {   // several gateways on one mesh (Morse: refused)
      con.println(meshgwConsole(cmd.substring(4)));
    } else if (cmd.startsWith("ping ")) {   // ping <host> [1-10]: blocks the console like /api/ping
      String a = cmd.substring(5);
      a.trim();
      int sp = a.indexOf(' ');
      String host = sp < 0 ? a : a.substring(0, sp), n = sp < 0 ? String("") : a.substring(sp + 1);
      n.trim();
      long c = n.isEmpty() ? 4 : n.toInt();
      String json, err;
      if (host.isEmpty() || n.indexOf(' ') >= 0) con.println("ERR usage: ping <host> [1-10]");
      else if (c < 1 || c > 10 || String(c) != (n.isEmpty() ? String("4") : n)) con.println("ERR n must be 1-10");
      else if (pingRun(host.c_str(), (int)c, json, err)) con.println("OK " + json);
      else con.println("ERR " + err);
    } else if (cmd == "lora" || cmd.startsWith("lora ")) {   // optional LoRa module: status, ping, link commands, MeshCore
      con.println(loraConsole(cmd.substring(4)));
    } else if (cmd == "gps" || cmd.startsWith("gps ")) {   // optional GPS receiver: status, detection, raw NMEA
      con.println(gpsConsole(cmd.substring(3)));
    } else if (cmd == "battery" || cmd.startsWith("battery ")) {   // battery monitor: status, ADC pin scan
      con.println(batteryConsole(cmd.substring(7)));
    } else if (cmd == "display" || cmd.startsWith("display ")) {   // optional TFT display: status, pages, test pattern
      con.println(displayConsole(cmd.substring(7)));
    } else if (cmd == "update" || cmd.startsWith("update ")) {   // online update (fwupdate.cpp)
      con.println(fwupConsole(cmd.substring(6)));
    } else if (cmd == "halow base" || cmd.startsWith("halow base ")) {   // the BASE selector (all builds)
      con.println(baseSelCommand(cmd.c_str() + 10));
    } else if (cmd == "halowtest selcrash" || cmd == "halowtest selcrash sw") {   // tests the selector's crash guard
      String err;
      if (!baseSelTestCrash(cmd.endsWith(" sw"), err)) con.println("ERR " + err);   // returns only when refused
    } else if (cmd == "crashtest") {   // for testing the boot-loop safe mode (3 in a row)
      con.println("OK crashing (abort)");
      con.flush();
      delay(200);
      abort();
    } else if (cmd == "factory") {
      configErase();
      con.println("OK factory defaults, rebooting");
      netRestart(RST_FACTORY);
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
  // before anything starts the radios or the ADC: the RNG seed needs its entropy source alone
  mgmtEarlyInit();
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

  cJSON_Hooks jsonHooks = {jsonAlloc, free};   // before configLoad(), the first cJSON user
  cJSON_InitHooks(&jsonHooks);
  cfgsafeBoot();   // the rev salt; a change waiting for its confirm counts this boot (reverted on the 4th)
  configLoad();
  dhcpKeepBegin();
  netBegin();
  dnsProxyBegin();
  portFwdBegin();
  if (mgmtPaired()) tunnelListen(true);   // after the port forwards: a TCP forward of 8080 keeps its port
  clientsBegin();
  loraBegin();   // after netBegin(): the Ethernet driver has set up the shared SPI3 bus
  gpsBegin();    // after Ethernet and LoRa: it only watches the header pins they do not use
  batteryBegin();
  netstatsBegin();   // traffic and CPU-load counters
  displayBegin();   // last: shows the status of everything above
  webBegin();
  fwupBegin();
  loopWdBegin();   // last: the loop is watched from its first pass
}

void loop() {
  // each module is marked for the loop watchdog (loopwd.h): a call that never returns restarts the
  // unit after LOOPWD_S, with the module in sys.last_restart.where
  loopWdPhase(LP_NET);
  halowLogLoop();
  netLoop();
  loopWdPhase(LP_USBNET);
  usbnetLoop();
  loopWdPhase(LP_CLIENTS);
  clientsLoop();
  loopWdPhase(LP_DHCPKEEP);
  dhcpKeepLoop();
  loopWdPhase(LP_WEB);
  webLoop();
  loopWdPhase(LP_TUNNEL);
  tunnelLoop();
  loopWdPhase(LP_CFGSAFE);
  cfgsafeLoop();
  loopWdPhase(LP_LORA);
  loraLoop();
  loopWdPhase(LP_GPS);
  gpsLoop();
  loopWdPhase(LP_BATTERY);
  batteryLoop();
  loopWdPhase(LP_NETSTATS);
  netstatsLoop();
  loopWdPhase(LP_DISPLAY);
  displayLoop();
  loopWdPhase(LP_FWUP);
  fwupLoop();
  loopWdPhase(LP_TIME);
  timeAndMdnsLoop();
  loopWdPhase(LP_BUTTON);
  checkResetButton();
  loopWdPhase(LP_CONSOLE);
  serialConsole();
  delay(2);
}
