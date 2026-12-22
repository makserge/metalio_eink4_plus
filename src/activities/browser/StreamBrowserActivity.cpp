#include "StreamBrowserActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <PNGdec.h>
#ifdef local
#undef local  // zlib's zutil.h (via PNGdec) defines `local`; FreeInkUI headers use it as an identifier
#endif
#include <FreeInkUIIcon.h>
#include <SecureHttpClient.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <variant>

#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "ProxyClient.h"
#include "ProxyPairActivity.h"
#include "WebProxy.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/HeaderBackTapTarget.h"
#include "components/UiAppHelpers.h"
#include "components/icons/headerIcons.h"
#include "fontIds.h"

namespace {
constexpr const char* kFramePath = "/.crosspoint/stream-frame.png";
constexpr int kScrollPercent = 80;     // of the page height (device px; the helper divides by its zoom)
constexpr unsigned long kFastPollMs = 400;
constexpr unsigned long kIdlePollMs = 1500;
constexpr unsigned long kBusyWindowMs = 3000;  // after the last change keep polling fast this long
constexpr unsigned long kFullRefreshHoldMs = 800;

void wipe(std::string& s) {
  for (size_t i = 0; i < s.size(); i++) s[i] = 0;
  s.clear();
}

std::string jsonEscape(const std::string& in) {
  std::string out;
  out.reserve(in.size() + 8);
  for (const char ch : in) {
    const unsigned char c = static_cast<unsigned char>(ch);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += ch;  // UTF-8 bytes pass through
        }
    }
  }
  return out;
}

// First string value of "key" in a small JSON object ("" when absent).
std::string jsonString(const std::string& body, const char* key) {
  const std::string pat = std::string("\"") + key + "\"";
  size_t k = body.find(pat);
  if (k == std::string::npos) return std::string();
  k += pat.size();
  while (k < body.size() && (body[k] == ' ' || body[k] == ':' || body[k] == '\t')) k++;
  if (k >= body.size() || body[k] != '"') return std::string();
  k++;
  std::string out;
  while (k < body.size() && body[k] != '"') {
    if (body[k] == '\\' && k + 1 < body.size()) {
      k++;
      switch (body[k]) {
        case 'n':
          out += ' ';
          break;
        case 't':
          out += ' ';
          break;
        default:
          out += body[k];
      }
    } else {
      out += body[k];
    }
    k++;
  }
  return out;
}

bool jsonTrue(const std::string& body, const char* key) {
  const std::string pat = std::string("\"") + key + "\"";
  size_t k = body.find(pat);
  if (k == std::string::npos) return false;
  k += pat.size();
  while (k < body.size() && (body[k] == ' ' || body[k] == ':')) k++;
  return body.compare(k, 4, "true") == 0;
}

// ---- PNG decoding (PNGdec, file callbacks as in PngToFramebufferConverter) ----
void* pngOpenCb(const char* filename, int32_t* size) {
  HalFile* f = new (std::nothrow) HalFile();
  if (!f) return nullptr;
  if (!Storage.openFileForRead("STR", std::string(filename), *f)) {
    delete f;
    return nullptr;
  }
  *size = f->size();
  return f;
}

void pngCloseCb(void* handle) {
  HalFile* f = reinterpret_cast<HalFile*>(handle);
  if (f) {
    f->close();
    delete f;
  }
}

int32_t pngReadCb(PNGFILE* pFile, uint8_t* pBuf, int32_t len) {
  HalFile* f = reinterpret_cast<HalFile*>(pFile->fHandle);
  if (!f) return 0;
  return f->read(pBuf, len);
}

int32_t pngSeekCb(PNGFILE* pFile, int32_t pos) {
  HalFile* f = reinterpret_cast<HalFile*>(pFile->fHandle);
  if (!f) return -1;
  return f->seek(pos);
}

struct DecodeCtx {
  uint8_t* buf;
  size_t stride;
  int w;
  int h;
  bool settle;
};

// One sample of a packed row, scaled to 0..255.
inline int sampleAt(const uint8_t* p, int idx, int bpp) {
  if (bpp == 8) return p[idx];
  if (bpp == 16) return p[idx * 2];
  const int perByte = 8 / bpp;
  const int maxv = (1 << bpp) - 1;
  const int v = (p[idx / perByte] >> (8 - bpp - (idx % perByte) * bpp)) & maxv;
  return v * 255 / maxv;
}

inline int rawIndexAt(const uint8_t* p, int idx, int bpp) {
  if (bpp == 8) return p[idx];
  const int perByte = 8 / bpp;
  return (p[idx / perByte] >> (8 - bpp - (idx % perByte) * bpp)) & ((1 << bpp) - 1);
}

inline int paletteGray(const uint8_t* pal, int idx) {
  const uint8_t* rgb = pal + idx * 3;
  return (rgb[0] * 77 + rgb[1] * 150 + rgb[2] * 29) >> 8;
}

// Converts one PNG row to 4-bit ink levels (0 white .. 15 black) in the frame store.
int streamDrawCb(PNGDRAW* d) {
  auto* c = static_cast<DecodeCtx*>(d->pUser);
  if (!c || !c->buf || d->y < 0 || d->y >= c->h) return 1;
  const int w = d->iWidth < c->w ? d->iWidth : c->w;
  const int bpp = d->iBpp > 0 ? d->iBpp : 8;
  const uint8_t* p = d->pPixels;
  uint8_t* row = c->buf + static_cast<size_t>(d->y) * c->stride;
  const int step = bpp == 16 ? 2 : 1;
  const bool settle = c->settle;
  const int type = d->iPixelType;
  const bool anyType = type == PNG_PIXEL_GRAYSCALE || type == PNG_PIXEL_INDEXED || type == PNG_PIXEL_TRUECOLOR ||
                       type == PNG_PIXEL_TRUECOLOR_ALPHA || type == PNG_PIXEL_GRAY_ALPHA;
  // The pixel type is fixed for the whole row: one loop per type, the gray value of pixel x comes from GRAY_AT.
#define STREAM_STORE(g_expr)                                                                                  \
  for (int x = 0; x < w; x++) {                                                                               \
    const int g = (g_expr);                                                                                   \
    const int lvl = settle ? ((255 - g) * 15 + 127) / 255 : (g < 128 ? 15 : 0);                               \
    uint8_t& b = row[x >> 1];                                                                                 \
    b = (x & 1) ? static_cast<uint8_t>((b & 0xF0) | lvl) : static_cast<uint8_t>((b & 0x0F) | (lvl << 4));    \
  }
  switch (anyType ? type : -1) {
    case PNG_PIXEL_GRAYSCALE:
      STREAM_STORE(sampleAt(p, x, bpp))
      break;
    case PNG_PIXEL_INDEXED:
      if (d->pPalette) {
        const uint8_t* pal = d->pPalette;
        STREAM_STORE(paletteGray(pal, rawIndexAt(p, x, bpp)))
      } else {
        const int maxIdx = (1 << (bpp > 8 ? 8 : bpp)) - 1;
        STREAM_STORE(rawIndexAt(p, x, bpp) * 255 / maxIdx)
      }
      break;
    case PNG_PIXEL_TRUECOLOR:
      STREAM_STORE((p[x * 3 * step] * 77 + p[x * 3 * step + step] * 150 + p[x * 3 * step + 2 * step] * 29) >> 8)
      break;
    case PNG_PIXEL_TRUECOLOR_ALPHA:
      STREAM_STORE((p[x * 4 * step] * 77 + p[x * 4 * step + step] * 150 + p[x * 4 * step + 2 * step] * 29) >> 8)
      break;
    case PNG_PIXEL_GRAY_ALPHA:
      STREAM_STORE(p[x * 2 * step])
      break;
    default:
      STREAM_STORE(255)
      break;
  }
#undef STREAM_STORE
  return 1;
}

// Same mapping as GfxRenderer's private rotateCoordinates().
inline void toPanel(const GfxRenderer::Orientation o, const int x, const int y, int& px, int& py, const int pw,
                    const int ph) {
  switch (o) {
    case GfxRenderer::Portrait:
      px = y;
      py = ph - 1 - x;
      break;
    case GfxRenderer::LandscapeClockwise:
      px = pw - 1 - x;
      py = ph - 1 - y;
      break;
    case GfxRenderer::PortraitInverted:
      px = pw - 1 - y;
      py = x;
      break;
    case GfxRenderer::LandscapeCounterClockwise:
    default:
      px = x;
      py = y;
      break;
  }
}

// What the screen says for an answer of the helper (0 = no answer).
const char* userText(const int status) {
  switch (status) {
    case 0:
      return "Your helper is not answering.";
    case 401:
      return "Your helper must be connected again.";
    case 400:
    case 403:
      return "Your helper cannot open this page.";
    case 404:
      return "The page was closed. Open it again.";
    case 502:
    case 504:
      return "The site did not answer.";
    case 503:
      return "Your helper is not ready for this page.";
    default:
      return "Your helper had a problem.";
  }
}

// Error text of a JSON answer, for the log only.
std::string logText(const int status, const std::string& body) {
  std::string msg = jsonString(body, "error");
  if (msg.empty()) msg = jsonString(body, "message");
  return "HTTP " + std::to_string(status) + " " + msg.substr(0, 120);
}
}  // namespace

StreamBrowserActivity::StreamBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string url)
    : Activity("StreamBrowser", renderer, mappedInput), startUrl(std::move(url)) {}

void StreamBrowserActivity::onEnter() {
  Activity::onEnter();
  state = State::CONNECTING;
  connectStarted = false;
  cancelled = false;
  closing = false;
  goHomeAfter = false;
  pageShown = false;
  tapQueued = false;
  queuedSwipe = MappedInputManager::SwipeDir::None;
  errorText.clear();
  requestUpdate();
}

// The home gesture ends the session here, before the ActivityManager takes the RenderLock for onExit().
bool StreamBrowserActivity::handleHomeGesture() {
  closeSession();
  return false;
}

void StreamBrowserActivity::leave() {
  closeSession();
  if (goHomeAfter) {
    onGoHome();
  } else {
    finish();
  }
}

void StreamBrowserActivity::onExit() {
  closeSession();
  freeFrame();
  Storage.remove(kFramePath);
  wipe(token);
  wipe(pendingText);
  Activity::onExit();
}

bool StreamBrowserActivity::allocFrame() {
  if (frameBuf) return true;
  frameW = kFrameW;
  frameH = kPageH;
  frameStride = static_cast<size_t>((frameW + 1) / 2);
  const size_t bytes = frameStride * static_cast<size_t>(frameH);
  frameBuf = HalMemory::allocatePsram(bytes);
  if (!frameBuf) {
    LOG_ERR("STR", "OOM: frame store %u bytes", static_cast<unsigned>(bytes));
    return false;
  }
  memset(frameBuf.get(), 0, bytes);
  haveFrame = false;
  frameFresh = false;
  grayFresh = false;
  fbValid = false;
  return true;
}

// Only called from onExit(), where the ActivityManager already holds the RenderLock (taking it again deadlocks).
void StreamBrowserActivity::freeFrame() {
  frameBuf.reset();
  haveFrame = false;
  frameFresh = false;
  grayFresh = false;
  fbValid = false;
}

// Bar button under a tap in logical units: 0 Close, 1 Type, 2 Refresh, -1 = the page.
int StreamBrowserActivity::barButtonAt(const int x, const int y) const {
  const float us = renderer.uiScale();
  if (lroundf(static_cast<float>(y) * us) < kPageH) return -1;
  return std::clamp(static_cast<int>(static_cast<float>(x) * us) * 3 / kFrameW, 0, 2);
}

// Runs while a request blocks this task. Reads the touch: Cancel / Close / Back stop the request; other touches on the
// page are kept for loop() while a frame is fetched, but not while an earlier touch is still being sent.
bool StreamBrowserActivity::pollAbort() {
  if (closing) return false;
  const unsigned long now = millis();
  if (!cancelled && now - lastAbortPoll >= 50) {
    lastAbortPoll = now;
    mappedInput.update(true);
    int x = 0, y = 0;
    if (mappedInput.wasHomeGesture()) {
      goHomeAfter = cancelled = true;
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      cancelled = true;
    } else if (mappedInput.wasScreenTapped(x, y)) {
      const bool shown = pageShown.load();
      if (shown ? barButtonAt(x, y) == 0 : BrowserUi::hitButton(statusButton, x, y)) {
        haptic_feedback::touchAction();
        cancelled = true;
      } else if (shown && queueTouches) {
        tapQueued = true;
        tapX = x;
        tapY = y;
      }
    } else if (pageShown.load() && queueTouches && !mappedInput.wasLightPanelGesture()) {
      const auto swipe = mappedInput.wasSwipe();
      if (swipe != MappedInputManager::SwipeDir::None) queuedSwipe = swipe;
    }
  }
  return cancelled;
}

// One request to the helper (plain http). toFile: a 200 body goes to the temp PNG on SD, else the body (max 4 KB) to
// reply.body. Returns true when the helper answered (reply.status > 0).
// Only a frame (toFile) is asked for twice. Everything else acts on the page, so it is sent once: on a fresh
// connection opened by connect(), because the client repeats a request that fails on a reused one.
bool StreamBrowserActivity::http(const char* method, const std::string& path, const std::string* json,
                                 const bool toFile, Reply& reply, const uint32_t timeoutMs, const int connectTries) {
  const uint32_t t0 = millis();
  freeink::SecureHttpClient& client = httpClient;  // kept across polls: the connection is reused
  bool writeFailed = false;
  int st = 0;
  reply = Reply();
  if (!toFile) client.end();
  for (int attempt = 0; attempt < (toFile ? 2 : 1); attempt++) {
    reply = Reply();
    writeFailed = false;
    if (!client.begin(baseUrl + path)) return false;
    client.setReuse(true);
    client.setTimeout(ProxyClient::kConnectTimeoutMs);
    bool connected = false;
    for (int i = 0; i < connectTries && !connected && !pollAbort(); i++) connected = client.connect();
    if (cancelled && !closing) break;
    if (!connected) continue;
    client.setTimeout(timeoutMs);
    if (!token.empty()) client.addHeader("X-Token", token);
    if (json) client.addHeader("Content-Type", "application/json");

    HalFile file;
    if (toFile) {
      Storage.mkdir("/.crosspoint");
      Storage.remove(kFramePath);
      if (!Storage.openFileForWrite("STR", kFramePath, file)) {
        LOG_ERR("STR", "cannot open temp frame file");
        return false;
      }
    }
    const uint8_t* payload = json ? reinterpret_cast<const uint8_t*>(json->data()) : nullptr;
    const size_t payloadLen = json ? json->size() : 0;
    st = client.sendRequest(
        method, payload, payloadLen,
        [&](const uint8_t* data, size_t len) {
          if (toFile && client.getStatus() == 200) {
            if (file.write(data, len) != len) {
              writeFailed = true;
              return false;
            }
            return true;
          }
          if (reply.body.size() + len <= 4096) reply.body.append(reinterpret_cast<const char*>(data), len);
          return true;
        },
        [this]() { return pollAbort(); });
    if (toFile) file.close();
    if (st > 0 || cancelled || writeFailed) break;
    client.end();
  }
  LOG_INF("STR", "http %lu ms", static_cast<unsigned long>(millis() - t0));
  reply.status = st > 0 ? st : 0;
  if (reply.status > 0) {
    reply.frame = client.getHeader("x-frame");
    reply.dirty = client.getHeader("x-dirty");
    reply.settle = client.getHeader("x-settle");
  }
  return reply.status > 0 && !writeFailed;
}

// text is shown on the screen, detail goes to the log.
void StreamBrowserActivity::fail(const char* text, const std::string& detail, const FailButton button) {
  LOG_ERR("STR", "failed: %s (%s)", text, detail.c_str());
  {
    RenderLock lock;
    errorText = text;
    failButton = button;
    state = State::FAILED;
  }
  pageShown = false;
  requestUpdate();
}

void StreamBrowserActivity::failAnswer(const Reply& r) {
  if (r.status == 401) ProxyClient::noteAuthFailed();
  fail(userText(r.status), logText(r.status, r.body), r.status == 401 ? helperButton() : FailButton::Retry);
}

void StreamBrowserActivity::reconnect() {
  closeSession();
  ProxyClient::reset();  // ask a helper that was down again
  {
    RenderLock lock;
    haveFrame = frameFresh = grayFresh = false;
    state = State::CONNECTING;
  }
  connectStarted = false;
  cancelled = false;
  requestUpdate();
}

void StreamBrowserActivity::pressFailButton() {
  std::unique_ptr<Activity> child;
  switch (failButton) {
    case FailButton::Retry:
      reconnect();
      return;
    case FailButton::GoBack:
      leave();
      return;
    case FailButton::Wifi:
      child = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
      break;
    case FailButton::SetUpHelper:
      child = makeUniqueNoThrow<ProxyPairActivity>(renderer, mappedInput);
      break;
  }
  if (!child) {
    fail("The reader is low on memory.", "child screen");
    return;
  }
  // Cancelled Wi-Fi: the error screen again (drawn by the activity manager). The helper screen always ends "cancelled".
  startActivityForResult(std::move(child), [this](const ActivityResult&) {
    if (WiFi.status() == WL_CONNECTED) reconnect();
  });
}

void StreamBrowserActivity::connect() {
  if (WiFi.status() != WL_CONNECTED) {
    fail("Wi-Fi is not connected.", std::string(), FailButton::Wifi);
    return;
  }
  const bool dashboard = startUrl.empty();
  const int helper = dashboard ? WebProxy::helperIndexOf("ha") : -1;
  if (dashboard && helper < 0) {
    fail("Home Assistant is not connected.", std::string(), FailButton::GoBack);
    return;
  }
  // Checks that the stored helper answers before its code is sent.
  std::string error;
  const ProxyClient::Status ready = ProxyClient::acquire(helper, [this] { return pollAbort(); }, error);
  if (cancelled) {
    leave();
    return;
  }
  if (ready != ProxyClient::Status::Ok) {
    if (ready == ProxyClient::Status::NotPaired)
      fail("No helper is connected.", error, helperButton());
    else if (ready == ProxyClient::Status::Mismatch)  // another device has its address now
      fail(userText(401), error, helperButton());
    else
      fail(userText(0), error);
    return;
  }
  baseUrl = WebProxy::baseUrl();
  wipe(token);
  token = WebProxy::token();

  Reply r;
  bool ok;
  if (dashboard) {
    ok = http("GET", "/ha-dashboard?h=" + std::to_string(kPageH), nullptr, false, r, 35000);
  } else {
    std::string json = "{\"url\":\"" + jsonEscape(startUrl) + "\",\"w\":" + std::to_string(kFrameW) +
                       ",\"h\":" + std::to_string(kPageH) + "}";
    ok = http("POST", "/stream/open", &json, false, r, 35000);
  }
  if (cancelled) {
    leave();
    return;
  }
  if (!ok || r.status < 200 || r.status >= 300) {
    failAnswer(r);
    return;
  }
  session = jsonString(r.body, "session");
  if (session.empty()) {
    fail(userText(500), "no session in the answer");
    return;
  }
  if (!allocFrame()) {
    closeSession();
    fail("The reader is low on memory.");
    return;
  }
  sinceFrame = 0;
  settledFrame = 0xFFFFFFFFu;
  settleOffered = false;
  failedPolls = 0;
  nextPollAt = 0;
  lastChangeAt = millis();
  state = State::STREAMING;
  LOG_INF("STR", "session open");
  requestUpdate();
}

void StreamBrowserActivity::closeSession() {
  if (session.empty() || baseUrl.empty()) {
    session.clear();
    return;
  }
  closing = true;
  Reply r;
  std::string json = "{\"session\":\"" + jsonEscape(session) + "\"}";
  http("POST", "/stream/close", &json, false, r, 1500, 1);  // best effort; the helper also ends idle sessions
  closing = false;
  session.clear();
}

bool StreamBrowserActivity::decodeFrameFile(const bool settle) {
  if (!frameBuf) return false;
  std::unique_ptr<PNG> png(new (std::nothrow) PNG());
  if (!png) {
    LOG_ERR("STR", "OOM: PNG decoder");
    return false;
  }
  int rc = png->open(kFramePath, pngOpenCb, pngCloseCb, pngReadCb, pngSeekCb, streamDrawCb);
  if (rc != PNG_SUCCESS) {
    LOG_ERR("STR", "PNG open failed: %d", rc);
    return false;
  }
  if (png->getWidth() != frameW || png->getHeight() > kFrameH) {  // rows below the bar are dropped
    LOG_ERR("STR", "unexpected frame size %dx%d", png->getWidth(), png->getHeight());
    png->close();
    return false;
  }
  DecodeCtx ctx{frameBuf.get(), frameStride, frameW, frameH, settle};
  bool ok;
  {
    RenderLock lock;  // render() reads the frame store
    rc = png->decode(&ctx, 0);
    ok = rc == PNG_SUCCESS;
  }
  png->close();
  if (!ok) LOG_ERR("STR", "PNG decode failed: %d", rc);
  return ok;
}

void StreamBrowserActivity::pollFrame(const bool settle) {
  std::string path = "/stream/frame?session=" + WebProxy::urlEncode(session) + "&since=" +
                     std::to_string(settle ? 0u : static_cast<unsigned>(sinceFrame)) +
                     (settle ? "&mode=settle" : "&mode=fast");
  Reply r;
  queueTouches = true;
  const bool ok = http("GET", path, nullptr, true, r, settle ? 20000 : 10000);
  queueTouches = false;
  if (cancelled) return;
  const unsigned long now = millis();
  if (!ok) {
    if (r.status == 0 || r.status == 200) {  // no answer (or SD write failed)
      if (++failedPolls >= 4) fail(userText(0), "no frame");
      if (settle) settledFrame = sinceFrame;  // do not hammer
      return;
    }
    failAnswer(r);
    return;
  }
  failedPolls = 0;
  if (r.status == 304) {
    if (r.settle == "1") settleOffered = true;
    return;
  }
  if (r.status != 200) {
    failAnswer(r);
    return;
  }

  const unsigned long frameNo = strtoul(r.frame.c_str(), nullptr, 10);
  int dx = 0, dy = 0, dw = frameW, dh = frameH;
  bool haveDirty = false;
  if (!r.dirty.empty()) {
    int a, b, c, d;
    if (sscanf(r.dirty.c_str(), "%d,%d,%d,%d", &a, &b, &c, &d) == 4) {
      dx = a;
      dy = b;
      dw = c;
      dh = d;
      haveDirty = true;
    }
  }
  // A change below kPageH is behind the bar (a helper that ignores "h").
  const bool noChange = haveDirty && (dw <= 0 || dh <= 0 || dy >= frameH);
  const bool fullBox = settle || sinceFrame == 0 || !haveDirty;
  if (noChange && !settle) {
    // "No change, just ask for settle" (or an empty diff)
    if (frameNo) sinceFrame = static_cast<uint32_t>(frameNo);
    if (r.settle == "1") settleOffered = true;
    return;
  }

  const uint32_t decodeT0 = millis();
  const bool decoded = decodeFrameFile(settle);
  LOG_INF("STR", "decode %lu ms", static_cast<unsigned long>(millis() - decodeT0));
  if (!decoded) {
    if (settle) settledFrame = sinceFrame;
    if (++failedPolls >= 4) fail(userText(500), "frames cannot be decoded");
    return;
  }
  const uint32_t newFrame = frameNo ? static_cast<uint32_t>(frameNo) : sinceFrame;

  {
    RenderLock lock;
    int x0 = fullBox ? 0 : std::max(0, dx);
    int y0 = fullBox ? 0 : std::max(0, dy);
    int x1 = fullBox ? frameW : std::min(frameW, dx + dw);
    int y1 = fullBox ? frameH : std::min(frameH, dy + dh);
    if (frameFresh) {  // an earlier frame is not painted yet: paint the union
      x0 = std::min(x0, dirtyX);
      y0 = std::min(y0, dirtyY);
      x1 = std::max(x1, dirtyX + dirtyW);
      y1 = std::max(y1, dirtyY + dirtyH);
    }
    // A 1-bit frame that was never painted: the framebuffer misses its changes after the gray frame.
    if (settle && frameFresh && !grayFresh) fbValid = false;
    dirtyX = x0;
    dirtyY = y0;
    dirtyW = std::max(0, x1 - x0);
    dirtyH = std::max(0, y1 - y0);
    haveFrame = true;
    frameFresh = true;
    grayFresh = settle;
  }
  sinceFrame = newFrame;
  if (settle) {
    settledFrame = newFrame;
    settleOffered = false;
  } else {
    lastChangeAt = now;
    settleOffered = (r.settle == "1");
  }
  requestUpdate();
}

void StreamBrowserActivity::sendInput(const std::string& jsonIn) {
  std::string json = jsonIn;
  Reply r;
  // The helper answers after the page has reacted, which can take long on a slow page.
  http("POST", "/input", &json, false, r, 20000);
  wipe(json);
  if (cancelled) return;
  lastChangeAt = millis();
  settleOffered = false;
  if (r.status == 0) {  // maybe done, maybe not: look at the page, never send it again
    nextPollAt = 0;
    return;
  }
  if (r.status < 200 || r.status >= 300) {
    failAnswer(r);
    return;
  }
  // Whether or not the page says it changed, look soon (a click may start a slow load).
  nextPollAt = millis() + (jsonTrue(r.body, "changed") ? 200 : 500);
}

void StreamBrowserActivity::sendScroll(const int x, const int y, const int dy) {
  char buf[48];
  snprintf(buf, sizeof(buf), ",\"x\":%d,\"y\":%d,\"dy\":%d}", x, y, dy);
  sendInput("{\"session\":\"" + jsonEscape(session) + "\",\"type\":\"scroll\"" + buf);
}

void StreamBrowserActivity::requestFullRefresh() {
  {
    RenderLock lock;
    fullRefreshNext = true;
    fbValid = false;
  }
  sinceFrame = 0;  // the helper then sends the whole frame
  settledFrame = 0xFFFFFFFFu;
  nextPollAt = 0;
}

void StreamBrowserActivity::openKeyboard() {
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, "Type into the page", "",
                                                          static_cast<size_t>(200), InputType::Text);
  if (!keyboard) {
    LOG_ERR("STR", "OOM: keyboard");
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (!result.isCancelled) pendingText = std::get<KeyboardResult>(result.data).text;
    requestFullRefresh();  // the keyboard overwrote the screen
    requestUpdate();
  });
}

void StreamBrowserActivity::loop() {
  if (state == State::CONNECTING) {
    if (!connectStarted) {
      connectStarted = true;
      requestUpdateAndWait();  // paint "Connecting" first: connect() blocks this task
      connect();
    }
    return;
  }

  int x = 0, y = 0;
  if (state == State::FAILED) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      leave();
    } else if ((mappedInput.wasScreenTapped(x, y) && BrowserUi::hitButton(statusButton, x, y)) ||
               mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      haptic_feedback::touchAction();
      pressFailButton();
    }
    return;
  }

  // ---- STREAMING ----
  if (cancelled || mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    leave();
    return;
  }

  if (!pendingText.empty()) {
    std::string json = "{\"session\":\"" + jsonEscape(session) + "\",\"type\":\"text\",\"text\":\"" +
                       jsonEscape(pendingText) + "\"}";
    wipe(pendingText);
    sendInput(json);
    wipe(json);
    return;
  }

  bool tapped = mappedInput.wasScreenTapped(x, y);
  if (!tapped && tapQueued) {
    tapped = true;
    x = tapX;
    y = tapY;
  }
  tapQueued = false;
  if (!pageShown.load()) {  // still "Opening full page..."
    queuedSwipe = MappedInputManager::SwipeDir::None;
    if (tapped && BrowserUi::hitButton(statusButton, x, y)) {
      haptic_feedback::touchAction();
      leave();
      return;
    }
    tapped = false;
  }
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, kFullRefreshHoldMs)) {
    requestFullRefresh();
    return;
  }
  int hx = 0, hy = 0;
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
      (pageShown.load() && mappedInput.wasScreenLongPress(hx, hy) && barButtonAt(hx, hy) < 0)) {
    openKeyboard();
    return;
  }
  if (tapped) {
    const int button = barButtonAt(x, y);
    if (button >= 0) {
      haptic_feedback::touchAction();
      if (button == 0) {
        leave();
      } else if (button == 1) {
        openKeyboard();
      } else {
        requestFullRefresh();
      }
      return;
    }
    char buf[48];
    // Touch coordinates are logical (UI-scaled) units; the page is in panel pixels.
    const float us = renderer.uiScale();
    const int tx = static_cast<int>(lroundf(static_cast<float>(x) * us));
    const int ty = static_cast<int>(lroundf(static_cast<float>(y) * us));
    snprintf(buf, sizeof(buf), ",\"x\":%d,\"y\":%d}", std::clamp(tx, 0, kFrameW - 1), std::clamp(ty, 0, kPageH - 1));
    sendInput("{\"session\":\"" + jsonEscape(session) + "\",\"type\":\"tap\"" + buf);
    return;
  }
  const int dyPx = kPageH * kScrollPercent / 100;
  MappedInputManager::SwipeDir swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::None) swipe = queuedSwipe;
  queuedSwipe = MappedInputManager::SwipeDir::None;
  if (swipe == MappedInputManager::SwipeDir::Up) {  // finger moves up = the page moves up = scroll down
    sendScroll(kFrameW / 2, kPageH / 2, dyPx);
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    sendScroll(kFrameW / 2, kPageH / 2, -dyPx);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::PageForward) ||
      mappedInput.wasReleased(MappedInputManager::Button::Down) ||
      mappedInput.wasReleased(MappedInputManager::Button::NavNext) ||
      mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    sendScroll(kFrameW / 2, kPageH / 2, dyPx);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::PageBack) ||
      mappedInput.wasReleased(MappedInputManager::Button::Up) ||
      mappedInput.wasReleased(MappedInputManager::Button::NavPrevious) ||
      mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    sendScroll(kFrameW / 2, kPageH / 2, -dyPx);
    return;
  }

  // ---- polling ----
  const unsigned long now = millis();
  if (now < nextPollAt) return;
  if (settleOffered && settledFrame != sinceFrame) {
    pollFrame(true);  // the page has been idle: one 16-gray frame
  } else {
    pollFrame(false);
  }
  if (cancelled) {
    leave();
    return;
  }
  const unsigned long after = millis();
  nextPollAt = after + ((after - lastChangeAt < kBusyWindowMs) ? kFastPollMs : kIdlePollMs);
}

void StreamBrowserActivity::drawStatus(const char* bold, const char* detail, const char* button) {
  renderer.clearScreen();
  statusButton = BrowserUi::drawMessage(renderer, "Full page", bold, detail, button);
  fbValid = false;
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

// The button bar below the page, into the framebuffer (logical units; not inside a PhysicalScope).
void StreamBrowserActivity::drawBar() const {
  {
    const GfxRenderer::PhysicalScope physical(renderer);
    const int w = renderer.getScreenWidth();
    const int h = renderer.getScreenHeight();
    renderer.fillRect(0, kPageH, w, h - kPageH, false);
    renderer.fillRect(0, kPageH, w, 2, true);
    renderer.fillRect(kFrameW / 3 - 1, kPageH, 2, h - kPageH, true);
    renderer.fillRect(kFrameW * 2 / 3 - 1, kPageH, 2, h - kPageH, true);
  }
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);  // the case covers the lowest rows
  const int barTop = static_cast<int>(lroundf(kPageH / renderer.uiScale()));
  const int mid = barTop + (renderer.getScreenHeight() - bottom - barTop) / 2;
  const int cell = renderer.getScreenWidth() / 3;
  static const char* const kLabels[] = {"Close", "Type", "Refresh"};
  constexpr int ICON = 24, GAP = 4;
  for (int i = 0; i < 3; i++) {
    const int lead = i == 0 ? ICON + GAP : 0;
    const int w = lead + renderer.getTextWidth(UI_12_FONT_ID, kLabels[i], EpdFontFamily::BOLD);
    const int x = cell * i + (cell - w) / 2;
    if (lead) {
      auto target = makeUiTarget(renderer);
      target.bitmap(freeink::ui::Rect{static_cast<int16_t>(x), static_cast<int16_t>(mid - ICON / 2), ICON, ICON},
                    freeink::ui::bitmapFromIcon(icon_header_back_32), freeink::ui::BitmapMode::Contain);
    }
    renderer.drawText(UI_12_FONT_ID, x + lead, mid - renderer.getLineHeight(UI_12_FONT_ID) / 2, kLabels[i], true,
                      EpdFontFamily::BOLD);
  }
}

void StreamBrowserActivity::renderFrame() {
  if (!fbValid) drawBar();
  const GfxRenderer::PhysicalScope physical(renderer);  // the frame is panel pixels: no UI scaling
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  int x0 = 0, y0 = 0, x1 = std::min(frameW, sw), y1 = std::min(frameH, sh);
  if (fbValid && frameFresh) {
    x0 = std::max(0, dirtyX);
    y0 = std::max(0, dirtyY);
    x1 = std::min(x1, dirtyX + dirtyW);
    y1 = std::min(y1, dirtyY + dirtyH);
  }
  const uint32_t renderT0 = millis();
  const uint8_t* buf = frameBuf.get();
  for (int y = y0; y < y1; y++) {
    const uint8_t* row = buf + static_cast<size_t>(y) * frameStride;
    for (int x = x0; x < x1; x++) {
      const uint8_t b = row[x >> 1];
      const int lvl = (x & 1) ? (b & 0x0F) : (b >> 4);
      renderer.drawPixel(x, y, lvl >= 8);  // true = black ink
    }
  }
  LOG_INF("STR", "render %lu ms", static_cast<unsigned long>(millis() - renderT0));
  fbValid = true;
  frameFresh = false;
  renderer.displayBuffer(fullRefreshNext ? HalDisplay::FULL_REFRESH : HalDisplay::FAST_REFRESH);
  fullRefreshNext = false;
}

// 16-gray settle frame through the panel's 16-level path. False: not available (caller paints it as 1-bit).
bool StreamBrowserActivity::renderGray() {
#if CROSSPOINT_GRAY_UI
  if (!display.supportsGray16Image()) return false;
  drawBar();
  const GfxRenderer::PhysicalScope physical(renderer);  // panel pixels, not UI-scaled units
  const int pw = renderer.getDisplayWidth();
  const int ph = renderer.getDisplayHeight();
  if (pw <= 0 || ph <= 0 || (pw & 1)) return false;
  const size_t stride = static_cast<size_t>(pw / 2);
  HalMemory::PsramBuffer img = HalMemory::allocatePsram(stride * static_cast<size_t>(ph));
  if (!img) {
    LOG_ERR("STR", "OOM: gray image");
    return false;
  }
  memset(img.get(), 0, stride * static_cast<size_t>(ph));  // 0 = white
  const GfxRenderer::Orientation o = renderer.getOrientation();
  const int sw = std::min(frameW, renderer.getScreenWidth());
  const int sh = std::min(frameH, renderer.getScreenHeight());
  const uint8_t* buf = frameBuf.get();
  for (int y = 0; y < sh; y++) {
    const uint8_t* row = buf + static_cast<size_t>(y) * frameStride;
    for (int x = 0; x < sw; x++) {
      const uint8_t b = row[x >> 1];
      const int lvl = (x & 1) ? (b & 0x0F) : (b >> 4);
      if (!lvl) continue;
      int px = 0, py = 0;
      toPanel(o, x, y, px, py, pw, ph);
      if (px < 0 || px >= pw || py < 0 || py >= ph) continue;
      uint8_t& dst = img[static_cast<size_t>(py) * stride + (px >> 1)];
      const int shift = (px & 1) ? 0 : 4;
      dst = static_cast<uint8_t>((dst & ~(0x0F << shift)) | (lvl << shift));
    }
  }
  // The bar comes from the framebuffer (1 bit per pixel, 0 = black, panel rows).
  const uint8_t* fb = renderer.getFrameBuffer();
  for (int y = kPageH; y < renderer.getScreenHeight(); y++) {
    for (int x = 0; x < renderer.getScreenWidth(); x++) {
      int px = 0, py = 0;
      toPanel(o, x, y, px, py, pw, ph);
      if (px < 0 || px >= pw || py < 0 || py >= ph) continue;
      if (fb[static_cast<size_t>(py) * static_cast<size_t>((pw + 7) / 8) + (px >> 3)] & (0x80u >> (px & 7))) continue;
      img[static_cast<size_t>(py) * stride + (px >> 1)] |= static_cast<uint8_t>((px & 1) ? 0x0F : 0xF0);
    }
  }
  return display.displayGray16Image(img.get(), false);
#else
  return false;
#endif
}

void StreamBrowserActivity::render(RenderLock&&) {
  if (paintedVisit != activityManager.visit()) {  // e.g. the light panel was open: paint the page and the bar anew
    paintedVisit = activityManager.visit();
    fbValid = false;
  }
  if (state == State::FAILED) {
    drawStatus("Full page view stopped", errorText.c_str(),
               failButton == FailButton::Wifi          ? "Connect to Wi-Fi"
               : failButton == FailButton::SetUpHelper ? "Set up helper"
               : failButton == FailButton::GoBack      ? "Go back"
                                                       : "Try again");
    return;
  }
  if (state == State::CONNECTING || !haveFrame || !frameBuf) {
    drawStatus("Opening full page...", nullptr, "Cancel");
    return;
  }
  HeaderBackTapTarget::clear();  // the page has its own top left corner
  if (grayFresh && frameFresh) {
    grayFresh = false;
    if (renderGray()) {
      frameFresh = false;  // the framebuffer still holds the last 1-bit frame; fbValid stays as it was
      pageShown = true;
      return;
    }
    // no 16-level path: paint the whole settle frame as 1-bit
    fbValid = false;
    fullRefreshNext = true;
  }
  renderFrame();
  pageShown = true;
}
