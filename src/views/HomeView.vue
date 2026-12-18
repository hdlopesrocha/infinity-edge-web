<!-- Landing page shown at #/. It describes the game, links to the Android APK
     in GitHub Releases, and opens the Web version. The persistent GameCanvas
     mounted in App.vue keeps preloading every game asset behind this page, so
     the Web version opens from a warm cache. The DOM chrome deliberately
     mirrors the in-game WebGL menus: translucent sharp panels over the live
     3D backdrop, Airstrike wordmark, DejaVu labels, cyan player accent, the
     original game icons/logo and the right-hand ACTIONS column. -->
<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue';
import { useRouter } from 'vue-router';
import { store } from '../game/store';
import { audio } from '../game/audio';
import { loadWordmarkFont } from '../game/fonts';
import {
  GITHUB_LATEST_APK_URL,
  GITHUB_RELEASES_URL,
  fetchLatestApkRelease,
  formatBytes,
  formatReleaseDate,
} from '../game/releases';
import type { ApkRelease } from '../game/releases';

const router = useRouter();
const releaseState = ref<'loading' | 'found' | 'none' | 'error'>('loading');
const release = ref<ApkRelease | null>(null);
const releaseMessage = ref('');
const fontReady = ref(false);
let cancelled = false;

const TEX_BASE = (import.meta.env.BASE_URL + 'assets/textures/').replace(/([^:])\/\//g, '$1/');
const tex = (name: string): string => TEX_BASE + name;

const features = [
  {
    icon: 'Fighter3_icon.png',
    title: '37_T flight & weapons',
    body: 'Per-axis steering, thrust throttle, cannons with lead preview, homing missiles, nitro, shields and repair add-ons.',
    swatches: false,
  },
  {
    icon: '_optionsIcon.png',
    title: '10 team colours & party mode',
    body: 'Choose team colours, tune detail and view distance, toggle effects and let music drive the palette.',
    swatches: true,
  },
  {
    icon: '_multiPlayer.png',
    title: 'Multiplayer ready',
    body: 'Browser-hosted rooms over Nostr + WebRTC, plus a dedicated C++17 server with authoritative simulation and 30 Hz snapshots.',
    swatches: false,
  },
  {
    icon: 'Base_icon.png',
    title: 'Shared cross-platform core',
    body: 'The Web and native Android builds consume the same converted assets, config tables, shader algorithms and C++ simulation core.',
    swatches: false,
  },
];
const featureSwatches = ['#40e0d0', '#ff0000', '#4dd9ff', '#ff8ce6', '#ffd000', '#bfff00'];

const modes = [
  {
    name: 'Capture the Flag',
    icon: '_ctf.png',
    meta: 'Flag // 10v9',
    body: '10v9 fleet battles around radial bases. Steal the enemy flag, recover yours and destroy opposing ships to win.',
  },
  {
    name: 'Time Trial',
    icon: '_timeTrial.png',
    meta: 'Ring gates // Ghost',
    body: 'PEGASUS, LEO and DRACO courses of ring gates. Chase gold, silver and bronze times against your own ghost run.',
  },
  {
    name: 'King of the System',
    icon: '_kots.png',
    meta: 'Centre hold // Score',
    body: 'Fight for the centre of the arena. Hold the scoring region longer than every rival team or solo pilot.',
  },
  {
    name: 'Survival',
    icon: '_survival.png',
    meta: 'Waves // Last stand',
    body: 'Team or solo skirmishes against waves of hostile AI ships — stay alive, rack up kills and top the scoreboard.',
  },
];

const loadPercent = computed(() => {
  const l = store.loading;
  if (l.total <= 0) return 0;
  return Math.max(0, Math.min(100, Math.round((l.done / l.total) * 100)));
});
const loadLabel = computed(() => {
  const l = store.loading;
  if (!l.active && l.total === 0 && l.failed > 0) {
    return 'WebGL 2 is unavailable in this browser — the Web version cannot start here';
  }
  if (l.active) {
    return l.total > 0
      ? `Loading the Web version in the background… ${l.done} / ${l.total} assets`
      : 'Starting background preload of models, textures and levels…';
  }
  if (l.total > 0) return 'Web version preloaded — ready to play instantly';
  return 'Web version ready';
});

const downloadHref = computed(() => {
  if (releaseState.value === 'found' && release.value) return release.value.asset.downloadUrl;
  // Rate-limited API / transient lookup failure: the release workflow always
  // uploads the APK under this stable name, so the latest-release redirect is
  // still a direct download when a release exists.
  if (releaseState.value === 'error') return GITHUB_LATEST_APK_URL;
  return GITHUB_RELEASES_URL;
});
const downloadLabel = computed(() => {
  if (releaseState.value === 'loading') return 'Android APK · checking GitHub Releases…';
  if (releaseState.value === 'found' && release.value) {
    const size = formatBytes(release.value.asset.size);
    return size ? `Download Android APK (${size})` : 'Download Android APK';
  }
  if (releaseState.value === 'error') return 'Download Android APK';
  return 'Open GitHub Releases';
});
const releaseDetail = computed(() => {
  if (releaseState.value === 'found' && release.value) {
    const r = release.value;
    const parts = [r.tagName ? `Latest release ${r.tagName}` : 'Latest GitHub release'];
    if (r.asset.name) parts.push(r.asset.name);
    const date = formatReleaseDate(r.publishedAt);
    if (date) parts.push(date);
    if (r.prerelease) parts.push('pre-release');
    return parts.join(' · ');
  }
  if (releaseState.value === 'error') {
    return `${releaseMessage.value} — using the latest release APK download link directly.`;
  }
  if (releaseState.value === 'none') {
    return `${releaseMessage.value} — the GitHub Releases page lists any published APK.`;
  }
  return 'Looking up the latest APK asset on GitHub Releases…';
});
const versionLabel = computed(() => release.value?.tagName?.replace(/^v/, '') || '1.1.33');

function scrollToSection(id: string): void {
  document.getElementById(id)?.scrollIntoView({ behavior: 'smooth', block: 'start' });
}

function openWeb(): void {
  audio.unlock();
  void router.push('/play');
}

onMounted(() => {
  void loadWordmarkFont().then((ok) => { if (!cancelled) fontReady.value = ok; });
  void fetchLatestApkRelease().then((res) => {
    if (cancelled) return;
    if (res.state === 'found') {
      releaseState.value = 'found';
      release.value = res.release;
    } else {
      releaseState.value = res.state;
      releaseMessage.value = res.message;
    }
  });
});
onBeforeUnmount(() => { cancelled = true; });
</script>

<template>
  <div class="home-page" :class="{ 'font-ready': fontReady }" data-testid="home-page">
    <div class="home-scrim" aria-hidden="true"></div>

    <div class="home-frame">
      <header class="home-nav">
        <a class="home-brand" href="#/" aria-label="Infinity Edge home" @click.prevent="router.push('/')">
          <img class="home-brand-logo" :src="tex('_gameLogo.png')" alt="Infinity Edge" />
        </a>
        <nav class="home-links" aria-label="Main">
          <a href="#overview" @click.prevent="scrollToSection('overview')">Overview</a>
          <a href="#modes" @click.prevent="scrollToSection('modes')">Game modes</a>
          <a href="#android" @click.prevent="scrollToSection('android')">Android</a>
          <a :href="GITHUB_RELEASES_URL" target="_blank" rel="noopener noreferrer">Releases</a>
        </nav>
        <span class="home-nav-tag">v{{ versionLabel }} // web</span>
      </header>

      <div class="home-body">
        <div class="home-content">
          <main class="home-main">
            <section class="hero" aria-labelledby="home-title">
              <div class="hero-copy">
                <p class="eyebrow">
                  <span class="eyebrow-tick" aria-hidden="true"></span>
                  3D space combat // WebGL 2 + native Android
                </p>
                <h1 id="home-title" class="home-title">INFINITY EDGE</h1>
                <p class="lead">
                  Fly a fighter through a living asteroid field, capture the enemy flag, race the clock
                  through ring gates and hold the system centre against AI fleets. Infinity Edge is a
                  fast arcade space-combat game rebuilt from the 2013 XNA original for the browser and
                  as a native Android app.
                </p>
                <div class="hero-actions">
                  <button
                    class="btn primary"
                    type="button"
                    data-testid="open-web"
                    :style="{ backgroundImage: `url(${tex('_menubtn.png')})` }"
                    @click="openWeb"
                  >
                    Open Web Version
                  </button>
                  <a
                    class="btn secondary"
                    :href="downloadHref"
                    data-testid="download-apk"
                    target="_blank"
                    rel="noopener noreferrer"
                    :download="releaseState === 'found' ? release?.asset.name : undefined"
                  >
                    <span class="btn-mark" aria-hidden="true">↓</span>{{ downloadLabel }}
                  </a>
                </div>
                <p class="release-note" data-testid="release-detail">{{ releaseDetail }}</p>
              </div>

              <aside class="hero-art" aria-hidden="true">
                <div class="holo-card">
                  <div class="holo-head">
                    <span>Mission briefing</span>
                    <span class="holo-live"><i></i>Linked</span>
                  </div>
                  <div class="holo-hex" :style="{ backgroundImage: `url(${tex('_hexagon.png')})` }"></div>
                  <div class="holo-id">
                    <div class="holo-portrait">
                      <img :src="tex('Fighter3_icon.png')" alt="" />
                    </div>
                    <div class="holo-copy">
                      <span class="holo-class">Pegasus-class fighter</span>
                      <strong>Fighter // 37_T</strong>
                    </div>
                  </div>
                  <div class="holo-stats">
                    <div><span>Speed</span><b>64</b></div>
                    <div><span>Homing</span><b>2</b></div>
                    <div><span>Hull</span><b>3</b></div>
                  </div>
                  <div class="holo-controls">
                    <div class="holo-control"><img :src="tex('_aim.png')" alt="" /><span>Aim</span></div>
                    <div class="holo-control"><img :src="tex('_fireButton.png')" alt="" /><span>Fire</span></div>
                    <div class="holo-control"><img :src="tex('_fireButtonHM.png')" alt="" /><span>Homing</span></div>
                    <div class="holo-control"><img :src="tex('_nitro.png')" alt="" /><span>Nitro</span></div>
                  </div>
                  <div class="holo-footer">
                    <div class="holo-modes">
                      <img v-for="m in modes" :key="m.name" :src="tex(m.icon)" alt="" />
                    </div>
                    <span>4 modes // 26 levels</span>
                  </div>
                </div>
              </aside>
            </section>

            <section id="overview" class="section overview">
              <div class="section-head">
                <span class="section-index">01 // Overview</span>
                <h2>Arcade space combat, rebuilt with care</h2>
              </div>
              <div class="overview-grid">
                <p>
                  Infinity Edge distils 37_T’s original flight model and weapons into quick, readable
                  battles: steer with a virtual stick or keyboard, manage thrust and throttle, fire
                  cannons, launch homing missiles and trigger nitro boosts. Collect add-ons for repairs,
                  shields, extra homing missiles and nitro, and use the asteroid field as cover.
                </p>
                <p>
                  The Web version runs entirely in your browser with raw WebGL 2 rendering: 29 converted
                  ship, asteroid, station and sky models, 26 levels, procedural Perlin smoke, volumetric
                  engine flares, additive glow shells, motion blur, lens flare and a focus-veil post
                  chain. Menus, the HUD and the multiplayer lobby are painted straight into the game
                  frame.
                </p>
              </div>
              <ul class="feature-grid">
                <li v-for="f in features" :key="f.title">
                  <div class="feature-icon"><img :src="tex(f.icon)" alt="" /></div>
                  <div class="feature-copy">
                    <strong>{{ f.title }}</strong>
                    <span>{{ f.body }}</span>
                    <div v-if="f.swatches" class="swatches" aria-hidden="true">
                      <i v-for="c in featureSwatches" :key="c" :style="{ background: c }"></i>
                    </div>
                  </div>
                </li>
              </ul>
            </section>

            <section id="modes" class="section">
              <div class="section-head">
                <span class="section-index">02 // Game modes</span>
                <h2>Choose your engagement</h2>
              </div>
              <div class="mode-grid">
                <article v-for="m in modes" :key="m.name" class="mode-card">
                  <div class="mode-card-head">
                    <div class="mode-icon"><img :src="tex(m.icon)" alt="" /></div>
                    <span class="mode-meta">{{ m.meta }}</span>
                  </div>
                  <h3>{{ m.name }}</h3>
                  <p>{{ m.body }}</p>
                </article>
              </div>
            </section>

            <section id="android" class="section android-section">
              <div class="android-card">
                <div class="android-copy">
                  <p class="eyebrow">
                    <span class="eyebrow-tick" aria-hidden="true"></span>
                    Native Android build // Vulkan
                  </p>
                  <h2>Infinity Edge for Android</h2>
                  <p>
                    The native app uses Kotlin with Android GameActivity, a C++17 NDK engine and a
                    Vulkan renderer driven by the shared simulation core — no WebView. Download the
                    latest APK from GitHub Releases, allow installation from unknown sources when your
                    device asks, and launch it from your app drawer.
                  </p>
                  <ul class="android-notes">
                    <li>Android 8.0+ (API 26) and a Vulkan-capable GPU required</li>
                    <li>Touch controls: left virtual stick, right-side fire / homing / nitro zones</li>
                    <li>Same models, levels, textures and balance data as the Web version</li>
                  </ul>
                  <div class="hero-actions">
                    <a
                      class="btn secondary"
                      :href="downloadHref"
                      target="_blank"
                      rel="noopener noreferrer"
                      :download="releaseState === 'found' ? release?.asset.name : undefined"
                    >
                      <span class="btn-mark" aria-hidden="true">↓</span>{{ downloadLabel }}
                    </a>
                    <a class="btn ghost" :href="GITHUB_RELEASES_URL" target="_blank" rel="noopener noreferrer">
                      Browse all releases
                    </a>
                  </div>
                </div>
                <div class="android-emblem" aria-hidden="true">
                  <div class="emblem-hex" :style="{ backgroundImage: `url(${tex('_hexagon.png')})` }"></div>
                  <img class="emblem-ship" :src="tex('Fighter3_icon.png')" alt="" />
                  <span class="emblem-title">Android APK</span>
                  <small>Vulkan // API 26+</small>
                </div>
              </div>
            </section>
          </main>

          <footer class="home-footer">
            <span>Infinity Edge {{ versionLabel }} · rebuilt from InfinityEdge3D 3.7</span>
            <a :href="GITHUB_RELEASES_URL" target="_blank" rel="noopener noreferrer">GitHub releases</a>
          </footer>
        </div>

        <aside class="action-rail" aria-label="Quick navigation and status">
          <div class="rail-head">Actions</div>
          <a class="rail-tile" href="#overview" @click.prevent="scrollToSection('overview')"><span>01</span>Overview</a>
          <a class="rail-tile" href="#modes" @click.prevent="scrollToSection('modes')"><span>02</span>Game modes</a>
          <a class="rail-tile" href="#android" @click.prevent="scrollToSection('android')"><span>03</span>Android</a>
          <a class="rail-tile" :href="GITHUB_RELEASES_URL" target="_blank" rel="noopener noreferrer"><span>04</span>Releases</a>
          <a class="rail-tile rail-play" href="#play" @click.prevent="openWeb"><span>▶</span>Open Web</a>
          <div class="rail-spacer"></div>
          <div class="rail-status" data-testid="background-load" aria-live="polite">
            <div class="rail-status-head">
              <span class="preload-dot" :class="{ ready: !store.loading.active }"></span>
              <span>Web build</span>
            </div>
            <p>{{ loadLabel }}</p>
            <div class="preload-bar" aria-hidden="true">
              <i :style="{ width: loadPercent + '%' }"></i>
            </div>
            <small>{{ loadPercent }}% // {{ store.loading.done }} / {{ store.loading.total || '…' }}</small>
          </div>
        </aside>
      </div>
    </div>
  </div>
</template>

<style scoped>
/* Game chrome palette (matches shared WebGL menu painting): sharp translucent
   panels, thin hairlines, DejaVu Sans labels, cyan player accent and the
   original Airstrike wordmark. The live GameCanvas scene shows through the
   same 0.42 scrim used by the in-game menus. */
.home-page {
  --game-accent: #7fe8d8;
  --game-accent-soft: rgba(127, 232, 216, 0.45);
  --game-accent-faint: rgba(127, 232, 216, 0.24);
  --game-panel: rgba(8, 12, 20, 0.64);
  --game-panel-solid: rgba(7, 13, 21, 0.78);
  --game-border: rgba(255, 255, 255, 0.12);
  --game-line: rgba(255, 255, 255, 0.10);
  --game-muted: rgba(255, 255, 255, 0.68);
  --game-faint: rgba(255, 255, 255, 0.45);
  position: absolute;
  inset: 0;
  overflow-y: auto;
  overflow-x: hidden;
  pointer-events: auto;
  touch-action: pan-y;
  color: #fff;
  background: transparent;
  font-family: 'DejaVu Sans', 'Segoe UI', Verdana, sans-serif;
  -webkit-overflow-scrolling: touch;
  scrollbar-color: rgba(127, 232, 216, 0.35) rgba(4, 8, 14, 0.45);
  scrollbar-width: thin;
}
.home-page::-webkit-scrollbar { width: 8px; }
.home-page::-webkit-scrollbar-track { background: rgba(4, 8, 14, 0.45); }
.home-page::-webkit-scrollbar-thumb { background: rgba(127, 232, 216, 0.3); border: 1px solid rgba(127, 232, 216, 0.45); }
.home-scrim {
  position: fixed;
  inset: 0;
  z-index: 0;
  pointer-events: none;
  background:
    radial-gradient(900px 600px at 78% 12%, rgba(127, 232, 216, 0.06), transparent 64%),
    rgba(4, 8, 14, 0.42);
}
.home-frame {
  position: relative;
  z-index: 1;
  width: 100%;
  max-width: 1280px;
  min-height: 100%;
  margin: 0 auto;
  display: flex;
  flex-direction: column;
  border-left: 1px solid rgba(255, 255, 255, 0.08);
  border-right: 1px solid rgba(255, 255, 255, 0.08);
}
.home-nav {
  position: sticky;
  top: 0;
  z-index: 10;
  min-height: 64px;
  padding: 8px 20px;
  display: flex;
  align-items: center;
  gap: 24px;
  background: rgba(4, 8, 14, 0.82);
  border-bottom: 1px solid var(--game-line);
  backdrop-filter: blur(3px);
  -webkit-backdrop-filter: blur(3px);
}
.home-brand {
  display: inline-flex;
  align-items: center;
  flex: 0 0 auto;
  text-decoration: none;
}
.home-brand-logo {
  display: block;
  height: 52px;
  width: auto;
  filter: drop-shadow(0 0 14px rgba(127, 232, 216, 0.2));
}
.home-links {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 22px;
  margin-left: 12px;
  font-size: 11px;
  font-weight: 700;
  letter-spacing: 0.12em;
  text-transform: uppercase;
}
.home-links a {
  position: relative;
  padding: 6px 0;
  color: rgba(255, 255, 255, 0.68);
  text-decoration: none;
  transition: color 120ms ease;
}
.home-links a::after {
  content: '';
  position: absolute;
  left: 0;
  right: 0;
  bottom: 0;
  height: 1px;
  background: var(--game-accent);
  transform: scaleX(0);
  transform-origin: left;
  transition: transform 120ms ease;
}
.home-links a:hover, .home-footer a:hover { color: var(--game-accent); }
.home-links a:hover::after { transform: scaleX(1); }
.home-nav-tag {
  margin-left: auto;
  color: rgba(127, 232, 216, 0.62);
  font-size: 10px;
  font-weight: 700;
  letter-spacing: 0.12em;
  text-transform: uppercase;
  white-space: nowrap;
}
.home-body {
  flex: 1;
  display: grid;
  grid-template-columns: minmax(0, 1fr) 196px;
  align-items: start;
}
.home-content {
  min-width: 0;
  background: var(--game-panel);
}
.hero {
  display: grid;
  grid-template-columns: minmax(0, 1.25fr) minmax(250px, 0.75fr);
  align-items: center;
  gap: 30px;
  padding: 32px 28px 34px;
}
.eyebrow {
  margin: 0 0 14px;
  display: flex;
  align-items: center;
  gap: 9px;
  color: var(--game-accent);
  font-size: 10.5px;
  font-weight: 700;
  letter-spacing: 0.14em;
  text-transform: uppercase;
}
.eyebrow-tick {
  width: 16px;
  height: 1px;
  flex: 0 0 auto;
  background: var(--game-accent);
  opacity: 0.75;
}
.home-title {
  margin: 0 0 16px;
  max-width: 580px;
  font-family: Airstrike, 'DejaVu Sans', Verdana, sans-serif;
  font-size: clamp(46px, 6vw, 72px);
  line-height: 0.92;
  letter-spacing: 0.04em;
  font-weight: 400;
  color: #f4fbfc;
  text-shadow: 0 0 28px rgba(127, 232, 216, 0.28);
}
.home-page:not(.font-ready) .home-title {
  font-family: 'DejaVu Sans', Verdana, sans-serif;
  font-weight: 800;
  letter-spacing: 0.06em;
}
.lead {
  margin: 0 0 22px;
  max-width: 580px;
  color: rgba(255, 255, 255, 0.76);
  font-size: 13.5px;
  line-height: 1.75;
}
.hero-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 10px;
  align-items: center;
}
.btn {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 8px;
  min-height: 46px;
  padding: 0 20px;
  border: 1px solid transparent;
  border-radius: 0;
  background-color: transparent;
  background-repeat: no-repeat;
  background-size: 100% 100%;
  font-family: inherit;
  font-size: 12px;
  font-weight: 800;
  letter-spacing: 0.08em;
  text-transform: uppercase;
  text-decoration: none;
  cursor: pointer;
  pointer-events: auto;
  transition: background-color 120ms ease, border-color 120ms ease, color 120ms ease, filter 120ms ease;
}
.btn:hover { filter: brightness(1.06); }
.btn:focus-visible { outline: 2px solid var(--game-accent); outline-offset: 2px; }
.btn.primary {
  color: #061017;
  border-color: rgba(127, 232, 216, 0.55);
  text-shadow: none;
}
.btn.secondary {
  color: var(--game-accent);
  background: rgba(10, 14, 22, 0.74);
  border-color: var(--game-accent-soft);
}
.btn.secondary:hover { background: rgba(127, 232, 216, 0.14); border-color: var(--game-accent); }
.btn.ghost {
  color: rgba(255, 255, 255, 0.76);
  border-color: rgba(255, 255, 255, 0.18);
  background: rgba(4, 8, 14, 0.4);
}
.btn.ghost:hover { color: var(--game-accent); border-color: var(--game-accent-soft); }
.btn-mark { font-size: 14px; line-height: 1; }
.release-note {
  margin: 11px 0 0;
  min-height: 16px;
  color: rgba(255, 255, 255, 0.46);
  font-size: 10.5px;
  letter-spacing: 0.03em;
  line-height: 1.5;
}
.hero-art {
  min-width: 0;
}
.holo-card {
  position: relative;
  overflow: hidden;
  padding: 14px 14px 12px;
  border: 1px solid var(--game-accent-soft);
  background: rgba(7, 13, 21, 0.8);
  box-shadow: inset 0 0 0 1px rgba(255, 255, 255, 0.04);
}
.holo-card::before, .holo-card::after {
  content: '';
  position: absolute;
  width: 12px;
  height: 12px;
  pointer-events: none;
}
.holo-card::before { top: 4px; left: 4px; border-top: 1px solid var(--game-accent); border-left: 1px solid var(--game-accent); opacity: 0.6; }
.holo-card::after { bottom: 4px; right: 4px; border-bottom: 1px solid var(--game-accent); border-right: 1px solid var(--game-accent); opacity: 0.6; }
.holo-hex {
  position: absolute;
  inset: 0;
  background-size: 76px 76px;
  background-position: center;
  opacity: 0.1;
  pointer-events: none;
}
.holo-head, .holo-id, .holo-stats, .holo-controls, .holo-footer { position: relative; z-index: 1; }
.holo-head {
  display: flex;
  justify-content: space-between;
  align-items: center;
  padding-bottom: 9px;
  margin-bottom: 12px;
  border-bottom: 1px solid var(--game-border);
  color: var(--game-accent);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.14em;
  text-transform: uppercase;
}
.holo-live {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  color: rgba(255, 255, 255, 0.58);
  font-size: 8.5px;
  letter-spacing: 0.1em;
}
.holo-live i {
  width: 5px;
  height: 5px;
  background: var(--game-accent);
  box-shadow: 0 0 8px var(--game-accent);
}
.holo-id {
  display: flex;
  align-items: center;
  gap: 12px;
  margin-bottom: 12px;
}
.holo-portrait {
  width: 70px;
  height: 70px;
  flex: 0 0 auto;
  display: flex;
  align-items: center;
  justify-content: center;
  border: 1px solid var(--game-accent-faint);
  background: rgba(0, 0, 0, 0.28);
}
.holo-portrait img {
  width: 44px;
  height: 44px;
  object-fit: contain;
  image-rendering: pixelated;
  filter: drop-shadow(0 0 10px rgba(127, 232, 216, 0.35));
}
.holo-copy { min-width: 0; }
.holo-class {
  display: block;
  margin-bottom: 4px;
  color: rgba(255, 255, 255, 0.5);
  font-size: 9px;
  letter-spacing: 0.12em;
  text-transform: uppercase;
}
.holo-copy strong {
  color: #f2fbfa;
  font-size: 13px;
  font-weight: 700;
  letter-spacing: 0.04em;
}
.holo-stats {
  display: grid;
  grid-template-columns: repeat(3, 1fr);
  gap: 6px;
  margin-bottom: 12px;
}
.holo-stats div {
  padding: 6px 7px;
  border: 1px solid var(--game-border);
  background: rgba(0, 0, 0, 0.2);
}
.holo-stats span {
  display: block;
  margin-bottom: 2px;
  color: rgba(255, 255, 255, 0.48);
  font-size: 8px;
  letter-spacing: 0.1em;
  text-transform: uppercase;
}
.holo-stats b {
  color: var(--game-accent);
  font-size: 15px;
  font-weight: 700;
  line-height: 1;
}
.holo-controls {
  display: grid;
  grid-template-columns: repeat(4, 1fr);
  gap: 5px;
  margin-bottom: 11px;
}
.holo-control {
  min-height: 58px;
  padding: 6px 3px 5px;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 3px;
  border: 1px solid var(--game-border);
  background: rgba(0, 0, 0, 0.22);
}
.holo-control img {
  width: 26px;
  height: 26px;
  object-fit: contain;
  opacity: 0.9;
}
.holo-control span {
  color: rgba(255, 255, 255, 0.55);
  font-size: 7.5px;
  letter-spacing: 0.08em;
  text-transform: uppercase;
}
.holo-footer {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
  padding-top: 9px;
  border-top: 1px solid var(--game-border);
  color: rgba(255, 255, 255, 0.45);
  font-size: 8px;
  letter-spacing: 0.08em;
  text-transform: uppercase;
  white-space: nowrap;
}
.holo-modes { display: flex; align-items: center; gap: 7px; }
.holo-modes img { width: 16px; height: 16px; object-fit: contain; opacity: 0.7; }
.section {
  padding: 26px 28px 30px;
  border-top: 1px solid var(--game-line);
}
.section-head { margin-bottom: 15px; }
.section-index {
  display: block;
  margin-bottom: 5px;
  color: rgba(127, 232, 216, 0.72);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.14em;
  text-transform: uppercase;
}
.section h2 {
  margin: 0;
  color: #fff;
  font-size: clamp(18px, 2vw, 22px);
  font-weight: 700;
  letter-spacing: 0.05em;
  line-height: 1.25;
  text-transform: uppercase;
}
.overview-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 24px;
  color: rgba(255, 255, 255, 0.72);
  font-size: 13px;
  line-height: 1.75;
}
.overview-grid p { margin: 0; }
.feature-grid {
  list-style: none;
  margin: 22px 0 0;
  padding: 0;
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 10px;
}
.feature-grid li {
  display: flex;
  align-items: flex-start;
  gap: 11px;
  padding: 13px 12px;
  border: 1px solid var(--game-border);
  background: rgba(7, 13, 21, 0.72);
  transition: border-color 120ms ease, background 120ms ease;
}
.feature-grid li:hover {
  border-color: var(--game-accent-soft);
  background: rgba(10, 18, 27, 0.84);
}
.feature-icon {
  width: 32px;
  height: 32px;
  flex: 0 0 auto;
  display: flex;
  align-items: center;
  justify-content: center;
  border: 1px solid var(--game-border);
  background: rgba(0, 0, 0, 0.25);
}
.feature-icon img {
  width: 22px;
  height: 22px;
  object-fit: contain;
  opacity: 0.88;
}
.feature-copy { min-width: 0; }
.feature-copy strong {
  display: block;
  margin-bottom: 5px;
  color: #eaf8f6;
  font-size: 11.5px;
  font-weight: 700;
  letter-spacing: 0.04em;
  line-height: 1.35;
  text-transform: uppercase;
}
.feature-copy span {
  display: block;
  color: rgba(255, 255, 255, 0.6);
  font-size: 11px;
  line-height: 1.55;
}
.swatches {
  display: flex;
  gap: 3px;
  margin-top: 8px;
}
.swatches i {
  display: block;
  width: 12px;
  height: 6px;
  border: 1px solid rgba(255, 255, 255, 0.18);
}
.mode-grid {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 10px;
}
.mode-card {
  display: flex;
  flex-direction: column;
  padding: 15px 14px 16px;
  border: 1px solid var(--game-border);
  background: rgba(7, 13, 21, 0.72);
  transition: border-color 120ms ease, background 120ms ease;
}
.mode-card:hover {
  border-color: var(--game-accent-soft);
  background: rgba(10, 18, 27, 0.84);
}
.mode-card-head {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 8px;
  margin-bottom: 12px;
}
.mode-icon {
  width: 44px;
  height: 44px;
  display: flex;
  align-items: center;
  justify-content: center;
  border: 1px solid var(--game-accent-faint);
  background: rgba(0, 0, 0, 0.25);
}
.mode-icon img {
  width: 32px;
  height: 32px;
  object-fit: contain;
  opacity: 0.9;
  filter: drop-shadow(0 0 8px rgba(127, 232, 216, 0.22));
}
.mode-meta {
  padding-top: 2px;
  color: rgba(127, 232, 216, 0.62);
  font-size: 8px;
  font-weight: 700;
  letter-spacing: 0.09em;
  line-height: 1.5;
  text-align: right;
  text-transform: uppercase;
}
.mode-card h3 {
  margin: 0 0 7px;
  color: var(--game-accent);
  font-size: 12.5px;
  font-weight: 700;
  letter-spacing: 0.06em;
  line-height: 1.3;
  text-transform: uppercase;
}
.mode-card p {
  margin: 0;
  color: rgba(255, 255, 255, 0.66);
  font-size: 11.5px;
  line-height: 1.6;
}
.android-card {
  display: grid;
  grid-template-columns: minmax(0, 1fr) 190px;
  gap: 22px;
  align-items: center;
  padding: 20px;
  border: 1px solid rgba(127, 232, 216, 0.25);
  background: rgba(8, 15, 24, 0.74);
}
.android-copy h2 {
  margin: 0 0 10px;
  color: #fff;
  font-size: clamp(18px, 2vw, 22px);
  letter-spacing: 0.05em;
  line-height: 1.25;
  text-transform: uppercase;
}
.android-copy p:not(.eyebrow) {
  margin: 0 0 12px;
  color: rgba(255, 255, 255, 0.7);
  font-size: 12.5px;
  line-height: 1.7;
}
.android-notes {
  list-style: none;
  margin: 0 0 16px;
  padding: 0;
  color: rgba(255, 255, 255, 0.6);
  font-size: 11.5px;
  line-height: 1.8;
}
.android-notes li { position: relative; padding-left: 18px; }
.android-notes li::before {
  content: '//';
  position: absolute;
  left: 0;
  top: 0;
  color: rgba(127, 232, 216, 0.68);
  font-size: 9px;
  font-weight: 700;
}
.android-emblem {
  position: relative;
  overflow: hidden;
  min-height: 164px;
  padding: 12px;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 6px;
  border: 1px solid var(--game-accent-faint);
  background: rgba(4, 8, 14, 0.68);
  text-align: center;
}
.emblem-hex {
  position: absolute;
  inset: 0;
  background-size: 92px 92px;
  background-position: center;
  opacity: 0.14;
  pointer-events: none;
}
.emblem-ship {
  position: relative;
  z-index: 1;
  width: 58px;
  height: 58px;
  object-fit: contain;
  image-rendering: pixelated;
  filter: drop-shadow(0 0 12px rgba(127, 232, 216, 0.45));
}
.emblem-title {
  position: relative;
  z-index: 1;
  color: var(--game-accent);
  font-size: 11px;
  font-weight: 700;
  letter-spacing: 0.12em;
  text-transform: uppercase;
}
.android-emblem small {
  position: relative;
  z-index: 1;
  color: rgba(255, 255, 255, 0.48);
  font-size: 9px;
  letter-spacing: 0.08em;
  text-transform: uppercase;
}
.home-footer {
  display: flex;
  flex-wrap: wrap;
  justify-content: space-between;
  gap: 12px;
  padding: 14px 28px;
  border-top: 1px solid var(--game-line);
  color: rgba(255, 255, 255, 0.42);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.08em;
  text-transform: uppercase;
}
.home-footer a {
  color: rgba(127, 232, 216, 0.68);
  text-decoration: none;
  transition: color 120ms ease;
}
.action-rail {
  position: sticky;
  top: 64px;
  align-self: start;
  height: calc(100vh - 64px);
  max-height: calc(100vh - 64px);
  overflow-y: auto;
  padding: 12px 10px;
  display: flex;
  flex-direction: column;
  gap: 8px;
  background: rgba(6, 10, 16, 0.55);
  border-left: 1px solid var(--game-line);
  scrollbar-width: none;
}
.action-rail::-webkit-scrollbar { display: none; }
.rail-head {
  padding: 4px 4px 5px;
  color: rgba(127, 232, 216, 0.58);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.14em;
  text-transform: uppercase;
}
.rail-tile {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 13px 10px;
  border: 1px solid var(--game-accent-faint);
  background: rgba(10, 14, 22, 0.72);
  color: rgba(127, 232, 216, 0.92);
  font-size: 10.5px;
  font-weight: 700;
  letter-spacing: 0.08em;
  line-height: 1.35;
  text-decoration: none;
  text-transform: uppercase;
  transition: background 120ms ease, border-color 120ms ease, color 120ms ease;
}
.rail-tile span {
  flex: 0 0 auto;
  color: rgba(255, 255, 255, 0.36);
  font-size: 9px;
  letter-spacing: 0.04em;
}
.rail-tile:hover {
  background: rgba(127, 232, 216, 0.14);
  border-color: var(--game-accent-soft);
  color: #c4f8f1;
}
.rail-tile.rail-play {
  border-color: var(--game-accent-soft);
  background: rgba(127, 232, 216, 0.1);
}
.rail-play span { color: var(--game-accent); }
.rail-spacer { flex: 1 1 auto; min-height: 8px; }
.rail-status {
  padding: 9px 9px 11px;
  border: 1px solid var(--game-border);
  background: rgba(4, 8, 14, 0.68);
}
.rail-status-head {
  display: flex;
  align-items: center;
  gap: 7px;
  color: rgba(255, 255, 255, 0.82);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.12em;
  text-transform: uppercase;
}
.preload-dot {
  width: 6px;
  height: 6px;
  flex: 0 0 auto;
  background: #ffcc55;
  box-shadow: 0 0 8px rgba(255, 204, 85, 0.55);
  animation: pulse 1.2s ease-in-out infinite alternate;
}
.preload-dot.ready {
  background: var(--game-accent);
  box-shadow: 0 0 8px rgba(127, 232, 216, 0.6);
  animation: none;
}
@keyframes pulse { from { opacity: 0.45; } to { opacity: 1; } }
.rail-status p {
  margin: 8px 0 8px;
  color: rgba(255, 255, 255, 0.6);
  font-size: 10px;
  line-height: 1.5;
}
.preload-bar {
  height: 6px;
  overflow: hidden;
  background: rgba(255, 255, 255, 0.14);
}
.preload-bar i {
  display: block;
  height: 100%;
  background: var(--game-accent);
  transition: width 200ms ease;
}
.rail-status small {
  display: block;
  margin-top: 6px;
  color: rgba(255, 255, 255, 0.4);
  font-size: 8.5px;
  letter-spacing: 0.06em;
  text-transform: uppercase;
}

@media (max-width: 1080px) {
  .home-body { grid-template-columns: minmax(0, 1fr) 174px; }
  .hero { gap: 22px; padding: 26px 22px 28px; }
  .section { padding: 24px 22px 26px; }
  .feature-grid, .mode-grid { grid-template-columns: repeat(2, minmax(0, 1fr)); }
  .home-footer { padding: 13px 22px; }
}
@media (max-width: 860px) {
  .home-nav { min-height: 56px; padding: 6px 14px; }
  .home-brand-logo { height: 44px; }
  .home-links { display: none; }
  .home-body { display: flex; flex-direction: column; }
  .action-rail {
    order: -1;
    position: static;
    width: 100%;
    height: auto;
    max-height: none;
    overflow: visible;
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 8px;
    padding: 10px 12px;
    border-left: 0;
    border-bottom: 1px solid var(--game-line);
  }
  .rail-head { grid-column: 1 / -1; padding: 2px 2px 1px; }
  .rail-spacer { display: none; }
  .rail-status { grid-column: 1 / -1; }
  .rail-tile { padding: 11px 10px; }
  .hero { grid-template-columns: 1fr; gap: 20px; padding: 24px 18px 26px; }
  .hero-art { width: 100%; max-width: 400px; margin: 0 auto; }
  .section { padding: 22px 18px 24px; }
  .android-card { grid-template-columns: 1fr; }
  .android-emblem { min-height: 126px; }
  .home-footer { padding: 12px 18px; }
}
@media (max-width: 620px) {
  .home-nav-tag { font-size: 9px; }
  .home-brand-logo { height: 38px; }
  .overview-grid { grid-template-columns: 1fr; gap: 14px; }
  .feature-grid, .mode-grid { grid-template-columns: 1fr; }
  .btn { width: 100%; }
  .btn.primary { width: auto; min-width: 220px; padding: 0 40px; align-self: flex-start; }
  .hero-actions { align-items: stretch; }
  .android-card { padding: 15px; }
  .home-footer { flex-direction: column; gap: 8px; }
}
</style>
