#include "HttpDownloader.h"

#include <Arduino.h>
#include <Logging.h>
#include <ResumableFetch.h>

#include <algorithm>
#include <functional>
#include <string>

#include "SdWriteBehind.h"
#include "TlsTrust.h"
#include "WifiPowerSaveGuard.h"

extern "C" void wolfSSL_Arduino_Serial_Print(const char* const msg) { LOG_DBG("WOLFSSL", "%s", msg); }

namespace {
// Per-socket-op timeout. Some OPDS download endpoints are slow to send headers
// (>15s) and chunked catalogs stall mid-body, so 15s killed them. 60s gives
// slow servers room.
constexpr int HTTP_TIMEOUT_MS = 60000;

constexpr int MAX_REDIRECTS = 5;

// postForm response cap: token responses are small JSON; a misbehaving server
// must not balloon the heap.
constexpr size_t MAX_RESPONSE_BYTES = 4096;

void applyCommonClientSetup(freeink::SecureHttpClient& http) {
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setInsecure();
  // setUserAgent replaces SecureHttpClient's built-in UA; addHeader would
  // append a second User-Agent header, which strict servers reject (aiohttp
  // answers 400 "Duplicate 'User-Agent' header found").
  http.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
}

// Overwrites a string that may hold a password (volatile: the optimizer must not drop the writes).
void wipeString(std::string& s) {
  volatile char* p = s.empty() ? nullptr : &s[0];
  for (size_t i = 0; p && i < s.size(); i++) p[i] = 0;
  s.clear();
}

// Written after every request, and read by the UI right after a failure.
int g_lastStatus = 0;
// Whether the last answer came from another origin than the request started at.
bool g_lastRedirected = false;
// Content-Disposition of the last successful GET response ("" when absent).
std::string g_lastContentDisposition;

// All HTTP(S) fetches go through wolfSSL (the firmware's only TLS stack: it
// speaks TLS 1.3 and reads large bodies reliably). Plain-http URLs still use a
// WiFiClient here, so this is safe for non-TLS targets too. A body cut short
// mid-transfer resumes with a Range request (see ResumableFetch.h).
HttpDownloader::DownloadError runGetSecure(const std::string& url, const std::string& username,
                                           const std::string& password,
                                           const std::vector<HttpDownloader::Header>& headers,
                                           const freeink::FetchSink& sink, const bool* cancelFlag = nullptr,
                                           size_t* bytesOut = nullptr, const bool downgradeRedirectsToHttp = false,
                                           freeink::SecureHttpClient** clientOut = nullptr,
                                           const bool verifyTls = false) {
  WifiPowerSaveGuard psGuard;
  freeink::FetchOptions options;
  options.redirectToHttp = downgradeRedirectsToHttp;
  bool answeredBySameOrigin = true;
  bool insecureHop = false;  // a verified fetch was redirected to plain http: take nothing from it
  freeink::FetchSink guarded = sink;
  guarded.write = [&sink, &insecureHop](const uint8_t* data, size_t len) {
    return !insecureHop && sink.write(data, len);
  };
  const freeink::FetchResult result = freeink::fetchResumable(
      url, options,
      [&](freeink::SecureHttpClient& http, const bool sameOrigin) {
        if (clientOut) *clientOut = &http;
        answeredBySameOrigin = sameOrigin;
        applyCommonClientSetup(http);
        if (verifyTls) {
          tls_trust::apply(http, true);  // every hop, redirects included
          // Not connected yet, so tcpConnected() is true only for a plain-http URL.
          if (http.tcpConnected()) insecureHop = true;
        }
        // Credentials and caller headers stay with the starting origin; a
        // redirect elsewhere (or to plain http) gets neither.
        if (sameOrigin) {
          if (!username.empty() && !password.empty()) http.setBasicAuth(username, password);
          for (const auto& h : headers) http.addHeader(h.first, h.second);
        }
        LOG_DBG("HTTP", "wolfSSL GET: %s (heap %u, max block %u)", url.c_str(), (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap());
      },
      guarded, [cancelFlag, &insecureHop] { return insecureHop || (cancelFlag && *cancelFlag); });
  if (bytesOut) *bytesOut = result.bytes;
  // FetchResult::status is -1 when no response arrived (bad URL, DNS, connect, TLS).
  g_lastStatus = result.status < 0 ? 0 : result.status;
  g_lastRedirected = !answeredBySameOrigin;

  if (insecureHop) {
    LOG_ERR("HTTP", "verified download redirected to plain http: %s", url.c_str());
    return HttpDownloader::HTTP_ERROR;
  }
  if (result.aborted) return HttpDownloader::ABORTED;
  if (result.stopped) return HttpDownloader::FILE_ERROR;
  if (result.status == 401 || result.status == 403) {
    LOG_ERR("HTTP", "wolfSSL request unauthorized: status %d: %s", result.status, url.c_str());
    return HttpDownloader::UNAUTHORIZED;
  }
  if (result.status < 200 || result.status >= 300) {
    LOG_ERR("HTTP", "wolfSSL request failed: status %d: %s", result.status, url.c_str());
    return HttpDownloader::HTTP_ERROR;
  }
  if (!result.complete) {
    LOG_ERR("HTTP", "wolfSSL incomplete: got %zu of %zu bytes", result.bytes, result.total);
    return HttpDownloader::HTTP_ERROR;
  }
  return HttpDownloader::OK;
}

}  // namespace

int HttpDownloader::lastStatus() { return g_lastStatus; }

bool HttpDownloader::lastAnswerRedirected() { return g_lastRedirected; }

const std::string& HttpDownloader::lastContentDisposition() { return g_lastContentDisposition; }

bool HttpDownloader::fetchUrl(const std::string& url, const DataCallback& onData, const std::string& username,
                              const std::string& password, const std::vector<Header>& headers) {
  LOG_DBG("HTTP", "Fetching: %s", url.c_str());
  freeink::FetchSink sink;
  sink.write = onData;
  return runGetSecure(url, username, password, headers, sink) == OK;
}

bool HttpDownloader::fetchUrlVerified(const std::string& url, const DataCallback& onData) {
  LOG_DBG("HTTP", "Fetching (verified): %s", url.c_str());
  freeink::FetchSink sink;
  sink.write = onData;
  return runGetSecure(url, "", "", {}, sink, nullptr, nullptr, false, nullptr, true) == OK;
}

bool HttpDownloader::fetchUrl(const std::string& url, const DataCallback& onData, const FetchOptions& options) {
  // OPDS fetches need what fetchResumable withholds: the final HTTP status
  // and a 401 body (auth documents are served as 401 bodies). Direct GET with
  // a manual redirect loop; catalog feeds are small enough that Range resume
  // isn't worth carrying here (books go through downloadToFile, which has it).
  WifiPowerSaveGuard psGuard;
  std::string current = url;
  const std::string startOrigin = freeink::fetchOrigin(url);
  int status = 0;
  bool sinkStopped = false;
  bool complete = false;
  if (options.wwwAuthenticateOut) options.wwwAuthenticateOut->clear();
  std::string method = options.method.empty() ? "GET" : options.method;
  std::string body = method == "GET" ? std::string() : options.body;  // our own copy: dropped on 301/302/303
  const int maxHops = std::min(std::max(options.maxRedirects, 0), MAX_REDIRECTS);
  for (int hop = 0; hop <= maxHops; ++hop) {
    freeink::SecureHttpClient http;
    if (!http.begin(current)) {
      LOG_ERR("HTTP", "bad URL: %s", current.substr(0, current.find('?')).c_str());
      status = 0;
      break;
    }
    applyCommonClientSetup(http);
    if (options.timeoutMs > 0) http.setTimeout(options.timeoutMs);
    // Credentials belong to the starting origin only: a redirect to another
    // origin (a CDN) must not receive them.
    if (freeink::fetchOrigin(current) == startOrigin) {
      if (!options.bearer.empty()) {
        http.addHeader("Authorization", "Bearer " + options.bearer);
      } else if (!options.username.empty() && !options.password.empty()) {
        http.setBasicAuth(options.username, options.password);
      }
      for (const auto& h : options.headers) http.addHeader(h.first, h.second);
    }
    if (!options.accept.empty()) http.addHeader("Accept", options.accept);
    if (!options.acceptLanguage.empty()) http.addHeader("Accept-Language", options.acceptLanguage);
    if (!body.empty() && !options.contentType.empty()) http.addHeader("Content-Type", options.contentType);
    if (options.cookieProvider) {
      const std::string cookie = options.cookieProvider(current);
      if (!cookie.empty()) http.addHeader("Cookie", cookie);  // never logged
    }

    // Without the query: it may hold what was typed into a page.
    LOG_DBG("HTTP", "wolfSSL %s: %s", method.c_str(), current.substr(0, current.find('?')).c_str());
    status = http.sendRequest(method.c_str(), reinterpret_cast<const uint8_t*>(body.data()), body.size(),
                              [&](const uint8_t* data, size_t len) {
      const int st = http.getStatus();
      const bool wanted = (st >= 200 && st < 300) || (options.captureErrorBody && st == 401) ||
                          (options.deliverErrorBodies && st >= 400 && st < 600);
      if (!wanted) return true;  // redirect or error body: drain
      if (!onData(data, len)) {
        sinkStopped = true;
        return false;
      }
      return true;
    }, options.shouldAbort);
    complete = status > 0 && http.responseComplete();
    if (options.wwwAuthenticateOut) *options.wwwAuthenticateOut = http.getCombinedHeader("www-authenticate");
    if (options.responseHeaderName && options.responseHeaderOut)
      *options.responseHeaderOut = status > 0 ? http.getHeader(options.responseHeaderName) : std::string();
    if (options.onSetCookie && status > 0) {  // also from redirect answers (a login sets its cookie on a 302)
      for (const auto& h : http.getHeaders())
        if (h.first == "set-cookie") options.onSetCookie(current, h.second);
    }
    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
      const std::string location = http.getHeader("location");
      std::string next;
      if (location.empty() || !freeink::SecureHttpClient::resolveUrl(current, location, next)) break;
      if (!body.empty()) {
        // A POST is never moved from https to http, and a 307/308 never replays its body at another origin.
        if (current.rfind("https://", 0) == 0 && next.rfind("https://", 0) != 0) break;
        if ((status == 307 || status == 308) && freeink::fetchOrigin(next) != freeink::fetchOrigin(current)) break;
      }
      if (status == 301 || status == 302 || status == 303) {  // POST turns into GET without a body
        if (method != "GET" && method != "HEAD") method = "GET";
        wipeString(body);
      }
      current = next;
      continue;
    }
    break;
  }
  wipeString(body);
  g_lastStatus = status > 0 ? status : 0;
  g_lastRedirected = freeink::fetchOrigin(current) != startOrigin;
  if (options.statusOut) *options.statusOut = g_lastStatus;
  if (options.completeOut) *options.completeOut = complete;
  if (options.finalUrlOut) *options.finalUrlOut = current;
  const bool errorPage = options.deliverErrorBodies && status >= 400 && status < 600;
  return ((status >= 200 && status < 300) || errorPage) && !sinkStopped;
}

bool HttpDownloader::postForm(const std::string& url, const std::string& formBody, std::string& outResponse,
                              int* statusOut) {
  WifiPowerSaveGuard psGuard;
  outResponse.clear();
  freeink::SecureHttpClient http;
  if (!http.begin(url)) {
    LOG_ERR("HTTP", "bad URL: %s", url.c_str());
    if (statusOut) *statusOut = 0;
    return false;
  }
  applyCommonClientSetup(http);
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  LOG_DBG("HTTP", "wolfSSL POST: %s", url.c_str());
  const int status = http.sendRequest("POST", reinterpret_cast<const uint8_t*>(formBody.data()), formBody.size(),
                                      [&outResponse](const uint8_t* data, size_t len) {
                                        const size_t room =
                                            MAX_RESPONSE_BYTES - std::min(outResponse.size(), MAX_RESPONSE_BYTES);
                                        outResponse.append(reinterpret_cast<const char*>(data), std::min(len, room));
                                        return true;
                                      });
  if (statusOut) *statusOut = status > 0 ? status : 0;
  return status >= 200 && status < 300;
}

HttpDownloader::DownloadError HttpDownloader::postToFile(const std::string& url, const std::string& body,
                                                         const std::string& contentType, const std::string& destPath,
                                                         ProgressCallback progress, const bool* cancelFlag) {
  LOG_DBG("HTTP", "POST download: %s -> %s", url.c_str(), destPath.c_str());
  WifiPowerSaveGuard psGuard;

  const std::string partPath = destPath + ".part";
  Storage.remove(partPath.c_str());
  HalFile file;
  if (!Storage.openFileForWrite("HTTP", partPath.c_str(), file)) {
    LOG_ERR("HTTP", "Failed to open file for writing");
    return FILE_ERROR;
  }

  freeink::SecureHttpClient http;
  if (!http.begin(url)) {
    LOG_ERR("HTTP", "bad URL: %s", url.c_str());
    return HTTP_ERROR;
  }
  applyCommonClientSetup(http);
  http.addHeader("Content-Type", contentType);

  SdWriteBehind wb;  // declared after `file`: destroyed (and stopped) before the file handle
  wb.begin(file);    // falls back to direct writes if PSRAM/task unavailable

  size_t downloaded = 0;
  bool writeFailed = false;
  const int status = http.sendRequest(
      "POST", reinterpret_cast<const uint8_t*>(body.data()), body.size(),
      [&](const uint8_t* data, size_t len) {
        const int st = http.getStatus();
        if (st < 200 || st >= 300) return true;  // drain the error body
        if (!wb.write(data, len)) {
          writeFailed = true;
          return false;
        }
        downloaded += len;
        if (progress && http.hasContentLength()) progress(downloaded, http.getContentLength());
        return true;
      },
      [cancelFlag] { return cancelFlag && *cancelFlag; });
  // Flush the write-behind tail (or discard it on failure) BEFORE closing the file.
  if (writeFailed || http.aborted()) {
    wb.abort();
  } else if (!wb.finish()) {
    LOG_ERR("HTTP", "SD write failed");
    writeFailed = true;
  }
  // Close before any remove() on the same path; DESTRUCTOR_CLOSES_FILE would
  // otherwise close only after the remove.
  if (file.isOpen()) file.close();

  DownloadError result = OK;
  if (http.aborted()) {
    result = ABORTED;
  } else if (writeFailed) {
    result = FILE_ERROR;
  } else if (status < 200 || status >= 300) {
    LOG_ERR("HTTP", "POST failed: status %d: %s", status, url.c_str());
    result = HTTP_ERROR;
  } else if (downloaded == 0) {
    LOG_ERR("HTTP", "no data received");
    result = HTTP_ERROR;
  } else if (http.hasContentLength() && downloaded != http.getContentLength()) {
    LOG_ERR("HTTP", "POST response incomplete: %zu of %zu bytes", downloaded, (size_t)http.getContentLength());
    result = HTTP_ERROR;
  }
  if (result != OK) {
    Storage.remove(partPath.c_str());
    return result;
  }
  if (!Storage.replaceFile(partPath.c_str(), destPath.c_str())) {
    LOG_ERR("HTTP", "Failed to move download into place: %s", destPath.c_str());
    Storage.remove(partPath.c_str());
    return FILE_ERROR;
  }
  LOG_DBG("HTTP", "Downloaded %zu bytes", downloaded);
  return OK;
}

HttpDownloader::DownloadError HttpDownloader::downloadToFile(const std::string& url, const std::string& destPath,
                                                             ProgressCallback progress, const bool* cancelFlag,
                                                             const std::string& username, const std::string& password,
                                                             const std::vector<Header>& headers,
                                                             bool downgradeRedirectsToHttp) {
  LOG_DBG("HTTP", "Downloading: %s -> %s", url.c_str(), destPath.c_str());

  // Stage in <dest>.part: a failed or cancelled download never replaces an
  // existing copy, and a partial file never sits under the real name.
  const std::string partPath = destPath + ".part";
  Storage.remove(partPath.c_str());
  HalFile file;
  if (!Storage.openFileForWrite("HTTP", partPath.c_str(), file)) {
    LOG_ERR("HTTP", "Failed to open file for writing");
    return FILE_ERROR;
  }

  SdWriteBehind wb;  // declared after `file`: destroyed (and stopped) before the file handle
  wb.begin(file);    // falls back to direct writes if PSRAM/task unavailable

  // fetchResumable hides response headers, but the client it configures is
  // alive while its body reaches the sink, so read Content-Disposition there.
  g_lastContentDisposition.clear();
  freeink::SecureHttpClient* client = nullptr;
  freeink::FetchSink sink;
  sink.write = [&wb, &client](const uint8_t* data, size_t len) {
    if (client) {
      std::string value = client->getCombinedHeader("content-disposition");
      // A resumed 206 may omit it; a 200 restart replaces the discarded response.
      if (!value.empty() || client->getStatus() != 206) g_lastContentDisposition = std::move(value);
      client = nullptr;
    }
    return wb.write(data, len);
  };
  // Reopening for write truncates: the server restarted the body from byte 0.
  // The writer must be idle (drained) before the handle is closed/reopened.
  sink.rewind = [&file, &partPath, &wb] {
    if (!wb.drain()) {
      wb.abort();
      if (file.isOpen()) file.close();
      return false;
    }
    file.close();
    return Storage.openFileForWrite("HTTP", partPath.c_str(), file);
  };
  sink.progress = progress;

  size_t downloaded = 0;
  DownloadError result =
      runGetSecure(url, username, password, headers, sink, cancelFlag, &downloaded, downgradeRedirectsToHttp, &client);
  // Flush the write-behind tail (or discard it on failure) BEFORE closing the file.
  if (result == OK) {
    if (!wb.finish()) {
      LOG_ERR("HTTP", "SD write failed");
      result = FILE_ERROR;
    }
  } else {
    wb.abort();
  }
  // Close before any remove() on the same path; DESTRUCTOR_CLOSES_FILE would
  // otherwise close only after the remove. A failed rewind leaves no open handle.
  if (file.isOpen()) file.close();

  if (result != OK) {
    Storage.remove(partPath.c_str());
    return result;
  }
  if (downloaded == 0) {
    LOG_ERR("HTTP", "no data received");
    Storage.remove(partPath.c_str());
    return HTTP_ERROR;
  }
  if (!Storage.replaceFile(partPath.c_str(), destPath.c_str())) {
    LOG_ERR("HTTP", "Failed to move download into place: %s", destPath.c_str());
    Storage.remove(partPath.c_str());
    return FILE_ERROR;
  }
  LOG_DBG("HTTP", "Downloaded %zu bytes", downloaded);
  return OK;
}
