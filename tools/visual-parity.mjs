// Visual parity screenshot comparison (PNG SSIM / PSNR / colour error).
//
// Dependency-free: decodes the non-interlaced 8-bit PNGs produced by Chrome
// (CDP Page.captureScreenshot) and adb (`screencap -p`), computes perceptual
// metrics over RGB pixels, supports ignored rectangles (HUD/background masks)
// and can write an amplified difference PNG.
//
//   node tools/visual-parity.mjs compare ref.png candidate.png \
//     [--min-ssim 0.90] [--min-psnr 20] [--max-mae 8] [--diff diff.png] \
//     [--ignore x,y,w,h ...] [--json]
//   node tools/visual-parity.mjs manifest scenes.json [--json]
//
// Manifest format (paths relative to the manifest file):
//   { "scenes": [ { "name": "menu", "reference": "ref/menu.png",
//       "candidate": "new/menu.png", "minSsim": 0.9, "minPsnr": 20,
//       "maxMae": 8, "ignore": [[0,0,1280,40]] } ] }
import { readFileSync, writeFileSync, mkdirSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { deflateSync, inflateSync } from 'node:zlib';

// --------------------------------------------------------------- PNG codec
const PNG_SIG = Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]);

/** Decode an 8-bit, non-interlaced PNG into RGBA (alpha 255 when absent). */
export function decodePng(buf) {
  if (!Buffer.isBuffer(buf)) buf = Buffer.from(buf);
  if (buf.length < 33 || !buf.subarray(0, 8).equals(PNG_SIG)) throw new Error('not a PNG file');
  let width = 0, height = 0, bitDepth = 0, colorType = 0, interlace = 0;
  let palette = null, trns = null;
  const idat = [];
  let off = 8;
  while (off + 12 <= buf.length) {
    const len = buf.readUInt32BE(off);
    const type = buf.toString('ascii', off + 4, off + 8);
    const data = buf.subarray(off + 8, off + 8 + len);
    off += 12 + len;
    if (type === 'IHDR') {
      width = data.readUInt32BE(0);
      height = data.readUInt32BE(4);
      bitDepth = data[8];
      colorType = data[9];
      interlace = data[12];
    } else if (type === 'PLTE') palette = data;
    else if (type === 'tRNS') trns = data;
    else if (type === 'IDAT') idat.push(data);
    else if (type === 'IEND') break;
  }
  if (!width || !height) throw new Error('PNG has no IHDR');
  if (bitDepth !== 8) throw new Error(`unsupported PNG bit depth ${bitDepth}`);
  if (interlace !== 0) throw new Error('interlaced PNG is not supported');
  const channels = { 0: 1, 2: 3, 3: 1, 4: 2, 6: 4 }[colorType];
  if (!channels) throw new Error(`unsupported PNG colour type ${colorType}`);
  if (colorType === 3 && (!palette || palette.length < 3)) throw new Error('palette PNG missing PLTE');
  const raw = inflateSync(Buffer.concat(idat));
  const stride = width * channels;
  const out = new Uint8Array(width * height * 4);
  let prev = new Uint8Array(stride);
  let cur = new Uint8Array(stride);
  let pos = 0;
  for (let y = 0; y < height; y++) {
    const filter = raw[pos++];
    for (let i = 0; i < stride; i++) cur[i] = raw[pos++] ?? 0;
    unfilter(filter, cur, prev, channels);
    for (let x = 0; x < width; x++) {
      const o = (y * width + x) * 4;
      if (colorType === 0) {
        const v = cur[x]; out[o] = v; out[o + 1] = v; out[o + 2] = v; out[o + 3] = 255;
      } else if (colorType === 2) {
        out[o] = cur[x * 3]; out[o + 1] = cur[x * 3 + 1]; out[o + 2] = cur[x * 3 + 2]; out[o + 3] = 255;
      } else if (colorType === 3) {
        const idx = cur[x];
        out[o] = palette[idx * 3]; out[o + 1] = palette[idx * 3 + 1]; out[o + 2] = palette[idx * 3 + 2];
        out[o + 3] = trns && idx < trns.length ? trns[idx] : 255;
      } else if (colorType === 4) {
        const v = cur[x * 2]; out[o] = v; out[o + 1] = v; out[o + 2] = v; out[o + 3] = cur[x * 2 + 1];
      } else {
        out[o] = cur[x * 4]; out[o + 1] = cur[x * 4 + 1]; out[o + 2] = cur[x * 4 + 2]; out[o + 3] = cur[x * 4 + 3];
      }
    }
    const tmp = prev; prev = cur; cur = tmp;
  }
  return { width, height, rgba: out };
}

function unfilter(filter, cur, prev, bpp) {
  const n = cur.length;
  if (filter === 0) return;
  if (filter === 1) {
    for (let i = bpp; i < n; i++) cur[i] = (cur[i] + cur[i - bpp]) & 255;
  } else if (filter === 2) {
    for (let i = 0; i < n; i++) cur[i] = (cur[i] + prev[i]) & 255;
  } else if (filter === 3) {
    for (let i = 0; i < n; i++) {
      const left = i >= bpp ? cur[i - bpp] : 0;
      cur[i] = (cur[i] + ((left + prev[i]) >> 1)) & 255;
    }
  } else if (filter === 4) {
    for (let i = 0; i < n; i++) {
      const a = i >= bpp ? cur[i - bpp] : 0;
      const b = prev[i];
      const c = i >= bpp ? prev[i - bpp] : 0;
      const p = a + b - c;
      const pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
      const pred = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
      cur[i] = (cur[i] + pred) & 255;
    }
  } else {
    throw new Error(`unknown PNG filter ${filter}`);
  }
}

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();
function crc32(buf) {
  let c = 0xffffffff;
  for (let i = 0; i < buf.length; i++) c = CRC_TABLE[(c ^ buf[i]) & 255] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}
function pngChunk(type, data) {
  const len = Buffer.alloc(4); len.writeUInt32BE(data.length, 0);
  const tag = Buffer.from(type, 'ascii');
  const crc = Buffer.alloc(4); crc.writeUInt32BE(crc32(Buffer.concat([tag, data])), 0);
  return Buffer.concat([len, tag, data, crc]);
}
/** Encode an RGBA image (width, height, Uint8Array) as a PNG buffer. */
export function encodePng({ width, height, rgba }) {
  const stride = width * 4;
  const raw = Buffer.alloc((stride + 1) * height);
  for (let y = 0; y < height; y++) {
    raw[y * (stride + 1)] = 0;
    Buffer.from(rgba.buffer, rgba.byteOffset + y * stride, stride).copy(raw, y * (stride + 1) + 1);
  }
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(width, 0);
  ihdr.writeUInt32BE(height, 4);
  ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
  return Buffer.concat([
    PNG_SIG,
    pngChunk('IHDR', ihdr),
    pngChunk('IDAT', deflateSync(raw, { level: 6 })),
    pngChunk('IEND', Buffer.alloc(0)),
  ]);
}

// --------------------------------------------------------------- metrics
function inIgnored(x, y, ignore) {
  for (const r of ignore) {
    if (x >= r[0] && y >= r[1] && x < r[0] + r[2] && y < r[1] + r[3]) return true;
  }
  return false;
}

/** Block SSIM on luma (8x8 windows, C1/C2 standard). */
function ssimLuma(a, b, width, height, ignore) {
  const lum = (img) => {
    const l = new Float32Array(width * height);
    for (let i = 0; i < width * height; i++) {
      const o = i * 4;
      l[i] = 0.299 * img[o] + 0.587 * img[o + 1] + 0.114 * img[o + 2];
    }
    return l;
  };
  const la = lum(a), lb = lum(b);
  const C1 = (0.01 * 255) ** 2, C2 = (0.03 * 255) ** 2;
  const block = 8;
  let sum = 0, count = 0;
  for (let by = 0; by < height; by += block) {
    for (let bx = 0; bx < width; bx += block) {
      const bw = Math.min(block, width - bx), bh = Math.min(block, height - by);
      let n = 0, sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
      for (let y = 0; y < bh; y++) {
        for (let x = 0; x < bw; x++) {
          const px = bx + x, py = by + y;
          if (inIgnored(px, py, ignore)) continue;
          const i = py * width + px;
          const va = la[i], vb = lb[i];
          n++; sa += va; sb += vb; saa += va * va; sbb += vb * vb; sab += va * vb;
        }
      }
      if (n === 0) continue;
      const ma = sa / n, mb = sb / n;
      const va = saa / n - ma * ma, vb = sbb / n - mb * mb;
      const cov = sab / n - ma * mb;
      const s = ((2 * ma * mb + C1) * (2 * cov + C2)) /
        ((ma * ma + mb * mb + C1) * (va + vb + C2));
      sum += s; count++;
    }
  }
  return count ? sum / count : 1;
}

/**
 * Compare two decoded RGBA images. Returns PSNR/SSIM/MAE/per-channel means and
 * a pass flag against the supplied thresholds.
 */
export function compareRgba(ref, cand, opts = {}) {
  if (ref.width !== cand.width || ref.height !== cand.height) {
    return {
      ok: false,
      error: `dimension mismatch ${ref.width}x${ref.height} vs ${cand.width}x${cand.height}`,
    };
  }
  const { width, height } = ref;
  const ignore = opts.ignore ?? [];
  const a = ref.rgba, b = cand.rgba;
  let n = 0, sq = 0, abs = 0, maxAbs = 0;
  let ra = 0, ga = 0, ba = 0, rb = 0, gb = 0, bb = 0;
  const diff = opts.diff ? new Uint8Array(width * height * 4) : null;
  for (let y = 0; y < height; y++) {
    for (let x = 0; x < width; x++) {
      const o = (y * width + x) * 4;
      const skip = inIgnored(x, y, ignore);
      let d = 0;
      if (!skip) {
        const dr = Math.abs(a[o] - b[o]), dg = Math.abs(a[o + 1] - b[o + 1]), db = Math.abs(a[o + 2] - b[o + 2]);
        ra += a[o]; ga += a[o + 1]; ba += a[o + 2];
        rb += b[o]; gb += b[o + 1]; bb += b[o + 2];
        sq += dr * dr + dg * dg + db * db;
        abs += dr + dg + db;
        maxAbs = Math.max(maxAbs, dr, dg, db);
        d = (dr + dg + db) / 3;
        n++;
      }
      if (diff) {
        const amp = Math.min(255, Math.round(d * 3));
        diff[o] = amp; diff[o + 1] = amp > 0 ? 40 : 0; diff[o + 2] = amp > 0 ? 40 : 0; diff[o + 3] = 255;
      }
    }
  }
  if (n === 0) return { ok: false, error: 'every pixel is masked out' };
  const mse = sq / (n * 3);
  const psnr = mse === 0 ? Infinity : 10 * Math.log10((255 * 255) / mse);
  const mae = abs / (n * 3);
  const ssim = ssimLuma(a, b, width, height, ignore);
  const meanRef = [ra / n, ga / n, ba / n];
  const meanCand = [rb / n, gb / n, bb / n];
  const meanDelta = meanCand.map((v, i) => v - meanRef[i]);
  const checks = [];
  if (opts.minSsim !== undefined) checks.push({ name: 'ssim', actual: ssim, min: opts.minSsim, ok: ssim >= opts.minSsim });
  if (opts.minPsnr !== undefined) checks.push({ name: 'psnr', actual: psnr, min: opts.minPsnr, ok: psnr >= opts.minPsnr });
  if (opts.maxMae !== undefined) checks.push({ name: 'mae', actual: mae, max: opts.maxMae, ok: mae <= opts.maxMae });
  if (opts.maxMeanDelta !== undefined) {
    const worst = Math.max(...meanDelta.map(Math.abs));
    checks.push({ name: 'meanDelta', actual: worst, max: opts.maxMeanDelta, ok: worst <= opts.maxMeanDelta });
  }
  const result = {
    ok: checks.every((c) => c.ok),
    width, height, pixels: n,
    ssim, psnr: psnr === Infinity ? null : psnr, mae, maxAbs,
    meanRef, meanCand, meanDelta, checks,
  };
  if (diff) result.diff = { width, height, rgba: diff };
  return result;
}

export function loadPng(file) {
  return decodePng(readFileSync(file));
}

export function comparePngFiles(refPath, candPath, opts = {}) {
  const ref = loadPng(refPath);
  const cand = loadPng(candPath);
  const res = compareRgba(ref, cand, { ...opts, diff: Boolean(opts.diffPath) });
  if (opts.diffPath && res.diff) {
    mkdirSync(dirname(opts.diffPath), { recursive: true });
    writeFileSync(opts.diffPath, encodePng(res.diff));
  }
  return res;
}

// -------------------------------------------------------------------- CLI
function parseCompareArgs(args) {
  const opts = { ignore: [] };
  const files = [];
  for (let i = 0; i < args.length; i++) {
    const a = args[i];
    if (a === '--min-ssim') opts.minSsim = Number(args[++i]);
    else if (a === '--min-psnr') opts.minPsnr = Number(args[++i]);
    else if (a === '--max-mae') opts.maxMae = Number(args[++i]);
    else if (a === '--max-mean-delta') opts.maxMeanDelta = Number(args[++i]);
    else if (a === '--diff') opts.diffPath = args[++i];
    else if (a === '--ignore') {
      const r = String(args[++i] ?? '').split(',').map(Number);
      if (r.length !== 4 || r.some((v) => !Number.isFinite(v))) throw new Error('--ignore expects x,y,w,h');
      opts.ignore.push(r);
    } else if (a === '--json') opts.json = true;
    else if (!a.startsWith('--')) files.push(a);
  }
  return { opts, files };
}

function printResult(label, res) {
  if (res.error) {
    console.log(`${label}: ERROR ${res.error}`);
    return;
  }
  const psnr = res.psnr === null ? 'inf' : res.psnr.toFixed(2);
  console.log(
    `${label}: ${res.ok ? 'PASS' : 'FAIL'} ` +
    `ssim=${res.ssim.toFixed(4)} psnr=${psnr} mae=${res.mae.toFixed(2)} ` +
    `meanDelta=[${res.meanDelta.map((v) => v.toFixed(1)).join(', ')}]`,
  );
}

function runCli(argv) {
  const [cmd, ...rest] = argv;
  const json = rest.includes('--json');
  if (cmd === 'compare') {
    const { opts, files } = parseCompareArgs(rest);
    if (files.length < 2) throw new Error('usage: compare <reference.png> <candidate.png> [options]');
    const res = comparePngFiles(files[0], files[1], opts);
    if (json) {
      const { diff, ...summary } = res;
      console.log(JSON.stringify(summary, null, 2));
    } else printResult(files[1], res);
    return res.ok ? 0 : 1;
  }
  if (cmd === 'manifest') {
    const file = rest.find((a) => !a.startsWith('--'));
    if (!file) throw new Error('usage: manifest <scenes.json>');
    const base = dirname(resolve(file));
    const manifest = JSON.parse(readFileSync(file, 'utf8'));
    const scenes = manifest.scenes ?? [];
    let failed = 0;
    const results = [];
    for (const s of scenes) {
      const opts = {
        minSsim: s.minSsim, minPsnr: s.minPsnr, maxMae: s.maxMae,
        maxMeanDelta: s.maxMeanDelta, ignore: s.ignore ?? [],
        diffPath: s.diff ? resolve(base, s.diff) : undefined,
      };
      const res = comparePngFiles(resolve(base, s.reference), resolve(base, s.candidate), opts);
      results.push({ name: s.name, ...res, diff: undefined });
      if (!res.ok) failed++;
      if (!json) printResult(s.name ?? s.candidate, res);
    }
    if (json) console.log(JSON.stringify({ ok: failed === 0, scenes: results }, null, 2));
    else console.log(`${scenes.length - failed}/${scenes.length} scenes passed`);
    return failed === 0 ? 0 : 1;
  }
  throw new Error('usage: visual-parity.mjs <compare|manifest> ...');
}

const isMain = process.argv[1] && import.meta.url === pathToFileURL(resolve(process.argv[1])).href;
if (isMain) {
  try {
    process.exitCode = runCli(process.argv.slice(2));
  } catch (e) {
    console.error(String(e?.message ?? e));
    process.exitCode = 2;
  }
}
