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
| git + network (first build only) | — | Gradle runs `tools/prepare-android-webrtc.mjs` to fetch mbedTLS v3.6.8 and libdatachannel v0.23.2 (+ deps libjuice/plog/usrsctp, with the upstream ReadCallback patch) into `android/app/build/webrtc-deps`; cached afterwards |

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

The first native configure/prepare step fetches the WebRTC sources into
`android/app/build/webrtc-deps` via `tools/prepare-android-webrtc.mjs`; no
third-party WebRTC binaries are committed. mbedTLS v3.6.8 is required (modern
browsers fragment their DTLS ClientHello; older mbedTLS cannot act as a WebRTC
DTLS server) and libdatachannel v0.23.2 is patched in its fetched source with
upstream PR #1564 (`ReadCallback` returns the received datagram length). For
emulator/LAN tests a local TURN relay can be supplied through the
`ie_prefs.xml` `iceServers` preference (for example
`turn:user:pass@host:3478?transport=udp`); normal devices use the room's STUN
ICE list.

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

To validate audio output without a physical sound device, boot the emulator
with QEMU's WAV output backend (drop `-no-audio`) and inspect the captured PCM
file (44.1 kHz stereo 16-bit):

```sh
QEMU_AUDIO_DRV=wav QEMU_WAV_PATH=/tmp/ie-audio.wav QEMU_AUDIO_OUT_DRV=wav \
  $ANDROID_HOME/emulator/emulator -avd ie_test -no-window -no-boot-anim \
  -gpu swiftshader_indirect -no-snapshot -memory 4096 &
adb shell pm grant com.infinityedge.game android.permission.RECORD_AUDIO  # Visualizer
```

To run the Khronos Vulkan validation layer in print mode (emulator SwiftShader):

```sh
$ANDROID_HOME/emulator/emulator -avd ie_test -no-window -no-audio \
  -vulkan-validation print -no-boot-anim -gpu swiftshader_indirect -no-snapshot -memory 4096
```

On 1.1.30 this pass has no runtime validation errors (render-pass dependency
fix); remaining output is the emulator/Swappy loader's `vkGetDeviceProcAddr`
warnings and a host-side teardown report of 2 timestamp query pools if the app
is SIGKILLed with `am force-stop` (in-process device-loss teardown is clean).

The app starts on the native Main Menu rendered over the Background level
scene. For deterministic tests choose a level directly with a system property
before launching (the menu is used if the property is empty/unknown):

```sh
adb shell setprop debug.ie.level tt-easy-01
adb shell setprop debug.ie.level ctf-easy
adb shell setprop debug.ie.result off   # or: victory | gold | silver | bronze | draw | defeat
adb shell setprop debug.ie.overlay 1    # debug metrics panel over the live HUD (0/off hides it)
adb shell setprop debug.ie.simulate-loss 1   # one-shot hook: force the VK_ERROR_DEVICE_LOST rebuild path
adb shell setprop debug.ie.finish 1          # one-shot hook: win after countdown + 180 ghost records (saves ghost/scores)
adb shell setprop debug.ie.capture menu      # deterministic frozen scene: menu|settings|briefing-tt-easy-01|game-ctf-easy
```

Runtime logging (`InfinityEdge` tag) reports Vulkan device/capabilities, the
selected quality profile, engine/audio init (`AudioEngine ready: ... cues`,
`music source: default soundtrack|custom <file>`, `music started`,
`music visualizer attached ...` plus a one-shot `music visualizer data:
energy=... bass=... rate=...` when real output-mix FFT data arrives), and periodic
`fps=... frame=...ms p50=... p95=... p99=... work=...ms gpu=...ms draws=...
tris=... pipes=... vis=... cull=... lod=0/1/2/3 mem=...MB rtt=...ms q=...
thermal=... screen=...` metrics every 3 s (frame-time percentiles, measured
CPU work, Vulkan whole-frame GPU timestamp time when supported, pipeline
switches, visible/culled counts, LOD draw histogram, RSS and server Pong RTT). `debug.ie.overlay` paints the same metrics over the live HUD.
Dynamic quality levels 0-2 adapt lens flare, zoom-blur samples, smoke budget
and frame pacing from measured p95 frame time vs the profile target FPS with
2-window downshift / 6-window upshift hysteresis; Android thermal status
(API 29+) feeds the controller and severe thermal states force level 2 and
30 FPS pacing. The HUD shows score/clock/life/speed/aim/markers/countdown/touch
controls/chrome and the optional frame time (`showMs`). When zoom blur is
active in a live match, an extra swapchain overlay pass (colour LOAD, depth
CLEAR, `_overlay` lit/glow/plume pipelines) redraws visible ships, shields,
engine plumes and team glows sharp over the blurred composite, matching Web
`GameInstance.drawShipsSharp`; the emulator log reports
`sharp ship overlay active: N ships (zoom blur)`. Presentation uses the Android
Game SDK Frame Pacing library (`androidx.games:games-frame-pacing:2.1.3`
prefab static target, built with `c++_shared`; APK packages
`libc++_shared.so`): logs `Swappy frame pacing enabled: refresh=...ms swap=...ms`
and `Swappy swap interval -> ...ms` when thermal pacing switches 30/60 Hz;
Swappy cleanly re-initializes across device-loss rebuild and HOME/resume
surface recreation, falling back to `vkQueuePresentKHR` if unavailable. On Android 13+ the native
render thread also opens an ADPF `PerformanceHintSession` through runtime
resolved NDK `performance_hint.h` symbols: it reports the measured render work
each frame, tracks the thermal 16.67 ms / 33.33 ms frame target and enables the
API 35 power-efficiency hint at thermal status ≥ 2 (old APIs/unavailable
services log `ADPF hints unavailable ...` and continue normally). Emulator
verification logs `ADPF hints enabled: API 35 thread=... target=16.67ms ...`
and `ADPF prefer power efficiency: on/off`; test thermal states with
`adb shell cmd thermalservice override-status 2` (then reset with `0`). Menus, HUD and the software painter use the
bundled shared assets fonts (DejaVu Sans for menus, Noto Sans for the HUD) via
`stb_truetype`; the overlay is a 1024x512 RGBA texture uploaded through the
shared `ui_quad` shader inside the frame command buffer.

For crisp screenshot comparisons at Web resolution:

```sh
adb shell wm size 1280x640 && adb shell wm density 160
adb shell settings put secure immersive_mode_confirmations confirmed
```

## Deterministic Android visual gate

`tools/android-visual-gate.mjs` captures four frozen scenes (`menu`, `settings`,
`briefing-tt-easy-01`, `game-ctf-easy`) via the `debug.ie.capture` native hook
and compares them against committed baselines in
`tests/visual-baselines/android/` using the same SSIM/PSNR/MAE tolerances as
the Web gate. The script clears app data first for repeatability.

```sh
export ANDROID_SERIAL=emulator-5556   # when multiple devices are attached
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
npm run android:visual:gate
npm run android:visual:update          # refresh baselines after review
```

Local Android 15 x86_64 SwiftShader evidence (1280x640): the gate passed
twice (`menu`/`settings`/`briefing-tt-easy-01` SSIM 1.0000; `game-ctf-easy`
SSIM 0.9997-0.9998, PSNR 53+). `.github/workflows/release.yml` enables KVM and
runs the same gate on `reactivecircus/android-emulator-runner@v2` (API 35
`google_apis` x86_64, SwiftShader) before creating a release. The tag v1.1.31,
v1.1.32 and v1.1.33 GitHub Actions runs completed successfully with the Android
visual regression gate step passing and published the APK asset.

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
- Gamepad (platform adapter in `MainActivity`): left stick steer/pitch,
  right trigger thrust, A fire, B homing, X nitro, Start pause/resume
  (edge-latched so a short press is not lost), D-pad fallback. Injected
  gamepad `BUTTON_START` pause/resume was verified on the emulator
  (`adb shell input gamepad keyevent KEYCODE_BUTTON_START`, screen 16→17→16
  in 1.1.30); 1.1.31 injected a synthetic `SOURCE_JOYSTICK` `ACTION_MOVE`
  with `AXIS_RTRIGGER=1` via `InputManagerGlobal` and verified the CTF ship
  accelerated (`sharp ship overlay active`), exercising the analog-axis
  adapter path. A physical controller is still needed for real hardware
  calibration/rumble. Mouse/trackpad hover is forwarded by
  `MainActivity.dispatchGenericMotionEvent` (`ACTION_HOVER_MOVE` →
  `nativePointerHover`) and was screenshot-verified by injecting a mouse hover
  event (`adb shell input mouse motionevent MOVE` cannot generate hover because
  InputDispatcher rejects it as an unmatched `ACTION_MOVE`).
- Gyro/VR: tap the VR goggles in the menu/game chrome to toggle. In menus a
  gaze cursor follows head yaw/pitch and dwells on the hovered region for
  VR Dwell Time seconds before activating it (Web GazeCursor). In a live
  match the renderer switches to stereo split-view (two eye cameras offset
  ±0.25 world units along the camera right axis, composited side by side with
  per-eye HUD texture and duplicated touch/chrome hit mapping); paused/menus
  remain flat full-screen. The camera applies the orientation-sensor delta
  from the last calibration tap (prefers `TYPE_ORIENTATION` degrees, falls
  back to rotation-vector sensors); with no sensor data, drag the upper scene
  strip to look and tap the scene to re-centre. WebXR/OpenXR headset sessions
  are not ported.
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
- `VK_ERROR_DEVICE_LOST` from fence wait, GPU query readback, image acquire,
  submit or present sets a renderer device-lost flag. `EngineHost` then tears
  down the Vulkan device/instance/surface/pipelines/frames/models/textures and
  rebuilds the renderer against the same `ANativeWindow`, reloading models,
  LOD/color variants, textures and the HUD while preserving the shared C++
  simulation/UI state and current render scale. The emulator verifies this
  path through `debug.ie.simulate-loss` (logged a 1382 ms rebuild, match
  clock/HUD continued, FPS resumed; 1.1.30 rebuilds 1677-1716 ms under the
  validation layer, including while the sharp-ship overlay is active); a real
  driver loss on hardware is still untested. The 1.1.30 Khronos validation
  print-mode pass showed clean in-process teardown of the per-slot timestamp
  query pools and no runtime validation errors after `fillPassDeps()` stopped
  naming `TRANSFER` stages in `VkRenderPass` subpass dependencies.
- Asset decoding (`stb_image`), model upload and pipeline creation happen at
  startup/window creation, off the per-draw path. The HUD strip is uploaded
  per frame in the frame's command buffer using a double-buffered staging
  buffer (no `vkQueueWaitIdle` in the render loop).

## Diagnostics Activity (Jetpack Compose)

`com.infinityedge.game.SettingsActivity` is a Compose screen showing queried
Vulkan device capabilities and engine info via a JNI boundary
(`nativeDeviceInfo`). It is exported only in debug builds via the debug
source-set manifest (`adb shell am start -n com.infinityedge.game/.SettingsActivity`);
the main/release manifest keeps `android:exported="false"`. Debug builds also
use `android/app/src/debug/res/xml/ie_network_security.xml` (cleartext WebSocket
relays + local user CA trust for mock LNURL endpoints); release does not
reference it. In-game menus/HUD remain part of the engine rendering.

## Implemented native features (this build)

- Native Main Menu → Single Player → CTF/TT difficulty → Tracks → Briefing
  (roster, filters, per-bot AI cycling/hunt/flag/escort/raider/hill brains,
  team cycling, Add Bot/remove, scroll, Start; edits are applied to the shared
  C++ level on match start) → Game ↔ Pause
  (Settings/Leave) → Result; Settings (General/Controls tabs, click/drag
  sliders for Draw Distance, 3D Detail, Music Volume and persisted VR Dwell
  Time (2.0 s default; drives the VR menu gaze dwell ring), team colour palette modal matching Web, checkboxes, Data/custom
  music/reset/clear (wipes options, local scores, `.ghs` ghosts and custom
  soundtrack) and Save with persistence), About and Message screens;
  Background menu scene spins ship/Base in place.
- HUD parity additions: AIMBOT indicator while the shared HILocal auto-aim is
  engaged, red lock-on crosshair when an enemy is inside the missile cone,
  blinking MISSILE LOCK warning for incoming homing missiles, and the death
  cause line under the respawn countdown (net HUD fields where applicable).
- Shared C++ `ie::Game` drives TT/CTF/KOTS/SURV levels at 30 Hz with Web input
  mapping, countdown, goal/result hand-over, voice text notifications and SFX.
  Local best runs persist in `ie_scores.txt` and show in briefings; Time Trial
  ghost records capture per tick, load/save in the Web framed+gzip GhostData
  format (`<importGhost>` in the app files dir) and draw at 50% alpha.
- Vulkan renderer uses shared SPIR-V shaders for sky/lit models (opaque,
  alpha cull-back, double-sided, additive), unlit walls/sun/region, additive
  billboard batches, 3D Perlin smoke, plume, glow and `ui_quad`; model LOD
  selection and distance fade match Web (Asteroid1-4 `_lod1..3` preloaded),
  Flag draws its `Flag_color` overlay, explosion events spawn debris fragments
  and smoke soft-fades against copied scene depth; generated
  3D noise/cloud sprites; dynamic mapped vertex arena; software-painted HUD and
  menus using bundled DejaVu Sans/Noto Sans fonts.
- AudioEngine (Kotlin, JNI from C++) loads 25 SoundPool cues and loops the
  soundtrack via MediaPlayer; music volume follows Settings; pause/resume on
  lifecycle. It attaches an Android `Visualizer` to the MediaPlayer session and
  pushes FFT full-band/bass energy to C++ for party mode (Web `party.ts` port:
  player/team hue flash, ship tint, asteroid hue, bullet/missile glows, sky
  HSB/contrast, menu accent), with a synthetic 120 BPM fallback when no
  Visualizer data is available. Team colour Settings apply live to game teams.
  `MainActivity` requests/abandons Android audio focus on resume/pause and
  pauses or ducks (0.25x) music on focus loss. Emulator validation with the WAV
  output backend (`QEMU_AUDIO_DRV=wav`) captured real mixed PCM for the default
  soundtrack (RMS −54.28 dBFS, peak −39.08 dBFS) and a seeded 20 s 880 Hz MP3
  custom track (`music source: custom ie_custom_music.mp3`, dominant FFT peak
  880.0 Hz; reset restored the default soundtrack). A helper foreground service
  validated focus: `GAIN_TRANSIENT_MAY_DUCK` triggered framework ducking
  (−52.52→−66.80→−52.58 dBFS; API 35 reports `LOSS_TRANSIENT_CAN_DUCK` with
  `notified: false`), and `GAIN_TRANSIENT` produced app pause
  (`audio focus change=-2 paused=true`) with digital-silence capture followed
  by resume on focus gain. With `RECORD_AUDIO`, real output-mix FFT data logged
  `music visualizer data: energy=... bass=... rate=...` for both tracks (the
  `AudioFocusPolicy` 0.25x app-duck path remains JVM-tested for older dispatch
  behavior). 1.1.31 additionally captured a menu-click SoundPool button SFX in
  the WAV backend with music muted (RMS −58.4 dBFS, peak −48.9 dBFS),
  validated actual `VoiceChat.play` 440 Hz PCM output in WAV (RMS −27.78 dBFS,
  peak −20.53 dBFS, FFT ~437.7 Hz), and validated actual `VoiceChat.enable`
  capture with emulator WAV microphone input (`qemu_in.wav` 440 Hz,
  `-allow-host-audio`): `enable=true maxLevel=0.12507`. Physical speaker/
  headset/microphone output and telephony focus events remain unverified;
  emulator validation uses the WAV backend, not `-no-audio`.
- Kotlin platform services (`GameServices.kt`, `NostrCrypto.kt`,
  `RelayPool.kt`, `SecureStore.kt`): Android Keystore AES-256-GCM storage for
  the Nostr nsec and NWC URI, BIP-340/NIP-19/NIP-04 crypto (JVM unit tested),
  OkHttp Nostr relays (rooms/DMs/score profiles), NIP-47 wallet client,
  LNURL-pay shop (seller address comes from `VITE_IE_SHOP_LUD16` at Gradle
  build time), native text-input dialogs and a binary WebSocket transport for
  the authoritative game server.
- Native screens: Hangar (ship stats, aimbot preset picker applied in shared
  `HILocal`, wallet/shop/social links), Social (npub/nsec reveal/copy/import,
  relay-fetched high scores, DM inbox/composer, NWC wallet), Shop (Sniper 300,
  Oracle 750, Deadeye 1500 sats; ownership persisted), Multiplayer (direct
  server URL/level picker and public Nostr room list). Native text entry uses
  an Android dialog and suspends GPU rendering while open so the IME stays
  responsive on software-rendered emulators.
- Native multiplayer:
  - Direct authoritative C++ `ie-server` join over WebSocket
    (`ws://<host>:8091/game`, `ws://10.0.2.2:8091/game` on the emulator) using
    the shared binary protocol (Scene/Snapshot/Events/Hud/Result/Pong/Error)
    and a synthetic render world from shared models/teams.
  - **WebRTC rooms (libdatachannel + mbedTLS via `WebRtcNative`/`webrtc_guest.cpp`)**
    with `MpClient.kt`/`MpCrypto.kt`/`MpProtocol.kt`: native guest join
    (host-offer comment + NIP-04 DM answer/ICE, host P-256 certificate/BIP-340
    auth, password-protected PBKDF2/AES-GCM signalling, dedicated-server
    guest-offer fallback), waiting room (roster, teams, bots, chat, mic,
    bets with Web AI display labels), follow-the-host PLAY into the shared C++
    match renderer; native host create room (level/max/password), room event
    publish/heartbeat, waiting-room Back keep-alive with lobby
    `Return to hosted room` (explicit DELETE closes the host session),
    mid-match network pause when a guest link drops (frozen simulation,
    "Waiting for <name>" overlay with a "Drop player & resume" button),
    suspended-slot reconnect via fresh offers/auth, and drop-missing; the
    browser guest also has a symmetric reconnect path; roster team filter chips
    and anchored picker dropdowns for player/bot teams and bot AI brains,
    offer-comment pool, host certificate/offer signatures, NIP-04 answer/ICE
    handling, auth-ack, roster/chat/team/bot-edit/mic/bet state broadcast, PLAY
    starts the local shared `ie::Game` and streams Scene/Snapshot/Events/Hud/
    Result via shared `MatchStream` with per-guest `HILocal` ships and input
    timeout; host bot roster edits (team/AI/remove/+ADD BOT) sync to guests and
    apply to the simulation on PLAY. Voice uses the frozen 16 kHz PCM wire
    frame with Android `AudioRecord`/`AudioTrack` (`RECORD_AUDIO` runtime
    permission). Verified on the emulator + Chrome headless against a local
    NIP-01 relay (Android host↔browser guest open/password rooms, chat, team,
    bet 50 accept, bot add, MIC state, PLAY match streaming + guest thrust
    SPD 64, host Back→Return keeping the Chrome guest and chat alive; Android
    guest joining browser open/password room and a dedicated `ie-server`
    WebRTC room, following PLAY to NetGame Scene/HUD; Chrome host PLAY →
    Android guest, host peer close mid-match → guest reconnect reattached the
    same slot/ship and resumed; room roster/chat and a 14-room lobby list
    scrolled by touch drag with clipped viewports/scrollbars, and the AS9 bot AI
    picker updated that exact row). Emulator host→browser
    testing used a local coturn relay via the `iceServers` preference because
    of emulator NAT. The public room list has a persisted 1/3/6/12/24 h age
    filter and shows room ages.
- Launcher icon: adaptive + legacy mipmaps generated from the shared ship
  artwork (`res/mipmap-*/ic_launcher*`, `mipmap-anydpi-v26/*.xml`,
  `@color/ic_launcher_background`); manifest sets `android:icon` and
  `android:roundIcon`. Version 1.1.33 (versionCode 38; modern renderer
  programme: instanced billboards, Vulkan suballocator/async uploads/descriptor
  cache/pipeline cache, Web capability/render-scale/quality tiers and stats
  export/overlay).
- Shared-engine 1.1.32 follow-ups: the shared level parser was factored into
  `parseLevelJson`/`LevelTable::put` for browser-hosted WASM roster overrides;
  `GameMap` records procedural cloud billboard placements and `MatchStream`'s
  Scene frame streams them as a backward-compatible trailing extension, which
  native WebRTC guests now parse into their cloud layer; roster-added bots now
  spawn as `spaceShipRespawn` (`SS1R`) matching Web's added bots.

## Current limitations / untested configurations

- Validated on Android 15 x86_64 emulator with SwiftShader Vulkan only; no
  physical arm64 device test was run in this environment.
- Native post chain runs double-buffered (`kFramesInFlight=2`): per-slot
  offscreen targets, per-swapchain-image depth attachments, per-slot GPU
  timestamp query pools and HUD staging; whole-frame and first-eye per-pass GPU
  timestamp queries, dynamic offscreen render scaling 0.85/0.70 and the
  sharp-ships overlay after zoom blur are implemented. Memory-pressure
  `onTrimMemory`/`onLowMemory` trims CPU image/glyph caches and lazily loaded
  GPU textures on the render thread (verified with `am send-trim-memory`, e.g.
  `cleared 12 cached images, 115 cached glyphs, 3 GPU textures`); GPU
  device-loss recovery rebuilds the
  renderer/pipelines/models on the same surface preserving CPU state and is
  emulator-verified through `debug.ie.simulate-loss` (1382 ms rebuild; 1.1.30
  validation-layer run 1677–1716 ms, teardown clean), though real hardware
  device loss is untested. Khronos validation-layer print mode reported no
  runtime validation errors after the 1.1.30 render-pass dependency fix; only
  third-party `vkGetDeviceProcAddr` warnings and a host force-stop cleanup
  report of 2 query pools (abrupt SIGKILL) remain. Launcher icon includes a monochrome
  themed-icon layer (`ic_launcher_monochrome.png` + `<monochrome>`); native
  menus/pause/result support mouse-hover and VR-gaze hover highlights
  (touch has no hover state; mouse hover forwarding was added and
  screenshot-verified with an injected `ACTION_HOVER_MOVE` in 1.1.31). SwiftShader multi-pass emulator FPS
  is ~10-14 at 1280x640 full scale, ~30 at q2 scale 0.70 (hardware GPU
  measurement pending).
- Multiplayer: WebRTC host/guest and direct `ie-server` join work. Mid-match
  host pause/reconnect/drop was verified in both directions (headless Chrome
  guest with Android host; Android guest with headless Chrome host, including
  re-delivered-offer reconnect and same-slot reattach). Known
  gaps: host back-to-lobby keeps the room/peers alive in-process (lobby
  `RETURN TO ROOM`, verified with a Chrome guest) but not across app restarts;
  physical-device LAN WebRTC without TURN and peer-to-peer audible WebRTC voice
  were not verified (the voice adapter's audible playback/capture paths were
  validated through emulator WAV output/mic input in 1.1.31, and the frame path
  is tested); live mainnet Lightning bet payouts need a linked live
  NWC wallet/LNURL (local mock LNURL + NWC `payBetWinnersBlocking` payout was
  verified in 1.1.31). The Web app's WebXR/OpenXR headset session equivalent
  remains unavailable in this environment.
- Social: relay list is editable through a native prompt; live DM/profile
  polling works when relays are reachable; contact picker/history paging are
  absent on Web too (native adds editable relay list).
- NWC wallet / shop / bet payout / score profiles: NIP-47 encryption/relay
  flow, Keystore persistence and UI were verified on the emulator against the
  local NIP-01 relay and a protocol-compatible mock wallet (`get_balance` =
  1,234 sats, `make_invoice` copied to clipboard, balance auto-refreshed after
  app restart). 1.1.31 extended this with a local HTTPS LUD-16/LNURL-pay
  server (debug-only user-CA trust): buying Sniper (300 sats) fetched a real
  LNURL callback invoice, the mock wallet paid `pay_invoice` with a preimage,
  and the Shop UI showed `sniper unlocked`/`Sniper OWNED`; the actual
  `GameServices.payBetWinnersBlocking` returned `paid 1 winner(s) 50 sats`
  against the mock LNURL/wallet; `BetSettlement` has 4 JVM tests; a signed
  kind 30078 score profile published after `debug.ie.finish` was fetched and
  verified from the local relay. Live mainnet wallet/seller/LNURL services and
  public-relay publication still require live credentials and are not tested;
  without `VITE_IE_SHOP_LUD16` the shop is read-only.
- Gamepad `BUTTON_START` pause/resume is emulator-verified via synthetic
  `adb shell input gamepad` events, and 1.1.31 injected a synthetic
  `SOURCE_JOYSTICK` `AXIS_RTRIGGER=1` event to drive CTF throttle (`sharp
  ship overlay active`); physical controller behavior/analog calibration is
  untested on hardware. VR stereo split-view + gyro look + per-eye HUD/touch
  are verified on the emulator; WebXR/OpenXR headset sessions and a VR
  world-space menu plane are not ported (Web `xr.ts` integration path is
  covered by `tests/xr-mock.test.ts` with a mock runtime); no configurable
  touch layout yet.
- High-score rows are saved locally as per-match GameScore groups (best 10
  groups per board, shared match timestamp, Web `hashCode` ordering) and
  briefings show up to 10 best-first rows per mode with Web-style same-match
  CTF/KOTS/SURV rival formatting; winning runs attempt NIP-78 profile
  publication; Time Trial ghost save-on-win + reload was verified end-to-end
  with `debug.ie.finish` + thrust (`TT_E_01.ghs`, 180 records, 367 ms score;
  briefing showed `Infinity Fan - 00:00.367`), while a manually driven gate
  finish was not exercised; score-profile publication was verified end-to-end
  against a local relay in 1.1.31 (signed kind 30078 fetched/`verifyEvent` true,
  Social showed `TIME TRIAL 0.53 s Infinity Fan`), while public mainnet relay
  publication was not re-run. Custom soundtrack picking opens DocumentsUI and persists the
  copy; a seeded 20 s custom MP3 in the same prefs/files state was captured
  through the WAV backend (`music source: custom ie_custom_music.mp3`,
  dominant 880 Hz FFT peak), while playback through a physical speaker/headset
  remains unverified.
- Native post chain is double-buffered (`kFramesInFlight=2`, per-slot targets
  and query pools, per-swapchain-image depth) with whole-frame and first-eye
  per-pass GPU timestamp queries, dynamic offscreen render scaling 0.85/0.70
  at quality levels 1/2 and the sharp-ships overlay after zoom blur. The sharp
  overlay costs ~8-15 ms post on SwiftShader when active (hardware GPU
  unmeasured). Model LOD selection, mipmapped 2D asset textures
  (`LINEAR_MIPMAP_LINEAR` like Web `uploadTexture`), SwappyVk frame pacing
  (Game SDK 2.1.3) and ADPF performance hints are implemented and
  emulator-verified; texture compression (ASTC/KTX2) and GPU-driven
  culling/indirect draws remain optional performance optimizations (not Web
  feature gaps). The measured dynamic
  quality levels + Android thermal status listener are wired and
  emulator-verified (status 0/2/3 via `thermalservice override-status`);
  real thermal throttling transitions and hardware pacing benefit still need
  a physical-device test.
- Android live visual capture in CI: deterministic gate verified locally
  (`npm run android:visual:gate`, 4 committed baselines) and in the tag v1.1.31
  GitHub Actions release run (KVM + Android emulator step passed). No
  depth/object-mask comparison channels yet.
- If a tool is missing, builds stop with an explicit error (no silent
  fallbacks); report missing SDK/NDK/device validation honestly.
