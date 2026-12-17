// Shared static game metadata (ModelConfig/TextureConfig/TeamConfig/Engine
// voices). Data lives in shared/config/*.json so the Android native engine and
// the Web application read the same source (see docs/ANDROID_MIGRATION_ARCHITECTURE.tex).

import gameplay from '../../shared/config/gameplay.json';
import graphics from '../../shared/config/graphics.json';
import audioCfg from '../../shared/config/audio.json';

export interface ModelCfg {
  name: string;
  detail: number;
  directory: string;
  engineFlares: [number, number, number][];
  colorFlares: [number, number, number][];
}

export const DEFAULT_SEED: number = gameplay.defaultSeed;

export const MODELS: ModelCfg[] = gameplay.models as ModelCfg[];

/**
 * The three original skyspheres (Sky1/2/3) were the same artwork with a hue
 * rotation. Levels keep their original sky name in the level JSON; that name
 * now picks the hue/saturation/brightness applied to the single Sky1 texture.
 * Values were measured against the original textures (RMSE < 0.002):
 *   Sky1 blue, Sky2 green (hue -73.8°), Sky3 red (hue +168.2°).
 */
export const SKY_HSB: Record<string, [number, number, number]> =
  graphics.skyHsb as unknown as Record<string, [number, number, number]>;

export const TEXTURES: Record<string, string> = graphics.textures as Record<string, string>;

export interface TeamCfg {
  name: string;
  color: [number, number, number];
}

export const TEAMS: TeamCfg[] = gameplay.teams as TeamCfg[];

/** The four team ids the skirmish bot setup can assign bots to. */
export const SKIRMISH_TEAMS: readonly string[] = gameplay.skirmishTeams;

export const VOICES: { field: string; file: string; text: string }[] = audioCfg.voices;

export const SFX: string[] = audioCfg.sfx;
