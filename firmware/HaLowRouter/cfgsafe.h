// Safe config changes (signed management, docs/MGMT.md §8): the config "rev" and commit-confirm.
//
// rev: HMAC-SHA256(per-unit salt, the saved NVS blob), first 8 bytes in hex. It changes whenever
// the saved config changes, and the salt (spiffs, never sent) keeps it from revealing anything
// about the secrets in the blob.
//
// Commit-confirm: POST /api/config?confirm_s=<60..900> saves the change and keeps the config it
// replaced in the spiffs A/B store (PREV, outside NVS). After the apply (and its reboot, if any) the
// unit waits confirm_s seconds for POST /api/config/confirm?rev=<new rev>; without it the old config
// goes back into NVS and the unit restarts (cause config_revert). A change that applied live (no
// reboot) reverts live. A pending change also counts the boots it gets: on the 4th boot without a
// confirm (a crash loop, a power cycle) it is reverted before the config is loaded.
#pragma once
#include <Arduino.h>

static const int CFGSAFE_CONFIRM_MIN_S = 60, CFGSAFE_CONFIRM_MAX_S = 900, CFGSAFE_MAX_BOOTS = 3;

void cfgsafeBoot();      // setup(), before configLoad(): the rev salt; a pending change counts this boot
void cfgsafeLoop();      // loop task: the confirm timer
void cfgsafeRev(const char *blob, size_t len, char out[17]);
// After a save made with confirm_s: prevBlob is the saved blob that save replaced ("" = factory
// defaults), live = it applied without a restart (the timer starts now; otherwise at the next boot).
bool cfgsafeArm(const String &prevBlob, const char *prevRev, const char *newRev, uint16_t confirmS, bool live, String &err);
bool cfgsafePending();
const char *cfgsafePendingRev();
// POST /api/config/confirm?rev=<rev>: false with code 409 when nothing with that rev waits
bool cfgsafeConfirm(const String &rev, String &msg, int &code);
// POST /api/config/revert: the old config back now; *reboot: the caller restarts (not after a live
// change, nor before the change was applied)
bool cfgsafeRevert(bool *reboot, String &err, int &code);
void cfgsafeStatusJson(void *sysObj);   // sys.config_pending, sys.restart_pending
