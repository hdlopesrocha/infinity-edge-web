package com.infinityedge.game

import android.content.Context
import android.content.res.AssetFileDescriptor
import android.media.AudioAttributes
import android.media.AudioManager
import android.media.MediaPlayer
import android.media.SoundPool
import android.media.audiofx.Visualizer
import android.util.Log
import kotlin.math.abs
import kotlin.math.hypot

/**
 * Native audio output: SoundPool for short SFX/voice cues and MediaPlayer for
 * the looping soundtrack, both loaded from the shared assets (assets/sounds).
 * Called from the C++ engine through JNI; audio output is a platform boundary.
 */
object AudioEngine {
    private const val TAG = "InfinityEdge"
    private var soundPool: SoundPool? = null
    private var context: Context? = null
    private val soundIds = HashMap<String, Int>()
    private var music: MediaPlayer? = null
    private var musicVolume = 0.5f
    private var musicStarted = false
    private var musicPreparing = false
    private var visualizer: Visualizer? = null
    @Volatile private var visualizerLastMs = 0L
    @Volatile private var visualizerDataLogged = false
    @Volatile private var levelsStarted = false
    @Volatile private var lifecyclePaused = false
    @Volatile private var focusPaused = false
    @Volatile private var focusDucked = false

    private external fun nativeSetMusicLevels(energy: Float, bass: Float)

    private val preload = listOf(
        "absorbSound", "addonSound", "bulletSound", "button", "closeExplosion",
        "CriticalDamage", "EnemyTeamHasTheFlag", "EnemyTeamRecoveredTheFlag",
        "farExplosion", "hitSound", "IncomingHomingMissile", "LeavingFieldOfBattle",
        "MissileIncoming", "missileSound", "NewEnemyWave", "ObjectiveCompleted",
        "OurFlagWasStolen", "OurTeamHasTheFlag", "OurTeamRecoveredTheFlag",
        "TargetAquired", "Teleported", "Warning", "Welcome", "YouLost",
        "YouWereTeleported",
    )

    @JvmStatic
    fun init(ctx: Context) {
        if (soundPool != null) return
        context = ctx.applicationContext
        try {
            val attrs = AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_GAME)
                .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
                .build()
            val pool = SoundPool.Builder()
                .setMaxStreams(16)
                .setAudioAttributes(attrs)
                .build()
            soundPool = pool
            for (name in preload) loadSound(pool, name)
            startLevelsThread()
            Log.i(TAG, "AudioEngine ready: ${soundIds.size} cues")
        } catch (e: Throwable) {
            Log.w(TAG, "SoundPool init failed: ${e.message}")
        }
    }

    private fun loadSound(pool: SoundPool, name: String): Int {
        soundIds[name]?.let { return it }
        val ctx = context ?: return -1
        return try {
            ctx.assets.openFd("assets/sounds/$name.mp3").use { afd ->
                val id = pool.load(afd, 1)
                soundIds[name] = id
                id
            }
        } catch (e: Throwable) {
            Log.w(TAG, "sound load failed $name: ${e.message}")
            -1
        }
    }

    @JvmStatic
    fun playSfx(name: String, volume: Float, pan: Float) {
        val pool = soundPool ?: return
        val id = loadSound(pool, name)
        if (id < 0) return
        val v = volume.coerceIn(0f, 1f)
        val p = pan.coerceIn(-1f, 1f)
        val left = v * (if (p > 0f) 1f - p else 1f)
        val right = v * (if (p < 0f) 1f + p else 1f)
        try {
            pool.play(id, left, right, 1, 0, 1f)
        } catch (_: Throwable) {
        }
    }

    @JvmStatic
    fun setMusicVolume(volume: Float) {
        musicVolume = volume.coerceIn(0f, 1f)
        applyMusicState()
    }

    @JvmStatic
    fun startMusic() {
        if (musicStarted) return
        musicStarted = true
        val ctx = context ?: return
        if (music != null) return
        try {
            val attrs = AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_GAME)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                .build()
            val mp = MediaPlayer()
            mp.setAudioAttributes(attrs)
            val custom = ctx.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)
                .getString("music_path", "") ?: ""
            var usedCustom = false
            if (custom.isNotEmpty()) {
                val f = java.io.File(custom)
                if (f.exists() && f.length() > 0) {
                    try {
                        mp.setDataSource(f.absolutePath)
                        usedCustom = true
                    } catch (e: Throwable) {
                        Log.w(TAG, "custom music open failed: ${e.message}")
                    }
                }
            }
            if (!usedCustom) {
                ctx.assets.openFd("assets/sounds/sound.mp3").use { afd: AssetFileDescriptor ->
                    mp.setDataSource(afd.fileDescriptor, afd.startOffset, afd.length)
                }
            }
            if (usedCustom) {
                Log.i(TAG, "music source: custom ${custom.substringAfterLast('/')}")
            } else {
                Log.i(TAG, "music source: default soundtrack")
            }
            mp.isLooping = true
            mp.setVolume(musicVolume, musicVolume)
            mp.setOnPreparedListener { player ->
                musicPreparing = false
                try {
                    attachVisualizer(player.audioSessionId)
                    applyMusicState()
                    Log.i(TAG, "music started (volume=$musicVolume)")
                } catch (_: Throwable) {
                }
            }
            mp.setOnErrorListener { _, what, extra ->
                Log.w(TAG, "music error $what/$extra")
                true
            }
            musicPreparing = true
            mp.prepareAsync()
            music = mp
        } catch (e: Throwable) {
            Log.w(TAG, "music failed: ${e.message}")
        }
    }

    /** Recreate the MediaPlayer after the user picked/reset a custom track. */
    @JvmStatic
    fun reloadMusic() {
        releaseVisualizer()
        try { music?.release() } catch (_: Throwable) { }
        music = null
        musicPreparing = false
        musicStarted = false
        startMusic()
    }

    /** Native lifecycle pause (APP_CMD_PAUSE / APP_CMD_RESUME). */
    @JvmStatic
    fun pauseMusic(paused: Boolean) {
        lifecyclePaused = paused
        applyMusicState()
    }

    /** Android audio focus changes (calls, other media apps, ducking). */
    @JvmStatic
    fun onAudioFocusChange(focusChange: Int) {
        when (focusChange) {
            AudioManager.AUDIOFOCUS_GAIN -> {
                focusPaused = false
                focusDucked = false
            }
            AudioManager.AUDIOFOCUS_LOSS, AudioManager.AUDIOFOCUS_LOSS_TRANSIENT -> {
                focusPaused = true
                focusDucked = false
            }
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
                focusDucked = true
            }
            else -> return
        }
        Log.i(TAG, "audio focus change=$focusChange paused=$focusPaused ducked=$focusDucked")
        applyMusicState()
    }

    @JvmStatic
    fun resetAudioFocus() {
        focusPaused = false
        focusDucked = false
        applyMusicState()
    }

    @Synchronized
    private fun applyMusicState() {
        val mp = music ?: return
        try {
            val level = AudioFocusPolicy.volume(musicVolume, focusDucked)
            mp.setVolume(level, level)
            val shouldPlay = AudioFocusPolicy.shouldPlay(musicStarted, musicPreparing, lifecyclePaused, focusPaused)
            if (shouldPlay) {
                if (!mp.isPlaying) mp.start()
            } else if (mp.isPlaying) {
                mp.pause()
            }
        } catch (_: Throwable) {
        }
    }

    private fun pushLevels(energy: Float, bass: Float) {
        try { nativeSetMusicLevels(energy.coerceIn(0f, 1f), bass.coerceIn(0f, 1f)) } catch (_: Throwable) { }
    }

    private fun releaseVisualizer() {
        val v = visualizer
        visualizer = null
        if (v != null) {
            try { v.setEnabled(false) } catch (_: Throwable) { }
            try { v.release() } catch (_: Throwable) { }
        }
    }

    /** Attaches a Visualizer to the MediaPlayer audio session and feeds the
     *  native party-mode beat tracker with normalized full-band + bass energy. */
    private fun attachVisualizer(sessionId: Int) {
        releaseVisualizer()
        visualizerDataLogged = false
        if (sessionId <= 0) return
        try {
            val v = Visualizer(sessionId)
            val range = Visualizer.getCaptureSizeRange()
            var size = range[1]
            // Capture size must be a power of two; Android's max already is.
            if (size <= 0) size = 1024
            v.captureSize = size
            val rate = Visualizer.getMaxCaptureRate()
            v.setDataCaptureListener(object : Visualizer.OnDataCaptureListener {
                override fun onWaveFormDataCapture(visualizer: Visualizer?, waveform: ByteArray?, samplingRate: Int) { }
                override fun onFftDataCapture(visualizer: Visualizer?, fft: ByteArray?, samplingRate: Int) {
                    if (fft == null || fft.size < 8) return
                    val n = fft.size
                    val half = n / 2
                    val sampleHz = samplingRate / 1000.0
                    val binHz = if (n > 0) sampleHz / n else 1.0
                    val bassMaxBin = (250.0 / maxOf(1.0, binHz)).toInt().coerceIn(1, half - 1)
                    var total = 0.0
                    var totalCount = 0
                    var bassSum = 0.0
                    var bassCount = 0
                    for (k in 1 until half) {
                        val re = fft[2 * k].toDouble() / 128.0
                        val im = fft[2 * k + 1].toDouble() / 128.0
                        val mag = minOf(1.0, hypot(re, im))
                        total += mag
                        totalCount++
                        if (k <= bassMaxBin) {
                            bassSum += mag
                            bassCount++
                        }
                    }
                    val energy = if (totalCount > 0) (total / totalCount).toFloat() else 0f
                    val bass = if (bassCount > 0) (bassSum / bassCount).toFloat() else 0f
                    if (energy > 0.0005f || bass > 0.0005f) {
                        visualizerLastMs = System.currentTimeMillis()
                        pushLevels(energy, bass)
                        if (!visualizerDataLogged) {
                            visualizerDataLogged = true
                            Log.i(TAG, "music visualizer data: energy=" + "%.3f".format(energy) +
                                " bass=" + "%.3f".format(bass) + " rate=" + samplingRate)
                        }
                    }
                }
            }, rate, false, true)
            v.enabled = true
            visualizer = v
            Log.i(TAG, "music visualizer attached (session=$sessionId, rate=$rate)")
        } catch (e: Throwable) {
            // RECORD_AUDIO not granted yet or the device has no output mix:
            // the levels thread falls back to a synthetic beat pulse.
            Log.i(TAG, "music visualizer unavailable: ${e.message}")
            releaseVisualizer()
        }
    }

    /** Pushes a synthetic rhythmic pulse when no Visualizer data is available
     *  (emulator -no-audio, denied RECORD_AUDIO, or missing audio effect). */
    private fun startLevelsThread() {
        if (levelsStarted) return
        levelsStarted = true
        Thread({
            while (true) {
                try {
                    Thread.sleep(40)
                    if (!musicStarted || musicPreparing) {
                        pushLevels(0f, 0f)
                        continue
                    }
                    val now = System.currentTimeMillis()
                    if (now - visualizerLastMs < 1000) continue
                    val playing = try { music?.isPlaying == true } catch (_: Throwable) { false }
                    if (!playing) {
                        pushLevels(0f, 0f)
                        continue
                    }
                    // 120 BPM kicked envelope as a visualisation fallback.
                    val t = (System.nanoTime() / 1_000_000_000.0)
                    val beatPhase = ((t % 0.5) / 0.5)
                    val kick = Math.exp(-beatPhase * 6.0)
                    val energy = (0.30 + 0.16 * (0.5 + 0.5 * Math.sin(t * 2.1))).toFloat()
                    val bass = (0.08 + 0.78 * kick).toFloat()
                    pushLevels(energy, bass)
                } catch (_: Throwable) {
                }
            }
        }, "ie-music-levels").also { it.isDaemon = true }.start()
    }
}
