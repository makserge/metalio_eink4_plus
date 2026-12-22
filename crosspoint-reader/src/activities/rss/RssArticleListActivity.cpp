#include "RssArticleListActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <vector>

#include "MappedInputManager.h"
#include "activities/RenderLock.h"
#include "activities/browser/WebPageProbe.h"
#include "activities/browser/WebTextViewActivity.h"
#include "components/CatalogScreens.h"
#include "components/UITheme.h"
#include "network/CoverCache.h"
#include "network/RssParser.h"
#include "network/RssSync.h"

namespace fui = freeink::ui;
using rss::RssArticle;

namespace {
constexpr size_t kSubtitleSnippetBytes = 100;
// Blank thumbnail (no ink): rows keep their layout while the picture loads.
const uint8_t kThumbBlank[((rss::THUMB_W + 7) / 8) * rss::THUMB_H] = {};
constexpr unsigned long kThumbPollMs = 1000;  // new pictures from the worker / cache retry, at most this often
constexpr int kBackgroundLoadsPerPass = 4;    // off-screen icons read per loop pass (no repaint)
constexpr uint32_t kCacheBeginWaitMs = 200;   // UI task: never wait long for a finishing OPDS cover worker

fui::BitmapRef thumbBitmap(const uint8_t* data, const uint16_t w, const uint16_t h, const bool progmem) {
  fui::BitmapRef ref;
  ref.data = data;
  ref.width = w;
  ref.height = h;
  ref.format = fui::BitmapFormat::BW1;  // set bit = ink (readBw1 with inkIsOne = true), as the OPDS list
  ref.progmem = progmem;
  return ref;
}

bool wifiUp() { return WiFi.status() == WL_CONNECTED; }
}  // namespace

RssArticleListActivity::RssArticleListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                               const uint32_t feedHash, std::string feedTitle)
    : UiListActivity("RssArticleList", renderer, mappedInput, /*wantsTouchLongPress=*/true),
      feedHash(feedHash),
      feedTitle(std::move(feedTitle)) {}

void RssArticleListActivity::onEnter() {
  UiListActivity::onEnter();
  if (!index.load(feedHash)) notice = "Article list damaged - sync again";
  openImageCache();
  buildRows();
}

void RssArticleListActivity::onExit() {
  UiListActivity::onExit();
  // ActivityManager calls onExit() with the (non-recursive) render lock held: RenderLock here would block
  // this task forever (the Back-button hang). Use the unlocked variant.
  releaseRowsLocked();  // also frees the thumbnails
  index.release();  // read flags were saved when they changed; the feed list re-reads the counts
  if (cacheOpen) {
    CoverCache::cancelAll();
    CoverCache::end();  // returns within ~300 ms; saves the picture index
    cacheOpen = false;
  }
}

// Opens the picture namespace (index only, or with the worker while Wi-Fi is up). Fails softly: a cover
// worker of the OPDS browser that is still finishing makes begin() refuse; loop() tries again.
void RssArticleListActivity::openImageCache() {
  if (cacheOpen) return;
  thumbPollMs = millis();
  const bool worker = wifiUp();
  CoverCache::Config cfg = rss::RssSync::imageCacheConfig(worker);
  cfg.beginWaitMs = kCacheBeginWaitMs;
  CoverCache::begin(cfg);
  cacheOpen = CoverCache::ready() && CoverCache::activeDir() == rss::IMAGE_DIR;
  if (!cacheOpen) return;
  cacheWorker = worker && CoverCache::running();
  CoverCache::clearAuth();  // pictures never get catalog credentials
  thumbGenSeen = CoverCache::generation();
}

void RssArticleListActivity::freeThumbsLocked() {
  for (uint8_t*& p : thumbBufs) {
    if (p) heap_caps_free(p);
    p = nullptr;
  }
}

void RssArticleListActivity::buildRows() {
  RenderLock lock(*this);
  freeThumbsLocked();  // indices may have changed (delete): icons are read again by loop()
  rows.clear();
  lines.clear();
  lines.reserve(index.size() * 2);
  for (size_t i = 0; i < index.size(); i++) {
    const RssArticle& a = index.at(i);
    rss::PsString label;
    if (!a.read) label = "\xE2\x80\xA2 ";  // unread dot
    label += a.title;
    char date[11];
    rss::RssText::formatDate(a.published, date);
    rss::PsString sub(date);
    if (!sub.empty()) sub += " - ";
    sub += a.read ? "read" : "new";
    if (a.pageBytes) sub += ", web page";
    if (!a.snippet.empty()) {
      sub += " - ";
      sub.append(a.snippet.data(), rss::utf8Prefix(a.snippet.data(), a.snippet.size(), kSubtitleSnippetBytes));
    }
    lines.push_back(std::move(label));
    lines.push_back(std::move(sub));
  }
  // Row views point into `lines`; built after the last push so the strings never move.
  rows.reserve(lines.size() / 2);
  thumbBufs.assign(lines.size() / 2, nullptr);
  thumbState.assign(lines.size() / 2, THUMB_NONE);
  thumbsPending = false;
  thumbVisibleTop = -1;
  const fui::BitmapRef blank = thumbBitmap(kThumbBlank, rss::THUMB_W, rss::THUMB_H, true);
  for (size_t i = 0; i + 1 < lines.size(); i += 2) {
    const size_t row = rows.size();
    fui::ListItem item;
    item.label = lines[i].c_str();
    item.subtitle = lines[i + 1].c_str();
    item.actionValue = static_cast<int16_t>(row);
    // A picture gets a box when it is cached (lookup: in-memory index, no SD access) or may still arrive.
    const rss::PsString& img = index.at(row).image;
    if (cacheOpen && !img.empty()) {
      std::string path;
      if (CoverCache::lookup(std::string(img.c_str()), rss::THUMB_W, rss::THUMB_H, path)) {
        thumbState[row] = THUMB_LOAD;
        thumbsPending = true;
        item.icon = blank;
      } else if (cacheWorker) {
        thumbState[row] = THUMB_WAIT;
        item.icon = blank;
      }
    }
    rows.push_back(item);
  }
  const int count = static_cast<int>(rows.size());
  if (nav.selected >= count) nav.selected = count > 0 ? count - 1 : 0;
}

void RssArticleListActivity::releaseRows() {
  RenderLock lock(*this);
  releaseRowsLocked();
}

void RssArticleListActivity::releaseRowsLocked() {
  freeThumbsLocked();
  thumbBufs.clear();
  thumbBufs.shrink_to_fit();
  thumbState.clear();
  thumbState.shrink_to_fit();
  thumbsPending = false;
  rows.clear();
  rows.shrink_to_fit();
  lines.clear();
  lines.shrink_to_fit();
}

// Reads cached icons from the SD card outside the render lock: every row on screen, plus a few others
// (shown without a repaint when scrolled to). Only the pointer swap runs under the lock.
void RssArticleListActivity::loadThumbs() {
  struct Loaded {
    size_t row;
    uint8_t* data;
    uint16_t w, h;
  };
  std::vector<Loaded> loaded;
  const int count = static_cast<int>(std::min(rows.size(), std::min(thumbBufs.size(), thumbState.size())));
  if (count == 0) {
    thumbsPending = false;
    return;
  }
  bool visibleLoaded = false;
  const auto tryRow = [&](const int i) -> bool {
    if (thumbState[i] != THUMB_LOAD) return false;
    const std::string url(index.at(static_cast<size_t>(i)).image.c_str());
    std::string path;
    uint8_t* bits = nullptr;
    uint16_t w = 0, h = 0;
    if (!CoverCache::lookup(url, rss::THUMB_W, rss::THUMB_H, path)) {
      thumbState[i] = cacheWorker ? THUMB_WAIT : THUMB_NONE;  // evicted meanwhile
      return false;
    }
    if (!CoverCache::readBw1(path, &bits, &w, &h, true)) {
      CoverCache::invalidate(url, rss::THUMB_W, rss::THUMB_H);  // unreadable file
      thumbState[i] = THUMB_NONE;
      return false;
    }
    thumbState[i] = THUMB_SHOWN;
    loaded.push_back({static_cast<size_t>(i), bits, w, h});
    return true;
  };
  int top = nav.top;
  if (top < 0) top = 0;
  const int visible = nav.pageRowsFor(count) + 1;  // plus the partly visible next row
  for (int i = top; i < top + visible && i < count; i++) {
    if (tryRow(i)) visibleLoaded = true;
  }
  int budget = kBackgroundLoadsPerPass;
  for (int i = 0; i < count && budget > 0; i++) {
    if (thumbState[i] != THUMB_LOAD) continue;
    budget--;
    tryRow(i);
  }
  thumbsPending = false;
  for (int i = 0; i < count; i++) {
    if (thumbState[i] == THUMB_LOAD) {
      thumbsPending = true;
      break;
    }
  }
  if (loaded.empty()) return;
  {
    RenderLock lock(*this);
    for (const Loaded& l : loaded) {
      thumbBufs[l.row] = l.data;
      rows[l.row].icon = thumbBitmap(l.data, l.w, l.h, false);
    }
  }
  if (visibleLoaded) requestUpdate();
}

// Worker mode: the rows on screen are fetched first (only when the viewport moved).
void RssArticleListActivity::requestVisibleThumbs() {
  const int count = static_cast<int>(std::min(rows.size(), thumbState.size()));
  int top = nav.top;
  if (top < 0) top = 0;
  if (count == 0 || top == thumbVisibleTop) return;
  thumbVisibleTop = top;
  const int visible = nav.pageRowsFor(count) + 1;
  std::vector<std::string> urls;
  for (int i = top; i < top + visible && i < count; i++) {
    if (thumbState[i] == THUMB_WAIT) urls.emplace_back(index.at(static_cast<size_t>(i)).image.c_str());
  }
  if (!urls.empty()) CoverCache::setVisible(urls, rss::THUMB_W, rss::THUMB_H);
}

void RssArticleListActivity::loop() {
  UiListActivity::loop();
  if (popup.isActive() || rows.empty()) return;
  const unsigned long now = millis();
  if (!cacheOpen) {
    if (now - thumbPollMs < kThumbPollMs) return;
    openImageCache();
    if (cacheOpen) {
      buildRows();
      requestUpdate();
    }
    return;
  }
  if (cacheWorker) {
    requestVisibleThumbs();
    const uint32_t gen = CoverCache::generation();
    if (gen != thumbGenSeen && now - thumbPollMs >= kThumbPollMs) {
      thumbGenSeen = gen;
      thumbPollMs = now;
      const size_t n = std::min(thumbState.size(), index.size());
      for (size_t i = 0; i < n; i++) {
        std::string path;
        if (thumbState[i] == THUMB_WAIT &&
            CoverCache::lookup(std::string(index.at(i).image.c_str()), rss::THUMB_W, rss::THUMB_H, path)) {
          thumbState[i] = THUMB_LOAD;
          thumbsPending = true;
        }
      }
    }
  }
  if (thumbsPending) loadThumbs();
}

void RssArticleListActivity::openArticle(const size_t i) {
  if (i >= index.size()) return;
  RssArticle& a = index.at(i);
  std::string text;
  // A saved full page wins over the feed's own text: extract it like the browser does.
  if (a.pageBytes) {
    WebPageStats stats;
    if (!WebPageProbe::run("sd:" + rss::RssPaths::pagePath(feedHash, a.hash), stats, &text) || text.empty()) {
      LOG_INF("RSS", "page extraction failed (%s), using the feed text", stats.error.c_str());
      text.clear();
    }
  }
  if (text.empty() && !index.readArticle(i, text)) {
    LOG_ERR("RSS", "article %08lx cannot be read", (unsigned long)a.hash);
    notice = "Article file missing - sync again";
    requestUpdate();
    return;
  }
  if (!a.read) {
    a.read = true;
    index.save();
  }
  auto viewer = makeUniqueNoThrow<WebTextViewActivity>(renderer, mappedInput, std::string(a.title.c_str()),
                                                       std::move(text), /*htmlDefinition=*/true);
  if (!viewer) {
    LOG_ERR("RSS", "OOM: viewer");
    notice = "Memory error";
    buildRows();
    requestUpdate();
    return;
  }
  if (cacheOpen && !a.image.empty()) {  // cached thumbnail of this article (lookup: index only, no SD access)
    std::string imgPath;
    if (CoverCache::lookup(std::string(a.image.c_str()), rss::THUMB_W, rss::THUMB_H, imgPath)) {
      viewer->setHeaderImage(std::move(imgPath));
    }
  }
  releaseRows();
  startActivityForResult(std::move(viewer), [this](const ActivityResult&) {
    buildRows();
    requestUpdate();
  });
}

void RssArticleListActivity::showActions(const size_t i) {
  if (popup.isActive() || i >= index.size()) return;
  app.clearTapFlash();
  const RssArticle& a = index.at(i);
  const uint32_t hash = a.hash;
  static const char* const kUnreadOpts[] = {"Mark read", "Mark all read", "Delete", "Cancel"};
  static const char* const kReadOpts[] = {"Mark unread", "Mark all read", "Delete", "Cancel"};
  popup.show("Article", a.title.c_str(), a.read ? kReadOpts : kUnreadOpts, 4, 0, [this, hash](const int choice) {
    const int k = index.indexOfHash(hash);
    if (k < 0 || choice < 0 || choice > 2) {
      requestUpdate();
      return;
    }
    if (choice == 0) {
      index.setRead(static_cast<size_t>(k), !index.at(static_cast<size_t>(k)).read);
    } else if (choice == 1) {
      index.markAllRead();
    } else {
      index.remove(static_cast<size_t>(k));
    }
    if (!index.save()) notice = "SD card write failed";
    buildRows();
    requestUpdate(true);
  });
  requestUpdate();
}

void RssArticleListActivity::onRowLongPress(const int i) {
  if (i < 0) return;
  showActions(static_cast<size_t>(i));
}

void RssArticleListActivity::activateIndex(const int i) {
  app.clearTapFlash();
  if (popup.isActive() || i < 0 || i >= static_cast<int>(rows.size())) return;
  notice.clear();
  openArticle(static_cast<size_t>(i));
}

bool RssArticleListActivity::handleCustomInput() { return popup.handleInput(mappedInput, [this] { requestUpdate(); }); }

void RssArticleListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
                  static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                  static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height) + metrics.buttonHintsHeight),
                  static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (rows.empty()) {
    catalogCenteredBlock(screen, {{notice.empty() ? "No articles yet" : notice.c_str(), true},
                                  {"Go back and tap Sync now"},
                                  {"to download this feed"}});
    return;
  }
  fui::ListProps props;
  props.items = rows.data();
  props.count = static_cast<uint16_t>(rows.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  props.iconSize = static_cast<int16_t>(rss::THUMB_W);  // square box, picture drawn Contain (rows with one only)
  syncListViewport(screen, props);
#if FREEINK_CAP_TOUCH
  configureSwipeDelete(screen, props);
#endif
  screen.list(props);
}

void RssArticleListActivity::render(RenderLock&& lock) {
  if (popup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}
