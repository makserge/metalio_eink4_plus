#pragma once

// Host stub: .fb2.zip is only exercised on the device (see notes). Every call reports failure.

#include <Print.h>

#include <cstddef>
#include <string>
#include <string_view>

class ZipFile {
 public:
  explicit ZipFile(const std::string&) {}
  template <typename F>
  bool enumerateFilePaths(F&&) {
    return false;
  }
  bool getInflatedFileSize(const char*, size_t*) { return false; }
  bool readFileToStream(const char*, Print&, size_t, bool = false) { return false; }
};
