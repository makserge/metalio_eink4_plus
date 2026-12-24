"""E-ink browser proxy (Home Assistant add-on).

Serves a 684x1216 16-gray e-ink reader: /lite (cleaned HTML), /img (dithered
PNG), /stream/* + /input (screenshot streaming), /ha-dashboard, /info.
"""
import asyncio
import hashlib
import hmac
import html as htmlmod
import io
import ipaddress
import json
import logging
import math
import os
import posixpath
import re
import secrets
import socket
import time
import uuid
from collections import deque
from contextlib import asynccontextmanager
from html.parser import HTMLParser
from urllib.parse import parse_qs, quote, unquote, urljoin, urlparse, urlsplit

import httpx
from fastapi import FastAPI, Request
from fastapi.exceptions import RequestValidationError
from fastapi.responses import JSONResponse, Response
from PIL import Image, ImageChops
from playwright.async_api import async_playwright

log = logging.getLogger("einkproxy")
logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")

VERSION = "0.3.6"
# Wikimedia and similar sites block browser-like User-Agents from non-browser clients; say who we are.
IMG_UA = os.environ.get("IMG_USER_AGENT", "einkproxy/0.1 (e-ink reader image proxy; +https://github.com/crosspoint-reader/crosspoint-reader) httpx")
PORT = int(os.environ.get("PORT", "8099"))
DATA = os.environ.get("DATA_DIR", "/data")
CACHE_DIR = os.path.join(DATA, "cache")
SCREEN_W, SCREEN_H = 684, 1216

NAV_TIMEOUT_MS = 25000
STREAM_NAV_MS = 20000     # page load part of /stream/open and /ha-dashboard (the reader gives up at 30 s)
IMG_MAX_BYTES = 8 * 1024 * 1024
IMG_CACHE_MAX_BYTES = 200 * 1024 * 1024
IMG_MAX_PIXELS = 16_000_000   # as decoded: a large JPEG is decoded at a reduced size
IMG_CONCURRENCY = 4       # downloads and conversions at the same time
DITHER_CONCURRENCY = 2    # ... of which conversions, which need the memory
IMG_WAIT_S = 20
IMG_TOTAL_S = 30          # one download, however slowly it trickles
OPEN_CONCURRENCY = 2      # /stream/open and /ha-dashboard at the same time
OPEN_WAIT_S = 10
BODY_MAX_BYTES = 64 * 1024
LITE_MAX_HTML = 1_500_000
MAX_SESSIONS = 3
SESSION_IDLE_S = 300
HA_RECHECK_S = 300        # Home Assistant state for mDNS when nobody asks /info
POPUP_AFTER_INPUT_S = 5   # a new tab this soon after a tap or key is shown
POPUPS_MAX = 3
FRAME_SHOT_S = 8          # the reader gives a frame poll 10 s
INPUT_SHOT_S = 10
SHOT_ERRORS_MAX = 8       # so many failed screenshots in a row: the page is dead
SETTLE_IDLE_S = 1.5       # page idle time after which the device should request a settle frame
RATE_LIMIT = 300          # requests ...
RATE_WINDOW_S = 60        # ... per IP per window
LITE_CONCURRENCY = 2
LITE_TOTAL_S = 23         # /lite answers within this time (the reader gives up at 30 s)
LITE_HARD_S = 60          # a stuck browser may not hold a lite slot longer than this
LITE_THIN_CHARS = 200     # less text than this: the page may still be loading, so clean it once more

PAL16 = [v * 17 for v in range(16) for _ in range(3)]
LEVELS = [v >> 4 for v in range(256)]


class ApiError(Exception):
    def __init__(self, status, msg):
        self.status, self.msg = status, msg


# ---------------------------------------------------------------- config
def load_options():
    try:
        with open(os.path.join(DATA, "options.json"), encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


OPT = load_options()
HA_URL = (OPT.get("ha_url") or os.environ.get("HA_URL") or "http://homeassistant.local:8123").rstrip("/")


def host_of(url):
    try:
        return (urlparse(url or "").hostname or "").lower().rstrip(".")
    except ValueError:
        return ""


def origin_of(url):
    """scheme://host[:port] as a browser writes location.origin, or "" when it is not a valid http(s) address."""
    try:
        p, host = urlparse(url or ""), host_of(url)
        if p.scheme not in ("http", "https") or not host:
            return ""
        port = p.port or (443 if p.scheme == "https" else 80)
    except ValueError:
        return ""
    host = "[%s]" % host if ":" in host else host
    return "%s://%s%s" % (p.scheme, host, "" if port == (443 if p.scheme == "https" else 80) else ":%d" % port)


HA_HOST = host_of(HA_URL)
HA_ORIGIN = origin_of(HA_URL)
HA_PORT = urlparse(HA_ORIGIN).port or (443 if HA_ORIGIN.startswith("https:") else 80)
HA_DASH_PATH = OPT.get("ha_dashboard_path") or "/lovelace/0"
# Secrets: kept only in these module globals; never logged or returned.
HA_TOKEN = OPT.get("ha_long_lived_token") or ""
TOKEN = OPT.get("access_token") or ""
# Home network mode (default): pages, images and streams need no token; only /ha-dashboard does.
REQUIRE_TOKEN = bool(OPT.get("require_token", False))
try:
    STREAM_ZOOM = max(1.0, min(3.0, float(OPT.get("stream_zoom") or 2.0)))
except (TypeError, ValueError):
    STREAM_ZOOM = 2.0  # Stream pages render at (w/zoom) CSS px and are scaled up: bigger text on the small panel


def ensure_access_token():
    """Auth is mandatory: use the option, else a persisted token, else generate 128 bits."""
    global TOKEN
    path = os.path.join(DATA, "token.txt")
    if not TOKEN and not REQUIRE_TOKEN:
        log.info("home network mode: no token needed (the HA dashboard is open to the home network)")
        return
    if not TOKEN:
        log.warning("require_token is on but access_token is empty: set access_token in the add-on options, "
                    "otherwise there is no code to type on the reader")
        try:
            with open(path, encoding="utf-8") as f:
                TOKEN = f.read().strip()
        except OSError:
            pass
    if not TOKEN:
        TOKEN = secrets.token_hex(16)
        try:
            os.makedirs(DATA, exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(TOKEN + "\n")
            os.chmod(path, 0o600)
        except OSError:
            log.warning("could not persist token to %s", path)
    if not TOKEN:
        raise SystemExit("no access token available")
    log.info("access token is set (from the option or %s)", path)


ensure_access_token()


# ---------------------------------------------------------------- SSRF guard
_dns_cache = {}
_local_nets = (0.0, ())


def read_local_networks(addresses="/proc/net/if_inet6", routes="/proc/net/ipv6_route"):
    """IPv6 networks of this machine and its links. Their addresses are global, but they are the home network."""
    nets = set()
    try:
        with open(addresses, encoding="ascii") as f:
            for line in f:
                part = line.split()
                ip = ipaddress.IPv6Address(int(part[0], 16))
                if ip.is_global:   # the whole /64, also when the address itself is a /128 from DHCPv6
                    nets.add(ipaddress.ip_network((ip, min(int(part[2], 16), 64)), strict=False))
    except (OSError, ValueError, IndexError):
        pass
    try:
        with open(routes, encoding="ascii") as f:
            for line in f:
                part = line.split()
                ip, size = ipaddress.IPv6Address(int(part[0], 16)), int(part[1], 16)
                # no gateway = on the link; very wide routes (a tunnel taking everything) are not a home network
                if not int(part[4], 16) and size >= 32 and ip.is_global:
                    nets.add(ipaddress.ip_network((ip, size), strict=False))
    except (OSError, ValueError, IndexError):
        pass
    return tuple(nets)


def local_networks():
    global _local_nets
    if _local_nets[0] <= time.time():
        _local_nets = (time.time() + 30, read_local_networks())
    return _local_nets[1]


def is_public_ip(text):
    ip = ipaddress.ip_address(text.split("%")[0])
    if ip.version == 6 and ip in ipaddress.ip_network("64:ff9b::/96"):   # NAT64: look at the IPv4 address inside
        ip = ipaddress.ip_address(int(ip) & 0xFFFFFFFF)
    ip = getattr(ip, "ipv4_mapped", None) or ip   # older Python versions misjudge some ::ffff:a.b.c.d addresses
    if ip.version == 6 and any(ip in net for net in local_networks()):
        return False
    return ip.is_global and not ip.is_multicast


async def public_addresses(host):
    """The addresses of a host, IPv4 first; empty when it is unknown or when any of them is not public."""
    try:
        infos = await asyncio.get_running_loop().getaddrinfo(host, None, type=socket.SOCK_STREAM)
        ips = list(dict.fromkeys(i[4][0] for i in infos))
        return sorted(ips, key=lambda ip: ":" in ip) if all(is_public_ip(ip) for ip in ips) else []
    except (OSError, ValueError):
        return []


async def host_allowed(host):
    """True for public hosts. Home Assistant is never allowed here: only its own sessions may reach it."""
    host = (host or "").lower().strip("[]").rstrip(".")
    if not host or host == HA_HOST:
        return False
    hit = _dns_cache.get(host)
    if hit and hit[1] > time.time():
        return hit[0]
    ok = bool(await public_addresses(host))
    _dns_cache[host] = (ok, time.time() + 60)
    if len(_dns_cache) > 2000:
        _dns_cache.clear()
    return ok


async def url_allowed(url, ha=False):
    """ha=True: a session opened by /ha-dashboard, which may also use exactly the origin of ha_url."""
    if host_of(url) == HA_HOST:
        return ha and origin_of(url) == HA_ORIGIN
    return await host_allowed(host_of(url))


async def check_url(url, ha=False):
    if not origin_of(url):
        raise ApiError(400, "url must be absolute http(s)")
    if not await url_allowed(url, ha):
        if is_ha_url(url):
            raise ApiError(403, "Home Assistant is only available through /ha-dashboard")
        raise ApiError(403, "target host is private or unresolvable")
    return url


async def page_allowed(page, ha=False):
    """Check where a page really is now (redirects, scripts). Empty and error pages hold nothing private."""
    return not page.url.startswith(("http:", "https:")) or await url_allowed(page.url, ha)


async def dial(ip, port):
    return await asyncio.open_connection(ip, port, limit=GuardProxy.LIMIT)


def sensitive_path(path):
    """True for the parts of Home Assistant that do things: /api and /auth, however they are spelled."""
    for _ in range(3):
        path = unquote(path)
    path = posixpath.normpath("/" + path.replace("\\", "/").lstrip("/")).lower()
    return path.lstrip("/").split("/")[0] in ("api", "auth")


def ticket_key(method, url):
    p = urlsplit(url)
    return method, (p.path or "/") + ("?" + p.query if p.query else "")


class GuardProxy:
    """Local HTTP proxy that all browser traffic goes through.

    Playwright's route handler does not see the later steps of a redirect or WebSockets. Here every connection is
    checked, and it goes to the address that was checked, so a changing DNS answer does not help either.
    One request per connection: a browser connection is never reused for another host.

    Redirects do not pass the route handler. So a plain-http request to /api or /auth of Home Assistant, or any request
    there other than GET, is forwarded only when the route handler announced it (allow), or when Home Assistant itself
    redirected an announced request. Inside an https tunnel this cannot be seen."""
    LIMIT = 256 * 1024
    HOP = (b"connection", b"keep-alive", b"proxy-connection", b"proxy-authorization")
    TICKET_S = 30

    def __init__(self, ha):
        self.ha = ha          # True only for the proxy used by /ha-dashboard sessions
        self.server = None
        self.tickets = {}     # (method, path?query) -> times until which one such request may pass

    def allow(self, method, url):
        now = time.time()
        if len(self.tickets) > 500:
            self.tickets = {k: v for k, v in self.tickets.items() if v[-1] > now}
        self.tickets.setdefault(ticket_key(method, url), []).append(now + self.TICKET_S)

    def redeem(self, method, url):
        key = ticket_key(method, url)
        left = [t for t in self.tickets.pop(key, []) if t > time.time()]
        if len(left) > 1:
            self.tickets[key] = left[1:]
        return bool(left)

    async def start(self):
        if self.server is None:
            self.server = await asyncio.start_server(self.handle, "127.0.0.1", 0, limit=self.LIMIT)

    def settings(self):
        # <-loopback>: Chromium must not go around the proxy for localhost and link-local addresses
        return {"server": "http://127.0.0.1:%d" % self.server.sockets[0].getsockname()[1], "bypass": "<-loopback>"}

    def close(self):
        if self.server:
            self.server.close()
            self.server = None

    async def connect(self, host, port, scheme=None):
        """Open the checked connection; None = refused."""
        host = host.lower().strip("[]").rstrip(".")
        if host == HA_HOST:
            if not self.ha or port != HA_PORT or (scheme and not HA_ORIGIN.startswith(scheme + ":")):
                return None
            ips = [HA_HOST]
        else:
            ips = await public_addresses(host) if host else []
        if not ips:
            return None
        for ip in ips[:4]:
            try:
                return await asyncio.wait_for(dial(ip, port), 5)
            except (OSError, asyncio.TimeoutError):
                pass
        raise OSError("no connection")

    async def head(self, reader):
        """First line and header lines, without Connection and proxy headers."""
        first, lines, size = await reader.readline(), [], 0
        while True:
            line = await reader.readline()
            size += len(line)
            if not line or size > self.LIMIT:
                raise ValueError("bad header")
            if not line.strip():
                return first.strip(), lines
            if line.split(b":")[0].strip().lower() not in self.HOP:
                lines.append(line.rstrip(b"\r\n"))

    @staticmethod
    async def pipe(reader, writer):
        while data := await reader.read(65536):
            writer.write(data)
            await writer.drain()

    async def answer(self, up, writer, sent=None):
        """Pass one response on, marked so that the browser does not use this connection again.

        sent = (method, url) of an announced Home Assistant request: a redirect of it may go on."""
        while True:
            first, lines = await self.head(up)
            status = first.split()[1] if first.startswith(b"HTTP/") else b""
            if len(status) != 3 or status == b"101":
                raise ValueError("bad response")
            if status[:1] != b"1":   # skip 100 and 103
                break
        if sent and status[:1] == b"3":
            for line in lines:
                name, _, value = line.partition(b":")
                if name.strip().lower() == b"location":
                    url = urljoin(sent[1], value.strip().decode("latin-1"))
                    if origin_of(url) == HA_ORIGIN:
                        self.allow(sent[0] if status in (b"307", b"308") else "GET", url)
        writer.write(b"\r\n".join([first, b"Connection: close"] + lines + [b"", b""]))
        await self.pipe(up, writer)

    async def handle(self, reader, writer):
        up = None
        sent, refused = None, False
        try:
            first, lines = await asyncio.wait_for(self.head(reader), 30)
            method, target, _ = first.decode("ascii").split(" ")
            if method == "CONNECT":
                host, _, port = target.rpartition(":")
                conn = await self.connect(host, int(port))
            else:
                p = urlsplit(target)
                if p.scheme != "http" or not p.hostname:
                    raise ValueError("bad target")
                if self.ha and p.hostname.lower().rstrip(".") == HA_HOST:
                    if self.redeem(method, target):
                        sent = (method, target)
                    else:
                        refused = method not in ("GET", "HEAD") or sensitive_path(p.path)
                if refused:
                    log.info("refused a redirected or unannounced request to Home Assistant: %s", p.path[:80])
                conn = None if refused else await self.connect(p.hostname, p.port or 80, "http")
            if conn is None:
                if not refused:
                    log.info("blocked a browser connection to a private address")
                writer.write(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 7\r\nConnection: close\r\n\r\nblocked")
                return
            up_reader, up = conn
            if method == "CONNECT":
                writer.write(b"HTTP/1.1 200 OK\r\n\r\n")
                jobs = [self.pipe(reader, up), self.pipe(up_reader, writer)]
            else:
                heads = {k.strip().lower(): v.strip() for k, _, v in (x.partition(b":") for x in lines)}
                if b"transfer-encoding" in heads:
                    raise ValueError("chunked request")
                path = (p.path or "/") + ("?" + p.query if "?" in target else "")
                up.write(b"\r\n".join([("%s %s HTTP/1.1" % (method, path)).encode(), b"Connection: close"] + lines + [b"", b""]))
                todo = int(heads.get(b"content-length", b"0"))
                while todo > 0:
                    data = await reader.read(min(todo, 65536))
                    if not data:
                        return
                    todo -= len(data)
                    up.write(data)
                    await up.drain()
                jobs = [reader.read(1), self.answer(up_reader, writer, sent)]   # read(1): the browser gave up
            tasks = [asyncio.ensure_future(j) for j in jobs]
            try:
                await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            finally:
                for t in tasks:
                    t.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
        except (OSError, ValueError, EOFError, asyncio.TimeoutError):
            pass   # the browser sees a closed connection
        finally:
            for w in (up, writer):
                if w:
                    w.close()


# ---------------------------------------------------------------- HA auth
# HA login for the dashboard: (a) a long-lived token typed by the owner (ha_long_lived_token), or
# (b) HA auth provider trusted_networks on loopback (no token): the browser reaches HA at ha_url (127.0.0.1) and is logged in by HA.
HA_TRUSTED = bool(OPT.get("ha_trusted_login", True))


def ha_browser_bearer():
    """Token injected into the HA page. Only a real long-lived token logs a browser in; the Supervisor token does not."""
    return HA_TOKEN


def ha_init_script():
    """Seed the HA frontend login state (only runs on the HA origin)."""
    tok = ha_browser_bearer()
    if not tok:
        return None
    entry = {
        "access_token": tok, "token_type": "Bearer", "expires_in": 315360000,
        "hassUrl": HA_ORIGIN, "clientId": HA_ORIGIN + "/",
        "expires": int(time.time() * 1000) + 315360000 * 1000, "refresh_token": "static",
    }
    return ("if (location.origin === %s) { try { localStorage.setItem('hassTokens', %s); } catch (e) {} }"
            % (json.dumps(HA_ORIGIN), json.dumps(json.dumps(entry))))


async def check_ha_ready():
    try:
        async with httpx.AsyncClient(timeout=5) as c:
            if HA_TOKEN:
                r = await c.get(HA_URL + "/api/", headers={"Authorization": "Bearer " + HA_TOKEN})
            elif HA_TRUSTED:
                r = await c.get(HA_URL + "/auth/providers")  # HA answers if it is up; the login itself is checked on use
            else:
                return False
            return r.status_code == 200
    except Exception:
        return False


# ---------------------------------------------------------------- kept cookies
# The answer a person gave in a live stream (robot check passed, consent chosen) is reused by later pages.
# Exact names only, memory only, never values in the log, never from a Home Assistant session.
KEEP_COOKIES = frozenset(("GOOGLE_ABUSE_EXEMPTION", "SOCS", "CONSENT"))
KEEP_MAX = 30
_kept = {}   # (name, domain, path) -> cookie


def is_ha_url(url):
    return bool(HA_HOST) and host_of(url) == HA_HOST


def own_authorize(query):
    """True for the login page as the HA frontend itself asks for it: the login code goes back to Home Assistant."""
    q = parse_qs(query, keep_blank_values=True)
    for name in ("client_id", "redirect_uri"):
        values = q.get(name) or []
        # compared as text: the browser and urlparse do not read every odd address the same way
        if len(values) != 1 or not values[0].startswith(HA_ORIGIN + "/") or "\\" in values[0]:
            return False
    return True


def ha_request(req, first, boot=None):
    """A request to the HA origin inside a dashboard session: "login" (add the token), "plain" or "" (refuse).

    The dashboard can link to or embed other sites. Their pages may lead back to HA, but may not call it.
    For a navigation, req.frame is the frame that is being navigated, not the one that asks for it, so it never earns
    the token or a non-GET request. boot: the frame of the first load, until another navigation."""
    nav = req.is_navigation_request()
    try:
        frame = req.frame
    except Exception:
        frame = None      # a new window that has no frame yet
    if first and nav:
        return "login"
    sender = req.headers.get("origin")   # set by the browser: who sends this
    top = frame is None or not frame.parent_frame
    if nav:
        if req.method != "GET":
            return "plain" if top and sender == HA_ORIGIN else ""
        u = urlsplit(req.url)
        if u.path == "/auth/authorize":
            return "plain" if top and own_authorize(u.query) else ""
        if top:
            return "" if sensitive_path(u.path) else "plain"
        # a frame inside the dashboard (add-on panels live under /api): every page around it must be HA
        f = frame.parent_frame
        while f.parent_frame and (f.url or "about:").startswith("about:"):
            f = f.parent_frame
        inside = origin_of(f.url) == HA_ORIGIN and (
            (frame.url or "about:").startswith("about:") or origin_of(frame.url) == HA_ORIGIN)
        return "plain" if inside and not u.path.startswith("/auth/") else ""
    src = frame
    while src is not None and (src.url or "about:").startswith("about:") and src.parent_frame:
        src = src.parent_frame   # an empty frame belongs to the page around it
    if src is None:
        return ""
    # The first files of the first page can be asked for before the frame reports its address.
    own = origin_of(src.url) == HA_ORIGIN or (src is boot and src.url in ("", "about:blank"))
    if not own or (req.method not in ("GET", "HEAD") and sender not in (None, HA_ORIGIN)):
        return ""
    return "login"


async def answer_cookies(ctx):
    """The cookies in KEEP_COOKIES that this context holds now, as {(name, domain, path): cookie}."""
    out = {}
    for c in await asyncio.wait_for(ctx.cookies(), 3):
        name, value, domain = c.get("name"), c.get("value") or "", c.get("domain") or ""
        if name not in KEEP_COOKIES or not value or not domain or c.get("partitionKey"):
            continue
        if domain.lstrip(".").lower() == HA_HOST:
            continue
        # "not answered yet" markers that Google sets by itself
        if (name == "CONSENT" and value.startswith("PENDING")) or (name == "SOCS" and value.startswith("CAA")):
            continue
        out[(name, domain, c.get("path") or "/")] = {
            k: c[k] for k in ("name", "value", "domain", "path", "expires", "httpOnly", "secure", "sameSite") if k in c}
    return out


async def add_kept_cookies(ctx):
    now = time.time()
    for key, c in list(_kept.items()):
        if 0 <= c.get("expires", -1) <= now:
            _kept.pop(key, None)
            continue
        try:
            await ctx.add_cookies([c])
        except Exception as e:
            log.warning("could not reuse cookie %s (%s)", key[0], type(e).__name__)  # no message: it can hold the value


# ---------------------------------------------------------------- browser
class Browser:
    def __init__(self):
        self.pw = None
        self.browser = None
        self.lock = asyncio.Lock()
        self.proxy, self.ha_proxy = GuardProxy(False), GuardProxy(True)

    async def get(self):
        async with self.lock:
            if self.browser is None or not self.browser.is_connected():
                if self.pw is None:
                    self.pw = await async_playwright().start()
                await self.proxy.start()
                await self.ha_proxy.start()
                self.browser = await self.pw.chromium.launch(
                    executable_path=os.environ.get("BROWSER_PATH") or None,   # the add-on drops root there
                    proxy=self.proxy.settings(),   # the strict proxy is the default for every context
                    env={k: v for k, v in os.environ.items() if "TOKEN" not in k},   # web pages need no secrets
                    args=["--no-sandbox", "--disable-dev-shm-usage", "--disable-gpu", "--mute-audio",
                          "--force-webrtc-ip-handling-policy=disable_non_proxied_udp"])
            return self.browser

    async def new_context(self, w, h, lite=False, zoom=1.0, ha=False):
        """ha=True only for /ha-dashboard: no other context can reach Home Assistant or gets its login."""
        b = await self.get()
        extra = {"proxy": self.ha_proxy.settings()} if ha else {}
        ctx = await b.new_context(
            viewport={"width": math.ceil(w / zoom), "height": math.ceil(h / zoom)}, color_scheme="light", reduced_motion="reduce",
            service_workers="block", accept_downloads=False, locale="en-US", device_scale_factor=zoom, **extra)
        ctx.set_default_timeout(NAV_TIMEOUT_MS)
        script = ha_init_script() if ha else None
        if script:
            await ctx.add_init_script(script)
        bearer = ha_browser_bearer() if ha else ""
        first = True
        boot = None

        async def guard(route):
            nonlocal first, boot
            req = route.request
            try:
                u = urlparse(req.url)
                if u.scheme in ("data", "blob", "about"):
                    return await route.continue_()
                if u.scheme not in ("http", "https"):
                    return await route.abort()
                was_first, first = first, False
                if not await url_allowed(req.url, ha):
                    return await route.abort()
                nav = req.is_navigation_request()
                if nav and not was_first:
                    boot = None
                if is_ha_url(req.url):
                    kind = ha_request(req, was_first, boot)
                    if nav and was_first:
                        boot = req.frame
                    if not kind:
                        log.info("refused a request to Home Assistant from another page: %s", u.path[:80])
                        return await route.abort()
                    self.ha_proxy.allow(req.method, req.url)
                    if kind == "login" and bearer:
                        headers = dict(req.headers)
                        headers["authorization"] = "Bearer " + bearer
                        return await route.continue_(headers=headers)
                if lite and req.resource_type in ("media", "font", "image"):
                    # lite mode only needs the DOM; images are fetched later via /img
                    return await route.abort()
                return await route.continue_()
            except Exception:
                try:
                    await route.abort()
                except Exception:
                    pass

        await ctx.route("**/*", guard)
        if not ha:
            await add_kept_cookies(ctx)
        return ctx

    async def close(self):
        try:
            if self.browser:
                await self.browser.close()
            if self.pw:
                await self.pw.stop()
        except Exception:
            pass
        self.proxy.close()
        self.ha_proxy.close()


async def close_context(ctx):
    """Closing can hang with a stuck page; nothing waits longer than this for it."""
    try:
        await asyncio.wait_for(ctx.close(), 10)
    except Exception:
        pass


BROWSER = Browser()
LITE_SEM = asyncio.Semaphore(LITE_CONCURRENCY)
IMG_SEM = asyncio.Semaphore(IMG_CONCURRENCY)
DITHER_SEM = asyncio.Semaphore(DITHER_CONCURRENCY)
OPEN_SEM = asyncio.Semaphore(OPEN_CONCURRENCY)

# ---------------------------------------------------------------- /lite
# Runs inside the page and returns {title, html, chars, forms, challenge}. Same file as the Android app's cleaner.js.
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "lite.js"), encoding="utf-8") as _f:
    LITE_JS = _f.read()

LITE_CSP = "default-src 'none'; img-src 'self'; style-src 'unsafe-inline'; sandbox"
LITE_CSS = ("body{background:#fff;color:#000;font-family:serif;font-size:100%;line-height:1.45;margin:0.5em}"
            "a{color:#000;text-decoration:underline}img{max-width:100%;height:auto}"
            "table{border-collapse:collapse}td,th{border:1px solid #000;padding:2px 4px}"
            "pre,code{font-family:monospace;white-space:pre-wrap}blockquote{border-left:3px solid #000;margin-left:0;padding-left:.6em}")


# The only markup /lite hands out: tag -> attributes, in the order lite.js writes them.
LITE_TAGS = {
    "h1": (), "h2": (), "h3": (), "h4": (), "h5": (), "h6": (), "p": (), "li": (),
    "a": ("href",), "img": ("src", "alt"),
    "form": ("method", "action", "aria-label"),
    "input": ("type", "name", "aria-label", "maxlength", "value", "checked"),
    "button": ("type", "name", "value"), "textarea": ("name", "aria-label"),
    "select": ("name", "aria-label"), "option": ("value", "selected"),
}
LITE_VOID = ("img", "input")
LITE_URLS = ("href", "src", "action")
LITE_INPUTS = frozenset(("hidden", "text", "search", "email", "url", "number", "tel", "date", "time", "month", "week",
                         "datetime-local", "checkbox", "radio"))


def escape_html(s):
    """The same escaping as in lite.js (the reader knows these four)."""
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace('"', "&quot;")


class LiteSanitizer(HTMLParser):
    """Writes the markup again from an allowlist. Everything else, comments included, is dropped."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.out = []
        self.skip = None    # inside <script> or <style>

    def handle_starttag(self, tag, attrs):
        if tag in ("script", "style"):
            self.skip = tag
        if self.skip or tag not in LITE_TAGS:
            return
        given = dict(reversed(attrs))   # like a browser: the first of repeated attributes counts
        kept = {}
        for name in LITE_TAGS[tag]:
            if name not in given:
                continue
            value = given[name] or ""
            if name in LITE_URLS and not re.match(r"https?://", value, re.I):
                continue
            kept[name] = value
        if (tag == "img" and "src" not in kept) or (tag == "form" and "action" not in kept):
            return
        if tag == "input" and kept.get("type") not in LITE_INPUTS:
            return
        if tag == "button":
            kept["type"] = "submit"
        if tag == "form" and kept.get("method") != "post":
            kept["method"] = "get"
        self.out.append("<%s%s>" % (tag, "".join(
            " " + n if n in ("checked", "selected") else ' %s="%s"' % (n, escape_html(kept[n]))
            for n in LITE_TAGS[tag] if n in kept)))

    def handle_endtag(self, tag):
        if self.skip:
            if tag == self.skip:
                self.skip = None
        elif tag in LITE_TAGS and tag not in LITE_VOID:
            self.out.append("</%s>" % tag)

    def handle_data(self, data):
        if not self.skip:
            self.out.append(escape_html(data))


def sanitize_lite(body):
    p = LiteSanitizer()
    try:
        p.feed(body)
        p.close()
    except Exception:
        raise ApiError(502, "could not render page")
    out = "".join(p.out)
    if len(out) > LITE_MAX_HTML:
        out = out[:LITE_MAX_HTML]
        out = out[:out.rfind(">") + 1]
    return out


async def run_cleaner(page):
    """Run lite.js in an isolated world: it sees the page's DOM, but none of the page's scripts can change what it
    calls or what it returns."""
    cdp = await page.context.new_cdp_session(page)
    try:
        frame = (await cdp.send("Page.getFrameTree"))["frameTree"]["frame"]["id"]
        world = await cdp.send("Page.createIsolatedWorld", {"frameId": frame, "worldName": "einkproxy"})
        res = await cdp.send("Runtime.evaluate", {"expression": "(%s\n)()" % LITE_JS,
                             "contextId": world["executionContextId"], "returnByValue": True})
        if "exceptionDetails" in res:
            raise RuntimeError("cleaner failed")
        return res["result"]["value"]
    finally:
        try:
            await asyncio.wait_for(cdp.detach(), 2)
        except Exception:
            pass


def rewrite_images(body, w):
    def repl(m):
        src = htmlmod.unescape(m.group(1))
        return '<img src="/img?u=%s&amp;w=%d&amp;t=%s"' % (quote(src, safe=""), w, quote(TOKEN if REQUIRE_TOKEN else "", safe=""))
    return re.sub(r'<img src="([^"]*)"', repl, body)


def well_formed(s):
    """Text from a page as valid Unicode: joins surrogate pairs and drops halves, which cannot be sent as UTF-8."""
    return str(s or "").encode("utf-16-le", "surrogatepass").decode("utf-16-le", "ignore")


class LiteJob:
    """One /lite page. The answer is ready before the browser context is closed."""
    def __init__(self, url, w):
        self.url, self.w = url, w
        self.deadline = time.monotonic() + LITE_TOTAL_S
        self.best = None      # best cleaner result so far
        self.host = ""
        self.error = None
        self.ctx = None       # set while the page is being loaded
        self.task = None
        self.ready = asyncio.Event()

    def left(self):
        return self.deadline - time.monotonic()

    def stop(self):
        """The reader is gone: free the slot now."""
        self.deadline = 0         # a job that still waits or starts gives up by itself
        if self.ctx:
            self.task.cancel()    # render() closes the context

    async def run(self):
        try:
            async with asyncio.timeout(LITE_HARD_S):
                await check_url(self.url)
                async with LITE_SEM:
                    if self.left() < 5:
                        raise ApiError(504, "proxy is busy")
                    await self.render()
        except ApiError as e:
            self.error = e
        except Exception:
            log.exception("lite failed")
            self.error = ApiError(502, "could not render page")
        finally:
            self.ready.set()

    async def render(self):
        ctx = self.ctx = await BROWSER.new_context(self.w, SCREEN_H, lite=True)
        try:
            if self.left() < 5:
                raise ApiError(504, "proxy is busy")
            page = await ctx.new_page()
            try:
                await page.goto(self.url, wait_until="domcontentloaded", timeout=max(1000, (self.left() - 7) * 1000))
            except Exception as e:
                if "Timeout" not in type(e).__name__:
                    raise ApiError(502, "page load failed")
                if page.url == "about:blank":
                    raise ApiError(504, "page took too long")   # the site never answered
            try:
                await page.wait_for_load_state("load", timeout=max(500, min(4000, (self.left() - 7) * 1000)))
            except Exception:
                pass
            await self.clean(page)
            if (self.best is None or self.best["chars"] < LITE_THIN_CHARS) and self.left() > 2.5:
                await asyncio.sleep(1)
                await self.clean(page)
            if self.best is None:
                raise self.error or ApiError(502, "could not render page")
            self.ready.set()
        finally:
            self.ctx = None
            await close_context(ctx)

    async def clean(self, page):
        """Run lite.js; a failed or worse run never replaces an earlier result."""
        try:
            r = await asyncio.wait_for(run_cleaner(page), max(0.5, min(10, self.left() - 0.5)))
            new = {"title": well_formed(r.get("title")), "html": well_formed(r.get("html")), "chars": int(r.get("chars") or 0),
                   "forms": int(r.get("forms") or 0), "challenge": bool(r.get("challenge"))}
        except Exception as e:
            log.warning("lite cleaner run failed (%s)", type(e).__name__)
            return
        if not await page_allowed(page):
            self.error = ApiError(403, "page leads to a private address")
            return
        if self.best and new["challenge"] and not new["chars"] and not new["forms"]:
            self.best["challenge"] = True   # a robot check without text appeared: keep the text, but report it
        elif better_lite(new, self.best):
            self.best, self.host = new, urlparse(page.url).hostname or ""


def better_lite(new, old):
    if old is None:
        return True
    if not new["chars"] and not new["forms"]:
        return False
    if new["challenge"] != old["challenge"]:
        return True   # a robot check appeared or went away: the later state is the real one
    return new["chars"] + (200 if new["forms"] else 0) > old["chars"] + (200 if old["forms"] else 0)


_tasks = set()


def spawn(coro):
    """Background task that asyncio may not garbage-collect."""
    t = asyncio.create_task(coro)
    _tasks.add(t)
    t.add_done_callback(_tasks.discard)
    return t


async def client_gone(request):
    """Returns when the reader has closed the connection."""
    try:
        while (await request.receive())["type"] != "http.disconnect":
            pass
    except Exception:
        await asyncio.Event().wait()   # cannot tell: let the page finish


async def render_lite(url, w, request):
    job = LiteJob(url, w)
    job.task = spawn(job.run())   # not cancelled at the deadline: a cancelled launch would leave Chromium pages behind
    ready, gone = asyncio.ensure_future(job.ready.wait()), asyncio.ensure_future(client_gone(request))
    try:
        await asyncio.wait({ready, gone}, timeout=LITE_TOTAL_S, return_when=asyncio.FIRST_COMPLETED)
        if gone.done() and not ready.done():
            job.stop()
    finally:
        ready.cancel()
        gone.cancel()
    res = job.best
    if res is None:
        raise job.error or ApiError(504, "page took too long")
    body = rewrite_images(await asyncio.to_thread(sanitize_lite, res["html"][:2 * LITE_MAX_HTML]), w)
    title = res["title"] or job.host
    doc = ('<!DOCTYPE html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width">'
           "<title>%s</title><style>%s</style></head><body>%s</body></html>"
           % (htmlmod.escape(title), LITE_CSS, body if body.strip() else "<p>(no readable content)</p>"))
    return doc, title, "chars=%d;forms=%d;challenge=%d" % (res["chars"], res["forms"], res["challenge"])


# ---------------------------------------------------------------- /img
def dither16(raw, max_w):
    im = Image.open(io.BytesIO(raw))
    if im.width > max_w:   # JPEG only: decode at 1/2, 1/4 or 1/8 size, never below the wanted width
        im.draft(None, (max_w, max(1, round(im.height * max_w / im.width))))
    if im.width * im.height > IMG_MAX_PIXELS:   # known from the header, before anything is decoded
        raise ApiError(413, "image too large")
    im.load()
    if im.mode in ("RGBA", "LA", "P"):
        im = im.convert("RGBA")
        bg = Image.new("RGBA", im.size, (255, 255, 255, 255))
        im = Image.alpha_composite(bg, im)
    im = im.convert("L")
    if im.width > max_w:
        im = im.resize((max_w, max(1, round(im.height * max_w / im.width))), Image.LANCZOS)
    pal = Image.new("P", (1, 1))
    pal.putpalette(PAL16)
    q = im.convert("RGB").quantize(palette=pal, dither=Image.Dither.FLOYDSTEINBERG)
    q = q.point([i if i < 16 else 0 for i in range(256)])  # padded palette entries are black
    q.putpalette(PAL16)
    out = io.BytesIO()
    q.save(out, "PNG", bits=4)
    return out.getvalue()


def prune_cache():
    try:
        files = [(e.stat().st_mtime, e.stat().st_size, e.path) for e in os.scandir(CACHE_DIR)]
        total = sum(f[1] for f in files)
        for _, size, path in sorted(files):
            if total <= IMG_CACHE_MAX_BYTES * 0.8:
                break
            os.remove(path)
            total -= size
    except OSError:
        pass


async def fetch_image(url):
    cur = url
    # Through the strict proxy: it connects to the address it has checked, so a changing DNS answer does not help.
    async with BROWSER.lock:
        await BROWSER.proxy.start()
    async with httpx.AsyncClient(timeout=15, follow_redirects=False, trust_env=False,
                                 proxy=BROWSER.proxy.settings()["server"], headers={"User-Agent": IMG_UA}) as c:
        for _ in range(4):
            await check_url(cur)
            async with c.stream("GET", cur) as r:
                if r.status_code in (301, 302, 303, 307, 308) and r.headers.get("location"):
                    cur = urljoin(cur, r.headers["location"])
                    continue
                if r.status_code != 200:
                    raise ApiError(502, "image upstream status %d" % r.status_code)
                buf = bytearray()
                async for chunk in r.aiter_bytes():
                    buf += chunk
                    if len(buf) > IMG_MAX_BYTES:
                        raise ApiError(413, "image too large")
                return bytes(buf)
    raise ApiError(502, "too many redirects")


_cache_writes = 0


async def get_img(u, w):
    global _cache_writes
    await check_url(u)
    os.makedirs(CACHE_DIR, exist_ok=True)
    path = os.path.join(CACHE_DIR, hashlib.sha1(("%s|%d" % (u, w)).encode()).hexdigest() + ".png")
    if os.path.exists(path):
        os.utime(path)
        with open(path, "rb") as f:
            return f.read()
    try:
        await asyncio.wait_for(IMG_SEM.acquire(), IMG_WAIT_S)
    except asyncio.TimeoutError:
        raise ApiError(503, "proxy is busy")
    try:
        try:
            raw = await asyncio.wait_for(fetch_image(u), IMG_TOTAL_S)
        except ApiError:
            raise
        except Exception as e:
            log.warning("image download failed (%s)", type(e).__name__)
            raise ApiError(502, "image download failed")
        try:
            async with DITHER_SEM:
                png = await asyncio.to_thread(dither16, raw, w)
        except ApiError:
            raise
        except Exception:
            raise ApiError(415, "unsupported or broken image")
    finally:
        IMG_SEM.release()
    with open(path, "wb") as f:
        f.write(png)
    _cache_writes += 1
    if _cache_writes % 100 == 0:
        await asyncio.to_thread(prune_cache)
    return png


# ---------------------------------------------------------------- streaming
STREAM_CSS = ("*,*::before,*::after{animation:none!important;transition:none!important;caret-color:#000!important;"
              "scroll-behavior:auto!important}"
              "html,body{background:#fff!important;color:#000!important}"
              ":root{--primary-text-color:#000;--secondary-text-color:#000;--primary-background-color:#fff;"
              "--secondary-background-color:#fff;--card-background-color:#fff;--divider-color:#000;"
              "--primary-color:#000;--text-primary-color:#fff;--paper-card-background-color:#fff;"
              "--ha-card-box-shadow:none;--ha-card-border-color:#000;--ha-card-border-width:1px;--ha-card-border-radius:0}")
STREAM_INIT = ("document.addEventListener('DOMContentLoaded',()=>{const s=document.createElement('style');"
               "s.textContent=%s;(document.head||document.documentElement).appendChild(s);});" % json.dumps(STREAM_CSS))


class Session:
    def __init__(self, ctx, page, ip, ha=False, size=(SCREEN_W, SCREEN_H)):
        self.id = uuid.uuid4().hex[:16]
        self.ctx, self.first_page, self.ip = ctx, page, ip
        self.size = size             # frame size the reader asked for
        self.input_at = 0.0          # last tap or key
        self.shot_errors = 0         # screenshots that failed in a row
        self.last_used = time.time()
        self.frame = 0
        self.gray = None       # index image (mode L, values 0..15) of the latest frame
        self.luma = None       # full 8-bit luma of the latest frame (source for 1-bit fast frames)
        self.png = b""         # 16-level PNG
        self.png1 = b""        # 1-bit dithered PNG (built lazily)
        self.last_change = time.time()
        self.settled_frame = -1   # frame number last delivered as a 16-level frame
        self.hinted_frame = -1    # frame number for which X-Settle was already signalled
        self.dirty = (0, 0, SCREEN_W, SCREEN_H)
        self.lock = asyncio.Lock()   # held for screenshots and for closing
        self.closed = False
        self.ha = ha                 # Home Assistant was open here: never keep cookies
        self.acted = False           # a person tapped or typed
        self.seen = {}               # answer cookies from before the first tap

    @property
    def page(self):
        """What the reader sees and controls: the newest tab or popup that shows a web page."""
        for p in reversed(self.ctx.pages):
            if p.url.startswith(("http:", "https:")):
                return p
        return self.first_page

    def new_page_opened(self, page):
        """A tab that nobody asked for (no tap or key just before) is closed; so are old ones beyond a few."""
        unwanted = [page] if time.time() - self.input_at > POPUP_AFTER_INPUT_S else self.ctx.pages[1:-POPUPS_MAX]
        for p in unwanted:
            spawn(close_page(p))


SESSIONS = {}


async def close_page(page):
    try:
        await asyncio.wait_for(page.close(), 10)
    except Exception:
        pass


async def before_input(s):
    """Remember the cookies that were there before a person did anything; only later changes are answers."""
    if s.acted or s.ha:
        return
    try:
        s.seen = await answer_cookies(s.ctx)
        s.acted = True
    except Exception as e:
        log.warning("cookie check failed (%s)", type(e).__name__)


async def keep_answer(s):
    """Store the consent / robot check cookies that changed after a person's input."""
    if any(is_ha_url(p.url) for p in s.ctx.pages):
        s.ha = True
    if s.ha or not s.acted:
        return
    try:
        now = await answer_cookies(s.ctx)
    except Exception as e:
        log.warning("cookie check failed (%s)", type(e).__name__)
        return
    for key, c in now.items():
        if s.seen.get(key, {}).get("value") != c["value"]:
            _kept.pop(key, None)
            _kept[key] = c
            log.info("kept cookie %s for %s", key[0], key[1])
    s.seen.update(now)
    while len(_kept) > KEEP_MAX:
        _kept.pop(next(iter(_kept)))


async def close_session(s):
    SESSIONS.pop(s.id, None)     # first: no new request can find it
    async with s.lock:           # then wait for a running screenshot
        if s.closed:
            return
        s.closed = True
        try:
            await keep_answer(s)
        except Exception:
            pass
        await close_context(s.ctx)


async def drop_session(s):
    """Close a session without waiting long: it is gone from SESSIONS at once, the rest runs in the background."""
    await asyncio.wait({spawn(close_session(s))}, timeout=1)


async def evict_sessions(limit, but=None):
    while len(SESSIONS) > limit:
        await drop_session(min((x for x in SESSIONS.values() if x is not but), key=lambda x: x.last_used))


def quantize_frame(png_bytes, prev, size):
    im = Image.open(io.BytesIO(png_bytes)).convert("L")
    if im.size != size:   # a fractional zoom does not divide the frame; the reader takes only the size it asked for
        frame = Image.new("L", size, 255)
        frame.paste(im)
        im = frame
    idx = im.point(LEVELS)
    bbox = None if prev is None or prev.size != idx.size else ImageChops.difference(prev, idx).getbbox()
    changed = prev is None or prev.size != idx.size or bbox is not None
    out = None
    if changed:
        p = Image.frombytes("P", idx.size, idx.tobytes())
        p.putpalette(PAL16)
        buf = io.BytesIO()
        p.save(buf, "PNG", bits=4)
        out = buf.getvalue()
    return im, idx, bbox, changed, out


def make_fast(luma):
    out = io.BytesIO()
    luma.convert("1").save(out, "PNG")   # Pillow's default 1-bit conversion is Floyd-Steinberg
    return out.getvalue()


async def refresh_frame(s, timeout=15):
    """Take a screenshot; bump the frame number if pixels changed. Returns True if changed."""
    async with s.lock:
        if s.closed:
            raise ApiError(404, "unknown or expired session")
        shot = await asyncio.wait_for(s.page.screenshot(type="png"), timeout)
        luma, idx, bbox, changed, out = await asyncio.to_thread(quantize_frame, shot, s.gray, s.size)
        s.shot_errors = 0
        if not changed:
            return False
        first = s.gray is None
        s.gray, s.png, s.luma, s.png1 = idx, out, luma, b""
        s.last_change = time.time()
        s.frame += 1
        s.dirty = (0, 0, idx.width, idx.height) if first or bbox is None else (
            bbox[0], bbox[1], bbox[2] - bbox[0], bbox[3] - bbox[1])
        return True


async def try_refresh(s, timeout):
    """refresh_frame for an open session: one slow or failed screenshot keeps the last frame."""
    try:
        return await refresh_frame(s, timeout)
    except ApiError:
        raise
    except Exception as e:
        s.shot_errors += 1
        log.warning("screenshot failed (%s)", type(e).__name__)
        if s.shot_errors >= SHOT_ERRORS_MAX:
            raise ApiError(502, "page stopped answering")
        return False


async def open_session(url, w, h, ip, ha=False):
    """ha=True only from /ha-dashboard."""
    try:
        await asyncio.wait_for(OPEN_SEM.acquire(), OPEN_WAIT_S)
    except asyncio.TimeoutError:
        raise ApiError(503, "proxy is busy")
    try:
        return await _open_session(url, w, h, ip, ha)
    finally:
        OPEN_SEM.release()


async def _open_session(url, w, h, ip, ha):
    await check_url(url, ha)
    w, h = max(200, min(w, 1400)), max(200, min(h, 2400))
    await evict_sessions(MAX_SESSIONS - 1)   # free the memory first
    ctx = await BROWSER.new_context(w, h, zoom=STREAM_ZOOM, ha=ha)
    s = None
    try:
        await ctx.add_init_script(STREAM_INIT)
        page = await ctx.new_page()
        try:
            await page.goto(url, wait_until="domcontentloaded", timeout=STREAM_NAV_MS)
        except Exception as e:
            if "Timeout" not in type(e).__name__:
                raise ApiError(502, "page load failed")
            if page.url == "about:blank":
                raise ApiError(504, "page took too long")   # the site never answered
        try:
            # Chromium does not run scripts while a navigation is stuck, and add_style_tag has no time limit of its own
            await asyncio.wait_for(page.add_style_tag(content=STREAM_CSS), 3)
            await page.wait_for_load_state("load", timeout=4000)
        except Exception:
            pass
        if not await page_allowed(page, ha):
            raise ApiError(403, "page leads to a private address")
        await asyncio.sleep(0.5)
        for extra in ctx.pages[1:]:   # tabs the page opened by itself while loading
            await close_page(extra)
        new = Session(ctx, page, ip, ha, (w, h))
        ctx.on("page", new.new_page_opened)
        await refresh_frame(new)
        s = new
    except ApiError:
        raise
    except Exception:
        log.exception("open_session failed")
        raise ApiError(502, "could not open page")
    finally:
        if s is None:
            spawn(close_context(ctx))
    SESSIONS[s.id] = s
    await evict_sessions(MAX_SESSIONS, but=s)   # other opens may have finished in the meantime
    return s


def get_session(sid, request):
    s = SESSIONS.get(sid or "")
    if not s:
        raise ApiError(404, "unknown or expired session")
    if s.ha and TOKEN and not request.state.token_ok:
        raise ApiError(401, "missing or wrong token")
    s.last_used = time.time()
    return s


async def janitor():
    while True:
        await asyncio.sleep(30)
        now = time.time()
        for s in list(SESSIONS.values()):
            if now - s.last_used > SESSION_IDLE_S:
                await drop_session(s)
        try:
            await refresh_mdns()
        except Exception as e:
            log.warning("mDNS refresh failed (%s)", type(e).__name__)


# ---------------------------------------------------------------- mDNS
_zc = {"azc": None, "info": None}


def local_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


def mdns_info(ready):
    from zeroconf import ServiceInfo
    return ServiceInfo(
        "_einkproxy._tcp.local.", "HA E-Ink Proxy._einkproxy._tcp.local.",
        addresses=[socket.inet_aton(local_ip())], port=PORT,
        properties={"type": "ha", "ha_ready": "1" if ready else "0", "v": "1", "path": "/"},
        server="ha-eink-proxy.local.")


async def start_mdns(ready):
    try:
        from zeroconf.asyncio import AsyncZeroconf
        _zc["azc"] = AsyncZeroconf()
        info = mdns_info(ready)
        await _zc["azc"].async_register_service(info)
        _zc["info"] = info   # set only when registered: otherwise refresh_mdns tries again
        log.info("mDNS: advertising _einkproxy._tcp on port %d", PORT)
    except Exception:
        log.exception("mDNS registration failed (continuing without)")


async def stop_mdns():
    azc, _zc["azc"], _zc["info"] = _zc["azc"], None, None
    if azc:
        try:
            await azc.async_unregister_all_services()
            await azc.async_close()
        except Exception:
            pass


async def refresh_mdns():
    """Keep the announcement true: a new DHCP address, a network that came up late, Home Assistant up or down."""
    ip = local_ip()   # 127.x = no network now: nothing better to announce
    if not ip.startswith("127.") and (_zc["info"] is None or _zc["info"].addresses != [socket.inet_aton(ip)]):
        await stop_mdns()      # its sockets belong to the old interfaces
        await start_mdns(ha_state["ready"])
    if time.time() - ha_state["checked"] > HA_RECHECK_S:   # /info checks more often; a bad token is not retried fast
        await ha_ready_cached()


async def update_mdns(ready):
    if _zc["azc"] and _zc["info"]:
        try:
            info = mdns_info(ready)
            await _zc["azc"].async_update_service(info)
            _zc["info"] = info
        except Exception:
            pass


# ---------------------------------------------------------------- app
ha_state = {"ready": False, "checked": 0.0}


async def ha_ready_cached():
    if time.time() - ha_state["checked"] > 30:
        ha_state["checked"] = time.time()
        ready = await check_ha_ready()
        if ready != ha_state["ready"]:
            ha_state["ready"] = ready
            await update_mdns(ready)
    return ha_state["ready"]


@asynccontextmanager
async def lifespan(app):
    ha_state["ready"] = await check_ha_ready()
    ha_state["checked"] = time.time()
    if not ha_state["ready"]:
        log.warning("Home Assistant does not answer at ha_url: check the option (its standard port is 8123)")
    await start_mdns(ha_state["ready"])
    task = asyncio.create_task(janitor())
    yield
    task.cancel()
    for s in list(SESSIONS.values()):
        await close_session(s)
    await stop_mdns()
    await BROWSER.close()


app = FastAPI(lifespan=lifespan, docs_url=None, redoc_url=None, openapi_url=None)
_hits = {}


OWN_NAMES = frozenset(n for n in (
    "localhost", "homeassistant", HA_HOST, socket.gethostname().lower().rstrip("."),
    socket.gethostname().lower().split(".")[0]) if n)


def host_header_ok(value):
    """A request is for us only under a name that a foreign web page cannot point here (DNS rebinding)."""
    m = re.fullmatch(r"(\[[^\]]+\]|[^\[\]:/@]+)(:\d{1,5})?", value or "")
    if not m:
        return False
    host = m.group(1).lower().rstrip(".")
    if host in OWN_NAMES or host.endswith(".local"):
        return True
    try:
        ipaddress.ip_address(host.strip("[]").split("%")[0])
        return True
    except ValueError:
        return False


def request_refusal(method, scheme, headers):
    """(status, message) for a request that may come from a foreign web page or is too large, else None."""
    host = headers.get("host") or ""
    if not host_header_ok(host):
        return 403, "unknown host name: use the IP address or the .local name"
    origin = headers.get("origin")
    if origin is not None and origin.lower() != ("%s://%s" % (scheme, host)).lower():
        return 403, "cross-origin request"
    if method == "POST":
        if (headers.get("content-type") or "").split(";")[0].strip().lower() != "application/json":
            return 415, "content type must be application/json"
        size = headers.get("content-length") or "0"
        if not size.isdigit() or int(size) > BODY_MAX_BYTES:
            return 413, "request body too large"
    return None


def err(status, msg):
    return JSONResponse({"error": msg}, status_code=status)


@app.exception_handler(ApiError)
async def _api_error(_, e):
    return err(e.status, e.msg)


@app.exception_handler(RequestValidationError)
async def _bad_request(_, e):
    return err(400, "invalid request parameters")


@app.exception_handler(Exception)
async def _unhandled(_, e):
    log.exception("unhandled error")
    return err(500, "internal error")


@app.middleware("http")
async def guard_requests(request: Request, call_next):
    ip = request.client.host if request.client else "?"
    now = time.time()
    q = _hits.setdefault(ip, deque())
    while q and q[0] < now - RATE_WINDOW_S:
        q.popleft()
    if len(q) >= RATE_LIMIT:
        return err(429, "rate limit exceeded")
    q.append(now)
    if len(_hits) > 500:
        for k in [k for k, v in _hits.items() if not v or v[-1] < now - RATE_WINDOW_S]:
            _hits.pop(k, None)
    refusal = request_refusal(request.method, request.scope.get("scheme", "http"), request.headers)
    if refusal:
        return err(*refusal)
    path = request.scope["path"]   # not request.url.path, which is built with the Host header
    request.state.token_ok = False
    if path != "/info":
        given = request.headers.get("x-token") or request.query_params.get("t") or ""
        token_ok = bool(TOKEN) and hmac.compare_digest(given.encode(), TOKEN.encode())
        request.state.token_ok = token_ok
        if path == "/ha-dashboard":
            if TOKEN and not token_ok:
                return err(401, "missing or wrong token")
            # home network mode (no token): the owner chose to allow the dashboard for the whole LAN
        elif (REQUIRE_TOKEN or (TOKEN and given)) and not token_ok:
            # token required, or a (wrong) token was sent: a wrong one is an error, not ignored
            return err(401, "missing or wrong token")
    try:
        return await asyncio.wait_for(call_next(request), 90)
    except asyncio.TimeoutError:
        return err(504, "request timed out")


@app.get("/info")
async def info():
    return {"name": "HA E-Ink Proxy", "type": "ha", "version": VERSION,
            "ha_ready": await ha_ready_cached(), "modes": ["lite", "stream"],
            # "auth" makes the reader ask for the code while pairing; it has no other way to get one for the dashboard
            "auth": bool(TOKEN), "dashboard_auth": bool(TOKEN),
            "w": SCREEN_W, "h": SCREEN_H}


@app.get("/lite")
async def lite(request: Request, url: str, w: int = 660):
    w = max(200, min(w, 1400))
    doc, title, stats = await render_lite(url, w, request)
    return Response(doc, media_type="text/html; charset=utf-8", headers={
        "X-Title": quote(title[:200]), "X-Lite": stats, "Referrer-Policy": "no-referrer",
        "Content-Security-Policy": LITE_CSP})


@app.get("/img")
async def img(u: str, w: int = 660):
    png = await get_img(u, max(16, min(w, 1400)))
    return Response(png, media_type="image/png", headers={"Cache-Control": "max-age=86400"})


@app.post("/stream/open")
async def stream_open(request: Request):
    body = await _json(request)
    try:
        w, h = int(body.get("w") or SCREEN_W), int(body.get("h") or SCREEN_H)
    except (TypeError, ValueError, OverflowError):
        raise ApiError(400, "bad numeric value")
    s = await open_session(str(body.get("url") or ""), w, h, request.client.host if request.client else "?")
    return {"session": s.id}


@app.post("/stream/close")
async def stream_close(request: Request):
    body = await _json(request)
    s = SESSIONS.get(str(body.get("session") or ""))
    if s:
        # the session is gone at once; do not keep the reader waiting for a slow screenshot
        await drop_session(s)
    return {"closed": bool(s)}


@app.get("/ha-dashboard")
async def ha_dashboard(request: Request, h: int = SCREEN_H):  # h: the reader's bar takes some rows
    if not ha_browser_bearer() and not HA_TRUSTED:
        raise ApiError(503, "no Home Assistant login configured (token or trusted_networks)")
    path = HA_DASH_PATH if HA_DASH_PATH.startswith("/") else "/" + HA_DASH_PATH
    s = await open_session(HA_URL + path, SCREEN_W, h, request.client.host if request.client else "?", ha=True)
    return {"session": s.id}


@app.get("/stream/frame")
async def stream_frame(request: Request, session: str, since: int = -1, mode: str = "fast"):
    if mode not in ("fast", "settle"):
        raise ApiError(400, "mode must be fast or settle")
    s = get_session(session, request)
    if not s.png:
        await refresh_frame(s)
    elif since == s.frame:
        await try_refresh(s, FRAME_SHOT_S)   # device is current; look for live page changes
    await keep_answer(s)
    idle = time.time() - s.last_change >= SETTLE_IDLE_S
    hdr = {"X-Frame": str(s.frame), "Cache-Control": "no-store"}
    if since == s.frame and s.png:
        # unchanged: only answer if the device still owes us a settle refresh
        if mode == "settle" and s.settled_frame != s.frame:
            pass
        elif mode == "fast" and idle and s.hinted_frame != s.frame and s.settled_frame != s.frame:
            s.hinted_frame = s.frame
            hdr["X-Settle"] = "1"
            hdr["X-Dirty"] = "0,0,0,0"
            return Response(await _fast_png(s), media_type="image/png", headers=hdr)
        else:
            return Response(status_code=304)
    w, h = s.gray.size
    dirty = s.dirty if since == s.frame - 1 else (0, 0, w, h)
    hdr["X-Dirty"] = "%d,%d,%d,%d" % dirty
    if mode == "settle":
        s.settled_frame = s.frame
        return Response(s.png, media_type="image/png", headers=hdr)
    if idle and s.settled_frame != s.frame:
        s.hinted_frame = s.frame
        hdr["X-Settle"] = "1"
    return Response(await _fast_png(s), media_type="image/png", headers=hdr)


async def _fast_png(s):
    if not s.png1:
        s.png1 = await asyncio.to_thread(make_fast, s.luma)
    return s.png1


async def _json(request):
    raw = bytearray()
    async for chunk in request.stream():   # a body without Content-Length is limited here
        raw += chunk
        if len(raw) > BODY_MAX_BYTES:
            raise ApiError(413, "request body too large")
    try:
        data = json.loads(bytes(raw))
    except Exception:
        raise ApiError(400, "body must be JSON")
    if not isinstance(data, dict):
        raise ApiError(400, "body must be a JSON object")
    return data


@app.post("/input")
async def stream_input(request: Request):
    body = await _json(request)
    s = get_session(str(body.get("session") or ""), request)
    kind = body.get("type")
    page = s.page
    before = s.frame
    if kind in ("tap", "text", "key"):
        await before_input(s)
    if kind in ("tap", "key"):
        s.input_at = time.time()
    try:
        if kind == "tap":
            await page.mouse.click(float(body.get("x", 0)) / STREAM_ZOOM, float(body.get("y", 0)) / STREAM_ZOOM)
        elif kind == "scroll":
            await page.mouse.move(float(body.get("x", SCREEN_W / 2)) / STREAM_ZOOM, float(body.get("y", SCREEN_H / 2)) / STREAM_ZOOM)
            await page.mouse.wheel(0, max(-5000.0, min(5000.0, float(body.get("dy", 0)))) / STREAM_ZOOM)
        elif kind == "text":
            await page.keyboard.type(str(body.get("text", ""))[:500])
        elif kind == "key":
            key = str(body.get("key", ""))
            if not re.fullmatch(r"[A-Za-z0-9+_]{1,30}", key):
                raise ApiError(400, "bad key name")
            await page.keyboard.press(key)
        else:
            raise ApiError(400, "type must be tap, scroll, text or key")
    except ApiError:
        raise
    except (TypeError, ValueError):
        raise ApiError(400, "bad numeric value")
    except Exception:
        if s.closed:
            raise ApiError(404, "unknown or expired session")
        raise ApiError(502, "input failed")
    await asyncio.sleep(0.4)
    await try_refresh(s, INPUT_SHOT_S)   # the input is done: a failed screenshot must not report it as failed
    await keep_answer(s)
    return {"changed": s.frame != before}
