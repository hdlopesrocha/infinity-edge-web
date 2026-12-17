<!-- Landing page shown at #/. It describes the game, links to the Android APK
     in GitHub Releases, and opens the Web version. The persistent GameCanvas
     mounted in App.vue keeps preloading every game asset behind this page, so
     the Web version opens from a warm cache. -->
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
    <div class="home-bg" aria-hidden="true"></div>

    <header class="home-nav">
      <a class="home-brand" href="#/" @click.prevent="router.push('/')">INFINITY EDGE</a>
      <nav class="home-links" aria-label="Main">
        <a href="#overview">Overview</a>
        <a href="#modes">Modes</a>
        <a href="#android">Android</a>
        <a :href="GITHUB_RELEASES_URL" target="_blank" rel="noopener noreferrer">GitHub Releases</a>
      </nav>
    </header>

    <main class="home-main">
      <section class="hero" aria-labelledby="home-title">
        <div class="hero-copy">
          <p class="eyebrow">3D space combat · WebGL 2 · native Android</p>
          <h1 id="home-title" class="home-title">INFINITY EDGE</h1>
          <p class="lead">
            Fly a fighter through a living asteroid field, capture the enemy flag, race the clock
            through ring gates and hold the system centre against AI fleets. Infinity Edge is a
            fast arcade space-combat game rebuilt from the 2013 XNA original for the browser and
            as a native Android app.
          </p>
          <div class="hero-actions">
            <button class="btn primary" type="button" data-testid="open-web" @click="openWeb">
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
              {{ downloadLabel }}
            </a>
          </div>
          <p class="release-note" data-testid="release-detail">{{ releaseDetail }}</p>
          <div class="preload-card" data-testid="background-load" aria-live="polite">
            <div class="preload-head">
              <span class="preload-dot" :class="{ ready: !store.loading.active }"></span>
              <span>{{ loadLabel }}</span>
            </div>
            <div class="preload-bar" aria-hidden="true">
              <i :style="{ width: loadPercent + '%' }"></i>
            </div>
          </div>
        </div>

        <div class="hero-art" aria-hidden="true">
          <div class="orbit orbit-a"></div>
          <div class="orbit orbit-b"></div>
          <div class="planet"></div>
          <div class="ship">▲</div>
          <span class="star s1"></span><span class="star s2"></span><span class="star s3"></span>
          <span class="star s4"></span><span class="star s5"></span><span class="star s6"></span>
        </div>
      </section>

      <section id="overview" class="section overview">
        <h2>Arcade space combat, rebuilt with care</h2>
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
          <li>
            <strong>37_T flight &amp; weapons</strong>
            <span>Per-axis steering, thrust throttle, cannons with lead preview, homing missiles, nitro, shields and repair add-ons.</span>
          </li>
          <li>
            <strong>10 team colours &amp; party mode</strong>
            <span>Choose team colours, tune detail and view distance, toggle effects and let music drive the palette.</span>
          </li>
          <li>
            <strong>Multiplayer ready</strong>
            <span>Browser-hosted rooms over Nostr + WebRTC, plus a dedicated C++17 server with authoritative simulation and 30 Hz snapshots.</span>
          </li>
          <li>
            <strong>Shared cross-platform core</strong>
            <span>The Web and native Android builds consume the same converted assets, config tables, shader algorithms and C++ simulation core.</span>
          </li>
        </ul>
      </section>

      <section id="modes" class="section">
        <h2>Game modes</h2>
        <div class="mode-grid">
          <article class="mode-card">
            <h3>Capture the Flag</h3>
            <p>10v9 fleet battles around radial bases. Steal the enemy flag, recover yours and destroy opposing ships to win.</p>
          </article>
          <article class="mode-card">
            <h3>Time Trial</h3>
            <p>PEGASUS, LEO and DRACO courses of ring gates. Chase gold, silver and bronze times against your own ghost run.</p>
          </article>
          <article class="mode-card">
            <h3>King of the System</h3>
            <p>Fight for the centre of the arena. Hold the scoring region longer than every rival team or solo pilot.</p>
          </article>
          <article class="mode-card">
            <h3>Survival</h3>
            <p>Team or solo skirmishes against waves of hostile AI ships — stay alive, rack up kills and top the scoreboard.</p>
          </article>
        </div>
      </section>

      <section id="android" class="section android-section">
        <div class="android-card">
          <div>
            <p class="eyebrow">Native Android build</p>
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
                {{ downloadLabel }}
              </a>
              <a class="btn ghost" :href="GITHUB_RELEASES_URL" target="_blank" rel="noopener noreferrer">
                Browse all releases
              </a>
            </div>
          </div>
          <div class="android-badge" aria-hidden="true">
            <span class="android-dot"></span>
            <span>ANDROID APK</span>
            <small>GitHub Releases</small>
          </div>
        </div>
      </section>
    </main>

    <footer class="home-footer">
      <span>Infinity Edge 1.0.1 · rebuilt from InfinityEdge3D 3.7</span>
      <a :href="GITHUB_RELEASES_URL" target="_blank" rel="noopener noreferrer">Releases</a>
    </footer>
  </div>
</template>

<style scoped>
.home-page {
  position: absolute;
  inset: 0;
  overflow-y: auto;
  overflow-x: hidden;
  pointer-events: auto;
  touch-action: pan-y;
  color: #eef4f7;
  background: #05070d;
  font-family: var(--font-ui);
  -webkit-overflow-scrolling: touch;
}
.home-bg {
  position: fixed;
  inset: 0;
  pointer-events: none;
  background:
    radial-gradient(900px 520px at 78% 12%, rgba(64, 224, 208, 0.16), transparent 62%),
    radial-gradient(700px 520px at 12% 86%, rgba(64, 120, 224, 0.14), transparent 60%),
    radial-gradient(2px 2px at 18% 24%, rgba(255,255,255,0.8), transparent 55%),
    radial-gradient(1.5px 1.5px at 72% 38%, rgba(255,255,255,0.7), transparent 55%),
    radial-gradient(1px 1px at 44% 72%, rgba(255,255,255,0.65), transparent 55%),
    radial-gradient(1.5px 1.5px at 88% 78%, rgba(255,255,255,0.55), transparent 55%),
    linear-gradient(160deg, #05070d 0%, #07121d 48%, #04060b 100%);
}
.home-nav {
  position: relative;
  z-index: 1;
  max-width: 1180px;
  margin: 0 auto;
  padding: 22px 24px 8px;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 16px;
}
.home-brand {
  color: #eef4f7;
  text-decoration: none;
  font-weight: 800;
  letter-spacing: 0.22em;
  font-size: 13px;
}
.home-links {
  display: flex;
  flex-wrap: wrap;
  gap: 18px;
  font-size: 13px;
}
.home-links a, .home-footer a {
  color: rgba(238, 244, 247, 0.72);
  text-decoration: none;
  transition: color 140ms ease;
}
.home-links a:hover, .home-footer a:hover { color: #7fe8d8; }
.home-main {
  position: relative;
  z-index: 1;
  max-width: 1180px;
  margin: 0 auto;
  padding: 26px 24px 48px;
}
.hero {
  display: grid;
  grid-template-columns: minmax(0, 1.35fr) minmax(240px, 0.65fr);
  align-items: center;
  gap: 40px;
  min-height: 480px;
  padding: 20px 0 42px;
}
.eyebrow {
  margin: 0 0 14px;
  color: #7fe8d8;
  font-size: 12px;
  font-weight: 700;
  letter-spacing: 0.2em;
  text-transform: uppercase;
}
.home-title {
  margin: 0 0 18px;
  font-family: Airstrike, 'DejaVu Sans', Verdana, sans-serif;
  font-size: clamp(44px, 8vw, 92px);
  line-height: 0.95;
  letter-spacing: 0.04em;
  font-weight: 400;
  color: #f4fbfc;
  text-shadow: 0 0 34px rgba(64, 224, 208, 0.35);
}
.home-page:not(.font-ready) .home-title {
  font-family: 'DejaVu Sans', Verdana, sans-serif;
  font-weight: 800;
  letter-spacing: 0.08em;
}
.lead {
  margin: 0 0 24px;
  max-width: 680px;
  color: rgba(238, 244, 247, 0.8);
  font-size: clamp(15px, 1.7vw, 18px);
  line-height: 1.65;
}
.hero-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 12px;
  align-items: center;
}
.btn {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  min-height: 48px;
  padding: 12px 22px;
  border-radius: 10px;
  border: 1px solid rgba(255, 255, 255, 0.16);
  font: inherit;
  font-size: 15px;
  font-weight: 700;
  letter-spacing: 0.02em;
  text-decoration: none;
  cursor: pointer;
  pointer-events: auto;
  transition: transform 140ms ease, filter 140ms ease, background 140ms ease, border-color 140ms ease;
}
.btn:hover { transform: translateY(-1px); filter: brightness(1.06); }
.btn:focus-visible { outline: 2px solid #7fe8d8; outline-offset: 3px; }
.btn.primary {
  color: #041114;
  background: linear-gradient(135deg, #8ff0e2, #3fd0c0);
  border-color: transparent;
  box-shadow: 0 12px 30px rgba(64, 224, 208, 0.24);
}
.btn.secondary {
  color: #dff8f4;
  background: rgba(7, 18, 29, 0.78);
  border-color: rgba(127, 232, 216, 0.45);
}
.btn.ghost {
  color: #dff8f4;
  background: transparent;
  border-color: rgba(255, 255, 255, 0.16);
}
.release-note {
  margin: 12px 0 0;
  min-height: 18px;
  color: rgba(238, 244, 247, 0.55);
  font-size: 12px;
  line-height: 1.5;
}
.preload-card {
  margin-top: 22px;
  max-width: 510px;
  padding: 12px 14px;
  border: 1px solid rgba(255, 255, 255, 0.1);
  border-radius: 10px;
  background: rgba(4, 10, 18, 0.62);
  backdrop-filter: blur(8px);
  -webkit-backdrop-filter: blur(8px);
}
.preload-head {
  display: flex;
  align-items: center;
  gap: 9px;
  color: rgba(238, 244, 247, 0.82);
  font-size: 12px;
}
.preload-dot {
  width: 8px;
  height: 8px;
  border-radius: 50%;
  flex: 0 0 auto;
  background: #ffcc55;
  box-shadow: 0 0 10px rgba(255, 204, 85, 0.6);
  animation: pulse 1.2s ease-in-out infinite alternate;
}
.preload-dot.ready {
  background: #7fe8d8;
  box-shadow: 0 0 10px rgba(127, 232, 216, 0.7);
  animation: none;
}
@keyframes pulse { from { opacity: 0.45; } to { opacity: 1; } }
.preload-bar {
  margin-top: 9px;
  height: 5px;
  border-radius: 999px;
  overflow: hidden;
  background: rgba(255, 255, 255, 0.1);
}
.preload-bar i {
  display: block;
  height: 100%;
  border-radius: inherit;
  background: linear-gradient(90deg, #3fd0c0, #9bf5ea);
  transition: width 220ms ease;
}
.hero-art {
  position: relative;
  height: 360px;
  min-width: 0;
}
.planet {
  position: absolute;
  left: 50%;
  top: 50%;
  width: 210px;
  height: 210px;
  transform: translate(-50%, -50%);
  border-radius: 50%;
  background:
    radial-gradient(circle at 32% 28%, rgba(160, 255, 244, 0.85), rgba(42, 150, 158, 0.85) 38%, rgba(8, 30, 46, 0.98) 72%);
  box-shadow: 0 0 70px rgba(64, 224, 208, 0.25), inset -24px -20px 50px rgba(0, 0, 0, 0.55);
  opacity: 0.9;
}
.orbit {
  position: absolute;
  left: 50%;
  top: 50%;
  border-radius: 50%;
  border: 1px solid rgba(127, 232, 216, 0.24);
  transform: translate(-50%, -50%) rotate(-18deg);
}
.orbit-a { width: 310px; height: 120px; }
.orbit-b { width: 360px; height: 190px; transform: translate(-50%, -50%) rotate(34deg); border-color: rgba(255,255,255,0.1); }
.ship {
  position: absolute;
  right: 12%;
  top: 22%;
  color: #eef4f7;
  font-size: 46px;
  transform: rotate(32deg);
  filter: drop-shadow(0 0 18px rgba(127, 232, 216, 0.6));
}
.star {
  position: absolute;
  width: 4px;
  height: 4px;
  border-radius: 50%;
  background: #fff;
  opacity: 0.8;
}
.star.s1 { left: 8%; top: 18%; }
.star.s2 { left: 82%; top: 12%; width: 3px; height: 3px; }
.star.s3 { left: 74%; top: 72%; }
.star.s4 { left: 14%; top: 78%; width: 3px; height: 3px; }
.star.s5 { left: 46%; top: 8%; }
.star.s6 { left: 92%; top: 46%; width: 2px; height: 2px; }
.section { padding: 42px 0 8px; }
.section h2 {
  margin: 0 0 18px;
  font-size: clamp(24px, 3vw, 34px);
  font-weight: 750;
  letter-spacing: -0.01em;
}
.overview-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 24px;
  color: rgba(238, 244, 247, 0.76);
  font-size: 15px;
  line-height: 1.7;
}
.overview-grid p { margin: 0; }
.feature-grid {
  list-style: none;
  margin: 26px 0 0;
  padding: 0;
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 14px;
}
.feature-grid li {
  padding: 16px;
  border-radius: 12px;
  border: 1px solid rgba(255, 255, 255, 0.09);
  background: rgba(7, 15, 25, 0.72);
}
.feature-grid strong {
  display: block;
  margin-bottom: 7px;
  color: #dff8f4;
  font-size: 14px;
}
.feature-grid span {
  display: block;
  color: rgba(238, 244, 247, 0.65);
  font-size: 12.5px;
  line-height: 1.55;
}
.mode-grid {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 14px;
}
.mode-card {
  padding: 18px;
  border-radius: 12px;
  border: 1px solid rgba(255, 255, 255, 0.09);
  background: linear-gradient(160deg, rgba(9, 22, 34, 0.9), rgba(5, 11, 19, 0.9));
}
.mode-card h3 {
  margin: 0 0 8px;
  font-size: 16px;
  color: #7fe8d8;
}
.mode-card p {
  margin: 0;
  color: rgba(238, 244, 247, 0.7);
  font-size: 13px;
  line-height: 1.6;
}
.android-card {
  display: grid;
  grid-template-columns: minmax(0, 1fr) 200px;
  gap: 28px;
  align-items: center;
  padding: 28px;
  border-radius: 16px;
  border: 1px solid rgba(127, 232, 216, 0.24);
  background:
    radial-gradient(400px 180px at 88% 20%, rgba(64, 224, 208, 0.12), transparent 65%),
    rgba(6, 14, 24, 0.86);
}
.android-card h2 { margin-bottom: 12px; }
.android-card p {
  margin: 0 0 14px;
  color: rgba(238, 244, 247, 0.75);
  font-size: 14.5px;
  line-height: 1.65;
}
.android-notes {
  margin: 0 0 20px;
  padding-left: 18px;
  color: rgba(238, 244, 247, 0.66);
  font-size: 13px;
  line-height: 1.75;
}
.android-badge {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 8px;
  min-height: 150px;
  border-radius: 14px;
  border: 1px dashed rgba(127, 232, 216, 0.35);
  color: #dff8f4;
  font-size: 13px;
  font-weight: 800;
  letter-spacing: 0.14em;
  text-align: center;
}
.android-badge small {
  color: rgba(238, 244, 247, 0.5);
  font-weight: 500;
  letter-spacing: 0.02em;
}
.android-dot {
  width: 22px;
  height: 22px;
  border-radius: 6px;
  background: linear-gradient(135deg, #8ff0e2, #3fd0c0);
  box-shadow: 0 0 18px rgba(64, 224, 208, 0.4);
}
.home-footer {
  position: relative;
  z-index: 1;
  max-width: 1180px;
  margin: 0 auto;
  padding: 18px 24px 32px;
  display: flex;
  flex-wrap: wrap;
  justify-content: space-between;
  gap: 12px;
  color: rgba(238, 244, 247, 0.45);
  font-size: 12px;
  border-top: 1px solid rgba(255, 255, 255, 0.07);
}
@media (max-width: 900px) {
  .hero { grid-template-columns: 1fr; min-height: 0; gap: 12px; }
  .hero-art { height: 220px; order: -1; }
  .feature-grid, .mode-grid { grid-template-columns: repeat(2, minmax(0, 1fr)); }
  .android-card { grid-template-columns: 1fr; }
  .android-badge { min-height: 90px; }
}
@media (max-width: 620px) {
  .home-nav { padding: 16px 16px 4px; align-items: flex-start; }
  .home-links { gap: 10px 14px; font-size: 12px; justify-content: flex-end; }
  .home-main { padding: 18px 16px 36px; }
  .overview-grid { grid-template-columns: 1fr; gap: 14px; }
  .feature-grid, .mode-grid { grid-template-columns: 1fr; }
  .btn { width: 100%; }
  .hero-actions { align-items: stretch; }
}
</style>
