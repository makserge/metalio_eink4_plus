package com.einkproxy

import java.io.ByteArrayOutputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Proxy
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketTimeoutException
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors

/**
 * Forward proxy on 127.0.0.1 that all WebView and /img traffic goes through. The name is resolved here and the socket is
 * opened to exactly the address that was checked, so redirects, sub-resources, WebSockets, service workers and DNS
 * rebinding all meet the same guard. Kept free of Android classes.
 */
object Egress {
    private const val MAX_CONNECTIONS = 96
    private const val MAX_HEAD = 256 * 1024
    private const val HEAD_TIMEOUT_MS = 15_000
    private const val CONNECT_TIMEOUT_MS = 8_000
    private const val TICK_MS = 15_000
    private const val IDLE_NS = 120L * 1_000_000_000

    /** Name -> addresses that may be connected to. Replaced only by tests. */
    @Volatile var resolver: (String) -> List<InetAddress> = { Guard.resolvePublic(it) }

    private val pool = Executors.newCachedThreadPool { r -> Thread(r, "egress").apply { isDaemon = true } }
    private val open = ConcurrentHashMap.newKeySet<Socket>()
    private val clients = ConcurrentHashMap.newKeySet<Socket>()
    private var server: ServerSocket? = null

    /** The port; the listener is started on first use and lives as long as the process. */
    @Synchronized
    fun port(): Int {
        server?.let { if (!it.isClosed) return it.localPort }
        val s = ServerSocket(0, 64, InetAddress.getByAddress(byteArrayOf(127, 0, 0, 1)))
        server = s
        pool.execute { accept(s) }
        return s.localPort
    }

    /** Drop all running connections (the proxy service stops). */
    fun closeConnections() {
        for (s in open) close(s)
    }

    private fun accept(s: ServerSocket) {
        while (!s.isClosed) {
            val c = try { s.accept() } catch (_: IOException) {
                try { Thread.sleep(100) } catch (_: InterruptedException) { }
                continue
            }
            if (clients.size >= MAX_CONNECTIONS) { close(c); continue }
            clients.add(c)
            open.add(c)
            pool.execute {
                try { serve(c) } catch (_: Exception) { } finally { clients.remove(c); close(c) }
            }
        }
    }

    private fun close(s: Socket) {
        open.remove(s)
        try { s.close() } catch (_: IOException) { }
    }

    private class Dest(val host: String, val port: Int)

    private fun dest(authority: String, defaultPort: Int): Dest {
        val a = authority.substringAfterLast('@')
        val host: String
        val rest: String
        if (a.startsWith("[")) {
            val end = a.indexOf(']')
            require(end > 1)
            host = a.substring(1, end); rest = a.substring(end + 1)
        } else {
            val c = a.indexOf(':')
            host = if (c < 0) a else a.substring(0, c)
            rest = if (c < 0) "" else a.substring(c)
        }
        require(host.isNotEmpty() && (rest.isEmpty() || rest.startsWith(":")))
        val port = if (rest.length <= 1) defaultPort else rest.substring(1).toInt()
        require(port in 1..65535)
        return Dest(host, port)
    }

    private fun connect(d: Dest): Socket {
        var last: IOException? = null
        for (a in resolver(d.host)) {
            val s = Socket(Proxy.NO_PROXY)
            try {
                s.connect(InetSocketAddress(a, d.port), CONNECT_TIMEOUT_MS)
                open.add(s)
                return s
            } catch (e: IOException) {
                last = e
                try { s.close() } catch (_: IOException) { }
            }
        }
        throw last ?: IOException("no address")
    }

    /** The head with its empty line, one byte per char; null when the peer closed first. */
    private fun readHead(ins: InputStream): String? {
        val out = ByteArrayOutputStream()
        var state = 0
        while (state < 4) {
            val b = ins.read()
            if (b < 0) return null
            out.write(b)
            state = when {
                b == '\r'.code -> if (state == 2) 3 else 1
                b == '\n'.code -> if (state == 1) 2 else if (state == 3 || state == 2) 4 else 0
                else -> 0
            }
            if (out.size() > MAX_HEAD) throw IOException("head too large")
        }
        return out.toString("ISO-8859-1")
    }

    private fun write(o: OutputStream, s: String) {
        o.write(s.toByteArray(Charsets.ISO_8859_1))
        o.flush()
    }

    private fun refuse(c: Socket, status: String) =
        write(c.getOutputStream(), "HTTP/1.1 $status\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")

    private fun lines(head: String) = head.split('\n').map { it.trimEnd('\r') }.filter { it.isNotEmpty() }

    private fun serve(c: Socket) {
        c.soTimeout = HEAD_TIMEOUT_MS
        val cin = c.getInputStream().buffered()
        val head = readHead(cin) ?: return
        val all = lines(head)
        val first = all.firstOrNull()?.split(' ') ?: return
        if (first.size != 3) return refuse(c, "400 Bad Request")
        val (method, target, version) = first
        var forward: String? = null  // the rewritten head of a plain http request
        val server: Socket
        try {
            if (method == "CONNECT") {
                server = connect(dest(target, 443))
            } else {
                require(target.startsWith("http://", ignoreCase = true))
                val rest = target.substring(7)
                val cut = rest.indexOfFirst { it == '/' || it == '?' || it == '#' }.let { if (it < 0) rest.length else it }
                val path = rest.substring(cut).let { if (it.startsWith("/")) it else "/$it" }
                server = connect(dest(rest.substring(0, cut), 80))
                forward = requestHead(method, path, version, all.drop(1))
            }
        } catch (_: GuardException) {
            return refuse(c, "403 Forbidden")
        } catch (_: IllegalArgumentException) {
            return refuse(c, "400 Bad Request")
        } catch (_: IOException) {
            return refuse(c, "502 Bad Gateway")
        }
        try {
            val last = java.util.concurrent.atomic.AtomicLong(System.nanoTime())
            c.soTimeout = TICK_MS
            server.soTimeout = TICK_MS
            if (forward == null) write(c.getOutputStream(), "HTTP/1.1 200 Connection established\r\n\r\n")
            else write(server.getOutputStream(), forward)
            pool.execute {
                try { pipe(cin, server.getOutputStream(), last) } catch (_: IOException) { } finally {
                    close(server); close(c)
                }
            }
            val sin = server.getInputStream().buffered()
            if (forward != null) responseHead(sin, c.getOutputStream(), last)
            pipe(sin, c.getOutputStream(), last)
        } finally {
            close(server)
        }
    }

    private fun isUpgrade(headers: List<String>) = headers.any { it.startsWith("upgrade:", ignoreCase = true) }

    private fun hopByHop(line: String) = line.substringBefore(':').trim().lowercase().let {
        it == "connection" || it == "proxy-connection" || it == "keep-alive" || it == "proxy-authorization" ||
            it == "proxy-authenticate"
    }

    /** One request per connection: the next one may be for another host and must be checked again. */
    private fun requestHead(method: String, path: String, version: String, headers: List<String>): String =
        "$method $path $version\r\n" + headers.filterNot { hopByHop(it) }.joinToString("") { "$it\r\n" } +
            (if (isUpgrade(headers)) "Connection: Upgrade\r\n" else "Connection: close\r\n") + "\r\n"

    /** Tell the client that this connection ends with this answer. */
    private fun responseHead(sin: InputStream, out: OutputStream, last: java.util.concurrent.atomic.AtomicLong) {
        while (true) {
            var head: String? = null
            while (head == null) {
                try {
                    head = readHead(sin) ?: return
                } catch (e: SocketTimeoutException) {
                    // A slow server; a head cut in two by the pause is not recoverable and ends in an error.
                    if (System.nanoTime() - last.get() > IDLE_NS) throw e
                }
            }
            last.set(System.nanoTime())
            val all = lines(head)
            val code = all.firstOrNull()?.split(' ')?.getOrNull(1)?.toIntOrNull() ?: throw IOException("bad answer")
            if (code == 101) return write(out, head)
            if (code in 100..199) { write(out, head); continue }
            // 407 from a web server would look like a request of this proxy for a password.
            val status = if (code == 407) "HTTP/1.1 502 Bad Gateway" else all[0]
            return write(out, "$status\r\n" + all.drop(1).filterNot { hopByHop(it) }.joinToString("") { "$it\r\n" } +
                "Connection: close\r\n\r\n")
        }
    }

    /** Copy until the end of the stream, or until neither direction has moved for a long time. */
    private fun pipe(ins: InputStream, out: OutputStream, last: java.util.concurrent.atomic.AtomicLong) {
        val buf = ByteArray(16384)
        while (true) {
            val n = try { ins.read(buf) } catch (e: SocketTimeoutException) {
                if (System.nanoTime() - last.get() > IDLE_NS) throw e
                continue
            }
            if (n < 0) return
            out.write(buf, 0, n)
            out.flush()
            last.set(System.nanoTime())
        }
    }
}
