#include "WebImageActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <Logging.h>
#include <esp_heap_caps.h>

#include "MappedInputManager.h"
#include "components/HeaderBackTapTarget.h"
#include "fontIds.h"

WebImageActivity::WebImageActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string imageUrl,
                                   std::string alt)
    : Activity("WebImage", renderer, mappedInput), imageUrl(std::move(imageUrl)), alt(std::move(alt)) {}

void WebImageActivity::onEnter() {
  Activity::onEnter();
  state = State::LOADING;
  loadStarted = false;
  cancelled = goHomeAfter = false;
  requestUpdate();
}

void WebImageActivity::onExit() { Activity::onExit(); }

int WebImageActivity::captionHeight() const { return renderer.getLineHeight(UI_10_FONT_ID) + 12; }

// Blocking: fetch + decode can take a few seconds to a minute. The touch is polled while the network waits.
void WebImageActivity::load() {
  unsigned long lastPoll = 0;
  const auto shouldAbort = [this, &lastPoll]() {
    const unsigned long now = millis();
    if (!cancelled && now - lastPoll >= 50) {
      lastPoll = now;
      mappedInput.update(true);
      int x = 0, y = 0;
      if (mappedInput.wasHomeGesture()) {
        cancelled = goHomeAfter = true;
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
                 (mappedInput.wasScreenTapped(x, y) && BrowserUi::hitButton(button, x, y))) {
        cancelled = true;
      }
    }
    return cancelled;
  };

  const int boxW = renderer.getScreenWidth();
  const int boxH = renderer.getScreenHeight() - captionHeight();
  LOG_INF("WIMG", "open picture, box %dx%d, internal free %u", boxW, boxH,
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  const bool ok = WebImage::prepare(imageUrl, boxW, boxH, image, shouldAbort);
  if (cancelled) {
    if (goHomeAfter)
      onGoHome();
    else
      finish();
    return;
  }
  if (ok) {
    state = State::SHOWING;
  } else {
    LOG_ERR("WIMG", "failed: %s", image.error.c_str());
    errorText = image.error == "memory" ? "The reader is low on memory." : "The picture could not be loaded.";
    state = State::FAILED;
  }
  requestUpdate();
}

void WebImageActivity::loop() {
  if (state == State::LOADING) {
    if (!loadStarted) {
      loadStarted = true;
      requestUpdateAndWait();  // paint "Loading picture" first: load() blocks this task
      load();
    }
    return;
  }
  int x = 0, y = 0;
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
      mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
    finish();
  }
}

void WebImageActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();

  if (state == State::LOADING) {
    button = BrowserUi::drawMessage(renderer, "Picture", "Loading picture...", alt.c_str(), "Stop");
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }

  if (state == State::FAILED) {
    button = BrowserUi::drawMessage(renderer, "Picture", "Can't show this picture", errorText, "Go back");
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    return;
  }

  HeaderBackTapTarget::clear();  // no header here: a tap anywhere closes the picture
  const int boxH = pageHeight - captionHeight();
  WebImage::DrawInfo info;
  // Same call chain as the cover / BMP viewer: Bitmap + GfxRenderer::drawBitmap.
  if (!WebImage::draw(renderer, image.path, 0, 0, pageWidth, boxH, &info)) {
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2, "Can't show this picture");
  } else {
    // Vertically centered in the box would waste the top on tall pages; keep the picture at the top.
    if (!alt.empty()) {
      const std::string line = renderer.truncatedText(UI_10_FONT_ID, alt.c_str(), pageWidth - 24);
      renderer.drawCenteredText(UI_10_FONT_ID, pageHeight - captionHeight() + 4, line.c_str());
    }
  }
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
}
