package com.infinityedge.game

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AudioFocusPolicyTest {
    @Test fun playsOnlyWhenStartedPreparedAndUnpaused() {
        assertTrue(AudioFocusPolicy.shouldPlay(true, false, false, false))
        assertFalse(AudioFocusPolicy.shouldPlay(false, false, false, false))
        assertFalse(AudioFocusPolicy.shouldPlay(true, true, false, false))
        assertFalse(AudioFocusPolicy.shouldPlay(true, false, true, false))
        assertFalse(AudioFocusPolicy.shouldPlay(true, false, false, true))
    }

    @Test fun ducksVolumeForTransientCanDuck() {
        assertEquals(0.5f, AudioFocusPolicy.volume(0.5f, false), 0.0001f)
        assertEquals(0.125f, AudioFocusPolicy.volume(0.5f, true), 0.0001f)
        assertEquals(1f, AudioFocusPolicy.volume(2f, false), 0.0001f)
    }
}
