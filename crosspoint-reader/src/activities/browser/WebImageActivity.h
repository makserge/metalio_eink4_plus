#pragma once
// inkbrowser fork: full-screen view of one web page image. Loads in loop() (blocking; "Stop" or the
// back arrow cancels), shows the picture fitted to the screen with its alt text below.
// Back or a tap leaves. No pan or zoom.
#include <string>

#include "BrowserUi.h"
#include "WebImage.h"
#include "activities/Activity.h"

class WebImageActivity final : public Activity {
 public:
  WebImageActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string imageUrl, std::string alt);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return state == State::LOADING; }

 private:
  enum class State { LOADING, SHOWING, FAILED };

  std::string imageUrl;
  std::string alt;
  State state = State::LOADING;
  bool loadStarted = false;
  bool cancelled = false;
  bool goHomeAfter = false;  // cancelled by the home gesture
  WebImage::Prepared image;
  const char* errorText = "";
  Rect button;  // "Stop" / "Go back", set by the render task

  // Space left for the picture: the whole screen minus the caption line.
  int captionHeight() const;
  void load();
};
