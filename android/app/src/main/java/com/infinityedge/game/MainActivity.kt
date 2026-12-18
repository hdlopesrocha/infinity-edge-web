package com.infinityedge.game

import android.annotation.TargetApi
import android.content.Context
import android.content.Intent
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.os.Build
import android.os.Bundle
import android.os.PowerManager
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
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
 *
 * Platform adapters hosted here (outside the render loop): Android Keystore
 * backed Nostr/NWC secrets, Nostr relays + wallet/shop/social services, native
 * text input dialogs, gamepad axes/buttons and the rotation-vector sensor used
 * by the gyro/VR camera path.
 */
class MainActivity : GameActivity(), SensorEventListener {
    private external fun nativeInitAudio()
    private external fun nativeSetGamepad(lx: Float, ly: Float, rx: Float, ry: Float,
                                          rt: Float, buttons: Int, hatX: Float, hatY: Float)
    private external fun nativeSetOrientation(yaw: Float, pitch: Float, roll: Float, tracking: Boolean)
    private external fun nativeSetThermalStatus(status: Int)
    private external fun nativeTrimMemory(level: Int)
    private external fun nativePointerHover(x: Float, y: Float)

    private var sensorManager: SensorManager? = null
    private var rotationSensor: Sensor? = null
    private val rotationMatrix = FloatArray(9)
    private val orientation = FloatArray(3)
    private var padButtons = 0
    private var padAxisX = 0f
    private var padAxisY = 0f
    private var padRightX = 0f
    private var padRightY = 0f
    private var padRt = 0f
    private var padHatX = 0f
    private var padHatY = 0f
    private var thermalListener: Any? = null
    private var audioManager: AudioManager? = null
    private var audioFocusRequest: Any? = null
    private val audioFocusListener = AudioManager.OnAudioFocusChangeListener { change ->
        AudioEngine.onAudioFocusChange(change)
    }

    init {
        System.loadLibrary("infinityedge")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        GameServices.init(applicationContext)
        GameServices.attachActivity(this)
        AudioEngine.init(applicationContext)
        runCatching { nativeInitAudio() }
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        audioManager = getSystemService(Context.AUDIO_SERVICE) as? AudioManager
        applyImmersiveMode()
        sensorManager = getSystemService(Context.SENSOR_SERVICE) as? SensorManager
        // Prefer TYPE_ORIENTATION (derived from the rotation vector on modern
        // devices and directly settable on emulators), falling back to the
        // rotation-vector sensors for devices that only expose those.
        rotationSensor = sensorManager?.getDefaultSensor(Sensor.TYPE_ORIENTATION)
            ?: sensorManager?.getDefaultSensor(Sensor.TYPE_ROTATION_VECTOR)
            ?: sensorManager?.getDefaultSensor(Sensor.TYPE_GAME_ROTATION_VECTOR)
    }

    override fun onResume() {
        super.onResume()
        GameServices.attachActivity(this)
        rotationSensor?.let { sensorManager?.registerListener(this, it, SensorManager.SENSOR_DELAY_GAME) }
        pushGamepad()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) startThermalMonitoringQ()
        requestGameAudioFocus()
    }

    override fun onPause() {
        sensorManager?.unregisterListener(this)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) stopThermalMonitoringQ()
        abandonGameAudioFocus()
        super.onPause()
    }

    /** Ask for game audio focus so music pauses/ducks for calls/other media. */
    private fun requestGameAudioFocus() {
        val am = audioManager ?: return
        val result = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val req = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_GAME)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build(),
                )
                .setOnAudioFocusChangeListener(audioFocusListener)
                .build()
            audioFocusRequest = req
            am.requestAudioFocus(req)
        } else {
            @Suppress("DEPRECATION")
            am.requestAudioFocus(
                audioFocusListener, AudioManager.STREAM_MUSIC, AudioManager.AUDIOFOCUS_GAIN,
            )
        }
        if (result == AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
            AudioEngine.onAudioFocusChange(AudioManager.AUDIOFOCUS_GAIN)
            android.util.Log.i("InfinityEdge", "audio focus granted")
        } else {
            android.util.Log.i("InfinityEdge", "audio focus denied ($result)")
            AudioEngine.onAudioFocusChange(AudioManager.AUDIOFOCUS_LOSS_TRANSIENT)
        }
    }

    private fun abandonGameAudioFocus() {
        val am = audioManager ?: return
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            (audioFocusRequest as? AudioFocusRequest)?.let { am.abandonAudioFocusRequest(it) }
        } else {
            @Suppress("DEPRECATION")
            am.abandonAudioFocus(audioFocusListener)
        }
        audioFocusRequest = null
        AudioEngine.resetAudioFocus()
    }

    private fun pushThermalStatus(status: Int) {
        runCatching { nativeSetThermalStatus(status) }
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        runCatching { nativeTrimMemory(level) }
    }

    override fun onLowMemory() {
        super.onLowMemory()
        runCatching { nativeTrimMemory(15) }
    }

    @TargetApi(Build.VERSION_CODES.Q)
    private fun startThermalMonitoringQ() {
        val pm = getSystemService(Context.POWER_SERVICE) as? PowerManager ?: return
        stopThermalMonitoringQ()
        val listener = PowerManager.OnThermalStatusChangedListener { status -> pushThermalStatus(status) }
        thermalListener = listener
        pm.addThermalStatusListener(listener)
        pushThermalStatus(pm.currentThermalStatus)
    }

    @TargetApi(Build.VERSION_CODES.Q)
    private fun stopThermalMonitoringQ() {
        val pm = getSystemService(Context.POWER_SERVICE) as? PowerManager ?: return
        val listener = thermalListener as? PowerManager.OnThermalStatusChangedListener ?: return
        pm.removeThermalStatusListener(listener)
        thermalListener = null
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == GameServices.REQ_PICK_MUSIC) {
            GameServices.onActivityResult(requestCode, resultCode, data?.data)
        }
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == 4202) {
            val granted = grantResults.isNotEmpty() &&
                grantResults[0] == android.content.pm.PackageManager.PERMISSION_GRANTED
            GameServices.onMicPermissionResult(granted)
        }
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

    // ----------------------------------------------------------- gyro / VR
    override fun onSensorChanged(event: SensorEvent?) {
        if (event == null) return
        val type = event.sensor.type
        try {
            val yaw: Float
            val pitch: Float
            val roll: Float
            if (type == Sensor.TYPE_ORIENTATION) {
                // TYPE_ORIENTATION already reports azimuth/pitch/roll in degrees.
                yaw = event.values[0]
                pitch = -event.values[1]
                roll = -event.values[2]
            } else if (type == Sensor.TYPE_ROTATION_VECTOR || type == Sensor.TYPE_GAME_ROTATION_VECTOR) {
                SensorManager.getRotationMatrixFromVector(rotationMatrix, event.values)
                SensorManager.getOrientation(rotationMatrix, orientation)
                yaw = Math.toDegrees(orientation[0].toDouble()).toFloat()
                pitch = -Math.toDegrees(orientation[1].toDouble()).toFloat()
                roll = -Math.toDegrees(orientation[2].toDouble()).toFloat()
            } else return
            // Device yaw (azimuth), pitch, roll in degrees. The C++ VR camera
            // applies the delta from the user's calibration tap.
            nativeSetOrientation(yaw, pitch, roll, true)
        } catch (_: Exception) { }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) { }

    // --------------------------------------------------------------- gamepad
    private fun isPadKey(code: Int): Boolean = when (code) {
        KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_X,
        KeyEvent.KEYCODE_BUTTON_Y, KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_BUTTON_R1,
        KeyEvent.KEYCODE_BUTTON_L2, KeyEvent.KEYCODE_BUTTON_R2, KeyEvent.KEYCODE_BUTTON_START,
        KeyEvent.KEYCODE_BUTTON_SELECT, KeyEvent.KEYCODE_BUTTON_MODE, KeyEvent.KEYCODE_BUTTON_THUMBL,
        KeyEvent.KEYCODE_BUTTON_THUMBR, KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_DPAD_DOWN,
        KeyEvent.KEYCODE_DPAD_LEFT, KeyEvent.KEYCODE_DPAD_RIGHT -> true
        else -> false
    }

    private fun buttonBit(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_BUTTON_A -> 1 shl 0
        KeyEvent.KEYCODE_BUTTON_B -> 1 shl 1
        KeyEvent.KEYCODE_BUTTON_X -> 1 shl 2
        KeyEvent.KEYCODE_BUTTON_START -> 1 shl 3
        KeyEvent.KEYCODE_BUTTON_Y -> 1 shl 4
        KeyEvent.KEYCODE_BUTTON_L1 -> 1 shl 5
        KeyEvent.KEYCODE_BUTTON_R1 -> 1 shl 6
        KeyEvent.KEYCODE_BUTTON_L2 -> 1 shl 7
        KeyEvent.KEYCODE_BUTTON_R2 -> 1 shl 8
        KeyEvent.KEYCODE_DPAD_UP -> 1 shl 9
        KeyEvent.KEYCODE_DPAD_DOWN -> 1 shl 10
        KeyEvent.KEYCODE_DPAD_LEFT -> 1 shl 11
        KeyEvent.KEYCODE_DPAD_RIGHT -> 1 shl 12
        else -> 0
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (isPadKey(event.keyCode) && (event.source and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
            isPadKey(event.keyCode) && (event.source and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
            val bit = buttonBit(event.keyCode)
            when (event.action) {
                KeyEvent.ACTION_DOWN -> padButtons = padButtons or bit
                KeyEvent.ACTION_UP -> padButtons = padButtons and bit.inv()
            }
            pushGamepad()
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        val src = event.source
        // GameActivity's touch surface consumes pointer/touch events; mouse and
        // trackpad hover arrive here as ACTION_HOVER_MOVE and are forwarded
        // straight to the native UI hover state (Web pointer-move parity).
        if (event.action == MotionEvent.ACTION_HOVER_MOVE &&
            (src and InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE) {
            runCatching { nativePointerHover(event.x, event.y) }
            return true
        }
        if ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK ||
            (src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) {
            padAxisX = event.getAxisValue(MotionEvent.AXIS_X)
            padAxisY = event.getAxisValue(MotionEvent.AXIS_Y)
            padRightX = event.getAxisValue(MotionEvent.AXIS_Z)
            padRightY = event.getAxisValue(MotionEvent.AXIS_RZ)
            val rt1 = event.getAxisValue(MotionEvent.AXIS_RTRIGGER)
            val rt2 = event.getAxisValue(MotionEvent.AXIS_GAS)
            padRt = maxOf(rt1, rt2, 0f)
            padHatX = event.getAxisValue(MotionEvent.AXIS_HAT_X)
            padHatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
            pushGamepad()
            return true
        }
        return super.dispatchGenericMotionEvent(event)
    }

    private fun pushGamepad() {
        runCatching {
            nativeSetGamepad(padAxisX, padAxisY, padRightX, padRightY, padRt, padButtons, padHatX, padHatY)
        }
    }
}
