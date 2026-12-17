package com.infinityedge.game

import android.content.Context
import android.content.res.AssetFileDescriptor
import android.media.AudioAttributes
import android.media.MediaPlayer
import android.media.SoundPool
import android.util.Log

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
        try {
            music?.setVolume(musicVolume, musicVolume)
        } catch (_: Throwable) {
        }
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
            mp.isLooping = true
            mp.setVolume(musicVolume, musicVolume)
            mp.setOnPreparedListener { player ->
                musicPreparing = false
                try {
                    player.start()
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
        try { music?.release() } catch (_: Throwable) { }
        music = null
        musicPreparing = false
        musicStarted = false
        startMusic()
    }

    @JvmStatic
    fun pauseMusic(paused: Boolean) {
        val mp = music ?: return
        try {
            if (paused) {
                if (mp.isPlaying) mp.pause()
            } else if (musicStarted && !musicPreparing) {
                if (!mp.isPlaying) mp.start()
            }
        } catch (_: Throwable) {
        }
    }
}
