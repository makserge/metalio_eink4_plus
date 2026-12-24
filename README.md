# Web browser for the Metalio E-Ink 4 Plus reader

Firmware that turns the Metalio E-Ink 4 Plus e-reader into a book reader with a web browser, plus two optional
helpers that prepare heavy web pages for it.

The firmware is a fork of [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader).

## What you get

- **Read books** as in CrossPoint (EPUB and more), with FB2 support added.
- **Browse the web** as clean text that is easy to read on e-ink. Pictures open with a tap.
- **Address suggestions** from the pages you visited before.
- **News** from RSS/Atom feeds or a FreshRSS / Miniflux server.
- **Helpers for big pages** (optional). Without one the reader loads pages by itself, which works for simple sites.

| Part | Folder | Needed? |
|---|---|---|
| Reader firmware | [`crosspoint-reader/`](crosspoint-reader) | Yes |
| Home Assistant add-on | [`companions/ha-eink-proxy/`](companions/ha-eink-proxy) | Optional |
| Android app | [`companions/android-eink-proxy/`](companions/android-eink-proxy) | Optional |

The full manual is the [user guide](crosspoint-reader/docs/INKBROWSER-GUIDE.md).

## Using the browser

1. On the Home screen choose **Web browser**. The reader joins Wi-Fi when you open the first page.
2. Tap the box at the top and type a search or an address. Tap a suggestion to open it at once.
3. Tap a link to follow it. Tap **Picture: …** to see a picture.
4. The three dots open the menu: saved pages, bookmarks, history and the helper settings.

**Text too small?** The browser uses the book font: **Settings > Reader > Reader Font Size**. For sizes above
18 pt, copy a `.ttf` font into the `/fonts/` folder of the SD card and pick it under **Reader Font Family**.

## Helpers for big pages

A helper is a small program on your own network. It opens the page in a real browser, removes the clutter and sends
the reader a light copy. With both set up, the reader asks Home Assistant first, then the phone, then loads the page
itself.

**Home Assistant add-on**

1. Copy `companions/ha-eink-proxy/addon` into the `addons` share of Home Assistant.
2. In the app store choose **Check for updates**, then install **E-Ink Browser Proxy** and start it.

**Android app**

1. Build and install the app ([instructions](companions/android-eink-proxy/README.md)).
2. Open it and switch **Proxy** on.

Then, on the reader: **Web browser > three dots > Helper for big pages**.

> By default a helper answers everyone on your home network without a code. Turn on **Require token** if other
> people share that network.

## Building the firmware

You need [git](https://git-scm.com) and [PlatformIO](https://platformio.org/install/cli).

```bash
git clone --recurse-submodules https://github.com/makserge/metalio_eink4_plus.git
cd metalio_eink4_plus
```

The HTML parser is downloaded separately and needs a one-line fix:

```bash
git clone https://github.com/lexbor/lexbor.git lexbor
git -C lexbor checkout a3ef349
git -C lexbor apply ../patches/lexbor-string-h.patch
```

Build:

```bash
cd crosspoint-reader
pio run -e metalio_eink4_plus
```

The result is `.pio/build/metalio_eink4_plus/firmware.bin`.

## Installing on the reader

> **Flashing is at your own risk.** Back up the whole flash of your reader first, so that you can go back.

The command below writes only the application, at address `0x10000`. It assumes the reader starts from the first
application slot, which is not the case on every device. Do not write the bootloader or the partition table.

```bash
esptool --chip esp32s31 --port <your serial port> write-flash 0x10000 .pio/build/metalio_eink4_plus/firmware.bin
```

**Note:** this build has the serial test commands switched on (`CMD:OPEN`, `CMD:TAP`, `CMD:SCREENSHOT` over USB).
Remove `-DCROSSPOINT_SERIAL_TEST_HOOKS` from `platformio.ini` if you do not want them.

## Good to know

- Some sites, Google among them, may show a robot check. The reader cannot solve it for you; see
  "Robot check" in the user guide.
- Pictures are not drawn inside the text; each one opens separately and takes a few seconds.
- History suggestions ignore upper and lower case for Latin letters only.

## Licence

The firmware keeps the [MIT licence](crosspoint-reader/LICENSE) of CrossPoint Reader. Third-party notices are in
[`crosspoint-reader/licenses/`](crosspoint-reader/licenses) and
[`crosspoint-reader/lib/lexbor/`](crosspoint-reader/lib/lexbor) (Apache-2.0).
