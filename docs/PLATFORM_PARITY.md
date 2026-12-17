# Platform Parity — Web and Android

Status values: **Not started**, **In progress**, **Implemented**, **Tested**,
**Blocked**, **Platform-specific by design**.
A feature is only `Tested` when both platform integrations and their tests
have passed on the dated validation run. Physical Android devices were not
available in this environment; emulator validation is explicitly labelled.

Validation date: 2026-12-17 (post-chain + HUD/flicker follow-up).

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
- Follow-up validation: full shared post chain instantiated natively (sky /
  scene+depth / billboards / blur / lens-flare bright+blur / focus veil
  scene+blur / composite / HUD after composite); emulator rendered menus,
  pause, TT countdown/speed zoom, CTF combat with smoke and lens flare without
  Vulkan/Android errors. HUD markers now draw the object's icon at the
  projected screen position (in-frustum ships no longer show only `_over`
  brackets) and enemy contours use flood-filled outer rings. Flicker fixes:
  per-slot HUD texture version/mode tracking plus single-frame-in-flight
  offscreen targets eliminate stale-frame alternation and target races.
  Re-ran `npm test` (313 passed/1 skipped), `npm run shared:validate`
  (18 programs), `npm run build`, `ctest` 3/3, `:app:assembleDebug`; all pass.

## Shared foundation

| Feature | Shared implementation | Web implementation | Android implementation | Test coverage | Performance status | Visual parity | Known limitations | Status |
|---|---|---|---|---|---|---|---|---|
| Converted game content (models, levels, textures, sounds, fonts) | `shared/assets/` (canonical: 29 game model JSON + 2 manifests, 26 level JSON + INDEX, 42 textures + 16 object textures, 26 MP3, Airstrike + DejaVu Sans Regular/Bold + Noto Sans Regular/Bold fonts with licences) | Vite plugin serves/copies shared assets; loaders unchanged | Gradle Sync packs into APK `assets/assets/`; native AAssetManager + stb_image + stb_truetype | `tests/model.test.ts`, `tests/levels.test.ts`; native load exercised on emulator (all 16 sim models, fonts, 25 audio cues) | Web baseline recorded; native startup loads 16 models and 25 cues | Native scene/menus/audio use the same files | Models are inline v1 JSON; no `.bin` sidecars present despite v2 docs; native has no LOD loading yet | Tested (Web unit; Android emulator subset) |
| Shader algorithms | `shared/shaders/` (18 programs, 32 stages) | Vite shader plugin; HUD/menu unified on `ui/quad`; all inline GLSL removed | `tools/shader-build.mjs` generates Vulkan GLSL 450 + SPIR-V + `shader_layout.json`; Gradle packages all SPIR-V; native instantiates lit (opaque/blend/double-sided), unlit (sky/scene/blend), bbq, smoke, plume, glow, ui_quad, post_bright, post_blur, post_focus_scene, post_composite | `npm run shared:validate`, `tests/shared-config.test.ts` | Shader cost not profiled on device; SwiftShader multi-pass cost recorded in performance doc | Full 6-stage post chain + menus/HUD render on emulator; post_motion_blur/post_velocity_debug and UI panel/border/cursor shaders validate/package but are unused (motion blur/velocity not called by Web present()) | Post motion/velocity shaders are legacy/unused on Web too; no hardware GPU timings | Tested (compilation/interface + emulator rendering) |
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
| Vulkan swapchain + presentation | RHI capabilities | `vulkan_renderer.cpp`: instance/device/queue/swapchain, 5 render passes (swap composite, sky, scene+depth, billboards+depth, post colour), offscreen targets (sky/scene/bb/half blur/quarter flare+focus/depth copy), FIFO, identity preTransform, surface recreation, dynamic UBO ring + mapped vertex arena, per-slot HUD staging upload inside frame command buffer | Emulator launch, HOME/resume TERM/INIT recovery, no Vulkan/Android errors; post chain screenshots verified | Single frame in flight; ~10-14 FPS at 1280x640 SwiftShader with full post chain; 36-48 draws incl. post passes | Compared on emulator vs Web | No GPU timers, device-loss recovery not implemented; offscreen targets not double-buffered | Tested (emulator) |
| Device capability detection + quality profile | `rhi.hpp`, `config_loader.cpp`, `device-profiles.json` | Vulkan format/extension/limit/memory queries; profile selector | C++ `test_config`; emulator log `quality profile: high` | n/a | n/a | No dynamic resolution/thermal/ADPF/Swappy integration | Implemented |
| Camera/projection + geometry + materials/lighting | shared model JSON + graphics/gameplay config | LookAtObject camera + menu fixed backdrop pose, Vulkan Y-flip/depth range, lit pipelines with shared BasicEffect-style uniforms, index winding flip, index-swapped mesh upload, texel textures, double-sided/additive Base approximation | Emulator TT/CTF/menu renders compared with Web screenshots | Included in main pass | TT/CTF match closely (HUD/scene color means within ~3-5% on emulator capture) | No LOD selection, no per-material alpha sorting, no distance fade, no skinning; lighting differs slightly at some angles | In progress |
| Sky/atmosphere | shared `unlit` shader + `graphics.json` skyHsb | Camera-locked Sky1 dome + per-level HSB + arena wall hex fade, KOTS sun/region spheres, miniStar and cloud billboards | Emulator screenshots | Included in main pass | Sky/menu/TT/CTF background match Web closely | No bloom / atmospheric post glow | In progress |
| Billboards/particles/smoke/flares/glow | shared `bbq`/`smoke`/`plume`/`glow` shaders | Generated 48^3 3D Perlin noise + 7 cloud sprites; procedural cloud billboards from level `cloud` entries; miniStar sprite billboards; engine plumes + core/halo/reticle glows; ship/missile smoke trails; explosion glow shells + smoke from shared `ExplosionEvent` | Emulator screenshots (TT countdown, CTF flight/combat) | Effect draws batched/flushed; no per-draw heap allocation in draw path | Engine/plume/glow/clouds visually close to Web; smoke soft-depth uses 1x1 dummy depth (no scene depth copy) | Soft particle depth fade not real; no debris fragments or additive lens flare ghosts | In progress |
| Post-processing (6-stage chain: sky, models, billboards, blur, UI, composite; lens flare, focus veil, zoom blur) | shared `post/bright`, `post/blur`, `post/focus_scene`, `post/composite` shaders | `src/engine/post.ts` present(): targets, depth copy, blur/flare/focus/scene passes, composite | Native `VulkanRenderer`: offscreen RGBA8 sky/scene(+D24S8 depth)/billboards targets; half-res copy+separable blur; quarter-res bright+blur lens flare using `_flare2.png`; quarter-res focus scene+blur (enabled when `PostSettings.hasFocus/focusStrength>0`; Web flat default is 0); final composite samples sky+blur+models+billboards+flare+UI+sceneBlur with focus rect/tint/feather/strength/border, zoom center/radius/16 samples, flare 0.45, exposure knee 0.55; depth image copied before billboard pass for soft-particle smoke; live-game HUD drawn straight-alpha after composite (Web HudOverlay path), menus/pause/result drawn through the Web-style UI FBO response and mixed by composite; texture loader zeroes hidden RGB of alpha-0 pixels to match browser image upload (`_flare2`, `_hexagon` masks) | Emulator captures (menu, pause, TT countdown/speed zoom, CTF combat/smoke) with no Vulkan/Android errors; no automated image-diff | SwiftShader 1280x640 drops to ~10-14 FPS (multi-pass); hardware GPU untested | TT countdown scene/HUD pixel means match Web within <1%; menu panel means match Web within ~1%; lens-flare/zoom/bloom/focus code path matches Web present() | Single frame in flight (`kFramesInFlight=1`) to avoid shared offscreen-target races (no double-buffered targets yet); no separate sharp-ships pass after zoom blur; focus scene blur is exact port but flat Web leaves focusStrength=0; motion_blur/velocity_debug shaders unused | Tested (emulator rendering; parity harness pending) |
| HUD / game UI (native engine) | shared `ui/quad` shader, controls/gameplay config, bundled fonts | Software `Painter` (1024x512 RGBA, straight-alpha Canvas2D-like source-over, `stb_truetype` DejaVu Sans for menus / Noto Sans for HUD, PNG blits via stb_image); painted HUD at 20 Hz and menu at 4 Hz; complete menu flow: Main Menu, Single Player, CTF/TT difficulty, Tracks, KOTS/SURV, Briefing (roster/filter/AI labels/scroll/Add Bot/start), Settings (General/Controls tabs, sliders, colour cycling, checks, Data), About, Message; Pause with Settings/Leave; Result with medal; HUD score/clock/life/speed/aim/markers/timer/countdown/touch controls/chrome/ms. Live HUD drawn straight-alpha post-composite (Web HudOverlay path); menus drawn via UI FBO response. In-frustum ship markers draw the ship icon at the projected position with team tint and flood-filled enemy contour ring (not `_over` brackets only); projectToCanvas fixed for Vulkan Y-down NDC so aim/markers align over 3D objects; per-slot HUD texture version/mode eliminates flicker | Emulator captures compared vs Web settings/about/briefing/menu/pause/result/HUD; settings toggles/cycles + save/reload verified; Base_icon/HUD marker color now matches Web | Software painter not GPU-timed; menus 4 Hz, HUD 20 Hz | Matches Web layouts/typography closely (text/metric boxes within 1-4 px for HUD/About; font family differs slightly); HUD icons/translucency match Web straight-alpha HUD | No hover states; settings text fields/colour picker modal/music file picker simplified (cycles values); no button hover/focus; UI glyph AA/shadows approximate Canvas2D; software painter cost should be profiled on device | In progress |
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
