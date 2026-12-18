# Inkbrowser guide (Metalio E-Ink4 Plus)

This guide is for the owner of the reader. It covers what the Inkbrowser fork adds to CrossPoint Reader: the
Web browser, News, the companion apps and a few reading and Wi-Fi behaviours.

Menu names are written as they appear on the screen. Where something could not be confirmed from the code,
it is marked "(unverified)". Developers: see the appendix at the end.

Contents: 1 Home screen, 2 Web browser, 3 News, 4 OPDS Browser, 5 Keyboard, 6 Reading, 7 Wi-Fi,
8 Companion apps, 9 Troubleshooting, 10 Appendix for developers.

---

## 1. Home screen

### What is on it

At the top is the tile for your recent books. Under it is the menu:

| Entry | What it opens |
|---|---|
| Browse Files | The SD card file browser |
| Library | The library list of your books |
| OPDS Browser | Your OPDS book servers. Shown only when at least one server is saved and the plugin system is off. |
| Web browser | The reader-mode web browser (starts on Hacker News) |
| News | RSS/Atom feeds and an optional FreshRSS/Miniflux server |
| File Transfer | Upload and manage files over Wi-Fi or USB |
| Settings | All settings |

If plugins are on, an entry named "Plugins" takes the place of "OPDS Browser".
"Web browser" and "News" always show. Their names are fixed English text in the code.

### How to choose an entry

1. Press Previous or Next (side or front buttons) to move the selection. It wraps around at the ends.
2. Press Confirm to open the selected entry.
3. Press Back to return from the screen you opened. On Home itself, Back opens the most recent book,
   if you have one.

Touch works too: tap an entry or a book to open it. A swipe up or down moves the selection.
The cover-grid Home theme splits the buttons: the side page buttons move over the book covers and the front
Left/Right buttons move over the menu tabs. Which theme you have is a Settings choice (unverified).

The button hint line at the bottom shows what each button does on the current screen.

### Where the settings are

The settings are grouped into System, Display, Reader, Controls, Library and Connectivity
(names taken from USER_GUIDE.md, not re-checked on the device). Language and Keyboard Layouts are in System.

---

## 2. Web browser

The browser fetches a page, cuts it down to readable text, and shows it in a paged viewer. It is not a full
browser: no scripts, no styling, no video. It uses the Lexbor HTML parser.

### Start and open a page

1. On Home choose **Web browser**. The reader joins Wi-Fi if needed ("Checking Wi-Fi...").
2. The start page is Hacker News (https://news.ycombinator.com). It always starts there.
3. To go elsewhere, open **Go to address** (see below), type an address and confirm.
   "example.com" becomes "https://example.com". Addresses starting with "http" are used as typed.
   An address starting with `sd:` opens a file on the SD card, for example `sd:/web/page.html`
   (no Wi-Fi needed).
4. While a page loads, "Loading (Back = cancel)" is shown. Press Back to stop.

If the first try fails, the browser keeps retrying for up to about 75 seconds (see section 7). A form that
was sent with POST is never repeated automatically.

### Read a page

A loaded page opens its text at once.

- Previous/Next turn the pages of the text. Touch also works.
- Links appear underlined with a number, like [3].
- On touch, tap a link number to open that link. Tap the address line at the top to type a new address.
- Press Confirm (the middle hint says **Links**, or **Address** if the page has no links) or hold the screen
  to open the link list.
- Press Back to leave the page. A page opened from another page returns to the one before.

### The link list

The list has menu rows first, then forms, then links, then images. The menu rows are:

| Row | What it does |
|---|---|
| Go to address | Opens the keyboard titled "Address". |
| Bookmarks | Your saved pages (up to 100). |
| History | Pages you loaded (last 50, newest first). Only normal loads are recorded, not form results. |
| Add bookmark | Saves this page. The row then says "saved". |
| Read later | The read-later list (up to 50 entries). |
| Add to read later | Adds this page. The row shows "added", "already saved", "list is full (delete some)" or "cannot add this address". |
| Proxy | Shows the proxy address or "off". Opens the keyboard "Proxy host:port (empty = off)". |
| Reload | Fetches this page again from the network and skips the cache. Does nothing on a form result (POST). |

After the menu rows:

- **Form 1, Form 2 ...** open a form screen (see below).
- **[1] text, [2] text ...** are the links. The row shows the address under the text. Choose one to open it.
  A page shows at most 80 links.
- **[image 1] description ...** are the pictures. Choose one to see it full screen. Tap or Back closes it.
  Pictures are shown black and white. If one cannot be shown you see "Image not shown".

Hold a link row: it is added to Read later. Back from the link list returns to the page text.

### Forms

A form lists its fields. Choose a field to type into it, or to pick a value. Choose the submit row
(marked ">>") to send it. The answer opens as a new page. Back leaves the form without sending.
Text typed into a password field is not shown, and it is wiped from memory after sending.

### Bookmarks, History, Read later

- In Bookmarks and History, hold an entry for options: Delete, (History only) Clear all, or Cancel.
- Read later keeps a list of addresses. Fetching it downloads the pages to the SD card
  (/.crosspoint/web-offline, at most 40 pages of up to 200 KB each) so you can read them without Wi-Fi.
  Entries show "Queued", "Fetched, N KB" or "Failed: reason (tap to retry)". Options on an entry:
  Fetch again, Delete, Delete all.
- Fetching needs Wi-Fi and a closed book. A message like "Close the book first" or "Wi-Fi not connected"
  tells you what is missing. Back cancels a fetch.

### The 15-minute page cache

- A page you load is stored (memory and SD card). Opening the same address again within 15 minutes shows
  the stored copy, with no network. It also remembers the text page you were on.
- If the network fails and an older copy exists, the older copy is shown instead of an error.
- To get a fresh copy: open the link list and choose **Reload**.

Pages that are not cached, on purpose:

- Pages with a password field (login pages).
- Pages with hidden form values (these are often security tokens).
- Results of a form sent with POST. Sending one also clears the whole web cache, because it may have
  changed a login.
- Pages that set a cookie, and pages with an HTTP error status.

### Reader mode (WebReadability)

The browser tries to find the main article and drop menus, share bars and comments. It is on by default.
I found no setting or menu row that switches it off.

Limits: it falls back to the whole page for link lists (such as Hacker News itself), very short pages, and
pages with too many elements. On some sites it picks the wrong block or drops text.

### Proxy (WebProxy, optional)

If you set a proxy (the **Proxy** row, format `host:port`, optionally followed by a space and a token),
the reader asks it for pages and images, and the proxy does the HTTPS, parsing and image conversion. The
reader checks that the proxy answers (2 seconds) and remembers the result for 60 seconds. If the proxy is
down, it loads the page itself. The setting is saved in /.crosspoint/web-proxy.txt. Leave it empty for no
proxy. See section 8 for what the proxy program is.

---

## 3. News (RSS and Atom)

### First start

The first time News opens, two feeds are added: **BBC News** and **Hacker News**. Habr was added by an older
seed on some devices. It cannot be reached on your network, so remove it if it is there ("Remove" below).
A feed you remove stays removed.

### The News screen

The first rows are:

- **Sync now**: downloads all feeds. The line below shows "N feeds, N unread".
- **Add feed**: "type the address of an RSS or Atom feed".
- **Add server** (or "Server: host" once saved): a FreshRSS or Miniflux server, see below.

Under them is one row per feed: "N unread of N", an error if the last sync failed, "full pages" if on, and the
site name. Up to 40 feeds.

### Add a feed

1. Choose **Add feed**.
2. Type the address in the keyboard "Feed address" and confirm.
3. If you type a plain site address, for example `example.com`, the reader looks for the feed address in
   that page (feed autodiscovery). This happens during the next sync, and later syncs use the feed address found.
4. The note "Feed added - tap Sync now" appears. Other notes: "This feed is already in the list",
   "Not a web address", "The list is full (40) - remove a feed first".

### Sync now

1. Choose **Sync now**. If Wi-Fi is not up, the reader joins it first ("Wi-Fi not connected" if that fails).
2. The screen shows "Syncing news", then "Feed N of N" with the site name and the number of new articles.
3. Press **Back** to stop. Articles already saved are kept.
4. If some feeds got no answer, the screen shows "Retrying N feeds" and tries each once more.
5. The result line is "Synced: N new" or "Stopped: N new", with ", N failed" when feeds failed.

Per feed, a sync takes at most 60 seconds, 40 new articles, and 10 full pages. Article pictures are saved
as small thumbnails.

If the sync started the Wi-Fi itself, it switches Wi-Fi off when it is done.

### Options for a feed

Hold a feed row. On touch, swiping a row reveals a trash icon (delete; the details are unverified). The menu "Feed" offers:

- **Mark all read**
- **Full pages: turn on / turn off**: on means the next sync also saves the web page behind each article.
  The row then shows "full pages". Off means only the feed's own text.
- **Remove**: deletes the feed and its saved articles.
- Cancel

### Read articles

1. Choose a feed. The article list shows a thumbnail when the article has a picture, a dot before the title
   when it is unread, then the date and "new" or "read".
2. Choose an article to read it. It is marked read. Everything is read from the SD card, so you do not
   need Wi-Fi.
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
2. Enter the address ("Server address (Fever API)"), then the user ("Fever user (name or e-mail)"), then
   the password ("Fever password"). If you leave the password empty, the note is "Server not saved (no password)".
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
thumbnails in /cache/nav/rss/img. The server login is in /.crosspoint/rss_server.json. The password there
is only scrambled, not encrypted.

---

## 4. OPDS Browser

For downloading books from an OPDS catalog (Calibre, and so on).

1. Add a server first: Settings > Connectivity > **OPDS Servers** > Add Server (name, "OPDS Server URL",
   user and password if needed). Up to 8 servers (from USER_GUIDE.md).
2. The Home entry **OPDS Browser** then appears. With exactly one server it opens that catalog. With
   several, it shows the server list first.
3. An old entry named "web" can still be in the list. It does nothing now (it is not a catalog).
   Delete it if you like.

Good to know:

- If the server offers OPDS 2.0 (JSON), the reader asks for it first. Otherwise it uses OPDS 1.x (Atom).
- Book rows show a small cover thumbnail. They are cached in /cache/nav/opds/covers.
- A catalog page is kept for 10 minutes. To load it again from the server, **hold Confirm for 1 second**
  (touch: hold a row).
- Hold Back for 1 second to go straight Home.

---

## 5. Keyboard

1. When two or more layouts are enabled, a **language key** (a globe icon) appears in the bottom row.
   This includes the keyboard for the address bar. Press it to switch between layouts.
2. To enable layouts: Settings > System > **Keyboard Layouts**. Select a layout to tick it or untick it
   (EN, RU, DE and others). At least one Latin layout must stay on.
3. The address keyboard starts in English letters because addresses are plain ASCII. Use the globe key to
   change.
4. **UI languages** (Settings > System > **Language**): only English, Russian and German are built into
   this firmware. Others were left out to save flash.

---

## 6. Reading

### Page turn speed

Settings > **Reader** > **Page turn speed**. Two values:

- **Quality** (default): every page is drawn with the full refresh cycle and text anti-aliasing.
- **Fast**: ordinary text pages are drawn in quick black and white, without anti-aliasing. Every 10 turns
  (or the **Refresh Frequency** setting if that number is lower) a page is drawn with the quality refresh
  and anti-aliasing, which cleans the screen. Pages with images and a manual refresh always use Quality.

With Fast you may see ghosting (faint traces of the previous page). If it bothers you, use Quality.

This setting exists only in builds for the EPDiy panel. I confirmed it in the book (EPUB) reader code.
Other book formats: unverified.

### Progress saving

- Your place in a book is saved a few seconds (3 s) after a page turn, or after 5 page turns, whichever
  comes first.
- It is always saved when you leave the book, go to sleep, or press Back.
- If the power is lost, you can lose up to 3 seconds or 5 pages of progress.
- At the very end of a book, progress shows **100%**.

---

## 7. Wi-Fi behaviour

- The Web browser, OPDS Browser and News keep the Wi-Fi connection for **10 minutes** after you leave them.
  If you open another one of them within that time, it needs no new join.
- After 10 minutes with no such screen open, Wi-Fi switches off (no restart).
- Opening a book or going to sleep switches Wi-Fi off at once. According to the code comments, so do Settings,
  File Transfer and USB (not re-checked).
- Back from the browser, OPDS or News does not restart the reader.
- The first requests after a new Wi-Fi join can get no answer for 15 to 60 seconds. This is a known radio
  problem on this chip. The reader handles it by itself: the browser waits and retries for up to about
  75 seconds, and News makes a second pass ("Retrying N feeds"). Please wait before you give up.
- Opening a book after Wi-Fi was on may restart the reader into that book if memory is too fragmented. This
  is automatic and the book opens as normal.

---

## 8. Companion apps

Both are optional. The reader works without them. They live next to this repository in C:\dev\inkbrowser.

### What the reader offers them

While the **Web browser screen is open**, the reader runs a small server on port 80 with four routes:
`GET /api/v1/status` (name, firmware, battery, Wi-Fi signal, read-later counts), `GET /api/v1/bookmarks`,
`GET /api/v1/readlater`, and `POST /api/v1/readlater` (adds one address; JSON with `url` and optional `title`).
It has no password, so use it only on a network you trust. It stops when you leave the last browser page,
and when Wi-Fi switches off. The File Transfer web server offers the same routes while it runs.
The reader sleeps most of the time, so the apps often find it offline. Open the Web browser first.

### Android app (companion-android)

- Needs phone and reader on the same Wi-Fi. In the app, type the reader's address as `host:port`
  (the reader's IP address, port 80).
- **Send to reader**: in any app choose Share, then "Send to reader". The app takes the first http(s)
  address in the shared text and adds it to the reader's read-later list.
- Two tabs list the reader's **read-later** items and **bookmarks** (read only).
- Test status: tested on the phone against the real reader on 2026-12-17, with an older firmware.
  Not retested on the current firmware. (The README in that folder still says the reader has no API. That
  is out of date. The firmware now has it.)

### Home Assistant (companion-ha)

- `custom_components/inkbrowser_reader`: a Home Assistant integration. It polls the reader every 60 s and
  gives four entities (Online, Battery, Wi-Fi signal, Read-later items) and a service
  `inkbrowser_reader.send_to_reader` (url, optional title). Offline is shown as "offline", not an error.
- `proxy`: a separate program (`python -m inkproxy`, or a Home Assistant add-on), port 8099. It fetches web
  pages and images for the reader and returns them ready to show. Set its `host:port` in the browser's
  **Proxy** row.
- Test status: the integration has unit tests against a mock server only. It was **never run inside Home
  Assistant**. The proxy has its own tests (no internet) and a smoke test on real pages, from its STATUS.md.
  The proxy was not tested together with the current firmware (unverified). Nothing here was retested on the
  current firmware.

---

## 9. Troubleshooting

| What you see | Likely cause | What to do |
|---|---|---|
| "Memory error" when opening an https page (log: "heap too low for https") | Not enough internal memory for the secure connection (needs about 40 KB free and a 20 KB block) | Close other screens (Back out of nested pages), wait, try again. Leave the browser and come back if needed. |
| Feed error "no answer" | The server was reached but did not answer in time | Usually temporary, especially right after joining Wi-Fi. The sync retries it once. Sync again later. |
| Feed error "no connection" | The server could not be reached at all | Not retried. Check the address, the network and the site. |
| Page never loads, or "time limit" | Wi-Fi just joined | Wait up to a minute and a half. Back cancels. |
| Page loads but is blank or very short | The page needs scripts, or reader mode picked the wrong part | Open the link list for links. Try **Reload**. Use a proxy (section 2) if you have one. |
| Old content on a page | 15-minute cache | **Reload** in the link list. |
| News: Back during sync | This is normal | Back stops the sync. Saved articles are kept. Text shows "Stopped: N new". |
| "Feed list damaged - starting empty" | feeds.json could not be read | Add feeds again, or restore the file from a backup. |
| Companion app cannot connect | The API runs only while the Web browser screen is open | Open Web browser on the reader, and check host:port. |

### Where things are on the SD card

- /cache/nav/web: web page cache
- /cache/nav/rss: News feeds and articles (/cache/nav/rss/img: thumbnails)
- /cache/nav/opds: OPDS catalog cache (/cache/nav/opds/covers: covers)
- /.crosspoint: settings and your data: bookmarks (web-bookmarks.txt), history, read later (web-readlater.txt,
  web-offline), the proxy file, cookies (web-cookies.txt), Wi-Fi list (wifi.json), OPDS servers (opds.json),
  the News server (rss_server.json)

### Clear a cache

1. Choose **File Transfer** and use USB drive mode (or take the SD card out).
2. On the computer, delete the folder you want to clear, for example /cache/nav/web.
3. Safe to delete: /cache/nav/web, /cache/nav/opds, /cache/nav/rss/img. Deleting /cache/nav/rss removes
   your feeds, articles and read marks, and the default feeds come back on the next start (unverified: the
   exact behaviour).
4. Do **not** delete /.crosspoint as a whole. It holds your Wi-Fi networks, settings and bookmarks.

### Logs over USB

Connect the USB cable and open a serial terminal at 115200 baud. The reader prints log lines. A "MEM" line
with free memory is printed every 10 seconds. Lines starting with WEB, RSS and WIFI describe the browser,
News and Wi-Fi. The amount of detail depends on the build (unverified for your build).

---

## 10. Appendix for developers

### Build and flash

- Build: `python -m platformio run -e metalio_eink4_plus`
- Flash with esptool: `esptool write-flash 0x10000 firmware.bin`
  (the app image starts at 0x10000, taken from the project notes. The bootloader and partition table are
  not written by this command.)
- This environment sets `custom_i18n_builtin_langs = en,ru,de`.

### Serial test commands

Only in builds with `CROSSPOINT_SERIAL_TEST_HOOKS` (the metalio_eink4_plus env sets it, marked "DEV ONLY"
in platformio.ini). Send a line over serial at 115200:

| Command | Effect |
|---|---|
| `CMD:KEY BACK` / `CONFIRM` / `HOME` / `NEXT` / `PREV` | One button click. Answers KEY_OK or KEY_ERR. |
| `CMD:OPEN <address>` | Opens a page in the Web browser screen. |
| `CMD:TAP fx fy [ms]` | Touch at a fraction (0..1) of the screen from the top left, optionally held. |
| `CMD:HEAP` | Lists tasks (stack marks) and the internal heap. |
| `CMD:SCREENSHOT` | Sends the frame buffer between SCREENSHOT_START and SCREENSHOT_END. Not inside the test-hook guard in main.cpp. |

Other test-only commands exist (KEEPWIFI, OPDSOPEN, OPDSLIST, BUZZ, LIGHT, WIFI). Read src/main.cpp.

### Git tags

`merged-build-ok`, `rss-retry-1` (the News retry pass), `speed-batch-1` (page turn speed and related
changes). The tag names were read from the repository files. What each tag contains is not checked here.

### Code map

- Browser: src/activities/browser (WebBrowserActivity, WebPageProbe, WebReadability, WebProxy, WebBookmarks,
  WebReadLater)
- News: src/activities/rss and src/network/Rss*.cpp
- Cache: src/network/NavCache.*, CoverCache.*
- Wi-Fi grace period: kWifiGraceMs in src/main.cpp
- Companion API: src/network/ReaderApi.*
