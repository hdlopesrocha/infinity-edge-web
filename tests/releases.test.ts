// GitHub Releases APK lookup helpers for the landing page.
import { describe, expect, it } from 'vitest';
import {
  ANDROID_APK_ASSET_NAME,
  GITHUB_LATEST_APK_URL,
  GITHUB_RELEASES_API_URL,
  GITHUB_RELEASES_URL,
  fetchLatestApkRelease,
  formatBytes,
  formatReleaseDate,
  pickApkAsset,
  pickLatestApkRelease,
} from '../src/game/releases';

const asset = (name: string, url = `https://example.test/${name}`, size = 1024) => ({
  name, browser_download_url: url, size, content_type: 'application/vnd.android.package-archive',
});

describe('landing page release lookup', () => {
  it('points at the repository GitHub releases endpoints', () => {
    expect(GITHUB_RELEASES_URL).toBe('https://github.com/hdlopesrocha/infinity-edge-web/releases');
    expect(GITHUB_RELEASES_API_URL).toBe('https://api.github.com/repos/hdlopesrocha/infinity-edge-web/releases?per_page=10');
    expect(ANDROID_APK_ASSET_NAME).toBe('InfinityEdge-latest.apk');
    expect(GITHUB_LATEST_APK_URL).toBe('https://github.com/hdlopesrocha/infinity-edge-web/releases/latest/download/InfinityEdge-latest.apk');
  });

  it('prefers the standard latest alias, then versioned APK, over legacy assets', () => {
    const pickedLatest = pickApkAsset({
      assets: [
        asset('InfinityEdge-android.apk'),
        asset('InfinityEdge-v1.1.34.apk'),
        asset('InfinityEdge-latest.apk', 'https://example.test/latest.apk', 28_000_000),
      ],
    });
    expect(pickedLatest?.name).toBe('InfinityEdge-latest.apk');
    expect(pickedLatest?.downloadUrl).toBe('https://example.test/latest.apk');

    const pickedVersioned = pickApkAsset({
      assets: [asset('InfinityEdge-android.apk'), asset('InfinityEdge-v1.1.34.apk')],
    });
    expect(pickedVersioned?.name).toBe('InfinityEdge-v1.1.34.apk');
  });

  it('picks the arm64/universal APK asset when a release has several', () => {
    const picked = pickApkAsset({
      assets: [
        asset('InfinityEdge-x86_64.apk'),
        asset('InfinityEdge-arm64-v8a.apk', 'https://example.test/arm64.apk', 28_000_000),
        asset('checksums.txt'),
      ],
    });
    expect(picked).toEqual({
      name: 'InfinityEdge-arm64-v8a.apk',
      downloadUrl: 'https://example.test/arm64.apk',
      size: 28_000_000,
    });
  });

  it('ignores releases without an APK and drafts, newest wins', () => {
    const payload = [
      {
        tag_name: 'v1.0.1', name: 'Infinity Edge 1.0.1', published_at: '2026-01-02T10:00:00Z',
        html_url: 'https://github.com/hdlopesrocha/infinity-edge-web/releases/tag/v1.0.1',
        draft: false, prerelease: false, assets: [asset('InfinityEdge.apk')],
      },
      {
        tag_name: 'v1.0.0', name: 'Old', published_at: '2025-01-01T10:00:00Z',
        draft: false, prerelease: false, assets: [asset('old.apk')],
      },
      {
        tag_name: 'v2.0.0', name: 'Draft', published_at: '2027-01-01T10:00:00Z',
        draft: true, prerelease: false, assets: [asset('draft.apk')],
      },
      {
        tag_name: 'v1.0.2', name: 'No apk', published_at: '2026-03-01T10:00:00Z',
        draft: false, prerelease: false, assets: [asset('source.zip')],
      },
    ];
    const release = pickLatestApkRelease(payload);
    expect(release?.tagName).toBe('v1.0.1');
    expect(release?.asset.name).toBe('InfinityEdge.apk');
    expect(release?.prerelease).toBe(false);
    expect(pickLatestApkRelease([])).toBeNull();
    expect(pickLatestApkRelease({ message: 'rate limited' })).toBeNull();
  });

  it('formats sizes and dates for the download label', () => {
    expect(formatBytes(0)).toBe('');
    expect(formatBytes(2048)).toBe('2.0 KB');
    expect(formatBytes(28 * 1024 * 1024)).toBe('28.0 MB');
    expect(formatReleaseDate('2026-01-02T10:00:00Z')).toContain('2026');
  });

  it('fetches releases and reports found / none / error without throwing', async () => {
    const release = {
      tag_name: 'v1.0.1', name: 'Infinity Edge 1.0.1', published_at: '2026-01-02T10:00:00Z',
      html_url: 'https://github.com/hdlopesrocha/infinity-edge-web/releases/tag/v1.0.1',
      draft: false, prerelease: false, assets: [asset('InfinityEdge.apk')],
    };
    const fakeFetch = (body: unknown, status = 200) => (async () => ({
      ok: status >= 200 && status < 300,
      status,
      json: async () => body,
    })) as unknown as typeof fetch;

    const found = await fetchLatestApkRelease(fakeFetch([release]));
    expect(found.state).toBe('found');
    if (found.state === 'found') expect(found.release.asset.name).toBe('InfinityEdge.apk');

    const none = await fetchLatestApkRelease(fakeFetch([]));
    expect(none.state).toBe('none');

    const rateLimited = await fetchLatestApkRelease(fakeFetch({ message: 'rate limit' }, 403));
    expect(rateLimited.state).toBe('error');

    const networkError = await fetchLatestApkRelease((async () => { throw new Error('offline'); }) as unknown as typeof fetch);
    expect(networkError.state).toBe('error');
  });
});
