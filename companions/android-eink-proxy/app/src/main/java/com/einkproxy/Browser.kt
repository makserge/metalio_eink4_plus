package com.einkproxy

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.view.View
import android.webkit.RenderProcessGoneDetail
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import androidx.webkit.ProxyConfig
import androidx.webkit.ProxyController
import androidx.webkit.WebViewCompat
import androidx.webkit.WebViewFeature
import java.io.ByteArrayInputStream
import java.io.IOException
import java.util.concurrent.CompletableFuture
import java.util.concurrent.CountDownLatch
import java.util.concurrent.ExecutionException
import java.util.concurrent.TimeUnit

const val VIEW_W = 684
const val VIEW_H = 1216

/** The installed WebView cannot be made to use the guard proxy, so it is not used at all. */
class NoProxyException : Exception("update Android System WebView")

/** Lite layout size in CSS px: a normal phone screen. */
private const val LITE_W = 412
private const val LITE_H = 915

/**
 * An off-screen WebView laid out manually inside a hidden FrameLayout: 684x1216 output for Stream, phone size for Lite.
 * Create with [create] (main thread work is handled inside). Methods that wait must be
 * called from worker threads, never from the main thread.
 */
@SuppressLint("SetJavaScriptEnabled")
class Browser private constructor(
    ctx: Context, blockImages: Boolean, private val streamMode: Boolean, val zoom: Float,
    /** Height of the Stream picture in output px (the reader asks for less when it draws its own bar). */
    val outH: Int
) {
    private val page = PageView(ctx)
    val web: WebView = page
    private val host = FrameLayout(ctx)
    // WebView lays out in CSS px = view px / density, so size the view in device px = CSS px * density.
    // CSS size: VIEW / zoom for Stream, LITE_W x LITE_H for Lite. Stream at zoom 1 stays uncorrected (overview mode).
    private val dens = if (!streamMode || zoom > 1.0f) ctx.resources.displayMetrics.density else 1.0f
    /** WebView layout size in view px. */
    val layoutW = Math.round((if (streamMode) VIEW_W / zoom else LITE_W.toFloat()) * dens)
    val layoutH = Math.round((if (streamMode) outH / zoom else LITE_H.toFloat()) * dens)
    /** WebView view px per output px (= density / zoom for stream zoom > 1, else 1/zoom). */
    val pxPerOut: Float = layoutW.toFloat() / VIEW_W

    /** Why this browser cannot go on (main page error, crash, stop), or null. */
    @Volatile var failure: String? = null
        private set
    /** A navigation finished, was cancelled or became a download. Says nothing about which document is there now. */
    @Volatile var ended = false
        private set
    /** The renderer crashed or [destroy] was called: the WebView must not be used any more. */
    @Volatile var dead = false
        private set
    @Volatile private var aborted = false
    private var destroyed = false  // main thread only
    @Volatile private var pending: CompletableFuture<String>? = null

    init {
        web.setLayerType(View.LAYER_TYPE_SOFTWARE, null)
        host.addView(web, FrameLayout.LayoutParams(layoutW, layoutH))
        host.measure(
            View.MeasureSpec.makeMeasureSpec(layoutW, View.MeasureSpec.EXACTLY),
            View.MeasureSpec.makeMeasureSpec(layoutH, View.MeasureSpec.EXACTLY)
        )
        host.layout(0, 0, layoutW, layoutH)
        val s = web.settings
        s.javaScriptEnabled = true
        s.domStorageEnabled = true
        s.blockNetworkImage = blockImages
        s.allowFileAccess = false
        s.allowContentAccess = false
        s.setSupportMultipleWindows(false)
        s.mediaPlaybackRequiresUserGesture = true
        s.mixedContentMode = WebSettings.MIXED_CONTENT_COMPATIBILITY_MODE
        if (streamMode && zoom <= 1.0f) {
            s.useWideViewPort = true
            s.loadWithOverviewMode = true
        }
        // zoom > 1: layout width is the narrow WebView width, so text is larger once scaled up.
        web.webViewClient = object : WebViewClient() {
            // Sub-resources and redirects: block private/loopback targets.
            override fun shouldInterceptRequest(view: WebView, req: WebResourceRequest): WebResourceResponse? {
                val u = req.url
                val sc = u.scheme?.lowercase()
                if (sc == "http" || sc == "https") {
                    val h = u.host
                    if (h.isNullOrEmpty() || !Guard.hostAllowed(h)) return blocked()
                } else if (sc != "about" && sc != "data" && sc != "blob") {
                    return blocked()
                }
                return null
            }

            override fun shouldOverrideUrlLoading(view: WebView, req: WebResourceRequest): Boolean {
                val sc = req.url.scheme?.lowercase()
                val stop = sc != "http" && sc != "https"
                if (stop && req.isForMainFrame) ended = true
                return stop
            }

            // Also called for a cancelled navigation, while the old document is still there.
            override fun onPageFinished(view: WebView, url: String?) { if (url != "about:blank") ended = true }

            // Without this Android ends the whole app when the renderer crashes or is killed for memory.
            override fun onRenderProcessGone(view: WebView, detail: RenderProcessGoneDetail): Boolean {
                abort("page crashed")
                destroy()
                return true
            }

            override fun onReceivedError(view: WebView, req: WebResourceRequest, err: WebResourceError) {
                if (req.isForMainFrame) {
                    failure = err.description?.toString() ?: "load error"
                }
            }
        }
        web.setDownloadListener { _, _, _, _, _ -> ended = true }
        // WebRTC and WebTransport send packets that do not go through the proxy. Best effort: WebView has no setting.
        if (WebViewFeature.isFeatureSupported(WebViewFeature.DOCUMENT_START_SCRIPT)) {
            WebViewCompat.addDocumentStartJavaScript(web, NO_DIRECT_JS, setOf("*"))
        }
        web.onResume()
    }

    private fun blocked() = WebResourceResponse(
        "text/plain", "utf-8", 403, "Blocked", emptyMap(), ByteArrayInputStream(ByteArray(0))
    )

    /** Start loading without waiting. */
    fun start(url: String, timeoutMs: Long = 20_000) {
        Main.call(timeoutMs) { if (!dead) web.loadUrl(url) }
    }

    /** Make a worker that waits for this browser fail at once. Any thread, never blocks. */
    fun abort(why: String) {
        failure = why
        aborted = true  // before pending is read; eval does it the other way round
        pending?.completeExceptionally(IOException(why))
    }

    /** Evaluate JS in the document that is loaded now; returns the raw JSON-encoded result string. One caller at a time. */
    fun eval(js: String, timeoutMs: Long = 20_000): String {
        val fut = CompletableFuture<String>()
        pending = fut
        if (aborted) fut.completeExceptionally(IOException(failure ?: "stopped"))
        Main.post {
            if (dead) fut.completeExceptionally(IOException(failure ?: "page closed"))
            else if (!fut.isDone) web.evaluateJavascript(js) { fut.complete(it ?: "null") }
        }
        try {
            return fut.get(maxOf(1L, timeoutMs), TimeUnit.MILLISECONDS)
        } catch (e: ExecutionException) {
            throw e.cause ?: e
        } finally {
            fut.cancel(false)
            pending = null
        }
    }

    /** Run f with the WebView on the main thread; the caller gets [SessionClosedException] when the page crashed. */
    fun <T> onWeb(f: (WebView) -> T): T = Main.call { if (dead) throw SessionClosedException() else f(web) }

    /** Scroll by view px, never past the ends of the page (View.scrollBy does not stop there). */
    fun scroll(dy: Int) = onWeb { page.scrollTo(page.scrollX, (page.scrollY + dy).coerceIn(0, page.maxScrollY())) }

    /** Render the current view to ARGB pixels (VIEW_W x outH). */
    fun capture(): IntArray = onWeb { web ->
        val bmp = Bitmap.createBitmap(VIEW_W, outH, Bitmap.Config.ARGB_8888)
        val c = Canvas(bmp)
        c.drawColor(Color.WHITE)
        if (zoom != 1.0f) c.scale(VIEW_W.toFloat() / layoutW, outH.toFloat() / layoutH)
        // View.draw renders in content coordinates: the scroll offset is the caller's job.
        c.translate(-web.scrollX.toFloat(), -web.scrollY.toFloat())
        web.draw(c)
        val px = IntArray(VIEW_W * outH)
        bmp.getPixels(px, 0, VIEW_W, 0, 0, VIEW_W, outH)
        bmp.recycle()
        px
    }

    fun destroy() {
        dead = true
        Main.post {
            if (destroyed) return@post
            destroyed = true
            web.stopLoading()
            host.removeAllViews()
            web.destroy()
        }
    }

    private class PageView(ctx: Context) : WebView(ctx) {
        fun maxScrollY() = maxOf(0, computeVerticalScrollRange() - computeVerticalScrollExtent())
    }

    companion object {
        private const val NO_DIRECT_JS = "['RTCPeerConnection','webkitRTCPeerConnection','RTCDataChannel','WebTransport']" +
            ".forEach(function(n){try{Object.defineProperty(window,n,{value:undefined,writable:false,configurable:false})}catch(e){}})"

        private var proxied = false  // guarded by this

        fun proxySupported() = WebViewFeature.isFeatureSupported(WebViewFeature.PROXY_OVERRIDE)

        /** Send all WebView traffic of this app through [Egress]. No page is loaded unless this worked. */
        @Synchronized
        private fun useEgress() {
            if (proxied) return
            if (!proxySupported()) throw NoProxyException()
            val port = Egress.port()
            val done = CountDownLatch(1)
            val config = ProxyConfig.Builder()
                .addProxyRule("127.0.0.1:$port")
                .removeImplicitRules()  // localhost and link-local addresses must go through the guard too
                .build()
            Main.call { ProxyController.getInstance().setProxyOverride(config, { it.run() }, { done.countDown() }) }
            if (!done.await(10, TimeUnit.SECONDS)) throw IOException("cannot set the WebView proxy")
            proxied = true
        }

        /** Not on the main thread. */
        fun create(ctx: Context, blockImages: Boolean, streamMode: Boolean, zoom: Float = 1.0f, outH: Int = VIEW_H,
                   timeoutMs: Long = 20_000): Browser {
            useEgress()
            return Main.call(timeoutMs, late = { it.destroy() }) {
                Browser(ctx.applicationContext, blockImages, streamMode, zoom, outH)
            }
        }
    }
}
