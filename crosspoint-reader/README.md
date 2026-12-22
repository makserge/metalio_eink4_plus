# CrossPoint Reader

[![Fund contributors](https://img.shields.io/badge/%F0%9F%91%91_Fund_contributors-royalty.dev-BB953A?style=for-the-badge&labelColor=1a1a1a)](https://app.royalty.dev/crosspoint-reader/crosspoint-reader)

CrossPoint is open-source e-reader firmware - community-built, fully hackable, free forever. It's maintained by a growing community of developers and readers who believe your device should do what you want - not what a manufacturer decided for you.

### Now running on:

- **ESP32C3-based** Xteink X4 and X3.
- **ESP32S3-based** Xteink X4Pro and X4Classic, Seeed reTerminal Sticky, M5PaperMono, Metalio E-Ink 4, EEGOREAD A4, Boox Picco and the Waveshare ESP32-S3-ePaper-3.97 dev board.
- **ESP32C61-based** OnePage Reader

Check [our Devices page](https://crosspointreader.com/devices) for the full list.

![CrossPoint Reader running on Xteink device](./docs/images/cover.jpg)

> If you're planning to buy an Xteink device, consider purchasing an **X3/X4 Developer Edition** through https://crosspointreader.com. CrossPoint receives a small share of each sale, helping fund development costs.

## What can CrossPoint do?

- **Reader engine**: EPUB 2/3 rendering with embedded-style option, image handling, hyphenation, kerning, adaptive table layouts, native CJK ruby annotations, chapter navigation, footnotes, bookmarks, dictionary lookups ([StarDict](docs/dictionary.md)), go-to-percent, auto page turn, orientation control, focus reading, KOReader progress sync and more.

- **Various formats**: native handling for `.epub`, `.xtc/.xtch`, `.txt`, and `.bmp`.

- **Touch reading**: follow EPUB links and look up words in the dictionary on touch-enabled devices.

- **Highlights and clippings**: highlight text in EPUBs and save excerpts as clippings. Use the reader menu on button devices, or hold a word and drag the selection handles on touch devices. Look up selected words or phrases in the dictionary. Enable Sync Clippings to sync saved excerpts through a compatible CrossPoint Sync server. See [Clippings and Highlights](USER_GUIDE.md#53-clippings-and-highlights).

- **Screenshots.**

- **Custom fonts**: install your favorite fonts on the SD card.

- **Tilt page turn (X3 and Sticky)**.

- **Bluetooth page turners**: pair a remote under Settings → Connectivity → Bluetooth Page Turner. Map short and long presses to page turns, chapter navigation, the reader menu, or clipping selection.

- **Display calibration (EEGO A4)**. Open Settings → Display → Calibrate Display. Keep the reader on while it takes three readings. The screen can fade for about 35 seconds. If calibration fails, the reader keeps the previous setting.

- **USB Drive mode (X4Pro)**: access the SD card as USB mass storage.

- **Library workflow**: indexed title/author search, recently-added and alphabetical views, multilingual grouping, folder browser, recent books, and SD-cache management.

- **Wireless workflows**:
  
  - File transfer web UI
  - EPUB Optimizer
  - Web settings UI/API (edit many device settings from browser)
  - WebSocket fast uploads
  - WebDAV handler
  - AP mode (hotspot) and STA mode (join existing Wi-Fi), both with QR helpers
  - Calibre wireless connect flow
  - OPDS browser with saved servers (up to 8), search, pagination, and direct download; hold Back for one second and release in a catalog to return to the main menu
  - OTA update checks and installs from GitHub releases

- **Customization**: night mode, multiple themes (Classic, Lyra, Lyra Extended, RoundedRaff), sleep screen modes including transparent overlays, front/side button remapping, status bar controls, power-button behavior, refresh cadence, and more.

- **Localization**: 34 UI languages and counting, including CJK font fallback and RTL support.

- **SD card plugins**: install plugins for book catalogs, downloads, and tools in the device's web interface. Enable Plugins under Settings → Connectivity to show them on Home. On-device plugins use existing firmware screens and operations. JavaScript runs in a browser on your phone or computer, and its page must stay open while it works. Plugins follow [CrossPoint's reading-focused scope](SCOPE.md#out-of-scope). See the [plugin guide](docs/sd-plugins.md).

### Coming soon:

- More themes.

- Much more! stay tuned.

---

## inkbrowser fork for the Metalio E-Ink 4 Plus

This fork adds a web browser, a news reader and many speed and Wi-Fi changes for the Metalio E-Ink 4 Plus (ESP32-S31). Full user guide: [docs/INKBROWSER-GUIDE.md](docs/INKBROWSER-GUIDE.md).

### What the fork adds

- **Web browser** as its own Home entry. It shows pages as readable text with underlined links. A page has an address box (type an address or search words), a menu (three dots) and a page bar; a simple search form of the site is shown as a search box on page 1. The menu has bookmarks, history, saved pages for reading without Wi-Fi, reload, forms and "Show full page". The start page is a local file `/start.html` on the SD card (search box and one link, created on first use); change it in Settings > Connectivity > Web start page (an address, `last`, or empty for the local file). Cookies and a 15-minute page cache are included.
- **Helpers for big pages** (optional): a phone app and a Home Assistant add-on that open a page in a real browser and send the reader a light version. Both can be stored. The reader chooses by itself: Home Assistant, then phone, then one direct load. Private addresses, SD files and POST forms are always loaded directly. The reader finds helpers with mDNS (`_einkproxy._tcp`); in home network mode no code is needed. Connect them in Web browser > menu > Helper for big pages.
- **Live page** ("Show full page", needs a helper): the helper renders the real page and sends pictures of it; taps, swipes and typed text go back. A bar at the bottom has Close, Type and Refresh. It is also the way to answer a robot check, and it shows the Home Assistant dashboard (add-on only).
- **Also**: Wi-Fi signal bars in the header; Settings > Display > Frontlight opens the light panel (brightness and warmth), and so does a tap on the status bar (top strip) on Home, File browser, Settings, the Web browser lists, News, Helper for big pages, Bookmarks and OPDS lists; News fetches the full article page when a feed gives only a short text (at most 4 pages per feed per sync); CrossPoint `develop` merged (9 commits).
- **News**: RSS/Atom feeds and the Fever API (FreshRSS, Miniflux), offline articles, thumbnails and a retry pass for failed downloads.
- **OPDS 2.0 first**, with cover thumbnails and refresh.
- **Languages**: keyboard language key (EN/RU/DE); UI languages EN/RU/DE built in; hyphenation en/de/ru in this build env.
- **Page turn speed** (Settings > Reader): Quality or Fast. Measured about 750 ms per turn in Quality and about 340 ms in Fast.
- **Speed work**: idle next-page pre-load, hardware JPEG decode with software fallback, SD read cache, chapter inflate on the second core, early panel power-up.
- **Wi-Fi and TLS**: Wi-Fi stays on for 10 minutes after you leave a network screen (no reboot on Back). TLS curves are limited to X25519 and P-256 (handshake CPU time on Wikipedia: 1.4 s to 0.18 s).
- **Reading progress**: recovery and debounce.
- **Reader network API** (port 80, no authentication): `GET /api/v1/status`, `GET /api/v1/bookmarks`, `GET /api/v1/readlater`, `POST /api/v1/readlater`. It is served only while the Web browser or File Transfer screen is open. Open the reader by IP address, `.local` name, its own network name or `crosspoint` (hotspot mode); requests from other web sites are refused (no CORS), and the `POST` needs `Content-Type: application/json`.

### Companion projects (outside this repo)

- `../companion-android`: Android "Send to reader" app.
- `../companion-ha`: Home Assistant custom component `inkbrowser_reader`.
- `../companions/ha-eink-proxy`: Home Assistant add-on "E-Ink Browser Proxy" (0.3.1), the Home Assistant helper.
- `../companions/android-eink-proxy`: Android app "E-ink Proxy" (0.3.0), the phone helper with the same API (port 8099).

Tested on 2026-12-18:

- Phone app: share and read-later list against the real reader: passed.
- Home Assistant component installed on a real Home Assistant: 4 entities and the `send_to_reader` action: passed.

The helpers were verified on the device with older versions. The new browser screens were checked on the reader on 2026-12-22; the live page, the robot check and the change between helpers are not fully tested with the current versions. See the guide for setup.

### Build and flash

PlatformIO environment `metalio_eink4_plus`. On Windows, set `PLATFORMIO_CORE_DIR` and use a UTF-8 console.

```bash
python -m platformio run -e metalio_eink4_plus
```

Flash only the app (the image is about 88% of the 6.25 MB app partition; do not use `-O2` on `src`, it adds 1.1 MB and overflows):

```bash
esptool.py --chip esp32s31 --port COMx --baud 921600 write-flash 0x10000 .pio/build/metalio_eink4_plus/firmware.bin
```

### Known issues

- After a Wi-Fi join, the first connections can be lost for 5-60 s. With 802.11n off it was worse (about 50 s against about 18 s with 11b/g/n), so the 802.11n theory is rejected. The cause is still open.
- The TCP window is fixed at 5.7 KB, so downloads run at about 75-125 KB/s.
- Fast page-turn mode may ghost. Check it on the panel.
- Habr RSS is unreachable on the owner's network.
- Serial test commands exist only in builds with `CROSSPOINT_SERIAL_TEST_HOOKS`.

### More information

- [docs/INKBROWSER-GUIDE.md](docs/INKBROWSER-GUIDE.md)
- Git tags `merged-build-ok`, `rss-retry-1`, `speed-batch-1`, `stall-batch-1`, `stall-batch-2` and branch `inkbrowser-wip`. The SDK submodule `freeink-sdk` is on its own branch `inkbrowser-wip`.

---

## USB-locked devices (Xteink Unlocker)

Some Xteink units purchased from third-party stores (e.g. AliExpress) ship with USB flashing locked from the factory.
If your device is locked, you will need to use the **Xteink Unlocker** tool available at
https://crosspointreader.com/#unlock-tool before you can flash CrossPoint.

**You do not need this tool if you bought your device directly from xteink.com.** Those units are not locked.

**Not sure if your device is locked?** Power it on, connect the USB-C cable, and try flashing via the web flasher first (see
[Install firmware](#install-firmware) below). If the browser's serial device picker does not show your device, try a different
USB port or browser before assuming the device is locked. Only reach for the unlocker if the device still doesn't appear.

> ### ⚠️ WARNING: READ THIS BEFORE USING THE UNLOCKER ⚠️
> 
> **The only officially supported firmwares in the unlock tool are CrossPoint and CrossInk.**
> 
> Flashing any other firmware on a USB-locked device may **permanently brick the device** or leave it **permanently
> stuck on that firmware with no recovery path**. Once USB flashing is re-locked, your only way back is via OTA, and if
> the firmware you flashed doesn't support OTA, **there is no way out**.

## Install firmware

### Web installer (recommended)

1. Connect your device to your computer via USB-C and wake/unlock the device
2. Go to https://crosspointreader.com/#flash-tools, select your device (X3, X4, Xteink X4Pro, Seeed reTerminal Sticky, or M5PaperMono), and choose an official CrossPoint release.

### Web installer (specific version)

1. Connect your device to your computer via USB-C and wake/unlock the device
2. Download the firmware file for your device from [Releases](https://github.com/crosspoint-reader/crosspoint-reader/releases), or compile yourself.
3. Go to https://crosspointreader.com/#flash-tools, select your device, click "Custom .bin" and upload the firmware file.

### Revert to Official Firmware

To revert to the official firmware, you can also flash the latest official firmware using https://crosspointreader.com/#flash-tools.

### Command line

1. Install [`esptool`](https://github.com/espressif/esptool):

```bash
pip install esptool
```

2. Download the firmware file for your device from the [releases page](https://github.com/crosspoint-reader/crosspoint-reader/releases).
3. Connect your device via USB-C.
4. Find the device port. On Linux, run `dmesg` after connecting. On macOS:

```bash
log stream --predicate 'subsystem == "com.apple.iokit"' --info
```

5. Flash an X3 or X4:

```bash
esptool.py --chip esp32c3 --port /dev/ttyACM0 --baud 921600 write_flash 0x10000 /path/to/firmware.bin
```

   Flash an Xteink X4Pro, Seeed reTerminal Sticky, or M5PaperMono:

```bash
esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write_flash 0x10000 /path/to/firmware.bin
```

### Manual

See [Development quick start](#development-quick-start) below.

---

## Custom SD-card fonts

On devices with external RAM enabled in CrossPoint, copy `.ttf`, `.otf`, or `.ttc` files to the SD card and select them as reader fonts. Put one file in `/fonts/` or `/.fonts/`, or put one family's files in a subfolder. See the [SD card font guide](./docs/sd-card-fonts.md) for the folder layout and styles.

On other devices, convert the font to `.cpfont` first. `.cpfont` files also work on devices with external RAM enabled and have better performance. No firmware reflash is needed to add fonts.

To make `.cpfont` files:

1. Go to https://crosspointreader.com/fonts and open the "SD-card font builder" form.
2. Upload up to four styles (regular, bold, italic, bold-italic), set the family name, point sizes, and Unicode range.
3. Download the generated `.cpfont` files.
4. Copy them to your SD card under `/fonts/YourFont/` (or `/.fonts/YourFont/` to hide the folder).
5. Select the font on the device from the font settings.

Conversion runs the firmware repo's `lib/EpdFont/scripts/fontconvert_sdcard.py` script unmodified, so output matches a local host build.

---

## Documentation

- [User Guide](./USER_GUIDE.md)
- [Inkbrowser guide](./docs/INKBROWSER-GUIDE.md) - Web browser, helpers for big pages, live page, News, companion apps and Wi-Fi behaviour of this fork
- [Web server usage](./docs/webserver.md)
- [Web server endpoints](./docs/webserver-endpoints.md)
- [Project scope](./SCOPE.md)
- [Contributing docs](./docs/contributing/README.md)
- [Touch and UI development](./docs/contributing/touch-and-ui.md) - how to build new screens on the FreeInkUI activity bases (UiListActivity and friends), plus build envs for the non-Xteink touch devices

---

## Development quick start

### Prerequisites

- [pioarduino PlatformIO Core](https://github.com/pioarduino/platformio-core) or [VS Code + pioarduino IDE](https://github.com/pioarduino/pioarduino-vscode-ide)
- Python 3.8+
- `clang-format` 21
- USB-C cable supporting data transfer

### Setup

```bash
git clone --recursive https://github.com/crosspoint-reader/crosspoint-reader
cd crosspoint-reader

# if cloned without --recursive:
git submodule update --init --recursive
```

### Nix/NixOS

Nix/NixOS users can enter the development shell with either `nix develop` (flakes) or `nix-shell`:

```bash
nix develop -f nix
# or
nix-shell nix
```

To flash a connected ESP32-C3 device, enable PlatformIO's udev rules in your NixOS configuration:

```nix
services.udev.packages = with pkgs; [ platformio-core.udev ];
```

After rebuilding the system configuration, reconnect the device or reload udev rules.

### Build / flash / monitor

```bash
pio run --target upload
```

### Contributor pre-PR checks

```bash
./bin/clang-format-fix
pio check -e default
pio run -e default
```

### Debugging

After flashing the new features, it’s recommended to capture detailed logs from the serial port.

First, make sure all required Python packages are installed:

```python
python3 -m pip install pyserial colorama matplotlib
```

After that run the script:

```sh
# For Linux
# This was tested on Debian and should work on most Linux systems.
python3 scripts/debugging_monitor.py

# For macOS
python3 scripts/debugging_monitor.py /dev/cu.usbmodem2101
```

Minor adjustments may be required for Windows.

---

## Internals

CrossPoint Reader is pretty aggressive about caching data down to the SD card to minimise RAM usage. The ESP32-C3 only has ~380KB of usable RAM, so we have to be careful. A lot of the decisions made in the design of the firmware were based on this constraint.

### Data caching

The first time chapters of a book are loaded, they are cached to the SD card. Subsequent loads are served from the
cache. This cache directory exists at `.crosspoint` on the SD card. The structure is as follows:

```text
.crosspoint/
├── epub_<hash>_<size>_<mtime>/ # one directory per book path and source identity
│   ├── progress.bin     # reading position (chapter, page, etc.)
│   ├── cover.bmp        # generated cover image
│   ├── book.bin         # metadata: title, author, spine, TOC
│   ├── css_rules.cache  # parsed CSS rule cache
│   ├── img_*            # rendered image cache files
│   └── sections/        # per-chapter layout cache
│       ├── 0.bin
│       ├── 1.bin
│       └── ...
├── settings.json        # device settings
├── state.json           # resume/runtime state
└── recent.json          # recent books list
```

CrossPoint 2.0.0 stores bookmarks and clippings outside the book cache, so they stay available after an upgrade. The first time CrossPoint uses a book after upgrading, it moves its older `epub_<hash>` cache to the new size-and-date key and keeps the reading position. Chapter layout is rebuilt once. Replacing a book outside CrossPoint selects a new cache when the file size or modification time changes.

To remove old caches, use **Clear Reading Cache** in reader settings. This clears all saved reading positions, but keeps bookmarks and clippings. Do not delete `/.crosspoint` to clear the cache. That folder also holds bookmarks, clippings, and device settings.

For more details on the internal file structures, see the [file formats document](./docs/file-formats.md).

---

## Contributing

Contributions are welcome. If you're new to the codebase, start with the [contributing docs](./docs/contributing/README.md). For things to work on, check the [ideas discussion board](https://github.com/crosspoint-reader/crosspoint-reader/discussions/categories/ideas) — leave a comment before starting so we don't duplicate effort.

Everyone here is a volunteer, so please be respectful and patient. For governance and community expectations, see [GOVERNANCE.md](./GOVERNANCE.md).

---

## Community forks

One of the best things about open source is that anyone can take the code in a different direction. If you need something outside CrossPoint's [scope](./SCOPE.md), check out the community forks:

- [CrossInk](https://github.com/uxjulia/CrossInk) — UX focused with minimal reading stats and broader customizations for the reading experience.

- [papyrix-reader](https://github.com/bigbag/papyrix-reader) — Adds FB2 and MD format support. Actively maintained with Arabic script support. Custom themes.

- [inx](https://github.com/obijuankenobiii/inx) — Completely reimagines the user interface with tabbed navigation.

- [Witch(hunt) Reader](https://github.com/jpirnay/witchhunt-reader) — More faithful CSS styling and background work for slightly snappier interaction. Weather information panel. Markdown support.

**Note:** Many of these features will make their way into CrossPoint over time. Each project chooses its own priorities and tradeoffs.

Want to build your own device? Be sure to check out the [Silkscreen](https://silkscreenreader.com) project or [OnePage Reader](https://github.com/MoveCall/onepage-reader).

---

## Credits (inkbrowser fork for the Metalio E-Ink 4 Plus)

This fork adds a web browser, News (RSS/Atom and Fever), a reader API, an optional helper client (light pages and live page), FB2 books and OPDS 2.0 support on top of other people's work. Thank you to:

**Code used in this build**

- [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader) (MIT) — the firmware this fork is built on, incl. the OPDS client and the file-transfer web server.
- [Metalio E-Ink 4 Plus support, PR #4277](https://github.com/crosspoint-reader/crosspoint-reader/pull/4277) — the ESP32-S31 / Metalio board port this branch started from.
- [FreeInk SDK](https://github.com/Free-Ink/freeink-sdk) (MIT) — hardware abstraction, display, touch and keyboard UI (`freeink-sdk/`). Our small local change: a touch-down hook.
- [Lexbor](https://github.com/lexbor/lexbor) (Apache-2.0) — HTML parser used by the web browser (`lib/lexbor/`, see its `LICENSE-lexbor` and `NOTICE-lexbor`).
- [ArduinoJson](https://arduinojson.org) (MIT) — JSON for the reader API and the proxy client.

- Third-party libraries as used by CrossPoint itself (wolfSSL, FreeType and stb_truetype, expat, JPEGDEC, PNGdec, miniz and others): see their licences under `licenses/` and in the library folders.

**Code and ideas adapted from other projects (all MIT; each source file names its origin in a comment)**

- [CrossDink](https://github.com/prokrypt/CrossDink) (prokrypt) — structure of the SD write-behind buffer (`src/network/SdWriteBehind.*`) and of the overlapped chapter inflate on the second core (`lib/Epub/Epub/HtmlInflateStream.*`).
- [freeink-sdk, SpeedInk branches](https://github.com/gregbarbosa/freeink-sdk) (gregbarbosa) — the PSRAM sector read cache of the SD driver (commits 7ca3648 and f0fad7a).
- [crossink-xray / its freeink-sdk fork](https://github.com/glaucon1984/freeink-sdk) (glaucon1984) — the shorter TPS65185 wake wait (3c3f4c3) and the early panel power-up with `expectFrame()` (fb0bf8d, d68d01e).
- [YACP](https://github.com/Sichroteph/YACP) (Sichroteph) — the idea of joining Wi-Fi with the scanned BSSID and channel.

**Reviewed for ideas only, no code copied**

- [CrossInk](https://github.com/uxjulia/CrossInk), [OrbitInk](https://github.com/Springwip/OrbitInk), [metalio-crosspoint-public](https://github.com/bartiprime/metalio-crosspoint-public).
- [Book32 / InkDeck](https://github.com/rolohaun/Book32) is AGPL-3.0: it was read for ideas only and no code from it is in this tree.

**Services used by default:** [Google](https://www.google.com) as the search form and a link on the default start page, [Hacker News](https://news.ycombinator.com) as a test RSS feed, [BBC News](https://feeds.bbci.co.uk/news/rss.xml) and [Habr](https://habr.com) as test RSS feeds, and [Project Gutenberg](https://www.gutenberg.org) as an example OPDS catalog.

Licences stay with their authors; see `LICENSE` and `licenses/`.

---

CrossPoint Reader is **not affiliated with Xteink or any device manufacturer**.
