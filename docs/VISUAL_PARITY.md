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
  adb shell wm size 1280x640 && adb shell wm density 160
  adb exec-out screencap -p > menu.png
  ```
- Same-scene comparisons should fix the route/level, settings, time of day and
  avoid or mask animated backgrounds (main menu backdrop rotates; game scenes
  run at different timestamps — compare HUD/menu regions via `ignore` or pause
  first).

## Scope and current coverage

- Unit tests: `tests/visual-parity.test.ts` covers PNG round-trip,
  identical/perturbed metrics, ignored rectangles, dimension mismatch, CLI
  `compare`/`manifest` exit codes and diff image output.
- Real 1280x640 captures from Chrome/adb were decoded and compared A/A (SSIM
  1.0, MAE 0) and A/B (diff PNG written) during the 1.1.15 follow-up.
- Not yet automated: committed baseline screenshots, depth/object-mask channels
  and a CI tolerance gate. Capture remains a documented manual step until a
  reference set is checked in.
