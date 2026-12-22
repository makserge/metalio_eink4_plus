#include "LanguageRegistry.h"

// Pattern licenses and copyright notices: licenses/hyphenation.txt.

#include <algorithm>
#include <array>

#include "HyphenationCommon.h"

// Per-language compile-time switches (default 1 = compiled in). Build with e.g. -DCROSSPOINT_HYPH_SV=0 to drop a
// language's trie from the firmware. A disabled language has no hyphenator, so lookups return nullptr (no hyphenation).
#ifndef CROSSPOINT_HYPH_DE
#define CROSSPOINT_HYPH_DE 1
#endif
#ifndef CROSSPOINT_HYPH_EN
#define CROSSPOINT_HYPH_EN 1
#endif
#ifndef CROSSPOINT_HYPH_ES
#define CROSSPOINT_HYPH_ES 1
#endif
#ifndef CROSSPOINT_HYPH_FI
#define CROSSPOINT_HYPH_FI 1
#endif
#ifndef CROSSPOINT_HYPH_FR
#define CROSSPOINT_HYPH_FR 1
#endif
#ifndef CROSSPOINT_HYPH_IT
#define CROSSPOINT_HYPH_IT 1
#endif
#ifndef CROSSPOINT_HYPH_PL
#define CROSSPOINT_HYPH_PL 1
#endif
#ifndef CROSSPOINT_HYPH_PT
#define CROSSPOINT_HYPH_PT 1
#endif
#ifndef CROSSPOINT_HYPH_RU
#define CROSSPOINT_HYPH_RU 1
#endif
#ifndef CROSSPOINT_HYPH_SV
#define CROSSPOINT_HYPH_SV 1
#endif
#ifndef CROSSPOINT_HYPH_UK
#define CROSSPOINT_HYPH_UK 1
#endif

#if CROSSPOINT_HYPH_DE
#include "generated/hyph-de.trie.h"
#endif
#if CROSSPOINT_HYPH_EN
#include "generated/hyph-en.trie.h"
#endif
#if CROSSPOINT_HYPH_ES
#include "generated/hyph-es.trie.h"
#endif
#if CROSSPOINT_HYPH_FI
#include "generated/hyph-fi.trie.h"
#endif
#if CROSSPOINT_HYPH_FR
#include "generated/hyph-fr.trie.h"
#endif
#if CROSSPOINT_HYPH_IT
#include "generated/hyph-it.trie.h"
#endif
#if CROSSPOINT_HYPH_PL
#include "generated/hyph-pl.trie.h"
#endif
#if CROSSPOINT_HYPH_PT
#include "generated/hyph-pt.trie.h"
#endif
#if CROSSPOINT_HYPH_RU
#include "generated/hyph-ru.trie.h"
#endif
#if CROSSPOINT_HYPH_SV
#include "generated/hyph-sv.trie.h"
#endif
#if CROSSPOINT_HYPH_UK
#include "generated/hyph-uk.trie.h"
#endif

namespace {

// English hyphenation patterns (3/3 minimum prefix/suffix length)
#if CROSSPOINT_HYPH_EN
LanguageHyphenator englishHyphenator(en_patterns, isLatinLetter, 3, 3);
#define HYPH_REF_EN (&englishHyphenator)
#else
#define HYPH_REF_EN nullptr
#endif
#if CROSSPOINT_HYPH_FR
LanguageHyphenator frenchHyphenator(fr_patterns, isLatinLetter);
#define HYPH_REF_FR (&frenchHyphenator)
#else
#define HYPH_REF_FR nullptr
#endif
#if CROSSPOINT_HYPH_DE
LanguageHyphenator germanHyphenator(de_patterns, isLatinLetter);
#define HYPH_REF_DE (&germanHyphenator)
#else
#define HYPH_REF_DE nullptr
#endif
#if CROSSPOINT_HYPH_RU
LanguageHyphenator russianHyphenator(ru_patterns, isCyrillicLetter);
#define HYPH_REF_RU (&russianHyphenator)
#else
#define HYPH_REF_RU nullptr
#endif
#if CROSSPOINT_HYPH_ES
LanguageHyphenator spanishHyphenator(es_patterns, isLatinLetter);
#define HYPH_REF_ES (&spanishHyphenator)
#else
#define HYPH_REF_ES nullptr
#endif
#if CROSSPOINT_HYPH_IT
LanguageHyphenator italianHyphenator(it_patterns, isLatinLetter);
#define HYPH_REF_IT (&italianHyphenator)
#else
#define HYPH_REF_IT nullptr
#endif
#if CROSSPOINT_HYPH_SV
LanguageHyphenator swedishHyphenator(sv_patterns, isLatinLetter);
#define HYPH_REF_SV (&swedishHyphenator)
#else
#define HYPH_REF_SV nullptr
#endif
#if CROSSPOINT_HYPH_UK
LanguageHyphenator ukrainianHyphenator(uk_patterns, isCyrillicLetter);
#define HYPH_REF_UK (&ukrainianHyphenator)
#else
#define HYPH_REF_UK nullptr
#endif
#if CROSSPOINT_HYPH_PL
LanguageHyphenator polishHyphenator(pl_patterns, isLatinLetter);
#define HYPH_REF_PL (&polishHyphenator)
#else
#define HYPH_REF_PL nullptr
#endif
#if CROSSPOINT_HYPH_FI
LanguageHyphenator finnishHyphenator(fi_patterns, isLatinLetter);
#define HYPH_REF_FI (&finnishHyphenator)
#else
#define HYPH_REF_FI nullptr
#endif
#if CROSSPOINT_HYPH_PT
LanguageHyphenator portugueseHyphenator(pt_patterns, isLatinLetter);
#define HYPH_REF_PT (&portugueseHyphenator)
#else
#define HYPH_REF_PT nullptr
#endif

using EntryArray = std::array<LanguageEntry, 11>;

const EntryArray& entries() {
  static const EntryArray kEntries = {{{"english", "en", HYPH_REF_EN},
                                       {"french", "fr", HYPH_REF_FR},
                                       {"german", "de", HYPH_REF_DE},
                                       {"russian", "ru", HYPH_REF_RU},
                                       {"spanish", "es", HYPH_REF_ES},
                                       {"italian", "it", HYPH_REF_IT},
                                       {"polish", "pl", HYPH_REF_PL},
                                       {"swedish", "sv", HYPH_REF_SV},
                                       {"ukrainian", "uk", HYPH_REF_UK},
                                       {"finnish", "fi", HYPH_REF_FI},
                                       {"portuguese", "pt", HYPH_REF_PT}}};
  return kEntries;
}

}  // namespace

const LanguageHyphenator* getLanguageHyphenatorForPrimaryTag(const std::string& primaryTag) {
  const auto& allEntries = entries();
  const auto it = std::find_if(allEntries.begin(), allEntries.end(),
                               [&primaryTag](const LanguageEntry& entry) { return primaryTag == entry.primaryTag; });
  return (it != allEntries.end()) ? it->hyphenator : nullptr;
}
