package com.einkproxy

import java.io.ByteArrayOutputStream
import java.util.zip.CRC32
import java.util.zip.Deflater

/** Gray-level helpers and a minimal grayscale PNG encoder (bit depth 1, 4 or 8). */
object Png {
    /** ARGB pixels -> gray 0..255 (composited over white). */
    fun gray(px: IntArray): IntArray {
        val out = IntArray(px.size)
        for (i in px.indices) {
            val c = px[i]
            val a = c ushr 24
            val r = (c shr 16) and 255
            val g = (c shr 8) and 255
            val b = c and 255
            val y = (r * 299 + g * 587 + b * 114) / 1000
            out[i] = (y * a + 255 * (255 - a)) / 255
        }
        return out
    }

    /** Floyd-Steinberg to 16 levels. Returns levels 0..15 (0 black, 15 white). */
    fun floyd16(gray: IntArray, w: Int, h: Int): ByteArray {
        val out = ByteArray(w * h)
        var cur = FloatArray(w + 2)
        var nxt = FloatArray(w + 2)
        for (y in 0 until h) {
            java.util.Arrays.fill(nxt, 0f)
            for (x in 0 until w) {
                val v = gray[y * w + x] + cur[x + 1]
                val q = Math.round(v / 17f).coerceIn(0, 15)
                out[y * w + x] = q.toByte()
                val e = v - q * 17f
                cur[x + 2] += e * 7f / 16f
                nxt[x] += e * 3f / 16f
                nxt[x + 1] += e * 5f / 16f
                nxt[x + 2] += e * 1f / 16f
            }
            val t = cur; cur = nxt; nxt = t
        }
        return out
    }

    private val bayer = intArrayOf(0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5)

    /** Ordered (Bayer 4x4) dither to 16 levels; local, so frame diffs stay tight. */
    fun ordered16(gray: IntArray, w: Int, h: Int): ByteArray {
        val out = ByteArray(w * h)
        for (y in 0 until h) for (x in 0 until w) {
            val t = (bayer[(y and 3) * 4 + (x and 3)] - 7.5f) * (17f / 16f)
            out[y * w + x] = Math.round((gray[y * w + x] + t) / 17f).coerceIn(0, 15).toByte()
        }
        return out
    }

    /** Ordered dither to 1 bit: levels 0 or 1 (1 white). */
    fun ordered1(gray: IntArray, w: Int, h: Int): ByteArray {
        val out = ByteArray(w * h)
        for (y in 0 until h) for (x in 0 until w) {
            val th = (bayer[(y and 3) * 4 + (x and 3)] + 0.5f) * (255f / 16f)
            out[y * w + x] = if (gray[y * w + x] >= th) 1 else 0
        }
        return out
    }

    /** levels: 0..15 for bits 4/8, 0..1 for bits 1. */
    fun encode(levels: ByteArray, w: Int, h: Int, bits: Int): ByteArray {
        val rowBytes = (w * bits + 7) / 8
        val raw = ByteArray((rowBytes + 1) * h)
        for (y in 0 until h) {
            val o = y * (rowBytes + 1)
            raw[o] = 0
            for (x in 0 until w) {
                val v = levels[y * w + x].toInt()
                when (bits) {
                    8 -> raw[o + 1 + x] = (v * 17).toByte()
                    4 -> raw[o + 1 + x / 2] = (raw[o + 1 + x / 2].toInt() or (v shl (if (x % 2 == 0) 4 else 0))).toByte()
                    else -> raw[o + 1 + x / 8] = (raw[o + 1 + x / 8].toInt() or (v shl (7 - x % 8))).toByte()
                }
            }
        }
        val def = Deflater(6)
        def.setInput(raw)
        def.finish()
        val z = ByteArrayOutputStream()
        val buf = ByteArray(16384)
        while (!def.finished()) z.write(buf, 0, def.deflate(buf))
        def.end()

        val out = ByteArrayOutputStream()
        out.write(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A))
        val ihdr = ByteArrayOutputStream()
        writeInt(ihdr, w); writeInt(ihdr, h)
        ihdr.write(bits); ihdr.write(0); ihdr.write(0); ihdr.write(0); ihdr.write(0)
        chunk(out, "IHDR", ihdr.toByteArray())
        chunk(out, "IDAT", z.toByteArray())
        chunk(out, "IEND", ByteArray(0))
        return out.toByteArray()
    }

    private fun writeInt(o: ByteArrayOutputStream, v: Int) {
        o.write(v ushr 24); o.write(v ushr 16); o.write(v ushr 8); o.write(v)
    }

    private fun chunk(o: ByteArrayOutputStream, type: String, data: ByteArray) {
        writeInt(o, data.size)
        val t = type.toByteArray(Charsets.US_ASCII)
        o.write(t); o.write(data)
        val crc = CRC32()
        crc.update(t); crc.update(data)
        writeInt(o, crc.value.toInt())
    }
}
