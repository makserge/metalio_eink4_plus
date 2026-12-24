# E-Ink Browser Proxy (Home Assistant add-on)

Headless Chromium proxy for a 684x1216, 16-gray e-ink reader (version 0.3.6). Modes: `lite` (cleaned
page, images as 16-level PNG), `stream` (frames + touch input), plus the Home Assistant dashboard.
Announces itself via mDNS as `_einkproxy._tcp` (TXT `type=ha`, `ha_ready`, `v=1`).

## Install
Local add-on:
1. Copy the `addon` folder to the Samba share `addons` (or `/addons`) of Home Assistant.
2. Settings > Apps > App store > menu > Check for updates > Local apps > E-Ink Browser Proxy > Install. The first build takes about 3 minutes on aarch64.
3. Set the options, then Start. The add-on uses host network (needed for mDNS). Only one proxy may advertise the same mDNS name.

Build notes: plain Debian base image (the new Supervisor no longer passes `BUILD_FROM`); `libatomic1` is needed for Playwright.

## Options
| option | meaning |
|---|---|
| `require_token` | off by default (home network mode: no token for pages, images and Stream). On = every request needs the token; set `access_token` too, a generated one is not shown anywhere. |
| `access_token` | the token for `require_token`; if set, it is also required for the dashboard (empty = dashboard open to the home network), and the reader asks for it when you connect it. |
| `stream_zoom` | Stream zoom, 1.0 to 3.0, default 2.0. Pages lay out at (width / zoom) CSS px and are scaled up, so text is large. Applies to new Stream sessions. |
| `ha_url` | address that works from the add-on, e.g. `http://192.168.x.y`. Default in the add-on config `http://127.0.0.1` (port 80): for a standard installation set `http://127.0.0.1:8123`. Scheme, host and port must be exactly those of Home Assistant: other ports of that host, and a redirect to another port or to https, are refused |
| `ha_trusted_login` | default on. Dashboard login without a token through the HA auth provider `trusted_networks` on loopback (127.0.0.1, ::1), pinned to the owner user. The add-on side is in the code (0.2.3); the Home Assistant `trusted_networks` setup was not verified. With no `access_token` set, the dashboard is open to the home network. |
| `ha_long_lived_token` | only for the dashboard: create it under your HA profile (not needed with trusted login). |
| `ha_dashboard_path` | default `/lovelace/0` |

## API (header `X-Token` when a token is required; `/info` is open and never returns the token)
`GET /info` (name, type, version, ha_ready, auth, dashboard_auth, modes, w, h), `GET /lite?url=&w=660` (title in `X-Title`, percent-encoded; `X-Lite: chars=N;forms=N;challenge=0|1`, challenge 1 = the page is a robot check; answers within 25 s), `GET /img?u=&w=`,
`POST /stream/open {url,w,h}`, `GET /stream/frame?session=&since=&mode=fast|settle` (fast = 1-bit dithered PNG, settle = 16-level PNG; 304 if unchanged; headers `X-Frame`, `X-Dirty`, and `X-Settle: 1` when the page was idle 1.5 s, so request a settle frame),
`POST /input {session,type:tap|scroll|text|key,...}`, `POST /stream/close {session}` (200 also for an unknown session), `GET /ha-dashboard?h=` (token required only when `access_token` is set).
`h` is the page height, default 1216, limited to 200 to 2400. The reader asks for 1128, so that its button bar hides nothing.

Private, loopback and link-local targets are blocked twice: in the Playwright route handler, and in a small local proxy inside
the add-on that all Chromium connections use (redirects and WebSockets too). The proxy connects only to the address it has checked.
Tested with local Chrome and an imitation of Playwright; not yet tested with real Playwright.

Home Assistant itself is reachable only through `/ha-dashboard` and the session it opens. `/lite`, `/img` and `/stream/open` answer 403
for the `ha_url` host, and its login is never used outside dashboard sessions. Inside a dashboard session, a page of another site
may lead back to Home Assistant with an ordinary link (a GET of the whole page, without the add-on's token, not to `/api` or `/auth`,
except the login page as Home Assistant itself asks for it), but it cannot call it in the background, send forms to it, show it in a
frame or redirect into `/api` or `/auth`. Each refusal is written to the add-on log. With an `https` `ha_url` redirects cannot be
checked (the connection is encrypted end to end); the default `http` address is checked.

## Changes in 0.3.6
- Chromium runs as the unprivileged user `browser` (`addon/chromium-user.sh`). It cannot read `/data`, so a
  compromised web page no longer reaches the add-on options and the Home Assistant token. Chromium's own
  sandbox is still off: an add-on container does not have the kernel rights it needs.

## Changes in 0.3.5

- With `access_token` set, `/info` says `auth: true`: the reader asks for the code while connecting (a reader connected without it: tap the helper again). Such a reader does not follow the add-on to a new address by itself.
- Stream: a tab or popup opened by a tap or key is shown; other new tabs are closed. Frames have exactly the asked size at every `stream_zoom`. A slow screenshot no longer ends the view.
- Images: up to 16 megapixels after decoding (a JPEG is decoded at a reduced size); 2 are converted at the same time.
- The add-on no longer asks for the Home Assistant API, and Chromium gets no tokens in its environment.
- The mDNS announcement follows a change of the IP address.

## Changes in 0.3.3

- A feed (several posts, each with a linked heading) is shown as a list; the longest post no longer stands for the whole page.

## Changes in 0.3.2 (security)
- Requests are accepted only under an IP address, `localhost`, `homeassistant`, a `*.local` name, the machine's host name or the
  host of `ha_url`; any other `Host` (for example a router name like `ha.lan`) gets 403. A foreign `Origin` gets 403.
- `POST` needs `Content-Type: application/json` (415 otherwise) and at most 64 KB (413).
- Dashboard sessions: `/stream/frame` and `/input` need the token when `access_token` is set.
- `/lite`: the cleaner runs isolated from the page's scripts, its result is filtered by an allowlist, and the answer carries a
  `Content-Security-Policy` (forms do not submit in a desktop browser) and `Referrer-Policy: no-referrer`.
- IPv6 addresses of the home network count as private. Images are downloaded through the checking proxy. WebRTC may not bypass it.
- Limits: images up to 40 megapixels (16 since 0.3.5), 4 images and 2 page openings at the same time (503 when busy).
- Home Assistant in a dashboard session: stricter rules (above); the `Referer` exception of 0.3.1 is removed.

Cookies: every page starts without cookies. Exception: when you answer a consent page or pass a robot check yourself in Stream, the cookies
`GOOGLE_ABUSE_EXEMPTION`, `SOCS` and `CONSENT` are reused by later Lite and Stream pages. Only these names, only in memory (gone after a restart), never logins, never from the dashboard.

`addon/lite.js` is the page cleaner. It must stay identical to `cleaner.js` in the Android app.

Limits: 3 sessions (least recently used is evicted), 5 min idle expiry, 300 requests/min/IP.
Keep the port on your LAN only.
