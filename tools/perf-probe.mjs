#!/usr/bin/env node
// Deterministic Web rendering probe (headless Chrome via CDP).
//
// Measures synchronous renderer.onFrame() cost with gl.finish() after every
// batch, plus renderer stats, for repeatable scenes. Because headless Chrome
// uses SwiftShader in this environment, use the numbers for regression and
// relative comparisons, not as a mobile GPU performance proxy.
//
// Usage: node tools/perf-probe.mjs [baseUrl] [--frames N] [--scenes a,b,c]
//   baseUrl default https://127.0.0.1:5175 (a running `npm run dev`/vite)
import { writeFileSync, mkdirSync } from 'node:fs';
import { launchChrome, openPage, sleep } from './cdp.mjs';

const args = process.argv.slice(2);
const arg = (name, def) => { const i = args.indexOf(name); return i >= 0 ? args[i + 1] : def; };
const BASE = args[0] && args[0].startsWith('http') ? args[0] : 'https://127.0.0.1:5175';
const FRAMES = Number(arg('--frames', '60'));
const SCENES = (arg('--scenes', 'menu,tt-easy-01,ctf-easy')).split(',');
const OUT = arg('--out', '');
const QUALITY = arg('--quality', '');
const SCALE = arg('--scale', '');

const port = 9388;
const { chrome } = await launchChrome({ port, windowSize: '800,480', profilePrefix: 'ie-perf' });
const results = [];
try {
  for (const scene of SCENES) {
    const url = scene === 'menu' ? `${BASE}/#/menu` : `${BASE}/#/game/${scene}`;
    const page = await openPage(port, url);
    // Wait for the scene (and preload) to finish building.
    let ready = false;
    for (let i = 0; i < 240 && !ready; i++) {
      ready = await page.evaluate(`(() => {
        const r = window.__ieRenderer, g = window.__ieGame;
        if (!r || !g) return false;
        if (${JSON.stringify(scene)} === 'menu') return true;
        return !!(g.map && g.map.live && g.map.live.length > 0);
      })()`).catch(() => false);
      if (!ready) await sleep(250);
    }
    if (!ready) {
      results.push({ scene, error: 'scene did not load' });
      await page.ws.close?.();
      continue;
    }
    // Let textures/models settle, then stop RAF and time deterministic frames.
    await sleep(800);
    if (QUALITY || SCALE) {
      await page.evaluate(`(() => {
        const r = window.__ieRenderer;
        r.stop();
        if (${JSON.stringify(QUALITY)}) r.setQuality(${JSON.stringify(QUALITY)});
        if (${JSON.stringify(SCALE)}) r.setRenderScale(Number(${JSON.stringify(SCALE)}));
      })()`);
      await sleep(150);
    }
    const data = await page.evaluate(`(() => {
      const r = window.__ieRenderer;
      const g = window.__ieGame;
      r.stop();
      const gl = r.gl;
      const frames = ${FRAMES};
      const times = [];
      let draws = 0, culled = 0, live = 0;
      // warm up 5 frames
      for (let i = 0; i < 5; i++) { r.onFrame(33.333); }
      gl.finish();
      for (let i = 0; i < frames; i++) {
        const t0 = performance.now();
        r.onFrame(33.333);
        gl.finish();
        times.push(performance.now() - t0);
      }
      times.sort((a,b) => a-b);
      const avg = times.reduce((a,b) => a+b, 0) / times.length;
      const p = (q) => times[Math.min(times.length-1, Math.floor(q * times.length))];
      draws = r.stats.draws;
      culled = r.stats.culled;
      live = g && g.map && g.map.live ? g.map.live.length : 0;
      let rendererName = '';
      try {
        const ext = gl.getExtension('WEBGL_debug_renderer_info');
        rendererName = ext ? gl.getParameter(ext.UNMASKED_RENDERER_WEBGL) : gl.getParameter(gl.RENDERER);
      } catch {}
      const metrics = typeof r.exportMetrics === 'function' ? r.exportMetrics() : null;
      const s = r.stats;
      return {
        scene: ${JSON.stringify(scene)},
        frames,
        avgMs: +avg.toFixed(3),
        p50Ms: +p(0.5).toFixed(3),
        p95Ms: +p(0.95).toFixed(3),
        p99Ms: +p(0.99).toFixed(3),
        fps: +(1000 / avg).toFixed(2),
        draws, culled, live,
        gpuDrawCalls: s.gpuDrawCalls,
        triangles: s.triangles,
        instances: s.instances,
        batches: s.batches,
        programSwitches: s.programSwitches,
        textureBinds: s.textureBinds,
        postPasses: s.postPasses,
        uploadBytes: s.uploadBytes,
        visible: s.visible,
        lod: [s.lod0, s.lod1, s.lod2, s.lod3],
        renderScale: metrics ? metrics.renderScale : r.renderScale,
        quality: metrics ? metrics.quality : null,
        postScene: metrics ? [metrics.post.sceneW, metrics.post.sceneH] : null,
        capabilities: metrics ? metrics.capabilities : null,
        canvas: [r.canvas.width, r.canvas.height],
        renderer: rendererName,
      };
    })()`);
    results.push(data);
    console.log(JSON.stringify(data));
  }
} finally {
  try { chrome.kill(); } catch {}
}
if (OUT) {
  mkdirSync(OUT.replace(/\/[^/]+$/, ''), { recursive: true });
  writeFileSync(OUT, JSON.stringify({ timestamp: new Date().toISOString(), base: BASE, frames: FRAMES, results }, null, 2) + '\n');
}
