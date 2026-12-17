// GLSL ES 3.00 program helpers. All shader algorithms live in
// shared/shaders/ and are imported through tools/vite-shader-plugin.mjs; the
// Android Vulkan pipeline compiles the same shared sources to SPIR-V.
// See docs/SHADER_ARCHITECTURE.md.

export { default as LIT_VERT } from '../../shared/shaders/lit.vert';
export { default as LIT_FRAG } from '../../shared/shaders/lit.frag';
export { default as UNLIT_VERT } from '../../shared/shaders/unlit.vert';
export { default as UNLIT_FRAG } from '../../shared/shaders/unlit.frag';
export { default as BB_VERT } from '../../shared/shaders/bb.vert';
export { default as BB_FRAG } from '../../shared/shaders/bb.frag';
export { default as BBQ_VERT } from '../../shared/shaders/bbq.vert';
export { default as BBQ_FRAG } from '../../shared/shaders/bbq.frag';
export { default as SMOKE_VERT } from '../../shared/shaders/smoke.vert';
export { default as SMOKE_FRAG } from '../../shared/shaders/smoke.frag';
export { default as PLUME_VERT } from '../../shared/shaders/plume.vert';
export { default as PLUME_FRAG } from '../../shared/shaders/plume.frag';
export { default as GLOW_VERT } from '../../shared/shaders/plume.vert';
export { default as GLOW_FRAG } from '../../shared/shaders/glow.frag';
export { default as FS_VERT } from '../../shared/shaders/post/fs.vert';
export { default as POST_MB_FRAG } from '../../shared/shaders/post/motion_blur.frag';
export { default as POST_VELOCITY_DEBUG_FRAG } from '../../shared/shaders/post/velocity_debug.frag';
export { default as POST_BRIGHT_FRAG } from '../../shared/shaders/post/bright.frag';
export { default as POST_BLUR_FRAG } from '../../shared/shaders/post/blur.frag';
export { default as POST_FOCUS_SCENE_FRAG } from '../../shared/shaders/post/focus_scene.frag';
export { default as POST_COMPOSITE_FRAG } from '../../shared/shaders/post/composite.frag';

function compileShader(gl: WebGL2RenderingContext, type: number, src: string): WebGLShader {
  const s = gl.createShader(type)!;
  gl.shaderSource(s, src);
  gl.compileShader(s);
  if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) {
    const log = gl.getShaderInfoLog(s);
    gl.deleteShader(s);
    throw new Error('Shader compile failed: ' + log);
  }
  return s;
}

export function linkProgram(gl: WebGL2RenderingContext, vsSrc: string, fsSrc: string): WebGLProgram {
  const p = gl.createProgram()!;
  gl.attachShader(p, compileShader(gl, gl.VERTEX_SHADER, vsSrc));
  gl.attachShader(p, compileShader(gl, gl.FRAGMENT_SHADER, fsSrc));
  gl.linkProgram(p);
  if (!gl.getProgramParameter(p, gl.LINK_STATUS)) {
    const log = gl.getProgramInfoLog(p);
    gl.deleteProgram(p);
    throw new Error('Program link failed: ' + log);
  }
  return p;
}

export function uniforms(gl: WebGL2RenderingContext, p: WebGLProgram, names: string[]): Record<string, WebGLUniformLocation | null> {
  const out: Record<string, WebGLUniformLocation | null> = {};
  for (const n of names) out[n] = gl.getUniformLocation(p, n);
  return out;
}
