# Rendering Performance

This document records measured rendering baselines and optimization results.
No optimization is claimed without before/after measurements on the same
hardware, resolution, quality settings and scene.

## Methodology

- Web baseline tool: `node tools/perf-probe.mjs` (headless Chrome via CDP,
  deterministic manual frame stepping where possible; see the tool header for
  exact steps). Parameters: window size, device scale factor, levels
  (`menu`, `tt-easy-01`, `ctf-easy`), warm-up frames, measured frames.
- Metrics: frame-time average / p50 / p95 / p99, FPS, renderer stats
  (`draws`, `culled`), visible objects, JS heap (`performance.memory` where
  available), GL renderer string.
- Android measurements (once the native app runs on a device/emulator) use the
  same scenes and record GPU vendor/renderer, thermal status, resolution,
  quality profile, percentile frame times and per-pass GPU timings.
- Software rasterization results (SwiftShader/llvmpipe) are useful for
  regression and correctness only **not** as a mobile GPU performance proxy.

## Environment — 2026-12-16 Web baseline

| Item | Value |
|---|---|
| Host CPU | AMD Ryzen 9 6900HX, 16 logical CPUs |
| Host GPU | AMD Radeon 6900HX integrated (Mesa/llvmpipe path in headless runs unless noted) |
| RAM | 27 GiB |
| OS | Linux (Ubuntu 24.04 toolchain) |
| Browser | Google Chrome 153.0.8010.47 (headless, SwiftShader via `--use-angle=swiftshader`) |
| Web build | `npm run build` at commit `6fa1a0c` + Phase 0/1 changes (see git) |
| Window / DPR | 800x480 CSS, deviceScaleFactor 1 (canvas backing store 800x480 unless level sets otherwise) |
| Quality settings | Defaults: detail 2, distance 192, billboards on, zoom blur on, motion blur/flare on |
| Audio | disabled/not measured |

## Baseline results — 2026-12-17

Measured by `node tools/perf-probe.mjs https://127.0.0.1:5175 --frames 30 --out docs/perf-baseline-web.json`
against the Vite dev server (shaders loaded from `shared/shaders`, assets from
`shared/assets`). Method: open scene, wait for preload/scene build, stop RAF,
warm up 5 frames, then time 30 synchronous `renderer.onFrame(33.333)` calls
with `gl.finish()` after every frame. This captures JS update + GL command
submission + SwiftShader execution in that environment; it is a deterministic
regression harness, not a real-mobile-GPU benchmark.

| Scene | Frames | Avg ms | p50 ms | p95 ms | p99 ms | Avg FPS | Draws | Culled | Live objects | Canvas |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| menu (Background) | 30 | 2.063 | 1.000 | 8.100 | 8.700 | 484.65 | 76 | 1064 | 562 | 800x393 |
| game tt-easy-01 | 30 | 2.457 | 2.000 | 4.900 | 10.500 | 407.06 | 59 | 21980 | 11008 | 800x393 |
| game ctf-easy | 30 | 2.000 | 2.000 | 3.200 | 3.800 | 500.00 | 63 | 38008 | 19023 | 800x393 |

Renderer string reported by WebGL: `ANGLE (Google, Vulkan 1.3.0 (SwiftShader
Device (Subzero) (0x0000C0DE)), SwiftShader driver)`. The `culled` counts are
dominated by the 10k miniStar / 1k cloud billboards plus 8k asteroids in
CTF Easy; draw calls stay ~60 thanks to octree frustum culling and per-texture
billboard batching. Wall-clock RAF measurements on a real GPU browser and Android device
measurements remain to be collected. The existing `tools/verify.mjs` acceptance
run on `dist/` passed 16/17 checks; its RAF-based "stable frame rate" check
reported 10 FPS in this headless SwiftShader environment. The unmodified
baseline commit `6fa1a0c` run in the same environment also failed that check
(14 FPS), confirming the low RAF cadence is environmental rather than a
regression from the shader/asset migration; the synchronous probe above
measures actual render work at ~2 ms/frame.

## Native Android baseline (emulator) — 2026-12-17

Environment: Android 15 x86_64 emulator `ie_test` (SwiftShader Device
(Subzero), Vulkan 1.3), emulator launched with `-no-audio`, display override
`wm size 1280x640`, `wm density 160`. Debug APK built from the working tree
(`arm64-v8a` + `x86_64`). These numbers are software-rasterizer correctness
measurements, **not** a mobile GPU performance proxy.

Scene set (shared `ie::Game`): Background menu backdrop (spinning ship/Base,
asteroids, miniStars, clouds), Time Trial `tt-easy-01` (Base interior, Arks,
10k miniStar billboards, 1k cloud billboards), CTF `ctf-easy` (19 ships, 8k
asteroids, 10k stars, 1k clouds) both at countdown and in combat. Native
renderer path: single forward pass (sky → lit models → additive/alpha
billboards/plumes/glows/smoke → UI quad) with shared SPIR-V shaders and a
1024x512 software-painted overlay uploaded inside the frame command buffer.

| Scene (1280x640 surface) | Draws | Triangles | Observed frame rate (log samples) | Notes |
|---|---:|---:|---:|---|
| Main menu backdrop (post chain) | 36 | 27,435 | ~10-14 FPS | Full 6-stage post chain; software-painted menu at 4 Hz |
| TT `tt-easy-01` countdown (post chain) | 37 | 7,877 | ~11-14 FPS | Sky/scene/bb + 4 half-res blur + 3 quarter-res flare + composite + straight HUD |
| CTF `ctf-easy` countdown/combat (post chain, pre-LOD baseline) | 35-48 | 14,320-31,048 | ~10-13 FPS | Depth copy, smoke, flare, zoom blur under SwiftShader |
| Native multiplayer `ctf-easy` (local `ie-server`, full post chain) | 42 | 38,327 | ~10-11 FPS | Synthetic remote scene from Scene/Snapshot frames, HUD from Hud frames (SPD 0-64, 10 teams) |
| Stereo split-view VR `tt-easy-01` (two eyes, full post chain each) | 106 | 17,622 | ~10 FPS | Per-eye camera offset ±0.25 units, two composites into the swapchain (clear + LOAD pass), per-eye HUD; ~2x scene/post cost under SwiftShader |
| CTF `ctf-easy` after LOD selection + fade + dynamic quality (1.1.9) | 34-83 | 2,385-6,687 | ~10 FPS | Default detail 2 selects asteroid LODs (`lod=1/0/0/1` observed); SwiftShader fill-bound so FPS unchanged; dynamic q downshifts 0→2 in ~9 s |

Pre-post-chain baseline on the same emulator (single forward pass + UI quad,
no offscreen targets, saved only for comparison) was 31-51 FPS for idle
scenes. The full Web-equivalent post chain adds sky/scene/billboard clears,
four half-res blur passes, three quarter-res lens-flare passes, a depth copy and
a full-res composite; on SwiftShader (CPU rasterizer) this cut the 1280x640
rate to ~10-14 FPS. This is a software-rasterizer fill cost, not a hardware GPU
measurement. The real HUD/menu is still painted at 4 Hz (menus) / 20 Hz (HUD)
and uploaded to a per-slot versioned texture (no stale-slot flicker).
The native multiplayer client renders the same post chain and HUD for the
remote server scene (Scene/Snapshot/Hud decoded into a synthetic render world);
the scripted join/play test showed ~42 draws, 38k triangles and ~10-11 FPS at
1280x640 under SwiftShader. Kotlin platform services (Nostr relay sockets,
Keystore, NWC/LNURL HTTP on background executors, text prompts) do not run in
the render path; while an Android text dialog is open the native loop suspends
GPU work so the UI thread/IME stay responsive. VR gyro mode adds no draw calls
(it rotates the camera view matrix); stereo split-view VR renders two eyes per
frame and roughly doubles scene/post draws (106 draws / 17.6k tris vs 53 / 8.8k
in flat TT) while staying ~10 FPS on SwiftShader at 1280x640.

Earlier 640x320 surface run (same emulator, smaller framebuffer) reached
~50-58 FPS in `ctf-easy`; the drop at 1280x640 is dominated by SwiftShader
pixel fill (4x pixels) rather than game logic. Verified lifecycle test:
KEYCODE_HOME triggers `APP_CMD_TERM_WINDOW`, re-entering triggers
`APP_CMD_INIT_WINDOW`; process keeps running and frame counter continues.

Native instrumentation logs every 3 s:
`fps=... frame=...ms p50=... p95=... p99=... work=...ms gpu=...ms draws=...
tris=... pipes=... vis=... cull=... lod=0/1/2/3 mem=...MB rtt=...ms q=...
thermal=... screen=...`. `work` measures CPU time around tick + HUD/menu paint
+ Vulkan command submission; `gpu` is a whole-frame Vulkan timestamp query
(two timestamps around the command buffer, read after the next fence wait;
reported only when the graphics queue exposes timestamps, otherwise `-1.00`);
`pipes` counts pipeline bindings that actually switch pipelines in the frame;
`vis`/`cull` come from the frustum pass; `lod` is the histogram of solid-model
LOD draws; `mem` is `/proc/self/status` VmRSS; `rtt` is decoded from server
`Pong` frames. `debug.ie.overlay` paints the same metrics over the live HUD.
Frame-time percentiles are over the last 128 frames. Per-pass GPU timestamp
breakdown (sky/scene/billboards/post; first eye in stereo) was added in 1.1.19;
earlier 1.1.9 baselines reported whole-frame GPU time only. Emulator SwiftShader
sample (CTF `ctf-easy`, 1280x640):
`fps=10.1 frame=96.13ms p50=100.00ms p95=100.00ms p99=100.00ms work=108.95ms
gpu=94.54ms draws=34 tris=2385 pipes=9 vis=4 cull=8019 lod=1/0/0/1 ...` —
whole-frame GPU time tracks the software-rasterized frame cost.

Dynamic quality (1.1.9) evaluates each 3 s window against the selected
profile's `targetFps` with hysteresis: slow p95 (> 1.5x budget) or thermal
status >= MODERATE increments level after 2 windows; sustained headroom
(< 1.1x budget) for 6 windows decrements; thermal >= SEVERE forces level 2
and 30 FPS frame pacing. Level 0 = flare 0.45 + 16 zoom samples + 420 smoke
particles; level 1 = flare 0.30 + 10 zoom samples + 300 particles; level 2 =
no flare pass + 6 zoom samples + 180 particles + slower trail emission.
Emulator validation (SwiftShader, 1280x640): log recorded
`dynamic quality downshift -> level 1` after two slow 3 s windows then `level 2` after two more (~12 s of metrics after launch) with
`p50/p95/p99=100.00ms`, `q=2`, `thermal=0`; overlay screenshot confirmed all
fields render. SwiftShader remained ~10 FPS (fill-bound), so the quality
steps are confirmed functionally, not as a speedup. Physical thermal
throttling was not available on the emulator.

Known native rendering approximations (measured visually, no numeric speed
claim):
- The Web 6-stage post chain is instantiated natively with the shared
  `post_bright` / `post_blur` / `post_focus_scene` / `post_composite` shaders
  and the same target sizes/sequence as `src/engine/post.ts` present()
  (sky/scene/bb full-res, blur half-res, flare/focus quarter-res, depth copy
  before billboards, lens flare `_flare2.png` shape, zoom blur, exposure knee
  and optional focus veil when `PostSettings.hasFocus/focusStrength>0`).
  Live-game HUD is drawn straight-alpha after composite (Web HudOverlay path),
  while menus/pause/result mirror the Web UI FBO compositing response. Base is
  drawn once as a double-sided translucent model; composite handles the blur +
  sharp double layer. Software overlay uploads use a per-slot version/mode so
  both frame slots always contain the latest image (fixed flicker).
- Menus/HUD use a C++ software Painter with `stb_truetype` (DejaVu Sans for
  menus, Noto Sans for HUD, matching the Web font stacks) and PNG blits,
  painted at 4 Hz (menus) / 20 Hz (HUD) into a 1024x512 RGBA texture. The
  painter cost is inside the frame loop and should be profiled on device;
  HUD shadows currently use 8 offset glyph passes per character and are an
  obvious optimization candidate (e.g. cached glyph bitmaps / baked shadow
  atlas).
- Clouds are generated from the shared Perlin noise port into seven 128x128
  sprites; smoke soft-fades against the copied opaque scene depth target
  (the Web `post.blitDepth` equivalent), and explosion debris/LOD/fade plus
  Flag `Flag_color` overlay are implemented.

## Known renderer cost structure (from source audit)

| Pass | Web target(s) | Resolution | Notes |
|---|---|---|---|
| Sky | `skyFbo` RGBA8 + shared depth | full | single dome draw, unlit, never blurred |
| Models | `sceneFbo` RGBA8 + velocity RG16F (if float targets) + depth24 | full | opaque/transparent models, plume/glow shells |
| Depth copy | `depthTex` | full | blit before transparent pass for soft smoke |
| Billboards/smoke | `bbFbo` RGBA8 | full | batched per texture + Perlin smoke batch |
| Motion blur | `blurA`/`blurB`/`bright` RGBA8 | full | 13-32 taps (adaptive samples) |
| Focus veil | `focusA`/`focusB` | quarter | blur + tint outside UI island |
| Lens flare | `flareA`/`flareB` | reduced (see `post.ts`) | bright pass + blur + 5 ghost taps |
| UI | `uiFbo` RGBA8 | full (canvas-sized) | Canvas2D-painted HUD/menu uploaded as texture |
| Composite | swapchain/canvas | full | sky + blurred + sharp + billboards + flare + UI + zoom blur taps (up to 16) + focus veil |
| Focus border | direct clear strips | full | post composite (not a texture pass) |

Full-resolution targets allocated in `src/engine/post.ts`: sky, scene color,
billboards, UI, depth copy, 2 blur ping-pong targets, bright target, 2 flare
targets, 2 quarter-res focus targets. On mobile tile-based GPUs this attachment
count and full-res bandwidth are the main optimization targets (merge passes,
DONT_CARE loads/stores, transient attachments, reduced-res effects).

## Optimization log

| Date | Change | Scene | Before | After | Result |
|---|---|---|---|---|---|
| 2026-12-17 | Native baseline recorded (emulator, 1280x640, SwiftShader) | menu / TT / CTF | — | 31-51 FPS idle scenes; 12-27 FPS CTF combat | Correctness baseline only; no hardware GPU claim |
| 2026-12-17 | UI texture upload moved into frame command buffer; 8 MiB mapped dynamic vertex arena for effects; single UBO ring shifted 256 B per draw | all scenes | — | — | Structural optimization; no before/after device timing yet |
| 2026-12-17 | Full shared post chain ported; HUD straight overlay; per-slot HUD version + single frame in flight; hidden-RGB alpha-0 cleanup in texture loader | all native scenes | idle scenes 31-51 FPS (pre post) | 10-14 FPS (post, SwiftShader 1280x640) | Correctness/flicker fix; software fill cost increased, hardware GPU unmeasured |
| 2026-12-17 | Native model LOD selection/fade, Flag color overlay, debris fragments, metrics overlay, measured dynamic quality with thermal input (1.1.9) | CTF `ctf-easy` emulator | 14,320-31,048 tris counted, ~10-13 FPS | 2,385-6,687 tris counted, ~10 FPS; q=2 after two 3 s windows per level | Triangle count down at default detail 2; FPS unchanged under SwiftShader fill (no speedup claim); overlay/downshift verified |
| 2026-12-17 | Per-pass Vulkan GPU timestamps added (6-query pool: frame start/end, first-eye sky/scene/bb/post; exposed as `passes=...` in 3 s log + overlay, 1.1.19) | CTF `ctf-easy` emulator 1280x640 SwiftShader | whole-frame `gpu` only | `gpu=64.24ms` → `sky 4.92 / scene 1.16 / bb 2.83 / post 55.33`; later `gpu=70.74ms` → `sky 4.73 / scene 1.51 / bb 3.62 / post 60.88` | Instrumentation only (no speed change); confirms SwiftShader is dominated by post/composite fill |
| 2026-12-17 | Dynamic offscreen render scale at dynamic quality levels (q1×0.85 = 1088x544, q2×0.70 = 896x448; swapchain/HUD stay 1280x640; 1.1.21) | CTF `ctf-easy` emulator 1280x640 SwiftShader | q0 scale 1.00 `fps=12.9 frame=76.9ms gpu=72.0ms post=62.5ms` | q1 scale 0.85 `fps=14.9-15.5 post=54.2-56.9ms`; q2 scale 0.70 `fps=30.0-31.3 frame=32.0-33.5ms gpu=24.9-27.9ms post=20.1-22.0ms`; pause restored scale 1.00 | Emulator SwiftShader fill relief (~2.3-2.4x at q2); softer 3D at q2 while HUD remains sharp; no hardware GPU claim |
| 2026-12-17 | Device-loss renderer rebuild path (detected or `debug.ie.simulate-loss`; full Vulkan device/pipelines/models reload, CPU simulation preserved; 1.1.22) | CTF `ctf-easy` emulator 1280x640 SwiftShader q=2 scale=0.70 | reliability path (no baseline) | rebuild `Vulkan device recovered in 1382.4 ms (recovery #1, models=16, scale=0.70)`; next window resumed `fps=31.1` at q=2 scale 0.70; match clock/HUD continued | ~1.4 s one-time stall on SwiftShader; no app restart; real driver loss untested |
| 2026-12-17 | Web sharp-ships overlay after zoom blur (extra swapchain colour LOAD/depth CLEAR render pass, `_overlay` lit/glow/plume pipelines; 1.1.23) | CTF `ctf-easy` emulator 1280x640 SwiftShader, accel touch hold SPD 64 | q2 scale 0.70 without overlay ~30-31 FPS post 20-22ms; q1 ~14-15 FPS post ~50-55ms | overlay active q1/0.85: `fps=12.5 draws=110 tris=9001 post=66.2ms` (3 ships); q2/0.70: `fps=22.5-24.1 draws=57-66 tris~4.5-6.3k post=27.6-30.7ms`; device-loss recovered 1470.6ms, overlay reactivated | Full-res sharp overlay costs ~8-15ms post on SwiftShader; ships/plumes stay sharp over zoom blur; hardware GPU cost unmeasured |
| 2026-12-17 | Native ADPF `PerformanceHintSession` on the render thread (API 33+ dynamic NDK symbols; reports actual render work, thermal 16.67/33.33ms target, API 35 power-efficiency hint; 1.1.24) | CTF `ctf-easy` emulator 1280x640 SwiftShader API 35 | SwiftShader q2 ~28.5-29.8 FPS, thermal status 0 | `ADPF hints enabled: API 35 thread=3455 target=16.67ms preferred=1.00ms`; dumpsys session PID 3410/TID 3455 target 16666666; override 2 → `ADPF prefer power efficiency: on` + `thermal=2`; override 3 → target 33333333, `PowerEfficient: true`; override 0 → target 16666666, `PowerEfficient: false`; no report errors | Emulator scheduling/hint state verified; no FPS claim (SwiftShader CPU-bound), hardware power/scheduling benefit unmeasured |
| 2026-12-18 | SwappyVk frame pacing (Android Game SDK 2.1.3 prefab static, `c++_shared`; `SwappyVk_queuePresent`, thermal swap interval 16.67/33.33 ms, fallback `vkQueuePresentKHR`; 1.1.26) | CTF `ctf-easy` emulator 1280x640 SwiftShader API 35 | FIFO + fixed engine loop; q2 ~29-31 FPS, post 20-22 ms | `Swappy frame pacing enabled: refresh=16.67ms swap=16.67ms`; thermal override 3 → `Swappy swap interval -> 33.33ms` + ADPF power efficiency on; override 0 → 16.67 ms/off; device-loss recovery 1395.8 ms re-enabled Swappy (q2 FPS 26.9 after recovery); HOME/resume re-enabled Swappy | Emulator pacing/thermal swap-interval state verified; SwiftShader FPS ~29 (no speedup claim); hardware jank/power benefit unmeasured |
| 2026-12-18 | Double-buffered offscreen targets + frames in flight (`kFramesInFlight=2`: per-slot sky/scene/bb/blur/flare/focus/depthCopy/scene depth, per-slot query pools/HUD staging, per-swapchain-image depth; 1.1.27) | CTF `ctf-easy` emulator 1280x640 SwiftShader | single-buffered q2 ~30 FPS, post 20-22 ms | q2 `fps=30.4/29.8/30.1 frame=33.1-33.6ms gpu=25.6ms post=20.5-21.6ms`; sharp overlay active; device-loss recovery 1413.0 ms; Swappy thermal interval 33.33/16.67 ms; HOME/resume OK | Removes shared-target/depth/query races; no SwiftShader speedup claim (CPU/GPU same SwiftShader); hardware GPU overlap benefit unmeasured |

## Web WASM bundle impact — 2026-12-18

The Web shared-simulation migration (1.1.32) embeds the Emscripten
single-file module (`src/game/wasm/ie_wasm.js`, `ie::Game` + `MatchStream` +
the C API bridge + zlib) into the main production bundle. Measured with
`npm run build` in this environment before/after the migration at the same
commit base and Vite version:

| Build | Main JS chunk | Main JS gzip |
|---|---:|---:|
| Pre-WASM (`src/game/netgame.ts` only) | 1,001.57 kB | 316.74 kB |
| With shared `ie_core` WASM module | 1,073.64 kB | 337.41 kB |

Delta: **+72.07 kB raw / +20.67 kB gzip**. No Web FPS/startup speedup claim is
made for this change; runtime Web/Android/server now share the same `ie_core`
simulation (fixed 30 Hz on Web via `LocalWasmTransport::pump`). The standalone
Emscripten 7.0.5 SDK used to rebuild the committed artifact is not shipped or
needed for normal `npm run build`.

## Modern renderer programme (2026-12-18)

Full audit and results are in `docs/modern_renderer_audit.tex` and
`docs/modern_renderer_results.tex` (PDFs alongside). Summary of measured
changes on this checkout:

### Web deterministic probe (headless Chrome / ANGLE SwiftShader, 800x393)

Tool: `node tools/perf-probe.mjs <base> --frames 30 --out <json>`. Baseline
(`docs/perf-modern-web-baseline.json`) was captured before the renderer
modernisation; after (`docs/perf-modern-web-after.json`) after instanced
billboards, typed smoke billboards, post pass cleanup, capability/stats
instrumentation and `Post`/`Draw` state caching (identical per-frame counters
to the final code). Software rasteriser measurements only.

Primary comparison (paired alternating baseline worktree at commit `37c08cc`
vs current `dist/`, 5 cycles, 30 frames each, medians; raw runs in
`docs/perf-modern-web-paired.json`; shared host scheduler noise is visible in
p95/p99 outliers):

| Scene | Baseline median avg / p50 ms | After median avg / p50 ms | Result |
|---|---:|---:|---|
| menu (background) | 0.750 / 0.7 | 0.557 / 0.5 | avg -25.7%, p50 -28.6% |
| game `tt-easy-01` | 1.267 / 1.3 | 1.333 / 1.1 | avg +5.2% within noisy-host variance (mean 1.456→1.307 ms, p50 -15.4%); no speedup claim |
| game `ctf-easy` | 9.140 / 9.2 | 8.497 / 8.8 | avg -7.0%, p50 -4.3% (fill-bound) |

Earlier single-run captures under different host load (`docs/perf-modern-web-baseline.json`
0.527/3.343/9.227 ms; `docs/perf-modern-web-after.json` 0.340/1.017/9.077 ms)
are retained for traceability but are not used as speedup claims.

After-state diagnostics (last measured frame): GPU draws/tris/instances/batches/
program switches/texture binds/post passes/upload bytes were 60/9026/15/2/4/23/7/480
(menu), 53/11382/13/2/5/16/7/416 (`tt-easy-01`) and 54/3644/8/2/4/17/7/256
(`ctf-easy`); visible objects 29/21/15; LOD histograms 3/0/0/10, 6/0/0/0,
2/0/0/6. `postPasses` is 7 in the flare-enabled path (previously 8 because the
dead vertical half-res blur pass was removed; flare-off drops two more passes).
The Web `Renderer` now exposes `renderScale`, opt-in
`setQuality('high'|'balanced'|'low')` (native 16/10/6 zoom taps with
1.00/0.85/0.70 scene target scale; UI/HUD stay native resolution), central
capability detection, `exportMetrics()/exportMetricsJSON()`, an opt-in DOM
overlay (`?perf=1` or `setDebugOverlay(true)`) and context-restore fixes for
overlay helpers. Default quality remains high (visual gate unchanged: menu/
settings/briefing SSIM 1.0000, `game-ctf-easy` SSIM 0.9932).

### Android emulator run (Android 15 x86_64 SwiftShader, 1280x640)

Final debug APK (single-host shared with another running emulator during the
measurement window; software rasteriser, not a hardware-GPU claim):

| Scene / state | Logged metrics |
|---|---|
| CTF `game-ctf-easy` q0 scale 1.00 | `fps=10.8 frame=91.13ms gpu=86.53ms passes=sky:6.80/scene:1.37/bb:4.26/post:74.10 draws=33 tris=2384 pipes=9 vis=4 cull=8019 lod=1/0/0/1 vram=88.9/112.0MB blocks=9 up=86306KB` |
| CTF q1 scale 0.85 | `fps=10.3 gpu=103.8ms post=88.7ms vram=88.9/112.0MB up=65536KB` |
| CTF q2 scale 0.70 | first window `fps=28.8 frame=35.2ms gpu=26.1ms post=20.3ms vram=69.8/112.0MB blocks=9 up=178176KB`; next window `fps=20.7 p95=53.5ms post=21.8ms` |
| Menu capture q0 | `draws=40 tris=5141 pipes=9 lod=1/0/0/4 vram=88.9/112.0MB blocks=9`; `up=61730KB` first 3 s |
| Device-loss rebuild | `debug.ie.simulate-loss` recovered in 1478.3 ms, models=16, scale=0.70, match/level=ctf-easy preserved |

Recorded prior emulator baseline (`ctf-easy`, same resolution/software path):
q0 `fps=12.9 frame=76.9ms gpu=72.0ms post=62.5ms`; q2 `fps=30.0-31.3
post=20.1-22.0ms`. The after run is in the same ballpark (host was loaded) so
no Android speedup is claimed; the dynamic-quality/scale, Swappy, ADPF,
double-buffering and device-loss paths remain connected and verified. The HUD
upload metric (`up`) now exposes the 2 MiB software HUD texture upload traffic
(~65-86 MB per 3 s window including startup) as a concrete remaining bandwidth
target.

### Android implementation and validation notes

- Instanced billboard shader (`shared/shaders/bbq.vert`): static 6-vertex quad
  + 8-float instance payload (32 B instead of 54 floats / 216 B expanded per
  sprite, 6.75x smaller). WebGL2 uses a divisor VAO; Vulkan uses two vertex
  bindings (binding 0 stride 8 vertex, binding 1 stride 32 instance) and
  `vkCmdDraw` with `instanceCount`.
- Vulkan block suballocator: separate persistently mapped host-visible blocks
  (8 MiB default) and device-local blocks (16 MiB default) with aligned
  free-list reuse/coalescing; mapped blocks are never shared with device-only
  resources (required on emulator SwiftShader/gfxstream, where mixing them
  caused host JIT faults). Frame host arenas reduced to 1 MiB UBO + 4 MiB
  dynamic vertex per slot; HUD staging mapped once.
- Batched async upload command buffer + fence-tracked staging buffers replace
  per-resource `vkQueueWaitIdle` in `createDeviceBuffer` /
  `createTextureFromImage` / `createTexture3DFromData`; the batch is flushed
  and waited once at the frame boundary, and window/device teardown flushes
  before destroying referenced targets.
- Per-frame-slot persistent descriptor cache keyed by pipeline + texture
  pointers with `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC` offsets (no
  per-draw allocate/update), invalidated on target/texture/pipeline teardown;
  UBO member offsets pre-indexed by name; in-memory `VkPipelineCache`; smoke/
  billboard vectors reuse capacity; dead half-res blur pass removed (and
  diagonal blur skipped when flare is off).
- Event log/overlay now include `vram=used/allocatedMB blocks=N up=KB/window`
  and `summary()` reports GPU memory, buffer/image bytes and cumulative upload
  bytes.
- Android validation: `./gradlew :app:testDebugUnitTest` passed (21 tests),
  `:app:assembleDebug` passed; committed Android visual gate passed 4/4 on the
  final APK on the loaded shared host after dismissing an Android "System UI
  isn't responding" ANR dialog (menu/settings/briefing SSIM 1.0000,
  `game-ctf-easy` 0.9998; earlier loaded-host captures were contaminated by a
  dark launch-transition frame and the system ANR dialog, while standalone
  reruns passed). No physical arm64 device, hardware GPU, real thermal
  throttling or real driver device-loss validation is available; those remain
  blocked.

### Web validation

`npm run typecheck`, `npm run build`, `npm test` (44 files passed / 1 skipped;
337 tests passed / 1 skipped), `npm run shared:validate` (18 programs:
GLSL ES 3.00 + Vulkan SPIR-V + spirv-val) and `npm run visual:gate` (4/4)
passed. New `tests/gl-capabilities.test.ts` covers feature-based capability
detection/fallbacks. `docs/modern_renderer_results.tex` records the complete
evidence and limitations.
