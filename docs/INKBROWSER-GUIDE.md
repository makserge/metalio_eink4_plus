# Inkbrowser guide (Metalio E-Ink4 Plus)
For the owner of the reader. It covers what the Inkbrowser fork adds to CrossPoint Reader: the Web browser,
News, the proxies and companion apps and a few reading and Wi-Fi behaviours. Menu names are written as on the screen.
Anything not confirmed from the code is marked "(unverified)". Developers: see the appendix.

Contents: 1 Home screen, 2 Web browser, 3 News, 4 OPDS Browser, 5 Keyboard, 6 Reading, 7 Wi-Fi,
8 Companion apps, 9 Troubleshooting, 10 Appendix for developers.

## 1. Home screen
At the top is the tile for your recent books. Under it is the menu:
| Entry | What it opens |
|---|---|
| Browse Files | The SD card file browser |
| Library | The library list of your books |
| OPDS Browser | Your OPDS book servers. Shown only when at least one server is saved and the plugin system is off. |
| Web browser | The web browser (Direct, Lite or Stream; starts on a local start page by default) |
| News | RSS/Atom feeds and an optional FreshRSS/Miniflux server |
| File Transfer | Upload and manage files over Wi-Fi or USB |
| Settings | All settings |

If plugins are on, an entry named "Plugins" takes the place of "OPDS Browser". "Web browser" and "News" always
show. Their names are fixed English text in the code.

### How to choose an entry
1. Press Previous or Next (side or front buttons) to move the selection. It wraps around at the ends.
2. Press Confirm to open the selected entry.
3. Press Back to return from the screen you opened. On Home itself, Back opens the most recent book, if you
   have one.

Touch works too: tap an entry or a book to open it. A swipe up or down moves the selection. The cover-grid
Home theme splits the buttons: the side page buttons move over the book covers and the front Left/Right
buttons move over the menu tabs. Which theme you have is a Settings choice (unverified). The button hint line
at the bottom shows what each button does on the current screen.

### Where the settings are
Grouped into System, Display, Reader, Controls, Library and Connectivity (names taken from USER_GUIDE.md, not
re-checked on the device). Language and Keyboard Layouts are in System.

## 2. Web browser
The browser has three ways to load a page. It is not a full desktop browser. Pick the way that fits the page.

| Way | Who does the work | Good for |
|---|---|---|
| Direct | The reader fetches the page itself | Simple pages and articles. No setup. |
| Lite | A paired proxy fetches and cleans the page | Heavy pages and big images |
| Stream | A paired proxy renders the page in headless Chromium and sends pictures | Pages with scripts, and the Home Assistant dashboard |

### Start and open a page
1. On Home choose **Web browser**. The reader joins Wi-Fi if needed ("Checking Wi-Fi...").
2. The start page is a local file `/start.html` on the SD card. The reader creates it on first use (a search box
   and a few links); you may edit it. Change the start page in Settings > Network > Web start page: empty = that
   file, the word `last` = the last visited page, or any address.
3. To go elsewhere, open **Go to address**, type an address and confirm.
   "example.com" becomes "https://example.com". Addresses starting with "http" are used as typed.
   An address starting with `sd:` opens a file on the SD card, for example `sd:/web/page.html`
   (no Wi-Fi needed).
4. While a page loads, "Loading (Back = cancel)" is shown. Press Back to stop.

If the first try fails, the browser keeps retrying for up to about 75 seconds (see section 7). A form sent
with POST is never repeated automatically.

### Direct mode
The reader fetches the page and shows it as readable text. Links are underlined inline in the text. Tap a link
to open it. There is no " [n]" link list any more. Press Back to leave the page. A page opened from another
page returns to the one before. Press Confirm or hold the screen to open the menu.

### Lite mode
A paired proxy fetches the page and cleans it. Images are converted to 16-level PNG. Links work by tapping
them, as in Direct mode. If the proxy is down, see "Proxies" below.

### Stream mode
The proxy renders the page in headless Chromium and sends 684x1216 frames. Your taps, swipes and typed text
go back to the page. Stream also shows the Home Assistant dashboard. Stream needs a paired proxy.

How it works: the proxy sends the page as a 684x1216 PNG (first a fast 1-bit frame, then a 16-level frame when
the page is still). Tap = click. The Next and Previous keys and a swipe scroll the page (about 80 percent of the
screen). Hold the screen (or press Confirm) to open the keyboard and type text into the page; Confirm held for 0.8 s forces a full refresh. Back leaves Stream; on a touch-only reader tap the top-left corner to leave (the top-right corner still forces a full refresh). The page's own top-left corner is not clickable. The proxy renders with a zoom (add-on option
`stream_zoom`, default 2.0), so the page is laid out at 342 CSS px and the text is large.

### The menu
Menu rows come first, then forms. The rows include:
| Row | What it does |
|---|---|
| Go to address | Opens the keyboard titled "Address". |
| Bookmarks | Your saved pages (up to 100). |
| History | Pages you loaded (last 50, newest first). Only normal loads are recorded, not form results. |
| Add bookmark | Saves this page. |
| Read later | The read-later list (up to 50 entries). |
| Add to read later | Adds this page. |
| Links | Opens the proxy screen (see "Proxies"). Menu path: Web browser > Links > Proxy. |
| Reload | Fetches this page again from the network, skipping the cache. Does nothing on a form result (POST). |

Tap a link in the text viewer to open it. Hold the screen to open the Links menu (Go to address, Bookmarks,
History, Read later, Proxy, Reload).

Hold a link to add it to Read later. Pictures in Direct mode are shown full screen; tap or Back closes them.

### Proxies (pairing)
The reader finds proxies by itself with mDNS (service `_einkproxy._tcp`, TXT `type=ha|android`, `ha_ready`,
`v=1`). Go to Web browser > Links > Proxy. The screen offers:
- **Search again**: look for proxies on the network.
- **Enter host:port**: type an address by hand.
- **Use Direct mode / Use Lite mode**: choose how pages load.
- **Forget proxy**: remove the pairing.
- **Stream: Home Assistant**: open the Home Assistant dashboard in Stream mode.
- **Stream: open address**: open any address in Stream mode.

If the proxy does not answer the first request, the reader tries 3 times (0.5 s and 1 s pause) and shows "Proxy: no answer, attempt N of 3" while it does; the final error is "No answer after 3 attempts". Search forms of a page (for example the Google search box) appear as "Form N" rows in the Links menu (add-on 0.2.5 and later keeps small search forms in Lite pages).

Home network mode is the default. In it a proxy needs no token for pages, images and Stream, and pairing is one
tap. An optional token mode (`require_token` in the proxy) needs a token that you type yourself. The Home
Assistant dashboard needs the proxy `access_token` only when one is set; with no token set (add-on 0.2.3) the dashboard is open to the whole home network. The reader never shows a token. If a proxy is
not reachable, the reader can load pages itself in Direct mode. The check for the proxy tries twice, and
"Tap to retry" clears the remembered proxy failure so the next try really asks the proxy.

The pairing is saved in `/.crosspoint/web-proxy.txt`: line 1 host:port, line 2 the token (empty in home network
mode), lines 3 and 4 the name and type.

### Forms
A form lists its fields. Choose a field to type into it, or to pick a value. Choose the submit row (marked
">>") to send it. The answer opens as a new page. Back leaves the form without sending. Text typed into a
password field is not shown, and it is wiped from memory after sending.

### Bookmarks, History, Read later
- In Bookmarks and History, hold an entry for options: Delete, (History only) Clear all, or Cancel.
- Read later keeps a list of addresses. Fetching it downloads the pages to the SD card (/.crosspoint/web-offline,
  at most 40 pages of up to 200 KB each) so you can read them without Wi-Fi. Entries show "Queued",
  "Fetched, N KB" or "Failed: reason (tap to retry)". Options on an entry: Fetch again, Delete, Delete all.
- Fetching needs Wi-Fi and a closed book. A message like "Close the book first" or "Wi-Fi not connected" says
  what is missing. Back cancels a fetch.

### The 15-minute page cache
- A loaded page is stored (memory and SD card). Opening the same address within 15 minutes shows the stored
  copy, with no network, and remembers the text page you were on.
- If the network fails and an older copy exists, the older copy is shown instead of an error.
- For a fresh copy, open the menu and choose **Reload**.

Not cached, on purpose:
- Pages with a password field (login pages).
- Pages with hidden form values (often security tokens).
- Results of a form sent with POST. Sending one also clears the whole web cache, because it may have changed
  a login.
- Pages that set a cookie, and pages with an HTTP error status.

### Reader mode (WebReadability)
In Direct mode the browser tries to find the main article and drop menus, share bars and comments. Limits: it
falls back to the whole page for link lists, very short pages, and pages with too many elements. On some sites
it picks the wrong block or drops text.

## 3. News (RSS and Atom)
### First start
The first time News opens, two feeds are added: **BBC News** and **Hacker News**. Habr was added by an older
seed on some devices. It cannot be reached on your network, so remove it if it is there ("Remove" below). A
feed you remove stays removed.

### The News screen
The first rows are:
- **Sync now**: downloads all feeds. The line below shows "N feeds, N unread".
- **Add feed**: "type the address of an RSS or Atom feed".
- **Add server** (or "Server: host" once saved): a FreshRSS or Miniflux server, see below.

Under them is one row per feed (up to 40): "N unread of N", an error if the last sync failed, "full pages" if
on, and the site name.

### Add a feed
1. Choose **Add feed**.
2. Type the address in the keyboard "Feed address" and confirm.
3. If you type a plain site address, for example `example.com`, the reader looks for the feed address in that
   page (feed autodiscovery). This happens during the next sync, and later syncs use the feed address found.
4. The note "Feed added - tap Sync now" appears. Other notes: "This feed is already in the list", "Not a web
   address", "The list is full (40) - remove a feed first".

### Sync now
1. Choose **Sync now**. If Wi-Fi is not up, the reader joins it first ("Wi-Fi not connected" if that fails).
2. The screen shows "Syncing news", then "Feed N of N" with the site name and the number of new articles.
3. Press **Back** to stop. Articles already saved are kept.
4. If some feeds got no answer, the screen shows "Retrying N feeds" and tries each once more.
5. The result line is "Synced: N new" or "Stopped: N new", with ", N failed" when feeds failed.

Per feed, a sync takes at most 60 seconds, 40 new articles, and 10 full pages. Article pictures are saved as
small thumbnails. If the sync started the Wi-Fi itself, it switches Wi-Fi off when done.

### Options for a feed
Hold a feed row. On touch, swiping a row reveals a trash icon (delete; the details are unverified). The menu
"Feed" offers:
- **Mark all read**
- **Full pages: turn on / turn off**: on means the next sync also saves the web page behind each article (the
  row then shows "full pages"). Off means only the feed's own text.
- **Remove**: deletes the feed and its saved articles.
- Cancel

### Read articles
1. Choose a feed. The article list shows a thumbnail when the article has a picture, a dot before the title
   when it is unread, then the date and "new" or "read".
2. Choose an article to read it. It is marked read. Everything is read from the SD card, so you do not need
   Wi-Fi.
3. Hold an article for options: **Mark read** or **Mark unread**, **Mark all read**, **Delete**, Cancel.
4. A feed keeps the newest 100 articles. Older ones, and their files, are removed at sync time.

If the list is empty it says "No articles yet - Go back and tap Sync now". "Article file missing - sync
again" means the file on the SD card is gone.

### Add server (FreshRSS or Miniflux, Fever API)
What the server needs:
1. The Fever API turned on.
   - FreshRSS: Settings > Authentication > allow API access, and set an API password in your profile.
     The address is `https://<host>/api/fever.php`.
   - Miniflux: Settings > Integrations > Fever. The address is `https://<host>/fever/`.
2. A Fever user name and password (for FreshRSS the user name and the API password).
3. HTTPS is strongly recommended. The reader does not check the server's certificate, and the Fever key is
   sent with every call. On plain http or an untrusted network, someone could read it.

On the reader:
1. Choose **Add server**.
2. Enter the address ("Server address (Fever API)"), then the user ("Fever user (name or e-mail)"), then the
   password ("Fever password"). If you leave the password empty, the note is "Server not saved (no password)".
3. The note "Server saved - tap Sync now" appears. A row "Server: host" shows "N unread of N".
4. Hold that row for: Change server, Mark all read, Remove server.

How reading state syncs:
- The server is synced first, before the feeds.
- Articles you read on the reader are sent to the server as read (up to 200 per sync).
- Articles the server already has as read are marked read on the reader.
- Only unread articles are downloaded.

Limits: 100 new articles per sync (the rest comes with the next sync) and 100 articles kept. If the server
answer is too large you get "server answer too large".

### Where the data is
On the SD card: /cache/nav/rss/feeds.json (the list), one folder per feed under /cache/nav/rss/, and
thumbnails in /cache/nav/rss/img. The server login is in /.crosspoint/rss_server.json. The password there is
only scrambled, not encrypted.

## 4. OPDS Browser
For downloading books from an OPDS catalog (Calibre, and so on).

1. Add a server first: Settings > Connectivity > **OPDS Servers** > Add Server (name, "OPDS Server URL", user
   and password if needed). Up to 8 servers (from USER_GUIDE.md).
2. The Home entry **OPDS Browser** then appears. With exactly one server it opens that catalog. With several,
   it shows the server list first.
3. An old entry named "web" can still be in the list. It does nothing now (it is not a catalog). Delete it if
   you like.

Good to know:
- If the server offers OPDS 2.0 (JSON), the reader asks for it first. Otherwise it uses OPDS 1.x (Atom).
- Book rows show a small cover thumbnail, cached in /cache/nav/opds/covers.
- A catalog page is kept for 10 minutes. To load it again from the server, **hold Confirm for 1 second**
  (touch: hold a row).
- Hold Back for 1 second to go straight Home.

## 5. Keyboard
1. When two or more layouts are enabled, a **language key** (a globe icon) appears in the bottom row, also on
   the keyboard for the address bar. Press it to switch between layouts.
2. To enable layouts: Settings > System > **Keyboard Layouts**. Select a layout to tick or untick it (EN, RU,
   DE and others). At least one Latin layout must stay on.
3. The address keyboard starts in English letters because addresses are plain ASCII. Use the globe key to
   change.
4. **UI languages** (Settings > System > **Language**): only English, Russian and German are built into this
   firmware. Others were left out to save flash.

## 6. Reading
### Page turn speed
Settings > **Reader** > **Page turn speed**. Two values:
- **Quality** (default): every page is drawn with the full refresh cycle and text anti-aliasing.
- **Fast**: ordinary text pages are drawn in quick black and white, without anti-aliasing. Every 10 turns
  (or the **Refresh Frequency** setting if that number is lower) a page is drawn with the quality refresh and
  anti-aliasing, which cleans the screen. Pages with images and a manual refresh always use Quality.

Page turn speed Fast: measured about 340 ms per turn against about 750 ms in Quality; a quality refresh runs
every 10 turns. With Fast you may see ghosting (faint traces of the previous page). If it bothers you, use
Quality.

This setting exists only in builds for the EPDiy panel. I confirmed it in the book (EPUB) reader code. Other
book formats: unverified.

### Progress saving
- Your place in a book is saved 3 seconds after a page turn, or after 5 page turns, whichever comes first.
- It is always saved when you leave the book, go to sleep, or press Back.
- If the power is lost, you can lose up to 3 seconds or 5 pages of progress.
- At the very end of a book, progress shows **100%**.

## 7. Wi-Fi behaviour
- The Web browser, OPDS Browser and News keep the Wi-Fi connection for **10 minutes** after you leave them.
  If you open another one of them within that time, it needs no new join.
- After 10 minutes with no such screen open, Wi-Fi switches off (no restart).
- Opening a book or going to sleep switches Wi-Fi off at once. According to the code comments, so do Settings,
  File Transfer and USB (not re-checked).
- Back from the browser, OPDS or News does not restart the reader.
- The first requests after a new Wi-Fi join can get no answer for 15 to 60 seconds. This is a known radio
  problem on this chip. The reader handles it by itself: the browser waits and retries for up to about 75
  seconds, and News makes a second pass ("Retrying N feeds"). Please wait before you give up.
- Opening a book after Wi-Fi was on may restart the reader into that book if memory is too fragmented. This is
  automatic and the book opens as normal.

### After a join
After a join the first connections can be lost for 5-60 s: with 802.11n on the average wait to the first
successful load was about 18 s, with 11n off about 50 s (measured on 2026-12-18), so 11n stays on.

## 8. Companion apps
Both are optional. The reader works without them. They live next to this repository in C:\dev\inkbrowser.

### What the reader offers them
While the **Web browser screen is open**, the reader runs a small server on port 80 with four routes:
`GET /api/v1/status` (name, firmware, battery, Wi-Fi signal, read-later counts), `GET /api/v1/bookmarks`,
`GET /api/v1/readlater`, and `POST /api/v1/readlater` (adds one address; JSON with `url` and optional
`title`). It has no password, so use it only on a network you trust. It stops when you leave the last browser
page, and when Wi-Fi switches off. The File Transfer web server offers the same routes while it runs. The
reader sleeps most of the time, so the apps often find it offline. Open the Web browser first.

### Android app (companion-android)
- Needs phone and reader on the same Wi-Fi. In the app, type the reader's address as `host:port` (the reader's
  IP address, port 80).
- **Send to reader**: in any app choose Share, then "Send to reader". The app takes the first http(s) address
  in the shared text and adds it to the reader's read-later list.
- Two tabs list the reader's **read-later** items and **bookmarks** (read only).
- Test status: tested on the phone against the real reader on 2026-12-17, with an older firmware. Not
  retested on the current firmware. (The README in that folder still says the reader has no API. That is out
  of date. The firmware now has it.)

### Home Assistant (companion-ha)
- `custom_components/inkbrowser_reader`: a Home Assistant integration. It polls the reader every 60 s and
  gives four entities (Online, Battery, Wi-Fi signal, Read-later items) and a service
  `inkbrowser_reader.send_to_reader` (url, optional title). Offline is shown as "offline", not an error.
- The old `proxy` program (`/v1` protocol, token file only) is replaced by the E-Ink Browser Proxy below.
- Test status: the integration has unit tests against a mock server only. It was **never run inside Home
  Assistant**. Nothing here was retested on the current firmware.

### E-Ink Browser Proxy (Home Assistant add-on, version 0.2.2)
Folder: `companions/ha-eink-proxy/addon`. It serves Lite and Stream mode and the Home Assistant dashboard. It
installs as a local add-on:
1. Copy the folder to the Samba share `addons` (or `/addons`) of Home Assistant.
2. Settings > Apps > App store > menu > Check for updates > Local apps > E-Ink Browser Proxy > Install. The
   first build takes about 3 minutes on aarch64.
3. Start it. It uses host network, which mDNS needs. Only one proxy may advertise the same mDNS name.

Options: `require_token` (off by default), `stream_zoom` (1.0 to 3.0, default 2.0), `access_token`, `ha_url`
(default in the add-on config `http://127.0.0.1`; or an address that works from the add-on, for example
`http://192.168.x.y`), `ha_trusted_login` (default on), `ha_long_lived_token` (only for the dashboard) and
`ha_dashboard_path`. Dashboard login without a token uses the Home Assistant auth provider `trusted_networks`
on loopback (127.0.0.1, ::1), pinned to the owner user. The add-on side is in the code (0.2.3); the Home Assistant
`trusted_networks` setup itself was not verified here. With no `access_token` set, the dashboard is open to the home network. In home network mode no token is needed for pages and Stream. See section
2 for pairing.

### Android app proxy (companions/android-eink-proxy)
A Kotlin app with a foreground service, an offscreen WebView and NanoHTTPD. It has the same API as the add-on
(`type=android`, port 8099). It serves while the phone is on the same Wi-Fi or on its own hotspot. Install the
debug APK by USB (`adb install -r`) or sideload it. Home network mode is being added now and works the same as
in the add-on.

### Proxy HTTP API
Header `X-Token` when a token is required. `GET /info` (name, type, version, ha_ready, auth, dashboard_auth,
modes, w, h; never returns the token), `GET /lite?url=&w=660`, `GET /img?u=&w=`, `POST /stream/open`
`{url,w,h}`, `GET /stream/frame?session=&since=&mode=fast|settle` (304 if unchanged; fast = 1-bit PNG, settle
= 16-level), `POST /input` `{session,type:tap|scroll|text|key,...}`, `GET /ha-dashboard` (token required
only when `access_token` is set). Private, loopback and link-local addresses are blocked (SSRF guard).

## 8b. Other changes in this fork
- **Wi-Fi signal bars** are shown in the header (4 small bars, 2 px wide and up to 10 px high, next to the battery).
- **Web start page**: Settings > Network > Web start page. Type an address, the word `last` (last visited
  page), or leave it empty for the local file `/start.html`.
- **Frontlight**: Settings > Display > Frontlight opens the light panel (brightness and warmth), like the
  original Metalio firmware. You can also tap the status bar (top strip) on Home, File browser, Settings,
  Network mode, the Web browser lists, News, Proxy, Bookmarks and OPDS lists (not in the text viewer).
- **News full articles**: when a feed gives only a short text, News fetches the full article page (at most 4
  pages per feed per sync; the per-feed "full pages" option fetches more).
- **Upstream**: CrossPoint `develop` was merged (9 commits).

## 9. Troubleshooting
| What you see | Likely cause | What to do |
|---|---|---|
| "Memory error" when opening an https page (log: "heap too low for https") | Not enough internal memory for the secure connection (needs about 40 KB free and a 20 KB block) | Close other screens (Back out of nested pages), wait, try again. Leave the browser and come back if needed. |
| Feed error "no answer" | The server was reached but did not answer in time | Usually temporary, especially right after joining Wi-Fi. The sync retries it once. Sync again later. |
| Feed error "no connection" | The server could not be reached at all | Not retried. Check the address, the network and the site. |
| Page never loads, or "time limit" | Wi-Fi just joined | Wait up to a minute and a half. Back cancels. |
| Page loads but is blank or very short | The page needs scripts, or reader mode picked the wrong part | Open the link list for links. Try **Reload**. Use Lite or Stream mode with a paired proxy (section 2). |
| Old content on a page | 15-minute cache | **Reload** in the link list. |
| News: Back during sync | This is normal | Back stops the sync. Saved articles are kept. Text shows "Stopped: N new". |
| "Feed list damaged - starting empty" | feeds.json could not be read | Add feeds again, or restore the file from a backup. |
| Companion app cannot connect | The API runs only while the Web browser screen is open | Open Web browser on the reader, and check host:port. |
| Proxy not reachable | Proxy down, wrong address, or Wi-Fi still slow after boot | From a PC run `curl http://host:8099/info`. The reader marks a failed proxy as down for 15 seconds, then tap retry. Wi-Fi right after boot can be slow. Use one proxy name per network (mDNS names must be unique). |
| Proxy says not ready (label "no dashboard") | The dashboard needs `ha_long_lived_token` / `access_token` in the proxy options | Set them. Pages and Stream work anyway. |
| Add-on build fails: BUILD_FROM empty | No base image given | Use the plain `debian:bookworm-slim` base. |
| Add-on build fails: libatomic.so.1 missing | Library not installed | Install the `libatomic1` package. |
| Phone app proxy gives nothing | Switch off, phone locked, or other Wi-Fi | Switch must be on, phone unlocked and on the same Wi-Fi. The first request after install may be empty. |
| "target not allowed" | Private addresses are blocked on purpose | Use a public address. A DNS failure shows 502 "cannot resolve host". |

### Where things are on the SD card
- /cache/nav/web: web page cache
- /cache/nav/rss: News feeds and articles (/cache/nav/rss/img: thumbnails)
- /cache/nav/opds: OPDS catalog cache (/cache/nav/opds/covers: covers)
- /.crosspoint: settings and your data: bookmarks (web-bookmarks.txt), history, read later (web-readlater.txt,
  web-offline), the proxy file, cookies (web-cookies.txt), Wi-Fi list (wifi.json), OPDS servers (opds.json),
  the News server (rss_server.json)
- /.crosspoint/web-proxy.txt: up to 5 lines: host:port, token (empty in home network mode), paired name,
  paired type, optional `direct`.
- /.crosspoint/web-start.txt: the Web start page: an address, the word `last` (last visited page), or no file
  (the local /start.html on the SD card).
- /.crosspoint/lite-page.tmp and stream-frame.png: temporary files.
- web-proxy.txt and web-cookies.txt are protected: the file-transfer web server and WebDAV do not give them out.

### Clear a cache
1. Choose **File Transfer** and use USB drive mode (or take the SD card out).
2. On the computer, delete the folder you want to clear, for example /cache/nav/web.
3. Safe to delete: /cache/nav/web, /cache/nav/opds, /cache/nav/rss/img. Deleting /cache/nav/rss removes your
   feeds, articles and read marks, and the default feeds come back on the next start (unverified: the exact
   behaviour).
4. Do **not** delete /.crosspoint as a whole. It holds your Wi-Fi networks, settings and bookmarks.

### Logs over USB
Connect the USB cable and open a serial terminal at 115200 baud. The reader prints log lines. A "MEM" line with
free memory is printed every 10 seconds. Lines starting with WEB, RSS and WIFI describe the browser, News and
Wi-Fi. The amount of detail depends on the build (unverified for your build).

## 10. Appendix for developers
### Build and flash
- Build: `python -m platformio run -e metalio_eink4_plus`
- Flash with esptool: `esptool --chip esp32s31 write-flash 0x10000 firmware.bin` (the app image starts at
  0x10000. The bootloader and partition table are not written by this command.)
- The app partition is 6.25 MB. The current image uses about 88 %.
- Do not use `-O2` on `src` (+1.1 MB, the image overflows). wolfSSL non-small SP gave no gain.
- This environment sets `custom_i18n_builtin_langs = en,ru,de`.

### Serial test commands
Only in builds with `CROSSPOINT_SERIAL_TEST_HOOKS` (the metalio_eink4_plus env sets it, marked "DEV ONLY" in
platformio.ini). Send a line over serial at 115200:
| Command | Effect |
|---|---|
| `CMD:KEY BACK` / `CONFIRM` / `HOME` / `NEXT` / `PREV` | One button click. Answers KEY_OK or KEY_ERR. |
| `CMD:OPEN <address>` | Opens a page in the Web browser screen. |
| `CMD:TAP fx fy [ms]` | Touch at a fraction (0..1) of the screen from the top left, optionally held. |
| `CMD:HEAP` | Lists tasks (stack marks) and the internal heap. |
| `CMD:SCREENSHOT` | Sends the frame buffer between SCREENSHOT_START and SCREENSHOT_END. Not inside the test-hook guard in main.cpp. |

Other test-only commands exist (KEEPWIFI, OPDSOPEN, OPDSLIST, BUZZ, LIGHT, WIFI). Read src/main.cpp.

### Git tags
`merged-build-ok`, `rss-retry-1` (the News retry pass), `speed-batch-1` (page turn speed and related changes).
The tag names were read from the repository files. What each tag contains is not checked here.

### Code map
- Browser: src/activities/browser (WebBrowserActivity, WebPageProbe, WebReadability, WebProxy, WebBookmarks,
  WebReadLater)
- News: src/activities/rss and src/network/Rss*.cpp
- Cache: src/network/NavCache.*, CoverCache.*
- Wi-Fi grace period: kWifiGraceMs in src/main.cpp
- Companion API: src/network/ReaderApi.*
