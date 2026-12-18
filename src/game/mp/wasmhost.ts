// Browser-room host adapter backed by the shared C++ WASM simulation.
//
// The room manager's waiting room, WebRTC links and auth/voice/chat stay in
// TypeScript; the authoritative match itself is the same `ie::Game` +
// `MatchStream` used by Android, the dedicated server and offline Web. Every
// guest gets a PlayerView/outbox in the WASM bridge and receives the identical
// binary Scene/Snapshot/Events/Hud frames over its data channel.

import type { LocalWasmTransport } from '../wasm/sharedsim';
import type { GuestInfo, GuestSummary, GuestTransport, HostMatchSession } from './host';

interface AdapterGuest {
  id: number;
  pubkey: string;
  name: string;
  team: string;
}

export class WasmHostSession implements HostMatchSession {
  onGuests: ((list: GuestSummary[]) => void) | null = null;
  onGuestClosed: ((id: number) => void) | null = null;
  onPauseChanged: ((paused: boolean, names: string) => void) | null = null;

  private guests = new Map<number, AdapterGuest>();
  private transports = new Map<number, GuestTransport>();
  private suspended = new Set<number>();
  private now: () => number;

  constructor(private readonly transport: LocalWasmTransport, hostTeam = '') {
    this.now = () => (typeof performance !== 'undefined' ? performance.now() : Date.now());
    this.transport.afterTick = () => this.flushAll();
    if (hostTeam) this.transport.bridge.hostSetHostTeam(hostTeam);
  }

  get netPaused(): boolean {
    return this.suspended.size > 0;
  }

  get netPausedBy(): string {
    const names: string[] = [];
    for (const id of this.suspended) {
      const g = this.guests.get(id);
      if (g) names.push(g.name);
    }
    return names.join(', ');
  }

  get finished(): boolean {
    return this.transport.bridge.hostFinished();
  }

  get guestCount(): number {
    return this.guests.size;
  }

  suspendedGuests(): { id: number; name: string }[] {
    const out: { id: number; name: string }[] = [];
    for (const id of this.suspended) {
      const g = this.guests.get(id);
      if (g) out.push({ id, name: g.name });
    }
    return out;
  }

  guestList(): GuestSummary[] {
    return [...this.guests.values()].map((g) => ({ id: g.id, pubkey: g.pubkey, name: g.name }));
  }

  debugGuests(): Record<string, unknown>[] {
    return this.transport.bridge.hostDebugJson(this.now());
  }

  setHostTeam(team: string): void {
    this.transport.bridge.hostSetHostTeam(team);
  }

  setGuestTeam(pubkey: string, team: string): void {
    for (const g of this.guests.values()) {
      if (g.pubkey !== pubkey) continue;
      g.team = team;
      this.transport.bridge.hostSetGuestTeam(g.id, team);
    }
  }

  guestShip(): null {
    // Render-side host diagnostics only need positions/speeds (debugGuests).
    return null;
  }

  addGuest(info: GuestInfo): number {
    const team = info.team ?? '';
    const id = this.transport.bridge.hostAddGuest(info.pubkey, info.name, team);
    if (id <= 0) return 0;
    this.guests.set(id, { id, pubkey: info.pubkey, name: info.name, team });
    this.transports.set(id, info.transport);
    this.onGuests?.(this.guestList());
    return id;
  }

  private removeInternal(id: number, closeTransport: boolean, notifyPause: boolean): void {
    if (!this.guests.has(id) && !this.transports.has(id)) return;
    const wasSuspended = this.suspended.delete(id);
    const transport = this.transports.get(id);
    this.transports.delete(id);
    this.guests.delete(id);
    this.transport.bridge.hostRemoveGuest(id);
    if (closeTransport) {
      try { transport?.close(); } catch { /* already closed */ }
    }
    this.onGuests?.(this.guestList());
    if (notifyPause && wasSuspended) this.onPauseChanged?.(this.netPaused, this.netPausedBy);
  }

  removeGuest(id: number, closeTransport = true): void {
    this.removeInternal(id, closeTransport, true);
  }

  suspendGuest(id: number): void {
    const guest = this.guests.get(id);
    if (!guest) return;
    const dbg = this.transport.bridge.hostDebugJson(this.now()).find((g) => g.id === id);
    if (!dbg || dbg.joined !== true) {
      // Never joined: nothing to wait for, just remove it (HostSession parity).
      this.removeGuest(id, false);
      return;
    }
    this.transport.bridge.hostSuspendGuest(id);
    this.suspended.add(id);
    this.onGuests?.(this.guestList());
    this.onPauseChanged?.(true, this.netPausedBy);
  }

  dropGuest(id: number): void {
    if (!this.suspended.delete(id)) return;
    this.removeInternal(id, true, false);
    this.onPauseChanged?.(this.netPaused, this.netPausedBy);
  }

  reattachGuest(pubkey: string, transport: GuestTransport): number | null {
    for (const g of this.guests.values()) {
      if (g.pubkey !== pubkey || !this.suspended.has(g.id)) continue;
      this.suspended.delete(g.id);
      this.transports.set(g.id, transport);
      this.transport.bridge.hostReattachGuest(g.id);
      this.onGuests?.(this.guestList());
      this.onPauseChanged?.(this.netPaused, this.netPausedBy);
      return g.id;
    }
    return null;
  }

  async handleFrame(id: number, data: ArrayBuffer | Uint8Array): Promise<void> {
    if (!this.guests.has(id)) return;
    const bytes = data instanceof Uint8Array ? data : new Uint8Array(data);
    this.transport.bridge.hostGuestFrame(id, bytes, this.now());
    this.flushGuest(id);
  }

  private flushGuest(id: number): void {
    const transport = this.transports.get(id);
    if (!transport) return;
    for (;;) {
      const frame = this.transport.bridge.hostPollGuestFrame(id);
      if (!frame) break;
      try {
        transport.send(frame);
      } catch { /* link down */ }
    }
  }

  private flushAll(): void {
    for (const id of this.transports.keys()) this.flushGuest(id);
  }

  preTick(_dtMs: number): void {
    // Idle-input release and held nitro run in the WASM bridge before its tick.
  }

  postTick(_dtMs: number): void {
    this.flushAll();
  }

  dispose(): void {
    if (this.transport.afterTick) this.transport.afterTick = null;
    for (const id of [...this.guests.keys()]) this.transport.bridge.hostRemoveGuest(id);
    this.guests.clear();
    this.transports.clear();
    this.suspended.clear();
  }
}
