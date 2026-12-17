package com.infinityedge.game

/** Pure audio-focus/lifecycle policy shared by AudioEngine and its unit tests. */
object AudioFocusPolicy {
    const val DUCK_FACTOR = 0.25f

    @JvmStatic
    fun shouldPlay(musicStarted: Boolean, preparing: Boolean, lifecyclePaused: Boolean, focusPaused: Boolean): Boolean =
        musicStarted && !preparing && !lifecyclePaused && !focusPaused

    @JvmStatic
    fun volume(base: Float, ducked: Boolean): Float =
        base.coerceIn(0f, 1f) * (if (ducked) DUCK_FACTOR else 1f)
}
