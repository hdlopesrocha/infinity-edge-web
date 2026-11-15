// Waiting-room menu, painted into the WebGL frame (like the lobby): the host
// opens it by creating a room, guests land here after joining, and the match
// starts only when the host presses PLAY. It carries the roster with per-player
// team pickers, a chat (text over the data channels) and a microphone toggle
// (voice PCM over the same channels — the capture lives in the room view).

import { nextUiVersion } from '../../engine/overlay';
import type { ScreenUi } from '../../engine/overlay';
import type { RoomSnapshot } from './manager';
import { FS_REGION, toggleFullscreen } from '../ui/fullscreen';
import { VR_REGION, clickVrToggle } from '../ui/vrchrome';
import type { Rgb } from '../colors';
import { teamColor } from '../colors';
import { DEFAULT_TEAM } from './host';
import { satsLabel } from '../wallet';
import { store } from '../store';
import { cssColor, accentMoved, currentPlayerAccent, readableAccent } from '../ui/theme';
import { optionListHeight, paintOptionList, paintRosterRow, paintTeamFilter, teamOptions } from '../ui/rosterui';
import type { RosterEntry, RosterOption } from '../ui/rosterui';
import { BOT_AIS } from '../ai';
import {
  UI_FONT as FONT, CONTENT_CX, CONTENT_W, PANEL_W, PANEL_Y, PANEL_H, leftPanelX,
  paintActionColumn, paintContentShell, paintNavbar, contentFocusRect,
} from '../ui/layout';

const DW = 1280;
const DH = 720;

interface Region {
  id: string;
  x: number;
  y: number;
  w: number;
  h: number;
}

export interface RoomHooks {
  /** Host: start the match. */
  play(): void;
  /** Leave the room (host: closes it). */
  back(): void;
  /** Pick a team for a player (host: anyone; guest: itself). */
  setTeam(index: number, team: string): void;
  /** Host: cycle a bot's team. */
  setBotTeam(index: number, team: string): void;
  /** Host: change a bot's AI brain. */
  setBotAi(index: number, ai: string): void;
  /** Host: remove a bot from the match. */
  removeBot(index: number): void;
  /** Host: add another bot to the match. */
  addBot(): void;
  /** Host: remove a guest from the room. */
  kickPlayer(index: number): void;
  /** Host: cycle the escrowed bet (0 / 50 / 100 / 200). */
  cycleBet(): void;
  /** Guest: accept / withdraw from the host's bet. */
  toggleBetAccept(): void;
  sendChat(text: string): void;
  toggleMic(): void;
  micOn(): boolean;
  /** 0..1 input level for the mic meter. */
  micLevel(): number;
}

export class RoomUi implements ScreenUi {
  version = nextUiVersion();
  private snap: RoomSnapshot | null = null;
  private hooks: RoomHooks;
  private logical = { w: DW, h: DH };
  private regions: Region[] = [];
  private hover: string | null = null;
  private pressed: string | null = null;
  /** Open roster dropdown: a player's team, or a bot's team/AI. */
  private openPick: { kind: 'player-team' | 'bot-team' | 'bot-ai'; index: number } | null = null;
  /** Team filter for the players/bots list (null = show everyone). */
  private teamFilter: string | null = 'team1';
  /** Scroll offset of the players/bots list, in design pixels. */
  private rosterScroll = 0;
  private rosterMaxScroll = 0;
  private rosterBox = { x: 0, y: 0, w: 0, h: 0 };
  private focusChat = false;
  private chatText = '';
  private chatScroll = 0;
  private chatBox = { x: 0, y: 0, w: 0, h: 0 };
  private accent: Rgb = currentPlayerAccent();
  private accentText: Rgb = readableAccent(this.accent);
  private paintedAccent: Rgb | null = null;
  private lastAccentCheck = 0;

  constructor(hooks: RoomHooks) {
    this.hooks = hooks;
  }

  setSnapshot(snap: RoomSnapshot | null): void {
    this.snap = snap;
    this.bump();
  }

  setCaret(on: boolean): void {
    if (this.caretOn !== on) {
      this.caretOn = on;
      this.bump();
    }
  }

  private caretOn = true;

  bump(): void {
    this.version = nextUiVersion();
  }

  /** Follow a live party-mode accent without repainting a static room. */
  syncAccent(now: number): void {
    if (now - this.lastAccentCheck < 120) return;
    this.lastAccentCheck = now;
    const painted = this.paintedAccent;
    if (painted && !accentMoved(currentPlayerAccent(), painted)) return;
    this.bump();
  }

  /** Full menu plane kept sharp by the renderer's focus veil. */
  focusRect(w: number, h: number): { x: number; y: number; w: number; h: number } {
    return contentFocusRect(w, h);
  }

  // -------------------------------------------------------------- painting
  paint(ctx: CanvasRenderingContext2D, w: number, h: number): void {
    const snap = this.snap;
    this.logical = { w, h };
    this.accent = currentPlayerAccent();
    this.accentText = readableAccent(this.accent);
    this.paintedAccent = [this.accent[0], this.accent[1], this.accent[2]];
    const s = Math.min(w / DW, h / DH);
    const ox = (w - DW * s) / 2;
    const oy = (h - DH * s) / 2;
    const X = (x: number): number => ox + x * s;
    const Y = (y: number): number => oy + y * s;
    const U = (u: number): number => u * s;
    this.regions = [];
    ctx.clearRect(0, 0, w, h);
    ctx.textBaseline = 'middle';
    ctx.textAlign = 'left';
    ctx.fillStyle = 'rgba(4, 8, 14, 0.48)';
    ctx.fillRect(0, 0, w, h);
    if (!snap) return;

    // Same dim, one content rectangle and shared navbar as the menus,
    // settings and lobby. The room's title is the last crumb.
    paintContentShell(ctx, s, X, Y, U);
    this.regions.push(...paintNavbar(ctx, s, X, Y, U, [
      { label: 'MULTIPLAYER', current: false },
      { label: (snap.title || snap.level) + (snap.protected ? ' · LOCKED' : ''), current: true },
    ], this.hover, this.accent, CONTENT_W, satsLabel(store.sats)));

    this.paintPlayers(ctx, snap, s, X, Y, U);
    this.paintBet(ctx, snap, s, X, Y, U);
    this.paintChat(ctx, snap, s, X, Y, U);

    // Status line, bottom centre.
    const needsAccept = snap.betAmount > 0
      && snap.players.some((p) => !p.host && !p.betAccepted);
    ctx.textAlign = 'center';
    ctx.font = `${U(14)}px ${FONT}`;
    ctx.fillStyle = snap.phase === 'playing' ? '#ffd479' : 'rgba(255,255,255,0.8)';
    ctx.shadowColor = 'rgba(0,0,0,0.9)';
    ctx.shadowBlur = U(5);
    const status = snap.phase === 'playing'
      ? 'match starting…'
      : needsAccept
        ? 'waiting for every pilot to accept the bet…'
        : snap.isHost
          ? 'waiting for players — PLAY starts the match for everyone'
          : 'waiting for the host to start the match…';
    const statusW = ctx.measureText(status).width;
    ctx.fillStyle = 'rgba(3, 7, 12, 0.55)';
    ctx.fillRect(X(CONTENT_CX) - statusW / 2 - U(10), Y(DH - 38), statusW + U(20), U(20));
    ctx.fillStyle = snap.phase === 'playing' ? '#ffd479' : 'rgba(255,255,255,0.9)';
    ctx.fillText(status, X(CONTENT_CX), Y(DH - 26));
    ctx.shadowBlur = 0;
    ctx.textAlign = 'left';

    // Right action column (1/8 of the width): host PLAY + leave/close.
    this.regions.push(...paintActionColumn(ctx, s, X, Y, U, {
      primary: snap.isHost
        ? {
            id: 'play',
            label: snap.phase === 'playing' ? 'STARTING…' : 'PLAY',
            disabled: snap.phase === 'playing' || needsAccept,
          }
        : undefined,
      // Back keeps a hosted room alive (the lobby's DELETE closes it); only a
      // guest's leave is destructive.
      back: { id: 'back', label: snap.isHost ? 'BACK TO LOBBY' : 'LEAVE ROOM', danger: !snap.isHost },
      hover: this.hover,
      accent: this.accent,
    }));

    if (this.openPick !== null) this.paintPickDropdown(ctx, snap, s, X, Y, U);
  }

  private paintPlayers(
    ctx: CanvasRenderingContext2D, snap: RoomSnapshot, s: number,
    X: (x: number) => number, Y: (y: number) => number, U: (u: number) => number,
  ): void {
    const x0 = leftPanelX(0), y0 = PANEL_Y, w = PANEL_W, h = PANEL_H;
    const isHost = snap.isHost;
    ctx.fillStyle = '#ffffff';
    ctx.font = `700 ${U(19)}px ${FONT}`;
    ctx.fillText('PLAYERS', X(x0 + 20), Y(y0 + 26));
    if (isHost) {
      // Always reachable, even when the roster itself has to scroll.
      this.button(ctx, X(x0 + w - 148), Y(y0 + 12), U(128), U(26), '+ ADD BOT', 'bot:add',
        this.hover === 'bot:add', U(12));
    }

    // The shared roster component: the same team filter and rows the briefing
    // uses, fed from the room snapshot. The host manages the level's bots here
    // (AI, team, add/remove) and may kick a guest; everyone else sees the same
    // rows read-only (their own team picker stays live).
    const options = teamOptions(snap.teams);
    const aiOptions = BOT_AIS.map((a) => ({ value: a.id, label: a.label }));
    const bots = snap.bots ?? [];
    const all: {
      entry: RosterEntry;
      teamRgb: Rgb;
      ids: { team?: string; ai?: string; remove?: string };
      highlight?: boolean;
    }[] = [];

    snap.players.forEach((player, i) => {
      const team = player.team || DEFAULT_TEAM;
      const me = i === snap.meIndex;
      all.push({
        entry: {
          id: player.pubkey || 'player:' + i,
          name: player.name,
          team,
          teamOptions: options,
          badges: [...(player.host ? ['HOST'] : []), ...(player.mic ? ['MIC'] : [])],
          removable: isHost && !player.host,
        },
        teamRgb: teamColor(team, store.options),
        ids: {
          team: isHost || me ? 'team:' + i : undefined,
          remove: isHost && !player.host ? 'kick:' + i : undefined,
        },
        highlight: me,
      });
    });
    bots.forEach((bot, i) => {
      const team = bot.team || DEFAULT_TEAM;
      all.push({
        entry: {
          id: 'bot:' + bot.name,
          name: bot.name,
          team,
          teamOptions: options,
          ai: bot.ai,
          aiOptions,
          removable: isHost,
        },
        teamRgb: teamColor(team, store.options),
        ids: {
          ai: isHost ? 'botai:' + i : undefined,
          team: isHost ? 'botteam:' + i : undefined,
          remove: isHost ? 'botremove:' + i : undefined,
        },
      });
    });

    const teamsPresent = [...new Set(all.map((r) => r.entry.team || DEFAULT_TEAM))].sort();
    if (this.teamFilter !== null && !teamsPresent.includes(this.teamFilter)) this.teamFilter = null;
    this.regions.push(...paintTeamFilter({
      ctx, x: X(x0 + 20), y: Y(y0 + 42), scale: s, hover: this.hover,
      accent: this.accent, font: FONT, teams: teamsPresent, active: this.teamFilter,
      idPrefix: 'filter:', colorOf: (t) => teamColor(t, store.options),
    }));

    const rowH = 44;
    const viewTop = y0 + 76;
    const viewBottom = y0 + h - 100;
    const visible = all.filter((r) => this.teamFilter === null || (r.entry.team || DEFAULT_TEAM) === this.teamFilter);
    const emptySlots = this.teamFilter === null
      ? Math.max(0, Math.min(6, snap.maxPlayers - snap.players.length))
      : 0;
    this.rosterMaxScroll = Math.max(0, visible.length * rowH + emptySlots * rowH - (viewBottom - viewTop));
    this.rosterScroll = Math.max(0, Math.min(this.rosterScroll, this.rosterMaxScroll));
    this.rosterBox = { x: X(x0 + 12), y: Y(viewTop), w: U(w - 24), h: U(viewBottom - viewTop) };

    ctx.save();
    ctx.beginPath();
    ctx.rect(this.rosterBox.x, this.rosterBox.y, this.rosterBox.w, this.rosterBox.h);
    ctx.clip();
    const regionStart = this.regions.length;
    let y = viewTop - this.rosterScroll;
    for (const row of visible) {
      this.regions.push(...paintRosterRow({
        ctx, x: X(x0 + 22), y: Y(y - 4), w: U(w - 44), h: U(rowH - 6), scale: s,
        entry: row.entry,
        hover: this.hover,
        accent: this.accent, accentText: this.accentText, font: FONT, fontPx: U(15),
        teamRgb: row.teamRgb,
        ids: row.ids,
        teamPrefix: '', chipW: 150, highlight: row.highlight,
      }));
      y += rowH;
    }
    // Fill the empty slots so the room size is visible (only when unfiltered).
    for (let i = 0; i < emptySlots; i++) {
      ctx.font = `${U(13)}px ${FONT}`;
      ctx.fillStyle = 'rgba(255,255,255,0.22)';
      ctx.fillText('waiting for a pilot…', X(x0 + 22), Y(y + 6));
      y += rowH;
    }
    ctx.restore();
    this.clampRegions(regionStart, this.rosterBox.y, this.rosterBox.y + this.rosterBox.h);

    if (this.rosterMaxScroll > 0) {
      const sx = X(x0 + w - 16);
      const sy = Y(viewTop);
      const sh = U(viewBottom - viewTop);
      ctx.fillStyle = 'rgba(255,255,255,0.12)';
      ctx.fillRect(sx, sy, Math.max(1, U(3)), sh);
      const knobH = Math.max(U(24), sh * ((viewBottom - viewTop) / (viewBottom - viewTop + this.rosterMaxScroll)));
      const knobY = sy + (sh - knobH) * (this.rosterScroll / this.rosterMaxScroll);
      ctx.fillStyle = 'rgba(255,255,255,0.35)';
      ctx.fillRect(sx, knobY, Math.max(1, U(3)), knobH);
    }

    ctx.font = `${U(12)}px ${FONT}`;
    ctx.fillStyle = 'rgba(255,255,255,0.45)';
    ctx.fillText(snap.isHost
      ? 'AI/team pickers + × manage the roster; scroll for more'
      : 'your team can be changed on your own row', X(x0 + 20), Y(y0 + h - 20));
  }

  /** Keep row hit regions inside the scrolled roster viewport. */
  private clampRegions(from: number, top: number, bottom: number): void {
    const kept: Region[] = [];
    for (let i = 0; i < this.regions.length; i++) {
      const r = this.regions[i];
      if (i < from) {
        kept.push(r);
        continue;
      }
      const y = Math.max(r.y, top);
      const b = Math.min(r.y + r.h, bottom);
      if (b - y >= 2) kept.push({ ...r, y, h: b - y });
    }
    this.regions = kept;
  }

  /** Escrowed-bet control (host sets it; guests accept it). */
  private paintBet(
    ctx: CanvasRenderingContext2D, snap: RoomSnapshot, s: number,
    X: (x: number) => number, Y: (y: number) => number, U: (u: number) => number,
  ): void {
    const x0 = leftPanelX(0), y0 = PANEL_Y, w = PANEL_W, h = PANEL_H;
    const by = y0 + h - 80;
    if (snap.isHost) {
      const label = snap.betAmount > 0 ? `BET · ${snap.betAmount}` : 'BET · OFF';
      this.button(ctx, X(x0 + 20), Y(by), U(w - 40), U(30), label, 'bet',
        this.hover === 'bet', U(14), snap.betAmount > 0);
    } else {
      const armed = snap.betAmount > 0;
      const label = !armed ? 'NO BET' : snap.betAccepted ? 'BET ACCEPTED' : 'ACCEPT BET';
      this.button(ctx, X(x0 + 20), Y(by), U(w - 40), U(30), label, 'bet-accept',
        this.hover === 'bet-accept', U(14), snap.betAccepted, !armed);
    }
    ctx.font = `${U(12)}px ${FONT}`;
    if (snap.betError) {
      ctx.fillStyle = '#ff8a76';
      ctx.fillText(snap.betError, X(x0 + 20), Y(by - 16));
    } else {
      ctx.fillStyle = 'rgba(255,255,255,0.42)';
      const hint = snap.isHost
        ? 'escrowed bet: cycles 0 / 50 / 100 / 200'
        : snap.betAmount > 0 ? 'accept to join the stakes' : 'the host may set a bet';
      ctx.fillText(hint, X(x0 + 20), Y(by - 14));
    }
  }

  private paintChat(
    ctx: CanvasRenderingContext2D, snap: RoomSnapshot, s: number,
    X: (x: number) => number, Y: (y: number) => number, U: (u: number) => number,
  ): void {
    const x0 = leftPanelX(1), y0 = PANEL_Y, w = PANEL_W, h = PANEL_H;
    ctx.fillStyle = '#ffffff';
    ctx.font = `700 ${U(19)}px ${FONT}`;
    ctx.fillText('CHAT', X(x0 + 20), Y(y0 + 26));

    const inputH = 34;
    const logY = y0 + 46;
    const logH = h - 46 - inputH - 60;
    this.chatBox = { x: X(x0 + 12), y: Y(logY), w: U(w - 24), h: U(logH) };

    // Wrap every line, then show the tail that fits (auto-scroll to the end).
    const maxW = U(w - 48);
    ctx.font = `${U(13)}px ${FONT}`;
    const lines: { text: string; color: string; font: string }[] = [];
    for (const entry of snap.chat) {
      const font = entry.system ? `italic ${U(12)}px ${FONT}` : `${U(13)}px ${FONT}`;
      ctx.font = font;
      const prefix = entry.system ? '' : `${entry.from}: `;
      const words = (prefix + entry.text).split(' ');
      let line = '';
      for (const word of words) {
        const next = line ? line + ' ' + word : word;
        if (ctx.measureText(next).width > maxW && line) {
          lines.push({ text: line, color: entry.system ? 'rgba(255,255,255,0.45)' : '#ffffff', font });
          line = word;
        } else {
          line = next;
        }
      }
      lines.push({ text: line, color: entry.system ? 'rgba(255,255,255,0.45)' : '#ffffff', font });
    }
    const lineH = 18;
    const fits = Math.max(1, Math.floor((logH - 12) / lineH));
    const total = lines.length;
    const maxScroll = Math.max(0, total - fits);
    this.chatScroll = Math.min(this.chatScroll, maxScroll);
    const start = Math.max(0, total - fits - this.chatScroll);
    ctx.save();
    ctx.beginPath();
    ctx.rect(this.chatBox.x, this.chatBox.y, this.chatBox.w, this.chatBox.h);
    ctx.clip();
    for (let i = start; i < Math.min(total, start + fits); i++) {
      ctx.font = lines[i].font;
      ctx.fillStyle = lines[i].color;
      ctx.fillText(lines[i].text, X(x0 + 20), Y(logY + 10 + (i - start) * lineH));
    }
    ctx.restore();
    if (maxScroll > 0) {
      ctx.fillStyle = 'rgba(255,255,255,0.14)';
      ctx.fillRect(this.chatBox.x + this.chatBox.w - U(4), this.chatBox.y, U(4), U(logH));
      const knobH = Math.max(U(24), U(logH) * (fits / total));
      const knobY = this.chatBox.y + (U(logH) - knobH) * (1 - this.chatScroll / maxScroll);
      ctx.fillStyle = 'rgba(255,255,255,0.35)';
      ctx.fillRect(this.chatBox.x + this.chatBox.w - U(4), knobY, U(4), knobH);
    }

    // Input row.
    const iy = y0 + h - 82;
    const sendW = 90;
    const bw = w - 44 - sendW - 10;
    const bx = X(x0 + 22);
    ctx.fillStyle = 'rgba(0,0,0,0.45)';
    ctx.fillRect(bx, Y(iy), U(bw), U(inputH));
    ctx.strokeStyle = this.focusChat ? cssColor(this.accent, 0.85) : 'rgba(255,255,255,0.25)';
    ctx.lineWidth = Math.max(1, s);
    ctx.strokeRect(bx, Y(iy), U(bw), U(inputH));
    ctx.font = `${U(14)}px ${FONT}`;
    ctx.fillStyle = this.chatText ? cssColor(this.accentText) : 'rgba(255,255,255,0.4)';
    const shown = this.chatText || 'type a message…';
    ctx.fillText(shown, bx + U(8), Y(iy + inputH / 2));
    if (this.focusChat && this.caretOn) {
      ctx.fillStyle = cssColor(this.accentText);
      const tw = ctx.measureText(shown).width;
      ctx.fillRect(bx + U(8) + (this.chatText ? tw : 0) + U(2), Y(iy + inputH / 2 - 8), Math.max(1, s), U(16));
    }
    this.regions.push({ id: 'chat', x: bx, y: Y(iy), w: U(bw), h: U(inputH) });
    this.button(ctx, X(x0 + 22 + bw + 10), Y(iy), U(sendW), U(inputH), 'SEND', 'send',
      this.hover === 'send', U(14));

    // Microphone toggle + meter.
    const micY = y0 + h - 40;
    const micOn = this.snap?.micOn ?? this.hooks.micOn();
    this.button(ctx, X(x0 + 22), Y(micY - 14), U(200), U(28),
      micOn ? 'MIC ON' : 'MIC OFF', 'mic', this.hover === 'mic', U(14), micOn);
    const level = Math.max(0, Math.min(1, this.hooks.micLevel()));
    const meterX = x0 + 234;
    const meterW = w - 44 - 212;
    ctx.fillStyle = 'rgba(255,255,255,0.14)';
    ctx.fillRect(X(meterX), Y(micY - 8), U(meterW), U(6));
    let bars = 0;
    if (micOn) {
      const rnd = (i: number): number => Math.abs(Math.sin(i * 12.9898 + level * 78.233));
      bars = Math.min(meterW, level * meterW * (0.6 + rnd(Math.floor(level * 100)) * 0.8));
    }
    ctx.fillStyle = level > 0.65 ? '#ff8a76' : cssColor(this.accent);
    ctx.fillRect(X(meterX), Y(micY - 8), U(bars), U(6));
    ctx.font = `${U(11)}px ${FONT}`;
    ctx.fillStyle = 'rgba(255,255,255,0.45)';
    ctx.fillText(micOn ? 'voice is live (WebRTC)' : 'tap to talk', X(meterX), Y(micY + 12));
  }

  /** Roster dropdown (host, or your own row): floats over everything. */
  private paintPickDropdown(
    ctx: CanvasRenderingContext2D, snap: RoomSnapshot, s: number,
    X: (x: number) => number, Y: (y: number) => number, U: (u: number) => number,
  ): void {
    const pick = this.openPick!;
    let anchorId: string;
    let prefix: string;
    let options: RosterOption[];
    let value: string;
    if (pick.kind === 'player-team') {
      anchorId = 'team:' + pick.index;
      prefix = 'team';
      options = [{ value: 'auto', label: 'auto' }, ...teamOptions(snap.teams)];
      value = snap.players[pick.index]?.team || 'auto';
    } else if (pick.kind === 'bot-team') {
      anchorId = 'botteam:' + pick.index;
      prefix = 'botteam';
      // Bots never use the players' `auto`: the roster always names a team.
      options = teamOptions(snap.teams);
      value = snap.bots[pick.index]?.team ?? '';
    } else {
      anchorId = 'botai:' + pick.index;
      prefix = 'botai';
      options = BOT_AIS.map((a) => ({ value: a.id, label: a.label }));
      value = snap.bots[pick.index]?.ai ?? '';
    }
    const anchor = this.regions.find((r) => r.id === anchorId);
    if (!anchor) {
      this.openPick = null;
      return;
    }
    const rowH = Math.max(U(26), anchor.h);
    const pad = U(4);
    const height = optionListHeight(options.length, rowH, pad);
    let y = anchor.y + anchor.h + U(4);
    if (y + height > this.logical.h) y = Math.max(0, anchor.y - height - U(4));
    const rects = paintOptionList({
      ctx, x: anchor.x, y, w: anchor.w, h: height, options, value,
      hoverPrefix: `opt:${prefix}:${pick.index}:`, hover: this.hover,
      rowH, padding: pad, fontPx: U(13), font: FONT,
      accent: this.accent, accentText: this.accentText, lineWidth: U(1),
    });
    rects.forEach((r) => {
      this.regions.push({ id: `opt:${prefix}:${pick.index}:${r.value}`, x: r.x, y: r.y, w: r.w, h: r.h });
    });
  }


  private button(
    ctx: CanvasRenderingContext2D, x: number, y: number, w: number, h: number,
    label: string, id: string, hovered: boolean, size: number, emphasis = false,
    disabled = false, open = false,
  ): void {
    ctx.fillStyle = disabled
      ? 'rgba(10,14,22,0.45)'
      : emphasis
        ? cssColor(this.accent, 0.2)
        : open
          ? cssColor(this.accent, 0.16)
          : hovered ? cssColor(this.accent, 0.16) : 'rgba(10,14,22,0.72)';
    ctx.fillRect(x, y, w, h);
    ctx.strokeStyle = emphasis ? cssColor(this.accent, 0.8) : open ? cssColor(this.accent, 0.6)
      : cssColor(this.accent, 0.24);
    ctx.lineWidth = Math.max(1, size / 16);
    ctx.strokeRect(x, y, w, h);
    ctx.font = `700 ${Math.round(size)}px ${FONT}`;
    ctx.textAlign = 'center';
    ctx.fillStyle = disabled ? 'rgba(255,255,255,0.3)' : cssColor(this.accentText);
    ctx.fillText(label, x + w / 2, y + h / 2 + 1);
    ctx.textAlign = 'left';
    // Disabled controls keep their look but are not clickable.
    if (!disabled) this.regions.push({ id, x, y, w, h });
  }

  // ---------------------------------------------------------------- input
  pointer(kind: 'move' | 'down' | 'up', x: number, y: number, cssW: number, cssH: number): boolean {
    const lx = x * (this.logical.w / Math.max(1, cssW));
    const ly = y * (this.logical.h / Math.max(1, cssH));
    const hit = this.hit(lx, ly);
    const id = hit?.id ?? null;
    if (kind === 'move') {
      if (id !== this.hover) {
        this.hover = id;
        this.bump();
      }
      return !!id;
    }
    if (kind === 'down') {
      this.pressed = id;
      if (!id) {
        // Clicking outside the input blurs it (and closes an open dropdown).
        if (this.focusChat || this.openPick !== null) {
          this.focusChat = false;
          this.openPick = null;
          this.bump();
        }
        return false;
      }
      this.bump();
      return true;
    }
    const pressed = this.pressed;
    this.pressed = null;
    if (!id || id !== pressed) return !!id;
    if (id === FS_REGION) {
      void toggleFullscreen().then(() => this.bump());
      return true;
    }
    if (id === VR_REGION) {
      void clickVrToggle().then(() => this.bump());
      return true;
    }
    if (id === 'back' || id === 'crumb:0') {
      this.hooks.back();
      return true;
    }
    if (id === 'play') {
      this.hooks.play();
      return true;
    }
    if (id === 'send') {
      if (this.chatText.trim()) {
        this.hooks.sendChat(this.chatText);
        this.chatText = '';
        this.chatScroll = 0;
      }
      this.bump();
      return true;
    }
    if (id === 'mic') {
      this.hooks.toggleMic();
      return true;
    }
    if (id === 'bet') {
      this.hooks.cycleBet();
      return true;
    }
    if (id === 'bet-accept') {
      this.hooks.toggleBetAccept();
      return true;
    }
    if (id === 'chat') {
      this.focusChat = true;
      this.bump();
      return true;
    }
    if (id.startsWith('filter:')) {
      const team = id.slice('filter:'.length);
      this.teamFilter = team === 'all' ? null : team;
      this.rosterScroll = 0;
      this.bump();
      return true;
    }
    if (id === 'bot:add') {
      if (!this.snap?.isHost) return true;
      // Show the new bot even if a team filter was hiding its team.
      this.teamFilter = null;
      this.rosterScroll = Number.MAX_SAFE_INTEGER;
      this.hooks.addBot();
      return true;
    }
    if (id.startsWith('botremove:')) {
      if (!this.snap?.isHost) return true;
      const index = Number(id.slice('botremove:'.length));
      this.openPick = null;
      this.hooks.removeBot(index);
      return true;
    }
    if (id.startsWith('kick:')) {
      if (!this.snap?.isHost) return true;
      const index = Number(id.slice('kick:'.length));
      this.openPick = null;
      this.hooks.kickPlayer(index);
      return true;
    }
    if (id.startsWith('botai:') || id.startsWith('botteam:')) {
      if (!this.snap?.isHost) return true;
      const kind = id.startsWith('botai:') ? 'bot-ai' : 'bot-team';
      const index = Number(id.slice(id.indexOf(':') + 1));
      if (!Number.isInteger(index)) return true;
      const same = this.openPick?.kind === kind && this.openPick.index === index;
      this.openPick = same ? null : { kind, index };
      this.bump();
      return true;
    }
    if (id.startsWith('team:')) {
      const index = Number(id.slice(5));
      // Only the host (any row) and the guest itself may pick a team.
      if (!this.snap?.isHost && index !== this.snap?.meIndex) return true;
      if (!Number.isInteger(index)) return true;
      const same = this.openPick?.kind === 'player-team' && this.openPick.index === index;
      this.openPick = same ? null : { kind: 'player-team', index };
      this.bump();
      return true;
    }
    if (id.startsWith('opt:')) {
      const rest = id.slice('opt:'.length);
      const first = rest.indexOf(':');
      const field = rest.slice(0, first);
      const rest2 = rest.slice(first + 1);
      const second = rest2.indexOf(':');
      const index = Number(rest2.slice(0, second));
      const value = rest2.slice(second + 1);
      if (!Number.isInteger(index)) return true;
      this.openPick = null;
      if (field === 'team') this.hooks.setTeam(index, value === 'auto' ? '' : value);
      else if (field === 'botteam') this.hooks.setBotTeam(index, value === 'auto' ? '' : value);
      else if (field === 'botai') this.hooks.setBotAi(index, value);
      this.bump();
      return true;
    }
    return true;
  }

  /** Stable clickable-region id for VR dwell target changes. */
  gazeTarget(x: number, y: number, cssW: number, cssH: number): string | null {
    const lx = x * (this.logical.w / Math.max(1, cssW));
    const ly = y * (this.logical.h / Math.max(1, cssH));
    return this.hit(lx, ly)?.id ?? null;
  }

  wheel(deltaY: number, x: number, y: number, cssW: number, cssH: number): boolean {
    const lx = x * (this.logical.w / Math.max(1, cssW));
    const ly = y * (this.logical.h / Math.max(1, cssH));
    const inBox = (box: { x: number; y: number; w: number; h: number }): boolean =>
      lx >= box.x && lx <= box.x + box.w && ly >= box.y && ly <= box.y + box.h;
    if (inBox(this.rosterBox) && this.rosterMaxScroll > 0) {
      this.rosterScroll = Math.max(0, Math.min(this.rosterMaxScroll,
        this.rosterScroll + (deltaY > 0 ? 88 : -88)));
      this.bump();
      return true;
    }
    const box = this.chatBox;
    if (!inBox(box)) return false;
    this.chatScroll = Math.max(0, this.chatScroll + (deltaY > 0 ? -3 : 3));
    this.bump();
    return true;
  }

  key(e: KeyboardEvent): boolean {
    if (this.focusChat) {
      if (e.key === 'Escape') {
        this.focusChat = false;
        this.bump();
        return true;
      }
      if (e.key === 'Enter') {
        if (this.chatText.trim()) {
          this.hooks.sendChat(this.chatText);
          this.chatText = '';
          this.chatScroll = 0;
        }
        this.bump();
        return true;
      }
      if (e.key === 'Backspace') {
        this.chatText = this.chatText.slice(0, -1);
        this.bump();
        return true;
      }
      if (e.key.length === 1 && this.chatText.length < 200 && !e.ctrlKey && !e.metaKey) {
        this.chatText += e.key;
        this.bump();
        return true;
      }
      return false;
    }
    if (e.key === 'Escape') {
      this.hooks.back();
      return true;
    }
    if (e.key === 'Enter' && this.snap?.isHost) {
      this.hooks.play();
      return true;
    }
    return false;
  }

  private hit(x: number, y: number): Region | null {
    for (let i = this.regions.length - 1; i >= 0; i--) {
      const r = this.regions[i];
      if (x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h) return r;
    }
    return null;
  }
}
