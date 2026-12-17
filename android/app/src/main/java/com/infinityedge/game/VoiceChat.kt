package com.infinityedge.game

import android.annotation.SuppressLint
import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.AudioTrack
import android.media.MediaRecorder
import android.os.Build
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Android push-to-talk adapter for the WebRTC voice channel: captures 16 kHz
 * mono PCM from AudioRecord and plays received `[speaker][i16le]` frames over
 * an AudioTrack. Platform boundary only; the wire format lives in MpProtocol.
 */
class VoiceChat(private val context: Context) {
    companion object {
        const val SAMPLE_RATE = 16000
        private const val FRAME_SAMPLES = 1024 // 64 ms
        private const val MAX_BACKLOG_BYTES = SAMPLE_RATE * 2 / 4 // 250 ms
    }

    private val active = AtomicBoolean(false)
    @Volatile private var record: AudioRecord? = null
    @Volatile private var captureThread: Thread? = null
    @Volatile private var level = 0f
    @Volatile var onFrame: ((ShortArray) -> Unit)? = null

    private val tracks = ConcurrentHashMap<Int, AudioTrack>()
    private val backlog = ConcurrentHashMap<Int, Int>()

    fun enabled(): Boolean = active.get()
    fun level(): Float = if (active.get()) level else 0f

    @SuppressLint("MissingPermission")
    fun enable(): Boolean {
        if (active.get()) return true
        return try {
            val min = AudioRecord.getMinBufferSize(
                SAMPLE_RATE, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT)
            if (min <= 0) return false
            val bufSize = maxOf(min, FRAME_SAMPLES * 2 * 2)
            val rec = AudioRecord(
                MediaRecorder.AudioSource.VOICE_COMMUNICATION,
                SAMPLE_RATE, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT, bufSize)
            if (rec.state != AudioRecord.STATE_INITIALIZED) {
                rec.release()
                return false
            }
            record = rec
            active.set(true)
            level = 0f
            rec.startRecording()
            val thread = Thread({
                val buf = ShortArray(FRAME_SAMPLES)
                while (active.get()) {
                    val n = try { rec.read(buf, 0, buf.size) } catch (_: Throwable) { -1 }
                    if (n <= 0) {
                        if (!active.get()) break
                        Thread.sleep(10)
                        continue
                    }
                    val chunk = buf.copyOf(n)
                    level = MpProtocol.rmsLevel(chunk)
                    try { onFrame?.invoke(chunk) } catch (_: Throwable) { }
                }
                level = 0f
            }, "ie-voice-capture").also { it.isDaemon = true }
            captureThread = thread
            thread.start()
            true
        } catch (_: Throwable) {
            disable()
            false
        }
    }

    fun disable() {
        active.set(false)
        try { record?.stop() } catch (_: Throwable) { }
        val t = captureThread
        if (t != null && t !== Thread.currentThread()) {
            try { t.join(300) } catch (_: InterruptedException) { Thread.currentThread().interrupt() }
        }
        try { record?.release() } catch (_: Throwable) { }
        record = null
        captureThread = null
        level = 0f
    }

    fun play(speaker: Int, pcm: ShortArray) {
        if (pcm.isEmpty() || pcm.size > SAMPLE_RATE) return
        try {
            val bytes = pcm.size * 2
            val prev = backlog.getOrDefault(speaker, 0)
            // Latency cap per speaker: drop the oldest frames once over budget
            // (AudioTrack flush is coarse; keep it bounded by skipping new data).
            if (prev > MAX_BACKLOG_BYTES) {
                backlog[speaker] = 0
                return
            }
            val track = tracks.getOrPut(speaker) { createTrack() }
            val data = ByteArray(bytes)
            for (i in pcm.indices) {
                val v = pcm[i].toInt()
                data[i * 2] = (v and 0xff).toByte()
                data[i * 2 + 1] = ((v shr 8) and 0xff).toByte()
            }
            val written = track.write(data, 0, data.size, AudioTrack.WRITE_NON_BLOCKING)
            if (written > 0) backlog[speaker] = maxOf(0, prev + written - SAMPLE_RATE * 2 * 64 / 1000)
            if (track.playState != AudioTrack.PLAYSTATE_PLAYING) track.play()
        } catch (_: Throwable) { }
    }

    private fun createTrack(): AudioTrack {
        val min = AudioTrack.getMinBufferSize(
            SAMPLE_RATE, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT)
        val attrs = AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
            .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
            .build()
        val track = AudioTrack.Builder()
            .setAudioAttributes(attrs)
            .setAudioFormat(AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(SAMPLE_RATE)
                .setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                .build())
            .setBufferSizeInBytes(maxOf(min, SAMPLE_RATE * 2 / 2))
            .setTransferMode(AudioTrack.MODE_STREAM)
            .build()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) track.play()
        return track
    }

    fun clear() {
        for ((_, t) in tracks) {
            try { t.stop() } catch (_: Throwable) { }
            try { t.release() } catch (_: Throwable) { }
        }
        tracks.clear()
        backlog.clear()
    }

    fun dispose() {
        disable()
        clear()
        onFrame = null
    }
}
