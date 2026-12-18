#include "RssArticleListActivity.h"

#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>

#include "MappedInputManager.h"
#include "activities/RenderLock.h"
#include "activities/browser/WebPageProbe.h"
#include "activities/browser/WebTextViewActivity.h"
#include "components/CatalogScreens.h"
#include "components/UITheme.h"
#include "network/RssParser.h"

namespace fui = freeink::ui;
using rss::RssArticle;

namespace {
constexpr size_t kSubtitleSnippetBytes = 100;
}

RssArticleListActivity::RssArticleListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                               const uint32_t feedHash, std::string feedTitle)
    : UiListActivity("RssArticleList", renderer, mappedInput, /*wantsTouchLongPress=*/true),
      feedHash(feedHash),
      feedTitle(std::move(feedTitle)) {}

void RssArticleListActivity::onEnter() {
  UiListActivity::onEnter();
  if (!index.load(feedHash)) notice = "Article list damaged - sync again";
  buildRows();
}

void RssArticleListActivity::onExit() {
  UiListActivity::onExit();
  releaseRows();
  index.release();  // read flags were saved when they changed; the feed list re-reads the counts
}

void RssArticleListActivity::buildRows() {
  RenderLock lock(*this);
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
  for (size_t i = 0; i + 1 < lines.size(); i += 2) {
    fui::ListItem item;
    item.label = lines[i].c_str();
    item.subtitle = lines[i + 1].c_str();
    item.actionValue = static_cast<int16_t>(rows.size());
    rows.push_back(item);
  }
  const int count = static_cast<int>(rows.size());
  if (nav.selected >= count) nav.selected = count > 0 ? count - 1 : 0;
}

void RssArticleListActivity::releaseRows() {
  RenderLock lock(*this);
  rows.clear();
  rows.shrink_to_fit();
  lines.clear();
  lines.shrink_to_fit();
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
