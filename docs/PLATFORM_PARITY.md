# Platform Parity — Web and Android

Status values: **Not started**, **In progress**, **Implemented**, **Tested**,
**Blocked**, **Platform-specific by design**.
A feature is only `Tested` when both platform integrations and their tests
have passed on the dated validation run. Physical Android devices were not
available in this environment; emulator validation is explicitly labelled.

Validation date: 2026-12-17.

## Validation evidence

- Web: `npm run typecheck` passed; `npm test` 35 test files passed / 1 skipped;
  313 tests passed / 1 skipped (314 total); `npm run build` passed;
  `npm run shared:validate` passed (18 shader programs validated for GLSL ES
  3.00 + Vulkan SPIR-V + spirv-val); `npm run server:test` ctest 3/3 passed.
- Android build: `npm run android:build` (`:app:assembleDebug`) passed;
  `npm run android:test` (`:app:testDebugUnitTest`) passed (no unit test
  sources in `:app`; C++ core tests run through ctest);
  `android/app/build/outputs/apk/debug/app-debug.apk` (arm64-v8a + x86_64)
  installs via adb.
- Android emulator: Android 15 x86_64 `ie_test` (SwiftShader Vulkan, no audio
  device, `wm size 1280x640`, `wm density 160`). Verified menu/briefing/TT/CTF/
  pause/result/settings/about flows, touch + keyboard controls, settings
  persistence across process restart, and HOME/resume window recreation
  (`APP_CMD_TERM_WINDOW` → `APP_CMD_INIT_WINDOW`, frame counter preserved).
  `AudioEngine` loaded 25 SoundPool cues and MediaPlayer reported the looping
  soundtrack started (`-no-audio` emulator: audible output not verified).
- Visual comparison: emulator 1280x640 screenshots were compared against the
  Web app rendered at 1280x640 (Vite preview of `dist/`, Chrome headless
  SwiftShader). Main Menu, Single Player, Time Trial/CTF menus, Tracks,
  Briefing, Settings, About, Pause, Result, game HUD (TT/CTF countdown and
  combat) were checked side by side and with text/metric pixel boxes; remaining
  visible differences are listed below (no post chain / focus blur, HUD font is
  Noto Sans vs browser `system-ui`, some background timing/rotation phase).
  There is no automated SSIM/PSNR comparison harness yet.

## Shared foundation

| Feature | Shared implementation | Web implementation | Android implementation | Test coverage | Performance status | Visual parity | Known limitations | Status |
|---|---|---|---|---|---|---|---|---|
| Converted game content (models, levels, textures, sounds, fonts) | `shared/assets/` (canonical: 29 game model JSON + 2 manifests, 26 level JSON + INDEX, 42 textures + 16 object textures, 26 MP3, Airstrike + DejaVu Sans Regular/Bold + Noto Sans Regular/Bold fonts with licences) | Vite plugin serves/copies shared assets; loaders unchanged | Gradle Sync packs into APK `assets/assets/`; native AAssetManager + stb_image + stb_truetype | `tests/model.test.ts`, `tests/levels.test.ts`; native load exercised on emulator (all 16 sim models, fonts, 25 audio cues) | Web baseline recorded; native startup loads 16 models and 25 cues | Native scene/menus/audio use the same files | Models are inline v1 JSON; no `.bin` sidecars present despite v2 docs; native has no LOD loading yet | Tested (Web unit; Android emulator subset) |
| Shader algorithms | `shared/shaders/` (18 programs, 32 stages) | Vite shader plugin; HUD/menu unified on `ui/quad`; all inline GLSL removed | `tools/shader-build.mjs` generates Vulkan GLSL 450 + SPIR-V + `shader_layout.json`; Gradle packages all SPIR-V; native instantiates lit (4 variants), unlit (3 variants), bbq, smoke, plume, glow, ui_quad | `npm run shared:validate`, `tests/shared-config.test.ts` | Shader cost not profiled on device | lit/unlit/bbq/smoke/plume/glow/ui_quad render on emulator; post chain and UI panel/border/cursor shaders not instantiated | Post shaders validate/package but native has no offscreen post chain yet | Tested (compilation/interface); rendering parity in progress |
| Gameplay/physics/AI simulation | `shared/engine/src` C++17 `ie_core` (sim/objects/octree/AI/match/proto/json/gzip/config_loader) + Web TS simulation | TS `src/game/*` (offline/host), TS physics presets loaded from `shared/config/physics.json` | Android links `ie_core`; `EngineHost` ticks `ie::Game` at 30 Hz, maps PlayerInput, consumes sfx/voices/explosions | C++ `test_sim`, `test_config`; Web Vitest; emulator TT/CTF countdown, thrust flight, combat, pause/leave/result | Emulator 12-56 FPS depending scene under SwiftShader (see performance doc) | Gameplay scene/HUD compared on emulator | Web still uses TS gameplay (WASM migration evaluated, not started); C++/TS deterministic replay parity tests not added yet | In progress |
| Configuration data | `shared/config/{gameplay,graphics,physics,controls,audio,device-profiles,protocol}.json` version 1 | `config.ts` + `physics.ts` import shared JSON | Native loads gameplay/graphics/device-profiles/voices/sfx from APK config/ | `tools/validate-shared.mjs`; `tests/shared-config.test.ts`; C++ `test_config` | n/a | n/a | Protocol/graphics values not yet consumed in all code paths | Implemented |
| Graphics capability/quality profiles | `shared/engine/include/ie/rhi.hpp` + `device-profiles.json` | WebGL2 extension capability checks (float targets) | Vulkan feature/format/memory queries; profile selection logged (`high` on emulator) | C++ `test_config` selection/downshift tests | Selection only; dynamic scaling not yet implemented | n/a | No ADPF/thermal/dynamic resolution yet | Implemented (selection) |

## Web platform features (existing)

| Feature | Web implementation | Test coverage | Status |
|---|---|---|---|
| Boot screens, main menu, WebGL menus | `src/game/ui/menuui.ts`, `screens.ts`, router | `tests/menus.test.ts`, `tools/boot-e2e.mjs`, `tools/ui-e2e.mjs` | Tested |
| Offline CTF / TT / KOTS / SURV gameplay | `src/game/instance.ts`, `objects.ts`, `ai.ts`, `map.ts` | Vitest suite + headless probes | Tested |
| WebGL 2 renderer + 6-stage post chain | `src/engine/renderer.ts`, `post.ts`, `draw.ts` | `tools/verify.mjs`, unit tests | Tested |
| Physics, collision, octree culling | `src/game/physics.ts`, `src/engine/octree.ts`, `frustum.ts` | `tests/physics.test.ts`, `tests/frustum.test.ts` | Tested |
| Models validation/LOD/ray tests | `src/engine/model.ts` | `tests/model.test.ts` | Tested |
| Touch/keyboard/gamepad input | `src/game/controls.ts`, `gamepadwatch.ts`, HUD pointer layer | Browser e2e | Tested |
| Audio (WebAudio SFX/voices/music + party analyser) | `src/game/audio.ts`, `musicfile.ts` | `tools/verify.mjs`, `tests/musicfile.test.ts` | Tested |
| HUD/menus painted into GL frame | `hud3d.ts`, `overlay.ts`, `vrpanel.ts` | screenshot/e2e tooling, unit tests | Tested |
| WebXR + gaze/dwell UI | `xr.ts`, `vr.ts`, `vrpanel.ts` | `tests/vrpanel.test.ts`, `tests/vr.test.ts`, `camera-vr` | Tested |
| WebSocket asset channel | `netclient.ts`, `assetfetch.ts`, `tools/asset-server.mjs` | `tests/net.test.ts` | Tested |
| Nostr identity/relays/DMs | `src/game/nostr/*` | `tests/nostr.test.ts`, `nip04`, `mp-crypto`, `mp-cert` | Tested |
| WebRTC browser-hosted rooms | `src/game/mp/manager.ts`, `host.ts`, `roomui.ts` | `tests/mp-rooms.test.ts`, `mp-host`, browser e2e tools | Tested |
| Dedicated C++ server + protocol | `server/`, `src/game/netgame.ts`, `protocol.ts` | `tests/net.test.ts`, `server:test`, `server-mp-e2e` | Tested |
| Lightning/NWC wallet + shop + scores | `src/game/ln/*`, `wallet.ts`, `shop.ts`, `scores.ts` | `tests/nip04`, `scores`, `social` | Tested (manual/live wallet not exercised) |
| Web main landing page | `src/views/HomeView.vue`, `src/game/releases.ts` | Landing route, APK lookup, `/play` boot flow verified by headless browser | Tested |

## Android platform features

| Feature | Shared implementation | Android implementation | Test coverage | Performance status | Visual parity | Known limitations | Status |
|---|---|---|---|---|---|---|---|
| Native Android app shell (Kotlin, GameActivity, Compose diagnostics) | n/a | `MainActivity : GameActivity` with immersive system-bar hiding + `AudioEngine`; `SettingsActivity` Compose diagnostics; manifest/theme/resources, Gradle wrapper + AGP/CMake/NDK | `assembleDebug` passed; launched on Android 15 x86_64 emulator; lifecycle and flow navigation verified | n/a | n/a | SettingsActivity exported for diagnostics; physical device untested | Tested (emulator) |
| Vulkan swapchain + presentation | RHI capabilities | `vulkan_renderer.cpp`: instance/device/queue/swapchain/render pass/framebuffers/frames-in-flight, FIFO, identity preTransform, surface recreation, dynamic UBO ring + 8 MiB mapped vertex arena, staging UI upload inside frame command buffer | Emulator launch, HOME/resume TERM/INIT recovery, no Vulkan/validation crashes | Single forward pass to swapchain + UI; 36 draws/27k tris menu, 28/14k CTF, up to 37/38k combat (SwiftShader) | Compared on emulator vs Web | No offscreen post targets, no GPU timers, device-loss recovery not implemented | Tested (emulator sharing baseline) |
| Device capability detection + quality profile | `rhi.hpp`, `config_loader.cpp`, `device-profiles.json` | Vulkan format/extension/limit/memory queries; profile selector | C++ `test_config`; emulator log `quality profile: high` | n/a | n/a | No dynamic resolution/thermal/ADPF/Swappy integration | Implemented |
| Camera/projection + geometry + materials/lighting | shared model JSON + graphics/gameplay config | LookAtObject camera + menu fixed backdrop pose, Vulkan Y-flip/depth range, lit pipelines with shared BasicEffect-style uniforms, index winding flip, index-swapped mesh upload, texel textures, double-sided/additive Base approximation | Emulator TT/CTF/menu renders compared with Web screenshots | Included in main pass | TT/CTF match closely (HUD/scene color means within ~3-5% on emulator capture) | No LOD selection, no per-material alpha sorting, no distance fade, no skinning; lighting differs slightly at some angles | In progress |
| Sky/atmosphere | shared `unlit` shader + `graphics.json` skyHsb | Camera-locked Sky1 dome + per-level HSB + arena wall hex fade, KOTS sun/region spheres, miniStar and cloud billboards | Emulator screenshots | Included in main pass | Sky/menu/TT/CTF background match Web closely | No bloom / atmospheric post glow | In progress |
| Billboards/particles/smoke/flares/glow | shared `bbq`/`smoke`/`plume`/`glow` shaders | Generated 48^3 3D Perlin noise + 7 cloud sprites; procedural cloud billboards from level `cloud` entries; miniStar sprite billboards; engine plumes + core/halo/reticle glows; ship/missile smoke trails; explosion glow shells + smoke from shared `ExplosionEvent` | Emulator screenshots (TT countdown, CTF flight/combat) | Effect draws batched/flushed; no per-draw heap allocation in draw path | Engine/plume/glow/clouds visually close to Web; smoke soft-depth uses 1x1 dummy depth (no scene depth copy) | Soft particle depth fade not real; no debris fragments or additive lens flare ghosts | In progress |
| Post-processing (motion blur, lens flare, focus veil, zoom blur) | shared post shaders compiled | Not instantiated. Compensating approximations: native software overlay upload mirrors the Web overlay FBO composite response; Base semi-transparent response mirrored with two additive passes; menu/pause/result letterbox bars get a static teal focus-veil tint | Side-by-side emulator/Web captures | No post passes cost (single pass) | Menus/HUD brightness/translucency matched; sidebars approximated; no blur/zoom/flare | Full 6-stage Web post chain missing (no offscreen targets, bloom, velocity motion blur, lens flare, zoom blur, true focus veil) | In progress |
| HUD / game UI (native engine) | shared `ui/quad` shader, controls/gameplay config, bundled fonts | Software `Painter` (1024x512 RGBA, straight-alpha Canvas2D-like source-over, `stb_truetype` DejaVu Sans for menus / Noto Sans for HUD, PNG blits via stb_image); painted HUD at 20 Hz and menu at 4 Hz; complete menu flow: Main Menu, Single Player, CTF/TT difficulty, Tracks, KOTS/SURV, Briefing (roster/filter/AI labels/scroll/Add Bot/start), Settings (General/Controls tabs, sliders, colour cycling, checks, Data), About, Message; Pause with Settings/Leave; Result with medal; HUD score/clock/life/speed/aim/markers/timer/countdown/touch controls/chrome/ms | Emulator captures compared vs Web settings/about/briefing/menu/pause/result/HUD; settings toggles/cycles + save/reload verified | Software painter not GPU-timed; menus 4 Hz, HUD 20 Hz; log samples 20-50 FPS under SwiftShader 1280x640 | Matches Web layouts/typography closely (text/metric boxes within 1-4 px for HUD/About; font family differs slightly) | No hover states; settings text fields/colour picker modal/music file picker simplified (cycles values); no button hover/focus; UI glyph AA/shadows approximate Canvas2D; software painter cost should be profiled on device | In progress |
| Shared gameplay via C++ engine | `ie_core` (`ie::Game`, levels/models/config) | EngineHost supports level start/restart, Background menu backdrop spin (18 deg/s), level lifecycle, countdown, HUD data, announcements from voice table, sfx/voice/explosion event consumption, pause/leave-to-briefing, result hand-over; settings persist in app files dir (`ie_settings.txt`) | C++ `test_sim`/`test_config`; emulator TT/CTF flows, briefing start, pause resume/leave, result screen debug hook, settings persistence across restart | 30 Hz simulation step loop | n/a | No high-score/ghost persistence, no networking, no replay determinism tests | In progress |
| Native input + touch controls | `shared/engine/include/ie/platform.hpp` `InputState` + `controls.json` | Web Control layout: left 2/3 virtual stick with press-origin + per-axis deadzone, vertical accelerator track on right (cruise persists), three 96px buttons (fire/homing/nitro), keyboard `W/A/S/D`/arrows steer, `C` thrust, `Space` fire, `M` homing, `Shift/N/B` nitro, `Esc`/Back; game-chrome pause button | Emulator touch swipe thrust (SPD 64 + plume), button presses, pause/resume/leave, briefing start verified; keyboard Back verified | Touch input processed per event; no per-frame allocations | HUD touch controls match Web positions | No gamepad, gyro or VR input; no configurable touch layout UI | In progress |
| Native audio | shared audio event names + `shared/assets/sounds` + `gameplay.json` voices/sfx | `AudioEngine.kt` (SoundPool 16 streams, 25 preloaded MP3 cues; MediaPlayer looping `sound.mp3`) via JNI from native thread; voice/sfx events mapped from shared sim + voice text notifications; music volume setting live-applied; pause/resume on lifecycle | Emulator log: `AudioEngine ready: 25 cues`, `music started (volume=0.5)`, no errors; sfx path executed (button/combat) | Native MediaPlayer/SoundPool; no decoding on render thread | n/a | Emulator runs `-no-audio`, so audible output not verified; no party-mode analyser, custom music picker, or spatial mixer beyond pan | Implemented (emulator path, not audibly verified) |
| Android lifecycle/surface/context recovery | EngineHost separates CPU `Game` from GPU resources | TERM_WINDOW destroys swapchain/pipelines/surface; INIT_WINDOW recreates; CPU state preserved; immersive bars restored on focus; audio paused/resumed | Emulator HOME/resume test (TERM/INIT, frame counter continued) | n/a | n/a | Device loss (`VK_ERROR_DEVICE_LOST`) recovery and memory-pressure handling not implemented/tested | Tested (surface lifecycle, emulator) |
| Multiplayer interoperability (WebRTC/Nostr/server) | shared protocol config + C++ proto in `ie_core` | Main menu entry currently opens an honest "still being ported" message screen | `test_sim`/`net.test.ts` cover existing codec; Android not tested | Not started | n/a | Native WebSocket/WebRTC/Nostr stack not implemented; Web-only for now | Not started |
| Social / Hangar / Shop / Wallet / NWC | NIP-47 protocol + screens data | Main menu entries open honest porting-status message screen (Shop an internal route target) | Not started | n/a | n/a | Native identity/Nostr DMs/wallet/shop/hangar/aimbot UI and Android Keystore integration not implemented; Web version required | Not started |
| Performance instrumentation + debug overlay | shared metric ideas; web perf probe | Native period log: fps, frame interval, draws, triangles, frame count, screen id; HUD ms toggle (`showMs`); `Renderer::Stats`; optional adb system properties `debug.ie.level` / `debug.ie.result` for automation | Emulator log samples recorded | Emulator baseline recorded (SwiftShader); no GPU timers | n/a | No per-pass GPU timing, frame-time percentiles, memory/network metrics, debug overlay; no ADPF | In progress |
| Visual parity scenes/screenshots | deterministic harness needed | Web screenshots captured at 1280x640 via Chrome headless; Android screenshots captured via adb at 1280x640 | Manual side-by-side + bbox/pixel-mean checks; no automated SSIM/PSNR harness yet | n/a | Main menu/About/HUD boxes align within ~1-4 px; scene mean colors match menu/HUD closely | Remaining gaps: no post bloom/blur, simplified focus veil, HUD system-ui font (Noto Sans) vs web font, procedural cloud/smoke visual detail differs slightly | In progress |

## Platform-specific by design

| Concern | Web | Android | Reason |
|---|---|---|---|
| Windowing/lifecycle | Browser tab, Page Visibility, WebGL context loss | GameActivity surface lifecycle, Vulkan swapchain recreation, immersive system bars | Platform lifecycle APIs |
| Input devices | Pointer/keyboard/gamepad/WebXR | Touch/keyboard (WASD/C/Space/M/Shift/N/B/Back); gamepad/gyro planned | Platform input APIs |
| Audio output | WebAudio buffers/analyser | SoundPool + MediaPlayer via JNI (AAudio/Oboe native mixer planned for low latency/party analyser) | Platform audio APIs |
| Secure storage | Browser localStorage with documented limits | Internal files for settings now; Android Keystore + encrypted prefs planned for secrets | Platform security model |
| Networking integration | Browser WebSocket/WebRTC/WebCrypto | Native sockets/libdatachannel/OpenSSL or platform crypto planned | Browser vs native stacks |
| Shader interface | GLSL ES 3.00 uniforms/VAO | Vulkan GLSL/SPIR-V UBO/descriptor sets/pipelines | Different graphics APIs; algorithms shared |
