# Platform Parity — Web and Android

Status values: **Not started**, **In progress**, **Implemented**, **Tested**,
**Blocked**, **Platform-specific by design**.
A feature is only `Tested` when both platform integrations and their tests
have passed on the dated validation run. Physical Android devices were not
available in this environment; emulator validation is explicitly labelled.

Validation date: 2026-12-17.

## Validation evidence

- Web: `npm run typecheck` passed; `npm test` 34 test files passed / 1 skipped;
  313 tests passed / 1 skipped (314 total);
  `npm run build` passed; `tools/verify.mjs` on `dist/` 16/17 checks passed
  (the headless Chrome frame-rate check reported 10 FPS under SwiftShader while
  the synchronous `tools/perf-probe.mjs` measured 2.0-2.5 ms/frame; an
  unmodified `HEAD` worktree also failed that same headless FPS check at 14 FPS,
  so this is environment/headless-RAF limited; see
  `docs/RENDERING_PERFORMANCE.md`).
- Shared/C++: `npm run shared:validate` passed; `ctest` 3/3 passed
  (`sim`, `nostr`, `shared_config`).
- Android: `npm run android:build` (`:app:assembleDebug`) passed; APK
  `android/app/build/outputs/apk/debug/app-debug.apk` (arm64-v8a + x86_64)
  installed and ran on Android 15 x86_64 emulator (SwiftShader Vulkan):
  Vulkan renderer init, shared `ie::Game` level `ctf-easy` at ~58 FPS loop,
  HUD strip, HOME/resume lifecycle (TERM/INIT window with preserved frame
  counter), and Compose `SettingsActivity` diagnostics all verified. No
  physical device validation yet.

## Shared foundation

| Feature | Shared implementation | Web implementation | Android implementation | Test coverage | Performance status | Visual parity | Known limitations | Status |
|---|---|---|---|---|---|---|---|---|
| Converted game content (models, levels, textures, sounds, font) | `shared/assets/` (canonical: 29 game model JSON + 2 manifests, 26 level JSON + INDEX, 42 textures + 16 object textures, 26 MP3, 1 font) | Vite plugin serves/copies shared assets; loaders unchanged | Gradle Sync packs into APK `assets/assets/`; native AAssetManager + stb_image | `tests/model.test.ts`, `tests/levels.test.ts`; native load exercised on emulator (all 16 sim models) | Web baseline recorded; native startup loads 16 models | Native scene renders sky/models from same textures | Models are inline v1 JSON; no `.bin` sidecars present despite v2 docs; native has no LOD/mipmap loading yet | Tested (Web unit; Android emulator subset) |
| Shader algorithms | `shared/shaders/` (18 programs, 32 stages) | Vite shader plugin; HUD/menu unified on `ui/quad`; all inline GLSL removed | `tools/shader-build.mjs` generates Vulkan GLSL 450 + SPIR-V + `shader_layout.json`; Gradle packages all SPIR-V | `npm run shared:validate` (glslang ES + SPIR-V + spirv-val), `tests/shared-config.test.ts` | Shader cost not profiled on device | lit/unlit/ui_quad rendered on emulator; rest not yet compared | 11 of 18 programs packaged but not yet instantiated in native pipelines | Tested (compilation/interface); parity in progress |
| Gameplay/physics/AI simulation | `shared/engine/src` C++17 `ie_core` (sim/objects/octree/AI/match/proto/json/gzip/config_loader) + Web TS simulation | TS `src/game/*` (offline/host), TS physics presets now loaded from `shared/config/physics.json` | Android links `ie_core`; `EngineHost` ticks `ie::Game` at 30 Hz | C++ `test_sim`, `test_config`; Web Vitest; emulator ctf-easy simulation running (speed 64, timer counting) | Emulator ~58 FPS loop with 21-53 draws | n/a | Web still uses TS gameplay (WASM migration evaluated, not started); C++/TS deterministic replay parity tests not added yet | In progress |
| Configuration data | `shared/config/{gameplay,graphics,physics,controls,audio,device-profiles,protocol}.json` version 1 | `config.ts` + `physics.ts` import shared JSON | Native loads gameplay/graphics/device-profiles from APK config/ | `tools/validate-shared.mjs`; `tests/shared-config.test.ts`; C++ `test_config` | n/a | n/a | Protocol/graphics values not yet consumed in all code paths | Implemented |
| Graphics capability/quality profiles | `shared/engine/include/ie/rhi.hpp` + `device-profiles.json` | WebGL2 extension capability checks (float targets) | Vulkan feature/format/memory queries; profile selection logged (`high` on emulator) | C++ `test_config` selection/downshift tests | Selection only; dynamic scaling not yet implemented | n/a | No ADPF/thermal/dynamic resolution yet | Implemented (selection) |

## Web platform features (existing)

| Feature | Web implementation | Test coverage | Status |
|---|---|---|---|
| Boot screens, main menu, WebGL menus | `src/game/ui/menuui.ts`, `screens.ts`, router | `tests/menus.test.ts`, `tools/boot-e2e.mjs`, `tools/ui-e2e.mjs` | Tested |
| Offline CTF / TT / KOTS / SURV gameplay | `src/game/instance.ts`, `objects.ts`, `ai.ts`, `map.ts` | Vitest suite + headless probes | Tested |
| WebGL 2 renderer + 6-stage post chain | `src/engine/renderer.ts`, `post.ts`, `draw.ts` | `tools/verify.mjs` (context loss, culling, DPR), unit tests | Tested |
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
| Web main landing page | `src/views/HomeView.vue`, `src/game/releases.ts` | Game overview, modes, GitHub Releases latest-APK lookup with releases-page fallback, Open Web Version CTA (`/play` boot sequence), live background preload progress/readiness from shared `GameCanvas`/`store.loading` | `tests/releases.test.ts`; landing route + background preload + CTA boot chain verified via `tools/boot-e2e.mjs` and headless browser | n/a | n/a | Android APK lookup depends on GitHub API availability/rate limit; falls back to the stable latest-release APK URL on transient API failure and the releases page when no APK release exists; landing page is Web-only by design | Tested |
| Performance instrumentation | `renderer.stats`, HUD ms setting, `tools/perf-probe.mjs` | perf probe + `docs/perf-baseline-web.json` | In progress (partial metrics) |

## Android platform features

| Feature | Shared implementation | Android implementation | Test coverage | Performance status | Visual parity | Known limitations | Status |
|---|---|---|---|---|---|---|---|
| Native Android app shell (Kotlin, GameActivity, Compose diagnostics) | n/a | `MainActivity : GameActivity`, `SettingsActivity` Compose, manifest/theme/resources, Gradle wrapper + AGP/CMake/NDK | `assembleDebug` passed; launched on Android 15 x86_64 emulator; Compose Activity screenshot verified | n/a | n/a | SettingsActivity exported for diagnostics; physical device untested | Tested (emulator) |
| Vulkan swapchain + presentation | RHI capabilities | `vulkan_renderer.cpp`: instance/device/queue/swapchain/render pass/framebuffers/frames-in-flight, FIFO, identity preTransform, surface recreation | Emulator launch, HOME/resume window TERM/INIT recovery, no Vulkan/validation crashes | 58 FPS emulator SwiftShader loop | Sky/models/HUD visible on emulator | Single render pass, no offscreen post targets yet; device loss recovery beyond surface loss not implemented | Tested (emulator) |
| Device capability detection + quality profile | `rhi.hpp`, `config_loader.cpp`, `device-profiles.json` | Vulkan format/extension/limit/memory queries; profile selector | C++ `test_config`; emulator log `quality profile: high` | n/a | n/a | No dynamic resolution/thermal/ADPF/Swappy integration | Implemented |
| Camera/projection + geometry + materials/lighting | shared model JSON + physics/config | `EngineHost` lookAtObject camera (Vulkan Y-flip/depth range), `VulkanRenderer` lit pipeline + BasicEffect uniforms + textures + index winding flip | Emulator render of ctf-easy ships/asteroids/sky; no image-diff harness yet | 13-22 draws, ~13-17k tris | Pending reference-scene comparison | No LOD selection, no per-material alpha sorting, no glow/plume/flare | In progress |
| Sky/atmosphere | shared `unlit` shader + `graphics.json` skyHsb | Sky dome camera-locked with Sky1 texture + HSB grade | Emulator screenshot | Included in main pass | Visual check on emulator | Atmosphere effects/cloud billboards not implemented natively | In progress |
| Billboards/particles/smoke/flares/glow | shared `bb`/`bbq`/`smoke`/`plume`/`glow` shaders compiled | Not yet instantiated | Shader validation only | Not started | Not started | miniStar/cloud decor skipped; explosions/smoke/flares omitted | Not started |
| Post-processing (motion blur, lens flare, focus veil, zoom blur) | shared post shaders compiled | Not yet instantiated | Shader validation only | Not started | Not started | Native currently renders forward directly to swapchain | Not started |
| HUD / game UI (native engine) | shared `ui/quad` shader + controls.json | HUD strip 1024x64 double-buffered texture rendered via `ui_quad` with viewport rect; text via stb_easy_font | Emulator screenshot shows level/HP/speed/score/time/FPS/draws/controls | HUD upload inside frame command buffer | Minimal HUD vs full Web HUD; no markers/life bars/menus | In-engine menus/lobby/multiplayer UI and touch button visuals not implemented; menu still needs entry flow | In progress |
| Shared gameplay via C++ engine | `ie_core` (`ie::Game`, levels/models/config) | `EngineHost` loads SIM.json/levels via AssetLoader, ticks fixed 30 Hz, maps input, frustum culls live objects | C++ `test_sim`/`test_config`; emulator ctf-easy runs (timer, speed) | Emulator 58 FPS | n/a | No game over/result UI, no level select UI, no audio events, no replays | In progress |
| Native input + touch controls | `shared/engine/include/ie/platform.hpp` `InputState` | GameActivity motion/key events -> touch stick + right-side fire/homing/nitro zones + WASD/Space/E/Q; `controls.json` shared | Emulator keyboard/touch path compiled; keyboard verified via screenshots/logs? (throttle default verified; touch handlers implemented, automated multi-touch test pending) | n/a | n/a | No gyro/gamepad mapping or configurable touch layout UI; throttle fixed at 1.0 | In progress |
| Android lifecycle/surface/context recovery | EngineHost separates CPU `Game` from GPU resources | TERM_WINDOW destroys swapchain/pipelines/surface; INIT_WINDOW recreates; CPU state preserved | Emulator HOME/resume test (frame counter continued) | n/a | n/a | Device loss (VK_ERROR_DEVICE_LOST) recovery and memory-pressure handling not implemented/tested | Tested (surface lifecycle, emulator) |
| Native audio (Oboe/AAudio) | shared audio event names/config | Pending | Not started | Not started | Not started | SFX/voice/explosion events are currently cleared each tick | Not started |
| Multiplayer interoperability (WebRTC/Nostr/server) | shared protocol config + C++ proto in `ie_core` | Pending native WebSocket/WebRTC/Nostr stack | `test_sim`/`net.test.ts` cover existing codec; Android not tested | Not started | n/a | Not started | Not started |
| Wallet/NWC with Android Keystore | NIP-47 protocol | Pending | Not started | n/a | n/a | Not started; identity/NWC still Web localStorage | Not started |
| Performance instrumentation + debug overlay | shared metric ideas; web perf probe | Native logs + HUD FPS/draws/cpu ms; `Renderer::Stats`; GPU timing absent | Emulator logs measured | Emulator baseline recorded; no GPU timers yet | n/a | No per-pass GPU timing, frame percentiles, overlay toggle or complete metric schema yet | In progress |
| Visual parity scenes/screenshots | deterministic harness needed | Web perf probe + verify; emulator screenshots captured manually | No automated SSIM/PSNR comparison yet | n/a | Pending | Not started | Not started |
| Multiplayer/room/wallet UI (native) | shared UI data/config | Pending | Not started | n/a | n/a | Not started | Not started |

## Platform-specific by design

| Concern | Web | Android | Reason |
|---|---|---|---|
| Windowing/lifecycle | Browser tab, Page Visibility, WebGL context loss | GameActivity surface lifecycle, Vulkan swapchain recreation | Platform lifecycle APIs |
| Input devices | Pointer/keyboard/gamepad/WebXR | Touch/keyboard/gyro/gamepad | Platform input APIs |
| Audio output | WebAudio | AAudio/Oboe (planned) | Platform audio APIs |
| Secure storage | Browser localStorage with documented limits | Android Keystore + encrypted prefs (planned) | Platform security model |
| Networking integration | Browser WebSocket/WebRTC/WebCrypto | Native sockets/libdatachannel/OpenSSL or platform crypto (planned) | Browser vs native stacks |
| Shader interface | GLSL ES 3.00 uniforms/VAO | Vulkan GLSL/SPIR-V UBO/descriptor sets/pipelines | Different graphics APIs; algorithms shared |
