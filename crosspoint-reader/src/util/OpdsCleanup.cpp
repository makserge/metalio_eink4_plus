#include "OpdsCleanup.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>

#include <string>
#include <vector>

#include "OpdsServerStore.h"
#include "OpdsTokenStore.h"
#include "network/CoverCache.h"
#include "network/NavCache.h"
#include "util/TaskWatchdog.h"

namespace OpdsCleanup {
namespace {
constexpr const char* FEED_DIR = "/cache/nav/opds";
constexpr uint32_t COVER_WAIT_MS = 3000;

// Key of the saved sign-in; same form as OpdsBookBrowserActivity::tokenKey().
std::string tokenKey(const OpdsServer& server) { return server.url + '\x1f' + server.username; }

// Deletes the files (not the folders) in dir. In batches: removing while iterating a FAT directory is
// not safe.
bool removeFiles(const char* dir) {
  constexpr size_t BATCH = 32;
  std::vector<std::string> names;
  names.reserve(BATCH);
  while (true) {
    names.clear();
    {
      HalFile d = Storage.open(dir);
      if (!d || !d.isDirectory()) return true;  // no folder: nothing cached
      for (HalFile f = d.openNextFile(); f && names.size() < BATCH; f = d.openNextFile()) {
        char name[64];
        if (!f.isDirectory() && f.getName(name, sizeof(name)) > 0) names.emplace_back(name);
      }
    }
    if (names.empty()) return true;
    for (const auto& name : names) {
      if (!Storage.remove((std::string(dir) + "/" + name).c_str())) return false;
    }
    resetTaskWatchdogIfSubscribed();
    delay(1);
  }
}

void clearCaches() {
  bool ok = true;
  if (NavCache::enabled()) {
    NavCache::clearNamespace(NavCache::Ns::Opds);  // memory and SD; the files go in the background
  } else {
    ok = removeFiles(FEED_DIR);
  }
  ok = CoverCache::release(CoverCache::DIR, COVER_WAIT_MS) && removeFiles(CoverCache::DIR) && ok;
  if (ok) {
    LOG_INF("OPS", "OPDS cache cleared");
  } else {
    LOG_ERR("OPS", "OPDS cache not fully cleared");
  }
}
}  // namespace

bool removeServer(const size_t index) {
  const OpdsServer* server = OPDS_STORE.getServer(index);
  if (!server) return false;
  const std::string key = tokenKey(*server);
  if (!OPDS_STORE.removeServer(index)) return false;

  bool keyStillUsed = false;
  for (const auto& other : OPDS_STORE.getServers()) keyStillUsed = keyStillUsed || tokenKey(other) == key;
  if (!keyStillUsed && !OPDS_TOKENS.put(key, OpdsTokens{})) LOG_ERR("OPS", "Saved sign-in not removed");

  clearCaches();
  return true;
}

}  // namespace OpdsCleanup
