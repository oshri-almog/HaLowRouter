// OTA board marker.
//
// Every image carries exactly one tag "HLRBOARD=<board>;HLRHALOW=<backend>;" (board.h,
// imgtag.cpp). The web OTA upload scans the received image for it and refuses an
// image built for another board before the boot partition is switched:
//   - tag names another board                     -> rejected
//   - XIAO and the image's backend is not "morse"  -> rejected
//   - no tag: RC32 accepts (releases up to 1.1.x are untagged RC32 images;
//             RC32 units on 1.1.x or older have no check and accept any image),
//             XIAO rejects (an RC32 build would hang in Heltec's license check)
//   - conflicting tags                             -> rejected
//   - flash mode / size in the image header differ from the running app -> rejected
#pragma once
#include <Arduino.h>

extern "C" const char hlr_image_tag[];   // this firmware's own tag

struct ImgTag {
  char board[8];
  char halow[8];
};

// Finds "HLRBOARD=<[a-z0-9]{1,7}>;HLRHALOW=<[a-z0-9]{1,7}>;" in p[0..n).
// Returns 0 none, 1 exactly one (or several identical), -1 conflicting tags.
int imgTagFind(const uint8_t *p, size_t n, ImgTag &out);

// Streaming form for an image that arrives in chunks (keeps a short tail between chunks).
class ImgTagScanner {
 public:
  void reset();
  void feed(const uint8_t *p, size_t n);
  int result(ImgTag &out) const;   // same codes as imgTagFind
 private:
  uint8_t tail_[48];
  size_t tailLen_ = 0;
  int found_ = 0;
  ImgTag tag_ = {};
  void note(int r, const ImgTag &t);
};

// Policy for this firmware. hdr = the first 4 bytes of the uploaded image (nullptr: skip
// the flash header check). Returns false with err set when the image must be rejected;
// note may be set on accept (worth logging).
bool imgTagAccept(int found, const ImgTag &t, const uint8_t *hdr, String &err, String &note);
