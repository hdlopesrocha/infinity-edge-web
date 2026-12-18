export function initGL(canvas: HTMLCanvasElement): WebGL2RenderingContext | null {
  const gl = canvas.getContext('webgl2', {
    antialias: true,
    depth: true,
    stencil: false,
    alpha: false,
    premultipliedAlpha: false,
    powerPreference: 'high-performance',
  }) as WebGL2RenderingContext | null;
  if (!gl) return null;
  gl.enable(gl.DEPTH_TEST);
  gl.depthFunc(gl.LEQUAL);
  gl.enable(gl.CULL_FACE);
  gl.cullFace(gl.BACK);
  gl.frontFace(gl.CCW);
  gl.disable(gl.BLEND);
  gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
  gl.clearColor(0, 0, 0, 1);
  gl.clearDepth(1);
  return gl;
}

export function resizeGL(canvas: HTMLCanvasElement, gl: WebGL2RenderingContext, maxDpr = 2): boolean {
  const dpr = Math.min(window.devicePixelRatio || 1, maxDpr);
  const w = Math.max(1, Math.floor(canvas.clientWidth * dpr));
  const h = Math.max(1, Math.floor(canvas.clientHeight * dpr));
  if (canvas.width !== w || canvas.height !== h) {
    canvas.width = w;
    canvas.height = h;
    gl.viewport(0, 0, w, h);
    return true;
  }
  return false;
}

export function watchContextLoss(
  canvas: HTMLCanvasElement,
  onLost: () => void,
  onRestored: () => void,
): () => void {
  const lost = (e: Event) => {
    e.preventDefault();
    onLost();
  };
  const restored = () => onRestored();
  canvas.addEventListener('webglcontextlost', lost, false);
  canvas.addEventListener('webglcontextrestored', restored, false);
  return () => {
    canvas.removeEventListener('webglcontextlost', lost, false);
    canvas.removeEventListener('webglcontextrestored', restored, false);
  };
}

/** Central WebGL2 capability snapshot used for quality tiers and diagnostics.
 *  Decisions are based on features/limits only, never on GPU name strings. */
export interface EngineCapabilities {
  api: 'webgl2';
  maxTextureSize: number;
  max3DTextureSize: number;
  maxRenderbufferSize: number;
  maxTextureImageUnits: number;
  maxSamples: number;
  maxVertexAttribs: number;
  floatColorTargets: boolean;
  halfFloatColorTargets: boolean;
  anisotropy: boolean;
  maxAnisotropy: number;
  compressed: {
    s3tc: boolean;
    astc: boolean;
    etc2: boolean;
    bptc: boolean;
  };
  renderer: string;
  vendor: string;
}

export function detectCapabilities(gl: WebGL2RenderingContext): EngineCapabilities {
  const ext = (name: string): unknown => {
    try { return gl.getExtension(name); } catch { return null; }
  };
  const aniso = ext('EXT_texture_filter_anisotropic') as { MAX_TEXTURE_MAX_ANISOTROPY_EXT?: number } | null;
  const dbg = ext('WEBGL_debug_renderer_info') as {
    UNMASKED_RENDERER_WEBGL?: number; UNMASKED_VENDOR_WEBGL?: number;
  } | null;
  const renderer = dbg?.UNMASKED_RENDERER_WEBGL
    ? String(gl.getParameter(dbg.UNMASKED_RENDERER_WEBGL))
    : String(gl.getParameter(gl.RENDERER));
  const vendor = dbg?.UNMASKED_VENDOR_WEBGL
    ? String(gl.getParameter(dbg.UNMASKED_VENDOR_WEBGL))
    : String(gl.getParameter(gl.VENDOR));
  return {
    api: 'webgl2',
    maxTextureSize: gl.getParameter(gl.MAX_TEXTURE_SIZE) as number,
    max3DTextureSize: gl.getParameter(gl.MAX_3D_TEXTURE_SIZE) as number,
    maxRenderbufferSize: gl.getParameter(gl.MAX_RENDERBUFFER_SIZE) as number,
    maxTextureImageUnits: gl.getParameter(gl.MAX_TEXTURE_IMAGE_UNITS) as number,
    maxSamples: gl.getParameter(gl.MAX_SAMPLES) as number,
    maxVertexAttribs: gl.getParameter(gl.MAX_VERTEX_ATTRIBS) as number,
    floatColorTargets: !!ext('EXT_color_buffer_float'),
    halfFloatColorTargets: !!ext('EXT_color_buffer_half_float'),
    anisotropy: !!aniso,
    maxAnisotropy: aniso?.MAX_TEXTURE_MAX_ANISOTROPY_EXT
      ? (gl.getParameter(aniso.MAX_TEXTURE_MAX_ANISOTROPY_EXT) as number)
      : 1,
    compressed: {
      s3tc: !!ext('WEBGL_compressed_texture_s3tc'),
      astc: !!ext('WEBGL_compressed_texture_astc'),
      etc2: !!ext('WEBGL_compressed_texture_etc'),
      bptc: !!ext('EXT_texture_compression_bptc'),
    },
    renderer,
    vendor,
  };
}
