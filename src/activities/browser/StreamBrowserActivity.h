#pragma once
// inkbrowser fork: "full page" view. A helper (WebProxy.h) renders a page in a real browser; this activity shows its
// frames and sends taps / scrolls / typed text back.
//
// The page takes the panel rows 0..kPageH-1, the bar "Close | Type | Refresh" the rows below. The helper is asked for a
// page of that height; a helper that always renders 1216 rows has its lowest rows hidden behind the bar.
// Controls:
//   tap                      -> click at that point
//   swipe up / down          -> scroll the page down / up by 80 % of the page height
//   side page keys           -> the same scroll (PageForward / Down = down, PageBack / Up = up)
//   touch hold, Confirm key  -> keyboard like "Type"; the text goes to the focused field (tap the field first)
//   Confirm long press       -> full refresh like "Refresh"
//   Back                     -> close the session and leave
// While the page changes, 1-bit frames (mode=fast) are polled every ~400 ms; when the helper reports the page idle
// (X-Settle: 1) one 16-gray frame (mode=settle) is fetched and shown with the 16-level display path.
#include <HalMemory.h>
#include <SecureHttpClient.h>

#include <atomic>
#include <cstdint>
#include <string>

#include "BrowserUi.h"
#include "activities/Activity.h"

class StreamBrowserActivity final : public Activity {
 public:
  // url: the page to show, through the selected helper (else the other one). Empty = the Home Assistant dashboard.
  StreamBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string url = std::string());

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return true; }
  bool skipLoopDelay() override { return false; }
  bool handleHomeGesture() override;
  // The frames are drawn 1-bit; the 16-gray settle frame goes out through its own path.
  bool wantsGrayFrame() const override { return false; }

 private:
  enum class State { CONNECTING, STREAMING, FAILED };
  enum class FailButton : uint8_t { Retry, Wifi, SetUpHelper, GoBack };

  struct Reply {
    int status = 0;  // 0 = no answer; -1 mapped to 0
    std::string frame, dirty, settle;
    std::string body;  // JSON answers (capped)
  };

  bool http(const char* method, const std::string& path, const std::string* json, bool toFile, Reply& reply,
            uint32_t timeoutMs, int connectTries = 2);
  bool pollAbort();
  int barButtonAt(int x, int y) const;
  void connect();
  void pollFrame(bool settle);
  bool decodeFrameFile(bool settle);
  void sendInput(const std::string& json);
  void sendScroll(int x, int y, int dy);
  void openKeyboard();
  void closeSession();
  void leave();  // closes the session and this screen
  void fail(const char* text, const std::string& detail = std::string(), FailButton button = FailButton::Retry);
  void failAnswer(const Reply& r);  // the helper answered with an error status
  // "Set up helper" from a web page; the dashboard was opened from that screen, so there it is "Go back".
  FailButton helperButton() const { return startUrl.empty() ? FailButton::GoBack : FailButton::SetUpHelper; }
  void pressFailButton();
  void reconnect();
  void requestFullRefresh();

  bool allocFrame();
  void freeFrame();

  void drawStatus(const char* bold, const char* detail, const char* button);
  void drawBar() const;
  void renderFrame();
  bool renderGray();

  std::string startUrl;
  State state = State::CONNECTING;
  std::string errorText;
  FailButton failButton = FailButton::Retry;
  bool connectStarted = false;
  bool cancelled = false;
  bool goHomeAfter = false;  // cancelled by the home gesture
  bool closing = false;      // closeSession(): do not abort on Back
  Rect statusButton;         // button of the status screens, set by the render task
  std::atomic<bool> pageShown{false};  // a frame is on the glass; before that only the status button acts
  // Touches that arrived while a frame was fetched
  bool queueTouches = false;
  bool tapQueued = false;
  int tapX = 0, tapY = 0;
  MappedInputManager::SwipeDir queuedSwipe = MappedInputManager::SwipeDir::None;
  std::string pendingText;   // typed text waiting to be sent from loop()
  unsigned long lastAbortPoll = 0;

  // the helper, from ProxyClient::acquire()
  std::string baseUrl;  // http://host:port
  std::string token;    // never logged
  std::string session;

  // polling
  uint32_t sinceFrame = 0;
  uint32_t settledFrame = 0xFFFFFFFFu;
  bool settleOffered = false;  // helper said X-Settle: 1 for the current page
  unsigned long nextPollAt = 0;
  unsigned long lastChangeAt = 0;
  int failedPolls = 0;
  freeink::SecureHttpClient httpClient;  // plain http to the helper, connection kept between polls

  // frame store: 4 bpp logical pixels, 0 = white .. 15 = black, left pixel in the high nibble
  HalMemory::PsramBuffer frameBuf;
  int frameW = 0;
  int frameH = 0;
  size_t frameStride = 0;

  // hand-over from loop() to render() (guarded by RenderLock)
  bool haveFrame = false;
  bool frameFresh = false;  // a decoded frame waits to be painted
  bool grayFresh = false;   // ... and it is a 16-gray settle frame
  bool fbValid = false;     // the renderer's framebuffer still holds the last painted fast frame
  uint32_t paintedVisit = 0;  // screen visit of the last draw: another screen may have used the framebuffer since
  bool fullRefreshNext = false;
  int dirtyX = 0, dirtyY = 0, dirtyW = 0, dirtyH = 0;
  int lastDx = 0, lastDy = 0, lastDw = 0, lastDh = 0;  // dirty box of the frame being decoded

  static constexpr int kFrameW = 684;
  static constexpr int kFrameH = 1216;
  static constexpr int kBarH = 88;
  static constexpr int kPageH = kFrameH - kBarH;  // rows of the page that are shown
};
