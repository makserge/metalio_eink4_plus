# E-ink Proxy (Android)

Phone-side proxy for a 684x1216, 16-gray, touch e-ink reader. A foreground service runs NanoHTTPD
and renders pages in an off-screen WebView. Kotlin, minSdk 26, targetSdk 34, Gradle Kotlin DSL.
No Gradle wrapper jar is included.

## Build

- Android Studio (Hedgehog or newer, JDK 17): open this folder, let it sync, Run.
- Command line: generate the wrapper once with `gradle wrapper --gradle-version 8.5`, then
  `./gradlew assembleDebug`. APK: `app/build/outputs/apk/debug/app-debug.apk`.

## Use

1. Open the app, set a port (default 8099), switch "Proxy" on (allow notifications). The line below the switch says "On" with the
   address, or "Off. Tap the switch to start."
2. The screen shows `host:port` (prefers wlan0 / ap0, so it works while the phone is on the same Wi-Fi or on its
   own hotspot). The reader finds it by itself (Web browser > menu > Helper for big pages). Home network mode (no token for
   pages, images and Stream) is on by default (switch "Require token" off) and is the same as in the add-on; token mode needs a token
   that you type on the reader yourself. If the phone's secure storage fails, the app says so, uses a separate set of
   settings and requires a token until you switch that off. The service is also advertised as `_einkproxy._tcp`
   (TXT: `type=android`, `ha_ready=0`, `v=1`) via NsdManager.

Stream zoom (setting 'Stream zoom' in the app; 1.0 to 3.0, default 2.0): Stream pages are laid out at 684/zoom x 1216/zoom px and
scaled up, so text is larger on the reader. The PNG is 684 px wide and as high as the reader asked for (`h`, default 1216); tap and scroll coordinates are divided by the
zoom. Applies to new stream sessions. Lite mode is not affected.

Lite mode loads the page at a phone layout of 412x915 CSS px (corrected for the screen density) and runs
`app/src/main/assets/cleaner.js` in it. This file must stay byte-identical to `lite.js` of the Home Assistant add-on:
change both together. The script gets no arguments and never sees the token; image addresses are rewritten in Kotlin
(`LiteHtml.kt`). When a page gives under 200 characters, the script runs once more after 1 s.
Each request uses a new WebView and takes its text only from a document that has an http(s) address of its own, so a
load that never answers, a download or a late callback gives an error and never an older page. One page is loaded at
a time; an answer or an error comes within about 23 s, also for a request that had to wait.

## Protocol

Same API as the Home Assistant add-on. When a token is required, send `X-Token: <token>` (or `?t=`). `GET /info` is open and never returns the token. Port 8099, `type=android`.

Install the debug APK by USB (`adb install -r app/build/outputs/apk/debug/app-debug.apk`) or sideload it.

| Endpoint | Result |
|---|---|
| `GET /info` | `{"name","type":"android","version","ha_ready","modes":["lite","stream"],"w":684,"h":1216}` |
| `GET /lite?url=&w=660` | cleaned HTML, header `X-Title` (percent-encoded UTF-8); images rewritten to `/img?u=&w=&t=`, links absolute, search forms kept. Header `X-Lite: chars=N;forms=N;challenge=0\|1`; `challenge=1` means the page is a robot check, which the proxy only reports |
| `GET /img?u=&w=` | PNG, 16-level Floyd-Steinberg, max width w, cached in cacheDir. 8-bit gray PNG (values n*17); `&bits=4` gives a 4-bit PNG |
| `POST /stream/open` `{"url","h"}` | `{"session"}`; `h` = picture height, 200 to 1216, default 1216; when 3 sessions are open, the least recently used one is closed |
| `POST /stream/close` `{"session"}` | `{"closed":bool}`, 200 also for an unknown session |
| `GET /stream/frame?session=&since=&mode=fast\|settle` | 304 if nothing new, else PNG + `X-Frame`, `X-Dirty: x,y,w,h`, `X-Mode`; `X-Settle: 1` when the page was idle for 1.5 s |
| `POST /input` | `{"session","type":"tap\|scroll\|text\|key","x","y","dy","text","key"}` -> `{"changed":bool}` |

Frame modes: `fast` = whole frame (684 x `h`) as a 1-bit dithered black/white PNG (bit depth 1);
`settle` = 16-level PNG (8-bit gray, or `&bits=4`). `X-Dirty` is only a tight box in `fast` when
`since == X-Frame - 1`; otherwise it is the full frame. A `settle` request is answered once per frame
even if `since` is current. Stream dithering is ordered (Bayer) so diffs stay local.

Errors are JSON `{"error": "..."}` (401, 403 blocked target, host or origin, 404, 413, 422, 502, 503 WebView too old, 504 too slow or busy).
A Stream session whose page crashed is removed and gives 404.
Session cap 3, idle expiry 5 min.

## Security notes

- SSRF guard: http/https only; hosts must resolve only to public addresses. Refused are private, loopback, link-local,
  CGNAT and other special ranges, 6to4 (`2002::/16`), NAT64 with a private IPv4 inside and the networks of the phone's
  own interfaces. All WebView and `/img` traffic goes through a forward proxy on `127.0.0.1` (`Egress.kt`) that checks
  the resolved address and connects to exactly that one, so redirects, sub-resources, WebSockets, service workers and
  DNS rebinding are covered. A WebView without proxy override support loads nothing (503). A system HTTP proxy of the
  phone is not used for pages. WebRTC and WebTransport objects are removed by a script at document start; this is best
  effort (WebView has no setting), not a guarantee.
- Requests are answered only when `Host` is an IP address, `localhost` or `*.local`, and `Origin` is absent or the
  server's own; otherwise 403. A router name such as `phone.lan` does not work.
- Limits: 24 connections, POST body 64 KB (413), image 10 MB and 40 megapixels, 2 images at a time (16 waiting), 20 s
  per image (504).
- `/lite` HTML is reduced to the tags and attributes that `cleaner.js` writes, and is sent with a sandbox
  Content-Security-Policy (a desktop browser does not submit its forms) and `Referrer-Policy: no-referrer`.
- Cookies and site data are shared by all clients. The button "Clear cookies and site data" removes them; a part
  (service workers, IndexedDB) is removed when the app process starts the next time.
- Cleartext: `res/xml/network_security_config.xml` permits http because arbitrary http sites are
  needed; it is documented there and can be tightened per domain.
- The proxy is plain HTTP on your LAN/hotspot; the token travels in clear. Use trusted networks.

## Changes

0.3.1 (versionCode 4): security fixes, see "Security notes": guard proxy for all page and image traffic, Host/Origin
check, size and concurrency limits, `/lite` sanitizing and headers, more blocked ranges, button to clear site data.

## Not verified

Version 0.3.1 has not been run on a phone: the WebView proxy override, pages over it (http, https, WebSocket), `/img`
through it, the WebRTC script and clearing of site data need a test on the device. Also still open from 0.3.0: Lite at the new layout width, the new WebView per
request, the stop during a load, a renderer crash, the retry, `/stream/close` and the
closing of the oldest session need a test on the device.
