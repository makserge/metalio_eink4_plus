#include "WebReadability.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#endif

namespace WebReadability {
namespace {

bool g_enabled = true;

bool nameIs(const lxb_char_t* n, size_t len, const char* s) { return strlen(s) == len && memcmp(n, s, len) == 0; }

// Same subtree skip list as the WebPageProbe walker: text in here is never shown, so it never scores. (Forms score: some
// sites wrap the whole page in one; the walker drops small forms.)
bool isSkipped(const lxb_char_t* n, size_t len) {
  static const char* const kSkip[] = {"script", "style",  "noscript", "template", "head",   "nav",   "footer",
                                      "aside",  "svg",    "iframe",   "button",   "select", "input", "textarea",
                                      "canvas", "audio",  "video",    "object",   "embed",  "map"};
  for (const char* s : kSkip)
    if (nameIs(n, len, s)) return true;
  return false;
}

bool isHidden(lxb_dom_element_t* el) {
  size_t n = 0;
  // has_attribute, not get_attribute: Lexbor stores no value for a bare <div hidden>, so get_attribute is NULL.
  if (lxb_dom_element_has_attribute(el, (const lxb_char_t*)"hidden", 6)) return true;
  const lxb_char_t* v = lxb_dom_element_get_attribute(el, (const lxb_char_t*)"aria-hidden", 11, &n);
  return v && n == 4 && memcmp(v, "true", 4) == 0;
}

// Elements that make a parent div "not a paragraph" (Readability's DIV_TO_P_ELEMS, roughly).
bool isBlockish(const lxb_char_t* n, size_t len) {
  if (len == 2 && n[0] == 'h' && n[1] >= '1' && n[1] <= '6') return true;
  static const char* const kBlock[] = {"p",  "div", "section", "article", "main",   "table",      "ul",
                                       "ol", "dl",  "pre",     "blockquote", "figure", "header", "li"};
  for (const char* s : kBlock)
    if (nameIs(n, len, s)) return true;
  return false;
}

// class + id hints. pos/neg are independent (Readability: +25 / -25, both may apply).
void classHints(lxb_dom_element_t* el, bool& pos, bool& neg) {
  pos = neg = false;
  char buf[200];
  size_t k = 0;
  static const char* const kAttr[] = {"class", "id"};
  for (const char* a : kAttr) {
    size_t n = 0;
    const lxb_char_t* v = lxb_dom_element_get_attribute(el, (const lxb_char_t*)a, strlen(a), &n);
    if (!v || !n) continue;
    if (k && k < sizeof(buf) - 1) buf[k++] = ' ';
    for (size_t i = 0; i < n && k < sizeof(buf) - 1; i++) {
      char c = static_cast<char>(v[i]);
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
      buf[k++] = c;
    }
  }
  if (!k) return;
  buf[k] = 0;
  static const char* const kPosSub[] = {"article", "content", "entry", "story", "blog", "main", "post", "text",
                                        "body"};
  static const char* const kNegSub[] = {"comment", "sidebar", "footer",  "promo",    "share",      "related",
                                        "widget",  "social",  "sponsor", "advert",   "banner",     "masthead",
                                        "breadcrumb", "pagination", "newsletter", "subscribe", "cookie", "popup",
                                        "outbrain", "taboola", "shoutbox", "skyscraper", "combx", "gdpr", "-ad-"};
  for (const char* s : kPosSub)
    if (strstr(buf, s)) {
      pos = true;
      break;
    }
  for (const char* s : kNegSub)
    if (strstr(buf, s)) {
      neg = true;
      break;
    }
  if (neg) return;
  // Short words only as whole tokens ("ad" must not hit "header", "nav" not "canvas").
  static const char* const kNegTok[] = {"ad", "ads", "nav", "navbar", "menu", "meta", "tags", "hid", "toolbar"};
  size_t i = 0;
  while (i < k && !neg) {
    while (i < k && !((buf[i] >= 'a' && buf[i] <= 'z') || (buf[i] >= '0' && buf[i] <= '9'))) i++;
    const size_t s = i;
    while (i < k && ((buf[i] >= 'a' && buf[i] <= 'z') || (buf[i] >= '0' && buf[i] <= '9'))) i++;
    const size_t len = i - s;
    for (const char* t : kNegTok)
      if (strlen(t) == len && memcmp(buf + s, t, len) == 0) {
        neg = true;
        break;
      }
  }
}

enum : uint8_t {
  F_CONTAINER = 1,   // article, main, section, div, td: may receive scores
  F_ALWAYS_P = 2,    // p, pre: always a paragraph
  F_MAYBE_P = 4,     // div, section, td, blockquote, article, main: a paragraph when it has no block child
  F_LINK = 8,        // <a href>
  F_IN_LINK = 16,    // inside an <a href>
  F_BLOCKCHILD = 32,
  F_UNLIKELY = 64,   // clutter class/id here or above: does not score, is not a candidate
  F_READER = 128,    // p, pre, article: counted by looksLikeArticle
};

struct Frame {
  lxb_dom_node_t* node;
  uint32_t text, link;
  uint16_t commas, sentences;
  uint8_t flags;
  int8_t initScore;  // tag bonus + class weight, used when the element becomes a candidate
};

struct Cand {
  lxb_dom_node_t* node;
  float score;
  uint32_t text, link;
  uint16_t paras;
};

constexpr size_t HASH_SLOTS = 256;
static_assert((HASH_SLOTS & (HASH_SLOTS - 1)) == 0 && HASH_SLOTS > MAX_CANDIDATES, "hash table size");

struct Work {
  Frame stack[MAX_DEPTH + 1];
  Cand cand[HASH_SLOTS];
  size_t used;
  uint32_t goodParas;  // paragraphs >= 80 bytes with link density < 0.3
};

void* allocWork(size_t n) {
#ifdef ESP_PLATFORM
  void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  if (!p) p = heap_caps_malloc(n, MALLOC_CAP_8BIT);
  return p;
#else
  return malloc(n);
#endif
}
void freeWork(void* p) {
#ifdef ESP_PLATFORM
  heap_caps_free(p);
#else
  free(p);
#endif
}

Cand* findCand(Work& w, lxb_dom_node_t* n, bool insert, float initScore, bool& overflow) {
  size_t h = static_cast<size_t>((static_cast<uintptr_t>(reinterpret_cast<uintptr_t>(n)) >> 3) * 2654435761u);
  for (size_t i = 0; i < HASH_SLOTS; i++) {
    Cand& c = w.cand[(h + i) & (HASH_SLOTS - 1)];
    if (c.node == n) return &c;
    if (!c.node) {
      if (!insert) return nullptr;
      if (w.used >= MAX_CANDIDATES) {
        overflow = true;
        return nullptr;
      }
      c.node = n;
      c.score = initScore;
      w.used++;
      return &c;
    }
  }
  return nullptr;
}

uint16_t addSat(uint16_t a, uint32_t b) { return static_cast<uint16_t>(a + b > 65535u ? 65535u : a + b); }

// Visible text of one text node: whitespace runs count 1, commas and sentence ends counted.
void countText(const lxb_char_t* d, size_t n, uint32_t& text, uint16_t& commas, uint16_t& sentences,
               bool* endsSentence = nullptr) {
  bool ws = true;
  uint32_t t = 0, c = 0, s = 0;
  char last = 0;
  for (size_t i = 0; i < n; i++) {
    const unsigned char b = d[i];
    if (b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\f') {
      if (!ws) t++;
      ws = true;
      if (last == '.' || last == '!' || last == '?') s++;
      last = ' ';
      continue;
    }
    ws = false;
    t++;
    if (b == ',') c++;
    if (b == 0xEF && i + 2 < n && d[i + 1] == 0xBC && d[i + 2] == 0x8C) c++;  // fullwidth comma
    if (b == 0xE3 && i + 2 < n && d[i + 1] == 0x80 && d[i + 2] == 0x81) c++;  // ideographic comma
    if (b == 0xE3 && i + 2 < n && d[i + 1] == 0x80 && d[i + 2] == 0x82) s++;  // ideographic full stop
    last = static_cast<char>(b);
  }
  if (last == '.' || last == '!' || last == '?') s++;
  text += t;
  commas = addSat(commas, c);
  sentences = addSat(sentences, s);
  if (endsSentence) {  // last visible character of this node, if it has one
    size_t e = n;
    while (e > 0 && (d[e - 1] == ' ' || d[e - 1] == '\t' || d[e - 1] == '\n' || d[e - 1] == '\r' || d[e - 1] == '\f'))
      e--;
    if (e > 0) endsSentence[0] = (d[e - 1] == '.' || d[e - 1] == '!' || d[e - 1] == '?');
  }
}

bool isLinkElement(lxb_dom_node_t* n) {
  if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) return false;
  auto* el = lxb_dom_interface_element(n);
  size_t len = 0;
  const lxb_char_t* name = lxb_dom_element_local_name(el, &len);
  if (!(len == 1 && name[0] == 'a')) return false;
  return lxb_dom_element_has_attribute(el, (const lxb_char_t*)"href", 4);
}

// Next node of a pre-order walk limited to root's subtree, without recursion.
lxb_dom_node_t* nextIn(lxb_dom_node_t* n, lxb_dom_node_t* root, bool descend, int& depth) {
  if (descend) {
    lxb_dom_node_t* c = lxb_dom_node_first_child(n);
    if (c) {
      depth++;
      return c;
    }
  }
  while (n && n != root) {
    lxb_dom_node_t* s = lxb_dom_node_next(n);
    if (s) return s;
    n = n->parent;
    depth--;
  }
  return nullptr;
}

// Text stats of a small subtree (a sibling <p>), bounded to 2000 nodes / depth 40.
void subtreeText(lxb_dom_node_t* root, uint32_t& text, uint32_t& link, bool& endsSentence) {
  text = link = 0;
  endsSentence = false;
  uint16_t c = 0, s = 0;
  int depth = 1;
  int budget = 2000;
  lxb_dom_node_t* n = lxb_dom_node_first_child(root);
  while (n && budget-- > 0) {
    bool descend = false;
    if (n->type == LXB_DOM_NODE_TYPE_TEXT) {
      auto* cd = lxb_dom_interface_character_data(n);
      uint32_t t = 0;
      countText(cd->data.data, cd->data.length, t, c, s, &endsSentence);
      text += t;
      for (lxb_dom_node_t* p = n->parent; p && p != root; p = p->parent)
        if (isLinkElement(p)) {
          link += t;
          break;
        }
    } else if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      size_t len = 0;
      const lxb_char_t* name = lxb_dom_element_local_name(lxb_dom_interface_element(n), &len);
      descend = !isSkipped(name, len) && depth < 40;
    }
    n = nextIn(n, root, descend, depth);
  }
}

bool contains(lxb_dom_node_t* anc, lxb_dom_node_t* n) {
  for (int i = 0; n && i < MAX_DEPTH + 8; n = n->parent, i++)
    if (n == anc) return true;
  return false;
}

float finalScore(const Cand& c) {
  const float ld = c.text ? static_cast<float>(c.link) / static_cast<float>(c.text) : 1.0f;
  return c.score * (1.0f - ld);
}

void closeFrame(Work& w, int i, Result& r) {
  Frame& f = w.stack[i];
  Frame& p = w.stack[i - 1];
  if (f.flags & F_LINK) f.link = f.text;
  const bool para = (f.flags & F_ALWAYS_P) || ((f.flags & F_MAYBE_P) && !(f.flags & F_BLOCKCHILD));
  if (para && f.text >= 25 && !(f.flags & (F_UNLIKELY | F_IN_LINK | F_LINK))) {
    if (r.paragraphs < 65535) r.paragraphs++;
    const float ld = static_cast<float>(f.link) / static_cast<float>(f.text);
    if (f.text >= 80 && ld < 0.3f) w.goodParas++;
    float s = 1.0f + f.commas + static_cast<float>(f.text / 100 > 3 ? 3 : f.text / 100) +
              0.5f * static_cast<float>(f.sentences > 3 ? 3 : f.sentences);
    s *= (1.0f - ld);
    if (s > 0) {
      for (int level = 0; level < 5; level++) {
        const int idx = i - 1 - level;
        if (idx < 1) break;  // stack[0] is body: never a candidate
        Frame& a = w.stack[idx];
        if (!(a.flags & F_CONTAINER) || (a.flags & F_UNLIKELY)) continue;
        Cand* c = findCand(w, a.node, true, a.initScore, r.candidateOverflow);
        if (!c) continue;
        const float div = level == 0 ? 1.0f : level == 1 ? 2.0f : static_cast<float>(level * 3);
        c->score += s / div;
        if (c->paras < 65535) c->paras++;
      }
    }
  }
  if (((f.flags & F_READER) || para) && f.text >= 140 && !(f.flags & F_UNLIKELY))
    r.readerScore += sqrtf(static_cast<float>(f.text - 140));
  if (f.flags & F_CONTAINER) {
    bool ov = false;
    Cand* c = findCand(w, f.node, false, 0, ov);
    if (c) {
      c->text = f.text;
      c->link = f.link;
    }
  }
  p.text += f.text;
  p.link += f.link;
  p.commas = addSat(p.commas, f.commas);
  p.sentences = addSat(p.sentences, f.sentences);
}

void setFallback(Result& r, lxb_dom_node_t* body, Reason why) {
  r.fallback = true;
  r.reason = why;
  r.root = body;
  r.roots[0] = body;
  r.rootCount = body ? 1 : 0;
}

void addRoot(Result& r, lxb_dom_node_t* n, bool isTop, bool topAdded) {
  const size_t room = (topAdded || isTop) ? MAX_ROOTS : MAX_ROOTS - 1;  // always keep a slot for the winner
  if (r.rootCount < room) r.roots[r.rootCount++] = n;
}

}  // namespace

namespace {
bool g_linkSuffix = false;
}
void setLinkSuffix(bool on) { g_linkSuffix = on; }
bool linkSuffix() { return g_linkSuffix; }

void setEnabled(bool on) { g_enabled = on; }
bool enabled() { return g_enabled; }

Result analyze(lxb_dom_node_t* body) {
  Result r;
  if (!body) {
    setFallback(r, nullptr, Reason::NoBody);
    return r;
  }
  if (!g_enabled) {
    setFallback(r, body, Reason::Disabled);
    return r;
  }
  Work* w = static_cast<Work*>(allocWork(sizeof(Work)));
  if (!w) {
    setFallback(r, body, Reason::NoMemory);
    return r;
  }
  memset(w, 0, sizeof(Work));

  // 1. One pre-order pass with an explicit stack; scores are pushed to ancestors when a paragraph closes.
  Frame* st = w->stack;
  int sp = 0;
  st[0].node = body;
  lxb_dom_node_t* n = lxb_dom_node_first_child(body);
  for (;;) {
    if (!n) {
      if (sp == 0) break;
      lxb_dom_node_t* done = st[sp].node;
      closeFrame(*w, sp, r);
      sp--;
      n = lxb_dom_node_next(done);
      continue;
    }
    if (++r.nodesVisited > MAX_NODES) {
      r.bailout = true;
      break;
    }
    if (n->type == LXB_DOM_NODE_TYPE_TEXT) {
      auto* cd = lxb_dom_interface_character_data(n);
      countText(cd->data.data, cd->data.length, st[sp].text, st[sp].commas, st[sp].sentences);
      n = lxb_dom_node_next(n);
      continue;
    }
    if (n->type != LXB_DOM_NODE_TYPE_ELEMENT || sp >= MAX_DEPTH) {
      n = lxb_dom_node_next(n);
      continue;
    }
    auto* el = lxb_dom_interface_element(n);
    size_t len = 0;
    const lxb_char_t* name = lxb_dom_element_local_name(el, &len);
    if (isSkipped(name, len) || isHidden(el)) {
      n = lxb_dom_node_next(n);
      continue;
    }
    Frame& par = st[sp];
    if (isBlockish(name, len)) par.flags |= F_BLOCKCHILD;
    Frame& f = st[++sp];
    memset(&f, 0, sizeof(Frame));
    f.node = n;
    f.flags = par.flags & F_UNLIKELY;
    if (par.flags & (F_LINK | F_IN_LINK)) f.flags |= F_IN_LINK;
    int bonus = 0;
    const bool isArticle = nameIs(name, len, "article"), isMain = nameIs(name, len, "main");
    if (isArticle || isMain) {
      f.flags |= F_CONTAINER | F_MAYBE_P;
      if (isArticle) f.flags |= F_READER;
      bonus = 10;
    } else if (nameIs(name, len, "div")) {
      f.flags |= F_CONTAINER | F_MAYBE_P;
      bonus = 5;
    } else if (nameIs(name, len, "section") || nameIs(name, len, "td")) {
      f.flags |= F_CONTAINER | F_MAYBE_P;
      bonus = 3;
    } else if (nameIs(name, len, "p") || nameIs(name, len, "pre")) {
      f.flags |= F_ALWAYS_P | F_READER;
    } else if (nameIs(name, len, "blockquote")) {
      f.flags |= F_MAYBE_P;
    } else if (len == 1 && name[0] == 'a') {
      if (lxb_dom_element_has_attribute(el, (const lxb_char_t*)"href", 4)) {
        f.flags |= F_LINK;
        if (r.anchors < 65535) r.anchors++;
      }
    }
    if (f.flags & (F_CONTAINER | F_ALWAYS_P | F_MAYBE_P)) {
      bool pos = false, neg = false;
      classHints(el, pos, neg);
      bonus += (pos ? 25 : 0) - (neg ? 25 : 0);
      if (neg && !pos && !isArticle && !isMain) f.flags |= F_UNLIKELY;
    }
    f.initScore = static_cast<int8_t>(bonus);
    n = lxb_dom_node_first_child(n);
  }

  r.textBytes = st[0].text;
  r.linkBytes = st[0].link;
  r.pageLinkDensity = r.textBytes ? static_cast<float>(r.linkBytes) / static_cast<float>(r.textBytes) : 0;
  r.candidates = static_cast<uint16_t>(w->used);

  // 2. Fallbacks that keep the old output: budget, link lists, nothing found.
  Reason why = Reason::Chosen;
  if (r.bailout)
    why = Reason::Bailout;
  else if (r.textBytes == 0)
    why = Reason::LowScore;
  else if (r.pageLinkDensity > LIST_LINK_DENSITY || (r.anchors >= 30 && w->goodParas < 3))
    why = Reason::LinkList;

  // 3. Best candidate.
  const Cand* best = nullptr;
  float bestFinal = 0;
  if (why == Reason::Chosen) {
    for (const Cand& c : w->cand) {
      if (!c.node || !c.text) continue;
      const float fs = finalScore(c);
      if (!best || fs > bestFinal) {
        best = &c;
        bestFinal = fs;
      }
    }
    if (!best || bestFinal < MIN_SCORE) why = Reason::LowScore;
  }

  lxb_dom_node_t* top = best && why == Reason::Chosen ? best->node : nullptr;
  uint32_t topText = best ? best->text : 0;
  if (top) {
    // 4. Several near-equal candidates under one ancestor (article split over many divs): take the ancestor.
    lxb_dom_node_t* alts[5];
    int altCount = 0;
    for (const Cand& c : w->cand)
      if (c.node && c.node != top && c.text && altCount < 5 && finalScore(c) >= 0.75f * bestFinal &&
          !contains(top, c.node) && !contains(c.node, top))
        alts[altCount++] = c.node;
    if (altCount >= 3) {
      int steps = 0;
      for (lxb_dom_node_t* anc = top->parent; anc && anc != body && steps < MAX_DEPTH; anc = anc->parent, steps++) {
        int k = 0;
        for (int a = 0; a < altCount; a++)
          if (contains(anc, alts[a])) k++;
        if (k >= 3) {
          top = anc;
          bool ov = false;
          const Cand* ac = findCand(*w, anc, false, 0, ov);
          if (ac && ac->text > topText) topText = ac->text;
          break;
        }
      }
    }
    if (top == body || !contains(body, top))
      why = Reason::BodyWins;
    else if (topText < MIN_TEXT_BYTES)
      why = Reason::LowScore;
  }

  if (why != Reason::Chosen) {
    freeWork(w);
    setFallback(r, body, why);
    return r;
  }

  // 5. Siblings worth reading (Readability's sibling join), in document order.
  r.fallback = false;
  r.reason = Reason::Chosen;
  r.root = top;
  r.bestScore = bestFinal;
  lxb_dom_node_t* parent = top->parent;
  if (!parent) {
    r.roots[r.rootCount++] = top;
  } else {
    const float thr = bestFinal * 0.2f > 10.0f ? bestFinal * 0.2f : 10.0f;
    lxb_dom_node_t* prevEl = top->prev;
    while (prevEl && prevEl->type != LXB_DOM_NODE_TYPE_ELEMENT) prevEl = prevEl->prev;
    bool topAdded = false;
    int scanned = 0;
    for (lxb_dom_node_t* s = lxb_dom_node_first_child(parent); s && scanned < 200; s = lxb_dom_node_next(s), scanned++) {
      if (s == top) {
        addRoot(r, s, true, topAdded);
        topAdded = true;
        continue;
      }
      if (s->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
      auto* el = lxb_dom_interface_element(s);
      size_t len = 0;
      const lxb_char_t* name = lxb_dom_element_local_name(el, &len);
      if (isSkipped(name, len) || isHidden(el) || isClutter(el)) continue;
      if (s == prevEl && nameIs(name, len, "h1")) {  // the title right before the article body
        addRoot(r, s, false, topAdded);
        continue;
      }
      bool ov = false;
      const Cand* c = findCand(*w, s, false, 0, ov);
      if (c && c->text) {
        if (finalScore(*c) >= thr) addRoot(r, s, false, topAdded);
        continue;
      }
      if (nameIs(name, len, "p")) {
        uint32_t t = 0, l = 0;
        bool endsSentence = false;
        subtreeText(s, t, l, endsSentence);
        const float ld = t ? static_cast<float>(l) / static_cast<float>(t) : 1.0f;
        if ((t > 80 && ld < 0.25f) || (t > 0 && t <= 80 && l == 0 && endsSentence)) addRoot(r, s, false, topAdded);
      }
    }
    if (!topAdded) {  // more than 200 siblings before it
      if (r.rootCount < MAX_ROOTS)
        r.roots[r.rootCount++] = top;
      else
        r.roots[MAX_ROOTS - 1] = top;
    }
  }
  freeWork(w);
  return r;
}

lxb_dom_node_t* findMainContent(lxb_dom_node_t* body) { return analyze(body).root; }

bool looksLikeArticle(const Result& r) { return !r.bailout && r.readerScore > READERABLE_MIN; }

bool looksLikeArticle(lxb_dom_node_t* body) {
  const bool was = g_enabled;
  g_enabled = true;  // the question is about the page, not about the switch
  const Result r = analyze(body);
  g_enabled = was;
  return looksLikeArticle(r);
}

bool isClutter(lxb_dom_element_t* el) {
  if (!el) return false;
  size_t len = 0;
  const lxb_char_t* name = lxb_dom_element_local_name(el, &len);
  if (nameIs(name, len, "article") || nameIs(name, len, "main") || nameIs(name, len, "body")) return false;
  bool pos = false, neg = false;
  classHints(el, pos, neg);
  return neg && !pos;
}

const char* reasonName(Reason r) {
  switch (r) {
    case Reason::Chosen: return "chosen";
    case Reason::NoBody: return "no body";
    case Reason::NoMemory: return "no memory";
    case Reason::Bailout: return "node budget";
    case Reason::LinkList: return "link list";
    case Reason::LowScore: return "low score";
    case Reason::BodyWins: return "body wins";
    case Reason::Disabled: return "disabled";
  }
  return "?";
}

}  // namespace WebReadability
