#pragma once

#include <expat.h>

#include <cstdint>

namespace fb2 {

// Fill map[256] with the Unicode code point of every byte of a single-byte charset named in the XML
// declaration (case-insensitive): windows-1251, cp1251, koi8-r, windows-1252, cp866. Bytes with no mapping get
// U+FFFD: expat rejects the whole encoding if a high byte maps to ASCII punctuation such as '?'.
// Returns false for an unknown charset name. (UTF-8, ISO-8859-1, US-ASCII and UTF-16 are built into expat.)
bool lookupSingleByteCharset(const char* name, uint16_t map[256]);

// expat unknown-encoding handler: XML_SetUnknownEncodingHandler(parser, fb2UnknownEncoding, nullptr).
int XMLCALL fb2UnknownEncoding(void* userData, const XML_Char* name, XML_Encoding* info);

}  // namespace fb2
