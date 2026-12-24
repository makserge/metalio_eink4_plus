package com.einkproxy

import android.content.Context
import fi.iki.elonen.NanoHTTPD
import org.json.JSONArray
import org.json.JSONObject
import java.io.ByteArrayInputStream
import java.security.MessageDigest
import java.util.concurrent.ConcurrentHashMap

private const val MAX_BODY = 64 * 1024  // the largest real body is typed text
private const val MAX_CONNECTIONS = 24

private class TooLargeException : Exception()

class ProxyServer(private val ctx: Context, port: Int) : NanoHTTPD(port) {

    /** NanoHTTPD starts a thread for every connection without a limit. */
    private class Limited(private val max: Int) : AsyncRunner {
        private val running = ConcurrentHashMap.newKeySet<ClientHandler>()
        override fun exec(h: ClientHandler) {
            if (running.size >= max) { h.close(); return }
            running.add(h)
            Thread(h, "http").apply { isDaemon = true }.start()
        }
        override fun closed(h: ClientHandler) { running.remove(h) }
        override fun closeAll() { running.toList().forEach { it.close() } }
    }

    init { setAsyncRunner(Limited(MAX_CONNECTIONS)) }

    private class St(val code: Int, val text: String) : Response.IStatus {
        override fun getRequestStatus() = code
        override fun getDescription() = "$code $text"
    }

    private fun json(code: Int, o: JSONObject): Response =
        newFixedLengthResponse(St(code, "R"), "application/json", o.toString()).also {
            it.addHeader("Cache-Control", "no-store")
        }

    private fun err(code: Int, msg: String) = json(code, JSONObject().put("error", msg))

    private fun tokenOk(s: IHTTPSession): Boolean {
        val given = s.headers["x-token"] ?: s.parms["t"] ?: return false
        return MessageDigest.isEqual(given.toByteArray(), Prefs.token.toByteArray())
    }

    private fun hasToken(s: IHTTPSession) = !(s.headers["x-token"] ?: s.parms["t"]).isNullOrEmpty()

    private fun authorized(s: IHTTPSession, path: String): Boolean {
        if (Prefs.requireToken || hasToken(s)) return tokenOk(s)
        return true
    }

    override fun serve(session: IHTTPSession): Response {
        val r = route(session)
        // A refused POST body is still in the socket and would be read as the next request.
        if (session.method != Method.GET && r.status.requestStatus >= 400) r.closeConnection(true)
        return r
    }

    private fun route(session: IHTTPSession): Response {
        return try {
            val path = session.uri
            val host = session.headers["host"]
            if (host == null || !LocalAccess.hostAllowed(host)) return err(403, "host not allowed")
            if (!LocalAccess.originAllowed(session.headers["origin"], host)) return err(403, "origin not allowed")
            if (session.method == Method.GET && path == "/info") return info()
            if (!authorized(session, path)) return err(401, "unauthorized")
            when {
                session.method == Method.GET && path == "/lite" -> lite(session)
                session.method == Method.GET && path == "/img" -> img(session)
                session.method == Method.POST && path == "/stream/open" -> streamOpen(session)
                session.method == Method.POST && path == "/stream/close" -> streamClose(session)
                session.method == Method.GET && path == "/stream/frame" -> streamFrame(session)
                session.method == Method.POST && path == "/input" -> input(session)
                else -> err(404, "not found")
            }
        } catch (e: GuardException) {
            err(403, e.message ?: "blocked")
        } catch (e: SessionClosedException) {
            err(404, "unknown session")
        } catch (e: SlowException) {
            err(504, e.message ?: "too slow")
        } catch (e: NoProxyException) {
            err(503, e.message ?: "WebView too old")
        } catch (e: TooLargeException) {
            err(413, "body too large")
        } catch (e: java.util.concurrent.TimeoutException) {
            err(504, "phone is busy")
        } catch (e: IllegalArgumentException) {
            err(400, e.message ?: "bad request")
        } catch (e: java.io.IOException) {
            err(502, if (e.message?.startsWith("cannot resolve") == true) "cannot resolve host" else "upstream error")
        } catch (e: Exception) {
            err(500, "internal error")
        }
    }

    private fun info(): Response = json(
        200, JSONObject()
            .put("name", "E-ink Proxy (Android)")
            .put("type", "android")
            .put("version", APP_VERSION)
            .put("ha_ready", false)
            .put("auth", Prefs.requireToken)
            .put("modes", JSONArray().put("lite").put("stream"))
            .put("w", VIEW_W).put("h", VIEW_H)
    )

    private fun lite(s: IHTTPSession): Response {
        val url = s.parms["url"] ?: throw IllegalArgumentException("missing url")
        val w = (s.parms["w"]?.toIntOrNull() ?: 660).coerceIn(200, 1200)
        val page = Lite.render(ctx, url, w, if (Prefs.requireToken) Prefs.token else "")
        val r = newFixedLengthResponse(St(200, "OK"), "text/html; charset=utf-8", page.html)
        // X-Title is percent-encoded UTF-8 (headers must be ASCII).
        r.addHeader("X-Title", LiteHtml.enc(page.title.take(200)))
        r.addHeader("X-Lite", "chars=${page.chars};forms=${page.forms};challenge=${if (page.challenge) 1 else 0}")
        r.addHeader("Cache-Control", "no-store")
        // The text comes from the visited page: a browser that shows it must not run anything or tell where it was.
        r.addHeader("Content-Security-Policy", "script-src 'none'; object-src 'none'; base-uri 'none'; sandbox")
        r.addHeader("Referrer-Policy", "no-referrer")
        r.addHeader("X-Content-Type-Options", "nosniff")
        return r
    }

    private fun img(s: IHTTPSession): Response {
        val u = s.parms["u"] ?: throw IllegalArgumentException("missing u")
        val w = (s.parms["w"]?.toIntOrNull() ?: 660).coerceIn(16, 1200)
        val bits = if (s.parms["bits"] == "4") 4 else 8
        val png = try {
            ImageProxy.fetch(ctx, u, w, bits)
        } catch (e: java.io.IOException) {
            return err(422, "cannot fetch or decode image")
        }
        return png(png)
    }

    private fun png(b: ByteArray) =
        newFixedLengthResponse(St(200, "OK"), "image/png", ByteArrayInputStream(b), b.size.toLong())

    private fun body(s: IHTTPSession): JSONObject {
        val files = HashMap<String, String>()
        // Checked before anything is read; NanoHTTPD takes the length from this header only when it is there.
        if (s.headers.containsKey("transfer-encoding")) throw IllegalArgumentException("bad body")
        val length = s.headers["content-length"]?.trim()?.toLongOrNull() ?: throw IllegalArgumentException("missing content-length")
        if (length < 0) throw IllegalArgumentException("bad body")
        if (length > MAX_BODY) throw TooLargeException()
        // NanoHTTPD reads a body without a charset as US-ASCII, which destroys umlauts. JSON is always UTF-8.
        val type = s.headers["content-type"].orEmpty()
        if (!type.contains("charset", ignoreCase = true)) s.headers["content-type"] = type.ifEmpty { "application/json" } + "; charset=utf-8"
        try { s.parseBody(files) } catch (e: Exception) { throw IllegalArgumentException("bad body") }
        return try { JSONObject(files["postData"] ?: "{}") } catch (e: Exception) {
            throw IllegalArgumentException("bad json")
        }
    }

    private fun streamOpen(s: IHTTPSession): Response {
        val o = body(s)
        val url = o.optString("url", "").ifEmpty { throw IllegalArgumentException("missing url") }
        val sess = Sessions.open(ctx, url, o.optInt("h", VIEW_H))
        return json(200, JSONObject().put("session", sess.id))
    }

    /** 200 also for an unknown id: the reader only wants the session to be gone. */
    private fun streamClose(s: IHTTPSession): Response =
        json(200, JSONObject().put("closed", Sessions.closeSoon(body(s).optString("session"))))

    private fun streamFrame(s: IHTTPSession): Response {
        Sessions.reap()
        val sess = Sessions.get(s.parms["session"]) ?: return err(404, "unknown session")
        val since = s.parms["since"]?.toIntOrNull() ?: 0
        val mode = if (s.parms["mode"] == "settle") "settle" else "fast"
        val bits = if (s.parms["bits"] == "4") 4 else 8
        val f = sess.frame(since, mode, bits)
        val data = f?.png
            ?: return newFixedLengthResponse(St(304, "Not Modified"), "text/plain", "").also {
                it.addHeader("X-Frame", since.toString())
                if (f?.settle == true) it.addHeader("X-Settle", "1")
            }
        val r = png(data)
        r.addHeader("X-Frame", f.frame.toString())
        r.addHeader("X-Dirty", f.dirty.joinToString(","))
        r.addHeader("X-Mode", mode)
        if (f.settle) r.addHeader("X-Settle", "1")
        r.addHeader("Cache-Control", "no-store")
        return r
    }

    private fun input(s: IHTTPSession): Response {
        val o = body(s)
        val sess = Sessions.get(o.optString("session")) ?: return err(404, "unknown session")
        val changed = sess.input(o)
        return json(200, JSONObject().put("changed", changed))
    }
}
