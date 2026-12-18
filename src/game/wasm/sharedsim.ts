// WebAssembly binding + local authoritative transport for the shared C++
// simulation/protocol core (`ie_core`). Web offline play now renders and
// drives the same `ie::Game` + `MatchStream` code as Android and the dedicated
// server; the binary frames travel through the exact same protocol.ts codec
// NetGame already uses for WebSocket/WebRTC games.
//
// The generated module (`ie_wasm.js`) embeds the wasm binary (SINGLE_FILE);
// `tools/wasm-build.mjs` writes it and stamps a source SHA-256 header that
// tests/wasm-parity.test.ts verifies against shared/engine sources.

import createIEWasm from './ie_wasm';
import type { IEWasmModule } from './ie_wasm';
import { fetchAssetJson } from '../assetfetch';
import { LEVEL_FILES, loadLevel } from '../levels';
import { GameMsg, TICK_MS } from '../protocol';
import type { GameTransport } from '../mp/transport';
import { resolveAimbot } from '../aimbot';

/** C++ proto.h numeric constants mirrored here for the transport. */
const MSG_JOIN = GameMsg.Join;

export interface SelectedSnapshot {
  pos: [number, number, number];
  vel: [number, number, number];
  rot: [number, number, number, number];
  teamTimeMs: number;
  pathRemaining: number;
  objects: number;
  finished: boolean;
  resultSet: boolean;
  resultWon: boolean;
}

export interface ProbeSnapshot {
  pos: [number, number, number];
  rot: [number, number, number, number];
}

/**
 * Thin typed wrapper around the Emscripten module. All char* arguments are
 * copied into wasm memory explicitly and freed after the call (ccall's string
 * marshalling is avoided so memory growth cannot invalidate hidden pointers).
 */
export class IEWasmBridge {
  private lenPtr: number;

  constructor(readonly mod: IEWasmModule) {
    this.lenPtr = mod._malloc(4);
  }

  private allocStr(s: string): number {
    const bytes = new TextEncoder().encode(s + '\0');
    const ptr = this.mod._malloc(bytes.length);
    this.mod.HEAPU8.set(bytes, ptr);
    return ptr;
  }

  private call(fn: string, ret: 'number' | 'string' | null, args: unknown[]): unknown {
    return this.mod.ccall(fn, ret, args.map(() => 'number'), args);
  }

  lastError(): string {
    try {
      return String(this.mod.ccall('ie_wasm_last_error', 'string', [], []) ?? '');
    } catch {
      return '';
    }
  }

  init(simJson: string, levelBundleJson: string): void {
    const simPtr = this.allocStr(simJson);
    const bundlePtr = this.allocStr(levelBundleJson);
    let ok: number;
    try {
      ok = this.call('ie_wasm_init', 'number', [simPtr, bundlePtr]) as number;
    } finally {
      this.mod._free(simPtr);
      this.mod._free(bundlePtr);
    }
    if (!ok) throw new Error('shared wasm init failed: ' + this.lastError());
  }

  setLevelOverride(levelKey: string, levelJson: string): void {
    const keyPtr = this.allocStr(levelKey);
    const jsonPtr = this.allocStr(levelJson);
    let ok: number;
    try {
      ok = this.call('ie_wasm_set_level_override', 'number', [keyPtr, jsonPtr]) as number;
    } finally {
      this.mod._free(keyPtr);
      this.mod._free(jsonPtr);
    }
    if (!ok) throw new Error('shared wasm level override failed: ' + this.lastError());
  }

  /** Presentation team colours (host colour prefs before guests join). */
  setTeamColor(teamName: string, r: number, g: number, b: number): void {
    const ptr = this.allocStr(teamName);
    try {
      this.call('ie_wasm_set_team_color', null, [ptr, r, g, b]);
    } finally {
      this.mod._free(ptr);
    }
  }

  // ---------------------------------------------------------- replay API
  gameCreate(
    levelKey: string, seed: number, countdownMs: number, distance: number,
    axisX: boolean, axisY: boolean, smartAi: boolean,
  ): boolean {
    const keyPtr = this.allocStr(levelKey);
    try {
      return !!(this.call('ie_wasm_game_create', 'number', [
        keyPtr, seed >>> 0, countdownMs, distance,
        axisX ? 1 : 0, axisY ? 1 : 0, smartAi ? 1 : 0,
      ]) as number);
    } finally {
      this.mod._free(keyPtr);
    }
  }

  setInput(
    stickX: number, stickY: number, throttle: number,
    fire: boolean, homing: boolean, nitro: boolean,
  ): void {
    this.call('ie_wasm_set_input', null, [
      stickX, stickY, throttle, fire ? 1 : 0, homing ? 1 : 0, nitro ? 1 : 0,
    ]);
  }

  step(dtMs: number): void {
    this.call('ie_wasm_step', null, [dtMs]);
  }

  selectedSnapshot(): SelectedSnapshot | null {
    const ptr = this.call('ie_wasm_selected_snapshot', 'number', []) as number;
    if (!ptr) return null;
    const i = ptr >> 2;
    const s = this.mod.HEAPF32.slice(i, i + 16);
    return {
      pos: [s[0], s[1], s[2]],
      vel: [s[3], s[4], s[5]],
      rot: [s[6], s[7], s[8], s[9]],
      teamTimeMs: s[10],
      pathRemaining: Math.round(s[11]),
      objects: Math.round(s[12]),
      finished: s[13] !== 0,
      resultSet: s[14] !== 0,
      resultWon: s[15] !== 0,
    };
  }

  probeSnapshot(name: string): ProbeSnapshot | null {
    const ptr = this.allocStr(name);
    let out: number;
    try {
      out = this.call('ie_wasm_probe_snapshot', 'number', [ptr]) as number;
    } finally {
      this.mod._free(ptr);
    }
    if (!out) return null;
    const i = out >> 2;
    const p = this.mod.HEAPF32.slice(i, i + 7);
    return { pos: [p[0], p[1], p[2]], rot: [p[3], p[4], p[5], p[6]] };
  }

  // --------------------------------------------------------- session API
  sessionReset(seed: number): void {
    this.call('ie_wasm_session_reset', null, [seed >>> 0]);
  }

  sessionConfigure(
    seed: number, countdownMs: number, aimbotEnabled: boolean,
    aimbotAngle: number, aimbotDistance: number, aimbotThreshold: number, aimbotAssist: number,
  ): void {
    this.call('ie_wasm_session_configure', null, [
      seed >>> 0, countdownMs, aimbotEnabled ? 1 : 0,
      aimbotAngle, aimbotDistance, aimbotThreshold, aimbotAssist,
    ]);
  }

  sessionConfigureTeam(team: string): void {
    const ptr = this.allocStr(team);
    try {
      this.call('ie_wasm_session_configure_team', null, [ptr]);
    } finally {
      this.mod._free(ptr);
    }
  }

  sessionJoined(): boolean {
    return !!(this.call('ie_wasm_session_joined', 'number', []) as number);
  }

  sessionMessage(frame: Uint8Array, nowMs: number): boolean {
    const bytes = frame instanceof Uint8Array ? frame : new Uint8Array(frame);
    const ptr = this.mod._malloc(bytes.length);
    this.mod.HEAPU8.set(bytes, ptr);
    try {
      return !!(this.call('ie_wasm_session_message', 'number', [ptr, bytes.length, nowMs]) as number);
    } finally {
      this.mod._free(ptr);
    }
  }

  sessionTick(nowMs: number): void {
    this.call('ie_wasm_session_tick', null, [nowMs]);
  }

  pollFrame(): Uint8Array | null {
    const ptr = this.call('ie_wasm_poll_frame', 'number', [this.lenPtr]) as number;
    if (!ptr) return null;
    const len = this.mod.HEAP32[this.lenPtr >> 2];
    if (!len) return null;
    return this.mod.HEAPU8.slice(ptr, ptr + len);
  }

  // --------------------------------------------------------- host (rooms)
  hostAddGuest(pubkey: string, name: string, team: string): number {
    const pPub = this.allocStr(pubkey);
    const pName = this.allocStr(name);
    const pTeam = this.allocStr(team);
    try {
      return this.call('ie_wasm_host_add_guest', 'number', [pPub, pName, pTeam]) as number;
    } finally {
      this.mod._free(pPub);
      this.mod._free(pName);
      this.mod._free(pTeam);
    }
  }

  hostRemoveGuest(id: number): void {
    this.call('ie_wasm_host_remove_guest', null, [id]);
  }

  hostSetGuestTeam(id: number, team: string): void {
    const ptr = this.allocStr(team);
    try {
      this.call('ie_wasm_host_set_guest_team', null, [id, ptr]);
    } finally {
      this.mod._free(ptr);
    }
  }

  hostSetHostTeam(team: string): void {
    const ptr = this.allocStr(team);
    try {
      this.call('ie_wasm_host_set_host_team', null, [ptr]);
    } finally {
      this.mod._free(ptr);
    }
  }

  hostSuspendGuest(id: number): void {
    this.call('ie_wasm_host_suspend_guest', null, [id]);
  }

  hostReattachGuest(id: number): void {
    this.call('ie_wasm_host_reattach_guest', null, [id]);
  }

  hostGuestCount(): number {
    return this.call('ie_wasm_host_guest_count', 'number', []) as number;
  }

  hostFinished(): boolean {
    return !!(this.call('ie_wasm_host_finished', 'number', []) as number);
  }

  hostGuestFrame(id: number, frame: Uint8Array, nowMs: number): boolean {
    const bytes = frame instanceof Uint8Array ? frame : new Uint8Array(frame);
    const ptr = this.mod._malloc(bytes.length);
    this.mod.HEAPU8.set(bytes, ptr);
    try {
      return !!(this.call('ie_wasm_host_guest_frame', 'number', [id, ptr, bytes.length, nowMs]) as number);
    } finally {
      this.mod._free(ptr);
    }
  }

  hostPollGuestFrame(id: number): Uint8Array | null {
    const ptr = this.call('ie_wasm_host_poll_guest_frame', 'number', [id, this.lenPtr]) as number;
    if (!ptr) return null;
    const len = this.mod.HEAP32[this.lenPtr >> 2];
    if (!len) return null;
    return this.mod.HEAPU8.slice(ptr, ptr + len);
  }

  hostDebugJson(nowMs: number): Record<string, unknown>[] {
    const raw = String(this.call('ie_wasm_host_debug_json', 'string', [nowMs]) ?? '[]');
    try {
      return JSON.parse(raw) as Record<string, unknown>[];
    } catch {
      return [];
    }
  }
}

async function newBridge(): Promise<IEWasmBridge> {
  return new IEWasmBridge(await createIEWasm());
}

/** Create an isolated module instance (used by the replay parity test). */
export async function createBridgeFromRaw(simJson: string, levelBundleJson: string): Promise<IEWasmBridge> {
  const bridge = await newBridge();
  bridge.init(simJson, levelBundleJson);
  return bridge;
}

let runtimePromise: Promise<IEWasmBridge> | null = null;

function assetUrl(path: string): string {
  return (import.meta.env.BASE_URL + path).replace(/([^:])\/\//g, '$1/');
}

async function loadRuntimeAssets(): Promise<{ simJson: string; levelBundleJson: string }> {
  const sim = await fetchAssetJson<unknown>(assetUrl('assets/models/SIM.json'));
  const keys = Object.keys(LEVEL_FILES);
  // Boot preload already resolved every level through loadLevel(), so this
  // normally hits its in-memory cache instead of re-fetching.
  const defs = await Promise.all(keys.map((k) => loadLevel(k)));
  const bundle: Record<string, string> = {};
  keys.forEach((k, i) => {
    bundle[LEVEL_FILES[k]] = JSON.stringify(defs[i]);
  });
  return { simJson: JSON.stringify(sim), levelBundleJson: JSON.stringify(bundle) };
}

/** Lazy singleton for the browser runtime: load assets once and initialize. */
export function getSharedSimBridge(): Promise<IEWasmBridge> {
  if (!runtimePromise) {
    runtimePromise = (async () => {
      const { simJson, levelBundleJson } = await loadRuntimeAssets();
      const bridge = await newBridge();
      bridge.init(simJson, levelBundleJson);
      return bridge;
    })();
    runtimePromise.catch(() => { runtimePromise = null; });
  }
  return runtimePromise;
}

/** Test hook: drop the browser singleton (does not touch another bridge). */
export function resetSharedSimRuntime(): void {
  runtimePromise = null;
}

export interface LocalSimOptions {
  levelKey: string;
  /** Effective level JSON (briefing roster applied); replaces LevelTable entry. */
  levelJson?: string;
  seed?: number;
  countdownMs?: number;
  /** Player option aimbot preset id (resolved to the shared HILocal tuning). */
  aimbot?: string;
  /** Hosted room: team chosen for the local host ship before the first Scene. */
  hostTeam?: string;
}

/** GameTransport backed by an in-process WASM authoritative session. */
export class LocalWasmTransport implements GameTransport {
  open = true;
  onopen: (() => void) | null = null;
  onmessage: ((data: ArrayBuffer | Uint8Array) => void) | null = null;
  onclose: (() => void) | null = null;

  private accumulator = 0;
  private closed = false;
  private started = false;
  private leaving = false;
  private now: () => number;
  /** Hosted room hook: flush guest outboxes after each authoritative tick. */
  afterTick: (() => void) | null = null;

  constructor(
    readonly bridge: IEWasmBridge,
    private readonly options: LocalSimOptions,
    now?: () => number,
  ) {
    this.now = now ?? (() => (typeof performance !== 'undefined' ? performance.now() : Date.now()));
    const aim = resolveAimbot(options.aimbot);
    bridge.sessionReset(options.seed ?? 123456789);
    bridge.sessionConfigure(
      options.seed ?? 123456789,
      options.countdownMs ?? 5000,
      true,
      aim.aimbotAngle,
      aim.aimbotDistance,
      aim.aimbotThreshold,
      aim.assist,
    );
    bridge.sessionConfigureTeam(options.hostTeam ?? '');
    if (options.levelJson) bridge.setLevelOverride(options.levelKey, options.levelJson);
  }

  send(frame: Uint8Array): void {
    if (!this.open || this.closed) return;
    const type = frame.length >= 4 ? (frame[2] | (frame[3] << 8)) : 0;
    if (type === MSG_JOIN && this.started) return;
    if (type === MSG_JOIN) this.started = true;
    if (type === GameMsg.Leave) this.leaving = true;
    const ok = this.bridge.sessionMessage(frame, this.now());
    if (!ok) {
      // The bridge queues an Error frame on protocol/join failures; flush it.
      this.flush();
      return;
    }
    if (type === MSG_JOIN) {
      // Produce tick-0 Scene + Snapshot + Events + Hud immediately so
      // NetGame.open() can resolve without waiting for the first frame pump.
      this.bridge.sessionTick(this.now());
      this.afterTick?.();
    }
    this.flush();
  }

  /** Called by NetGame.update: advance the authoritative 30 Hz sim. */
  pump(dtMs: number): void {
    if (!this.open || this.closed || !this.started) return;
    if (!Number.isFinite(dtMs) || dtMs <= 0) return;
    this.accumulator += Math.min(dtMs, 250);
    let guard = 0;
    while (this.accumulator >= TICK_MS && guard < 8) {
      this.accumulator -= TICK_MS;
      this.bridge.sessionTick(this.now());
      this.afterTick?.();
      guard++;
    }
    if (guard >= 8) this.accumulator = 0;
    this.flush();
  }

  private flush(): void {
    for (;;) {
      const frame = this.bridge.pollFrame();
      if (!frame) break;
      try {
        this.onmessage?.(frame);
      } catch (e) {
        console.warn('[wasm] frame handler failed:', e);
      }
    }
  }

  close(): void {
    if (this.closed) return;
    this.closed = true;
    this.open = false;
    if (!this.leaving && this.started) {
      // NetGame.dispose sends Leave before close; a direct close still resets
      // the singleton session so no stale game survives.
      this.bridge.sessionReset(this.options.seed ?? 123456789);
    }
    queueMicrotask(() => this.onclose?.());
  }
}

/** Create the local authoritative WASM transport (loads/initialises once). */
export async function createLocalWasmTransport(opts: LocalSimOptions): Promise<LocalWasmTransport> {
  const bridge = await getSharedSimBridge();
  return new LocalWasmTransport(bridge, opts);
}
