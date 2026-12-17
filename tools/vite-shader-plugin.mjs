// Vite plugin: imports of shared/shaders/**/*.vert|frag|glsl become modules
// exporting the resolved WebGL 2 GLSL ES 3.00 source string. This keeps
// shared/shaders as the single source of truth for Web and Android.
import { relative, resolve, sep } from 'node:path';
import { SHADER_DIR, webSource } from './shader-preprocess.mjs';

const EXT = /\.(vert|frag|glsl)$/;

export function sharedShaderPlugin() {
  return {
    name: 'ie-shared-shaders',
    enforce: 'pre',
    load(id) {
      const clean = id.split('?')[0];
      if (!EXT.test(clean)) return null;
      const file = resolve(clean);
      if (!file.startsWith(SHADER_DIR + sep)) return null;
      const rel = relative(SHADER_DIR, file).split(sep).join('/');
      const src = webSource(rel);
      return `export default ${JSON.stringify(src)};\n`;
    },
  };
}
