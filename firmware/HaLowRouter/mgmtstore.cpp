// A/B records in the "spiffs" partition, see mgmtstore.h.
#include "mgmtstore.h"
#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <esp_heap_caps.h>
#include "logbuf.h"

#define MS_MAGIC 0x53524C48u   // "HLRS"
#define MS_SECTOR 4096u

struct __attribute__((packed)) MsHdr {
  uint32_t magic;
  uint8_t type, ver;
  uint16_t rsvd;
  uint32_t seq;
  uint32_t len;
  uint32_t crc;   // CRC-32 of this header (crc = 0) and the payload
};

struct MsSlots { uint32_t off[2]; uint32_t size; };
// offsets inside the partition; every slot starts on a sector
static const MsSlots kSlots[MS_TYPES] = {
  {{0, 0}, 0},
  {{0x00000, 0x01000}, 0x1000},   // KEY
  {{0x02000, 0x03000}, 0x1000},   // SALT
  {{0x04000, 0x05000}, 0x1000},   // PEND
  {{0x06000, 0x07000}, 0x1000},   // FWV
  {{0x10000, 0x18000}, 0x8000},   // PREV (a config blob: configLoad takes up to 16 KB)
};

static const esp_partition_t *s_part = nullptr;

bool mstoreBegin() {
  if (s_part) return true;
  s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "spiffs");
  if (!s_part || s_part->size < 0x20000) {
    logf("mgmt: no usable \"spiffs\" partition, management keys cannot be stored");
    s_part = nullptr;
    return false;
  }
  return true;
}

bool mstoreReady() { return s_part != nullptr; }

size_t mstoreMaxLen(MStoreType t) { return t > 0 && t < MS_TYPES ? kSlots[t].size - sizeof(MsHdr) : 0; }

static uint32_t crcOf(MsHdr h, const uint8_t *p, size_t n) {
  h.crc = 0;
  uint32_t c = esp_rom_crc32_le(0, (const uint8_t *)&h, sizeof(h));
  return esp_rom_crc32_le(c, p, n);
}

static bool readHdr(MStoreType t, int slot, MsHdr &h) {
  if (esp_partition_read(s_part, kSlots[t].off[slot], &h, sizeof(h)) != ESP_OK) return false;
  return h.magic == MS_MAGIC && h.type == t && h.ver == 1 && h.len <= mstoreMaxLen(t);
}

// The slot's record into buf (cap bytes), CRC checked
static bool readSlot(MStoreType t, int slot, const MsHdr &h, uint8_t *buf, size_t cap) {
  if (h.len > cap) return false;
  if (h.len && esp_partition_read(s_part, kSlots[t].off[slot] + sizeof(MsHdr), buf, h.len) != ESP_OK) return false;
  return crcOf(h, buf, h.len) == h.crc;
}

bool mstoreRead(MStoreType t, void *buf, size_t cap, size_t *len) {
  if (len) *len = 0;
  if (!s_part || t <= 0 || t >= MS_TYPES) return false;
  MsHdr h[2];
  bool ok[2] = {readHdr(t, 0, h[0]), readHdr(t, 1, h[1])};
  // newest first; a damaged newest falls back to the other slot
  int first = ok[0] && ok[1] ? ((int32_t)(h[1].seq - h[0].seq) > 0 ? 1 : 0) : ok[1] ? 1 : 0;
  for (int i = 0; i < 2; i++) {
    int s = i ? 1 - first : first;
    if (!ok[s]) continue;
    if (readSlot(t, s, h[s], (uint8_t *)buf, cap)) {
      if (len) *len = h[s].len;
      return true;
    }
  }
  return false;
}

static bool eraseSlot(MStoreType t, int slot, size_t bytes) {
  size_t n = (bytes + MS_SECTOR - 1) / MS_SECTOR * MS_SECTOR;
  if (n > kSlots[t].size) n = kSlots[t].size;
  return esp_partition_erase_range(s_part, kSlots[t].off[slot], n) == ESP_OK;
}

// A slot whose first header word is erased flash holds nothing (no erase needed)
static bool slotBlank(MStoreType t, int slot) {
  uint32_t w = 0;
  return esp_partition_read(s_part, kSlots[t].off[slot], &w, sizeof(w)) == ESP_OK && w == 0xFFFFFFFFu;
}

bool mstoreWrite(MStoreType t, const void *data, size_t len) {
  if (!s_part || t <= 0 || t >= MS_TYPES || len > mstoreMaxLen(t)) return false;
  MsHdr h[2];
  bool ok[2] = {readHdr(t, 0, h[0]), readHdr(t, 1, h[1])};
  uint32_t seq = 1;
  int target = 0;
  if (ok[0] && ok[1]) {
    bool newer1 = (int32_t)(h[1].seq - h[0].seq) > 0;
    target = newer1 ? 0 : 1;
    seq = (newer1 ? h[1].seq : h[0].seq) + 1;
  } else if (ok[0]) {
    target = 1;
    seq = h[0].seq + 1;
  } else if (ok[1]) {
    target = 0;
    seq = h[1].seq + 1;
  }
  MsHdr n = {MS_MAGIC, (uint8_t)t, 1, 0, seq, (uint32_t)len, 0};
  n.crc = crcOf(n, (const uint8_t *)data, len);
  if (!eraseSlot(t, target, sizeof(MsHdr) + len)) return false;
  // payload first, header last: a write cut short leaves a slot without a valid header
  if (len && esp_partition_write(s_part, kSlots[t].off[target] + sizeof(MsHdr), data, len) != ESP_OK) return false;
  if (esp_partition_write(s_part, kSlots[t].off[target], &n, sizeof(n)) != ESP_OK) return false;
  // read back: the record must verify before the old one may go
  MsHdr chk;
  uint8_t *tmp = len ? (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
  if (len && !tmp) tmp = (uint8_t *)malloc(len);
  bool good = readHdr(t, target, chk) && chk.seq == seq && (len == 0 || (tmp && readSlot(t, target, chk, tmp, len)));
  if (tmp) {
    memset(tmp, 0, len);
    free(tmp);
  }
  if (!good) {
    logf("mgmt: store write of record %u failed verification", (unsigned)t);
    return false;
  }
  if (t == MS_KEY) eraseSlot(t, 1 - target, kSlots[t].size);   // the old key (also a torn copy) is gone
  return true;
}

bool mstoreErase(MStoreType t) {
  if (!s_part || t <= 0 || t >= MS_TYPES) return false;
  bool ok = true;
  // records with secrets are always erased (a torn write can leave a payload behind a blank header)
  bool secret = t == MS_KEY || t == MS_PREV;
  for (int s = 0; s < 2; s++)
    if (secret || !slotBlank(t, s)) ok = eraseSlot(t, s, kSlots[t].size) && ok;
  return ok;
}

void mstoreEraseAll() {
  if (!mstoreBegin()) return;
  for (int t = 1; t < MS_TYPES; t++) mstoreErase((MStoreType)t);
}
