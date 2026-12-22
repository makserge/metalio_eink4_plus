package com.einkproxy

import java.net.IDN
import java.net.InetAddress
import java.net.NetworkInterface
import java.util.concurrent.ConcurrentHashMap

class GuardException(msg: String) : Exception(msg)

/** A parsed address: [url] is ready to load, [host] is lower case ASCII. */
class Target(val url: String, val host: String)

/**
 * SSRF guard: only http/https, and the host must resolve exclusively to public addresses. These checks give early and
 * clear refusals; [Egress] repeats them on the address it really connects to.
 */
object Guard {
    private val SCHEME = Regex("^https?:", RegexOption.IGNORE_CASE)
    private val PARTS = Regex("(https?)://([^/?#\\\\]+)(.*)", setOf(RegexOption.IGNORE_CASE, RegexOption.DOT_MATCHES_ALL))
    private val HOST_PORT = Regex("(\\[[0-9a-fA-F:.]+\\]|[^:\\[\\]]+)(?::([0-9]*))?")
    private val NAME = Regex("[a-z0-9._-]+")
    private val IPV4 = Regex("(?:(?:0|[1-9][0-9]{0,2})(?:\\.(?!$)|$)){4}")
    private val HEX2 = Regex("[0-9a-fA-F]{2}")
    private val cache = ConcurrentHashMap<String, Pair<Long, Boolean>>()

    /**
     * Accepts what a browser accepts and writes it in a form that java.net.URL and the WebView read the same way:
     * the checked address must be the one that is loaded, so callers use [Target.url]. The address of a page that is
     * already open ([loaded]) may hold a user name.
     */
    fun parse(url: String, loaded: Boolean = false): Target {
        val m = PARTS.matchEntire(url.trim().filter { it != '\t' && it != '\r' && it != '\n' })
            ?: throw GuardException(if (SCHEME.containsMatchIn(url.trim())) "invalid url" else "only http/https allowed")
        val (scheme, authority, rest) = m.destructured
        if ('@' in authority && !loaded) throw GuardException("userinfo not allowed")
        val hp = HOST_PORT.matchEntire(authority.substringAfterLast('@')) ?: throw GuardException("invalid host")
        val host = cleanHost(hp.groupValues[1])
        val port = hp.groupValues[2]
        if (port.isNotEmpty() && (port.toIntOrNull() ?: 65536) > 65535) throw GuardException("invalid url")
        val tail = encode(rest)
        return Target(
            scheme.lowercase() + "://" + host + (if (port.isEmpty()) "" else ":$port") + (if (tail.startsWith("/")) "" else "/") + tail,
            host
        )
    }

    private fun cleanHost(raw: String): String {
        if (raw.startsWith("[")) return raw.lowercase()
        // java.net.IDN turns these letters into other names than a browser does
        if (raw.any { it in "\u00df\u1e9e\u03c2\u200c\u200d" }) throw GuardException("invalid host")
        val h = try { IDN.toASCII(raw).lowercase() } catch (_: Exception) { throw GuardException("invalid host") }
        if (!NAME.matches(h)) throw GuardException("invalid host")
        // 0x7f.1, 2130706433 and 0177.0.0.1 are IPv4 addresses for a browser, but not always for Java
        val last = h.trimEnd('.').substringAfterLast('.')
        if ((last.all { it.isDigit() } || last.startsWith("0x")) && !IPV4.matches(h)) throw GuardException("invalid host")
        return h
    }

    /** Percent-encode what is not allowed in the part after the host; valid %XX stays. */
    private fun encode(rest: String): String {
        val out = StringBuilder()
        var path = true
        var fragment = false
        var i = 0
        while (i < rest.length) {
            val cp = rest.codePointAt(i)
            val n = Character.charCount(cp)
            val c = if (cp < 128) cp.toChar() else '\u0000'
            when {
                path && c == '\\' -> out.append('/')
                c == '%' && HEX2.matchesAt(rest, i + 1) -> out.append(c)
                c == '#' && !fragment -> { fragment = true; path = false; out.append(c) }
                c == '?' -> { path = false; out.append(c) }
                (c == '[' || c == ']') && !path && !fragment -> out.append(c)
                c in 'a'..'z' || c in 'A'..'Z' || c in '0'..'9' || c != '\u0000' && c in "-._~!$&'()*+,;=:@/" -> out.append(c)
                else -> for (x in String(Character.toChars(cp)).toByteArray()) out.append("%%%02X".format(x.toInt() and 255))
            }
            i += n
        }
        return out.toString()
    }

    fun check(url: String, loaded: Boolean = false): Target {
        val u = parse(url, loaded)
        when (verdict(u.host)) {
            1 -> {}
            0 -> throw GuardException("target not allowed")
            else -> throw java.io.IOException("cannot resolve host")
        }
        return u
    }

    fun hostAllowed(hostRaw: String): Boolean = verdict(hostRaw) == 1

    /** Resolve now, without the cache: the caller connects to one of exactly these addresses. */
    fun resolvePublic(hostRaw: String): List<InetAddress> {
        val host = hostRaw.lowercase().trim('[', ']').trimEnd('.')
        if (host.isEmpty()) throw GuardException("invalid host")
        val addrs = InetAddress.getAllByName(host)  // UnknownHostException is an IOException
        if (addrs.isEmpty()) throw java.io.IOException("cannot resolve host")
        if (!addrs.all { isPublic(it) }) throw GuardException("target not allowed")
        return addrs.toList()
    }

    /** 1 = allowed, 0 = blocked (non-public address), -1 = DNS failure (never cached). */
    private fun verdict(hostRaw: String): Int {
        val host = hostRaw.lowercase().trim('[', ']').trimEnd('.')
        if (host.isEmpty()) return 0
        val now = System.currentTimeMillis()
        cache[host]?.let { if (now - it.first < 60_000) return if (it.second) 1 else 0 }
        var addrs: Array<InetAddress>? = null
        for (i in 0..2) {
            try {
                addrs = InetAddress.getAllByName(host)
                if (addrs.isNotEmpty()) break
            } catch (_: java.net.UnknownHostException) {
            } catch (_: SecurityException) {
            }
            if (i < 2) try { Thread.sleep(250L) } catch (_: InterruptedException) { }
        }
        if (addrs == null || addrs.isEmpty()) return -1
        val ok = addrs.all { isPublic(it) }
        cache[host] = now to ok
        if (cache.size > 500) cache.clear()
        return if (ok) 1 else 0
    }

    fun isPublic(a: InetAddress): Boolean = isGlobal(a) && !onOwnLink(a)

    /** In a network of one of this device's own interfaces (for example the public IPv6 prefix of the home Wi-Fi). */
    private fun onOwnLink(a: InetAddress): Boolean {
        val b = a.address
        try {
            for (ni in NetworkInterface.getNetworkInterfaces()?.toList().orEmpty()) {
                for (ia in ni.interfaceAddresses) {
                    val own = ia?.address?.address ?: continue
                    if (own.size != b.size) continue
                    var bits = ia.networkPrefixLength.toInt()
                    // A very short or unknown prefix (some tunnels) would block large parts of the internet.
                    if (bits < (if (b.size == 4) 8 else 16) || bits > b.size * 8) bits = b.size * 8
                    if ((0 until bits).all { (own[it / 8].toInt() xor b[it / 8].toInt()) and (0x80 ushr (it % 8)) == 0 }) return true
                }
            }
        } catch (_: java.net.SocketException) {
            // the interface list is not readable: the fixed ranges still apply
        }
        return false
    }

    private fun isGlobal(a: InetAddress): Boolean {
        if (a.isAnyLocalAddress || a.isLoopbackAddress || a.isLinkLocalAddress ||
            a.isSiteLocalAddress || a.isMulticastAddress
        ) return false
        val b = a.address
        if (b.size == 4) {
            val o0 = b[0].toInt() and 255
            val o1 = b[1].toInt() and 255
            if (o0 == 0 || o0 >= 224) return false
            if (o0 == 100 && o1 in 64..127) return false
            if (o0 == 198 && o1 in 18..19) return false
            if (o0 == 192 && o1 == 0 && b[2].toInt() == 0) return false
        } else if (b.size == 16) {
            if ((b[0].toInt() and 0xfe) == 0xfc) return false
            if (b[0].toInt() == 0x20 && b[1].toInt() == 0x02) return false  // 6to4 (2002::/16) wraps any IPv4 address
            if ((0..11).all { b[it].toInt() == 0 }) return false  // ::/96, IPv4-compatible
            // NAT64 64:ff9b::/96 embeds an IPv4 address: judge the embedded address
            val nat64 = b[0].toInt() == 0 && b[1].toInt() == 0x64 && (b[2].toInt() and 255) == 0xff && (b[3].toInt() and 255) == 0x9b &&
                (4..11).all { b[it].toInt() == 0 }
            // 64:ff9b:1::/48 (local NAT64): judged by the last 32 bits, the /96 layout; other layouts end in zeros
            val localNat64 = b[0].toInt() == 0 && b[1].toInt() == 0x64 && (b[2].toInt() and 255) == 0xff && (b[3].toInt() and 255) == 0x9b &&
                b[4].toInt() == 0 && b[5].toInt() == 1
            if (nat64 || localNat64) return isGlobal(InetAddress.getByAddress(b.copyOfRange(12, 16)))
        }
        return true
    }
}
