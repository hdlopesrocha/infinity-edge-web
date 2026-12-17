package com.infinityedge.game

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.util.zip.GZIPInputStream
import java.util.zip.GZIPOutputStream

/**
 * Game-channel framing helpers for the native multiplayer transport. Mirrors
 * src/game/net.ts + src/game/mp/voice.ts wire formats:
 *   version=1 | flags(bit0 gzip) | u16le type | u32le payload length | payload
 * and voice PCM `[u8 speaker][i16 little-endian samples...]`.
 */
object MpProtocol {
    const val PROTOCOL_VERSION = 1
    const val FLAG_GZIP = 0x01
    const val HEADER_SIZE = 8
    const val GZIP_THRESHOLD = 256

    const val MSG_AUTH = 120
    const val MSG_VOICE = 121
    const val MSG_ROOM = 122
    const val MSG_LEAVE = 112

    data class Frame(val type: Int, val payload: ByteArray)

    private fun gzip(data: ByteArray): ByteArray {
        val out = ByteArrayOutputStream()
        GZIPOutputStream(out).use { it.write(data) }
        return out.toByteArray()
    }

    private fun gunzip(data: ByteArray): ByteArray {
        GZIPInputStream(ByteArrayInputStream(data)).use { input ->
            val out = ByteArrayOutputStream()
            input.copyTo(out)
            return out.toByteArray()
        }
    }

    fun encodeFrame(type: Int, payload: ByteArray, compress: Boolean = false): ByteArray {
        var body = payload
        var flags = 0
        if (compress && payload.size >= GZIP_THRESHOLD) {
            val gz = gzip(payload)
            if (gz.size < payload.size) {
                body = gz
                flags = FLAG_GZIP
            }
        }
        val out = ByteArray(HEADER_SIZE + body.size)
        out[0] = PROTOCOL_VERSION.toByte()
        out[1] = flags.toByte()
        out[2] = (type and 0xff).toByte()
        out[3] = ((type ushr 8) and 0xff).toByte()
        val len = body.size
        out[4] = (len and 0xff).toByte()
        out[5] = ((len ushr 8) and 0xff).toByte()
        out[6] = ((len ushr 16) and 0xff).toByte()
        out[7] = ((len ushr 24) and 0xff).toByte()
        System.arraycopy(body, 0, out, HEADER_SIZE, body.size)
        return out
    }

    fun encodeRoomJson(json: String): ByteArray = encodeFrame(MSG_ROOM, json.toByteArray(Charsets.UTF_8))

    fun encodeAuthJson(json: String): ByteArray = encodeFrame(MSG_AUTH, json.toByteArray(Charsets.UTF_8))

    fun decodeFrame(bytes: ByteArray): Frame? {
        if (bytes.size < HEADER_SIZE) return null
        if ((bytes[0].toInt() and 0xff) != PROTOCOL_VERSION) return null
        val flags = bytes[1].toInt() and 0xff
        val type = (bytes[2].toInt() and 0xff) or ((bytes[3].toInt() and 0xff) shl 8)
        val len = (bytes[4].toInt() and 0xff) or
            ((bytes[5].toInt() and 0xff) shl 8) or
            ((bytes[6].toInt() and 0xff) shl 16) or
            ((bytes[7].toInt() and 0xff) shl 24)
        if (len < 0 || bytes.size < HEADER_SIZE + len) return null
        val framed = bytes.copyOfRange(HEADER_SIZE, HEADER_SIZE + len)
        val payload = if ((flags and FLAG_GZIP) != 0) {
            try { gunzip(framed) } catch (_: Exception) { return null }
        } else framed
        return Frame(type, payload)
    }

    /** Encodes `[u8 speaker][i16le samples]` for GameMsg.Voice. */
    fun encodeVoice(speaker: Int, pcm: ShortArray): ByteArray {
        val payload = ByteArray(1 + pcm.size * 2)
        payload[0] = (speaker.coerceIn(0, 255)).toByte()
        for (i in pcm.indices) {
            val v = pcm[i].toInt()
            payload[1 + i * 2] = (v and 0xff).toByte()
            payload[2 + i * 2] = ((v shr 8) and 0xff).toByte()
        }
        return encodeFrame(MSG_VOICE, payload)
    }

    /** Decodes a voice payload; null for malformed frames. */
    fun decodeVoicePayload(payload: ByteArray): Pair<Int, ShortArray>? {
        if (payload.size < 3 || payload.size % 2 == 0) return null
        val n = (payload.size - 1) / 2
        val pcm = ShortArray(n)
        for (i in 0 until n) {
            val lo = payload[1 + i * 2].toInt() and 0xff
            val hi = payload[2 + i * 2].toInt()
            pcm[i] = (lo or (hi shl 8)).toShort()
        }
        return Pair(payload[0].toInt() and 0xff, pcm)
    }

    /** Linear-interpolation resample of 16-bit PCM (mirrors voice.ts). */
    fun resamplePcm16(input: ShortArray, fromRate: Int, toRate: Int): ShortArray {
        if (input.isEmpty() || fromRate == toRate) return input.copyOf()
        if (fromRate <= 0 || toRate <= 0) return ShortArray(0)
        val length = maxOf(1, Math.round(input.size.toDouble() * toRate / fromRate).toInt())
        val out = ShortArray(length)
        val step = fromRate.toDouble() / toRate
        val last = input.size - 1
        for (i in 0 until length) {
            val pos = i * step
            val i0 = minOf(pos.toInt(), last)
            val i1 = minOf(i0 + 1, last)
            val t = pos - i0
            out[i] = Math.round(input[i0] * (1.0 - t) + input[i1] * t).toInt().toShort()
        }
        return out
    }

    fun rmsLevel(input: ShortArray): Float {
        if (input.isEmpty()) return 0f
        var sum = 0.0
        for (s in input) {
            val v = s / 32768.0
            sum += v * v
        }
        return minOf(1.0, Math.sqrt(sum / input.size)).toFloat()
    }
}
