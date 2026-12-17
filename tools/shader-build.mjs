#!/usr/bin/env node
// Shared shader build + validation.
//
// Single source of truth: shared/shaders/*.vert|frag (+ #include chunks).
// Outputs:
//   build/shaders/webgl/<program>.<stage>       GLSL ES 3.00 (validation)
//   build/shaders/vulkan/<program>.<stage>.glsl Vulkan GLSL 450 wrapper
//   build/shaders/vulkan/<program>.<stage>.spv  SPIR-V (vulkan1.1)
//   build/shaders/vulkan/shader_layout.json     std140 UBO layout + sampler bindings
//
// Backend wrapper generation is mechanical: shared shader algorithms are never
// copied. The Vulkan wrapper strips precision qualifiers, groups all program
// uniforms into one std140 UBO (set 0, binding 0) and assigns sampler bindings
// (set 1) and varying locations.
//
// Usage:
//   node tools/shader-build.mjs [--out dir] [--validate] [--no-spv]

import { mkdirSync, readFileSync, writeFileSync, rmSync } from 'node:fs';
import { dirname, join, resolve, relative } from 'node:path';
import { fileURLToPath } from 'node:url';
import { spawnSync } from 'node:child_process';
import { resolveIncludes, webSource, readShaderManifest } from './shader-preprocess.mjs';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const SHADER_DIR = join(ROOT, 'shared', 'shaders');
const args = process.argv.slice(2);
const arg = (name, def) => {
  const i = args.indexOf(name);
  return i >= 0 && args[i + 1] ? args[i + 1] : def;
};
const OUT = resolve(arg('--out', join(ROOT, 'build', 'shaders')));
const VALIDATE = args.includes('--validate');
const NO_SPV = args.includes('--no-spv');

const manifest = readShaderManifest();

// ------------------------------------------------------------------ Vulkan
const TYPE_INFO = {
  float: { align: 4, size: 4, wgsl: 'f32' },
  int: { align: 4, size: 4, wgsl: 'i32' },
  uint: { align: 4, size: 4, wgsl: 'u32' },
  bool: { align: 4, size: 4, wgsl: 'bool' },
  vec2: { align: 8, size: 8 },
  vec3: { align: 16, size: 12 },
  vec4: { align: 16, size: 16 },
  mat2: { align: 16, size: 32 },
  mat3: { align: 16, size: 48 },
  mat4: { align: 16, size: 64 },
};

function layoutUniforms(decls) {
  // decls: [{ type, name }] in stable order, unique by name.
  let offset = 0;
  const members = [];
  for (const d of decls) {
    const info = TYPE_INFO[d.type];
    if (!info) throw new Error('unsupported uniform type for std140 layout: ' + d.type);
    offset = Math.ceil(offset / info.align) * info.align;
    members.push({ name: d.name, type: d.type, offset, size: info.size });
    offset += info.size;
  }
  // Round the block size up to 16 bytes (std140 struct alignment).
  const size = Math.ceil(offset / 16) * 16;
  return { size, members };
}

/** Extract uniform declarations and strip them from a preprocessed stage. */
function extractUniforms(src) {
  const decls = [];
  const lines = src.split('\n');
  const kept = [];
  for (const line of lines) {
    // Skip // comments when looking for declarations; all shared declarations
    // are single-statement, single-line in the source files.
    let rest = line;
    const outParts = [];
    for (;;) {
      const m = /\buniform\s+(?:(?:highp|mediump|lowp)\s+)?(\w+)\s+([^;]+);/.exec(rest);
      if (!m) { outParts.push(rest); break; }
      const before = rest.slice(0, m.index);
      // Ignore matches inside a // comment.
      const commentAt = before.indexOf('//');
      if (commentAt >= 0) { outParts.push(rest); break; }
      outParts.push(before);
      const type = m[1];
      for (const rawName of m[2].split(',')) {
        const name = rawName.trim().split('[')[0].trim();
        if (name) decls.push({ type, name });
      }
      rest = rest.slice(m.index + m[0].length);
    }
    const rebuilt = outParts.join('');
    if (rebuilt.trim().length > 0) kept.push(rebuilt);
  }
  return { code: kept.join('\n'), decls };
}

function parseVaryings(src, stage, vertexOutLocations) {
  const lines = src.split('\n');
  const out = [];
  const vertexOut = [];
  const fragmentIn = [];
  let fragmentOutputs = 0;

  const parseDecl = (decl, indent) => {
    if (stage === 'vert') {
      const mo = /^out\s+(\w+)\s+([^;]+)$/.exec(decl);
      if (mo) {
        const names = mo[2].split(',').map((s) => s.trim()).filter(Boolean);
        return names.map((name) => {
          const loc = vertexOut.length;
          vertexOut.push({ name, loc });
          return `${indent}layout(location=${loc}) out ${mo[1]} ${name};`;
        }).join('\n');
      }
      return null;
    }
    const mi = /^(?:layout\s*\(\s*location\s*=\s*\d+\s*\)\s*)?in\s+(\w+)\s+([^;]+)$/.exec(decl);
    if (mi) {
      const names = mi[2].split(',').map((s) => s.trim()).filter(Boolean);
      return names.map((name) => {
        const loc = vertexOutLocations.get(name);
        if (loc === undefined) {
          throw new Error(`fragment input '${name}' has no matching vertex output`);
        }
        fragmentIn.push({ name, loc });
        return `${indent}layout(location=${loc}) in ${mi[1]} ${name};`;
      }).join('\n');
    }
    const mo = /^out\s+(\w+)\s+([^;]+)$/.exec(decl);
    if (mo) {
      if (fragmentOutputs > 0) throw new Error('multiple bare fragment outputs are not supported');
      fragmentOutputs++;
      return `${indent}layout(location=0) out ${mo[1]} ${mo[2]};`;
    }
    return null;
  };

  for (const line of lines) {
    if (/^\s*precision\b/.test(line)) continue;
    const trimmed = line.trim();
    // Detect lines made exclusively of in/out declarations (possibly several
    // statements on one line separated by ';').
    if (/^(?:(?:layout\s*\([^)]*\)\s*)?(?:in|out)\b[^;]*;\s*)+$/.test(trimmed)) {
      const indent = /^\s*/.exec(line)[0];
      const parts = trimmed.split(';').map((s) => s.trim()).filter(Boolean);
      const rebuilt = parts.map((decl) => {
        // Keep already-located vertex inputs / fragment outputs intact.
        if (/\blayout\s*\(/.test(decl) && (/^layout[^]*\bin\b/.test(decl) && stage === 'vert' || /^layout[^]*\bout\b/.test(decl) && stage === 'frag')) {
          if (stage === 'frag' && /\bout\b/.test(decl)) fragmentOutputs++;
          return indent + decl + ';';
        }
        const r = parseDecl(decl, indent);
        if (r === null) throw new Error(`unrecognized ${stage} interface declaration: ${decl}`);
        return r;
      });
      out.push(rebuilt.join('\n'));
      continue;
    }
    out.push(line);
  }
  return { code: out.join('\n'), vertexOut, fragmentIn };
}

function rewriteUniformRefs(code, names) {
  let out = code;
  for (const name of names) {
    // Avoid touching struct member accesses or already-rewritten references.
    const re = new RegExp(`(?<![\\w.])${name}\\b`, 'g');
    out = out.replace(re, `ie.${name}`);
  }
  return out;
}

function stripPrecision(src) {
  // Remove precision statements (possibly several on one line).
  return src
    .split('\n')
    .filter((line) => !/^\s*precision\s+\w+\s+\w+\s*;\s*$/.test(line))
    .map((line) => line.replace(/precision\s+\w+\s+\w+\s*;/g, ''))
    .join('\n');
}

function buildVulkan(vertPath, fragPath) {
  let vs = stripPrecision(resolveIncludes(vertPath));
  let fs = stripPrecision(resolveIncludes(fragPath));
  const ev = extractUniforms(vs);
  const ef = extractUniforms(fs);
  vs = ev.code;
  fs = ef.code;

  // Merge uniforms across both stages, unique by name (type must agree).
  const merged = new Map();
  for (const d of [...ev.decls, ...ef.decls]) {
    const prev = merged.get(d.name);
    if (prev && prev.type !== d.type) {
      throw new Error(`uniform ${d.name} declared with conflicting types`);
    }
    if (!prev) merged.set(d.name, d);
  }
  const nonSamplers = [];
  const samplers = [];
  for (const d of merged.values()) {
    if (d.type.startsWith('sampler')) samplers.push(d);
    else nonSamplers.push(d);
  }
  const ubo = layoutUniforms(nonSamplers);
  const samplerBinding = new Map();
  samplers.forEach((s, i) => samplerBinding.set(s.name, i));
  const stageSamplerBindings = {};

  // Fragment varyings need vertex output locations; parse vertex first.
  const vParsed = parseVaryings(vs, 'vert', null);
  const vLoc = new Map(vParsed.vertexOut.map((v) => [v.name, v.loc]));

  const transformStage2 = (code, decls, stage) => {
    let out = rewriteUniformRefs(code, decls.filter((d) => !d.type.startsWith('sampler')).map((d) => d.name));
    const parsed = parseVaryings(out, stage, vLoc);
    out = parsed.code;
    const sDecls = decls.filter((d) => d.type.startsWith('sampler'));
    const samplerDecls = sDecls
      .map((d) => `layout(set=1, binding=${samplerBinding.get(d.name)}) uniform ${d.type} ${d.name};`)
      .join('\n');
    stageSamplerBindings[stage] = sDecls.map((d) => d.name);
    let uboBlock = '';
    if (nonSamplers.length > 0 && decls.some((d) => !d.type.startsWith('sampler'))) {
      uboBlock = `layout(set=0, binding=0, std140) uniform IeUniforms {\n` +
        nonSamplers.map((d) => `  ${d.type} ${d.name};`).join('\n') +
        `\n} ie;\n`;
    }
    const header = (uboBlock ? uboBlock : '') + (samplerDecls ? samplerDecls + '\n' : '');
    return header + out;
  };

  const vsOut = '#version 450\n' + transformStage2(vs, ev.decls, 'vert');
  const fsOut = '#version 450\n' + transformStage2(fs, ef.decls, 'frag');
  return {
    vsOut,
    fsOut,
    layout: {
      ubo: nonSamplers.length > 0
        ? { set: 0, binding: 0, size: ubo.size, members: ubo.members }
        : null,
      samplers: samplers.map((s) => ({ name: s.name, type: s.type, set: 1, binding: samplerBinding.get(s.name) })),
      stageSamplers: stageSamplerBindings,
      varyings: vParsed.vertexOut,
    },
    declared: [...ev.decls, ...ef.decls],
  };
}

// ------------------------------------------------------------------ outputs
for (const sub of ['webgl', 'vulkan']) {
  rmSync(join(OUT, sub), { recursive: true, force: true });
  mkdirSync(join(OUT, sub), { recursive: true });
}

const layoutOut = { version: 1, generator: 'tools/shader-build.mjs', programs: {} };
let failures = 0;
const useSpv = !NO_SPV;

function run(cmd, argv) {
  const r = spawnSync(cmd, argv, { encoding: 'utf8' });
  return { ok: r.status === 0, out: (r.stdout || '') + (r.stderr || '') };
}

for (const [pname, spec] of Object.entries(manifest.programs)) {
  const { vert, frag, uniforms: declaredUniforms, samplers: declaredSamplers } = spec;

  // WebGL 2 sources.
  for (const [stage, rel] of [['vert', vert], ['frag', frag]]) {
    const src = webSource(rel);
    writeFileSync(join(OUT, 'webgl', `${pname}.${stage}`), src);
    if (VALIDATE) {
      const r = run('glslangValidator', ['-S', stage, join(OUT, 'webgl', `${pname}.${stage}`)]);
      if (!r.ok) {
        failures++;
        console.error(`[webgl] ${pname}.${stage} failed:\n${r.out}`);
      }
    }
  }

  // Vulkan sources.
  const vk = buildVulkan(vert, frag);
  // Interface check against shared/shaders/shaders.json: every uniform and
  // sampler declared in the canonical manifest must exist in the generated
  // interface and vice versa.
  const actualUniforms = new Set([...vk.declared].filter((d) => !d.type.startsWith('sampler')).map((d) => d.name));
  const actualSamplers = new Set([...vk.declared].filter((d) => d.type.startsWith('sampler')).map((d) => d.name));
  for (const u of declaredUniforms) {
    if (!actualUniforms.has(u)) {
      failures++;
      console.error(`[interface] ${pname}: manifest uniform ${u} missing from source`);
    }
  }
  for (const u of actualUniforms) {
    if (!declaredUniforms.includes(u)) {
      failures++;
      console.error(`[interface] ${pname}: source uniform ${u} missing from manifest`);
    }
  }
  for (const s of declaredSamplers) {
    if (!actualSamplers.has(s)) {
      failures++;
      console.error(`[interface] ${pname}: manifest sampler ${s} missing from source`);
    }
  }
  for (const s of actualSamplers) {
    if (!declaredSamplers.includes(s)) {
      failures++;
      console.error(`[interface] ${pname}: source sampler ${s} missing from manifest`);
    }
  }

  const vsFile = join(OUT, 'vulkan', `${pname}.vert.glsl`);
  const fsFile = join(OUT, 'vulkan', `${pname}.frag.glsl`);
  writeFileSync(vsFile, vk.vsOut);
  writeFileSync(fsFile, vk.fsOut);
  layoutOut.programs[pname] = vk.layout;

  if (useSpv) {
    for (const [stage, file] of [['vert', vsFile], ['frag', fsFile]]) {
      const spv = join(OUT, 'vulkan', `${pname}.${stage}.spv`);
      const c = run('glslangValidator', ['-V', '--target-env', 'vulkan1.1', '-S', stage, file, '-o', spv]);
      if (!c.ok) {
        failures++;
        console.error(`[vulkan] ${pname}.${stage} compile failed:\n${c.out}`);
        continue;
      }
      if (VALIDATE) {
        const v = run('spirv-val', ['--target-env', 'vulkan1.1', spv]);
        if (!v.ok) {
          failures++;
          console.error(`[spirv-val] ${pname}.${stage} failed:\n${v.out}`);
        }
      }
    }
  }
}

writeFileSync(join(OUT, 'vulkan', 'shader_layout.json'), JSON.stringify(layoutOut, null, 2) + '\n');

if (failures > 0) {
  console.error(`shader-build: ${failures} failure(s)`);
  process.exit(1);
}
console.log(`shader-build: ${Object.keys(manifest.programs).length} programs -> ${relative(ROOT, OUT)}${VALIDATE ? ' (validated)' : ''}`);
