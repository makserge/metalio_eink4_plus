package com.einkproxy

import android.content.Context
import android.content.SharedPreferences
import androidx.security.crypto.EncryptedSharedPreferences
import androidx.security.crypto.MasterKey
import java.security.SecureRandom
import java.util.Base64

const val APP_VERSION = "0.3.4"
const val PROTO_VERSION = "1"

/** Settings store. Values (token) are never logged. */
object Prefs {
    @Volatile private var sp: SharedPreferences? = null

    /** Encrypted storage failed: the settings come from a separate plain file. */
    @Volatile var fallback = false
        private set

    fun init(ctx: Context) {
        if (sp != null) return
        synchronized(this) {
            if (sp != null) return
            val app = ctx.applicationContext
            SiteData.finishClearing(app)  // first: no WebView exists yet in this process
            sp = try {
                val key = MasterKey.Builder(app).setKeyScheme(MasterKey.KeyScheme.AES256_GCM).build()
                EncryptedSharedPreferences.create(
                    app, "einkproxy_secure", key,
                    EncryptedSharedPreferences.PrefKeyEncryptionScheme.AES256_SIV,
                    EncryptedSharedPreferences.PrefValueEncryptionScheme.AES256_GCM
                )
            } catch (e: Exception) {
                fallback = true
                app.getSharedPreferences("einkproxy", Context.MODE_PRIVATE)
            }
        }
    }

    private fun p() = sp ?: error("Prefs.init not called")

    var port: Int
        get() = p().getInt("port", 8099).let { if (it in 1024..65535) it else 8099 }
        set(v) { p().edit().putInt("port", v).apply() }

    /** Stream zoom (1.0 to 3.0, default 2.0): page layout is VIEW/zoom CSS px, output stays VIEW_W x VIEW_H. */
    var streamZoom: Float
        get() = p().getFloat("stream_zoom", 2.0f).let { if (it in 1.0f..3.0f) it else 2.0f }
        set(v) { p().edit().putFloat("stream_zoom", v.coerceIn(1.0f, 3.0f)).apply() }

    /** 128-bit random token, generated on first use and persisted. Auth is always required. */
    val token: String
        get() {
            val t = p().getString("token", null)
            if (!t.isNullOrEmpty()) return t
            return regenerateToken()
        }

    fun regenerateToken(): String {
        val b = ByteArray(16)
        SecureRandom().nextBytes(b)
        val t = Base64.getUrlEncoder().withoutPadding().encodeToString(b)
        p().edit().putString("token", t).apply()
        return t
    }

    /**
     * Home network mode (default off): when off, pages/images/streams need no token (a wrong one is still rejected).
     * In the [fallback] store the user's choice is unknown, so a token is required until it is switched off there.
     */
    var requireToken: Boolean
        get() = p().getBoolean("require_token", fallback)
        set(v) { p().edit().putBoolean("require_token", v).apply() }
}
