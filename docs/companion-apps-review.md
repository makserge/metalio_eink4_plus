# Companion apps review (Part 6)

Note: this review is historical. It describes the old `/v1` proxy and the old reader-mode browser. They are replaced by the `_einkproxy._tcp` proxies (Lite and Stream) described in INKBROWSER-GUIDE.md section 2 and 8.

Scope: which self-hosted helpers the Metalio E-Ink4 Plus fork still needs.
Legend: [CODE] = verified in this repo's source today. [GK] = general knowledge, NOT checked against current docs;
versions and feature lists are deliberately not stated. Verify before building on any [GK] claim.

## 1. What the repo actually does today [CODE]

- Proxy client: `src/activities/browser/WebProxy.cpp`. Config is one SD file `/.crosspoint/web-proxy.txt`
  (line 1 `host:port`, optional line 2 token). The link is plain `http://` (no TLS to the proxy; LAN only).
  Headers: `X-Reader-Id` (Wi-Fi MAC), optional `X-Proxy-Token`.
- Health: `GET /v1/health`, 2 s timeout, answer must contain "inkproxy". Result cached 60 s (also failures).
  A dead proxy never blocks direct fetching for long.
- Page: `GET /v1/page?url=...` returns JSON. Fields read by the device (WebPageProbe.cpp): `ok`, `error`,
  `final_url`, `title`, `http_status`, `links[{url,text}]`, `images[{url,alt}]`, and the extracted XHTML in the
  readable field. Body cap 1 MB, timeout 30 s. On any failure the device falls back to its own direct fetch.
- Forms: `POST /v1/submit` with JSON `{action, method, content_type, body}`. Not retried after a processed POST.
- Image: `GET /v1/img?url=...&w=...&h=...&bpp=1` returns a finished **1-bit BMP** (WebImage.cpp), max 4 MB,
  cached on SD, direct decode is the fallback. So the current proxy contract is 1-bit, not 4-bit gray.
- Direct path: Lexbor reader mode, numbered links, forms, cookies, JPEG/PNG/GIF decoded on device to 1-bit BMP.
- Device API `src/network/ReaderApi.cpp` (WebServer on port 80, only while the mini server runs):
  `GET /api/v1/status` (name, firmware, battery percent, Wi-Fi RSSI, read-later queue counts),
  `GET /api/v1/bookmarks`, `GET/POST /api/v1/readlater` (POST `{url,title}`, body max 1024 B, scheme http/https only,
  answers added / exists / full 507). No auth on this API [CODE: no check visible in the file].
- Read-later queue: `WebReadLater` stores fetched pages as files on SD ("WRL1" header + XHTML, hash-checked, cut at
  paragraph end when too big). Fetch happens on the device (WebPageProbe), so queued pages need no server.
- Not found in repo: `companion-ha/` folder, `PROXY-API.md` (referenced in WebProxy.h), no MQTT, no ESPHome, no
  webhook client, no EPUB/dashboard sync. The server side of `/v1/*` is therefore unreviewed here.

## 2. Web, readability, image proxy

What the device does natively [CODE]: HTML parse with Lexbor, text extraction, links, forms, cookies, TLS 1.2/1.3,
JPEG/PNG/GIF to 1-bit.
What it cannot do [CODE by absence of decoders; GK for how common each case is]:
- Pages that render content only with JavaScript (SPAs, many news/app sites): static HTML is empty or a shell. Needs
  server-side rendering. [GK] A headless browser (Playwright/Browserless) is the usual tool.
- Cookie walls and consent overlays: static HTML often still has the text, but some sites serve a blocker page.
  A headless browser with stored consent or an ad/consent filter helps. [GK]
- Paywalls: not reliably solvable by any app; do not promise it. Archive/printable variants are site-specific. [GK]
- WebP and AVIF images: no decoder in the image path listed above (JPEG/PNG/GIF only). Many CDNs serve WebP/AVIF
  by `Accept` header or `srcset`. Either the proxy transcodes, or the device sends an Accept header limited to
  JPEG/PNG [GK, header behaviour of CDNs varies]. Proxy transcoding is the sure way.
- Big images: decoding large JPEG/PNG on ESP32 is slow and RAM heavy [GK]; the proxy already offloads this.
- Gray levels: proxy asks `bpp=1`. The panel has 16 gray levels, so a 4-bit option would be a new contract
  (device must accept a 4-bit BMP or raw, and the renderer must draw it). Not present today. [CODE]

Conclusion: ONE small proxy (the existing `/v1/*` contract) covers JS rendering, WebP/AVIF transcoding and dithering.
The proxy is the only companion that fixes a real device limit. Everything else below is a convenience.

## 3. Recommendation table

| App | Verdict | Why |
|---|---|---|
| Own `/v1` readability + image proxy (headless browser + Readability-style extractor + Pillow/libvips-style dither) | **Needed now** | Only fix for SPAs, WebP/AVIF, consent walls, heavy images. Contract already implemented on device. Server code not in this repo; confirm it exists. |
| Browserless / Playwright (as the renderer inside that proxy) | Needed now, as a part, not a separate service | Provides JS rendering. Run it only behind the proxy, keep it off the device path. [GK: resource use is high, several hundred MB RAM typical; unverified] |
| Mozilla Readability (library, used server side) | Needed now, as a part | Article extraction before the XHTML is built. [GK] Device Lexbor extraction already covers simple pages. |
| Wallabag | Optional | Saves/cleans articles, has its own apps and API. [GK] Overlaps the proxy plus the device read-later queue. Only useful if you want an archive and tags. Importing its articles to the device needs new code. |
| Shiori | Optional / mostly redundant | Bookmark archiver. [GK] Device already has bookmarks and a queue. |
| Linkwarden | Optional / mostly redundant | Same role as Shiori with collections and full-page archive. [GK] Pick at most one of Wallabag/Shiori/Linkwarden. |
| Calibre-Web / Kavita / Komga (OPDS) | Needed only for a library you already own | Device has an OPDS browser [from task context, not re-read here]. These are just OPDS sources. Calibre-Web fits EPUB books; Komga/Kavita fit comics and manga. [GK] Not part of web browsing. Pick by content, not by device need. |
| FreshRSS / Miniflux | Optional | RSS aggregation. [GK] Both can expose feeds or full-text; the device has no RSS reader in the files read here. Feed items can go to `/api/v1/readlater` via a script. Miniflux is lighter, FreshRSS has more features. [GK, unverified] |
| Home Assistant (as hub) | Optional | See section 4. Nothing in firmware depends on it. |
| MQTT broker (Mosquitto etc.) | Optional, only with a wake-time design | See section 4. |
| ESPHome | Redundant for this device | ESPHome is its own firmware framework. [GK] This firmware is CrossPoint (PlatformIO); mixing them is not practical. Use plain HTTP/MQTT from the existing code instead. |

## 4. Home Assistant without hurting battery

Facts [CODE]: the device already serves a status endpoint with battery %, RSSI and queue counts, but only while its
mini web server runs (WebServer on port 80, polled by `poll()`). Wi-Fi is not always on. The proxy client is a pull
client (device calls out). Nothing pushes.

Design rules (engineering reasoning, not verified by measurement):
1. The device should be the client, never a permanent server. A listening socket forces Wi-Fi to stay awake.
2. Do only short, scheduled or user-triggered sessions: wake, connect, do one round of work, disconnect.
3. Do not hold an MQTT connection open on battery. A persistent MQTT session means periodic keep-alive traffic and
   no deep Wi-Fi power save [GK]. Prefer one HTTP POST per wake over MQTT. Use MQTT only if the device is on USB power.

Telemetry (battery, reading progress, scene):
- Best: on each Wi-Fi wake the device POSTs one small JSON (battery %, RSSI, current book + percent) to an HA
  webhook (HA webhook triggers accept HTTP POST [GK]) or to a tiny endpoint on the proxy host. No broker needed.
- HA then makes sensors from it (template/REST/MQTT-discovery, [GK] check current docs for the exact method).
- Stale data is acceptable: show "last seen" in HA. Never poll the device from HA.
- `GET /api/v1/status` is fine as a manual/on-demand check when the mini server is on; do not poll it on a timer.

Dashboard image endpoint:
- Serve a ready image from the proxy host or HA: 684x1216, rendered at the target size. Today the contract is 1-bit
  BMP (`bpp=1`); a 4-bit gray variant (16 levels) needs a new `bpp=4` option plus device support. Not built.
- PNG vs raw: raw 4-bit is 684*1216/2 = about 416 KB; 1-bit is about 104 KB (plus header). Calculation from the stated
  resolution, not measured. PNG decode costs CPU time on the ESP32 [GK]; a ready BMP/raw file avoids it.
- Cache on SD with the page URL/size as key (the image cache pattern in WebImage.cpp [CODE]); fetch only when the
  ETag/timestamp changes [GK: needs the proxy to send ETag; not in current code]. A refresh then costs one request.
- Refresh only on wake or user action. E-ink keeps the picture with zero power, so a stale dashboard costs nothing.

Push of articles/EPUBs into a sync queue:
- Articles: HA automation/webhook/shell script POSTs `{url,title}` to `POST /api/v1/readlater` [CODE]. This only works
  while the device mini server is on. For a sleeping device, queue on the server side and let the device pull.
- Recommended: add a pull endpoint on the proxy host (e.g. `GET /v1/queue`) that returns pending items; the device
  asks once per wake, then fetches pages itself or via `/v1/page`. The device queue already stores to SD [CODE].
  Name and shape of that endpoint are a proposal, not existing.
- EPUBs: same pull model, file list with size + hash, download to SD with resume. No code exists for this yet.
  Do not push to the device; that needs it awake and open.
- Security: `/api/v1/*` has no auth in the file read. Keep it LAN-only and off whenever not needed. Add the same
  `X-Proxy-Token` check before using it from automations. [CODE: absence of check; fix is a suggestion]

## 5. What to build first

1. Confirm the server side of `/v1/health`, `/v1/page`, `/v1/submit`, `/v1/img` exists and is documented
   (`PROXY-API.md` is referenced but missing in this repo copy). Without it, nothing else matters.
2. Add WebP/AVIF handling in the proxy `/v1/img` (transcode to the 1-bit BMP). Smallest change, fixes a known gap.
3. Add a `bpp=4` image option (proxy + device decode/draw) to use the 16 gray levels; test with a dashboard image.
4. Pull-based sync: `GET /v1/queue` on the proxy host, consumed once per Wi-Fi wake by the existing read-later queue.
5. One-shot telemetry POST at the end of each wake session (battery, progress) to an HA webhook. No MQTT.
6. Only then optional apps: Miniflux/FreshRSS feeding the queue, one of Wallabag/Shiori/Linkwarden if an archive is wanted.

## 6. Not verified

- No current docs of Wallabag, Shiori, Linkwarden, Calibre-Web, Kavita, Komga, FreshRSS, Miniflux, Browserless,
  Playwright, Home Assistant, ESPHome were read. All statements about them are general knowledge.
- No power measurement was made. Battery arguments are reasoning only.
- The proxy server implementation was not found in the repo; its behaviour is inferred from the device client.
- OPDS browser and wolfSSL TLS facts come from the task description, not from files read for this review.
