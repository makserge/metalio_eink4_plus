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

    // What cleaner.js writes. The script runs inside the visited page, so the page can make it return anything.
    private val ALLOWED: Map<String, Set<String>> = mapOf(
        "a" to setOf("href"), "img" to setOf("src", "alt"), "form" to setOf("method", "action", "aria-label"),
        "button" to setOf("type", "name", "value"), "input" to setOf("type", "name", "aria-label", "maxlength", "value", "checked"),
        "textarea" to setOf("name", "aria-label"), "select" to setOf("name", "aria-label"), "option" to setOf("value", "selected")
    ) + listOf("h1", "h2", "h3", "h4", "h5", "h6", "p", "li", "br").associateWith { emptySet<String>() }
    private val TAG_START = Regex("<(/?)([a-z][a-z0-9]{0,9})")
    private val ATTR = Regex("\\s+([a-z-]{1,20})(?:=\"([^\"]*)\")?")
    private val TAG_END = Regex("\\s*>")
    private val INPUT_TYPES = setOf("hidden", "search", "text", "email", "url", "number", "tel", "date", "time", "month", "week",
        "datetime-local", "textarea", "checkbox", "radio")

    private fun isWeb(u: String) = u.startsWith("http://", ignoreCase = true) || u.startsWith("https://", ignoreCase = true)

    /** Keep only the tags and attributes above and write them again; every other '<' and '>' becomes text. */
    fun sanitize(html: String): String {
        val out = StringBuilder(html.length)
        var i = 0
        while (i < html.length) {
            val c = html[i]
            if (c == '<') {
                val next = tag(html, i, out)
                if (next > i) { i = next; continue }
                out.append("&lt;")
            } else if (c == '>') out.append("&gt;") else out.append(c)
            i++
        }
        return out.toString()
    }

    /** Write the allowed tag at [start] and return where it ends; [start] when there is no allowed tag. */
    private fun tag(html: String, start: Int, out: StringBuilder): Int {
        val m = TAG_START.matchAt(html, start) ?: return start
        val (slash, name) = m.destructured
        val allowed = ALLOWED[name] ?: return start
        var pos = m.range.last + 1
        val attrs = StringBuilder()
        val seen = HashSet<String>()
        while (true) {
            val a = ATTR.matchAt(html, pos) ?: break
            pos = a.range.last + 1
            val key = a.groupValues[1]
            if (slash.isNotEmpty() || key !in allowed || !seen.add(key)) continue
            val raw = a.groups[2]?.value
            if (raw == null) {
                if (key == "checked" || key == "selected") attrs.append(' ').append(key)
                continue
            }
            val v = unesc(raw)
            val ok = when (key) {
                "href", "src", "action" -> isWeb(v)
                "type" -> if (name == "button") v == "submit" else v in INPUT_TYPES
                "method" -> v == "get" || v == "post"
                else -> true
            }
            if (ok) attrs.append(' ').append(key).append("=\"").append(escAttr(v)).append('"')
        }
        val end = TAG_END.matchAt(html, pos) ?: return start
        if (slash.isNotEmpty() || name != "img" || "src=\"" in attrs) out.append('<').append(slash).append(name).append(attrs).append('>')
        return end.range.last + 1
    }

    /** Like esc in cleaner.js. */
    private fun escAttr(s: String) = s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace("\"", "&quot;")

    /** A cut in the middle of a tag would show the rest of the tag as text. */
    private fun limit(body: String): String {
        if (body.length <= MAX_HTML) return body
        val cut = body.take(MAX_HTML)
        val open = cut.lastIndexOf('<')
        return if (open > cut.lastIndexOf('>')) cut.substring(0, open) else cut
    }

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
            rewriteImages(sanitize(limit(body)), w, token).ifBlank { "<p>(no readable content)</p>" } + "</body></html>"
}
