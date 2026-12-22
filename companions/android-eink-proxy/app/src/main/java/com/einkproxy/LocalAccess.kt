package com.einkproxy

/**
 * Who may talk to the server. A web page that reaches it through its own DNS name (rebinding) or across origins is
 * refused. The reader sends an IP address (or a .local name) as Host and no Origin. Kept free of Android classes.
 */
object LocalAccess {
    private val HOST_PORT = Regex("(\\[[0-9a-f:.]+(?:%[a-z0-9._-]+)?\\]|[^:\\[\\]/@]+)(?::[0-9]{1,5})?")
    private val IPV4 = Regex("(?:(?:25[0-5]|2[0-4][0-9]|1?[0-9]?[0-9])\\.){3}(?:25[0-5]|2[0-4][0-9]|1?[0-9]?[0-9])")
    private val LOCAL = Regex("(?:[a-z0-9_-]+\\.)+local\\.?")

    fun hostAllowed(host: String?): Boolean {
        val h = host?.trim()?.lowercase() ?: return false
        val name = HOST_PORT.matchEntire(h)?.groupValues?.get(1) ?: return false
        return name.startsWith("[") || name == "localhost" || IPV4.matches(name) || LOCAL.matches(name)
    }

    /** No Origin, or the server's own one. */
    fun originAllowed(origin: String?, host: String): Boolean =
        origin == null || origin.trim().equals("http://" + host.trim(), ignoreCase = true)
}
