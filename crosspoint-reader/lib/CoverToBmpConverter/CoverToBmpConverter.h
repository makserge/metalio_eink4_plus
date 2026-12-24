#pragma once

#include <string>

class CoverToBmpConverter {
 public:
  // Converts a JPEG, PNG or GIF file to BMP; a BMP is copied unchanged and ignores all options.
  // destBmpPath appears only when complete; an existing file is replaced on success and kept on failure.
  // A thumbHeight above 0 makes a 1-bit thumbnail and ignores the last two options.
  static bool coverFileToBmpFile(const std::string& imagePath, const std::string& destBmpPath, int thumbHeight = 0,
                                 bool cropped = false, bool originalThresholds = false);
};
