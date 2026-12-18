# AGENTS.md — Infinity Edge (Web + Android)

This file is the mandatory entry point for every agent working in this
repository. Read it in full before changing code, assets, shaders, build files
or protocol definitions. If an architectural decision changes, update this
file, `docs/ANDROID_MIGRATION_ARCHITECTURE.tex`, `docs/PLATFORM_PARITY.md` and
any affected document in `docs/` in the same change.

Repository: `hdlopesrocha/infinity-edge-web`
Primary targets: **Web** (Vue 3 + TypeScript + Vite + WebGL 2) and **Android**
(native Kotlin + GameActivity + NDK C++ + Vulkan; no WebView).

---

## 1. Project architecture (actual state at the time of writing)

```
src/                          Web application (Vue 3 + TS)
  engine/                     Raw WebGL 2 renderer
    gl.ts                     WebGL2 context init, resize, context-loss hooks
    renderer.ts               Frame loop, camera, targets, composite, UI passes
    draw.ts                   Lit/unlit model draws, billboards, smoke, flares
    post.ts                   Scene targets + 6-stage post chain
    model.ts                  Model JSON validation, GPU upload, LOD, ray tests
    texture.ts                Texture cache + mipmaps
    shaders.ts                GLSL ES 3.00 shader sources + link helpers
    hud3d.ts                  Canvas2D-painted HUD uploaded as a GL texture
    overlay.ts                Canvas2D-painted menu/lobby uploaded as a GL texture
    vrpanel.ts                World-space panel, border, gaze cursor (WebXR)
    camera.ts / math.ts       XNA-compatible camera + gl-matrix helpers
    frustum.ts / octree.ts    Frustum planes + 37_T OcTree (>32) culling
    noise.ts                  Deterministic 3D Perlin noise + cloud sprites
  game/                       Gameplay simulation + UI (TypeScript)
    instance.ts               GameInstance: build/update/draw/HUD
    map.ts                    GameMap: octree, timers, level object factory
    objects.ts                Ships, bullets, missiles, flags, asteroids, FX
    ai.ts / team.ts / life.ts / physics.ts / controls.ts
    resources.ts              RC: options, models, textures, audio facade
    config.ts                 Static model/team/texture/voice tables
    assetfetch.ts / netclient.ts  WS asset channel with HTTP fallback
    levels.ts / agents.ts     Level JSON catalogue + briefing roster
    ui/                       WebGL UI: menus, lobby, room, pause, screens
    nostr/                    Dependency-free BIP-340/NIP-04/Nostr relay client
    mp/                       Nostr rooms + WebRTC data-channel multiplayer
    wasm/                     Generated Emscripten module + transport/bridge
                              for shared C++ ie_core (offline + room host)
    ln/nwc.ts                 NIP-47 Lightning wallet (NWC)
    wallet.ts / shop.ts / scores.ts / social.ts
    audio.ts                  WebAudio SFX, voices, described music loop
    vr.ts / xr.ts             WebXR session + world-space UI
shared/assets/                Canonical game content served by Vite/Android (see §4)
shared/                       Cross-platform sources (shaders, config, C++ core, assets)
shared/engine/src/           Shared C++17 core (moved from server/src in Phase 1):
  sim.h, sim_*.cpp, ai.cpp, match.cpp, proto.*, json.*, gzip.*, config_loader.*
shared/engine/wasm/          WebAssembly C API bridge (Session/MatchStream/host
                              views) compiled to src/game/wasm/ie_wasm.js
shared/engine/include/ie/    Thin RHI capability/profile + platform adapter headers
server/                       C++17 authoritative game server + dedicated room
  src/session.cpp             WebSocket session adapter (links ie_core)
  src/dedicated.cpp           Nostr + libdatachannel dedicated room
  src/nostr*.cpp, ws*.cpp, crypto.*  Relay/WebRTC/HTTP/crypto stack (server-only)
  tests/                      test_sim, test_nostr (ctest)
android/                      Native Android application (Kotlin + C++/Vulkan)
  app/src/main/java/...       GameActivity + Compose shell + JNI boundary;
                              GameServices/Nostr/RelayPool/NWC, MpClient/MpCrypto/
                              MpProtocol/VoiceChat, WebRtcNative JNI wrapper
  app/src/main/cpp/           Native engine host, Vulkan backend, JNI bridge,
                              shared MatchStream host/guest multiplayer, webrtc_guest
  app/src/main/assets/        Packaged copy of shared/assets + SPIR-V + config
  app/build/webrtc-deps/      Generated cache: mbedTLS v3.6.8 + libdatachannel
                              v0.23.2 (fetched by tools/prepare-android-webrtc.mjs)
tests/                        Vitest unit/integration tests (TS)
tools/                        Conversion, manifests, e2e/browser probes, shader build
docs/                         Architecture, parity, performance, protocol docs
```

Key existing invariants:

- `shared/engine/src/sim_*` is the canonical rendering-free **shared C++**
  gameplay simulation (`sim.h` documents the remaining differences). Android,
  the server, Web offline play and browser-hosted rooms all run it; do not fork
  a second C++ gameplay implementation.
- Web gameplay (`NetGame`) is render-only over the binary protocol: offline
  and browser-hosted rooms feed it the shared `ie_core` WASM local session /
  host stream, and `?game=...` feeds it the C++ WebSocket server. The legacy
  TS `GameInstance` remains for the menu backdrop, the deterministic parity
  oracle and headless tests.
- `src/game/wasm/ie_wasm.js` is generated by `npm run wasm:build` (Emscripten
  7.0.5, zlib port, single-file); commit the rebuilt file with shared-engine
  changes — `tests/wasm-parity.test.ts` verifies its source SHA-256 stamp.
- Assets live in `shared/assets/` as the single canonical source consumed by
  the Web build (Vite plugin) and the Android packaging step (Gradle Sync).
- Shaders are extracted from TypeScript into `shared/shaders/` and compiled
  from that single source for WebGL 2 and Vulkan GLSL/SPIR-V.

## 2. Cross-platform development policy (non-negotiable)

1. **Both platforms are first-class.** Web and Android must both keep building
   and running after every change. Never leave a platform silently broken.
2. **Shared-first.** Before writing code, determine whether it belongs in
   shared gameplay/physics/AI/data/protocol/config/shader algorithms. Put it
   there first, then integrate it into both platforms. Platform-specific code
   is limited to genuine platform boundaries: graphics API integration, window
   and surface management, lifecycle, input devices, audio output, file access,
   secure storage, permissions, native networking.
3. **No duplicate gameplay.** Do not create two independent implementations of
   the same rule. Migrate incrementally; when the TS and C++ cores disagree,
   document the difference and converge rather than silently diverging.
4. **No WebView shortcut.** The Android application must render natively with
   Vulkan (OpenGL ES only as an optional compatibility backend) and never load
   the Vue application in a WebView.
5. **Mandatory workflow for every task:**
   inspect the Web implementation → inspect the Android implementation →
   identify shared functionality → define the shared interface/implementation →
   identify platform adapters → implement shared → integrate both →
   add shared tests + platform tests → build Web → build Android →
   verify no regression → update `docs/PLATFORM_PARITY.md`.
6. A feature is not complete because it works on one platform. If a feature
   cannot be supported on a platform, document the reason and the alternative
   behavior in `docs/PLATFORM_PARITY.md`.

## 3. Shader development rules

- **Single source of truth:** shader algorithms live in `shared/shaders/`,
  organized by functionality (`common/`, `lit`, `unlit`, `billboards`, `smoke`,
  `plume`, `glow`, `post/`, `ui/`). Never copy a complete shader into another
  platform directory to make it compile.
- WebGL 2 integration uses Vite raw/processed imports from `shared/shaders`
  (see `tools/vite-shader-plugin.mjs`). No inline GLSL copies in TypeScript.
- Vulkan integration compiles the same shared sources with
  `tools/shader-build.mjs` (strip `precision`, add SPIR-V header, group
  uniforms into a std140 UBO with explicit set/binding layouts, assign varying
  locations). Backend interface details are generated wrappers, not duplicated
  algorithms.
- Shared sources use portable GLSL that is valid GLSL ES 3.00 after include
  resolution. Avoid ES-only constructs that cannot be wrapped for Vulkan
  (`gl_FragColor`, implicit locations on fragment outputs, sampler precision
  quirks). Use `layout(location=N)` on vertex inputs and fragment outputs;
  varyings are matched by name on WebGL and assigned locations by the Vulkan
  generator.
- Run `npm run shaders:validate` (glslangValidator ES + Vulkan SPIR-V +
  `spirv-val`) before committing. CI/unit tests must fail on shader errors or
  interface drift (`shared/shaders/shaders.json`).
- Preserve visual semantics: color-space, winding (shared assets are
  clockwise/D3D; Web flips winding on upload), depth range and blending must be
  explicitly matched per backend.

## 4. Asset management rules

- Source assets are the converted 2013 content (models JSON, textures, sounds,
  levels, font). They are shared verbatim across platforms; do not duplicate
  files per platform.
- **Do not edit generated assets by hand.** Regenerate with
  `tools/convert-xnb.mjs`, `tools/convert-levels.mjs`, `tools/copy-assets.mjs`,
  `tools/asset-manifest.mjs`, `tools/sim-manifest.mjs`.
- Preserve original source assets; platform-specific packaging (KTX/ASTC,
  Vulkan-friendly binaries) happens at build time into derived output folders
  and is never committed as a second source copy.
- Every model JSON is validated against `validateModel` / native loader; asset
  hashes and versions are recorded in manifests.
- Current converted models are **version 1 inline JSON** (actual repository
  state); the version 2 binary-sidecar path remains supported by the Web
  loader, but the repository content has no `.bin` files. Document, do not
  assume.

## 5. Renderer architecture

- Web: WebGL 2; 6-stage post chain (sky, models+velocity, billboards/smoke,
  blur, UI, composite) with motion blur, lens flare, focus veil, zoom blur;
  octree frustum culling; instanced billboards (`shared/shaders/bbq.vert`,
  static corner quad + 8-float instance payload) shared with Vulkan; reusable
  typed smoke buffers; Perlin 3D smoke; volumetric flare plume; additive glow
  shells. `Post` separates presentation size from scaled scene targets
  (`setRenderScale`/opt-in quality tiers), `Renderer` owns central WebGL2
  capability detection, full per-frame submission/LOD counters,
  `exportMetrics()` and the opt-in `?perf=1` overlay. Preserve existing
  behavior and appearance; default quality/scale keeps the committed visual
  baselines.
- Android: Vulkan 1.1+ (preferred) with runtime capability detection; optional
  GLES backend only behind the same `RHI` interface. Tile-based GPU awareness:
  minimize render target count/attachments, use load/store ops (`DONT_CARE`/
  transient where valid), avoid unnecessary barriers, prefer subpasses where
  profitable.
- Graphics abstraction: `shared/engine/include/ie/rhi.hpp` defines capabilities
  + a thin backend interface with batched command recording. Keep hot paths
  free of per-draw allocations and avoid virtual dispatch inside tight loops
  where a switch/enum or command-list batch is cheaper. The native Vulkan
  renderer uses a block suballocator with separate host-mapped/device-local
  memory pools (never mix mapped host blocks with device-only resources),
  batched fence-tracked upload staging (no per-resource `vkQueueWaitIdle`),
  persistent per-slot descriptor sets with dynamic UBO offsets, pre-indexed
  uniform offsets, an in-memory `VkPipelineCache`, and shared instanced
  billboard rendering. These paths are validated on the emulator and must not
  be regressed by renderer changes.
- Rendering optimizations require measurements. Baseline first; document in
  `docs/RENDERING_PERFORMANCE.md` with hardware, resolution, quality settings,
  scene and method.

## 6. Performance requirements

- Targets: stable 60 FPS on capable Android devices, stable 30 FPS minimum on
  supported low-tier devices, consistent frame pacing (percentiles, not just
  average FPS), no uncontrolled GPU memory growth, no synchronous GPU readbacks
  in the normal loop, no repeated pipeline compilation, no avoidable
  full-resolution post passes.
- Dynamic quality/capability system: profiles Low/Medium/High/Ultra/Custom
  derived from actual capabilities and measured timing, not GPU name alone;
  smoothing + hysteresis to prevent oscillation; thermal awareness (ADPF /
  Android lifecycle thermal callbacks).
- Instrumentation (FPS, frame/CPU/GPU time, draw calls, pipeline switches,
  triangles, visible/culled objects, LOD distribution, memory, network) must
  exist on both platforms and be exposed only in debug builds/overlay.
- Never claim a speedup without before/after numbers.

## 7. Testing requirements

- Web unit/integration: `npm test` (Vitest); typecheck+build: `npm run build`.
- C++/shared: `npm run server:test` (ctest: `test_sim`, `test_nostr`).
- Shaders: `npm run shaders:validate` and unit test coverage.
- Android: `./gradlew :app:assembleDebug` and `:app:testDebugUnitTest`; native
  shader/asset loader checks; lifecycle/context-loss tests where tooling
  exists. If an SDK/device is unavailable, say so explicitly — never fabricate
  validation.
- Visual parity: deterministic reference scenes, screenshot comparisons with
  tolerances (SSIM/PSNR/color/depth/masks), maintain regression scenes.
- Multiplayer: protocol compatibility matrices (Web host+Android guest,
  Android host+Web guest, Android+Android, server+Web, server+Android).

## 8. Android development rules

- Kotlin for app integration (GameActivity where appropriate, Compose for
  OS-level UI), C++17 NDK for engine, CMake native build, Gradle app build.
- JNI only at well-defined boundaries (lifecycle/surface/input/asset/config/
  telemetry); no per-frame JNI calls in hot paths.
- Separate CPU game state from GPU resources. Handle surface destruction/
  recreation, context/device loss recovery, pause/resume, audio focus, thermal
  throttling, memory pressure without restarting the game.
- Handle asset loading off the render thread; use AAEnumeration/AssetManager
  on native side.
- Secure storage: Android Keystore for Nostr/NWC secrets; never log keys.
- Test on multiple GPU vendors where possible; record untested configurations.
- Minimum target: API 26+ (GameActivity requirement); Vulkan 1.1 baseline
  with feature checks; no hard dependency on newer extensions.

## 9. Web compatibility rules

- Do not break the existing Vue/TS/WebGL 2 app, routes, e2e hooks
  (`__ieRenderer`, `__ieGame`, `__ieNet`, `__ieAudio`), or hash-routed deep
  links.
- Preserve `npm run build`, `npm test`, `npm run typecheck`, and existing
  headless-browser verification tools.
- Shader imports must work in Vite dev, production build and Vitest.
- Keep the Web renderer first-class; shared C++/WASM integration must not
  regress load time or behavior.

## 10. Multiplayer compatibility requirements

- Preserve `docs/protocol.md` frame format (8-byte LE header, explicit gzip
  flag, 30 Hz snapshots) and `docs/multiplayer.md` Nostr kinds (30333, 1,
  25050, 5), room certificate + channel auth challenge semantics, and
  dedicated C++ server compatibility.
- Never silently change the protocol. Version and document any change; keep
  old Web clients working whenever possible.
- Shared message definitions/serialization live in shared code; Android must
  interoperate with Web and dedicated server, not create an Android-only
  protocol.

## 11. Agent coordination rules

- Roles: Architecture, Core Engine, Rendering, Android, Web, Multiplayer,
  QA/Performance, Integration. Define interfaces before parallel work; do not
  modify the same shared architecture independently.
- Every agent reads this file and checks `docs/PLATFORM_PARITY.md` before
  starting. Update parity and architecture docs when behavior/decisions change.
- Shared interfaces live in `shared/`; changes require reviewing both platform
  integrations. Do not leave obsolete shader copies, duplicate config tables
  or dead implementations behind.

## 12. Documentation requirements

Maintain, without contradictions:
- `docs/ANDROID_MIGRATION_ARCHITECTURE.tex` (compiled PDF alongside)
- `docs/PLATFORM_PARITY.md` (canonical feature parity matrix)
- `docs/RENDERING_PERFORMANCE.md` (measured baseline + optimizations)
- `docs/SHADER_ARCHITECTURE.md`
- `docs/BUILDING_ANDROID.md`
- Existing `docs/protocol.md`, `docs/multiplayer.md`, `docs/asset-formats.md`
- `README.md` for user-facing commands.

## 13. Definition of done

A change is done only when:
1. Shared implementation (if applicable) exists and is used by both platforms.
2. Web builds/typechecks/tests pass; Android builds (or unavailable toolchain
   is explicitly reported); relevant tests added.
3. No regression to visual/gameplay/multiplayer behavior verified.
4. `docs/PLATFORM_PARITY.md` and other affected docs updated honestly
   (statuses: Not started / In progress / Implemented / Tested / Blocked /
   Platform-specific by design).
5. Performance claims backed by measurements in
   `docs/RENDERING_PERFORMANCE.md`.

## 14. Android APK release standard (mandatory)

All hdlopesrocha projects with Android APKs share one GitHub Releases asset naming convention:

| Asset | Pattern | Purpose |
| --- | --- | --- |
| Versioned APK | `<App>-v<X.Y.Z>.apk` | Immutable APK for release tag `vX.Y.Z` |
| Latest alias | `<App>-latest.apk` | Byte-identical copy of the versioned APK, refreshed on every stable release |

Rules:
- Every stable GitHub Release MUST attach both the versioned APK and the latest alias (plus checksums/notes where the repo publishes them).
- Public download links MUST target the latest alias via `https://github.com/hdlopesrocha/<repo>/releases/latest/download/<App>-latest.apk` so they always resolve to the newest stable release.
- Never publish unsigned or mismatched release assets; never move, delete or reuse a published tag — bump the version instead.
- Keep `.github/workflows/release.yml`, `src/game/releases.ts`, release notes and portfolio links aligned with these asset names.
- For this repository `<App>` is `InfinityEdge`: `InfinityEdge-vX.Y.Z.apk` and `InfinityEdge-latest.apk`, for example:
  - `InfinityEdge-v1.1.34.apk`
  - `InfinityEdge-latest.apk`
  - latest URL: `https://github.com/hdlopesrocha/infinity-edge-web/releases/latest/download/InfinityEdge-latest.apk`
- The historical `InfinityEdge-android.apk` asset may remain attached for old clients, but new releases must always publish the versioned and latest-alias names. `.github/workflows/normalize-apk-assets.yml` backfills the standard names on the latest release when needed.

Release reminder: bump `versionName`/`versionCode` in `android/app/build.gradle.kts`, update `CHANGELOG`/notes, push tag `vX.Y.Z`; the **Release Android APK** workflow runs the visual gates, builds the APK, publishes `InfinityEdge-vX.Y.Z.apk`, `InfinityEdge-latest.apk`, legacy `InfinityEdge-android.apk` and checksums. After release run `npm run deploy` so https://hdlopesrocha.github.io/infinity-edge-web/ serves the updated landing page.
