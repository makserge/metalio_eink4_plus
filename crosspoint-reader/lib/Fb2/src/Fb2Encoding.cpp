#include "Fb2Encoding.h"

namespace fb2 {
namespace {

bool eqNoCase(const char* a, const char* b) {
  while (*a && *b) {
    char ca = *a++;
    char cb = *b++;
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + 32);
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + 32);
    if (ca != cb) return false;
  }
  return *a == *b;
}

// windows-1251 0x80..0xBF (0x98 is unassigned); 0xC0..0xFF are U+0410..U+044F.
const uint16_t kCp1251Upper[64] = {
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x0409, 0x2039, 0x040A, 0x040C,
    0x040B, 0x040F, 0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0xFFFD, 0x2122, 0x0459, 0x203A,
    0x045A, 0x045C, 0x045B, 0x045F, 0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6, 0x00A7, 0x0401, 0x00A9,
    0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407, 0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5, 0x00B6, 0x00B7,
    0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457};

// windows-1252 0x80..0x9F (some bytes are undefined); 0xA0..0xFF are identical to Latin-1.
const uint16_t kCp1252Mid[32] = {0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD,
                                 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178};

// KOI8-R 0xC0..0xFF in table order: lower case then upper case Cyrillic.
const uint16_t kKoi8Letters[64] = {
    0x044E, 0x0430, 0x0431, 0x0446, 0x0434, 0x0435, 0x0444, 0x0433, 0x0445, 0x0438, 0x0439, 0x043A, 0x043B,
    0x043C, 0x043D, 0x043E, 0x043F, 0x044F, 0x0440, 0x0441, 0x0442, 0x0443, 0x0436, 0x0432, 0x044C, 0x044B,
    0x0437, 0x0448, 0x044D, 0x0449, 0x0447, 0x044A, 0x042E, 0x0410, 0x0411, 0x0426, 0x0414, 0x0415, 0x0424,
    0x0413, 0x0425, 0x0418, 0x0419, 0x041A, 0x041B, 0x041C, 0x041D, 0x041E, 0x041F, 0x042F, 0x0420, 0x0421,
    0x0422, 0x0423, 0x0416, 0x0412, 0x042C, 0x042B, 0x0417, 0x0428, 0x042D, 0x0429, 0x0427, 0x042A};

// cp866 0xF0..0xFF
const uint16_t kCp866Tail[16] = {0x0401, 0x0451, 0x0404, 0x0454, 0x0407, 0x0457, 0x040E, 0x045E,
                                 0x00B0, 0x2219, 0x00B7, 0x221A, 0x2116, 0x00A4, 0x25A0, 0x00A0};

}  // namespace

bool lookupSingleByteCharset(const char* name, uint16_t map[256]) {
  if (!name) return false;
  for (int i = 0; i < 128; i++) map[i] = static_cast<uint16_t>(i);

  if (eqNoCase(name, "windows-1251") || eqNoCase(name, "cp1251") || eqNoCase(name, "win-1251") ||
      eqNoCase(name, "windows1251") || eqNoCase(name, "x-cp1251")) {
    for (int i = 0; i < 64; i++) map[0x80 + i] = kCp1251Upper[i];
    for (int i = 0; i < 64; i++) map[0xC0 + i] = static_cast<uint16_t>(0x0410 + i);
    return true;
  }
  if (eqNoCase(name, "windows-1252") || eqNoCase(name, "cp1252")) {
    for (int i = 0; i < 32; i++) map[0x80 + i] = kCp1252Mid[i];
    for (int i = 0xA0; i < 256; i++) map[i] = static_cast<uint16_t>(i);
    return true;
  }
  if (eqNoCase(name, "koi8-r") || eqNoCase(name, "koi8r")) {
    for (int i = 0x80; i < 0xC0; i++) map[i] = 0xFFFD;  // box drawing etc.: not needed for book text
    map[0x9A] = 0x00A0;
    map[0xA3] = 0x0451;  // small io
    map[0xB3] = 0x0401;  // capital Io
    for (int i = 0; i < 64; i++) map[0xC0 + i] = kKoi8Letters[i];
    return true;
  }
  if (eqNoCase(name, "cp866") || eqNoCase(name, "ibm866") || eqNoCase(name, "866")) {
    for (int i = 0; i < 32; i++) map[0x80 + i] = static_cast<uint16_t>(0x0410 + i);  // capital A..Ya
    for (int i = 0; i < 16; i++) map[0xA0 + i] = static_cast<uint16_t>(0x0430 + i);  // small a..pe
    for (int i = 0xB0; i < 0xE0; i++) map[i] = 0xFFFD;                               // box drawing
    for (int i = 0; i < 16; i++) map[0xE0 + i] = static_cast<uint16_t>(0x0440 + i);  // small er..ya
    for (int i = 0; i < 16; i++) map[0xF0 + i] = kCp866Tail[i];
    return true;
  }
  return false;
}

int XMLCALL fb2UnknownEncoding(void*, const XML_Char* name, XML_Encoding* info) {
  uint16_t map[256];
  if (!lookupSingleByteCharset(name, map)) return XML_STATUS_ERROR;
  for (int i = 0; i < 256; i++) info->map[i] = map[i];
  info->data = nullptr;
  info->convert = nullptr;
  info->release = nullptr;
  return XML_STATUS_OK;
}

}  // namespace fb2
