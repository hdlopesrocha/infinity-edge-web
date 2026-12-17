// Deterministic Web visual regression gate.
//
// Serves the production `dist/` build, opens each scene in headless Chrome at
// 1280x640 with requestAnimationFrame stubbed out, pumps a fixed number of
// frames through `__ieRenderer.onFrame(dt)` and compares the PNG against the
// committed baseline in `tests/visual-baselines/web/` using the dependency-free
// metrics in tools/visual-parity.mjs.
//
//   npm run build
//   npm run visual:gate            # compare fresh captures against baselines
//   node tools/visual-gate.mjs --update  # refresh baselines after review
//   node tools/visual-gate.mjs --only menu,settings --json
import { createServer } from 'node:http';
import { createServer as createNetServer } from 'node:net';
import { existsSync, mkdirSync, readFileSync, rmSync, statSync, writeFileSync } from 'node:fs';
import { dirname, extname, join, resolve, sep } from 'node:path';
import { fileURLToPath } from 'node:url';
import { launchChrome, browserVersion, listTargets, connect, sleep } from './cdp.mjs';
import { comparePngFiles } from './visual-parity.mjs';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const SCENES_FILE = resolve(ROOT, 'tools/visual-scenes.json');
const DIST_DIR = resolve(ROOT, 'dist');

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.jpeg': 'image/jpeg',
  '.svg': 'image/svg+xml',
  '.ico': 'image/x-icon',
  '.ttf': 'font/ttf',
  '.woff': 'font/woff',
  '.woff2': 'font/woff2',
  '.mp3': 'audio/mpeg',
  '.wav': 'audio/wav',
  '.ogg': 'audio/ogg',
  '.wasm': 'application/wasm',
  '.txt': 'text/plain; charset=utf-8',
  '.ghs': 'application/octet-stream',
};

function freePort() {
  return new Promise((res, rej) => {
    const s = createNetServer();
    s.once('error', rej);
    s.listen(0, '127.0.0.1', () => {
      const { port } = s.address();
      s.close(() => res(port));
    });
  });
}

function startStaticServer(root, port) {
  const server = createServer((req, res) => {
    try {
      const u = new URL(req.url || '/', 'http://127.0.0.1');
      let rel = decodeURIComponent(u.pathname);
      if (rel.endsWith('/')) rel += 'index.html';
      let file = resolve(root, '.' + rel);
      if (!file.startsWith(root + sep) && file !== root) {
        res.writeHead(403); res.end('forbidden'); return;
      }
      if (!existsSync(file) || !statSync(file).isFile()) {
        if (!extname(rel)) {
          file = join(root, 'index.html');
        } else {
          res.writeHead(404); res.end('not found'); return;
        }
      }
      const body = readFileSync(file);
      res.writeHead(200, {
        'Content-Type': MIME[extname(file).toLowerCase()] || 'application/octet-stream',
        'Content-Length': body.length,
        'Cache-Control': 'no-store',
      });
      res.end(body);
    } catch {
      res.writeHead(404); res.end('not found');
    }
  });
  return new Promise((res, rej) => {
    server.once('error', rej);
    server.listen(port, '127.0.0.1', () => res(server));
  });
}

const GATE_RAF_SCRIPT = `(() => {
  window.__ieGateRAF = [];
  window.requestAnimationFrame = (cb) => {
    window.__ieGateRAF.push(cb);
    return window.__ieGateRAF.length;
  };
  window.cancelAnimationFrame = (id) => {
    if (id > 0 && window.__ieGateRAF) window.__ieGateRAF[id - 1] = null;
  };
})();`;

async function openGatePage(browser, url, width, height) {
  const version = await browserVersion(browser.port);
  const bws = await connect(version.webSocketDebuggerUrl);
  const created = await bws.send('Target.createTarget', { url: 'about:blank' });
  const targetId = created.result?.targetId;
  let wsUrl = null;
  for (let i = 0; i < 80 && !wsUrl; i++) {
    wsUrl = (await listTargets(browser.port)).find((t) => t.id === targetId)?.webSocketDebuggerUrl ?? null;
    if (!wsUrl) await sleep(150);
  }
  if (!wsUrl) throw new Error('could not create visual-gate tab');
  const page = await connect(wsUrl);
  page.targetId = targetId;
  page.browser = bws;
  await page.send('Page.enable');
  await page.send('Runtime.enable');
  await page.send('Log.enable');
  await page.send('Page.addScriptToEvaluateOnNewDocument', { source: GATE_RAF_SCRIPT });
  await page.send('Emulation.setDeviceMetricsOverride', {
    width, height, deviceScaleFactor: 1, mobile: false,
  });
  await page.send('Page.navigate', { url });
  await page.waitForUrl(url.split('#')[1] ? '#' + url.split('#')[1] : 'http', 90000);
  return page;
}

async function waitFor(page, expression, timeoutMs = Number(process.env.IE_VISUAL_TIMEOUT || 120000)) {
  const t0 = Date.now();
  while (Date.now() - t0 < timeoutMs) {
    try {
      const v = await page.evaluate(`(() => { try { return !!(${expression}); } catch { return false; } })()`, 10000);
      if (v) return;
    } catch { /* execution context may be swapping after navigation */ }
    await sleep(100);
  }
  let diag = '';
  try {
    diag = await page.evaluate(`(() => JSON.stringify({
      href: location.href, ready: document.readyState,
      r: !!window.__ieRenderer, onFrame: !!(window.__ieRenderer && window.__ieRenderer.onFrame),
      ui: !!(window.__ieRenderer && window.__ieRenderer.uiOverlay),
      regions: window.__ieRenderer && window.__ieRenderer.uiOverlay ? window.__ieRenderer.uiOverlay.regions.length : 0,
      store: !!window.__ieStore, loading: window.__ieStore ? window.__ieStore.loading : null,
      game: window.__ieGame ? window.__ieGame.gameType : null,
      error: document.querySelector('.error, [role=alert]')?.textContent ?? '',
      text: document.body ? document.body.innerText.slice(0, 200) : '',
    }))()`);
  } catch { /* ignore */ }
  throw new Error(`timed out waiting for: ${expression}\nstate: ${diag}`);
}

function parseArgs(argv) {
  const opts = { update: false, json: false, only: null };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--update') opts.update = true;
    else if (a === '--json') opts.json = true;
    else if (a === '--only') opts.only = new Set(String(argv[++i] ?? '').split(',').filter(Boolean));
  }
  return opts;
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  if (!existsSync(join(DIST_DIR, 'index.html'))) {
    throw new Error('dist/index.html missing: run `npm run build` first');
  }
  const manifest = JSON.parse(readFileSync(SCENES_FILE, 'utf8'));
  const width = manifest.viewport?.width ?? 1280;
  const height = manifest.viewport?.height ?? 640;
  const baselineDir = resolve(ROOT, manifest.baselineDir ?? 'tests/visual-baselines/web');
  const scenes = (manifest.scenes ?? []).filter((s) => !opts.only || opts.only.has(s.name));
  if (scenes.length === 0) throw new Error('no scenes selected');

  const serverPort = await freePort();
  const server = await startStaticServer(DIST_DIR, serverPort);
  const chromePort = await freePort();
  const chrome = await launchChrome({
    port: chromePort,
    windowSize: `${width},${height}`,
    profilePrefix: 'ie-visual-gate',
  });
  const outDir = resolve(ROOT, 'tests/visual-results');
  mkdirSync(outDir, { recursive: true });
  mkdirSync(baselineDir, { recursive: true });

  const results = [];
  let failed = 0;
  let page = null;
  try {
    for (const scene of scenes) {
      const url = `http://127.0.0.1:${serverPort}/#${scene.route}`;
      if (page) {
        try { await page.browser.send('Target.closeTarget', { targetId: page.targetId }); } catch { /* ignore */ }
        try { page.ws.close(); } catch { /* ignore */ }
      }
      page = await openGatePage(chrome, url, width, height);
      await waitFor(page, scene.wait || 'window.__ieRenderer && window.__ieRenderer.onFrame');
      await page.evaluate(`(async () => {
        if (document.fonts && document.fonts.ready) await document.fonts.ready;
        const r = window.__ieRenderer;
        if (!r || !r.onFrame) throw new Error('renderer.onFrame unavailable');
        r.stop();
        for (let i = 0; i < ${Number(scene.frames ?? 12)}; i++) r.onFrame(${Number(scene.dt ?? 33.333333)});
        await Promise.resolve();
        return true;
      })()`);
      await sleep(80);
      const shot = await page.send('Page.captureScreenshot', { format: 'png' });
      const data = shot.result?.data;
      if (!data) throw new Error(`scene ${scene.name}: empty screenshot`);
      const candidate = join(outDir, `${scene.name}.png`);
      writeFileSync(candidate, Buffer.from(data, 'base64'));
      const baseline = join(baselineDir, `${scene.name}.png`);
      if (opts.update) {
        mkdirSync(baselineDir, { recursive: true });
        writeFileSync(baseline, Buffer.from(data, 'base64'));
        console.log(`updated ${scene.name} -> ${baseline}`);
        results.push({ name: scene.name, updated: true, width, height });
        continue;
      }
      if (!existsSync(baseline)) {
        failed++;
        results.push({ name: scene.name, ok: false, error: `missing baseline ${baseline}` });
        continue;
      }
      const optsCompare = {
        minSsim: scene.minSsim,
        minPsnr: scene.minPsnr,
        maxMae: scene.maxMae,
        maxMeanDelta: scene.maxMeanDelta,
        ignore: scene.ignore ?? [],
        diffPath: join(outDir, `${scene.name}.diff.png`),
      };
      const res = comparePngFiles(baseline, candidate, optsCompare);
      const { diff, ...summary } = res;
      results.push({ name: scene.name, ...summary });
      if (!res.ok) failed++;
      if (!opts.json) {
        if (res.error) {
          console.log(`${scene.name}: ERROR ${res.error}`);
        } else {
          const psnr = res.psnr === null ? 'inf' : res.psnr.toFixed(2);
          console.log(
            `${scene.name}: ${res.ok ? 'PASS' : 'FAIL'} ssim=${res.ssim.toFixed(4)} psnr=${psnr} ` +
            `mae=${res.mae.toFixed(2)} meanDelta=[${res.meanDelta.map((v) => v.toFixed(1)).join(', ')}]`,
          );
        }
      }
    }
  } finally {
    if (page) {
      try { await page.browser.send('Target.closeTarget', { targetId: page.targetId }); } catch { /* ignore */ }
      try { page.ws.close(); } catch { /* ignore */ }
      try { page.browser.ws.close(); } catch { /* ignore */ }
    }
    try { chrome.chrome.kill(); } catch { /* ignore */ }
    await new Promise((r) => server.close(r));
    await sleep(500);
    try { rmSync(chrome.profile, { recursive: true, force: true, maxRetries: 5, retryDelay: 200 }); } catch { /* ignore */ }
  }
  if (opts.json) {
    console.log(JSON.stringify({ ok: failed === 0, scenes: results }, null, 2));
  } else if (!opts.update) {
    console.log(`${scenes.length - failed}/${scenes.length} visual scenes passed`);
  }
  process.exit(failed === 0 ? 0 : 1);
}

main().catch((e) => {
  console.error(String(e?.stack || e?.message || e));
  process.exit(2);
});
