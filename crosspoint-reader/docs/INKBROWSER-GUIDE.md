# Inkbrowser guide (Metalio E-Ink4 Plus)
For the owner of the reader. It covers what the Inkbrowser fork adds to CrossPoint Reader: the Web browser,
News, the helpers and companion apps and a few reading and Wi-Fi behaviours. Menu names are written as on the screen.
Anything not confirmed from the code is marked "(unverified)". "(not yet tested)" means "the program is made to do this,
but it is not yet tested on the device". Developers: see the appendix.

Contents: 1 Home screen, 2 Web browser, 3 News, 4 OPDS Browser, 5 Keyboard, 6 Reading, 7 Wi-Fi,
8 Companion apps, 9 Troubleshooting, 10 Appendix for developers.

## 1. Home screen
At the top is the tile for your recent books. Under it is the menu:
| Entry | What it opens |
|---|---|
| Browse Files | The SD card file browser |
| Library | The library list of your books |
| OPDS Browser | Your OPDS book servers. Shown only when at least one server is saved and the plugin system is off. |
| Web browser | The web browser. It opens a start page with a search box. |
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
The browser shows web pages as plain text that is easy to read on e-ink. It is not a full desktop browser. A page
that does not work as text can be opened as a live picture (see "The live page").

### Start
1. On Home choose **Web browser**. The reader joins Wi-Fi when you open the first web page.
2. The start page opens. It has a search box "Search Google" and one link, "Google".
3. The start page is the file `/start.html` on the SD card, so it opens without Wi-Fi. You may edit the file.
   If you never edited it, the new version replaces the old one once. Your own page is kept.
4. To start somewhere else: Settings > Connectivity > **Web start page**. Type an address, or the word `last` (the last
   page you opened). Leave it empty for the start page above.

### Search
1. Tap the search box "Search Google". The keyboard opens.
2. Type your words and press OK. The results open as a page.
3. Tap an underlined result to open it.

You can also search from any page: tap the address box at the top and type your words.
Many sites have their own search box. The reader shows it at the top of the first page.

Google sometimes asks for a robot check instead of showing results. See "Robot check" below.

### The address box
The box at the top shows the site you are on. On the start page it says "Search or type address". Tap it to go
somewhere else. The field starts empty. Up to three pages from History are shown above the keys; as you type, they change to
pages whose address or title contains your text. Tap one to open it (not yet tested).
| You type | What happens |
|---|---|
| `example.com` | Opens that site |
| `https://example.com/page` | Opens that address as typed |
| `e-ink reader` | Searches Google |
| `weather` (one word, no dot) | Searches Google |
| `192.168.1.20:8080` | Opens a device in your home network |

The back arrow closes the keyboard and returns to the same page.

### The page and its bars
| Where | What it does |
|---|---|
| Back arrow, top left | Goes to the page before. On the first page it closes the browser. |
| Address box, top | Search or type an address |
| Three dots, top right | Opens the menu |
| `<` and `>`, bottom left and right | Previous and next page of the text |
| "Page 3 of 12", bottom middle | Shows where you are; it is not a button. A long text shows only "Page 3" until the reader knows the end. |

More ways to turn the page:
- Tap the text: the left third goes back, the rest goes forward.
- Swipe left for the next page, right for the page before.

A link is underlined. Tap it to open it. A picture is a line such as "Picture: a red boat". Tap it to see the
picture. On some sites, for example Wikipedia, the picture is also a link. Then a tap opens the linked page instead.
Holding a finger on the page does nothing any more. Use the three dots.

### While a page loads
The screen shows "Opening" and the name of the site. Tap **Stop** or the back arrow to stop. You return to the
page you had before. A tap somewhere else does nothing. (not yet tested)

If the page does not open, the screen says "Can't open this page", then why, and shows one button, for example
"Try again".

### The menu
Tap the three dots. You see only the entries that fit the page.
| Entry | What it does |
|---|---|
| Add bookmark / Remove bookmark | Keeps this page in Bookmarks, or takes it out |
| Save for later | Puts this page on the list "Saved pages" |
| Bookmarks | Your kept pages (up to 100; a new one then replaces the oldest) |
| History | The last 50 pages you opened, newest first |
| Saved pages | Pages to read without Wi-Fi (up to 50 on the list) |
| Reload | Gets this page again from the site |
| Show full page | Opens the live page. Only with a helper. Not for devices in your home network, and not for the answer to a form that sent your data. |
| Fill in form | Opens a form of this page that is more than a search box. Up to three forms are listed. |
| Helper for big pages | Connects a helper |
| Start page | Goes to the start page. Not shown when you are on it. |

### Saved pages, Bookmarks, History
To read a page without Wi-Fi:
1. Open the page. Choose menu > **Save for later**.
2. Choose menu > **Saved pages** and tap the row "Download 1 waiting page" (the number can differ). This needs Wi-Fi. If a book is
   open, close it first.
3. When a page is "Ready", tap it to read it. It needs no Wi-Fi now.

- The reader keeps up to 40 downloaded pages, each up to 200 KB.
- If a download failed, tap the row to try again.
- To stop a running download, tap **Stop**. (not yet tested)
- When 40 pages are downloaded, a new one replaces the oldest.
- To remove an entry from Saved pages, Bookmarks or History, hold it and choose **Remove**.
- Each row shows the title and the name of the site.
- The back arrow returns from a list to the menu, and from the menu to the page.

### Helpers for big pages
Some pages are too big or too complex for the reader. A helper is a program on another device at home. It opens the
page, cleans it and sends the reader a light version. A helper is optional; many simple pages work without one.

There are two helpers. You can connect both.
- **Phone**: the app "E-ink Proxy" on an Android phone.
- **Home Assistant**: the add-on "E-Ink Browser Proxy".

To connect a helper:
1. Start the helper. On the phone, open the app and turn on the switch **Proxy**. The phone must be on the same Wi-Fi.
2. On the reader choose menu > **Helper for big pages**.
3. Tap the helper in the list ("Tap to connect"). It then says "Connected".
4. If the reader asks for a code, type it. The phone app shows it as "Access token". For Home Assistant it is the code
   you chose in the add-on options: once `access_token` is set, the reader asks for it when you connect. Without a
   code set, none is needed.
5. If the helper is not in the list, tap **Search again**. If that does not help, use **Type helper address**.

When the router gives a connected helper a new address, the reader looks for it and follows it by itself (not yet
tested). It does so only for a helper without a code, and only when it finds exactly one helper of that kind and that
one has the same name. It looks at most once in 5 minutes. A helper with a code must be tapped again.

After that you do nothing. The reader chooses by itself for each page: (not yet tested with Home Assistant off)
1. Home Assistant first.
2. If Home Assistant does not answer: the phone.
3. If no helper answers, or a helper refuses the address: the reader opens the page directly, one time.

- A helper that does not answer is left out for one minute. Then the reader asks it again.
- Some things never go through a helper: devices in your home network, files on the SD card, and forms that send
  your data (for example a login). The reader opens these directly.
- To disconnect a helper, open the same screen. The reader asks before it disconnects.

Good to know: the helper sees the addresses of the pages it opens for you. The connection between reader and helper
is not encrypted. Use it only on a network you trust.

### Robot check
Some sites, Google too, sometimes want to know that a person is reading. The reader cannot do this check for you.
You see, for example, "Google.com wants to check that you are a person."
1. Tap **Show full page**. The live page opens.
2. Do the check yourself: tap the box or the pictures, as on a phone.
3. Tap **Close**. The reader loads the page again. (not yet tested)

- If the check comes back, wait a while or use another site.
- The phone is used only when Home Assistant does not answer or is not connected. In our test on 2026-12-22 a Google
  search through the phone gave results in 1.1 seconds, and through Home Assistant Google answered with a robot check.
  This was one test, so it can be different for you.
- Without a helper there is no live page, so you cannot do the check on the reader.

### The live page
The live page is a picture of the real page. The helper runs the page, and your taps and text go back to it. Use it
for pages that do not work as text. It needs a helper.

To open it: menu > **Show full page**.
Your Home Assistant dashboard: menu > **Helper for big pages** > **Open Home Assistant**. It is there only when the
Home Assistant helper is connected.

- Tap the picture to press something on the page. Swipe up or down to scroll.
- The bar at the bottom has three buttons:

| Button | What it does |
|---|---|
| Close | Leaves the live page |
| Type | Opens the keyboard. First tap the text field on the page, then tap Type. |
| Refresh | Draws the picture again and cleans the screen |

- The old invisible corners (top left to leave, top right to refresh) are gone. The page can use its own corners.
- The bar does not cover the page. The helper makes the page a little shorter, so you can also reach a button at the very
  bottom. This needs the newest version of the helper. With an older one the bar hides the lowest part.
- With the phone helper the picture stays black and white until you tap **Refresh**. With the Home Assistant helper grey
  tones come by themselves when the page is quiet. (not yet tested)
- You can also hold a finger on the picture to open the keyboard.
- A tap or a text is sent only once. If nothing happens, wait a moment and tap **Refresh** before you tap
  again.
- The live page does not know the logins you made in the text browser.
- Text you type goes to the helper without encryption, passwords too.

### Forms
- A page with one search field shows it as a search box. Tap, type, OK.
- For other forms choose menu > **Fill in form**. Tap a field to type or to choose a value. The last row sends the
  form. The answer opens as a new page.
- The back arrow leaves the form without sending.
- Text in a password field is not shown. It is wiped from memory after sending.
- A form that sends your data is never sent twice by itself.
- Before a form with a password is sent, the reader asks **Send the password?** and names the server. The browser
  does not check server certificates, so on an untrusted network the password could be read. (not yet tested)

### The 15-minute page copy
- The reader keeps a copy of a loaded page. If you open the same address within 15 minutes, you see the copy at once,
  on the text page where you stopped.
- If the network fails and an older copy exists, you see the older copy instead of an error.
- For a fresh page choose menu > **Reload**.
- Some pages are not kept, on purpose: login pages, pages that set a cookie, error pages and answers to a sent form.
- Sending a form with your data also clears all kept copies.

### What does not work
- Video, sound, games and moving pictures.
- Pages that are built by scripts are often empty as text. Try **Show full page**.
- Login pages often do not work as text: a helper leaves out forms with a password. Use the live page if you trust
  your network.
- Sending files to a site.
- Tabs. There is one page at a time, with a way back.
- The robot check cannot be skipped. You must do it yourself, and a site can still refuse.
- The reader looks for the main article and hides menus and comments. On some sites it picks the wrong part. Then use
  **Show full page**.
- Tables and page layout are shown as simple text.
- A very long page is cut off after about 256 KB of text.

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
3. HTTPS is strongly recommended: the Fever key is sent with every call. For a public server name the reader
   checks the certificate, so a self-signed or private-CA certificate is refused (the list of trusted roots is
   short, see src/network/TlsRoots.h). The clock must be set, so the internet time server must be reachable if the
   clock was never set. Addresses in your home network (private IP, `.local`, a name without a dot) are not
   checked. (not yet tested on the device)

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
3. An old entry named "web" (left from earlier builds) opens like any other catalog and probably shows a feed
   error. Delete it.

To delete a server:
1. Settings > Connectivity > **OPDS Servers**. Choose the server, then **Delete Server**.
2. The reader asks first. Choose **Delete**, or **Cancel** to keep the server.
3. The reader deletes the server and its saved login. The login stays if another entry uses the same address and user.
4. It also deletes the saved lists and covers of **all** OPDS servers. They load again when you open a catalog. This can take
   several seconds.

Your downloaded books stay. Deleting a server on the File Transfer web page does the same.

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
3. The address box uses the normal text keyboard, so you can type words with spaces. Use the globe key to change
   the language.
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
  problem on this chip. The reader handles it by itself: the browser without a helper waits and retries for up
  to about 75 seconds, and News makes a second pass ("Retrying N feeds"). Please wait before you give up.
- Opening a book after Wi-Fi was on may restart the reader into that book if memory is too fragmented. This is
  automatic and the book opens as normal.

### After a join
After a join the first connections can be lost for 5-60 s: with 802.11n on the average wait to the first
successful load was about 18 s, with 11n off about 50 s (measured on 2026-12-18), so 11n stays on.

## 8. Companion apps
Both are optional. The reader works without them. They live next to this repository in C:\dev\inkbrowser.

### What the reader offers them
From the first **web page** you open in the Web browser, the reader runs a small server on port 80 with four routes (the
start page from the SD card alone does not start it):
`GET /api/v1/status` (name, firmware, battery, Wi-Fi signal, read-later counts), `GET /api/v1/bookmarks`,
`GET /api/v1/readlater`, and `POST /api/v1/readlater` (adds one address; JSON with `url` and optional
`title`; the header `Content-Type: application/json` is required, else 415). It has no password, so use it only on a
network you trust. Address the reader by its IP address, a `.local` name, its own network name or `crosspoint` in
hotspot mode; other names such as `reader.lan`, and requests from other web sites, get 403. It stops when you leave the last browser
page, and when Wi-Fi switches off. The File Transfer web server offers the same routes while it runs. The
reader sleeps most of the time, so the apps often find it offline. Open a web page on the reader first.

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
- The old `proxy` program (`/v1` protocol, token file only) is replaced by the Home Assistant helper below.
- Test status: the README of the firmware says it was installed on a real Home Assistant on 2026-12-18 and that the four
  entities and the service worked. That was with an older firmware. It was not retested on the current one.

### Home Assistant helper (add-on "E-Ink Browser Proxy", version 0.3.1)
Folder: `companions/ha-eink-proxy/addon`. It cleans big pages, runs the live page and shows the Home Assistant
dashboard. Install it as a local add-on:
1. Copy the folder to the Samba share `addons` (or `/addons`) of Home Assistant.
2. Settings > Apps > App store > menu > Check for updates > Local apps > E-Ink Browser Proxy > Install. The
   first build takes about 3 minutes on aarch64.
3. Start it. It uses host network, which the reader needs to find it. Only one helper may use the same name.
4. On the reader, connect it (section 2, "Helpers for big pages").

| Option | Meaning |
|---|---|
| `require_token` | Off by default. On: every request needs the code. |
| `access_token` | The code. You choose it and type it on the reader yourself; once it is set, the reader asks for it when pairing. If it is empty, everyone in your home network can open the dashboard through the helper. |
| `stream_zoom` | Text size of the live page, 1.0 to 3.0, default 2.0 |
| `ha_url` | Address of Home Assistant as the add-on sees it, default `http://127.0.0.1`; a standard installation needs `http://127.0.0.1:8123` |
| `ha_trusted_login` | On by default: the dashboard opens without a login. Home Assistant must be set up for this too (`trusted_networks`). |
| `ha_long_lived_token` | Only for the dashboard, when the trusted login is off |
| `ha_dashboard_path` | Which dashboard page opens |

After a robot check or a consent page that you answered yourself in the live page, the add-on remembers that answer for
Google. It keeps it only in memory, and it is gone after a restart. It never keeps logins this way. (not yet tested)

### Phone helper (Android app "E-ink Proxy", version 0.3.0)
Folder: `companions/android-eink-proxy`. Install the debug APK by USB (`adb install -r`) or copy it to the phone.
1. Open the app and turn on the switch **Proxy**. Allow notifications. The line below then says "On" and the address.
2. Phone and reader must be on the same Wi-Fi, or the reader on the hotspot of the phone.
3. Keep the phone unlocked for the first test. The first request after the installation can be empty.
4. On the reader, connect it (section 2, "Helpers for big pages").

The app does not show the Home Assistant dashboard. Only the add-on does.

## 8b. Other changes in this fork
- **Wi-Fi signal bars** are shown in the header (4 small bars, 2 px wide and up to 10 px high, next to the battery).
- **Web start page**: Settings > Connectivity > Web start page. Type an address, the word `last` (last visited
  page), or leave it empty for the local file `/start.html`.
- **Clock**: the clock at the top keeps running while Wi-Fi is busy. Before, it could stand still.
- **Frontlight**: Settings > Display > Frontlight opens the light panel (brightness and warmth), like the
  original Metalio firmware. You can also tap the status bar (top strip) on Home, File browser, Settings,
  Network mode, the Web browser lists, News, Helper for big pages, Bookmarks and OPDS lists (not on a web page).
- **News full articles**: when a feed gives only a short text, News fetches the full article page (at most 4
  pages per feed per sync; the per-feed "full pages" option fetches more).
- **Upstream**: CrossPoint `develop` was merged (9 commits).

## 9. Troubleshooting
| What you see | Likely cause | What to do |
|---|---|---|
| "The reader is low on memory." | Not enough free memory for a secure connection | Go back and try again, or leave the browser and open it again. A helper avoids this problem. |
| Feed error "no answer" | The server was reached but did not answer in time | Usually temporary, especially right after joining Wi-Fi. The sync retries it once. Sync again later. |
| Feed error "no connection" | The server could not be reached at all | Not retried. Check the address, the network and the site. |
| "The site did not answer." | Wi-Fi just joined, or the site is down | Wait up to a minute and a half, then tap Try again. |
| "This page has no text to read.", or the page is very short | The page needs scripts, or the reader picked the wrong part | Menu > Show full page (needs a helper). |
| Old content on a page | The 15-minute page copy | Menu > **Reload**. |
| News: Back during sync | This is normal | Back stops the sync. Saved articles are kept. Text shows "Stopped: N new". |
| "Feed list damaged - starting empty" | feeds.json could not be read | Add feeds again, or restore the file from a backup. |
| Companion app cannot connect | The API runs only while a web page is open in the browser | Open a web page on the reader (the start page is not enough), and check host:port. |
| The helper does not answer | It is switched off, on another Wi-Fi, or Wi-Fi on the reader just started | Start the helper. The reader asks it again after one minute, or at once when you tap Try again. From a PC you can test it with `curl http://host:8099/info`. |
| The Home Assistant dashboard stays on "Loading..." | Home Assistant is slow, or refuses the add-on | Tap Refresh. If it still happens, look in the log of the add-on for "refused a request to Home Assistant". |
| The Home Assistant dashboard does not open | The add-on cannot log in to Home Assistant | Check the add-on options `ha_url` and `ha_trusted_login` (section 8). Other pages work anyway. |
| Add-on build fails: BUILD_FROM empty | No base image given | Use the plain `debian:bookworm-slim` base. |
| Add-on build fails: libatomic.so.1 missing | Library not installed | Install the `libatomic1` package. |
| The phone helper gives nothing | Switch off, phone locked, or other Wi-Fi | The switch "Proxy" must be on, the phone unlocked and on the same Wi-Fi. The first request after install may be empty. |
| "... wants to check that you are a person." | The site asks for a robot check (seen only with a helper) | Tap Show full page and do the check yourself (section 2, "Robot check"). |
| "This site does not let the reader in." | The site refuses simple browsers | Tap Show full page. Without a helper the button is Set up helper. |
| "This site is busy or blocks the reader." | Too many visitors, or the site refuses the reader | Tap Show full page, or wait and try later. |
| "This page is too big for the reader." | The page is larger than 2 MB and there is no helper | Tap Set up helper. If you have a helper that does not answer, start it and tap Try again. For a page of a home device there is no way. |
| "This form could not be sent." | No usable answer came | The site may have received it. Check there before you send it again. |
| "Your helper must be connected again." | The helper wants a new code, or another device has its address now | Tap Set up helper, then tap the helper and type the code if the reader asks. |
| A home device does not open in the live page | Helpers block private addresses on purpose | Open it as a normal page: type its address in the address box. |

### Where things are on the SD card
- /cache/nav/web: web page cache
- /cache/nav/rss: News feeds and articles (/cache/nav/rss/img: thumbnails)
- /cache/nav/opds: OPDS catalog cache (/cache/nav/opds/covers: covers)
- /.crosspoint: settings and your data: bookmarks (web-bookmarks.txt), history, saved pages (web-readlater.txt,
  web-offline), the helper files, cookies (web-cookies.txt), Wi-Fi list (wifi.json), OPDS servers (opds.json),
  the News server (rss_server.json)
- /.crosspoint/web-proxy.txt and web-proxy-2.txt: the two helpers, one file each: address, code (may be empty), name,
  type. An old fifth line `direct` is ignored.
- /.crosspoint/web-start.txt: the Web start page: an address, the word `last` (last visited page), or no file
  (the local /start.html on the SD card).
- /.crosspoint/lite-page.tmp and stream-frame.png: temporary files.
- Over Wi-Fi (file manager, listing, WebDAV, WebSocket, plugins) you cannot see, download or change the saved logins
  (wifi.json, opds.json, koreader.json, opds_tokens.json, rss_server.json), anything in /.crosspoint whose name starts
  with `web`, lite-page.tmp, stream-frame.png and /cache/nav. Use USB drive mode or the SD card. WebDAV also cannot
  move a folder that contains these files.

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

### Helper HTTP API
In the code a helper is called "proxy". Helpers announce themselves with mDNS (`_einkproxy._tcp`, port 8099, TXT
`type=ha|android`, `ha_ready`, `v=1`). Header `X-Token` when a token is required.
| Request | Answer |
|---|---|
| `GET /info` | name, type, version, ha_ready, auth, modes, w, h (add-on also dashboard_auth); never the token |
| `GET /lite?url=&w=660` | Cleaned page. Header `X-Lite: chars=N;forms=N;challenge=0\|1`; challenge 1 = robot check |
| `GET /img?u=&w=` | Picture as 16-level PNG |
| `POST /stream/open` `{url,w,h}` | Opens a live page. The reader asks for w 684 and h 1128 (1216 minus its bar of 88). Add-on: h 200 to 2400. Phone app: h 200 to 1216, w is ignored. |
| `GET /stream/frame?session=&since=&mode=fast\|settle` | 304 if unchanged; fast = 1-bit PNG, settle = 16-level PNG |
| `POST /input` `{session,type:tap\|scroll\|text\|key,...}` | Sends input to the live page |
| `POST /stream/close` `{session}` | Closes a live page (new in 0.3.0); 200 also for an unknown session |
| `GET /ha-dashboard?h=` | Add-on only; h = page height, default 1216; token needed only when `access_token` is set |

Private, loopback and link-local addresses are blocked. Home Assistant is reachable only through `/ha-dashboard`.

### Serial test commands
Only in builds with `CROSSPOINT_SERIAL_TEST_HOOKS`. For this board that is the env `metalio_eink4_plus_dev`
(`python -m platformio run -e metalio_eink4_plus_dev`); `metalio_eink4_plus` does not have them. Send a line over
serial at 115200:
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
- Browser: src/activities/browser (BrowserUi, WebBrowserActivity, WebTextViewActivity, WebPageProbe, WebReadability, WebProxy,
  ProxyClient, StreamBrowserActivity, WebBookmarks, WebReadLater)
- News: src/activities/rss and src/network/Rss*.cpp
- Cache: src/network/NavCache.*, CoverCache.*
- OPDS server removal: src/util/OpdsCleanup.*
- Wi-Fi grace period: kWifiGraceMs in src/main.cpp
- Companion API: src/network/ReaderApi.*
