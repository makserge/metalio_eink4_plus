#pragma once
// inkbrowser fork: "Stream" mode. The home proxy renders a page in a 684x1216 headless browser; this activity
// shows its frames and sends taps / scrolls / typed text back.
//
// Pairing: SD file /.crosspoint/web-proxy.txt (line 1 host:port, line 2 token), read here by a private parser.
// Controls:
//   tap                      -> click at that point (except the top-right corner zone, see below)
//   swipe up / down          -> scroll the page down / up by 85 % of the page height
//   side page keys           -> the same scroll (PageForward / Down = down, PageBack / Up = up)
//   touch hold (long press)  -> keyboard, the typed text goes to the focused field (tap the field first)
//   Confirm key              -> the same keyboard
//   Confirm long press (0.8 s) OR tap in the top-right corner zone (120x120 px) -> full refresh
//   Back                     -> close the session and leave
// While the page changes, 1-bit frames (mode=fast) are polled every ~400 ms; when the proxy reports the page idle
// (X-Settle: 1) one 16-gray frame (mode=settle) is fetched and shown with the 16-level display path.
#include <HalMemory.h>
#include <SecureHttpClient.h>

#include <cstdint>
#include <string>

#include "activities/Activity.h"

class StreamBrowserActivity final : public Activity {
 public:
  // url empty = pre-authenticated Home Assistant dashboard (GET /ha-dashboard).
  StreamBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string url = std::string());

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return true; }
  bool skipLoopDelay() override { return false; }
  // The frames are drawn 1-bit; the 16-gray settle frame goes out through its own path.
  bool wantsGrayFrame() const override { return false; }

 private:
  enum class State { CONNECTING, STREAMING, FAILED };

  struct Reply {
    int status = 0;  // 0 = no answer; -1 mapped to 0
    std::string frame, dirty, settle;
    std::string body;  // JSON answers (capped)
  };

  bool loadPairing();
  bool http(const char* method, const std::string& path, const std::string* json, bool toFile, Reply& reply,
            uint32_t timeoutMs);
  bool pollAbort();
  void connect();
  void pollFrame(bool settle);
  bool decodeFrameFile(bool settle);
  void sendInput(const std::string& json);
  void sendScroll(int x, int y, int dy);
  void openKeyboard();
  void closeSession();
  void fail(const std::string& text);
  void requestFullRefresh();

  bool allocFrame();
  void freeFrame();

  void drawStatus(const char* l1, const char* l2);
  void renderFrame();
  bool renderGray();

  std::string startUrl;
  State state = State::CONNECTING;
  std::string errorText;
  bool connectStarted = false;
  bool cancelled = false;
  bool closing = false;      // closeSession(): do not abort on Back
  std::string pendingText;   // typed text waiting to be sent from loop()
  unsigned long lastAbortPoll = 0;

  // pairing
  std::string host;   // host:port
  std::string token;  // never logged
  std::string session;

  // polling
  uint32_t sinceFrame = 0;
  uint32_t settledFrame = 0xFFFFFFFFu;
  bool settleOffered = false;  // proxy said X-Settle: 1 for the current page
  unsigned long nextPollAt = 0;
  unsigned long lastChangeAt = 0;
  int failedPolls = 0;
  freeink::SecureHttpClient httpClient;  // plain http to the proxy, connection kept between polls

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
  bool fullRefreshNext = false;
  int dirtyX = 0, dirtyY = 0, dirtyW = 0, dirtyH = 0;
  int lastDx = 0, lastDy = 0, lastDw = 0, lastDh = 0;  // dirty box of the frame being decoded

  static constexpr int kFrameW = 684;
  static constexpr int kFrameH = 1216;
};
