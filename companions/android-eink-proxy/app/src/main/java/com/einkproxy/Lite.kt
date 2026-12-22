package com.einkproxy

import android.content.Context
import org.json.JSONException
import org.json.JSONObject
import org.json.JSONTokener
import java.io.IOException
import java.util.concurrent.CompletableFuture
import java.util.concurrent.ExecutionException
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException
import java.util.concurrent.locks.ReentrantLock

/** No answer in time; the client gets 504. */
class SlowException(msg: String) : Exception(msg)

/**
 * "Lite" mode: load in an off-screen WebView, run assets/cleaner.js, return simple HTML.
 * cleaner.js must stay byte-identical to lite.js of the Home Assistant add-on.
 *
 * Every request gets a new WebView, so no earlier page or late callback can be mistaken for the new page. A page
 * counts as loaded only when its own document says so, never because of a WebView callback.
 */
object Lite {
    private const val TOTAL_MS = 23_000L  // like the add-on; the reader gives up at 30 s
    private const val THIN_CHARS = 200    // less text than this: the page may still be building itself

    private val lock = ReentrantLock(true)  // one page at a time
    @Volatile private var epoch = 0         // changes when the proxy stops: older requests end
    @Volatile private var current: Browser? = null
    @Volatile private var cleaner: String? = null

    private fun cleanerJs(ctx: Context): String =
        cleaner ?: ctx.assets.open("cleaner.js").bufferedReader().use { it.readText() }.also { cleaner = it }

    private fun now() = System.nanoTime() / 1_000_000

    /**
     * Throws GuardException / IOException / SlowException. The token only goes into the image addresses built here in
     * Kotlin; it must never be part of the script, because the script runs inside the visited page.
     */
    fun render(ctx: Context, url: String, w: Int, token: String): LiteResult {
        val job = Job(ctx, now() + TOTAL_MS, epoch)
        val done = CompletableFuture<LiteResult>()
        // Own thread: a name lookup or a stuck main thread cannot keep the reader waiting past the limit.
        Thread({
            try { done.complete(job.run(url, w, token)) } catch (t: Throwable) { done.completeExceptionally(t) }
        }, "lite").start()
        try {
            return done.get(TOTAL_MS + 500, TimeUnit.MILLISECONDS)
        } catch (e: TimeoutException) {
            throw SlowException("page took too long")
        } catch (e: ExecutionException) {
            throw e.cause ?: e
        }
    }

    /** End running and waiting requests. Does not block, so it is safe on the main thread. */
    fun stop() {
        epoch++
        current?.abort("proxy stopped")
    }

    private class Job(private val ctx: Context, private val deadline: Long, private val born: Int) {
        private fun left() = deadline - now()

        fun run(url: String, w: Int, token: String): LiteResult {
            val target = Guard.check(url)
            if (!lock.tryLock(left() - 5000, TimeUnit.MILLISECONDS)) throw SlowException("proxy is busy")
            try {
                if (epoch != born) throw IOException("proxy stopped")
                if (left() < 5000) throw SlowException("proxy is busy")
                val b = Browser.create(ctx, blockImages = true, streamMode = false, timeoutMs = left())
                current = b
                try {
                    if (epoch != born) throw IOException("proxy stopped")
                    load(b, target.url)
                    return clean(b, w, token)
                } finally {
                    current = null
                    b.destroy()
                }
            } finally {
                lock.unlock()
            }
        }

        /** Returns when the new document is there and complete, or complete enough when a part of it hangs. */
        private fun load(b: Browser, url: String) {
            b.start(url, left())
            val limit = now() + maxOf(1000, left() - 7000, left() / 2)  // a request that had to wait still gets a fair part
            // While nothing is there yet (a chain of redirects on a slow line) wait longer, leaving time to read the page.
            val openLimit = maxOf(limit, deadline - 3000)
            var opened = false      // the new document has replaced the empty one
            var partsUntil = 0L     // text is there: wait only a little for the rest
            var emptySince = 0L
            while (true) {
                b.failure?.let { throw IOException("load failed: $it") }
                val state = state(b, minOf(2000, maxOf(200, (if (opened) limit else openLimit) - now())))
                val t = now()
                if (state != null && isWeb(state.substringAfter(' '))) {
                    opened = true
                    if (state.startsWith("complete ")) break
                    if (state.startsWith("interactive ") && partsUntil == 0L) partsUntil = t + 4000
                    if (partsUntil != 0L && t >= partsUntil) break
                } else if (state != null && b.ended) {
                    // Cancelled: a download, or an address that is not for a browser.
                    if (emptySince == 0L) emptySince = t else if (t - emptySince >= 300) throw IOException("page load failed")
                }
                if (opened && t >= limit) break
                if (!opened && t >= openLimit) throw SlowException("page took too long")
                Thread.sleep(100)
            }
            Thread.sleep(700)
            b.failure?.let { throw IOException("load failed: $it") }
        }

        private fun isWeb(href: String) = href.startsWith("http://") || href.startsWith("https://")

        /** "readyState address" of the document that is loaded now, or null when the page does not answer. */
        private fun state(b: Browser, timeoutMs: Long): String? = try {
            JSONTokener(b.eval("document.readyState+' '+location.href", timeoutMs)).nextValue() as? String
        } catch (_: TimeoutException) { null } catch (_: IOException) { null } catch (_: JSONException) { null }

        private fun clean(b: Browser, w: Int, token: String): LiteResult {
            // The address comes from the same script run as the text, so it is the address of exactly this text.
            val js = "(function(){var r=(" + cleanerJs(ctx) + ")();return {href:location.href,r:r}})()"
            var best = runCleaner(b, js)
            // A failed or worse second run never replaces the first result.
            if ((best == null || best.chars < THIN_CHARS) && left() > 2500 && b.failure == null) {
                Thread.sleep(1000)
                val again = runCleaner(b, js)
                val first = best
                // Same as LiteJob.clean in app.py: a robot check without text appeared, so keep the text but report it.
                if (again != null && first != null && again.challenge && again.chars == 0 && again.forms == 0) {
                    best = LiteResult(first.title, first.html, first.chars, first.forms, true)
                } else if (again != null && LiteHtml.better(again, first)) best = again
            }
            val r = best ?: throw IOException(b.failure?.let { "load failed: $it" } ?: "cleaner failed")
            return LiteResult(r.title, LiteHtml.document(r.title, r.html, w, token), r.chars, r.forms, r.challenge)
        }

        /** null when the script failed, for example because the page went to another address meanwhile. */
        private fun runCleaner(b: Browser, js: String): LiteResult? {
            val raw = try {
                b.eval(js, maxOf(500, minOf(10_000, left() - 500)))
            } catch (_: TimeoutException) { return null } catch (_: IOException) { return null }
            val all = try { JSONTokener(raw).nextValue() as? JSONObject } catch (_: JSONException) { null }
            val href = all?.optString("href") ?: return null
            val o = all.optJSONObject("r") ?: return null
            if (!isWeb(href)) return null
            val at = Guard.check(href, loaded = true)  // the page may have moved to a private address
            return LiteResult(
                o.optString("title").ifEmpty { at.host }, o.optString("html"), o.optInt("chars"), o.optInt("forms"), o.optBoolean("challenge")
            )
        }
    }
}
