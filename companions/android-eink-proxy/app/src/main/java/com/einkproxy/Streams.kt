package com.einkproxy

import android.content.Context
import android.os.SystemClock
import android.view.KeyEvent
import android.view.MotionEvent
import org.json.JSONObject
import java.security.SecureRandom
import java.util.concurrent.ConcurrentHashMap

/** The session was closed or evicted while a request for it was waiting. */
class SessionClosedException : Exception("unknown session")

/** png == null: nothing new, only the settle hint (304 with X-Settle). */
class FrameResult(val png: ByteArray?, val frame: Int, val dirty: IntArray, val settle: Boolean)

class StreamSession(val id: String, val browser: Browser) {
    @Volatile var lastUsed = SystemClock.elapsedRealtime()
    private val lock = Any()
    private var frame = 0
    private var prev: ByteArray? = null
    private var gray: IntArray? = null
    private var dirty = intArrayOf(0, 0, VIEW_W, browser.outH)
    private var lastChange = SystemClock.elapsedRealtime()
    private var settleSentFor = -1
    private var hintedFrame = -1  // frame number for which X-Settle was already signalled
    private var closed = false  // guarded by lock

    /** The page crashed: the session is over. */
    val dead get() = browser.dead

    fun touch() { lastUsed = SystemClock.elapsedRealtime() }

    private fun refresh() {
        val g = Png.gray(browser.capture())
        val q = Png.ordered16(g, VIEW_W, browser.outH)  // ordered dither: stable, local diffs
        val p = prev
        gray = g
        if (p == null) {
            frame = 1; prev = q; dirty = intArrayOf(0, 0, VIEW_W, browser.outH)
            lastChange = SystemClock.elapsedRealtime()
            return
        }
        if (q.contentEquals(p)) return
        var x0 = VIEW_W; var y0 = browser.outH; var x1 = -1; var y1 = -1
        for (y in 0 until browser.outH) {
            val o = y * VIEW_W
            for (x in 0 until VIEW_W) {
                if (q[o + x] != p[o + x]) {
                    if (x < x0) x0 = x
                    if (x > x1) x1 = x
                    if (y < y0) y0 = y
                    y1 = y
                }
            }
        }
        frame++
        prev = q
        dirty = intArrayOf(x0, y0, x1 - x0 + 1, y1 - y0 + 1)
        lastChange = SystemClock.elapsedRealtime()
    }

    /** null or a result without png = nothing new for this client (304). mode: "fast" (1-bit) or "settle" (16-level). */
    fun frame(since: Int, mode: String, bits: Int): FrameResult? = synchronized(lock) {
        if (closed) throw SessionClosedException()
        touch()
        refresh()
        val settleMode = mode == "settle"
        val idle = SystemClock.elapsedRealtime() - lastChange >= 1500
        if (since == 0 && !settleMode) settleSentFor = -1  // the reader repaints: it may ask for gray again
        if (since >= frame && !(settleMode && settleSentFor != frame)) {
            // The page has become idle: tell the reader once that it can ask for the 16-gray frame.
            if (settleMode || !idle || hintedFrame == frame || settleSentFor == frame) return null
            hintedFrame = frame
            return FrameResult(null, frame, dirty.copyOf(), true)
        }
        val levels: ByteArray
        val outBits: Int
        if (settleMode) {
            levels = prev!!
            outBits = if (bits == 4) 4 else 8
            settleSentFor = frame
        } else {
            levels = Png.ordered1(gray!!, VIEW_W, browser.outH)
            outBits = 1
        }
        val d = if (since == frame - 1 && !settleMode) dirty.copyOf() else intArrayOf(0, 0, VIEW_W, browser.outH)
        val hint = !settleMode && idle && settleSentFor != frame
        if (hint) hintedFrame = frame
        FrameResult(Png.encode(levels, VIEW_W, browser.outH, outBits), frame, d, hint)
    }

    private fun snapshot(): ByteArray = Png.ordered16(Png.gray(browser.capture()), VIEW_W, browser.outH)

    /** Apply an input event; returns whether the rendered page changed. */
    fun input(o: JSONObject): Boolean = try {
        apply(o)
    } catch (e: java.io.IOException) {
        if (dead) throw SessionClosedException() else throw e
    }

    private fun apply(o: JSONObject): Boolean = synchronized(lock) {
        if (closed) throw SessionClosedException()
        touch()
        hintedFrame = -1  // the reader drops an offered settle on input, so offer it again
        val before = snapshot()
        when (o.optString("type")) {
            "tap" -> {
                val z = 1f / browser.pxPerOut
                val x = (o.optDouble("x", 0.0).toFloat().coerceIn(0f, VIEW_W - 1f) / z).coerceIn(0f, browser.layoutW - 1f)
                val y = (o.optDouble("y", 0.0).toFloat().coerceIn(0f, browser.outH - 1f) / z).coerceIn(0f, browser.layoutH - 1f)
                browser.onWeb { web ->
                    val t = SystemClock.uptimeMillis()
                    val d = MotionEvent.obtain(t, t, MotionEvent.ACTION_DOWN, x, y, 0)
                    val u = MotionEvent.obtain(t, t + 60, MotionEvent.ACTION_UP, x, y, 0)
                    web.dispatchTouchEvent(d)
                    web.dispatchTouchEvent(u)
                    d.recycle(); u.recycle()
                }
            }
            "scroll" -> {
                val dy = Math.round(o.optInt("dy", 0) * browser.pxPerOut)
                browser.scroll(dy)
            }
            "text" -> {
                val t = o.optString("text", "")
                browser.eval(INSERT_JS + "(" + JSONObject.quote(t) + ")")
            }
            "key" -> {
                val code = keyCode(o.optString("key"))
                if (code != 0) browser.onWeb { web ->
                    web.dispatchKeyEvent(KeyEvent(KeyEvent.ACTION_DOWN, code))
                    web.dispatchKeyEvent(KeyEvent(KeyEvent.ACTION_UP, code))
                }
            }
            else -> throw IllegalArgumentException("unknown input type")
        }
        Thread.sleep(400)
        !snapshot().contentEquals(before)
    }

    private fun keyCode(k: String) = when (k) {
        "Enter" -> KeyEvent.KEYCODE_ENTER
        "Backspace" -> KeyEvent.KEYCODE_DEL
        "Delete" -> KeyEvent.KEYCODE_FORWARD_DEL
        "Tab" -> KeyEvent.KEYCODE_TAB
        "Escape" -> KeyEvent.KEYCODE_ESCAPE
        "ArrowUp" -> KeyEvent.KEYCODE_DPAD_UP
        "ArrowDown" -> KeyEvent.KEYCODE_DPAD_DOWN
        "ArrowLeft" -> KeyEvent.KEYCODE_DPAD_LEFT
        "ArrowRight" -> KeyEvent.KEYCODE_DPAD_RIGHT
        "Home" -> KeyEvent.KEYCODE_MOVE_HOME
        "End" -> KeyEvent.KEYCODE_MOVE_END
        "PageUp" -> KeyEvent.KEYCODE_PAGE_UP
        "PageDown" -> KeyEvent.KEYCODE_PAGE_DOWN
        else -> 0
    }

    /** Waits for a running frame or input, so the WebView is never destroyed under it. Not on the main thread. */
    fun close() = synchronized(lock) {
        if (!closed) { closed = true; browser.destroy() }
    }

    companion object {
        private const val INSERT_JS = """(function(t){var e=document.activeElement;if(!e)return false;
if(e.isContentEditable){document.execCommand('insertText',false,t);return true;}
if(typeof e.value==='string'){var s=e.selectionStart==null?e.value.length:e.selectionStart;
var en=e.selectionEnd==null?s:e.selectionEnd;var nv=e.value.slice(0,s)+t+e.value.slice(en);
var d=Object.getOwnPropertyDescriptor(Object.getPrototypeOf(e),'value');
if(d&&d.set)d.set.call(e,nv);else e.value=nv;
try{e.setSelectionRange(s+t.length,s+t.length);}catch(x){}
e.dispatchEvent(new Event('input',{bubbles:true}));e.dispatchEvent(new Event('change',{bubbles:true}));return true;}
return false;})"""
    }
}

object Sessions {
    private const val MAX = 3
    private const val IDLE_MS = 5 * 60 * 1000L
    private val map = ConcurrentHashMap<String, StreamSession>()
    private val rnd = SecureRandom()
    @Volatile private var epoch = 0  // changes when the proxy stops

    fun reap() {
        val now = SystemClock.elapsedRealtime()
        for ((id, s) in map) if (now - s.lastUsed > IDLE_MS) {
            closeSoon(id)
        }
    }

    fun closeAll() {
        epoch++
        val all = map.keys.toList().mapNotNull { map.remove(it) }
        // Called on the main thread: a running frame holds its lock while it waits for the main thread.
        if (all.isNotEmpty()) Thread { all.forEach { it.close() } }.start()
    }

    /**
     * Waits at most 1 s for a running request; the rest is done in the background.
     * Returns false when the id is unknown (already closed, evicted or expired).
     */
    fun closeSoon(id: String): Boolean {
        val s = map.remove(id) ?: return false
        Thread { s.close() }.apply { start(); join(1000) }
        return true
    }

    fun get(id: String?): StreamSession? {
        val s = id?.let { map[it] } ?: return null
        if (s.dead) { closeSoon(s.id); return null }
        return s.also { it.touch() }
    }

    fun open(ctx: Context, url: String, h: Int = VIEW_H): StreamSession {
        val born = epoch
        val target = Guard.check(url)  // first, so that a refused address does not cost a session
        return add(ctx, target.url, born, h.coerceIn(200, VIEW_H))
    }

    @Synchronized
    private fun add(ctx: Context, url: String, born: Int, h: Int): StreamSession {
        reap()
        map.values.filter { it.dead }.forEach { closeSoon(it.id) }
        while (map.size >= MAX) closeSoon((map.values.minByOrNull { it.lastUsed } ?: break).id)
        val b = Browser.create(ctx, blockImages = false, streamMode = true, zoom = Prefs.streamZoom, outH = h)
        try {
            b.start(url)
        } catch (e: Exception) {
            b.destroy(); throw e
        }
        val id = ByteArray(9).also { rnd.nextBytes(it) }.joinToString("") { "%02x".format(it) }
        val s = StreamSession(id, b)
        map[id] = s
        if (epoch != born) { closeSoon(id); throw java.io.IOException("proxy stopped") }
        return s
    }
}
