// Effective level JSON used by the Web WASM local session: briefing/room
// roster edits match GameInstance.create semantics.
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { describe, expect, it } from 'vitest';
import { defaultRoster, effectiveLevelJson } from '../src/game/agents';
import type { LevelDef } from '../src/game/levels';

function ctf(): LevelDef {
  const raw = JSON.parse(readFileSync(join(process.cwd(), 'shared/assets/levels/SinglePlayer_CTF_Easy_Level.json'), 'utf8'));
  return { ...raw, key: 'ctf-easy' } as LevelDef;
}

describe('effectiveLevelJson', () => {
  it('drops disabled bots, retags teams, retargets AI actions and adds BOTs', () => {
    const def = ctf();
    const roster = defaultRoster(def);
    const hs2 = roster.find((r) => r.id === 'HS2')!;
    hs2.team = 'team2';
    const hs3 = roster.find((r) => r.id === 'HS3')!;
    hs3.enabled = false;
    roster.push({
      id: 'BOT1', name: 'BOT1', role: 'bot', team: 'team2', ai: 'AISpawnKiller', enabled: true, added: true,
    });
    roster.push({
      id: 'BOT2', name: 'BOT2', role: 'bot', team: 'team1', ai: 'AIGoRandomOffensive', enabled: false, added: true,
    });
    const eff = effectiveLevelJson(def, roster);
    expect(eff.objects.some((o) => o.name === 'HS3')).toBe(false);
    const added = eff.objects.find((o) => o.name === 'BOT1');
    expect(added).toMatchObject({ team: 'team2', type: 'spaceShipRespawn', model: 'Fighter3' });
    expect(eff.objects.some((o) => o.name === 'BOT2')).toBe(false);
    const hs2Action = eff.actions.find((a) => a.from === 'HS2');
    // AIBodyGuard follows the team's own base (team2 = AB after retag).
    expect(hs2Action).toEqual({ name: 'AIBodyGuard', from: 'HS2', to: 'AB' });
    expect(eff.actions.find((a) => a.from === 'HS3')).toBeUndefined();
    // AISpawnKiller targets the first enemy base (team1 = HB).
    expect(eff.actions.find((a) => a.from === 'BOT1')).toEqual({
      name: 'AISpawnKiller', from: 'BOT1', to: 'HB',
    });
    expect(eff.actions.find((a) => a.from === 'BOT2')).toBeUndefined();
    expect(eff.goals).toEqual(def.goals);
    expect(eff.description).toEqual(def.description);
  });

  it('gives unnamed bases synthetic names so AI targets resolve', () => {
    const raw = JSON.parse(readFileSync(join(process.cwd(), 'shared/assets/levels/kots-teams-easy.json'), 'utf8'));
    const def = { ...raw, key: 'kots-teams-easy' } as LevelDef;
    const roster = defaultRoster(def);
    const eff = effectiveLevelJson(def, roster);
    const bases = eff.objects.filter((o) => o.type === 'base');
    expect(bases.length).toBeGreaterThan(0);
    expect(bases.every((b) => !!b.name && b.name.startsWith('__base_'))).toBe(true);
  });
});
