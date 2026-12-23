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
// this firmware, unless force: any published release, the same or an older one too; the console,
// and on the web a signed or LAN caller). confirmS (60-900, 0 = none): the new image also waits
// that long for POST /api/fwup/confirm before it is kept. false + err.
bool fwupStartInstall(const char *ver, bool force, uint16_t confirmS, String &err, int &code);
String fwupStatusJson();
// Pending verify (docs/MGMT.md §9): a new image is kept only after it has been healthy for 60 s
// (its uplink up, its AP serving if it is an AP, the loop and web server running) and, when the
// install asked for one, after POST /api/fwup/confirm; otherwise it rolls back to the previous
// image when max(confirm_s, 600) s have passed since its boot. Any restart before that rolls back too.
bool fwupPendingVerify();
bool fwupConfirm(String &msg, int &code);
// A web upload made with confirm_s (0 = none): the next image to boot waits for the confirm too
void fwupNoteUploadConfirm(uint16_t confirmS);
String fwupConsole(const String &args);   // serial `update [check|install <ver>]`
