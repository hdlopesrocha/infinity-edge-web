// WebGL2 capability snapshot: feature/limit-based detection (never GPU-name
// decisions) used by the renderer's quality tiers and measurement export.

import { describe, expect, it } from 'vitest';
import { detectCapabilities } from '../src/engine/gl';

function fakeGL(ext: Record<string, unknown>, params: Record<number, unknown>) {
  const gl = {
    RENDERER: 0x1f01,
    VENDOR: 0x1f00,
    MAX_TEXTURE_SIZE: 0x0d33,
    MAX_3D_TEXTURE_SIZE: 0x8073,
    MAX_RENDERBUFFER_SIZE: 0x84e8,
    MAX_TEXTURE_IMAGE_UNITS: 0x8872,
    MAX_SAMPLES: 0x8d57,
    MAX_VERTEX_ATTRIBS: 0x8869,
    getExtension(name: string) {
      return ext[name] ?? null;
    },
    getParameter(p: number) {
      return params[p];
    },
  };
  return gl as unknown as WebGL2RenderingContext;
}

describe('WebGL2 capability detection', () => {
  it('reports limits, float targets, anisotropy and compressed formats', () => {
    const aniso = { MAX_TEXTURE_MAX_ANISOTROPY_EXT: 0x84ff };
    const dbg = { UNMASKED_RENDERER_WEBGL: 0x9246, UNMASKED_VENDOR_WEBGL: 0x9245 };
    const gl = fakeGL({
      EXT_color_buffer_float: {},
      EXT_texture_filter_anisotropic: aniso,
      WEBGL_compressed_texture_astc: {},
      WEBGL_compressed_texture_etc: {},
      WEBGL_debug_renderer_info: dbg,
    }, {
      0x1f01: 'mock-renderer',
      0x1f00: 'mock-vendor',
      0x0d33: 8192,
      0x8073: 2048,
      0x84e8: 8192,
      0x8872: 32,
      0x8d57: 4,
      0x8869: 16,
      0x9246: 'Capability Feature GPU (not used for decisions)',
      0x9245: 'Test Vendor',
      0x84ff: 16,
    });
    const caps = detectCapabilities(gl);
    expect(caps.api).toBe('webgl2');
    expect(caps.maxTextureSize).toBe(8192);
    expect(caps.max3DTextureSize).toBe(2048);
    expect(caps.maxTextureImageUnits).toBe(32);
    expect(caps.floatColorTargets).toBe(true);
    expect(caps.halfFloatColorTargets).toBe(false);
    expect(caps.anisotropy).toBe(true);
    expect(caps.maxAnisotropy).toBe(16);
    expect(caps.compressed).toEqual({ s3tc: false, astc: true, etc2: true, bptc: false });
    expect(caps.renderer).toBe('Capability Feature GPU (not used for decisions)');
    expect(caps.vendor).toBe('Test Vendor');
  });

  it('falls back to base parameters and reports missing extensions safely', () => {
    const gl = fakeGL({}, {
      0x1f01: 'Plain GL',
      0x1f00: 'Plain Vendor',
      0x0d33: 4096,
      0x8073: 512,
      0x84e8: 4096,
      0x8872: 16,
      0x8d57: 1,
      0x8869: 16,
    });
    const caps = detectCapabilities(gl);
    expect(caps.floatColorTargets).toBe(false);
    expect(caps.anisotropy).toBe(false);
    expect(caps.maxAnisotropy).toBe(1);
    expect(caps.compressed).toEqual({ s3tc: false, astc: false, etc2: false, bptc: false });
    expect(caps.renderer).toBe('Plain GL');
  });

  it('tolerates getExtension throwing', () => {
    const gl = fakeGL({}, {
      0x1f01: 'Plain', 0x1f00: 'Vendor', 0x0d33: 1024, 0x8073: 64,
      0x84e8: 1024, 0x8872: 8, 0x8d57: 0, 0x8869: 8,
    });
    (gl as unknown as { getExtension: () => never }).getExtension = () => {
      throw new Error('blocked extension');
    };
    const caps = detectCapabilities(gl);
    expect(caps.floatColorTargets).toBe(false);
    expect(caps.anisotropy).toBe(false);
  });
});
