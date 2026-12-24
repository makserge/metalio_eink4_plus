#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "Fb2/Fb2Book.h"

namespace {

class Fb2ParserTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    dir_ = std::filesystem::temp_directory_path() / (std::string("fb2_parser_") + info->name());
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::string write(const std::string& content) {
    const std::string path = (dir_ / "book.fb2").string();
    std::ofstream(path, std::ios::binary) << content;
    return path;
  }
  std::string cacheDir() const { return (dir_ / "cache").string(); }

  std::filesystem::path dir_;
};

std::string book(const std::string& encoding, const std::string& titleInfo, const std::string& body) {
  return "<?xml version=\"1.0\" encoding=\"" + encoding + "\"?><FictionBook><description><title-info>" + titleInfo +
         "</title-info></description><body><section>" + body + "</section></body></FictionBook>";
}

}  // namespace

TEST_F(Fb2ParserTest, SingleByteCharsetsOpen) {
  // The byte of U+0410 (cp1251, KOI8-R, CP866) or U+00C0 (cp1252).
  const struct {
    const char* encoding;
    const char* byte;
    const char* utf8;
  } cases[] = {{"windows-1251", "\xC0", "\xD0\x90"},
               {"koi8-r", "\xE1", "\xD0\x90"},
               {"cp866", "\x80", "\xD0\x90"},
               {"windows-1252", "\xC0", "\xC3\x80"}};
  for (const auto& c : cases) {
    Fb2Book fb2(write(book(c.encoding, std::string("<book-title>") + c.byte + "</book-title>", "<p>x</p>")),
                cacheDir() + c.encoding);
    ASSERT_TRUE(fb2.load()) << c.encoding;
    EXPECT_EQ(fb2.metadata().title, c.utf8) << c.encoding;
  }
}

TEST_F(Fb2ParserTest, CapturedTextIsBounded) {
  std::string cyrillic;
  for (int i = 0; i < 100000; i++) cyrillic += "\xD0\x90";
  std::string authors;
  for (int i = 0; i < 100; i++) authors += "<author><first-name>" + std::string(100, 'a') + "</first-name></author>";
  std::string markers;
  for (int i = 0; i < 20000; i++) markers += "<emphasis/>";
  Fb2Book fb2(write(book("utf-8",
                         "<book-title>" + cyrillic + "</book-title>" + authors + "<lang>" + cyrillic +
                             "</lang><annotation><p>" + cyrillic + "</p></annotation>",
                         "<p>a" + markers + "b</p>")),
              cacheDir());
  ASSERT_TRUE(fb2.load());
  const auto& m = fb2.metadata();
  EXPECT_LE(m.title.size(), 120u);
  EXPECT_LE(m.author.size(), 512u);
  EXPECT_LE(m.lang.size(), 4001u);
  EXPECT_LE(m.annotation.size(), 4002u);
  EXPECT_EQ(m.annotation.size() % 2, 1u);  // whole two-byte letters and the newline
}
