# Visual parity tooling (Web vs Android)

`tools/visual-parity.mjs` compares two PNG screenshots without external
dependencies (it decodes the non-interlaced 8-bit PNGs written by Chrome CDP
and `adb exec-out screencap -p`). It is intended for deterministic reference
scenes (fixed route/camera/seed/timestep, 1280x640 letterboxed canvas) and for
comparing a Web capture against an Android capture or a new build against a
stored baseline.

## Metrics

- **SSIM** — block (8x8) structural similarity on luma (BT.601 weights),
  standard `C1=(0.01*255)^2`, `C2=(0.03*255)^2`. 1.0 = identical structure.
- **PSNR** — RGB mean-squared error in dB (`null`/`inf` = identical pixels).
- **MAE** — mean absolute RGB error per channel (0-255 scale).
- **meanDelta** — candidate mean RGB minus reference mean RGB per channel.
- **Ignored rectangles** — `x,y,w,h` regions excluded from all metrics/SSIM
  (HUD, animated background strips, overlays that are expected to differ).
- Optional amplified difference PNG (`--diff out.png`; red where pixels differ).

## Commands

```bash
# Single pair (exit 0 if thresholds pass, 1 if any threshold fails)
node tools/visual-parity.mjs compare ref.png candidate.png \
  --min-ssim 0.90 --min-psnr 20 --max-mae 8 --max-mean-delta 3 \
  --ignore 0,0,1280,40 --diff diff.png

# Batch manifest (paths relative to the manifest file; optional "diff" per scene)
npm run parity:compare -- manifest scenes.json --json

# Deterministic Web regression gate (production dist + committed baselines)
npm run build && npm run visual:gate
npm run visual:update   # refresh tests/visual-baselines/web/*.png after review

# Deterministic Android gate (connected emulator/device + installed debug APK)
npm run android:visual:gate
npm run android:visual:update   # refresh tests/visual-baselines/android/*.png
```

Example manifest (`scenes.json`):

```json
{
  "scenes": [
    {
      "name": "menu",
      "reference": "baselines/android-1.1.15/menu.png",
      "candidate": "current/android/menu.png",
      "minSsim": 0.92, "minPsnr": 20, "maxMae": 12,
      "ignore": [[0, 0, 1280, 40]]
    },
    {
      "name": "briefing-ctf-easy",
      "reference": "baselines/android-1.1.15/briefing.png",
      "candidate": "current/android/briefing.png",
      "minSsim": 0.95, "minPsnr": 24, "maxMae": 6
    }
  ]
}
```

A failing threshold exits with code 1; malformed arguments/PNG return code 2.

## Capturing scenes

- **Web** (headless Chrome, 1280x640 to match the emulator letterboxed canvas):
  ```bash
  npm run build
  build/server/ie-server --port 8091 --root dist &
  node tools/screenshots.mjs http://127.0.0.1:8091 --size 1280x640 --out tools/shots/web
  ```
  `tools/screenshots.mjs` supports `--size WxH` (default 800x480) and
  `--only menu,briefing,...`.
- **Android** (emulator/device, 1280x640 surface):
  ```bash
  # deterministic frozen scenes (clears app data, waits for capture-ready log)
  npm run android:visual:gate
  # manual capture of the current screen:
  adb shell wm size 1280x640 && adb shell wm density 160
  adb exec-out screencap -p > menu.png
  ```
  `debug.ie.capture menu|settings|briefing-tt-easy-01|game-ctf-easy` freezes
  simulation/backdrop time and logs `visual capture ready: <scene>` for
  reproducible captures; `tools/android-visual-gate.mjs` drives it via adb and
  compares against `tests/visual-baselines/android/`.
- Same-scene comparisons should fix the route/level, settings, time of day and
  avoid or mask animated backgrounds (main menu backdrop rotates; game scenes
  run at different timestamps — compare HUD/menu regions via `ignore` or pause
  first).

## Deterministic Web reference set and CI gate

`tools/visual-gate.mjs` is the committed regression gate for the Web build. It
serves the production `dist/` in-process, launches headless Chrome at
1280x640, and before navigation stubs `requestAnimationFrame` so the app never
runs wall-clock-driven frames. Each scene in `tools/visual-scenes.json` waits
for its route/asset readiness, stops the renderer loop, pumps a fixed number
of deterministic frames via `renderer.onFrame(dt)`, flushes Vue microtasks and
writes a PNG with `Page.captureScreenshot`. The PNG is compared against the
committed baseline in `tests/visual-baselines/web/` using the same
SSIM/PSNR/MAE/mean-delta/ignore-rectangle metrics as `visual-parity.mjs`;
failing runs write `tests/visual-results/<scene>.png` and `.diff.png`
(gitignored) and exit 1.

Current scenes (1280x640, default options, fresh Chrome profile):

| Scene | Route | Frames × dt | Notes |
|---|---|---|---|
| `menu` | `#/menu` | 12 × 33.33 ms | Main Menu chrome + Background scene |
| `settings` | `#/settings` | 12 × 33.33 ms | Options General tab, defaults |
| `briefing-tt-easy-01` | `#/briefing/tt-easy-01` | 12 × 33.33 ms | Briefing roster/mission/high scores |
| `game-ctf-easy` | `#/game/ctf-easy` | 36 × 33.33 ms | CTF countdown/HUD (fixed step) |

Thresholds live in `tools/visual-scenes.json` (menus/briefing: SSIM ≥ 0.92,
PSNR ≥ 20 dB, MAE ≤ 8, |mean Δ| ≤ 3; game: SSIM ≥ 0.88, PSNR ≥ 17 dB,
MAE ≤ 11, |mean Δ| ≤ 5) so minor cross-machine font/AA differences pass while
layout, colour, missing-scene or broken-render regressions fail. Two local
A/A runs were bit-identical for all four scenes (SSIM 1.0, MAE 0).
`tests/visual-baseline.test.ts` additionally checks the manifest, baseline
dimensions and tolerance/mask validity.

The gate runs in `.github/workflows/release.yml` after `npm run build` on
GitHub Actions (Ubuntu runner with Chrome); `npm run visual:update` refreshes
baselines only after a reviewed visual change.

## Deterministic Android reference set and CI gate

`tools/android-visual-gate.mjs` + `tools/android-visual-scenes.json` capture
the same four scenes (`menu`, `settings`, `briefing-tt-easy-01`,
`game-ctf-easy`) on a connected Android emulator/device. The native
`debug.ie.capture` hook freezes simulation/backdrop time and logs
`visual capture ready: <scene>`; the script clears app data for repeatability,
waits for that marker, writes `tests/visual-results/android/<scene>.png` via
`adb exec-out screencap -p`, and compares against committed baselines in
`tests/visual-baselines/android/`. Local Android 15 x86_64 SwiftShader
1280x640 runs passed twice: `menu`/`settings`/`briefing-tt-easy-01`
SSIM 1.0000 (bit-identical), `game-ctf-easy` SSIM 0.9997-0.9998 / PSNR 53+
(frozen `READY IN 5` countdown frame). The release workflow adds a KVM +
`reactivecircus/android-emulator-runner@v2` API 35 step that installs the
debug APK and runs the gate before releasing; the workflow step is committed,
while remote Actions execution has not been observed from this environment.

## Scope and current coverage

- Unit tests: `tests/visual-parity.test.ts` covers PNG round-trip,
  identical/perturbed metrics, ignored rectangles, dimension mismatch, CLI
  `compare`/`manifest` exit codes and diff image output;
  `tests/visual-baseline.test.ts` validates the committed Web scene manifest
  and baseline PNG set.
- Deterministic Web regression baseline: 4 committed 1280x640 scenes under
  `tests/visual-baselines/web/` with the frame-stepped headless-Chrome gate
  above (run locally and in the release workflow).
- Deterministic Android regression baseline: 4 committed 1280x640 scenes
  under `tests/visual-baselines/android/` with the frozen-scene adb gate; local
  emulator gate verified, release-workflow emulator step added (remote Actions
  run not observable locally). Android vs Web same-scene comparison still uses
  `visual-parity.mjs manifest` with `ignore` masks for animated backgrounds.
- Not implemented: depth/object-mask comparison channels. HUD fonts and
  procedural cloud/smoke detail remain expected differences between Web and
  Android and are documented in `docs/PLATFORM_PARITY.md`.
