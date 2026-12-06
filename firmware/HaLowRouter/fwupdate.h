// Online firmware update from the project's GitHub releases.
//
// Check: GET https://github.com/<repo>/releases/latest (not followed), whose redirect names the newest
// stable release (GitHub leaves drafts and pre-releases out of "latest"). Install: the
// release asset for this board (imgtag / board.h HLR_BOARD_NAME), downloaded over HTTPS
// into PSRAM and flashed by the web OTA's writer (webui.cpp otaFlashImage), so the same
// board-tag and image checks apply and the settings are kept. Network work runs in its own
// task; the flash write and the restart run in the loop task (fwupLoop).
//
// Automatic updates (sys.auto_update, off by default): once a day, at a random minute in
// the hour sys.update_hour (local time, sys.tz; needs the NTP clock), install a newer
// stable release and restart. A version that did not come up after such an install is
// not installed automatically again.
#pragma once
#include <Arduino.h>

void fwupBegin();
void fwupLoop();
bool fwupBusy();   // a download or flash is running (the web upload refuses meanwhile)
// Start a check. false + err (code 409) while busy.
bool fwupStartCheck(String &err, int &code);
// Install release `ver` (must be the newest stable one found by the last check and newer than
// this firmware, unless force: serial console only, any published release). false + err.
bool fwupStartInstall(const char *ver, bool force, String &err, int &code);
String fwupStatusJson();
String fwupConsole(const String &args);   // serial `update [check|install <ver>]`
