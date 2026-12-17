package com.infinityedge.game

import android.os.Bundle
import android.view.WindowManager
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.google.androidgamesdk.GameActivity

/**
 * Native game host. GameActivity owns the ANativeWindow surface + full input
 * and lifecycle integration; it loads libinfinityedge.so (manifest
 * android.app.lib_name) whose android_main() drives the shared C++ engine and
 * Vulkan renderer. No WebView is involved.
 */
class MainActivity : GameActivity() {
    private external fun nativeInitAudio()

    init {
        System.loadLibrary("infinityedge")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        AudioEngine.init(applicationContext)
        runCatching { nativeInitAudio() }
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        applyImmersiveMode()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) applyImmersiveMode()
    }

    /** Edge-to-edge game surface: hide status + navigation bars (swipe reveals). */
    private fun applyImmersiveMode() {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        WindowInsetsControllerCompat(window, window.decorView).apply {
            hide(WindowInsetsCompat.Type.systemBars())
            systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }
}
