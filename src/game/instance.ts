// GameInstance 37_T verbatim: build order, Update order, Draw order, HUD
// (ToVisualIngame scoreboard, aim, DrawPointer/MyClamp), scores, ghost.

import { mat4, quat, vec3, clamp } from '../engine/math';
import { frustumContains } from '../engine/frustum';
import type { Renderer } from '../engine/renderer';
import type { TexEntry } from '../engine/texture';
import { GameMap } from './map';
import type { DrawCtx } from './objects';
import { Ark, Asteroid, Base, Bullet, Flag, HomingMissile, SpaceObject, SpaceShip } from './objects';
import { simHooks } from './mp/bridge';
import {
  Team, GameScore, Reward, CondDestroyed, CondMoreTime, CondLessTime, CondMorePoints, CondNoPath,
  CondTopScore, CondDrawPoints, parseTimeSpan, teamDisplayName,
} from './team';
import type { RewardType, ScoreEntry, ScoreType } from './team';
import { TEAMS, SKY_HSB } from './config';
import { fibonacciSphereOffset, radialBasePosition } from './basearrangement';
import { Control } from './controls';
import { P } from './physics';
import { stringToLife } from './life';
import { applyAction, upgradeAIShips } from './ai';
import { addScore } from './store';
import { mp } from './mp/manager';
import { fetchScoreProfiles, publishScoreProfile, runsFromGameScore } from './scores';
import { rosterFor, applyRoster } from './agents';
import type { AgentConfig } from './agents';
import { loadGhostFile, saveGhostFile } from './ghost';
import type { GhostRecord } from './ghost';
import type { LevelDef, LevelObjectJson } from './levels';
import type { RC } from './resources';
import { partySkyContrast, partySkyHsb } from './party';

export type GameType = 'CTF' | 'TT' | 'BACK' | 'KOTS' | 'SURV';

export interface PointerMark {
  x: number;
  y: number;
  w: number;
  h: number;
  iconUrl: string | null;
  over: boolean;
  /** True for enemy markers (ships, bases, flags), false for allies/goals. */
  enemy: boolean;
  color: [number, number, number];
  label: string | null;
}

/** How a destroyed ship met its end, for the respawn panel. */
function killerText(a: SpaceObject | null): string {
  if (!a) return 'cause unknown';
  const who = a.team && a.team.name ? a.team.name : '';
  if (a instanceof HomingMissile) return 'homing missile' + (who ? ' (' + who + ')' : '');
  if (a instanceof Bullet) return 'cannon fire' + (who ? ' (' + who + ')' : '');
  if (a instanceof SpaceShip) return 'rammed by ' + (who || 'another ship');
  if (a instanceof Asteroid) return 'asteroid collision';
  return who ? 'destroyed by ' + who : 'cause unknown';
}

export class GameInstance {
  map!: GameMap;
  teams = new Map<string, Team>();
  objects = new Map<string, SpaceObject>();
  control = new Control();
  selectedObject: SpaceShip | null = null;
  goals: Reward[] = [];
  /** Match length in ms from the level's MoreTime goal (0 = untimed). */
  matchTimeMs = 0;
  bestGhostRecords: GhostRecord[] = [];
  ghostRecords: GhostRecord[] = [];
  gameType: GameType = 'BACK';
  savefile = '';
  ghostFile: string | null = null;
  levelKey = '';
  levelTitle = '';
  levelText = '';
  dtMs = 16;
  notificationTime = 0;
  notificationText = '';
  finished = false;
  fireWasDown = false;
  homingWasDown = false;
  /** Milliseconds left of the pre-match hold (5 s). */
  startCountdownMs = 5000;
  /** How the player's ship was destroyed (shown with the respawn countdown). */
  deathCause = '';
  /** Set by the map just before it destroys a ship for leaving the arena. */
  nextDeathCause = '';

  /** Called by SpaceObject.destroyObject for every destroyed object. */
  recordDeath(victim: SpaceObject, attacker: SpaceObject | null): void {
    const cause = this.nextDeathCause || killerText(attacker);
    this.nextDeathCause = '';
    this.deathCauses.set(victim, cause);
    if (victim !== this.selectedObject) return;
    this.deathCause = cause;
  }

  /**
   * How each ship died (the multiplayer host reports it per guest ship; the
   * HUD only shows it while that ship's respawn timer runs).
   */
  deathCauses = new Map<SpaceObject, string>();
  aimedTarget: SpaceObject | null = null;
  result: { won: boolean; draw?: boolean; reward: RewardType; message: string | null } | null = null;
  skyGpu: import('../engine/model').GpuModel | null = null;
  skyTex: TexEntry | null = null;
  /** Hue (deg), saturation and value multipliers for the single skysphere. */
  skyHsb: [number, number, number] = [0, 1, 1];
  cameraTarget = vec3.create();

  constructor(
    public renderer: Renderer,
    public rc: RC,
    public canvasW = 1280,
    public canvasH = 720,
  ) {}

  static async create(
    renderer: Renderer, rc: RC, def: LevelDef, levelText: string,
  ): Promise<GameInstance> {
    const gi = new GameInstance(renderer, rc);
    gi.levelKey = def.key;
    const t = def.description.type;
    const types: GameType[] = ['CTF', 'TT', 'BACK', 'KOTS', 'SURV'];
    gi.gameType = types.includes(t as GameType) ? (t as GameType) : 'BACK';
    gi.levelTitle = def.description.name;
    gi.levelText = levelText;
    gi.savefile = def.description.save;
    gi.ghostFile = def.importGhost ?? null;
    gi.map = new GameMap(def.description.sky, def.description.size || 2048);
    gi.map.rng = rc.random;
    // One skysphere shared by every level; the level's original sky name is
    // kept only as the per-difficulty colour key (see SKY_HSB in config.ts).
    gi.skyHsb = SKY_HSB[def.description.sky] ?? [0, 1, 1];
    const modelNames = new Set<string>(['Sky1']);
    for (const o of def.objects) {
      if (o.model) modelNames.add(o.model);
    }
    for (const m of ['Bullet', 'HomingMissile2', 'Base', 'adHomingMissile', 'adRepair', 'adShield', 'adNitro', 'Wheel']) {
      modelNames.add(m);
    }
    await rc.preload([...modelNames], [
      'flare1', 'flare2',
      'hexagon', 'aim', 'over',
      'Fighter3_icon', 'Ark_icon', 'Base_icon', 'Flag_icon',
    ]);
    const sky = rc.model('Sky1');
    if (sky) {
      const lod0 = sky.solid[0] ?? sky.color[0];
      if (lod0) {
        gi.skyGpu = lod0;
        gi.skyTex = sky.tex;
      }
    }
    for (const cfg of TEAMS) gi.teams.set(cfg.name, new Team(cfg.name, [...cfg.color] as [number, number, number]));
    // The briefing roster decides which level AI ships are kept, whether their
    // team/AI was retuned, and which extra bots to spawn. The level's own bots
    // and the added ones are the same kind of entry here.
    const roster = rosterFor(def.key, def);
    const applied = applyRoster(def, roster);
    // Every team that fields objects fights every other one (two factions in
    // CTF, up to four in a skirmish, free-for-all in the solo modes). Added
    // bots may field teams the level itself does not use.
    const combatants = applied.teams;
    for (const a of combatants) {
      const ta = gi.teams.get(a);
      if (!ta) continue;
      for (const b of combatants) {
        if (a === b) continue;
        const tb = gi.teams.get(b);
        if (tb) ta.enemys.push(tb);
      }
    }
    for (const o of applied.objects) {
      gi.map.buildObject(
        { team: o.team, type: o.type, model: o.model, position: o.position, name: o.name, life: o.life, amount: o.amount },
        gi,
      );
    }
    gi.map.setRotationPath();
    if (def.camara.name === 'LookAtObject') {
      const obj = gi.objects.get(def.camara.value) as SpaceShip | undefined;
      if (obj) gi.selectedObject = obj;
    } else {
      const v = (def.camara.value || '').split('|').map(Number);
      gi.cameraTarget = vec3.fromValues(v[0] || 0, v[1] || 0, v[2] || 0);
    }
    renderer.camera.far = rc.options.distance;
    // Each bot gets its chosen brain; the player's HILocal (and any other level
    // action) is applied as-is. A disabled bot is skipped (it has no ship).
    for (const a of def.actions) {
      const cfg = applied.levelBots.get(a.from);
      if (cfg) {
        if (!cfg.enabled) continue;
        const team = gi.teams.get(cfg.team);
        applyAction(gi, cfg.ai, a.from, team ? gi.botTarget(cfg.ai, team) : null);
        const ship = gi.objects.get(a.from) as SpaceShip | undefined;
        if (ship && !ship.intelligence) applyAction(gi, 'AIGoRandomOffensive', a.from, null);
      } else {
        applyAction(gi, a.name, a.from, a.to ?? null);
      }
    }
    // Bases ignore the level's fixed position and are distributed radially
    // around the arena centre, evenly spaced in the ground plane. Time trials
    // and the menu backdrop keep the computed centre: their single base is a
    // world anchor, not a team outpost.
    const placedAroundBases = gi.gameType !== 'BACK' && gi.gameType !== 'TT';
    if (placedAroundBases) gi.arrangeBasesRadially();
    const addedShips = gi.spawnAddedBots(applied.added);
    // With the final base positions in place, spread every initial ship on a
    // Fibonacci sphere around its team's base. Level JSON no longer authors
    // those positions. Deterministic, so the host and guests agree on the
    // layout without sending spawn positions.
    if (placedAroundBases) gi.arrangeInitialShips(applied.objects, addedShips);
    // Web addition: every AI ship hunts the addons it can use (repair, nitro,
    // missiles, shield) and fires its homing missiles / nitro; `?ai=smart`
    // layers the experimental brain underneath. The arena guard is always on.
    upgradeAIShips(gi);
    for (const g of def.goals) {
      const reward = (
        g.reward === 'Gold' || g.reward === 'Silver' || g.reward === 'Bronze' ||
        g.reward === 'Victory' || g.reward === 'Defeat' || g.reward === 'Draw' ? g.reward : 'None'
      ) as RewardType;
      const r = new Reward(reward, g.message ?? null);
      for (const goal of g.goals) {
        if (goal.name === 'NoPath') r.addCondition(new CondNoPath());
        else if (goal.name === 'LessTime') r.addCondition(new CondLessTime(parseTimeSpan(goal.value ?? '00:00:00')));
        else if (goal.name === 'MoreTime') {
          const limit = parseTimeSpan(goal.value ?? '00:00:00');
          // The HUD's match clock: the longest MoreTime goal is when the match
          // ends (CTF levels: 5:00).
          gi.matchTimeMs = Math.max(gi.matchTimeMs, limit);
          r.addCondition(new CondMoreTime(limit));
        }
        else if (goal.name === 'MoreHillTime') r.addCondition(new CondTopScore((t) => t.hillMs));
        else if (goal.name === 'MoreKills') r.addCondition(new CondTopScore((t) => t.kills));
        else if (goal.name === 'Destroyed') {
          r.addCondition(new CondDestroyed((gi.objects.get(goal.value ?? '') as SpaceObject | undefined) ?? null));
        } else if (goal.name === 'MorePoints') {
          r.addCondition(new CondMorePoints(goal.value ?? ''));
        } else if (goal.name === 'DrawPoints') {
          r.addCondition(new CondDrawPoints(goal.value ?? ''));
        }
      }
      gi.goals.push(r);
    }
    if (gi.ghostFile) {
      const best = await loadGhostFile(gi.ghostFile);
      if (best) gi.bestGhostRecords = best;
    }
    gi.snapCamera();
    return gi;
  }

  /**
   * Spawn the bots added on the briefing: one ship per entry, around its
   * team's base (or a random point when the team has no base), flying the
   * chosen AI brain. Returns the spawned names so `arrangeInitialShips` can
   * include them in the team's Fibonacci sphere. `upgradeAIShips` wraps these
   * afterwards, exactly like the level's own AI ships.
   */
  private spawnAddedBots(bots: readonly AgentConfig[]): { name: string; team: string }[] {
    const spawned: { name: string; team: string }[] = [];
    if (this.gameType === 'BACK' || bots.length === 0) return spawned;
    const model = this.rc.model('Fighter3');
    if (!model) return spawned;
    const base = this.rc.model('Base');
    bots.forEach((cfg, i) => {
      const team = this.teams.get(cfg.team);
      if (!team) return;
      const pos = team.base
        ? team.base.randomAround(this.rc.random)
        : this.map.randomPosition();
      const ship = new SpaceShip(P.SS1R, this, team, pos, model, stringToLife('100|100|100'), base);
      // Never clobber a level object that happens to share the id.
      let name = cfg.id || ('BOT' + (i + 1));
      if (this.objects.has(name)) name += '_' + (i + 1);
      this.objects.set(name, ship);
      spawned.push({ name, team: team.name });
      applyAction(this, cfg.ai, name, this.botTarget(cfg.ai, team));
      // An AI that needs a target (guard/raider) must never leave the ship
      // inert: fall back to a self-sufficient skirmisher.
      if (!ship.intelligence) applyAction(this, 'AIGoRandomOffensive', name, null);
    });
    return spawned;
  }

  /**
   * Lay every initial ship on a Fibonacci sphere around its team's base:
   * level ships whose JSON omits the position first (stable XML order), then
   * the bots added in the briefing. The sphere radius matches the old random
   * spawn shell (`base.sradius * 4`). Ships with an authored position keep it.
   */
  private arrangeInitialShips(
    level: readonly LevelObjectJson[],
    added: readonly { name: string; team: string }[],
  ): void {
    const groups = new Map<string, string[]>();
    const add = (team: string, name: string | undefined): void => {
      if (!name) return;
      const list = groups.get(team);
      if (list) list.push(name);
      else groups.set(team, [name]);
    };
    for (const o of level) {
      const computed = o.position === undefined || o.position === null
        || o.position === '' || o.position === 'around';
      if ((o.type === 'spaceShip' || o.type === 'spaceShipRespawn') && computed) {
        add(o.team, o.name);
      }
    }
    for (const a of added) add(a.team, a.name);

    for (const [teamName, names] of groups) {
      const base = this.teams.get(teamName)?.base;
      if (!base) continue;
      const radius = base.sradius * 4;
      names.forEach((name, i) => {
        const ship = this.objects.get(name);
        if (!(ship instanceof SpaceShip)) return;
        const [ox, oy, oz] = fibonacciSphereOffset(i, names.length, radius);
        vec3.set(ship.pos, base.pos[0] + ox, base.pos[1] + oy, base.pos[2] + oz);
        vec3.set(ship.vel, 0, 0, 0);
        ship.markPrev();
        this.map.refreshObject(ship);
      });
    }
  }

  /**
   * Lay every combatant base out on a circle around the arena centre, evenly
   * spaced in the plane perpendicular to world UP (+Y). The teams are ordered
   * by the stable TEAMS config order, so the layout is deterministic; the flag
   * trails its owner base and is moved (and re-inserted) with it.
   */
  private arrangeBasesRadially(): void {
    const order = new Map(TEAMS.map((c, i) => [c.name, i]));
    const withBase = [...this.teams.values()]
      .filter((t) => t.base !== null)
      .sort((a, b) => (order.get(a.name) ?? 0) - (order.get(b.name) ?? 0));
    const count = withBase.length;
    withBase.forEach((team, i) => {
      const base = team.base;
      if (!base) return;
      const [x, y, z] = radialBasePosition(i, count, this.map.size);
      vec3.set(base.pos, x, y, z);
      base.update();
      this.map.refreshObject(base);
      if (team.flag) {
        vec3.copy(team.flag.pos, base.pos);
        team.flag.update();
        this.map.refreshObject(team.flag);
      }
    });
  }

  /** The `to` object for the bot AIs that need one (guard/raider). */
  private botTarget(ai: string, team: Team): string | null {
    const nameOf = (predicate: (o: SpaceObject) => boolean): string | null => {
      for (const [name, obj] of this.objects) if (predicate(obj)) return name;
      return null;
    };
    if (ai === 'AIBodyGuard') {
      return team.base ? nameOf((o) => o === team.base) : null;
    }
    if (ai === 'AISpawnKiller') {
      return nameOf((o) => o instanceof Base && o.team !== team);
    }
    return null;
  }

  /** Turn the menu's ship/base in place (the sky and camera stay fixed). */
  private spinBackdrop(dtMs: number): void {
    const step = Math.min(0.25, (dtMs / 1000) * (Math.PI / 10));   // 18 deg/s
    if (step <= 0) return;
    const q = quat.setAxisAngle(quat.create(), [0, 1, 0], step);
    const seen = new Set<SpaceObject>();
    const spin = (obj: SpaceObject): void => {
      if (seen.has(obj)) return;
      if (!(obj instanceof SpaceShip) && !(obj instanceof Base)) return;
      seen.add(obj);
      // Pre-multiply by the world-up yaw so the model turns about its centre.
      quat.multiply(obj.rot, q, obj.rot);
      obj.update();
    };
    for (const team of this.teams.values()) {
      for (const obj of team.objects) spin(obj);
      if (team.base) spin(team.base);
    }
  }

  setNotification(voiceField: string): void {
    this.notificationText = this.rc.playVoice(voiceField);
    this.notificationTime = 3000;
  }

  /**
   * A voice line raised for one team. The local player hears its own team's
   * lines; a hosted match routes every team's line to the guests that fly for
   * it, so each client prints the event from its own team's point of view.
   */
  teamVoice(team: Team, field: string): void {
    if (this.selectedObject?.team === team) this.setNotification(field);
    simHooks.host?.teamVoice(team.name, field);
  }

  /**
   * Sfx heard by whoever flies `ship`: the local player plays it here, a
   * remote guest's ship routes it to that guest's channel (no-op when there
   * is no host, exactly like the original's player-only sounds).
   */
  shipSfx(ship: SpaceObject, name: string, volume = 1, pan = 0): void {
    if (ship === this.selectedObject) {
      this.rc.playSfx(name, volume, pan);
      return;
    }
    simHooks.host?.shipSfx(ship, name, volume);
  }

  /** A voice line that belongs to whoever flies `ship` (HILocal warnings). */
  shipNotification(ship: SpaceObject, field: string): void {
    if (ship === this.selectedObject) {
      this.setNotification(field);
      return;
    }
    simHooks.host?.shipNotification(ship, field);
  }

  /**
   * Distance sfx of a destroyed object: each viewpoint hears it from its own
   * ship (the original's single player did exactly this for its one ship).
   */
  explosionSfx(obj: SpaceObject): void {
    const emit = (ship: SpaceObject | null, play: (name: string, volume: number, pan: number) => void): void => {
      if (ship && ship === obj) return;
      if (ship) {
        const vx = obj.pos[0] - ship.pos[0];
        const vy = obj.pos[1] - ship.pos[1];
        const vz = obj.pos[2] - ship.pos[2];
        const dist = Math.hypot(vx, vy, vz) || 1;
        const pan = clamp(-8 * (ship.side[0] * (vx / dist) + ship.side[1] * (vy / dist) + ship.side[2] * (vz / dist)), -1, 1);
        const volume = clamp(1 - dist / this.rc.options.distance, 0, 1);
        if (volume > 0) {
          if (obj instanceof Ark) play('addonSound', 1, 0);
          else if (dist < this.rc.options.distance / 2) play('closeExplosion', volume, pan);
          else if (dist < this.rc.options.distance) play('farExplosion', volume, pan);
        }
        return;
      }
      if (obj instanceof Ark) play('addonSound', 1, 0);
    };
    emit(this.selectedObject, (n, v, p) => this.rc.playSfx(n, v, p));
    simHooks.host?.explosionSfx(obj);
  }

  update(dtMs: number): void {
    // Pre-match hold: the world stands still for a few seconds (and a
    // countdown is shown) so the player can put the VR goggles on.
    if (this.gameType !== 'BACK' && this.startCountdownMs > 0) {
      this.startCountdownMs -= dtMs;
      if (this.startCountdownMs < 0) this.startCountdownMs = 0;
      // The world stands still, but the chase camera still has to be placed
      // (the ship is at its spawn point) - otherwise VR starts at a bad
      // angle and the view is stuck for the whole countdown.
      if (this.selectedObject) {
        const o = this.selectedObject;
        this.renderer.camera.lookAtObject(
          o.pos, o.dir, o.side, o.rot,
          { stickX: 0, stickY: 0 },
          this.rc.options.axisX, this.rc.options.axisY, this.rc.options.distance,
        );
      }
      return;
    }
    this.dtMs = dtMs;
    if (this.gameType === 'BACK') {
      this.map.update(this, dtMs);
      // Menu backdrop: only the display ship and base turn, in place. The
      // camera (and therefore the sky) stays still; the original orbited the
      // camera, which made the whole background - sky included - rotate.
      this.spinBackdrop(dtMs);
      this.renderer.camera.lookAtPosition(this.cameraTarget);
      return;
    }
    if (this.finished) return;
    this.control.update(this.canvasW, this.canvasH);
    this.updateObjectUI();
    for (const t of this.teams.values()) {
      if (t.base) {
        const found: import('../engine/octree').OctItem[] = [];
        this.map.octree.sphereSelect(t.base.sx, t.base.sy, t.base.sz, t.base.sradius, found);
        if (found.length === 1 || this.gameType !== 'TT') t.timeMs += dtMs;
      }
      const list = [...t.objects];
      for (const ob of list) {
        if (!(ob instanceof Flag)) ob.automaticAction(this, dtMs);
      }
    }
    this.map.update(this, dtMs);
    this.updateRegion(dtMs);
    if (this.selectedObject) {
      const o = this.selectedObject;
      this.renderer.camera.lookAtObject(
        o.pos, o.dir, o.side, o.rot,
        { stickX: this.control.analogStick.value.x, stickY: this.control.analogStick.value.y },
        this.rc.options.axisX, this.rc.options.axisY, this.rc.options.distance,
      );
    }
    this.notificationTime -= dtMs;
    if (this.notificationTime < 0) {
      this.notificationTime = 0;
      this.notificationText = '';
    }
    for (const t of this.teams.values()) {
      if (t.flag) t.flag.automaticAction(this, dtMs);
    }
    for (const r of this.goals) {
      if (r.check(this)) {
        if (r.reward === 'Defeat') {
          this.result = { won: false, reward: r.reward, message: r.message };
          this.rc.playVoice('youLost');
        } else if (r.reward === 'Draw') {
          this.result = { won: false, draw: true, reward: r.reward, message: r.message };
          this.rc.playVoice('objectiveCompleted');
        } else {
          this.result = { won: true, reward: r.reward, message: r.message };
          this.rc.playVoice('objectiveCompleted');
        }
        this.finished = true;
        this.onFinish();
        break;
      }
    }
  }

  /** King of the System: a team whose ship sits inside the region scores time. */
  private updateRegion(dtMs: number): void {
    const r = this.map.region;
    if (!r) return;
    const r2 = r.radius * r.radius;
    for (const t of this.teams.values()) {
      if (t.name === 'ambient') continue;
      for (const o of t.objects) {
        if (!(o instanceof SpaceShip) || !o.active) continue;
        const dx = o.pos[0] - r.pos[0];
        const dy = o.pos[1] - r.pos[1];
        const dz = o.pos[2] - r.pos[2];
        if (dx * dx + dy * dy + dz * dz <= r2) {
          t.hillMs += dtMs;
          break;
        }
      }
    }
  }

  private updateObjectUI(): void {
    const obj = this.selectedObject;
    if (obj) {
      this.ghostRecords.push({
        pos: vec3.clone(obj.pos),
        rot: [obj.rot[0], obj.rot[1], obj.rot[2], obj.rot[3]] as unknown as import('../engine/math').quat,
        timeMs: obj.team.timeMs,
      });
      if (this.ghostRecords.length > 30000) this.ghostRecords.shift();
    }
    for (const t of this.teams.values()) t.manage(this);
    if (this.control.nitroButton.value && obj) obj.launchNitro(this.dtMs);
    if (obj) {
      this.control.homings = obj.homings;
      this.control.nitroFrac = obj.nitro / 3000;
    }
  }

  protected onFinish(): void {
    if (!this.result) return;
    if (this.result.won) {
      const gs = this.getGameScore();
      const type = (this.gameType === 'BACK' ? 'CTF' : this.gameType) as ScoreType;
      const best = addScore(gs, type, this.savefile);
      if (best && this.ghostFile) saveGhostFile(this.ghostFile, this.ghostRecords);
      void this.publishScores(gs, type);
    }
  }

  /** Mirror the run into the player's Nostr score profile (best-effort). */
  private async publishScores(gs: GameScore, type: ScoreType): Promise<void> {
    try {
      const runs = runsFromGameScore(gs, type, this.savefile, Math.floor(Date.now() / 1000));
      const mine = await fetchScoreProfiles(mp);
      const existing = mine.find((p) => p.pubkey === mp.pubkey)?.profile.scores ?? [];
      await publishScoreProfile(mp, runs, existing);
    } catch { /* offline: the local board still keeps the run */ }
  }

  getGameScore(): GameScore {
    const gs = new GameScore();
    for (const t of this.teams.values()) {
      if (t.objects.length > 0 && this.selectedObject) {
        const control = t === this.selectedObject.team;
        gs.scores.push({
          name: control ? this.rc.options.username : teamDisplayName(t.name),
          points: t.points,
          timeMs: t.timeMs,
          control,
          score: this.gameType === 'KOTS' ? Math.round(t.hillMs) : this.gameType === 'SURV' ? t.kills : undefined,
        });
      }
    }
    return gs;
  }

  draw(): void {
    const r = this.renderer;
    const d: DrawCtx = {
      draw: r.draw,
      view: r.camera.view,
      proj: r.camera.proj,
      camPos: r.camera.position,
      camDistance: (pos: vec3) => {
        const c = r.camera.position;
        return Math.hypot(pos[0] - c[0], pos[1] - c[1], pos[2] - c[2]);
      },
      rc: this.rc,
    };
    this.drawSky();
    // Stages 2+3: every mesh lands in the models target while the billboard
    // and smoke batches accumulate; afterwards they render into the
    // billboard target, depth-tested against the models' depth.
    const gl = r.gl;
    r.draw.deferred = true;
    // Deferred depth test: the opaque geometry runs twice - first a depth-only
    // pass (no colour writes) that completes the depth buffer, then the colour
    // pass, whose depth test resolves against it with LEQUAL, so occlusion no
    // longer depends on draw order at all. See-through queues built by the
    // prepass are dropped; the colour pass queues them again.
    this.map.depthPass(d);
    r.draw.clearBatches();
    gl.depthFunc(gl.LEQUAL);
    this.map.draw(d);
    if (this.gameType !== 'BACK') this.drawGhost(d);
    r.draw.deferred = false;
    r.post.beginBillboards();
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.ONE, gl.ONE);
    r.draw.flushBillboards();
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
    r.draw.flushSmoke();
    void d;
  }

  /**
   * Re-draw every live ship sharp over the canvas, after the post chain has
   * composited the (zoom-blurred) frame: the blur smears the world, the ships
   * stay readable on top. The canvas depth is cleared first so ships sort
   * against each other; there is no world depth there, which is the point --
   * they are highlighted, not re-occluded.
   */
  drawShipsSharp(
    fbo: WebGLFramebuffer | null = null,
    vp: { x: number; y: number; w: number; h: number } | null = null,
  ): void {
    const r = this.renderer;
    const gl = r.gl;
    const d: DrawCtx = {
      draw: r.draw,
      view: r.camera.view,
      proj: r.camera.proj,
      camPos: r.camera.position,
      camDistance: (pos: vec3) => {
        const c = r.camera.position;
        return Math.hypot(pos[0] - c[0], pos[1] - c[1], pos[2] - c[2]);
      },
      rc: this.rc,
    };
    const ships = this.map.visible.filter(
      (o): o is SpaceShip => o instanceof SpaceShip && o.active,
    );
    if (ships.length === 0) return;
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    if (vp) gl.viewport(vp.x, vp.y, vp.w, vp.h);
    else gl.viewport(0, 0, gl.drawingBufferWidth, gl.drawingBufferHeight);
    gl.clearDepth(1 as unknown as number);
    gl.depthMask(true);
    gl.clear(gl.DEPTH_BUFFER_BIT);
    r.draw.setOpaque();
    for (const o of ships) o.solidDraw(d);
    r.draw.setTransparent();
    for (const o of ships) o.alphaDraw(d);
    r.draw.setOpaque();
  }

  private drawSky(): void {
    if (!this.skyGpu) return;
    const r = this.renderer;
    const draw = r.draw;
    // The dome goes to its own target so the blur stage never touches it.
    r.post.beginSky();
    draw.setNoDepth();
    draw.setCull('none');
    const m = mat4.create();
    mat4.fromTranslation(m, r.camera.position);
    // The dome is camera-locked: comparing against the *previous* camera
    // translation keeps its motion-blur velocity at zero (it is "at infinity").
    const prev = mat4.create();
    mat4.fromTranslation(prev, r.prevCameraPos);
    // Party mode only nudges the sky: a wide hue sway plus an energy/bass
    // brightness lift keep the level's colour identity intact. The hue added
    // here is a rotation of the level's own hue — the sky is never tinted with
    // a team colour.
    const hsb = partySkyHsb(this.skyHsb);
    draw.drawUnlit(
      this.skyGpu, this.skyTex, m, r.camera.view, r.camera.proj,
      [1, 1, 1], 1, prev, hsb, partySkyContrast(),
    );
    r.trackDraws(this.skyGpu.meshes.length);
    draw.setCull('none');
    draw.setDepth();
    r.post.bindScene();
  }

  private drawGhost(d: DrawCtx): void {
    const sel = this.selectedObject;
    if (!sel || this.bestGhostRecords.length === 0) return;
    while (this.bestGhostRecords.length > 1 && this.bestGhostRecords[0].timeMs < sel.team.timeMs) {
      this.bestGhostRecords.shift();
    }
    const gr = this.bestGhostRecords[0];
    const m = mat4.create();
    mat4.fromRotationTranslationScale(m, gr.rot, gr.pos, vec3.fromValues(sel.scale, sel.scale, sel.scale));
    const L = sel.lod(d, 'solid');
    if (!L) return;
    d.draw.drawModel(L.gpu, sel.model.tex, m, d.view, d.proj, d.camPos, {
      alpha: 0.5 * L.alpha, emissive: [0.2, 0.2, 0.2], light: true, prevWorld: m,
    });
    d.rc.renderer.trackDraws(L.gpu.meshes.length);
  }

  snapCamera(): void {
    if (this.gameType === 'BACK' || !this.selectedObject) {
      this.renderer.camera.lookAtPosition(this.cameraTarget);
      return;
    }
    const o = this.selectedObject;
    this.renderer.camera.lookAtObject(
      o.pos, o.dir, o.side, o.rot, { stickX: 0, stickY: 0 },
      this.rc.options.axisX, this.rc.options.axisY, this.rc.options.distance,
    );
  }

  project(px: number, py: number, pz: number): { x: number; y: number } {
    const cam = this.renderer.camera;
    const m = mat4.create();
    mat4.multiply(m, cam.proj, cam.view);
    const a = m as unknown as Float32Array;
    const cx = a[0] * px + a[4] * py + a[8] * pz + a[12];
    const cy = a[1] * px + a[5] * py + a[9] * pz + a[13];
    const cw = a[3] * px + a[7] * py + a[11] * pz + a[15];
    return {
      x: ((cx / cw) * 0.5 + 0.5) * this.canvasW,
      y: (1 - ((cy / cw) * 0.5 + 0.5)) * this.canvasH,
    };
  }

  /** True when an enemy ship sits under the crosshair inside missile range:
   *  the moment a homing missile could be released and guide onto it. */
  lockCandidate(): boolean {
    const sel = this.selectedObject;
    if (!sel) return false;
    const found: import('../engine/octree').OctItem[] = [];
    this.map.octree.sphereSelectInteractive(sel.sx, sel.sy, sel.sz, 256, found);
    const cosCone = Math.cos(0.175);   // ~10 degrees, inside the missile's turn
    for (const o of found) {
      if (!(o instanceof SpaceShip) || !o.active || o === sel) continue;
      if (!sel.team.enemys.includes(o.team)) continue;
      const dx = o.sx - sel.sx, dy = o.sy - sel.sy, dz = o.sz - sel.sz;
      const d = Math.hypot(dx, dy, dz) || 1;
      if ((dx * sel.dir[0] + dy * sel.dir[1] + dz * sel.dir[2]) / d > cosCone) return true;
    }
    return false;
  }

  /** True while at least one live homing missile is locked on the player's
   *  ship (the AIHoming command keeps its target on `target`). */
  missileLocked(): boolean {
    const sel = this.selectedObject;
    if (!sel) return false;
    const found: import('../engine/octree').OctItem[] = [];
    this.map.octree.sphereSelectInteractive(sel.sx, sel.sy, sel.sz, 100000, found);
    for (const o of found) {
      if (o instanceof HomingMissile && o.active) {
        const ai = o.intelligence as unknown as { target?: SpaceObject | null } | null;
        if (ai?.target === sel) return true;
      }
    }
    return false;
  }

  pointers(): PointerMark[] {
    const out: PointerMark[] = [];
    const sel = this.selectedObject;
    if (!sel) return out;
    const cam = this.renderer.camera;
    const f = this.renderer.frustum;
    const inFrustum = (o: SpaceObject): boolean => {
      for (let i = 0; i < 6; i++) {
        if (f[i * 4] * o.sx + f[i * 4 + 1] * o.sy + f[i * 4 + 2] * o.sz + f[i * 4 + 3] < -o.sradius) return false;
      }
      return true;
    };
    const pushPointer = (obj: SpaceObject, enemy: boolean): void => {
      if (inFrustum(obj)) {
        if (obj instanceof SpaceShip) {
          const p = this.project(obj.pos[0], obj.pos[1], obj.pos[2]);
          out.push({
            x: p.x, y: p.y, w: 48, h: 48, iconUrl: null, over: true, enemy,
            color: obj.team.color, label: Math.floor(obj.lifePercentage() * 100) + '%',
          });
          return;
        }
        if (obj instanceof Ark) return;
      }
      let tx = obj.pos[0], ty = obj.pos[1], tz = obj.pos[2];
      const toObj = vec3.fromValues(tx - cam.position[0], ty - cam.position[1], tz - cam.position[2]);
      if (vec3.dot(toObj, cam.direction) < 0) {
        // XNA: Viewport.Project(Vector3.Reflect(obj.Position, Near.Normal)) --
        // reflects the absolute position about the plane through the origin.
        const n = vec3.fromValues(f[20], f[21], f[22]);
        const d = vec3.dot(vec3.fromValues(tx, ty, tz), n);
        tx -= 2 * d * n[0];
        ty -= 2 * d * n[1];
        tz -= 2 * d * n[2];
      }
      const p = this.project(tx, ty, tz);
      let sx = p.x, sy = p.y;
      const icon = obj.model.icon;
      const iw = icon ? icon.width : 32;
      const ih = icon ? icon.height : 32;
      if (!frustumContains(f, obj.pos[0], obj.pos[1], obj.pos[2])) {
        const cl = this.myClamp(sx, sy, iw / 2, ih / 2);
        sx = cl.x;
        sy = cl.y;
      }
      // Full team colour: the HUD paints the icon itself in it (friend and
      // enemy), so darkening it here would muddy both.
      const c: [number, number, number] = [...obj.team.color] as [number, number, number];
      const sizeOverX = this.canvasW / 2;
      const sizeOverY = this.canvasH / 2;
      let vx = sx - sizeOverX, vy = sy - sizeOverY;
      const rate = sizeOverX / sizeOverY;
      if (vx * vx + rate * rate * vy * vy > sizeOverX * sizeOverX) {
        vx /= sizeOverX;
        vy /= sizeOverY;
        const l = Math.hypot(vx, vy) || 1;
        vx = (vx / l) * sizeOverX;
        vy = (vy / l) * sizeOverY;
      }
      vx = Math.max(-sizeOverX, Math.min(sizeOverX, vx));
      vy = Math.max(-sizeOverY, Math.min(sizeOverY, vy));
      out.push({
        x: sizeOverX + vx, y: sizeOverY + vy, w: iw, h: ih,
        iconUrl: icon ? icon.url : null, over: false, enemy, color: c, label: null,
      });
    };
    {
      const found: import('../engine/octree').OctItem[] = [];
      this.map.octree.sphereSelectInteractive(sel.sx, sel.sy, sel.sz, 256, found);
      for (const o of found) {
        if (o instanceof SpaceObject && sel.team.enemys.includes(o.team) && !(o instanceof Base)) {
          pushPointer(o, true);
        }
      }
    }
    for (const t of sel.team.allies) {
      for (const ob of t.objects) {
        if (ob !== sel) pushPointer(ob, false);
      }
    }
    if (this.map.path.length > 0) pushPointer(this.map.path[0], false);
    for (const t of sel.team.enemys) {
      if (t.base) pushPointer(t.base, true);
      if (t.flag && t.flag.getOwner() !== sel) pushPointer(t.flag, true);
    }
    // King of the System: mark the scoring region (the sun at its centre) so
    // it can be found from anywhere in the arena, clamped to the screen edge
    // exactly like the base pointers.
    const region = this.map.region;
    if (region) {
      const f2 = this.renderer.frustum;
      let tx = region.pos[0];
      let ty = region.pos[1];
      let tz = region.pos[2];
      const toObj = vec3.fromValues(tx - cam.position[0], ty - cam.position[1], tz - cam.position[2]);
      if (vec3.dot(toObj, cam.direction) < 0) {
        const n = vec3.fromValues(f2[20], f2[21], f2[22]);
        const d = vec3.dot(vec3.fromValues(tx, ty, tz), n);
        tx -= 2 * d * n[0];
        ty -= 2 * d * n[1];
        tz -= 2 * d * n[2];
      }
      const p = this.project(tx, ty, tz);
      const icon = this.rc.tex('_kots');
      const iw = 48;
      const ih = 48;
      let sx = p.x;
      let sy = p.y;
      if (!frustumContains(f2, region.pos[0], region.pos[1], region.pos[2])) {
        const cl = this.myClamp(sx, sy, iw / 2, ih / 2);
        sx = cl.x;
        sy = cl.y;
      }
      out.push({
        x: sx, y: sy, w: iw, h: ih,
        iconUrl: icon ? icon.url : null, over: false, enemy: false,
        color: [0.55, 1, 0.65], label: null,
      });
    }
    return out;
  }

  private myClamp(px: number, py: number, hx: number, hy: number): { x: number; y: number } {
    const minx = hx, miny = hy;
    const maxx = this.canvasW - hx, maxy = this.canvasH - hy;
    const dimx = maxx - minx, dimy = maxy - miny;
    const midx = (minx + maxx) / 2, midy = (miny + maxy) / 2;
    let vx = px - midx, vy = py - midy;
    const l = Math.hypot(vx, vy) || 1;
    vx /= l;
    vy /= l;
    const vyx = (vx / Math.abs(vy)) * (dimy / 2);
    const vyy = (vy / Math.abs(vy)) * (dimy / 2);
    const vxx = (vx / Math.abs(vx)) * (dimx / 2);
    const vyx2 = (vy / Math.abs(vx)) * (dimx / 2);
    const useX = Math.abs(vyx2) < dimy / 2;
    return { x: midx + (useX ? vxx : vyx), y: midy + (useX ? vyx2 : vyy) };
  }

  aimPos(): { x: number; y: number } {
    const sel = this.selectedObject;
    if (!sel) return { x: this.canvasW / 2, y: this.canvasH / 2 };
    const d = this.rc.options.distance;
    return this.project(
      sel.pos[0] + sel.dir[0] * d, sel.pos[1] + sel.dir[1] * d, sel.pos[2] + sel.dir[2] * d,
    );
  }

  scoreText(): string {
    return this.getGameScore().toVisualIngame(this.gameType);
  }
}

export type { ScoreEntry };
