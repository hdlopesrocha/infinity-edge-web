# Building and Running the Native Android Game

The Android target is a native Kotlin + GameActivity + JNI + C++17 + Vulkan
application. It does **not** contain a WebView and does not load the Vue app.
The in-game scene, HUD and simulation run natively; Jetpack Compose is used for
the OS-level diagnostics/settings Activity.

## Prerequisites (validated environment)

| Tool | Validated version | Notes |
|---|---|---|
| JDK (full JDK, with javac) | OpenJDK 21 (`/home/hdlrocha/.jdks/jdk-21.0.13.1+2`) | JRE-only installations fail Gradle toolchain detection |
| Android SDK | platform `android-35`, build-tools `35.0.0` | `android/local.properties` or `ANDROID_HOME` |
| Android NDK | `27.2.12479018` (r27c) | installed via sdkmanager |
| CMake | `3.22.1` (SDK package) | AGP externalNativeBuild |
| Gradle | wrapper `8.10.2` (cached/downloadable) | `android/gradlew` |
| AGP / Kotlin | 8.8.1 / 2.1.0 + Compose compiler plugin 2.1.0 | |
| Node.js | 22.x | Gradle runs `tools/shader-build.mjs` for SPIR-V |
| glslangValidator + spirv-val | glslang 15.3.0 (validated) | needed by `tools/shader-build.mjs` to compile/validate SPIR-V |

The Android Gradle build packs:

- `shared/assets/**` → APK `assets/assets/**` (same paths as Web `/assets/**`)
- `shared/config/*.json` → APK `assets/config/*.json`
- generated `shaders/*.spv` + `shaders/shader_layout.json` → APK `assets/shaders/**`

No assets are duplicated in the repository.

## Build

```sh
# from the repository root
export JAVA_HOME=/path/to/full/jdk
npm run android:build
# equivalent: cd android && ./gradlew :app:assembleDebug
```

Output: `android/app/build/outputs/apk/debug/app-debug.apk` (arm64-v8a and
x86_64 by default).

Shared validation used by the build/test workflow:

```sh
npm run shared:validate     # config + shader ES/SPIR-V validation
npm test                    # Web + shared TS tests
npm run build               # Web production build
npm run server:test         # C++ shared simulation/server tests (ctest)
```

## Run on an emulator/device

```sh
export ANDROID_HOME=/path/to/android-sdk
$ANDROID_HOME/emulator/emulator -avd ie_test -no-window -no-audio \
  -no-boot-anim -gpu swiftshader_indirect -no-snapshot -memory 4096 &
$ANDROID_HOME/platform-tools/adb wait-for-device
$ANDROID_HOME/platform-tools/adb install -r android/app/build/outputs/apk/debug/app-debug.apk
$ANDROID_HOME/platform-tools/adb shell am start -n com.infinityedge.game/.MainActivity
$ANDROID_HOME/platform-tools/adb logcat -s InfinityEdge:V
```

The default level is `ctf-easy`. For deterministic tests choose another level
with a system property before launching:

```sh
adb shell setprop debug.ie.level tt-easy-01
```

Runtime logging (`InfinityEdge` tag) reports Vulkan device/capabilities, the
selected quality profile, level/model load status, and periodic
`fps=... cpu=...ms draws=... tris=...` metrics. The native HUD strip at the top
also shows level, HP, speed, score, time, FPS and draw calls.

## Controls (current native build)

- Touch: left 45% of the screen is a virtual stick (origin where the finger
  lands, deadzone 0.1); right side vertical thirds are bottom = fire, middle =
  homing missile, top = nitro. Throttle currently defaults to full.
- Keyboard (emulator/device keyboard/gamepad keys mapped to key events):
  `W/A/S/D` or arrows steer, `Space` fire, `E` homing, `Q` nitro, `Esc` pause.
- Input is mapped into the shared `ie::InputState`; gameplay only reads those
  common fields.

## Lifecycle and resource recovery

- `GameActivity` (androidx.games 4.4.2) owns the `ANativeWindow` and input;
  `native_app_glue` runs `android_main` on the native thread.
- CPU game state (`ie::Game`) lives in `EngineHost` and is independent of GPU
  resources. `APP_CMD_TERM_WINDOW` destroys the swapchain, render pass,
  pipelines and surface; `APP_CMD_INIT_WINDOW` recreates them while preserving
  the running simulation (`APP_CMD_PAUSE/LOST_FOCUS` clears transient input).
- Surface pre-rotation uses `VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR` so the
  compositor applies the natural-orientation rotation; `SUBOPTIMAL` present
  results are expected and not treated as device loss. Only `OUT_OF_DATE`
  recreates the swapchain. This avoids the recreation loop seen when
  `preTransform` was set to the rotated `currentTransform` without rotating
  the renderer.
- Asset decoding (`stb_image`), model upload and pipeline creation happen at
  startup/window creation, off the per-draw path. The HUD strip is uploaded
  per frame in the frame's command buffer using a double-buffered staging
  buffer (no `vkQueueWaitIdle` in the render loop).

## Diagnostics Activity (Jetpack Compose)

`com.infinityedge.game.SettingsActivity` is a Compose screen showing queried
Vulkan device capabilities and engine info via a JNI boundary
(`nativeDeviceInfo`). It is exported for explicit diagnostics launching
(`adb shell am start -n com.infinityedge.game/.SettingsActivity`); in-game
menus/HUD remain part of the engine rendering.

## Current limitations / untested configurations

- Validated on Android 15 x86_64 emulator with SwiftShader Vulkan only; no
  physical arm64 device test was run in this environment.
- Native rendering currently covers sky dome, lit models (frustum-culled from
  the shared simulation), and the HUD strip. Billboard clouds/stars, smoke,
  volumetric flares, glow shells, full 6-stage post chain (motion blur,
  lens flare, focus veil, zoom blur), audio, touch-control configuration UI,
  in-engine menus, multiplayer networking/Nostr/WebRTC, NWC wallet and Android
  Keystore integration are not yet implemented or integrated.
- Model LOD selection, texture compression (ASTC/KTX2), mipmaps, GPU-driven
  culling/indirect draws, dynamic resolution, ADPF/Swappy and thermal
  adaptation are not yet implemented.
- `SettingsActivity` exported for diagnostics; restrict or gate behind debug
  builds before production release.
- If a tool is missing, builds stop with an explicit error (no silent
  fallbacks); report missing SDK/NDK/device validation honestly.
