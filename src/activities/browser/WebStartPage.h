#pragma once
// inkbrowser fork: the page the Web browser opens first. Kept as one line in /.crosspoint/web-start.txt.
//   (no file / empty) = the local page /start.html on the SD card (kDefault; created on first use, edit it freely)
//   "last" = the most recently visited page      anything else = that address
#include <string>

namespace WebStartPage {
constexpr const char* PATH = "/.crosspoint/web-start.txt";
constexpr const char* kDefault = "sd:/start.html";
constexpr const char* kStartFile = "/start.html";

std::string setting();                   // what the user chose: an address, "last", or kDefault
bool save(const std::string& value);     // empty = back to the default (file removed)
std::string resolve();                   // the address to open now ("last" resolved from the history)
std::string local();                     // kDefault; its file is created when it is missing
}  // namespace WebStartPage
