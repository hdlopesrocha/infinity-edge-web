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

The app starts on the native Main Menu rendered over the Background level
scene. For deterministic tests choose a level directly with a system property
before launching (the menu is used if the property is empty/unknown):

```sh
adb shell setprop debug.ie.level tt-easy-01
adb shell setprop debug.ie.level ctf-easy
adb shell setprop debug.ie.result off   # or: victory | gold | silver | bronze | draw | defeat
```

Runtime logging (`InfinityEdge` tag) reports Vulkan device/capabilities, the
selected quality profile, engine/audio init (`AudioEngine ready: ... cues`,
`music started`), and periodic
`fps=... cpu=...ms draws=... tris=... frame=... screen=...` metrics. The HUD
shows score/clock/life/speed/aim/markers/countdown/touch controls/chrome and
the optional frame time (`showMs`). Menus, HUD and the software painter use the
bundled shared assets fonts (DejaVu Sans for menus, Noto Sans for the HUD) via
`stb_truetype`; the overlay is a 1024x512 RGBA texture uploaded through the
shared `ui_quad` shader inside the frame command buffer.

For crisp screenshot comparisons at Web resolution:

```sh
adb shell wm size 1280x640 && adb shell wm density 160
adb shell settings put secure immersive_mode_confirmations confirmed
```

## Controls (native Web-parity layout)

- Touch: left 2/3 of the screen is an analog stick (origin at the press point,
  per-axis deadzone 0.10 with rescale); the far-right vertical track sets a
  persistent cruise throttle (drag up to accelerate, value stays where left);
  the three 96px buttons on the right are fire (bottom), homing missile
  (middle) and nitro (top). Touching the top-right chrome back button
  (1144..1184 x 56..96 logic pixels) pauses.
- Keyboard: `W/A/S/D` or arrows steer, hold `C` thrust, `Space` fire, `M`
  homing missile, `Shift` / `N` / `B` nitro, `Esc` / Backspace back (in a live
  match pauses; in pause resumes; in menus goes back).
- Pause action column: `resume`, `settings` (opens Settings over the frozen
  match and reverts unsaved changes on back; Save persists to
  `<internalDataDir>/ie_settings.txt`) and `leave match` (returns to that
  level's Briefing screen over the Background backdrop).
- Input is mapped into the shared `ie::InputState`; gameplay only reads those
  common fields through the shared C++ HILocal command.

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

## Implemented native features (this build)

- Native Main Menu → Single Player → CTF/TT difficulty → Tracks → Briefing
  (roster, filters, AI labels, Add Bot/remove, scroll, Start) → Game ↔ Pause
  (Settings/Leave) → Result; Settings (General/Controls tabs, sliders, colour
  cycling, checkboxes, Data/Clear All/Save with persistence), About and Message
  screens; Background menu scene spins ship/Base in place.
- Shared C++ `ie::Game` drives TT/CTF/KOTS/SURV levels at 30 Hz with Web input
  mapping, countdown, goal/result hand-over, voice text notifications and SFX.
- Vulkan renderer uses shared SPIR-V shaders for sky/lit models (opaque,
  alpha cull-back, double-sided, additive), unlit walls/sun/region, additive
  billboard batches, 3D Perlin smoke, plume, glow and `ui_quad`; generated
  3D noise/cloud sprites; dynamic mapped vertex arena; software-painted HUD and
  menus using bundled DejaVu Sans/Noto Sans fonts.
- AudioEngine (Kotlin, JNI from C++) loads 25 SoundPool cues and loops the
  soundtrack via MediaPlayer; music volume follows Settings; pause/resume on
  lifecycle. (Emulator was launched with `-no-audio`; audible output untested.)

## Current limitations / untested configurations

- Validated on Android 15 x86_64 emulator with SwiftShader Vulkan only; no
  physical arm64 device test was run in this environment.
- Native post chain runs single-buffered (`kFramesInFlight=1`) to keep shared
  offscreen targets race-free; double-buffered post targets, separate
  sharp-ships overlay after zoom blur, and GPU timestamp instrumentation are
  future optimizations. SwiftShader multi-pass emulator FPS is ~10-14 at
  1280x640 (hardware GPU measurement pending).
- Multiplayer (native WebSocket/WebRTC/Nostr, room auth, voice), Social
  (Nostr identity/DMs), Hangar/Aimbot, Shop and NWC Lightning wallet/Android
  Keystore are not implemented; those main-menu entries show an honest porting
  message and direct users to the Web version. Settings persistence is a
  simple internal file (not used for secrets).
- No gamepad/gyro input, VR/OpenXR, configurable touch layout, high-score or
  ghost persistence, or replay/hosted match modes yet.
- Model LOD selection, texture compression (ASTC/KTX2), mipmaps, soft-particle
  scene-depth copy, GPU-driven culling/indirect draws, dynamic resolution,
  ADPF/Swappy and thermal adaptation are not yet implemented.
- `SettingsActivity` is exported for diagnostics; restrict or gate behind debug
  builds before production release.
- If a tool is missing, builds stop with an explicit error (no silent
  fallbacks); report missing SDK/NDK/device validation honestly.
