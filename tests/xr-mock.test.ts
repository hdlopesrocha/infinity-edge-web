// WebXR integration-path validation against an injected mock runtime.
// There is no headset/OpenXR runtime in CI, so this drives the same
// navigator.xr / XRSession / XRWebGLLayer surface xr.ts expects and checks the
// session lifecycle, stereo eye loop and failure/retry path. It is not a
// hardware/headset validation.
import { afterEach, describe, expect, it, vi } from 'vitest';
import { mat4 } from '../src/engine/math';
import { Camera } from '../src/engine/camera';
import { enterXr, leaveXr, xrActive, xrSupported } from '../src/game/xr';
import { store } from '../src/game/store';

interface FakeView {
  projectionMatrix: Float32Array;
  transform: { matrix: Float32Array };
  viewport: { x: number; y: number; width: number; height: number };
}

type Listener = () => void;

class FakeXRSession {
  readonly listeners = new Map<string, Listener[]>();
  readonly raf: Array<(time: number, frame: unknown) => void> = [];
  readonly renderStates: Record<string, unknown>[] = [];
  readonly referenceSpaces: string[] = [];
  ended = false;
  frame: unknown = null;

  requestAnimationFrame(cb: (time: number, frame: unknown) => void): number {
    this.raf.push(cb);
    return this.raf.length;
  }

  requestReferenceSpace(type: string): Promise<unknown> {
    this.referenceSpaces.push(type);
    return Promise.resolve({ type });
  }

  updateRenderState(state: Record<string, unknown>): void {
    this.renderStates.push(state);
  }

  addEventListener(type: string, cb: Listener): void {
    const list = this.listeners.get(type) ?? [];
    list.push(cb);
    this.listeners.set(type, list);
  }

  emit(type: string): void {
    for (const cb of this.listeners.get(type) ?? []) cb();
  }

  end(): Promise<void> {
    if (!this.ended) {
      this.ended = true;
      this.emit('end');
    }
    return Promise.resolve();
  }

  /** Run one session-owned animation frame (only the latest queued callback). */
  pump(time: number): void {
    const cbs = this.raf.splice(0, this.raf.length);
    for (const cb of cbs) cb(time, this.frame);
  }
}

class FakeXRWebGLLayer {
  readonly framebuffer = { id: 'xr-framebuffer' } as unknown as WebGLFramebuffer;
  readonly framebufferWidth = 1600;
  readonly framebufferHeight = 900;
  readonly viewports = new Map<FakeView, { x: number; y: number; width: number; height: number }>();

  constructor(readonly session: FakeXRSession, readonly gl: unknown) {}

  getViewport(view: FakeView): { x: number; y: number; width: number; height: number } | null {
    return this.viewports.get(view) ?? view.viewport;
  }
}

function makeFakeGl(): WebGL2RenderingContext {
  let makeXRCompatibleCalls = 0;
  // A deliberately minimal GL stub: UiScene/GazeCursor construction fails
  // cleanly into their existing null-fallback paths (no real shaders/draws).
  const gl = {
    drawingBufferWidth: 1280,
    drawingBufferHeight: 640,
    SCISSOR_TEST: 0x0c11,
    makeXRCompatible: () => {
      makeXRCompatibleCalls++;
      return Promise.resolve();
    },
    disable: () => undefined,
    bindFramebuffer: () => undefined,
    createShader: () => null,
    __makeXRCompatibleCalls: () => makeXRCompatibleCalls,
  };
  return gl as unknown as WebGL2RenderingContext;
}

function makeFakeRenderer(): {
  renderer: Parameters<typeof enterXr>[0];
  gl: WebGL2RenderingContext & { __makeXRCompatibleCalls(): number };
  draws: Array<{
    viewport: { x: number; y: number; w: number; h: number } | null;
    presentFbo: WebGLFramebuffer | null;
    far: number;
  }>;
  focusBorders: Array<{ fbo: WebGLFramebuffer | null; view: { x: number; y: number; w: number; h: number } | null }>;
  sampled: number[];
} {
  const gl = makeFakeGl() as WebGL2RenderingContext & { __makeXRCompatibleCalls(): number };
  const camera = new Camera();
  camera.near = 0.1;
  camera.far = 192;
  const draws: Array<{
    viewport: { x: number; y: number; w: number; h: number } | null;
    presentFbo: WebGLFramebuffer | null;
    far: number;
  }> = [];
  const focusBorders: Array<{ fbo: WebGLFramebuffer | null; view: { x: number; y: number; w: number; h: number } | null }> = [];
  const sampled: number[] = [];
  const renderer = {
    gl,
    camera,
    frustum: {} as never,
    xrActive: false,
    viewport: null as { x: number; y: number; w: number; h: number } | null,
    presentFbo: null as WebGLFramebuffer | null,
    presentBounds: null as { w: number; h: number } | null,
    uiOverlay: null,
    focusRect: null as { x: number; y: number; w: number; h: number } | null,
    focusQuad: null,
    focusTint: [0.25, 0.88, 0.82] as [number, number, number],
    focusFeather: 0.16,
    focusBorderEnabled: true,
    suppressUiFocusFallback: false,
    renderOptions: { zoom: 0 },
    drawHudTo: () => undefined,
    drawFocusBorder: (fbo?: WebGLFramebuffer | null, view?: { x: number; y: number; w: number; h: number } | null) => {
      focusBorders.push({ fbo: fbo ?? null, view: view ?? null });
    },
    prepareHud: () => undefined,
    drawHudPlane: () => undefined,
    sampleFrame: (dtMs: number) => {
      sampled.push(dtMs);
    },
    beginFrame: () => undefined,
    endFrame: () => undefined,
    // Capture the per-eye state when the instance draws so the test can assert
    // each eye used its own viewport/framebuffer.
    __draws: draws,
  };
  return { renderer: renderer as unknown as Parameters<typeof enterXr>[0], gl, draws, focusBorders, sampled };
}

function makeFakeInstance(renderer: { __draws: unknown[] }) {
  const updates: number[] = [];
  const instance = {
    gameType: 'BACK',
    canvasW: 0,
    canvasH: 0,
    control: { pauseRequested: false },
    result: null,
    selectedObject: null,
    teams: new Map(),
    notificationText: '',
    update: (dt: number) => {
      updates.push(dt);
    },
    draw: () => {
      const r = renderer as unknown as {
        viewport: { x: number; y: number; w: number; h: number } | null;
        presentFbo: WebGLFramebuffer | null;
        camera: Camera;
        __draws: unknown[];
      };
      // The renderer closure fills instance canvas sizes; capture them via the
      // fake instance itself is not reachable here, so push the observable
      // per-eye renderer state instead.
      (r.__draws as Array<Record<string, unknown>>).push({
        viewport: r.viewport ? { ...r.viewport } : null,
        presentFbo: r.presentFbo,
        far: r.camera.far,
      });
    },
    drawShipsSharp: () => undefined,
    scoreText: () => '',
    aimPos: () => ({ x: 0, y: 0 }),
  };
  return { instance, updates };
}

function installMockXr(options?: { rejectSession?: boolean }) {
  const sessions: FakeXRSession[] = [];
  const xrSystem = {
    isSessionSupported: vi.fn(async (mode: string) => mode === 'immersive-vr'),
    requestSession: vi.fn(async (mode: string, init?: Record<string, unknown>) => {
      if (options?.rejectSession) throw new Error('mock session denied');
      const session = new FakeXRSession();
      session.renderStates.push({ mode, init });
      sessions.push(session);
      return session;
    }),
  };
  vi.stubGlobal('navigator', { xr: xrSystem });
  vi.stubGlobal('XRWebGLLayer', FakeXRWebGLLayer);
  vi.stubGlobal('document', { body: {} });
  vi.stubGlobal('window', { setTimeout, clearTimeout });
  return { xrSystem, sessions };
}

function makeEyeViews(far: number): { left: FakeView; right: FakeView } {
  const aspect = 1600 / 2 / 900;
  const make = (eyeOffset: number, viewport: FakeView['viewport']): FakeView => {
    const transform = mat4.create();
    mat4.translate(transform, transform, [eyeOffset, 0, 0]);
    return {
      projectionMatrix: mat4.perspective(mat4.create(), (90 * Math.PI) / 180, aspect, 0.1, far) as Float32Array,
      transform: { matrix: transform as Float32Array },
      viewport,
    };
  };
  return {
    left: make(-0.032, { x: 0, y: 0, width: 800, height: 900 }),
    right: make(0.032, { x: 800, y: 0, width: 800, height: 900 }),
  };
}

const originalDistance = store.options.distance;

afterEach(() => {
  if (xrActive()) leaveXr(false);
  vi.unstubAllGlobals();
  store.vr = false;
  store.interactive = false;
  store.paused = false;
  store.options.distance = originalDistance;
});

describe('WebXR session integration (mock runtime)', () => {
  it('reports supported from navigator.xr and rejects when absent', async () => {
    installMockXr();
    expect(await xrSupported()).toBe(true);
    vi.stubGlobal('navigator', {});
    expect(await xrSupported()).toBe(false);
  });

  it('enters, renders both stereo eyes each frame, and ends cleanly', async () => {
    const { xrSystem, sessions } = installMockXr();
    const { renderer, gl, draws, focusBorders, sampled } = makeFakeRenderer();
    const { instance, updates } = makeFakeInstance(renderer as unknown as { __draws: unknown[] });
    store.options.distance = 256;
    store.options.partyMode = false;
    store.options.dwellTime = 2;
    store.vr = true;
    store.interactive = false;
    store.paused = false;

    const ended = vi.fn();
    const ok = await enterXr(renderer, () => instance as never, ended);
    expect(ok).toBe(true);
    expect(xrActive()).toBe(true);
    expect(renderer.xrActive).toBe(true);
    expect(xrSystem.requestSession).toHaveBeenCalledWith(
      'immersive-vr',
      expect.objectContaining({ optionalFeatures: ['local-floor', 'bounded-floor', 'dom-overlay'] }),
    );
    expect(gl.__makeXRCompatibleCalls()).toBe(1);
    expect(sessions).toHaveLength(1);
    const session = sessions[0]!;
    expect(session.referenceSpaces).toEqual(['local']);
    // The base layer and the player's draw distance are passed to the runtime.
    expect(session.renderStates[1]).toMatchObject({
      baseLayer: expect.any(FakeXRWebGLLayer),
      depthNear: 0.1,
      depthFar: 256,
    });
    expect(renderer.presentBounds).toEqual({ w: 1600, h: 900 });

    // First session-owned frame: two eyes, per-eye viewport/base layer, fog
    // range and canvas sizes restored after the frame.
    const { left, right } = makeEyeViews(256);
    session.frame = {
      getViewerPose: (space: unknown) => {
        expect(space).toEqual({ type: 'local' });
        return { views: [left, right] };
      },
    };
    session.pump(1000);
    expect(updates).toEqual([16]); // first frame dt clamp = 16 ms
    expect(sampled).toEqual([16]);
    expect(draws).toHaveLength(2);
    expect(draws[0]).toEqual({
      viewport: { x: 0, y: 0, w: 800, h: 900 },
      presentFbo: { id: 'xr-framebuffer' },
      far: 256,
    });
    expect(draws[1]).toEqual({
      viewport: { x: 800, y: 0, w: 800, h: 900 },
      presentFbo: { id: 'xr-framebuffer' },
      far: 256,
    });
    expect(focusBorders).toHaveLength(2);
    expect(renderer.viewport).toBeNull();
    expect(renderer.presentFbo).toBeNull();
    expect(renderer.focusRect).toBeNull();
    expect(renderer.focusQuad).toBeNull();
    expect(instance.canvasW).toBe(1280);
    expect(instance.canvasH).toBe(640);

    // A trigger select recalibrates on the next frame; a second frame at
    // +33 ms advances the simulation by the clamped delta.
    session.emit('select');
    session.pump(1033);
    expect(updates).toEqual([16, 33]);

    // leaving keeps VR split-view mode when asked but ends the XRSession and
    // restores the flat renderer state.
    leaveXr(true);
    expect(session.ended).toBe(true);
    expect(xrActive()).toBe(false);
    expect(renderer.xrActive).toBe(false);
    expect(renderer.presentBounds).toBeNull();
    expect(renderer.focusFeather).toBe(0.16);
    expect(renderer.focusBorderEnabled).toBe(true);
    expect(renderer.suppressUiFocusFallback).toBe(false);
    expect(store.vr).toBe(true);
    expect(ended).toHaveBeenCalledTimes(1);
    // A stopped session does not process further frames.
    session.pump(2000);
    expect(updates).toEqual([16, 33]);
  });

  it('returns false when session creation is rejected and allows a retry', async () => {
    const first = installMockXr({ rejectSession: true });
    const { renderer } = makeFakeRenderer();
    const ended = vi.fn();
    expect(await enterXr(renderer, () => null, ended)).toBe(false);
    expect(xrActive()).toBe(false);
    expect(renderer.xrActive).toBe(false);
    expect(ended).not.toHaveBeenCalled();
    expect(first.sessions).toHaveLength(0);

    // A missing navigator.xr also fails cleanly without throwing.
    vi.stubGlobal('navigator', {});
    expect(await enterXr(renderer, () => null, ended)).toBe(false);

    // Retry against a working runtime succeeds.
    const second = installMockXr();
    expect(await enterXr(renderer, () => null, ended)).toBe(true);
    expect(second.sessions).toHaveLength(1);
    leaveXr(false);
    expect(store.vr).toBe(false);
  });
});
