#pragma once
// inkbrowser fork: Readability-style main-content finder for the Lexbor DOM (after Mozilla Readability).
//
// One bounded, non-recursive pass over <body> scores "paragraphs" (p, pre, and block-less div/section/td/
// blockquote) by text length, commas, sentences and link density, and propagates each paragraph score to up to
// five ancestor containers (article, main, section, div, td) like Readability (parent full, grandparent / 2,
// then / (level * 3)). The best container (score * (1 - link density)) wins; when several near-equal candidates
// share an ancestor, that ancestor wins; good siblings are returned too. Link lists (Hacker News front page,
// index pages), tiny pages, budget overruns and out-of-memory all fall back to <body>, so the caller's current
// output stays unchanged for them.
//
// Memory: one work block of about 7.5 KB on ESP32 (PSRAM first, internal RAM fallback), freed before analyze() returns.
// Stack: a few hundred bytes; no recursion.
#include <cstddef>
#include <cstdint>

extern "C" {
#include <lexbor/dom/dom.h>
}

namespace WebReadability {

// Tunables.
constexpr size_t MAX_NODES = 40000;        // nodes visited before giving up (bailout -> body)
constexpr int MAX_DEPTH = 120;             // same depth limit as the WebPageProbe walker
constexpr size_t MAX_CANDIDATES = 192;     // scored containers kept (hash table of 256 slots)
constexpr size_t MAX_ROOTS = 8;            // best container plus siblings worth reading
constexpr float MIN_SCORE = 20.0f;         // best final score below this -> body
constexpr uint32_t MIN_TEXT_BYTES = 500;   // best container with less text -> body
constexpr float LIST_LINK_DENSITY = 0.5f;  // page link text / page text above this -> link list -> body
constexpr float READERABLE_MIN = 20.0f;    // looksLikeArticle() threshold (Readability's isProbablyReaderable)

enum class Reason : uint8_t {
  Chosen = 0,     // roots[] hold the main content
  NoBody,         // body was null
  NoMemory,       // work block could not be allocated
  Bailout,        // more than MAX_NODES nodes
  LinkList,       // link-dense page (HN, index, search results)
  LowScore,       // nothing scored above MIN_SCORE / MIN_TEXT_BYTES
  BodyWins,       // the best container is body / html itself
  Disabled,       // setEnabled(false)
};

struct Result {
  lxb_dom_node_t* root = nullptr;           // best container, or body on fallback
  lxb_dom_node_t* roots[MAX_ROOTS] = {};    // nodes to extract, in document order (root is one of them)
  uint8_t rootCount = 0;                    // 1 (body) on fallback
  bool fallback = true;                     // true: caller should keep its old behaviour
  bool bailout = false;                     // the MAX_NODES budget ran out
  Reason reason = Reason::NoBody;
  float bestScore = 0;                      // final score of the winner (0 on early fallback)
  float pageLinkDensity = 0;                // link text bytes / text bytes in body
  float readerScore = 0;                    // isProbablyReaderable-style sum, see looksLikeArticle()
  uint32_t textBytes = 0, linkBytes = 0;    // visible text in body (whitespace runs count 1)
  uint32_t nodesVisited = 0;
  uint16_t candidates = 0, paragraphs = 0, anchors = 0;
  bool candidateOverflow = false;           // more containers than MAX_CANDIDATES (later ones ignored)
};

// Runtime on/off switch (default on). When off, analyze() returns body with Reason::Disabled.
void setEnabled(bool on);
bool enabled();

// Link rendering of the readable XHTML (read by the extractor, WebPageProbe): false (default) = links are inline
// `<a href="ABSOLUTE_URL">text</a>` spans and no visible " [n]" suffix; true = old behaviour (" [n]" after the text).
void setLinkSuffix(bool on);
bool linkSuffix();

// Full analysis. Never returns a node outside body's subtree.
Result analyze(lxb_dom_node_t* body);

// The main content element, or body when the page is a link list / too small / undecidable.
// Note: siblings that Readability would append are only in analyze().roots.
lxb_dom_node_t* findMainContent(lxb_dom_node_t* body);

// Readability's isProbablyReaderable: enough long paragraphs (>= 140 bytes) to call it an article.
bool looksLikeArticle(const Result& r);
bool looksLikeArticle(lxb_dom_node_t* body);

// True for elements whose class/id say "comments, share bar, related, promo, ad ..." and nothing article-like.
// For the extractor to skip inside a chosen root (never use it on the fallback/body path).
bool isClutter(lxb_dom_element_t* el);

const char* reasonName(Reason r);

}  // namespace WebReadability
