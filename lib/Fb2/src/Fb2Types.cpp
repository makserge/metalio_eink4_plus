#include "Fb2/Fb2Types.h"

namespace fb2 {

std::string Paragraph::plainText() const {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
  }
  return out;
}

std::vector<Run> Paragraph::runs() const {
  std::vector<Run> result;
  Run cur;
  auto flush = [&]() {
    if (!cur.text.empty()) {
      result.push_back(cur);
      cur.text.clear();
    }
  };
  for (char c : text) {
    switch (c) {
      case kBoldOn:
        flush();
        cur.bold = true;
        break;
      case kBoldOff:
        flush();
        cur.bold = false;
        break;
      case kItalicOn:
        flush();
        cur.italic = true;
        break;
      case kItalicOff:
        flush();
        cur.italic = false;
        break;
      default:
        if (static_cast<unsigned char>(c) >= 0x20) cur.text.push_back(c);
        break;
    }
  }
  flush();
  return result;
}

}  // namespace fb2
