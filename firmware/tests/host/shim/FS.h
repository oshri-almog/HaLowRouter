#pragma once
#include "Arduino.h"
namespace fs {
class File {
 public:
  size_t size() const { return 0; }
  const char *name() const { return ""; }
};
class FS {};
}  // namespace fs
using fs::FS;
using fs::File;
