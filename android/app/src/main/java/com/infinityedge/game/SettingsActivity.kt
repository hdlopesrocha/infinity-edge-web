package com.infinityedge.game

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.layout.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/**
 * OS-level diagnostics/settings host in Jetpack Compose. The in-game menus,
 * HUD and overlays remain part of the native game engine; this Activity only
 * surfaces device/Vulkan capability and engine info at the OS boundary.
 */
class SettingsActivity : ComponentActivity() {
    private external fun nativeDeviceInfo(): String

    companion object {
        init { System.loadLibrary("infinityedge") }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val info = runCatching { nativeDeviceInfo() }.getOrDefault("native library unavailable")
        setContent {
            MaterialTheme {
                Surface(modifier = Modifier.fillMaxSize()) {
                    Column(modifier = Modifier.fillMaxSize().padding(24.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
                        Text("Infinity Edge — Native Android", style = MaterialTheme.typography.headlineSmall)
                        Text("Engine / Vulkan diagnostics", style = MaterialTheme.typography.titleMedium)
                        Text(info, fontFamily = FontFamily.Monospace, fontSize = 13.sp)
                        Spacer(Modifier.height(8.dp))
                        Button(onClick = { finish() }, modifier = Modifier.align(Alignment.End)) {
                            Text("Back")
                        }
                    }
                }
            }
        }
    }
}
