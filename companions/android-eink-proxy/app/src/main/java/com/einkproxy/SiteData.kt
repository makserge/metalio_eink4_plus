package com.einkproxy

import android.content.Context
import android.webkit.CookieManager
import android.webkit.WebStorage
import android.webkit.WebView
import android.webkit.WebViewDatabase
import java.io.File

/** Cookies and site data are shared by all clients of the proxy; only the user removes them. */
object SiteData {
    private const val MARKER = "clear_site_data"

    /** Main thread. */
    fun clear(ctx: Context) {
        val app = ctx.applicationContext
        // The WebView API does not reach everything (service workers, IndexedDB): the rest goes at the next start.
        File(app.filesDir, MARKER).createNewFile()
        Sessions.closeAll()
        Lite.stop()
        File(app.cacheDir, "img").deleteRecursively()
        CookieManager.getInstance().removeAllCookies { CookieManager.getInstance().flush() }
        WebStorage.getInstance().deleteAllData()
        WebViewDatabase.getInstance(app).clearHttpAuthUsernamePassword()
        WebView(app).apply { clearCache(true); destroy() }
    }

    /** Only before the first WebView of the process is created. */
    fun finishClearing(app: Context) {
        val marker = File(app.filesDir, MARKER)
        if (!marker.exists()) return
        val dirs = listOf(app.getDir("webview", Context.MODE_PRIVATE), File(app.cacheDir, "WebView"), File(app.cacheDir, "img"))
        if (dirs.map { !it.exists() || it.deleteRecursively() }.all { it }) marker.delete()
    }
}
