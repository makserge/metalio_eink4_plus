package com.einkproxy

import java.net.URLEncoder

class LiteResult(val title: String, val html: String, val chars: Int, val forms: Int, val challenge: Boolean)

/** Plain string work for /lite, kept free of Android classes. Same output as app.py in the add-on. */
object LiteHtml {
    private const val MAX_HTML = 1_500_000
    private const val CSS = "body{background:#fff;color:#000;font-family:serif;font-size:100%;line-height:1.45;margin:0.5em}" +
        "a{color:#000;text-decoration:underline}img{max-width:100%;height:auto}" +
        "table{border-collapse:collapse}td,th{border:1px solid #000;padding:2px 4px}" +
        "pre,code{font-family:monospace;white-space:pre-wrap}blockquote{border-left:3px solid #000;margin-left:0;padding-left:.6em}"
    private val IMG = Regex("<img src=\"([^\"]*)\"")

    fun enc(s: String): String = URLEncoder.encode(s, "UTF-8").replace("+", "%20")

    private fun esc(s: String) = s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
        .replace("\"", "&quot;").replace("'", "&#x27;")

    /** Undo the escaping of cleaner.js; &amp; must come last. */
    private fun unesc(s: String) = s.replace("&quot;", "\"").replace("&lt;", "<").replace("&gt;", ">").replace("&amp;", "&")

    /** The lambda form of replace: a '$' in an address must not be read as a group reference. */
    fun rewriteImages(body: String, w: Int, token: String): String = IMG.replace(body) { m ->
        "<img src=\"/img?u=" + enc(unesc(m.groupValues[1])) + "&amp;w=" + w + "&amp;t=" + enc(token) + "\""
    }

    /** Which of two cleaner runs to keep; same rule as better_lite in app.py. */
    fun better(new: LiteResult, old: LiteResult?): Boolean {
        if (old == null) return true
        if (new.chars == 0 && new.forms == 0) return false
        if (new.challenge != old.challenge) return true  // a robot check appeared or went away: the later state is right
        return new.chars + (if (new.forms > 0) 200 else 0) > old.chars + (if (old.forms > 0) 200 else 0)
    }

    /** token is "" when no token is required. */
    fun document(title: String, body: String, w: Int, token: String): String =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width\">" +
            "<title>" + esc(title) + "</title><style>" + CSS + "</style></head><body>" +
            rewriteImages(body.take(MAX_HTML), w, token).ifBlank { "<p>(no readable content)</p>" } + "</body></html>"
}
