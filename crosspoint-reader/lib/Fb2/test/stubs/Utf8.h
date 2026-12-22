#pragma once

#include <cstdint>

// Host stub of lib/Utf8/Utf8.h: only what Fb2 uses.
inline uint32_t utf8NextCodepoint(const unsigned char** s) {
  const unsigned char* p = *s;
  uint32_t cp = *p++;
  int extra = 0;
  if (cp >= 0xF0) {
    cp &= 0x07;
    extra = 3;
  } else if (cp >= 0xE0) {
    cp &= 0x0F;
    extra = 2;
  } else if (cp >= 0xC0) {
    cp &= 0x1F;
    extra = 1;
  }
  while (extra-- > 0 && (*p & 0xC0) == 0x80) cp = (cp << 6) | (*p++ & 0x3F);
  *s = p;
  return cp;
}
