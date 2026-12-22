#pragma once

#include <cstring>
#include <string>

// Host stub of lib/Epub/Epub/htmlEntities.h (a few entities are enough for the samples).
inline const char* lookupHtmlEntity(const char* entity, size_t len) {
  const std::string e(entity, len);
  if (e == "&nbsp;") return "\xC2\xA0";
  if (e == "&hellip;") return "\xE2\x80\xA6";
  if (e == "&mdash;") return "\xE2\x80\x94";
  return nullptr;
}
