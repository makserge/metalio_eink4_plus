#include <gtest/gtest.h>

#include <string>

#include "Fb2Encoding.h"
#include "NavCacheName.h"
#include "RssRules.h"

namespace {

void onText(void* user, const XML_Char* s, int len) { static_cast<std::string*>(user)->append(s, len); }

bool parse(const std::string& xml, std::string& text) {
  XML_Parser p = XML_ParserCreate(nullptr);
  XML_SetUserData(p, &text);
  XML_SetCharacterDataHandler(p, onText);
  XML_SetUnknownEncodingHandler(p, fb2::fb2UnknownEncoding, nullptr);
  const bool ok = XML_Parse(p, xml.data(), static_cast<int>(xml.size()), XML_TRUE) == XML_STATUS_OK;
  XML_ParserFree(p);
  return ok;
}

std::string doc(const char* encoding, const char* body) {
  return std::string("<?xml version=\"1.0\" encoding=\"") + encoding + "\"?><t>" + body + "</t>";
}

}  // namespace

TEST(NavCacheName, OnlyOwnFiles) {
  EXPECT_TRUE(NavCache::isOwnFileName("0123456789abcdef.bin"));
  EXPECT_TRUE(NavCache::isOwnFileName("0123456789abcdef.tmp"));
  EXPECT_FALSE(NavCache::isOwnFileName("feeds.json"));
  EXPECT_FALSE(NavCache::isOwnFileName("feeds.json.tmp"));
  EXPECT_FALSE(NavCache::isOwnFileName("feeds.json.bad"));
  EXPECT_FALSE(NavCache::isOwnFileName("0123456789abcdeg.bin"));
  EXPECT_FALSE(NavCache::isOwnFileName("0123456789abcdef.txt"));
}

TEST(RssRules, IndexLimit) {
  using rss::beyondIndexLimit;
  EXPECT_FALSE(beyondIndexLimit(500, 150, 99, 500, 0, 100));    // room left
  EXPECT_TRUE(beyondIndexLimit(500, 120, 100, 500, 600, 100));  // older than all kept
  EXPECT_TRUE(beyondIndexLimit(600, 120, 100, 600, 600, 100));  // equal date sorts after
  EXPECT_FALSE(beyondIndexLimit(700, 0, 100, 700, 600, 100));   // new article
  EXPECT_TRUE(beyondIndexLimit(0, 100, 50, 900, 0, 100));       // undated, deep in the feed
  EXPECT_FALSE(beyondIndexLimit(0, 0, 100, 900, 600, 100));     // undated, top of the feed
}

TEST(RssRules, ReadMarks) {
  EXPECT_TRUE(rss::readMarkPending(true, false));
  EXPECT_TRUE(rss::readMarkPending(false, true));
  EXPECT_FALSE(rss::readMarkPending(true, true));
  EXPECT_FALSE(rss::readMarkPending(false, false));
}

TEST(RssEncoding, SingleByteCharsets) {
  std::string t;
  ASSERT_TRUE(parse(doc("windows-1251", "\xCF\xF0\xE8"), t));
  EXPECT_EQ(t, "При");
  t.clear();
  ASSERT_TRUE(parse(doc("KOI8-R", "\xF0\xD2\xC9"), t));
  EXPECT_EQ(t, "При");
  t.clear();
  ASSERT_TRUE(parse(doc("windows-1252", "caf\xE9 \x93q\x94"), t));
  EXPECT_EQ(t, "café “q”");
  t.clear();
  ASSERT_TRUE(parse(doc("windows-1251", "a\x98z"), t));  // unassigned byte
  EXPECT_EQ(t, "a\xEF\xBF\xBDz");
  EXPECT_FALSE(parse(doc("shift_jis", "a"), t));
}
