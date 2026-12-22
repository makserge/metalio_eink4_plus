package com.einkproxy

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest

object ImageProxy {
    private const val MAX_BYTES = 10 * 1024 * 1024
    private const val CACHE_LIMIT = 60L * 1024 * 1024

    fun fetch(ctx: Context, url: String, w: Int, bits: Int): ByteArray {
        val u = Guard.check(url)  // throws GuardException
        val dir = File(ctx.cacheDir, "img").apply { mkdirs() }
        val key = sha1("$url|$w|$bits")
        val f = File(dir, "$key.png")
        if (f.exists()) { f.setLastModified(System.currentTimeMillis()); return f.readBytes() }

        val raw = download(u.url)
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeByteArray(raw, 0, raw.size, bounds)
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) throw IOException("cannot decode image")
        var sample = 1
        while (bounds.outWidth / (sample * 2) >= w) sample *= 2
        val opts = BitmapFactory.Options().apply { inSampleSize = sample }
        var bmp = BitmapFactory.decodeByteArray(raw, 0, raw.size, opts) ?: throw IOException("cannot decode image")
        if (bmp.width > w) {
            val th = maxOf(1, bmp.height * w / bmp.width)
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
        try { f.writeBytes(png); trim(dir) } catch (_: IOException) { }
        return png
    }

    private fun download(start: String): ByteArray {
        var cur = start
        repeat(6) {
            val target = Guard.check(cur)
            val c = URL(target.url).openConnection() as HttpURLConnection
            try {
                c.instanceFollowRedirects = false
                c.connectTimeout = 8000
                c.readTimeout = 15000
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
                    }
                }
                return out.toByteArray()
            } finally {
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
