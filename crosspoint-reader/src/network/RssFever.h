#pragma once
// inkbrowser fork: News reader source "self-hosted aggregator" over the Fever API.
//
// WHAT THE SERVER MUST PROVIDE
//   * A Fever API endpoint. FreshRSS: enable "API access" in Settings > Authentication, set an API password
//     for the user (Profile), the endpoint is  https://<host>/api/fever.php  (a base address that ends in
//     ".php" gets "?api" appended). Miniflux: Settings > Integrations > Fever, endpoint https://<host>/fever/
//     (any other base address gets "/?api" appended). Enter the base address as shown there.
//   * Fever user name + password: api_key = md5("<user>:<password>"), exactly as the Fever spec says (the
//     "user" is the e-mail / user name of the Fever account; with Miniflux the Fever user name and its own
//     Fever password, with FreshRSS the user name and the API password). Both are typed on the device.
//   * HTTPS is strongly recommended: the api_key is a replayable credential, readable on plain http.
//     For a public host name the certificate is checked (TlsTrust.h; needs a synced clock), so a self-signed
//     or private-CA certificate is refused there. Private IPs, ".local" and single-label names are not checked.
//     Redirects are followed only on the same origin (or http -> https of the same host).
//   * Calls used (all HTTP POST, form body "api_key=<md5>[&...]", JSON answers, keep-alive):
//       ?api                          "auth":1 = login ok
//       ?api&feeds                    feed titles (id, title)
//       ?api&unread_item_ids          read state of the server -> local articles marked read
//       ?api&items[&since_id=<n>]     50 items per call: id, feed_id, title, url, html, created_on_time, is_read
//       ?api  + mark=item&as=read|unread&id=<id>   read state of local articles -> server
//                                     ("unread" is a FreshRSS / Miniflux extension of the Fever spec)
//     Item ids may be 64 bit (FreshRSS); numbers or strings are both accepted.
//
// HOW IT FITS THE READER
//   The whole server is ONE virtual feed in feeds.json (url "fever:<base>", RssFeed::isServer()), shown by
//   RssFeedListActivity as the row "Server: <host>". Its articles are ordinary RssIndex entries (folder
//   /cache/nav/rss/<hash>/, readable XHTML from RssText::toReadable, thumbnails via CoverCache), so the
//   article screen needs no change. The Fever feed title of an article is shown in its header line and
//   in front of its snippet. RssIndex keeps the newest 100 articles; the server cursor (since_id) lives
//   in the settings file, only UNREAD items are fetched into the index (read ones are skipped).
//   Reading state: RssArticle::extSent marks "the server was told the article is read". At the start of the
//   next sync every article whose read flag differs from it is POSTed as mark=item&as=read or as=unread
//   (max 200 per sync), then unread_item_ids is fetched and local unread articles the server already has as read are
//   marked read locally. No queue file is needed: the index is the queue.
//
// MEMORY: one items answer (50 items with html) is read into a PSRAM PsBuffer (limit 2 MB; larger = error
//   "server answer too large"), parsed with ArduinoJson (PSRAM allocator, filtered to the needed fields)
//   and released before the pictures are fetched. The StreamingJsonParser was not used: its token buffer
//   is 2 KB and item html is longer.
//
// SETTINGS: /.crosspoint/rss_server.json, password XOR-obfuscated with the device key
//   (obfuscation::obfuscateToBase64, like KOReaderCredentialStore). Obfuscation is not encryption.
#include <PersistableStore.h>

#include <cstdint>
#include <string>

#include "RssSync.h"

namespace freeink {
class SecureHttpClient;
}

namespace rss {
namespace fever {

class ServerStore : public PersistableStore<ServerStore> {
 public:
  static constexpr size_t MAX_BASE = 300;
  static constexpr size_t MAX_USER = 120;
  static constexpr size_t MAX_PASS = 200;

  static const char* getFilePath() { return "/.crosspoint/rss_server.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  bool configured() const { return !base_.empty() && !user_.empty() && !pass_.empty(); }
  const std::string& base() const { return base_; }
  const std::string& user() const { return user_; }
  const std::string& password() const { return pass_; }
  uint64_t sinceId() const { return sinceId_; }

  // Normalizes the address ("https://" added, trailing "/" dropped). False when it is not usable.
  // Changing the address or user resets the cursor. Does not save.
  bool set(const std::string& base, const std::string& user, const std::string& password);
  void clear();
  void setSinceId(uint64_t id) { sinceId_ = id; }

 private:
  ServerStore() = default;
  friend class PersistableStore<ServerStore>;
  std::string base_, user_, pass_;
  uint64_t sinceId_ = 0;
};

// Loads the settings once (cheap to call again; does nothing when already loaded).
ServerStore& store();

// "fever:<base>" and its fnv1a32: the virtual feed's address / folder hash. Needs a configured server.
std::string feedUrl();
uint32_t feedHash();
// "host" of the configured base address, for row titles.
std::string hostName();

// Blocking server sync on the caller's task (the RssSync worker), using its kept-alive client. Never throws;
// the result goes through RssSync::applyResults like a feed's. `images`: the CoverCache namespace is open.
RssSync::FeedResult sync(freeink::SecureHttpClient& http, const RssSync::Options& options,
                         RssSync::Progress& progress, const RssSync::ProgressFn& onProgress, bool images);

}  // namespace fever
}  // namespace rss
