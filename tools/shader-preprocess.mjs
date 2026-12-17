// Shared shader include resolver used by the Vite plugin and the build script.
import { readFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

export const REPO_ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
export const SHADER_DIR = join(REPO_ROOT, 'shared', 'shaders');

/** Resolve #include "path" recursively relative to shared/shaders. */
export function resolveIncludes(relPath, stack = []) {
  if (stack.includes(relPath)) {
    throw new Error('shader include cycle: ' + [...stack, relPath].join(' -> '));
  }
  const text = readFileSync(join(SHADER_DIR, relPath), 'utf8');
  const out = [];
  for (const line of text.split(/\r?\n/)) {
    const m = /^\s*#include\s+"([^"]+)"\s*$/.exec(line);
    if (m) out.push(resolveIncludes(m[1], [...stack, relPath]).replace(/\n$/, ''));
    else out.push(line);
  }
  return out.join('\n') + '\n';
}

/** WebGL 2 GLSL ES 3.00 source for a shared shader file. */
export function webSource(relPath) {
  const text = resolveIncludes(relPath);
  return '#version 300 es\n' + (text.startsWith('#version') ? text.replace(/^#version[^\n]*\n/, '') : text);
}

export function readShaderManifest() {
  return JSON.parse(readFileSync(join(SHADER_DIR, 'shaders.json'), 'utf8'));
}
