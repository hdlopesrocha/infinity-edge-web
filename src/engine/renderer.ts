// Renderer host: canvas, GL context, camera, programs, scene target + post
// chain, stable loop.

import { Camera } from './camera';
import { Draw } from './draw';
import { createFrustum, extractFrustum } from './frustum';
import type { FrustumPlanes } from './frustum';
import type { CullStats } from './octree';
import { detectCapabilities, initGL, resizeGL, watchContextLoss } from './gl';
import type { EngineCapabilities } from './gl';
import { clearTextureCache } from './texture';
import type { TexEntry } from './texture';
import { clearModelCache } from './model';
import { mat4, vec3 } from './math';
import { createNoiseTexture } from './noise';
import type { NoiseTexture } from './noise';
import { Post, ZOOM_BLUR } from './post';
import { HudOverlay } from './hud3d';
import { focusBorderStrips } from './focusborder';
import { PanelBorder } from './vrpanel';
import type { PlaneQuad } from './vrpanel';
import { ScreenOverlay } from './overlay';
import type { ScreenUi } from './overlay';
import type { store } from '../game/store';

type HudSnapshot = typeof store.hud;

export type QualityTier = 'high' | 'balanced' | 'low';

export interface RenderStats {
  fps: number;
  /** Game-object mesh draws tracked by the scene (legacy/compat counter). */
  draws: number;
  culled: number;
  visible: number;
  /** Actual Draw/Post GPU submissions and geometry in the last frame. */
  gpuDrawCalls: number;
  triangles: number;
  instances: number;
  batches: number;
  programSwitches: number;
  textureBinds: number;
  uploadBytes: number;
  postPasses: number;
  lod0: number;
  lod1: number;
  lod2: number;
  lod3: number;
}

export interface RenderOptions {
  /** Lens-flare strength sampled from the rendered bright pass (0 = off). */
  flare: number;
  flareTex: TexEntry | null;
  /** Zoom-blur radius at the screen edge (UV), from the ship's speed. */
  zoom: number;
  /** Screen point (UV) the ship is flying toward. */
  zoomCenterX: number;
  zoomCenterY: number;
}

// Motion-blur tunables live in engine/motion.ts (exposure seconds, streak
// cap, sample count, depth tolerance) together with the conventions they
// follow. The velocity buffer already measures displacement per rendered
// frame, so the exposure is converted to a *fraction of the measured frame
// interval* -- never multiplied by delta time again.

export class Renderer {
  canvas: HTMLCanvasElement;
  gl: WebGL2RenderingContext;
  draw: Draw;
  /** Offscreen scene target + motion-blur / lens-flare post chain. */
  post: Post;
  /** Tileable 3D Perlin field used by the smoke and the flare plume. */
  noise: NoiseTexture;
  camera = new Camera();
  frustum: FrustumPlanes = createFrustum();
  stats: RenderStats = {
    fps: 0, draws: 0, culled: 0, visible: 0,
    gpuDrawCalls: 0, triangles: 0, instances: 0, batches: 0,
    programSwitches: 0, textureBinds: 0, uploadBytes: 0, postPasses: 0,
    lod0: 0, lod1: 0, lod2: 0, lod3: 0,
  };
  /** Feature/limit snapshot from the context (never GPU-name based). */
  capabilities: EngineCapabilities;
  /** Dynamic scene target resolution scale (1 = native, presentation stays
   *  full-size so UI/HUD text and the composite viewport remain sharp). */
  renderScale = 1;
  quality: QualityTier = 'high';
  private zoomSamples = ZOOM_BLUR.samples;
  private debugEl: HTMLElement | null = null;
  private debugOn = false;
  /** Smoothed display frame interval in milliseconds (HUD readout). */
  frameMs = 0;
  renderOptions: RenderOptions = { flare: 0.9, flareTex: null, zoom: 0, zoomCenterX: 0.5, zoomCenterY: 0.5 };
  /** Composite target: null = whole canvas, or one eye's rectangle in stereo VR. */
  viewport: { x: number; y: number; w: number; h: number } | null = null;
  /**
   * Optional focus rectangle for the current view in normalized UV (bottom-
   * left origin), set by the match/XR hosts. Flat menus leave this null and
   * the active ScreenUi supplies its painted content rectangle instead.
   */
  focusRect: { x: number; y: number; w: number; h: number } | null = null;
  /**
   * Optional projected silhouette of a world-space panel, in the current
   * view's UV. The XR driver supplies this for the oblique menu panel so the
   * focus stroke follows its trapezoid instead of the axis-aligned bounding
   * box used for the blur region. Null keeps the flat/strips path.
   */
  focusQuad: PlaneQuad | null = null;
  /** Player/team colour used by the focus veil. Matches team1 until
   *  a live ship supplies its own colour. */
  focusTint: [number, number, number] = [64 / 255, 224 / 255, 208 / 255];
  /** UV height over which the veil ramps from the UI edge to full strength. */
  focusFeather = 0.16;
  /** 0..1 overall veil strength. 0: no blur/tint outside the 2D plane. */
  focusStrength = 0;
  /** Player-colour boundary stroke just inside the sharp UI island, CSS px. */
  focusBorderCssPx = 2;
  /** Draw the player-colour focus frame (flat UI/HUD or immersive menu). */
  focusBorderEnabled = true;
  /** XR: never fall back to the flat design rectangle when the projected
   *  plane has no focus island (looking away), or the frame jumps off it. */
  suppressUiFocusFallback = false;
  /** Composite framebuffer: null = the canvas; WebXR sets its base layer here. */
  presentFbo: WebGLFramebuffer | null = null;
  /** Pixel size of the presentation target. null = the canvas; WebXR sets its
   *  layer size (the eye rects live in that space, not the canvas's). */
  presentBounds: { w: number; h: number } | null = null;
  /** Reusable counter for hierarchical culling (no per-frame allocation). */
  readonly cullStats: CullStats = { culled: 0 };
  onFrame: ((dtMs: number) => void) | null = null;
  /** True while a WebXR session drives the rendering (see game/xr.ts). */
  xrActive = false;
  /** Stage-5 overlay, drawn into the UI target ahead of the final pass. */
  private hudOverlay: HudOverlay | null = null;
  private screenOverlay: ScreenOverlay | null = null;
  private panelBorder: PanelBorder | null = null;
  /**
   * Full-screen UI layer, composited over the HUD in the UI target. The
   * multiplayer lobby sets this (no DOM UI on that route); null everywhere
   * else. Repainted only when its version changes.
   */
  uiOverlay: ScreenUi | null = null;
  onStats: ((s: RenderStats) => void) | null = null;
  onRebuilt: (() => void) | null = null;
  private raf = 0;
  private last = 0;
  private running = false;
  private frames = 0;
  private fpsT = 0;
  private unwatch: (() => void) | null = null;
  private resizeObs: ResizeObserver | null = null;
  private lastViewProj = mat4.create();
  private hasPrevViewProj = false;
  private startTime = performance.now();
  /** Last frame's delta, used to keep the motion-blur exposure time-constant. */
  private frameDtMs = 1000 / 60;
  /** Previous frame's camera position (camera-locked geometry velocity). */
  readonly prevCameraPos = vec3.create();

  constructor(canvas: HTMLCanvasElement) {
    this.canvas = canvas;
    const gl = initGL(canvas);
    if (!gl) throw new Error('WebGL2 not available');
    this.gl = gl;
    this.capabilities = detectCapabilities(gl);
    this.draw = new Draw(gl);
    this.post = new Post(gl);
    this.noise = createNoiseTexture(gl);
    this.draw.bindNoise(this.noise.tex);
    resizeGL(canvas, gl);
    this.post.resize(canvas.width, canvas.height);
    this.draw.bindSceneDepth(this.post.depthTex);
    this.unwatch = watchContextLoss(
      canvas,
      () => this.handleLost(),
      () => this.handleRestored(),
    );
    this.resizeObs = new ResizeObserver(() => {
      if (resizeGL(canvas, gl)) {
        this.camera.setAspect(canvas.clientWidth / Math.max(1, canvas.clientHeight));
        this.syncTargets();
      }
    });
    this.resizeObs.observe(canvas);
    this.camera.setAspect(canvas.clientWidth / Math.max(1, canvas.clientHeight));
    this.camera.updateMatrices();
    // Opt-in perf overlay (`?perf=1` or setDebugOverlay(true)); zero DOM work
    // while disabled.
    try {
      if (typeof location !== 'undefined' && new URLSearchParams(location.search).has('perf')) {
        this.setDebugOverlay(true);
      }
    } catch { /* non-browser test context */ }
  }

  /** (Re)size the scene/post targets and re-bind the depth copy. */
  private syncTargets(): void {
    this.post.resize(this.canvas.width, this.canvas.height);
    this.draw.bindSceneDepth(this.post.depthTex);
    this.gl.viewport(0, 0, this.canvas.width, this.canvas.height);
  }

  private handleLost(): void {
    cancelAnimationFrame(this.raf);
    this.running = false;
  }

  private handleRestored(): void {
    // Every GPU object from the lost context is invalid: rebuild the draw
    // programs, the post targets and the noise field, then drop the
    // texture/model caches before the scenes re-upload.
    this.draw = new Draw(this.gl);
    this.post = new Post(this.gl);
    this.post.setRenderScale(this.renderScale);
    this.noise = createNoiseTexture(this.gl);
    this.draw.bindNoise(this.noise.tex);
    // GL overlay helpers hold handles from the lost context; recreate lazily.
    this.hudOverlay = null;
    this.screenOverlay = null;
    try { this.panelBorder?.dispose(); } catch { /* lost context */ }
    this.panelBorder = null;
    this.hasPrevViewProj = false;
    this.syncTargets();
    clearTextureCache();
    clearModelCache();
    this.onRebuilt?.();
    if (!this.running) this.start();
  }

  beginFrame(): void {
    const gl = this.gl;
    if (resizeGL(this.canvas, gl)) {
      this.camera.setAspect(this.canvas.clientWidth / Math.max(1, this.canvas.clientHeight));
      this.syncTargets();
    }
    const st = this.stats;
    st.draws = 0;
    st.culled = 0;
    st.visible = 0;
    st.gpuDrawCalls = 0;
    st.triangles = 0;
    st.instances = 0;
    st.batches = 0;
    st.programSwitches = 0;
    st.textureBinds = 0;
    st.uploadBytes = 0;
    st.postPasses = 0;
    st.lod0 = st.lod1 = st.lod2 = st.lod3 = 0;
    this.draw.resetFrameStats();
    this.cullStats.culled = 0;
    extractFrustum(this.camera.viewProj, this.frustum);
    // Velocity for the motion-blur stage: each object is drawn against the
    // previous frame's view-projection (sky/walls included, so the blur follows
    // the camera too).
    this.draw.prevViewProj = this.hasPrevViewProj ? this.lastViewProj : this.camera.viewProj;
    this.draw.farPlane = this.camera.far;
    this.draw.setTime((performance.now() - this.startTime) / 1000);
    this.post.begin();
    this.post.clearUI();
    this.draw.onBlitDepth = () => this.post.blitDepth();
  }

  /** The UI rect for this view in UV, normalized by the *presentation* target
   *  (canvas or XR layer), so painting and sampling agree in every mode. */
  private uiRectUV(): { x: number; y: number; w: number; h: number } {
    const b = this.presentBounds ?? { w: this.post.w, h: this.post.h };
    const bw = Math.max(1, b.w), bh = Math.max(1, b.h);
    const r = this.viewport ?? { x: 0, y: 0, w: bw, h: bh };
    return { x: r.x / bw, y: r.y / bh, w: r.w / bw, h: r.h / bh };
  }

  /** Paint the GL HUD straight into a target rectangle (per eye in VR, the
   *  whole canvas otherwise): the same overlay, the same math everywhere -
   *  nothing to normalize, so left and right can only match. */
  drawHudTo(fbo: WebGLFramebuffer | null, rect: { x: number; y: number; w: number; h: number }, hud: HudSnapshot | null): void {
    if (!hud) return;
    try {
      if (!this.hudOverlay) this.hudOverlay = new HudOverlay(this.gl);
      this.hudOverlay.update(hud);
      this.hudOverlay.draw(fbo, rect);
    } catch { /* a failed overlay must never kill the frame */ }
  }

  /** Paint the HUD snapshot into its texture without compositing it. */
  prepareHud(hud: HudSnapshot | null): void {
    if (!hud) return;
    try {
      if (!this.hudOverlay) this.hudOverlay = new HudOverlay(this.gl);
      this.hudOverlay.update(hud);
    } catch { /* a failed overlay must never kill the frame */ }
  }

  /**
   * Draw the prepared HUD as a world-space panel in the current eye. The XR
   * session paints the snapshot once (base view) and calls this per eye, so the
   * HUD is a plane in the scene with correct stereo parallax instead of two
   * screen-space copies.
   */
  drawHudPlane(
    fbo: WebGLFramebuffer | null, view: Float32Array, proj: Float32Array,
    center: vec3, right: vec3, up: vec3, halfW: number, halfH: number,
  ): void {
    try {
      this.hudOverlay?.drawPlane(fbo, view, proj, center, right, up, halfW, halfH);
    } catch { /* a failed overlay must never kill the frame */ }
  }

  /** Stage 5: paint the GL HUD into this view's UI rect (null = skip). */
  drawUI(hud: HudSnapshot | null, uv: { x: number; y: number; w: number; h: number }): void {
    const rect = {
      x: uv.x * this.post.w,
      y: uv.y * this.post.h,
      w: uv.w * this.post.w,
      h: uv.h * this.post.h,
    };
    if (hud) {
      try {
        if (!this.hudOverlay) this.hudOverlay = new HudOverlay(this.gl);
        this.hudOverlay.update(hud);
        const gl = this.gl;
        gl.bindFramebuffer(gl.FRAMEBUFFER, this.post.uiFbo);
        gl.drawBuffers([gl.COLOR_ATTACHMENT0]);
        // The UI target is always canvas-sized: map the view's UV rect into it.
        this.hudOverlay.draw(this.post.uiFbo, rect);
      } catch { /* a failed overlay must never kill the frame */ }
    }
    // Immersive sessions draw the same overlay as a world-space panel in the
    // scene (see game/xr.ts); pasting it over each eye as well would show the
    // menu twice.
    if (this.uiOverlay && !this.xrActive) {
      try {
        if (!this.screenOverlay) this.screenOverlay = new ScreenOverlay(this.gl);
        this.screenOverlay.drawUi(this.post.uiFbo, rect, this.uiOverlay, this.post.w, this.post.h);
      } catch { /* a failed overlay must never kill the frame */ }
    }
  }

  /**
   * Focus rectangle supplied by the flat ScreenUi. The UI texture is authored
   * over the full post canvas, so its design rectangle is normalized against
   * that canvas even when the composite writes it into one stereo eye.
   */
  private uiFocusRect(): { x: number; y: number; w: number; h: number } | null {
    const ui = this.uiOverlay;
    if (!ui?.focusRect) return null;
    const w = Math.max(1, this.post.w), h = Math.max(1, this.post.h);
    const r = ui.focusRect(w, h);
    if (!r || r.w <= 0 || r.h <= 0) return null;
    return {
      x: r.x / w,
      y: 1 - (r.y + r.h) / h,
      w: r.w / w,
      h: r.h / h,
    };
  }

  /** Composite the targets (call after the scene draw and drawUI). */
  endFrame(hud?: HudSnapshot | null): void {
    mat4.copy(this.lastViewProj, this.camera.viewProj);
    vec3.copy(this.prevCameraPos, this.camera.position);
    this.hasPrevViewProj = true;
    // Paint and sample the same UV rect (the eye's own rect in XR/stereo), so
    // both eyes show the UI in the same relative position and nothing doubles.
    const uv = this.uiRectUV();
    this.drawUI(hud ?? null, uv);
    this.post.present({
      uiRect: uv,
      viewport: this.viewport,
      fbo: this.presentFbo,
      flare: this.renderOptions.flare,
      flareTex: this.renderOptions.flareTex,
      zoom: this.renderOptions.zoom,
      zoomSamples: this.zoomSamples,
      zoomCenterX: this.renderOptions.zoomCenterX,
      zoomCenterY: this.renderOptions.zoomCenterY,
      focus: this.focusRect ?? (this.suppressUiFocusFallback ? null : this.uiFocusRect()),
      focusQuad: this.focusQuad,
      focusTint: this.focusTint,
      focusFeather: this.focusFeather,
      focusStrength: this.focusStrength,
      // A projected quad is stroked after the panel is drawn; the composite
      // pass only needs the blur island, not a second axis-aligned border.
      focusBorderPx: this.focusBorderEnabled && !this.focusQuad ? this.focusBorderPx() : 0,
    });
    // Publish the submission counters measured by the Draw/Post layers.
    const fs = this.draw.frameStats;
    const st = this.stats;
    st.triangles = fs.triangles;
    st.gpuDrawCalls = fs.drawCalls + this.post.passCount;
    st.instances = fs.instances;
    st.batches = fs.batches;
    st.programSwitches = fs.programSwitches;
    st.textureBinds = fs.textureBinds;
    st.uploadBytes = fs.uploadBytes;
    st.postPasses = this.post.passCount;
  }

  /** Track the selected model LOD for diagnostics (clamped to 0..3). */
  trackLod(index: number): void {
    if (index <= 0) this.stats.lod0++;
    else if (index === 1) this.stats.lod1++;
    else if (index === 2) this.stats.lod2++;
    else this.stats.lod3++;
  }

  /** Dynamic offscreen resolution scale (0.5..1); presentation stays native. */
  setRenderScale(scale: number): void {
    const s = Math.max(0.5, Math.min(1, scale));
    if (Math.abs(s - this.renderScale) < 1e-4) return;
    this.renderScale = s;
    this.post.setRenderScale(s);
    this.syncTargets();
  }

  /** Capability/measurement quality tier. high = native 16-tap zoom; balanced
   *  and low trade scene resolution and zoom taps for frame rate. */
  setQuality(tier: QualityTier): void {
    this.quality = tier;
    if (tier === 'high') {
      this.zoomSamples = ZOOM_BLUR.samples;
      this.setRenderScale(1);
    } else if (tier === 'balanced') {
      this.zoomSamples = 10;
      this.setRenderScale(0.85);
    } else {
      this.zoomSamples = 6;
      this.setRenderScale(0.7);
    }
  }

  /** Complete JSON-serializable measurement export (diagnostics/benchmarks). */
  exportMetrics(): Record<string, unknown> {
    return {
      timestamp: new Date().toISOString(),
      stats: { ...this.stats },
      frameMs: this.frameMs,
      renderScale: this.renderScale,
      quality: this.quality,
      zoomSamples: this.zoomSamples,
      canvas: {
        width: this.gl.drawingBufferWidth,
        height: this.gl.drawingBufferHeight,
        clientWidth: this.canvas.clientWidth,
        clientHeight: this.canvas.clientHeight,
      },
      post: { w: this.post.w, h: this.post.h, sceneW: this.post.sceneW, sceneH: this.post.sceneH },
      capabilities: {
        ...this.capabilities,
        compressed: { ...this.capabilities.compressed },
      },
    };
  }

  exportMetricsJSON(): string {
    return JSON.stringify(this.exportMetrics(), null, 2);
  }

  /** Toggle the opt-in DOM diagnostics overlay. While off there is no
   *  per-frame DOM work and no overlay element exists. */
  setDebugOverlay(on: boolean): void {
    if (on === this.debugOn) return;
    this.debugOn = on;
    if (!on) {
      this.debugEl?.parentNode?.removeChild(this.debugEl);
      this.debugEl = null;
      return;
    }
    if (typeof document === 'undefined') { this.debugOn = false; return; }
    const el = document.createElement('pre');
    el.style.cssText = [
      'position:fixed', 'left:8px', 'top:8px', 'z-index:9999', 'margin:0',
      'padding:6px 8px', 'background:rgba(0,0,0,0.72)', 'color:#bff',
      'font:11px/1.35 ui-monospace,SFMono-Regular,Menlo,monospace',
      'pointer-events:none', 'white-space:pre', 'border-radius:3px',
    ].join(';');
    el.textContent = 'perf';
    (document.body ?? document.documentElement).appendChild(el);
    this.debugEl = el;
    this.updateDebugOverlay();
  }

  setDebugOverlayVisible(on: boolean): void { this.setDebugOverlay(on); }

  get debugOverlayVisible(): boolean { return this.debugOn; }

  private updateDebugOverlay(): void {
    if (!this.debugEl) return;
    const s = this.stats;
    this.debugEl.textContent = [
      `fps ${s.fps}  frame ${this.frameMs.toFixed(1)} ms  q ${this.quality}  scale ${this.renderScale.toFixed(2)}`,
      `gpu draws ${s.gpuDrawCalls}  draws ${s.draws}  tris ${s.triangles}  inst ${s.instances}  batches ${s.batches}`,
      `visible ${s.visible}  culled ${s.culled}  lod ${s.lod0}/${s.lod1}/${s.lod2}/${s.lod3}`,
      `post ${s.postPasses} passes  programs ${s.programSwitches}  tex ${s.textureBinds}  upload ${(s.uploadBytes / 1024).toFixed(1)} KB`,
    ].join('\n');
  }

  /** 2 CSS px in the target's physical pixels (the canvas may be HiDPI). */
  private focusBorderPx(): number {
    const cssW = this.canvas.clientWidth;
    const dpr = cssW > 0
      ? this.gl.drawingBufferWidth / cssW
      : (globalThis.devicePixelRatio || 1);
    return Math.max(1, this.focusBorderCssPx * dpr);
  }

  /**
   * Draw the player-colour focus frame after UI/HUD/world-space panel passes.
   * The composite shader already paints it under the flat UI and the HUD; this
   * clears the same four inside strips on top, so an immersive panel or an
   * opaque HUD pixel can never hide the boundary. `view` is one eye's target
   * rectangle in physical pixels; the focus rectangle is normalized to it.
   */
  drawFocusBorder(
    fbo: WebGLFramebuffer | null = this.presentFbo,
    view: { x: number; y: number; w: number; h: number } | null = this.viewport,
  ): void {
    if (!this.focusBorderEnabled) return;
    const bounds = this.presentBounds ?? {
      w: this.gl.drawingBufferWidth,
      h: this.gl.drawingBufferHeight,
    };
    const vp = view ?? { x: 0, y: 0, w: bounds.w, h: bounds.h };
    if (vp.w <= 0 || vp.h <= 0) return;
    // Oblique world-space panel: stroke its four projected edges exactly.
    if (this.focusQuad) {
      if (!this.panelBorder) this.panelBorder = new PanelBorder(this.gl);
      this.panelBorder.draw(fbo, vp, this.focusQuad, this.focusTint, this.focusBorderPx());
      return;
    }
    const rect = this.focusRect
      ?? (this.suppressUiFocusFallback ? null : this.uiFocusRect());
    if (!rect) return;
    // Keep the stroke wholly inside the focus rectangle. Values stay
    // unclamped here: an edge that is off-viewport must not turn into a line
    // along the viewport border.
    const strips = focusBorderStrips(rect, vp, this.focusBorderPx());
    if (strips.length === 0) return;
    const gl = this.gl;
    const prevFbo = gl.getParameter(gl.FRAMEBUFFER_BINDING) as WebGLFramebuffer | null;
    const scissorOn = gl.isEnabled(gl.SCISSOR_TEST);
    const prevScissor = gl.getParameter(gl.SCISSOR_BOX) as Int32Array;
    const prevClear = gl.getParameter(gl.COLOR_CLEAR_VALUE) as Float32Array;
    const prevMask = gl.getParameter(gl.COLOR_WRITEMASK) as boolean[];
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    gl.enable(gl.SCISSOR_TEST);
    gl.colorMask(true, true, true, true);
    gl.clearColor(this.focusTint[0], this.focusTint[1], this.focusTint[2], 1);
    for (const strip of strips) {
      const cx = Math.max(strip.x, vp.x);
      const cy = Math.max(strip.y, vp.y);
      const cw = Math.min(strip.x + strip.w, vp.x + vp.w) - cx;
      const ch = Math.min(strip.y + strip.h, vp.y + vp.h) - cy;
      if (cw <= 0 || ch <= 0) continue;
      gl.scissor(cx, cy, cw, ch);
      gl.clear(gl.COLOR_BUFFER_BIT);
    }
    gl.clearColor(prevClear[0], prevClear[1], prevClear[2], prevClear[3]);
    gl.colorMask(prevMask[0], prevMask[1], prevMask[2], prevMask[3]);
    if (scissorOn) gl.scissor(prevScissor[0], prevScissor[1], prevScissor[2], prevScissor[3]);
    else gl.disable(gl.SCISSOR_TEST);
    gl.bindFramebuffer(gl.FRAMEBUFFER, prevFbo);
  }

  trackDraws(n = 1): void {
    this.stats.draws += n;
  }

  trackCulled(n = 1): void {
    this.stats.culled += n;
  }

  /** Read after the frame: objects the octree rejected this frame. */
  get culledThisFrame(): number {
    return this.cullStats.culled;
  }

  camPos(): vec3 {
    return this.camera.position;
  }

  /** Feed a display frame interval (the XR session drives its own loop). */
  sampleFrame(dtMs: number): void {
    if (!(dtMs > 0)) return;
    const ms = Math.min(100, dtMs);
    this.frameMs = this.frameMs > 0 ? this.frameMs * 0.9 + ms * 0.1 : ms;
  }

  start(): void {
    if (this.running) return;
    this.running = true;
    this.last = performance.now();
    const loop = (now: number) => {
      if (!this.running) return;
      let dt = now - this.last;
      this.last = now;
      if (dt > 100) dt = 100;
      if (dt > 0) {
        this.frameDtMs = dt;
        if (!this.xrActive) this.sampleFrame(dt);
        try {
          this.onFrame?.(dt);
        } catch (e) {
          // A single bad frame must never kill the loop: without this, the
          // exception would skip the requestAnimationFrame below and the
          // renderer would freeze until the page was reloaded (a finished
          // match would then never hand over to its result screen).
          console.error('[render] frame failed:', e);
        }
        this.frames++;
        this.fpsT += dt / 1000;
        if (this.fpsT >= 0.5) {
          this.stats.fps = Math.round(this.frames / this.fpsT);
          this.frames = 0;
          this.fpsT = 0;
          this.onStats?.({ ...this.stats });
          if (this.debugOn) this.updateDebugOverlay();
        }
      }
      this.raf = requestAnimationFrame(loop);
    };
    this.raf = requestAnimationFrame(loop);
  }

  stop(): void {
    this.running = false;
    cancelAnimationFrame(this.raf);
  }

  dispose(): void {
    this.stop();
    this.unwatch?.();
    this.resizeObs?.disconnect();
    this.panelBorder?.dispose();
    this.panelBorder = null;
    this.setDebugOverlay(false);
  }
}
