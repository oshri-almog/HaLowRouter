// Small A/B records in the "spiffs" partition (signed management, docs/MGMT.md).
//
// No other code uses that partition (no SPIFFS / LittleFS is mounted). It holds what must survive a
// restart but must not live in NVS (0x5000, shared by the config, the DHCP leases, fwup and
// MeshCore) or in the config blob (export, restore, revert):
//   KEY   the management key (never in NVS, the config, an export or a revert)
//   SALT  the per-unit salt of the config "rev" (so a rev reveals nothing about the secrets)
//   PEND  a config change waiting for its confirm (commit-confirm)
//   FWV   an online install started with confirm_s (read by the new image)
//   PREV  the config blob a pending change reverts to
// Each record type has two slots; a write goes to the slot that does not hold the newest record
// and carries a sequence number and a CRC, so a power cut during a write leaves the previous record
// readable. Only the first 128 KB of the partition are used: on the RC32 the partition reaches
// 0x7F0000 and Heltec's HaLow license lives at 0x7D0000, far beyond them; nothing here ever
// erases the whole partition.
#pragma once
#include <Arduino.h>

enum MStoreType : uint8_t { MS_KEY = 1, MS_SALT, MS_PEND, MS_FWV, MS_PREV, MS_TYPES };

bool mstoreBegin();                                    // finds the partition (label "spiffs")
bool mstoreReady();
// The newest valid record of type t: false when there is none (or cap is too small)
bool mstoreRead(MStoreType t, void *buf, size_t cap, size_t *len);
// A new record of type t (KEY: the other slot is erased afterwards, so the old key is gone)
bool mstoreWrite(MStoreType t, const void *data, size_t len);
bool mstoreErase(MStoreType t);                        // both slots
void mstoreEraseAll();                                 // factory reset: every record type
size_t mstoreMaxLen(MStoreType t);                     // largest payload a slot takes
