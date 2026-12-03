// OTA board marker, see imgtag.h.
#include "imgtag.h"
#include "board.h"
#include <esp_ota_ops.h>
#include <esp_partition.h>

// The one copy of the tag in this image. Referenced by the boot log and the status
// JSON, so --gc-sections keeps it; never use HLR_IMAGE_TAG anywhere else (the build
// script checks that the image holds exactly one tag).
extern "C" const char hlr_image_tag[] = HLR_IMAGE_TAG;

// Only "HLRBOARD=" is a literal here: without the "<value>;HLRHALOW=<value>;" part it
// never matches the parser below, so the parser's own needle is not a tag.
static const char kBoardKey[] = "HLRBOARD=";
static const char kHalowKey[] = "HLRHALOW=";
static const size_t KEY_LEN = 9;

static bool tagChar(uint8_t c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }

// value of [a-z0-9]{1,7} followed by ';' at p[i..n); returns the length (0 = no match)
static size_t value(const uint8_t *p, size_t n, size_t i, char *out) {
  size_t k = 0;
  while (i + k < n && k < 8 && tagChar(p[i + k])) k++;
  if (k == 0 || k > 7 || i + k >= n || p[i + k] != ';') return 0;
  memcpy(out, p + i, k);
  out[k] = 0;
  return k;
}

static bool tagAt(const uint8_t *p, size_t n, size_t i, ImgTag &t) {
  if (i + KEY_LEN > n || memcmp(p + i, kBoardKey, KEY_LEN)) return false;
  memset(&t, 0, sizeof(t));
  size_t a = value(p, n, i + KEY_LEN, t.board);
  if (!a) return false;
  size_t j = i + KEY_LEN + a + 1;
  if (j + KEY_LEN > n || memcmp(p + j, kHalowKey, KEY_LEN)) return false;
  return value(p, n, j + KEY_LEN, t.halow) != 0;
}

int imgTagFind(const uint8_t *p, size_t n, ImgTag &out) {
  int found = 0;
  ImgTag t;
  for (size_t i = 0; i + KEY_LEN <= n; i++) {
    if (p[i] != 'H') continue;
    if (!tagAt(p, n, i, t)) continue;
    if (found == 0) {
      out = t;
      found = 1;
    } else if (strcmp(out.board, t.board) || strcmp(out.halow, t.halow)) {
      return -1;
    }
  }
  return found;
}

void ImgTagScanner::reset() {
  tailLen_ = 0;
  found_ = 0;
  memset(&tag_, 0, sizeof(tag_));
}

void ImgTagScanner::note(int r, const ImgTag &t) {
  if (r == 0 || found_ == -1) return;
  if (r < 0) { found_ = -1; return; }
  if (found_ == 0) {
    tag_ = t;
    found_ = 1;
  } else if (strcmp(tag_.board, t.board) || strcmp(tag_.halow, t.halow)) {
    found_ = -1;
  }
}

void ImgTagScanner::feed(const uint8_t *p, size_t n) {
  if (!n) return;
  ImgTag t;
  // a tag that straddles the previous chunk and this one (a tag is at most 34 bytes)
  if (tailLen_) {
    uint8_t join[sizeof(tail_) * 2];
    size_t h = n < sizeof(tail_) ? n : sizeof(tail_);
    memcpy(join, tail_, tailLen_);
    memcpy(join + tailLen_, p, h);
    note(imgTagFind(join, tailLen_ + h, t), t);
  }
  note(imgTagFind(p, n, t), t);
  // keep the last bytes of (tail + chunk)
  if (n >= sizeof(tail_)) {
    memcpy(tail_, p + n - sizeof(tail_), sizeof(tail_));
    tailLen_ = sizeof(tail_);
  } else {
    size_t keep = tailLen_ + n > sizeof(tail_) ? sizeof(tail_) - n : tailLen_;
    memmove(tail_, tail_ + tailLen_ - keep, keep);
    memcpy(tail_ + keep, p, n);
    tailLen_ = keep + n;
  }
}

int ImgTagScanner::result(ImgTag &out) const {
  if (found_ == 1) out = tag_;
  return found_;
}

bool imgTagAccept(int found, const ImgTag &t, const uint8_t *hdr, String &err, String &note) {
  note = "";
  if (found < 0) {
    err = "the image has conflicting board tags";
    return false;
  }
  if (found == 0) {
#if defined(HLR_BOARD_XIAO)
    err = "the image has no XIAO board tag: an RC32 build would hang in Heltec's license check on this board";
    return false;
#else
    note = "image has no board tag (HaLowRouter 1.1.x or older), assuming RC32";
#endif
  } else {
    if (strcmp(t.board, HLR_BOARD_NAME)) {
      err = String("this image is for the ") + t.board + " board; this unit is " + HLR_BOARD_NAME;
      return false;
    }
#if defined(HLR_BOARD_XIAO)
    if (strcmp(t.halow, "morse")) {
      err = String("XIAO images must use the Morse HaLow backend (image: ") + t.halow + ")";
      return false;
    }
#endif
    if (strcmp(t.halow, HLR_HALOW_NAME))
      note = String("HaLow backend ") + HLR_HALOW_NAME + " -> " + t.halow +
             (strcmp(t.halow, "morse") ? "" : " (the Morse backend supports HaLow off / client only)");
  }
  if (hdr) {
    uint8_t cur[4];
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run && esp_partition_read(run, 0, cur, sizeof(cur)) == ESP_OK && cur[0] == 0xE9) {
      if (hdr[2] != cur[2] || (hdr[3] & 0xF0) != (cur[3] & 0xF0)) {
        char b[96];
        snprintf(b, sizeof(b), "flash mode/size in the image header (%02X %02X) differ from this unit's (%02X %02X)", hdr[2],
                 hdr[3], cur[2], cur[3]);
        err = b;
        return false;
      }
    }
  }
  return true;
}
