package com.infinityedge.game

import com.google.androidgamesdk.GameActivity

/**
 * Native game host. GameActivity owns the ANativeWindow surface + full input
 * and lifecycle integration; it loads libinfinityedge.so (manifest
 * android.app.lib_name) whose android_main() drives the shared C++ engine and
 * Vulkan renderer. No WebView is involved.
 */
class MainActivity : GameActivity() {
    init {
        System.loadLibrary("infinityedge")
    }
}
