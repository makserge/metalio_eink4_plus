#include "WebImageActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <Logging.h>
#include <esp_heap_caps.h>

#include "MappedInputManager.h"
#include "fontIds.h"

WebImageActivity::WebImageActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string imageUrl,
                                   std::string alt)
    : Activity("WebImage", renderer, mappedInput), imageUrl(std::move(imageUrl)), alt(std::move(alt)) {}

void WebImageActivity::onEnter() {
  Activity::onEnter();
  state = State::LOADING;
  loadStarted = false;
  cancelled = false;
  requestUpdate();
}

void WebImageActivity::onExit() { Activity::onExit(); }

int WebImageActivity::captionHeight() const { return renderer.getLineHeight(UI_10_FONT_ID) + 12; }

// Blocking: fetch + decode can take a few seconds to a minute. Back is polled while the network waits.
void WebImageActivity::load() {
  unsigned long lastPoll = 0;
  const auto shouldAbort = [this, &lastPoll]() {
    const unsigned long now = millis();
    if (!cancelled && now - lastPoll >= 50) {
      lastPoll = now;
      mappedInput.update(true);
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) cancelled = true;
    }
    return cancelled;
  };

  const int boxW = renderer.getScreenWidth();
  const int boxH = renderer.getScreenHeight() - captionHeight();
  LOG_INF("WIMG", "open %s, box %dx%d, internal free %u", imageUrl.c_str(), boxW, boxH,
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  const bool ok = WebImage::prepare(imageUrl, boxW, boxH, image, shouldAbort);
  if (cancelled) {
    finish();
    return;
  }
  if (ok) {
    state = State::SHOWING;
  } else {
    state = State::FAILED;
    errorText = image.error.empty() ? "image failed" : image.error;
    LOG_ERR("WIMG", "failed: %s", errorText.c_str());
  }
  requestUpdate();
}

void WebImageActivity::loop() {
  if (state == State::LOADING) {
    if (!loadStarted) {
      loadStarted = true;
      requestUpdateAndWait();  // paint "Loading image" first: load() blocks this task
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
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2 - 20, "Loading image...");
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2 + 10, "(Back = cancel)");
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }

  if (state == State::FAILED) {
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2 - 20, "Image not shown");
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2 + 10, errorText.c_str());
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight - captionHeight(), "Tap or Back to close");
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    return;
  }

  const int boxH = pageHeight - captionHeight();
  WebImage::DrawInfo info;
  // Same call chain as the cover / BMP viewer: Bitmap + GfxRenderer::drawBitmap.
  if (!WebImage::draw(renderer, image.path, 0, 0, pageWidth, boxH, &info)) {
    renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2, "Cannot draw image");
  } else {
    // Vertically centered in the box would waste the top on tall pages; keep the picture at the top.
    if (!alt.empty()) {
      const std::string line = renderer.truncatedText(UI_10_FONT_ID, alt.c_str(), pageWidth - 24);
      renderer.drawCenteredText(UI_10_FONT_ID, pageHeight - captionHeight() + 4, line.c_str());
    }
  }
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
}
