package com.einkproxy

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.net.HttpURLConnection
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Proxy
import java.net.URL
import java.security.MessageDigest
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.Callable
import java.util.concurrent.ExecutionException
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.ScheduledThreadPoolExecutor
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException

object ImageProxy {
    private const val MAX_BYTES = 10 * 1024 * 1024
    private const val CACHE_LIMIT = 60L * 1024 * 1024
    private const val MAX_SOURCE_PIXELS = 40_000_000L
    private const val MAX_OUT_PIXELS = 4_000_000L
    private const val TOTAL_MS = 20_000L  // download, decode and waiting for a free worker

    // Two images are fetched and decoded at a time, a few more wait; this bounds the memory.
    private val workers = ThreadPoolExecutor(2, 2, 30, TimeUnit.SECONDS, ArrayBlockingQueue(16))
        .apply { allowCoreThreadTimeOut(true) }
    private val watchdog = ScheduledThreadPoolExecutor(1).apply { removeOnCancelPolicy = true }

    private fun now() = System.nanoTime() / 1_000_000

    fun fetch(ctx: Context, url: String, w: Int, bits: Int): ByteArray {
        val u = Guard.check(url)  // throws GuardException
        val dir = File(ctx.cacheDir, "img").apply { mkdirs() }
        val key = sha1("$url|$w|$bits")
        val f = File(dir, "$key.png")
        if (f.exists()) { f.setLastModified(System.currentTimeMillis()); return f.readBytes() }

        val deadline = now() + TOTAL_MS
        val task = try {
            workers.submit(Callable { render(u.url, w, bits, deadline, dir, f) })
        } catch (_: RejectedExecutionException) {
            throw SlowException("proxy is busy")
        }
        try {
            return task.get(TOTAL_MS, TimeUnit.MILLISECONDS)
        } catch (_: TimeoutException) {
            task.cancel(false)
            workers.purge()
            throw SlowException("image took too long")
        } catch (e: ExecutionException) {
            if (e.cause is OutOfMemoryError) throw IOException("image too large")
            throw e.cause ?: e
        }
    }

    private fun render(url: String, w: Int, bits: Int, deadline: Long, dir: File, f: File): ByteArray {
        val raw = download(url, deadline)
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeByteArray(raw, 0, raw.size, bounds)
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) throw IOException("cannot decode image")
        val sw = bounds.outWidth.toLong()
        val sh = bounds.outHeight.toLong()
        if (sw * sh > MAX_SOURCE_PIXELS) throw IOException("image too large")
        var sample = 1
        // Down to the wanted width, and further for very tall pictures.
        while (sw / (sample * 2) >= w || (sw / sample) * (sh / sample) > MAX_OUT_PIXELS) sample *= 2
        val opts = BitmapFactory.Options().apply { inSampleSize = sample }
        var bmp = BitmapFactory.decodeByteArray(raw, 0, raw.size, opts) ?: throw IOException("cannot decode image")
        if (bmp.width > w) {
            val th = maxOf(1L, bmp.height.toLong() * w / bmp.width).toInt()
            val s = Bitmap.createScaledBitmap(bmp, w, th, true)
            if (s !== bmp) bmp.recycle()
            bmp = s
        }
        val bw = bmp.width
        val bh = bmp.height
        val px = IntArray(bw * bh)
        bmp.getPixels(px, 0, bw, 0, 0, bw, bh)
        bmp.recycle()
        val levels = Png.floyd16(Png.gray(px), bw, bh)
        val png = Png.encode(levels, bw, bh, bits)
        try { store(f, png); trim(dir) } catch (_: IOException) { }
        return png
    }

    /** Only a complete file gets the cache name: fetch() serves whatever it finds there. */
    private fun store(f: File, data: ByteArray) {
        val tmp = File.createTempFile("new", ".tmp", f.parentFile)
        try {
            tmp.writeBytes(data)
            if (!tmp.renameTo(f)) throw IOException("cannot store image")
        } finally {
            tmp.delete()  // no-op after a successful rename
        }
    }

    private fun download(start: String, deadline: Long): ByteArray {
        // The connection goes to the address that the guard proxy has checked, not to a second name lookup.
        val proxy = Proxy(Proxy.Type.HTTP, InetSocketAddress(InetAddress.getByAddress(byteArrayOf(127, 0, 0, 1)), Egress.port()))
        var cur = start
        repeat(6) {
            val target = Guard.check(cur)
            val left = deadline - now()
            if (left <= 0) throw IOException("image took too long")
            val c = URL(target.url).openConnection(proxy) as HttpURLConnection
            // A server that sends one byte at a time never hits the read timeout.
            val kill = watchdog.schedule({ c.disconnect() }, left, TimeUnit.MILLISECONDS)
            try {
                c.instanceFollowRedirects = false
                c.connectTimeout = minOf(8000L, left).toInt()
                c.readTimeout = minOf(10_000L, left).toInt()
                c.setRequestProperty("User-Agent", "Mozilla/5.0 (Linux; Android 13) EinkProxy/$APP_VERSION")
                c.setRequestProperty("Accept", "image/*")
                val code = c.responseCode
                if (code in 300..399) {
                    val loc = c.getHeaderField("Location") ?: throw IOException("redirect without location")
                    cur = URL(URL(target.url), loc).toString()
                    return@repeat
                }
                if (code != 200) throw IOException("upstream status $code")
                val out = ByteArrayOutputStream()
                val buf = ByteArray(16384)
                c.inputStream.use { ins ->
                    while (true) {
                        val n = ins.read(buf)
                        if (n < 0) break
                        out.write(buf, 0, n)
                        if (out.size() > MAX_BYTES) throw IOException("image too large")
                        if (now() > deadline) throw IOException("image took too long")
                    }
                }
                return out.toByteArray()
            } finally {
                kill.cancel(false)
                c.disconnect()
            }
        }
        throw IOException("too many redirects")
    }

    private fun trim(dir: File) {
        val files = dir.listFiles() ?: return
        var total = files.sumOf { it.length() }
        if (total <= CACHE_LIMIT) return
        for (f in files.sortedBy { it.lastModified() }) {
            total -= f.length()
            f.delete()
            if (total <= CACHE_LIMIT * 3 / 4) break
        }
    }

    private fun sha1(s: String) =
        MessageDigest.getInstance("SHA-1").digest(s.toByteArray()).joinToString("") { "%02x".format(it) }
}
