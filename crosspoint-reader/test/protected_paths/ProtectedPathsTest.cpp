#include <gtest/gtest.h>

#include "network/ProtectedPaths.h"
#include "network/RequestGuard.h"

using protectedpaths::isPluginPath;
using protectedpaths::isProtectedName;
using protectedpaths::isProtectedPath;
using protectedpaths::isSensitivePath;
using protectedpaths::openedName;

TEST(ProtectedPaths, CredentialStoresAreSensitive) {
  EXPECT_TRUE(isSensitivePath("/.crosspoint/wifi.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/opds.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/opds_tokens.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/web-proxy.txt"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/web-proxy-2.txt"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/koreader.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/wifi.json.tmp"));
  EXPECT_TRUE(isSensitivePath("/.CrossPoint/WIFI.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/lcp_passphrases.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/lcp_device.json"));
  EXPECT_TRUE(isSensitivePath("/.CrossPoint/LCP_Device.json.tmp"));
}

TEST(ProtectedPaths, SpellingVariantsCannotDodgeTheMatch) {
  EXPECT_TRUE(isSensitivePath("/.crosspoint/./wifi.json"));
  EXPECT_TRUE(isSensitivePath("//.crosspoint//wifi.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/plugins/../wifi.json"));
  EXPECT_TRUE(isSensitivePath(".crosspoint/opds.json"));
}

TEST(ProtectedPaths, NamesSdFatWouldTrimOrAliasStillMatch) {
  EXPECT_TRUE(isSensitivePath("/.crosspoint/wifi.json."));
  EXPECT_TRUE(isSensitivePath("/.crosspoint./wifi.json"));
  EXPECT_TRUE(isSensitivePath("/ .crosspoint/ wifi.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint ./opds.json"));
  EXPECT_TRUE(isSensitivePath("/CROSSP~1/wifi.json"));
  EXPECT_TRUE(isSensitivePath("/.crosspoint/WIFI~1.JSO"));
  EXPECT_TRUE(isSensitivePath("/CROSSP~1/WIFI~1.JSO"));
  EXPECT_TRUE(isSensitivePath("/CROSSP~1"));                 // WebDAV PROPFIND would list the stores
  EXPECT_FALSE(isSensitivePath("/Books/Photos/IMG~1.JPG"));  // too deep to reach a store
  EXPECT_FALSE(isSensitivePath("/Books/a~b.epub"));
}

TEST(ProtectedPaths, EverythingElseStaysReachable) {
  EXPECT_FALSE(isSensitivePath("/.crosspoint/settings.json"));
  EXPECT_FALSE(isSensitivePath("/.crosspoint/library.idx"));
  EXPECT_FALSE(isSensitivePath("/.crosspoint/month-wallpaper.json"));
  EXPECT_FALSE(isSensitivePath("/.fonts/Noto/Noto_14.cpfont"));
  EXPECT_FALSE(isSensitivePath("/Books/wifi.json"));
}

TEST(ProtectedPaths, PluginPathRules) {
  EXPECT_FALSE(isPluginPath("/.crosspoint/plugins/../wifi.json"));
  EXPECT_FALSE(isPluginPath("/.crosspoint/./koreader.json"));
  EXPECT_FALSE(isPluginPath("relative/path"));
  EXPECT_FALSE(isPluginPath("/"));
  EXPECT_TRUE(isPluginPath("/.crosspoint/month-wallpaper.json"));
  EXPECT_TRUE(isPluginPath("/Books/new.epub"));
}

TEST(ProtectedPaths, OpenedNameIsWhatSdFatOpens) {
  EXPECT_EQ(openedName("Books"), "Books");
  EXPECT_EQ(openedName("  a b.epub. ."), "a b.epub");
  EXPECT_EQ(openedName(".fonts"), ".fonts");
  for (const char* nothing : {"", "  ", ".", "..", " . "}) EXPECT_EQ(openedName(nothing), "") << nothing;
}

TEST(ProtectedPaths, DotfilesAndSystemFoldersAreProtectedNames) {
  for (const char* name : {".crosspoint", ".DS_Store", ".", "System Volume Information", "XTCache"}) {
    EXPECT_TRUE(isProtectedName(name)) << name;
  }
  // Spellings that open the same item.
  for (const char* name : {" .crosspoint", "  .", "XTCache.", " XTCache ", "System Volume Information. .", "xtcache",
                           "SYSTEM VOLUME INFORMATION"}) {
    EXPECT_TRUE(isProtectedName(name)) << name;
  }
  for (const char* name : {"", " ", "Books", "a.epub", "XTCacheArchive", "My XTCache", "System Volume"}) {
    EXPECT_FALSE(isProtectedName(name)) << name;
  }
}

TEST(ProtectedPaths, ProtectedPathChecksEverySegment) {
  EXPECT_TRUE(isProtectedPath("/.hidden/book.epub"));
  EXPECT_TRUE(isProtectedPath("/Books/.hidden"));
  EXPECT_TRUE(isProtectedPath("/Books/ .hidden/book.epub"));
  EXPECT_TRUE(isProtectedPath("/System Volume Information/IndexerVolumeGuid"));
  EXPECT_TRUE(isProtectedPath("/XTCache./fontPos.txt"));
  EXPECT_TRUE(isProtectedPath("/xtcache/fontPos.txt"));
  EXPECT_TRUE(isProtectedPath("/CROSSP~1/settings.json"));
  EXPECT_FALSE(isProtectedPath(""));
  EXPECT_FALSE(isProtectedPath("/"));
  EXPECT_FALSE(isProtectedPath("/Books/a.epub"));
  EXPECT_FALSE(isProtectedPath("/Books/XTCacheArchive/v1..2.epub"));
}

TEST(ProtectedPaths, BrowserDataAndPageCacheAreSensitive) {
  for (const char* path : {"/.crosspoint/web-history.txt", "/.crosspoint/web-bookmarks.txt",
                           "/.crosspoint/web-readlater.txt", "/.crosspoint/web-offline/p1.wrl",
                           "/.crosspoint/webimg/a.raw", "/.crosspoint/web-start.txt", "/.crosspoint/rss_server.json",
                           "/.crosspoint/lite-page.tmp", "/.crosspoint/stream-frame.png", "/.crosspoint/WEB-HI~1.TXT",
                           "/cache/nav", "/CACHE/Nav/web/x.bin", "/cache/./nav/rss/feeds.json", "cache//nav./opds"}) {
    EXPECT_TRUE(isSensitivePath(path)) << path;
  }
  EXPECT_FALSE(isSensitivePath("/cache"));
  EXPECT_FALSE(isSensitivePath("/cache/navigation.epub"));
}

TEST(ProtectedPaths, FoldersHoldingProtectedFiles) {
  EXPECT_TRUE(protectedpaths::holdsSensitivePath("/cache"));
  EXPECT_TRUE(protectedpaths::holdsSensitivePath("/.crosspoint"));
  EXPECT_FALSE(protectedpaths::holdsSensitivePath("/cac"));
  EXPECT_FALSE(protectedpaths::holdsSensitivePath("/Books"));
}

TEST(RequestGuard, Host) {
  using requestguard::isAllowedHost;
  for (const char* host : {"", "192.168.1.20", "192.168.4.1:80", "[fe80::1]:80", "crosspoint.local", "Reader-AB", "crosspoint",
                           "CrossPoint:80"}) {
    EXPECT_TRUE(isAllowedHost(host, "reader-ab")) << host;
  }
  for (const char* host : {"evil.example", "192.168.1.20.evil.example", "local", "reader-ab.evil.example", "12345", "reader.lan",
                           "crosspoint.lan", "crosspoint.evil.example"}) {
    EXPECT_FALSE(isAllowedHost(host, "reader-ab")) << host;
  }
}

TEST(RequestGuard, Origin) {
  using requestguard::isSameOrigin;
  EXPECT_TRUE(isSameOrigin("", "192.168.1.20"));
  EXPECT_TRUE(isSameOrigin("http://192.168.1.20", "192.168.1.20:80"));
  EXPECT_TRUE(isSameOrigin("http://CrossPoint.local", "crosspoint.local"));
  EXPECT_FALSE(isSameOrigin("null", "192.168.1.20"));
  EXPECT_FALSE(isSameOrigin("http://evil.example", "192.168.1.20"));
  EXPECT_FALSE(isSameOrigin("https://192.168.1.20", "192.168.1.20"));
  EXPECT_FALSE(isSameOrigin("http://192.168.1.20:8080", "192.168.1.20"));
}

TEST(RequestGuard, WebSocketOrigin) {
  const auto ok = [](const char* origin) {
    return requestguard::isReaderOrigin(origin, "192.168.1.20", "0.0.0.0", "reader-ab");
  };
  EXPECT_TRUE(ok("http://192.168.1.20"));
  EXPECT_TRUE(ok("http://192.168.1.20:81"));
  EXPECT_TRUE(ok("http://crosspoint.local"));
  EXPECT_TRUE(ok("http://reader-ab"));
  EXPECT_TRUE(ok("file://"));
  EXPECT_FALSE(ok("null"));
  EXPECT_FALSE(ok("http://192.168.1.21"));
  EXPECT_FALSE(ok("http://evil.local"));
  EXPECT_FALSE(ok("http://evil.example"));
}

TEST(RequestGuard, ContentType) {
  EXPECT_TRUE(requestguard::isJsonContentType("application/json"));
  EXPECT_TRUE(requestguard::isJsonContentType("Application/JSON; charset=utf-8"));
  EXPECT_FALSE(requestguard::isJsonContentType(""));
  EXPECT_FALSE(requestguard::isJsonContentType("text/plain"));
  EXPECT_FALSE(requestguard::isJsonContentType("application/jsonp"));
}
