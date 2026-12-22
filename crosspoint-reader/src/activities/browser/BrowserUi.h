#pragma once
// inkbrowser fork: small helpers shared by the browser's side screens (lists, live page, picture view).
#include <string>

#include "components/themes/BaseTheme.h"

class GfxRenderer;

namespace BrowserUi {

// "https://www.example.com/a?b" -> "example.com" (no user name, no "www.").
std::string siteName(const char* url);
// False for an empty title, a bare address, broken UTF-8, replacement characters or only question marks.
bool readableTitle(const char* title);
// The title when it can be read, else the site name.
std::string titleOrSite(const char* title, const char* url);

// Message screen in logical units: header with back arrow, bold line, detail (up to 2 lines, may be null), one button.
// Draws into the framebuffer only (no clear, no refresh); render task. Returns the button's rect.
Rect drawMessage(GfxRenderer& renderer, const char* header, const char* bold, const char* detail, const char* button);
// Small centered line in the band that lists keep free for button hints.
void drawFooterNote(GfxRenderer& renderer, const char* text);
// Tap on that button, with a small margin. An empty rect is never hit.
bool hitButton(const Rect& button, int x, int y);

}  // namespace BrowserUi
