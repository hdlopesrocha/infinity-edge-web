// Vite plugin: serves `shared/assets/` at `/assets/` in dev and copies it to
// `<outDir>/assets` on production builds. Both Web and Android consume the
// same canonical content directory (no per-platform asset duplication).
import { cpSync, existsSync, readFileSync, statSync } from 'node:fs';
import { extname, join, resolve, sep } from 'node:path';

const MIME = {
  '.json': 'application/json; charset=utf-8',
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.jpeg': 'image/jpeg',
  '.ttf': 'font/ttf',
  '.mp3': 'audio/mpeg',
  '.wav': 'audio/wav',
  '.bin': 'application/octet-stream',
  '.svg': 'image/svg+xml',
};

export function sharedAssetsPlugin() {
  let root = process.cwd();
  let outDir = 'dist';
  const srcDir = () => resolve(root, 'shared', 'assets');

  return {
    name: 'ie-shared-assets',
    configResolved(cfg) {
      root = cfg.root;
      outDir = cfg.build.outDir;
    },
    configureServer(server) {
      server.middlewares.use((req, res, next) => {
        const url = (req.url || '').split('?')[0];
        if (!url.startsWith('/assets/')) return next();
        if (req.method !== 'GET' && req.method !== 'HEAD') return next();
        let rel;
        try { rel = decodeURIComponent(url.slice('/assets/'.length)); } catch { return next(); }
        if (!rel || rel.includes('\0') || rel.split('/').includes('..')) return next();
        const base = srcDir();
        const file = resolve(base, rel);
        if (!file.startsWith(base + sep)) return next();
        let st;
        try { st = statSync(file); } catch { return next(); }
        if (!st.isFile()) return next();
        res.statusCode = 200;
        res.setHeader('Content-Type', MIME[extname(file).toLowerCase()] || 'application/octet-stream');
        res.setHeader('Content-Length', String(st.size));
        res.setHeader('Cache-Control', 'no-cache');
        if (req.method === 'HEAD') { res.end(); return; }
        res.end(readFileSync(file));
      });
    },
    closeBundle() {
      const src = srcDir();
      if (!existsSync(src)) return;
      const dest = resolve(root, outDir, 'assets');
      cpSync(src, dest, { recursive: true });
    },
  };
}
