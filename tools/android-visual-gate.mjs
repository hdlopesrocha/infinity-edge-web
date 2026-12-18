// Deterministic Android visual regression gate (emulator/device via adb).
//
// Launches each scene with the native `debug.ie.capture` freeze hook, waits for
// the `visual capture ready` log line, captures the framebuffer with
// `adb exec-out screencap -p`, and compares it to the committed baseline in
// tests/visual-baselines/android/ using tools/visual-parity.mjs.
//
//   adb install -r android/app/build/outputs/apk/debug/app-debug.apk
//   npm run android:visual:gate
//   node tools/android-visual-gate.mjs --update  # refresh baselines after review
//   node tools/android-visual-gate.mjs --only menu,settings --json
// Optional: ANDROID_SERIAL=emulator-5556 (or --serial <id>) selects a device.
import { execFileSync } from 'node:child_process';
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { comparePngFiles } from './visual-parity.mjs';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const SCENES_FILE = resolve(ROOT, 'tools/android-visual-scenes.json');
const RESULTS_DIR = resolve(ROOT, 'tests/visual-results/android');

function parseArgs(argv) {
  const opts = { update: false, json: false, only: null, serial: process.env.ANDROID_SERIAL || '' };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--update') opts.update = true;
    else if (a === '--json') opts.json = true;
    else if (a === '--only') opts.only = new Set(String(argv[++i] ?? '').split(',').filter(Boolean));
    else if (a === '--serial') opts.serial = String(argv[++i] ?? '');
  }
  return opts;
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function adbBin() {
  if (process.env.ADB) return process.env.ADB;
  const homes = [process.env.ANDROID_HOME, process.env.ANDROID_SDK_ROOT, '/home/hdlrocha/android-sdk'].filter(Boolean);
  for (const h of homes) {
    const p = join(h, 'platform-tools', 'adb');
    if (existsSync(p)) return p;
  }
  return 'adb';
}

function makeAdb(serial) {
  const bin = adbBin();
  const base = serial ? ['-s', serial] : [];
  return (args, opts = {}) => execFileSync(bin, [...base, ...args], {
    encoding: opts.buffer ? undefined : 'utf8',
    maxBuffer: 64 * 1024 * 1024,
    timeout: opts.timeout ?? 60000,
    stdio: ['ignore', 'pipe', 'pipe'],
  });
}

function ensureDevice(adb) {
  try {
    const state = String(adb(['get-state'])).trim();
    if (state !== 'device') throw new Error(`adb state is ${state}`);
    const boot = String(adb(['shell', 'getprop', 'sys.boot_completed'])).trim();
    if (boot !== '1') throw new Error('Android device has not finished booting');
  } catch (e) {
    throw new Error(`no ready Android emulator/device via adb: ${e.message}`);
  }
}

async function waitForCapture(adb, sceneName, timeoutMs) {
  const marker = `visual capture ready: ${sceneName}`;
  const t0 = Date.now();
  while (Date.now() - t0 < timeoutMs) {
    let log = '';
    try {
      log = String(adb(['logcat', '-d', '-s', 'InfinityEdge:V', '*:S'], { timeout: 15000 }));
    } catch { /* logcat may be briefly busy */ }
    if (log.includes(marker)) return;
    await sleep(350);
  }
  throw new Error(`timed out waiting for log marker: ${marker}`);
}

async function captureScene(adb, scene, manifest, opts) {
  const { width, height } = manifest.viewport;
  adb(['shell', 'wm', 'size', `${width}x${height}`]);
  adb(['shell', 'wm', 'density', '160']);
  adb(['shell', 'settings', 'put', 'secure', 'immersive_mode_confirmations', 'confirmed']);
  adb(['shell', 'setprop', 'debug.ie.capture', scene.name]);
  adb(['shell', 'setprop', 'debug.ie.level', 'none']);
  adb(['shell', 'setprop', 'debug.ie.finish', '0']);
  adb(['shell', 'setprop', 'debug.ie.result', '0']);
  adb(['shell', 'setprop', 'debug.ie.simulate-loss', '0']);
  adb(['shell', 'setprop', 'debug.ie.overlay', '0']);
  adb(['shell', 'am', 'force-stop', manifest.app.split('/')[0]]);
  adb(['logcat', '-c']);
  adb(['shell', 'am', 'start', '-n', manifest.app]);
  await waitForCapture(adb, scene.name, Number(scene.timeoutMs ?? manifest.timeoutMs ?? 120000));
  // Let the present/vsync settle for the frozen frame before screencap.
  await sleep(Number(manifest.settleMs ?? 400));
  const png = adb(['exec-out', 'screencap', '-p'], { buffer: true, timeout: 30000 });
  mkdirSync(RESULTS_DIR, { recursive: true });
  mkdirSync(resolve(ROOT, manifest.baselineDir), { recursive: true });
  const candidate = join(RESULTS_DIR, `${scene.name}.png`);
  writeFileSync(candidate, png);
  const baseline = resolve(ROOT, manifest.baselineDir, `${scene.name}.png`);
  if (opts.update) {
    writeFileSync(baseline, png);
    return { name: scene.name, updated: true, width, height };
  }
  if (!existsSync(baseline)) {
    return { name: scene.name, ok: false, error: `missing baseline ${baseline}` };
  }
  const res = comparePngFiles(baseline, candidate, {
    minSsim: scene.minSsim,
    minPsnr: scene.minPsnr,
    maxMae: scene.maxMae,
    maxMeanDelta: scene.maxMeanDelta,
    ignore: scene.ignore ?? [],
    diffPath: join(RESULTS_DIR, `${scene.name}.diff.png`),
  });
  const { diff, ...summary } = res;
  return { name: scene.name, ...summary };
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  if (!existsSync(SCENES_FILE)) throw new Error(`missing ${SCENES_FILE}`);
  const manifest = JSON.parse(readFileSync(SCENES_FILE, 'utf8'));
  const scenes = (manifest.scenes ?? []).filter((s) => !opts.only || opts.only.has(s.name));
  if (scenes.length === 0) throw new Error('no scenes selected');
  const adb = makeAdb(opts.serial);
  ensureDevice(adb);
  // Fresh app data keeps wallet balances, high scores and saved options out of
  // the scene captures (matches a clean CI install and makes reruns repeatable).
  const pkg = manifest.app.split('/')[0];
  try { adb(['shell', 'am', 'force-stop', pkg]); } catch { /* not running */ }
  adb(['shell', 'pm', 'clear', pkg]);
  const results = [];
  let failed = 0;
  try {
    for (const scene of scenes) {
      let res;
      try {
        res = await captureScene(adb, scene, manifest, opts);
      } catch (e) {
        res = { name: scene.name, ok: false, error: e.message };
      }
      results.push(res);
      if (!opts.json) {
        if (res.updated) {
          console.log(`updated ${scene.name} -> ${manifest.baselineDir}/${scene.name}.png`);
        } else if (res.error) {
          console.log(`${scene.name}: ERROR ${res.error}`);
        } else {
          const psnr = res.psnr === null ? 'inf' : res.psnr.toFixed(2);
          console.log(
            `${scene.name}: ${res.ok ? 'PASS' : 'FAIL'} ssim=${res.ssim.toFixed(4)} psnr=${psnr} ` +
            `mae=${res.mae.toFixed(2)} meanDelta=[${res.meanDelta.map((v) => v.toFixed(1)).join(', ')}]`,
          );
        }
      }
      if (res.ok === false) failed++;
    }
  } finally {
    try { adb(['shell', 'setprop', 'debug.ie.capture', 'none']); } catch { /* ignore */ }
  }
  if (opts.json) console.log(JSON.stringify({ failed, results }, null, 2));
  else console.log(`${results.length - failed}/${results.length} Android visual scenes passed`);
  if (failed > 0) process.exitCode = 1;
}

await main();
