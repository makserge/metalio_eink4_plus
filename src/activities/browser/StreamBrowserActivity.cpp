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

#include "MappedInputManager.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "fontIds.h"

namespace {
constexpr const char* kPairingPath = "/.crosspoint/web-proxy.txt";
constexpr const char* kFramePath = "/.crosspoint/stream-frame.png";
constexpr int kCornerZone = 120;       // top-right corner tap = full refresh
constexpr int kScrollPercent = 80;     // of the page height (device px; proxy divides by its zoom)
constexpr unsigned long kFastPollMs = 400;
constexpr unsigned long kIdlePollMs = 1500;
constexpr unsigned long kBusyWindowMs = 3000;  // after the last change keep polling fast this long
constexpr unsigned long kFullRefreshHoldMs = 800;

std::string trimStr(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && static_cast<unsigned char>(s[a]) <= 0x20) a++;
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) b--;
  return s.substr(a, b - a);
}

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

std::string pctEncode(const std::string& s) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (const char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
        c == '_' || c == '~') {
      out += ch;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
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

std::string describeFailure(const int status, const std::string& body) {
  std::string msg = jsonString(body, "error");
  if (msg.empty()) msg = jsonString(body, "message");
  if (msg.empty()) msg = jsonString(body, "detail");
  std::string head;
  if (status == 0) {
    head = "Proxy not reachable";
  } else if (status == 401 || status == 403) {
    head = "Proxy refused the token (HTTP " + std::to_string(status) + ")";
  } else if (status == 404) {
    head = "Session not found or ended";
  } else if (status == 502) {
    head = "Proxy could not load the page (HTTP 502)";
  } else {
    head = "Proxy error HTTP " + std::to_string(status);
  }
  if (!msg.empty()) head += ": " + msg;
  return head;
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
  errorText.clear();
  requestUpdate();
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
  frameH = kFrameH;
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

bool StreamBrowserActivity::loadPairing() {
  host.clear();
  wipe(token);
  std::string text;
  if (!Storage.exists(kPairingPath) || !Storage.readFileToString("STR", kPairingPath, 512, text)) return false;
  const size_t nl = text.find('\n');
  std::string addr = trimStr(text.substr(0, nl));
  if (nl != std::string::npos) {  // the token is line 2 only (empty in home-network mode); lines 3+ are name and type
    const size_t nl2 = text.find('\n', nl + 1);
    token = trimStr(text.substr(nl + 1, nl2 == std::string::npos ? std::string::npos : nl2 - nl - 1));
  }
  wipe(text);
  if (addr.rfind("http://", 0) == 0) addr.erase(0, 7);
  while (!addr.empty() && addr.back() == '/') addr.pop_back();
  if (addr.empty() || addr.find('/') != std::string::npos) return false;
  if (addr.find(':') == std::string::npos) addr += ":8099";
  host = addr;
  return true;
}

bool StreamBrowserActivity::pollAbort() {
  if (closing) return false;
  const unsigned long now = millis();
  if (!cancelled && now - lastAbortPoll >= 50) {
    lastAbortPoll = now;
    mappedInput.update(true);
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) cancelled = true;
  }
  return cancelled;
}

// One request to the proxy (plain http). toFile: a 200 body goes to the temp PNG on SD, else the body (max 4 KB) to
// reply.body. Returns true when the proxy answered (reply.status > 0).
bool StreamBrowserActivity::http(const char* method, const std::string& path, const std::string* json, const bool toFile,
                                 Reply& reply, const uint32_t timeoutMs) {
  const uint32_t t0 = millis();
  freeink::SecureHttpClient& client = httpClient;  // kept across polls: the proxy connection is reused
  bool writeFailed = false;
  int st = 0;
  for (int attempt = 0; attempt < 2; attempt++) {
    reply = Reply();
    writeFailed = false;
    if (!client.begin("http://" + host + path)) return false;
    client.setTimeout(timeoutMs);
    client.setReuse(true);
    if (!token.empty()) client.addHeader("X-Token", token);
    if (json) client.addHeader("Content-Type", "application/json");

    HalFile file;
    bool fileOpen = false;
    if (toFile) {
      Storage.mkdir("/.crosspoint");
      Storage.remove(kFramePath);
      if (!Storage.openFileForWrite("STR", kFramePath, file)) {
        LOG_ERR("STR", "cannot open temp frame file");
        return false;
      }
      fileOpen = true;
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
    if (fileOpen) file.close();
    if (st > 0 || cancelled || writeFailed) break;
    client.end();  // stale socket or no answer: retry once on a fresh connection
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

void StreamBrowserActivity::fail(const std::string& text) {
  LOG_ERR("STR", "failed: %s", text.c_str());
  errorText = text;
  state = State::FAILED;
  requestUpdate();
}

void StreamBrowserActivity::connect() {
  if (WiFi.status() != WL_CONNECTED) {
    fail("No Wi-Fi connection");
    return;
  }
  if (!loadPairing()) {
    fail("No proxy paired. Open Web browser > Links > Proxy.");
    return;
  }
  Reply r;
  bool ok;
  if (startUrl.empty()) {
    ok = http("GET", "/ha-dashboard", nullptr, false, r, 20000);
  } else {
    std::string json = "{\"url\":\"" + jsonEscape(startUrl) + "\",\"w\":" + std::to_string(kFrameW) +
                       ",\"h\":" + std::to_string(kFrameH) + "}";
    ok = http("POST", "/stream/open", &json, false, r, 30000);
  }
  if (cancelled) {
    finish();
    return;
  }
  if (!ok || r.status < 200 || r.status >= 300) {
    fail(describeFailure(r.status, r.body));
    return;
  }
  session = jsonString(r.body, "session");
  if (session.empty()) {
    fail("Proxy answer has no session");
    return;
  }
  if (!allocFrame()) {
    closeSession();
    fail("Out of memory (frame store)");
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
  if (session.empty() || host.empty()) {
    session.clear();
    return;
  }
  closing = true;
  Reply r;
  std::string json = "{\"session\":\"" + jsonEscape(session) + "\"}";
  http("POST", "/stream/close", &json, false, r, 1500);  // best effort; the proxy also expires idle sessions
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
  if (png->getWidth() != frameW || png->getHeight() > frameH) {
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
  std::string path = "/stream/frame?session=" + pctEncode(session) + "&since=" +
                     std::to_string(settle ? 0u : static_cast<unsigned>(sinceFrame)) +
                     (settle ? "&mode=settle" : "&mode=fast");
  Reply r;
  const bool ok = http("GET", path, nullptr, true, r, settle ? 20000 : 10000);
  if (cancelled) return;
  const unsigned long now = millis();
  if (!ok) {
    if (r.status == 0 || r.status == 200) {  // no answer (or SD write failed)
      if (++failedPolls >= 4) fail("Lost connection to the proxy");
      if (settle) settledFrame = sinceFrame;  // do not hammer
      return;
    }
    fail(describeFailure(r.status, r.body));
    return;
  }
  failedPolls = 0;
  if (r.status == 304) {
    if (r.settle == "1") settleOffered = true;
    return;
  }
  if (r.status != 200) {
    fail(describeFailure(r.status, r.body));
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
  const bool noChange = haveDirty && (dw <= 0 || dh <= 0);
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
    if (++failedPolls >= 4) fail("Could not decode frames from the proxy");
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
  const bool ok = http("POST", "/input", &json, false, r, 5000);
  wipe(json);
  if (cancelled) return;
  if (!ok) {
    if (r.status == 0) return;  // transient: the next frame poll will report a dead proxy
    fail(describeFailure(r.status, r.body));
    return;
  }
  if (r.status < 200 || r.status >= 300) {
    fail(describeFailure(r.status, r.body));
    return;
  }
  // Whether or not the page says it changed, look soon (a click may start a slow load).
  nextPollAt = millis() + (jsonTrue(r.body, "changed") ? 200 : 500);
  lastChangeAt = millis();
  settleOffered = false;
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
  sinceFrame = 0;  // the proxy then sends the whole frame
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
      finish();
    } else if (mappedInput.wasScreenTapped(x, y) || mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      closeSession();
      state = State::CONNECTING;
      connectStarted = false;
      cancelled = false;
      requestUpdate();
    }
    return;
  }

  // ---- STREAMING ----
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    closeSession();
    finish();
    return;
  }
  if (cancelled) {
    closeSession();
    finish();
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

  const int sw = renderer.getScreenWidth();
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, kFullRefreshHoldMs)) {
    requestFullRefresh();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenLongPress(x, y)) {
    openKeyboard();
    return;
  }
  if (mappedInput.wasScreenTapped(x, y)) {
    if (x >= sw - kCornerZone && y < kCornerZone) {
      requestFullRefresh();
    } else if (x < kCornerZone && y < kCornerZone) {  // top-left corner = leave (touch-only exit, same as Back)
      closeSession();
      finish();
    } else {
      char buf[48];
      // Touch coordinates are logical (UI-scaled) units; the page is in panel pixels.
      const float us = renderer.uiScale();
      const int tx = static_cast<int>(lroundf(static_cast<float>(x) * us));
      const int ty = static_cast<int>(lroundf(static_cast<float>(y) * us));
      snprintf(buf, sizeof(buf), ",\"x\":%d,\"y\":%d}", std::clamp(tx, 0, kFrameW - 1), std::clamp(ty, 0, kFrameH - 1));
      sendInput("{\"session\":\"" + jsonEscape(session) + "\",\"type\":\"tap\"" + buf);
    }
    return;
  }
  const int dyPx = kFrameH * kScrollPercent / 100;
  int sx = 0, sy = 0;
  const MappedInputManager::SwipeDir swipe = mappedInput.wasSwipe(&sx, &sy);
  if (swipe == MappedInputManager::SwipeDir::Up) {  // finger moves up = the page moves up = scroll down
    sendScroll(kFrameW / 2, kFrameH / 2, dyPx);
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    sendScroll(kFrameW / 2, kFrameH / 2, -dyPx);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::PageForward) ||
      mappedInput.wasReleased(MappedInputManager::Button::Down) ||
      mappedInput.wasReleased(MappedInputManager::Button::NavNext) ||
      mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    sendScroll(kFrameW / 2, kFrameH / 2, dyPx);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::PageBack) ||
      mappedInput.wasReleased(MappedInputManager::Button::Up) ||
      mappedInput.wasReleased(MappedInputManager::Button::NavPrevious) ||
      mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    sendScroll(kFrameW / 2, kFrameH / 2, -dyPx);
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
    closeSession();
    finish();
    return;
  }
  const unsigned long after = millis();
  nextPollAt = after + ((after - lastChangeAt < kBusyWindowMs) ? kFastPollMs : kIdlePollMs);
}

void StreamBrowserActivity::drawStatus(const char* l1, const char* l2) {
  renderer.clearScreen();
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  const std::string a = renderer.truncatedText(UI_10_FONT_ID, l1, w - 24);
  renderer.drawCenteredText(UI_10_FONT_ID, h / 2 - 20, a.c_str());
  if (l2 && l2[0]) {
    const std::string b = renderer.truncatedText(UI_10_FONT_ID, l2, w - 24);
    renderer.drawCenteredText(UI_10_FONT_ID, h / 2 + 10, b.c_str());
  }
  fbValid = false;
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void StreamBrowserActivity::renderFrame() {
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
  return display.displayGray16Image(img.get(), false);
#else
  return false;
#endif
}

void StreamBrowserActivity::render(RenderLock&&) {
  if (state == State::CONNECTING) {
    drawStatus("Connecting...", "(Back = cancel)");
    return;
  }
  if (state == State::FAILED) {
    drawStatus(errorText.c_str(), "Tap = retry, Back = leave");
    return;
  }
  if (!haveFrame || !frameBuf) {
    drawStatus("Waiting for the first frame...", "(Back = leave)");
    return;
  }
  if (grayFresh && frameFresh) {
    grayFresh = false;
    if (renderGray()) {
      frameFresh = false;  // the framebuffer still holds the last 1-bit frame; fbValid stays as it was
      return;
    }
    // no 16-level path: paint the whole settle frame as 1-bit
    fbValid = false;
    fullRefreshNext = true;
  }
  renderFrame();
}
