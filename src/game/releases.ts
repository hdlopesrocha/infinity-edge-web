// GitHub Releases helpers for the landing page's Android APK download.
//
// The landing page queries the repository's public releases API for the newest
// release that carries an `.apk` asset. If the API is rate-limited, offline,
// or no release exists yet, callers fall back to the public GitHub releases
// page (never a fake/broken direct download URL).

export const GITHUB_REPO = 'hdlopesrocha/infinity-edge-web';
export const GITHUB_RELEASES_URL = `https://github.com/${GITHUB_REPO}/releases`;
export const GITHUB_LATEST_RELEASE_URL = `${GITHUB_RELEASES_URL}/latest`;
/**
 * Stable latest-alias asset name published on every release alongside the
 * immutable `InfinityEdge-vX.Y.Z.apk` build (shared APK naming convention).
 */
export const ANDROID_APK_ASSET_NAME = 'InfinityEdge-latest.apk';
export const GITHUB_LATEST_APK_URL = `${GITHUB_LATEST_RELEASE_URL}/download/${ANDROID_APK_ASSET_NAME}`;
export const GITHUB_RELEASES_API_URL = `https://api.github.com/repos/${GITHUB_REPO}/releases?per_page=10`;

export interface ReleaseAssetLike {
  name?: unknown;
  browser_download_url?: unknown;
  size?: unknown;
  content_type?: unknown;
}

export interface ReleaseLike {
  tag_name?: unknown;
  name?: unknown;
  html_url?: unknown;
  published_at?: unknown;
  prerelease?: unknown;
  draft?: unknown;
  assets?: unknown;
}

export interface ApkAsset {
  name: string;
  downloadUrl: string;
  size: number;
}

export interface ApkRelease {
  tagName: string;
  title: string;
  publishedAt: string;
  htmlUrl: string;
  prerelease: boolean;
  asset: ApkAsset;
}

export type ReleaseLookup =
  | { state: 'found'; release: ApkRelease }
  | { state: 'none'; message: string }
  | { state: 'error'; message: string };

function isRecord(v: unknown): v is Record<string, unknown> {
  return typeof v === 'object' && v !== null && !Array.isArray(v);
}

/** Pick the best `.apk` asset from one release (prefers arm64/universal names). */
export function pickApkAsset(release: ReleaseLike): ApkAsset | null {
  if (!Array.isArray(release.assets)) return null;
  const candidates: ApkAsset[] = [];
  for (const raw of release.assets) {
    if (!isRecord(raw as ReleaseLike)) continue;
    const a = raw as ReleaseAssetLike;
    if (typeof a.name !== 'string' || typeof a.browser_download_url !== 'string') continue;
    if (!a.name.toLowerCase().endsWith('.apk')) continue;
    candidates.push({
      name: a.name,
      downloadUrl: a.browser_download_url,
      size: typeof a.size === 'number' && Number.isFinite(a.size) ? a.size : 0,
    });
  }
  if (candidates.length === 0) return null;
  // Prefer the standard latest alias, then an arm64/universal package, then a
  // versioned release APK (`InfinityEdge-vX.Y.Z.apk`), then any APK.
  const preferred =
    candidates.find((a) => /-latest\.apk$/i.test(a.name)) ??
    candidates.find((a) => /arm64|universal/i.test(a.name)) ??
    candidates.find((a) => /-v\d+\.\d+\.\d+\.apk$/i.test(a.name));
  return preferred ?? candidates[0];
}

/** From a releases API payload, find the newest published release with an APK. */
export function pickLatestApkRelease(payload: unknown): ApkRelease | null {
  if (!Array.isArray(payload)) return null;
  const releases = (payload as unknown[])
    .filter((r): r is ReleaseLike => isRecord(r) && !r.draft)
    .slice()
    .sort((a, b) => {
      const ta = typeof a.published_at === 'string' ? Date.parse(a.published_at) : 0;
      const tb = typeof b.published_at === 'string' ? Date.parse(b.published_at) : 0;
      return (Number.isFinite(tb) ? tb : 0) - (Number.isFinite(ta) ? ta : 0);
    });
  for (const release of releases) {
    const asset = pickApkAsset(release);
    if (!asset) continue;
    const tagName = typeof release.tag_name === 'string' ? release.tag_name : '';
    return {
      tagName,
      title: typeof release.name === 'string' && release.name.trim() ? release.name : tagName,
      publishedAt: typeof release.published_at === 'string' ? release.published_at : '',
      htmlUrl: typeof release.html_url === 'string' ? release.html_url : GITHUB_RELEASES_URL,
      prerelease: release.prerelease === true,
      asset,
    };
  }
  return null;
}

export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '';
  if (bytes < 1024) return `${Math.round(bytes)} B`;
  if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
  return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
}

export function formatReleaseDate(iso: string): string {
  if (!iso) return '';
  const d = new Date(iso);
  if (Number.isNaN(d.getTime())) return '';
  return d.toLocaleDateString('en-US', { year: 'numeric', month: 'short', day: 'numeric' });
}

/** Fetch the latest release carrying an APK; never throws, returns a fallback state. */
export async function fetchLatestApkRelease(
  fetchImpl: typeof fetch = fetch,
  timeoutMs = 8000,
): Promise<ReleaseLookup> {
  const controller = typeof AbortController !== 'undefined' ? new AbortController() : null;
  const timer = controller ? setTimeout(() => controller.abort(), timeoutMs) : 0;
  try {
    const res = await fetchImpl(GITHUB_RELEASES_API_URL, {
      headers: { Accept: 'application/vnd.github+json' },
      signal: controller?.signal,
    });
    if (!res.ok) {
      const rateLimited = res.status === 403 || res.status === 429;
      return {
        state: 'error',
        message: rateLimited ? 'GitHub API rate limit reached' : `GitHub returned ${res.status}`,
      };
    }
    const json = (await res.json()) as unknown;
    if (Array.isArray(json) && json.length === 0) {
      return { state: 'none', message: 'No Android release has been published yet' };
    }
    const release = pickLatestApkRelease(json);
    if (!release) {
      return { state: 'none', message: 'No APK asset found in recent GitHub releases' };
    }
    return { state: 'found', release };
  } catch (e) {
    const aborted = (e as { name?: string })?.name === 'AbortError';
    return { state: 'error', message: aborted ? 'GitHub request timed out' : 'GitHub releases unavailable' };
  } finally {
    if (timer) clearTimeout(timer);
  }
}
