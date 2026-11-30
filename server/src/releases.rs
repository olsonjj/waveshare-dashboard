//! releases.rs — GitHub Release fetcher, SHA-256 verifier, and local cache.
//!
//! The wired side of OTA (spec-ota "Who fetches what"): CI attaches the
//! built firmware binary to a GitHub Release; this module downloads it
//! via an injected HTTP transport, verifies the download's SHA-256
//! against the digest GitHub reports for the asset, and caches it beside
//! the SQLite data directory — the decision module (`ota.rs`) only ever
//! offers bytes that came through this verification. A hash mismatch or
//! corrupt download is rejected and NEVER cached.
//!
//! The release identity (`fw`, `"<tag>-g<short-sha>"`) is composed from
//! the release's `target_commitish` so it matches what the flashed
//! binary reports in its next hello (firmware `pre_build_version.py`
//! composes the same identity at build time) — an exact match, or the
//! server would re-offer a successfully updated board forever.
//!
//! The transport is a trait so the whole path is fixture-tested without
//! the GitHub API; the real impl is plain reqwest against the public
//! releases endpoint (no GitHub-API crate needed for one GET + one
//! asset download).

use std::fs;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

use crate::ota::CachedRelease;

/// Injected HTTP transport: one GET, body bytes or a human-readable
/// error. The real impl follows redirects (asset downloads redirect to
/// a CDN); fixture tests map URLs to canned bodies.
pub trait ReleaseTransport {
    fn get(&self, url: &str) -> Result<Vec<u8>, String>;
}

/// The real transport: reqwest against GitHub (TLS, redirects, timeout).
pub struct HttpTransport {
    http: reqwest::blocking::Client,
}

impl HttpTransport {
    pub fn new() -> Self {
        let http = reqwest::blocking::Client::builder()
            .timeout(std::time::Duration::from_secs(60)) // multi-MB asset downloads
            .build()
            .expect("reqwest client builds");
        HttpTransport { http }
    }
}

impl ReleaseTransport for HttpTransport {
    fn get(&self, url: &str) -> Result<Vec<u8>, String> {
        let resp = self
            .http
            .get(url)
            .header("Accept", "application/vnd.github+json")
            .header("User-Agent", "solar-push-server") // GitHub requires one
            .send()
            .map_err(|e| format!("request to {url} failed: {e}"))?;
        if !resp.status().is_success() {
            return Err(format!("{url} returned HTTP {}", resp.status()));
        }
        resp.bytes()
            .map(|b| b.to_vec())
            .map_err(|e| format!("body read from {url} failed: {e}"))
    }
}

/// Which release to serve (the `[ota]` config's repo + tag + asset).
#[derive(Debug, Clone)]
pub struct ReleaseSource {
    pub repo: String,
    pub tag: String,
    pub asset: String,
}

impl ReleaseSource {
    pub fn from_config(ota: &crate::config::OtaConfig) -> Self {
        ReleaseSource {
            repo: ota.repo.clone(),
            tag: ota.tag.clone(),
            asset: ota.asset.clone(),
        }
    }

    fn api_url(&self) -> String {
        format!(
            "https://api.github.com/repos/{}/releases/tags/{}",
            self.repo, self.tag
        )
    }
}

// the GitHub releases API response, only the fields we use
#[derive(Deserialize)]
struct ReleaseApi {
    #[serde(default)]
    target_commitish: String,
    #[serde(default)]
    assets: Vec<AssetApi>,
}

#[derive(Deserialize)]
struct AssetApi {
    #[serde(default)]
    name: String,
    #[serde(default)]
    browser_download_url: String,
    /// GitHub's asset digest, `"sha256:<hex>"` — the expected hash the
    /// downloaded bytes are verified against before anything is cached.
    #[serde(default)]
    digest: String,
}

/// SHA-256 of `data`, lowercase hex — the exact string the offer line's
/// `sha256` field carries (the board verifies the flashed image with it).
pub fn sha256_hex(data: &[u8]) -> String {
    use sha2::{Digest, Sha256};
    let digest = Sha256::digest(data);
    let mut s = String::with_capacity(digest.len() * 2);
    for b in digest {
        s.push_str(&format!("{b:02x}"));
    }
    s
}

fn is_commit_sha(s: &str) -> bool {
    s.len() == 40 && s.bytes().all(|b| b.is_ascii_hexdigit())
}

/// Download and verify the release binary for `src`.
///
/// Rejected (never returned, never cached) on: metadata fetch failure,
/// unknown release asset, an asset without a sha256 digest, an empty or
/// hash-mismatched download, or a release whose `target_commitish` is
/// not a commit sha (the build identity could not be composed).
pub fn fetch_release(
    transport: &dyn ReleaseTransport,
    src: &ReleaseSource,
) -> Result<CachedRelease, String> {
    let meta = transport.get(&src.api_url())?;
    let rel: ReleaseApi =
        serde_json::from_slice(&meta).map_err(|e| format!("release metadata parse failed: {e}"))?;
    if !is_commit_sha(&rel.target_commitish) {
        return Err(format!(
            "release {} target_commitish {:?} is not a commit sha — cannot compose the board's build identity",
            src.tag, rel.target_commitish
        ));
    }
    let asset = rel
        .assets
        .iter()
        .find(|a| a.name == src.asset)
        .ok_or_else(|| format!("release {} has no asset named {:?}", src.tag, src.asset))?;
    let Some(expected) = asset.digest.strip_prefix("sha256:") else {
        return Err(format!(
            "asset {:?} carries no sha256 digest — refusing to cache an unverified image",
            src.asset
        ));
    };
    if expected.len() != 64 || !expected.bytes().all(|b| b.is_ascii_hexdigit()) {
        return Err(format!("asset {:?} has a malformed digest {expected:?}", src.asset));
    }
    let bytes = transport.get(&asset.browser_download_url)?;
    if bytes.is_empty() {
        return Err(format!("asset {:?} downloaded empty — refusing", src.asset));
    }
    let hex = sha256_hex(&bytes);
    if hex != expected.to_ascii_lowercase() {
        return Err(format!(
            "sha256 mismatch for asset {:?}: downloaded {hex}, release says {expected} — rejected, not cached",
            src.asset
        ));
    }
    // same composition as pre_build_version.py: <tag>-g<short-sha>
    let fw = format!("{}-g{}", src.tag, &rel.target_commitish[..7]);
    Ok(CachedRelease { fw, sha256_hex: hex, bytes })
}

// ---------------------------------------------------------------------------
// cache
// ---------------------------------------------------------------------------

/// Where the verified image lands: an `ota/` directory beside the SQLite
/// db (db "data/solar.db" -> "data/ota"), so the whole data dir stays
/// one gitignored unit.
pub fn cache_dir(db_path: &str) -> PathBuf {
    match Path::new(db_path)
        .parent()
        .filter(|p| !p.as_os_str().is_empty())
    {
        Some(parent) => parent.join("ota"),
        None => PathBuf::from("ota"), // bare filename: "ota" in the cwd
    }
}

fn cache_bin(dir: &Path, tag: &str) -> PathBuf {
    dir.join(format!("{tag}.bin"))
}

fn cache_meta(dir: &Path, tag: &str) -> PathBuf {
    dir.join(format!("{tag}.json"))
}

/// Identity + verified hash, persisted beside the image so a restart can
/// reload the release without touching GitHub. The image bytes are
/// re-hashed on every load and must match — the sidecar is bookkeeping,
/// never a source of trust.
#[derive(Serialize, Deserialize)]
struct CacheMeta {
    fw: String,
    sha256: String,
}

/// Persist a verified release. Only called with an image that passed
/// `fetch_release`'s digest check — nothing unverified is ever written.
pub fn store_release(dir: &Path, tag: &str, rel: &CachedRelease) -> Result<(), String> {
    fs::create_dir_all(dir).map_err(|e| format!("cannot create cache dir {}: {e}", dir.display()))?;
    fs::write(cache_bin(dir, tag), &rel.bytes)
        .map_err(|e| format!("cannot write cached image: {e}"))?;
    let meta = CacheMeta { fw: rel.fw.clone(), sha256: rel.sha256_hex.clone() };
    let meta_s = serde_json::to_string(&meta).expect("cache meta serializes");
    fs::write(cache_meta(dir, tag), meta_s)
        .map_err(|e| format!("cannot write cache meta: {e}"))?;
    Ok(())
}

/// Load the cached release for `tag`, re-verifying the image hash:
/// `Ok(None)` when nothing is cached; `Err` when the cache exists but is
/// corrupt (the caller treats Err as a miss and re-fetches, overwriting
/// the poison cache with a fresh verified copy).
pub fn load_cached_release(dir: &Path, tag: &str) -> Result<Option<CachedRelease>, String> {
    let bin = cache_bin(dir, tag);
    if !bin.exists() {
        return Ok(None);
    }
    let bytes = fs::read(&bin).map_err(|e| format!("cannot read cached image: {e}"))?;
    let meta_raw =
        fs::read(cache_meta(dir, tag)).map_err(|e| format!("cached image has no meta: {e}"))?;
    let meta: CacheMeta =
        serde_json::from_slice(&meta_raw).map_err(|e| format!("cache meta parse failed: {e}"))?;
    let hex = sha256_hex(&bytes);
    if hex != meta.sha256 {
        return Err(format!(
            "cached image for {tag} fails verification ({hex} != {}) — refusing to serve it",
            meta.sha256
        ));
    }
    if bytes.is_empty() {
        return Err(format!("cached image for {tag} is empty"));
    }
    Ok(Some(CachedRelease { fw: meta.fw, sha256_hex: meta.sha256, bytes }))
}

/// Whether `ensure_cached_release` served from disk or from the network.
#[derive(Debug, PartialEq, Eq)]
pub enum CacheOutcome {
    CacheHit,
    FetchedFresh,
}

/// The startup path: serve the verified release from the local cache if
/// possible, otherwise fetch + verify + cache it now. Reconnecting
/// boards never re-fetch from GitHub (spec user story 9).
pub fn ensure_cached_release(
    transport: &dyn ReleaseTransport,
    src: &ReleaseSource,
    dir: &Path,
) -> Result<(CachedRelease, CacheOutcome), String> {
    if let Ok(Some(rel)) = load_cached_release(dir, &src.tag) {
        return Ok((rel, CacheOutcome::CacheHit));
    }
    // absent OR corrupt cache: a fresh, verified fetch (which overwrites
    // the poison cache)
    let rel = fetch_release(transport, src)?;
    store_release(dir, &src.tag, &rel)?;
    Ok((rel, CacheOutcome::FetchedFresh))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::HashMap;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::time::{SystemTime, UNIX_EPOCH};

    /// Fixture transport: canned bodies keyed by URL, plus a hit counter
    /// so tests can assert what actually went over the wire.
    struct FixtureTransport {
        bodies: HashMap<String, Result<Vec<u8>, String>>,
        hits: AtomicUsize,
    }

    impl FixtureTransport {
        fn new() -> Self {
            FixtureTransport { bodies: HashMap::new(), hits: AtomicUsize::new(0) }
        }

        fn serve(mut self, url: &str, body: Vec<u8>) -> Self {
            self.bodies.insert(url.to_string(), Ok(body));
            self
        }

        fn fail(mut self, url: &str, err: &str) -> Self {
            self.bodies.insert(url.to_string(), Err(err.to_string()));
            self
        }

        fn hits(&self) -> usize {
            self.hits.load(Ordering::SeqCst)
        }
    }

    impl ReleaseTransport for FixtureTransport {
        fn get(&self, url: &str) -> Result<Vec<u8>, String> {
            self.hits.fetch_add(1, Ordering::SeqCst);
            self.bodies
                .get(url)
                .cloned()
                .unwrap_or_else(|| Err(format!("fixture has no body for {url}")))
        }
    }

    const TAG: &str = "v1.2.3";
    const SHA40: &str = "3d48c7e418c7fa62c1ee349f483c195e093b801f";

    fn src() -> ReleaseSource {
        ReleaseSource { repo: "olsonjj/waveshare-dashboard".into(), tag: TAG.into(), asset: "firmware.bin".into() }
    }

    fn api_url() -> String {
        src().api_url()
    }

    fn asset_url() -> String {
        format!("https://github.com/olsonjj/waveshare-dashboard/releases/download/{TAG}/firmware.bin")
    }

    fn api_body(digest: &str) -> Vec<u8> {
        format!(
            r#"{{"tag_name":"{TAG}","target_commitish":"{SHA40}","assets":[
                {{"name":"firmware.bin","browser_download_url":"{}","digest":"{digest}"}},
                {{"name":"release-notes.md","browser_download_url":"https://x/notes.md","digest":"sha256:0000"}}
            ]}}"#,
            asset_url()
        )
        .into_bytes()
    }

    fn tmp_dir(label: &str) -> PathBuf {
        std::env::temp_dir().join(format!(
            "solar-ota-{}-{}-{:x}",
            label,
            std::process::id(),
            SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ))
    }

    #[test]
    fn fetches_verifies_and_composes_the_build_identity() {
        let image = b"esp32 firmware bytes".to_vec();
        let digest = format!("sha256:{}", sha256_hex(&image));
        let t = FixtureTransport::new()
            .serve(&api_url(), api_body(&digest))
            .serve(&asset_url(), image.clone());
        let rel = fetch_release(&t, &src()).expect("fetch succeeds");
        assert_eq!(rel.fw, format!("{TAG}-g{}", &SHA40[..7]));
        assert_eq!(rel.sha256_hex, sha256_hex(&image));
        assert_eq!(rel.bytes, image);
        assert_eq!(t.hits(), 2, "one metadata GET, one asset GET");
    }

    #[test]
    fn hash_mismatch_is_rejected_and_never_cached() {
        let image = b"esp32 firmware bytes".to_vec();
        let wrong = sha256_hex(b"a different image entirely");
        let t = FixtureTransport::new()
            .serve(&api_url(), api_body(&format!("sha256:{wrong}")))
            .serve(&asset_url(), image);
        let dir = tmp_dir("mismatch");
        assert!(fetch_release(&t, &src()).is_err());
        assert!(ensure_cached_release(&t, &src(), &dir).is_err());
        assert!(!dir.exists(), "nothing may be cached for a rejected image");
    }

    #[test]
    fn corrupt_download_is_rejected() {
        let t = FixtureTransport::new().serve(&api_url(), api_body("sha256:abcd")).fail(
            &asset_url(),
            "connection reset mid-download",
        );
        assert!(fetch_release(&t, &src()).is_err());
    }

    #[test]
    fn unknown_asset_or_missing_digest_is_rejected() {
        // release without our asset
        let no_asset = format!(
            r#"{{"target_commitish":"{SHA40}","assets":[{{"name":"other.bin","digest":"sha256:{x}"}}]}}"#,
            x = sha256_hex(b"x")
        )
        .into_bytes();
        let t = FixtureTransport::new().serve(&api_url(), no_asset);
        let e = fetch_release(&t, &src()).unwrap_err();
        assert!(e.contains("no asset named"));

        // asset with no digest: unverifiable, refused
        let no_digest = format!(
            r#"{{"target_commitish":"{SHA40}","assets":[{{"name":"firmware.bin","browser_download_url":"{}"}}]}}"#,
            asset_url()
        )
        .into_bytes();
        let t = FixtureTransport::new().serve(&api_url(), no_digest);
        let e = fetch_release(&t, &src()).unwrap_err();
        assert!(e.contains("no sha256 digest"));
    }

    #[test]
    fn non_commit_target_commitish_is_rejected() {
        let branch_target = format!(
            r#"{{"target_commitish":"main","assets":[{{"name":"firmware.bin","digest":"sha256:{x}"}}]}}"#,
            x = sha256_hex(b"x")
        )
        .into_bytes();
        let t = FixtureTransport::new().serve(&api_url(), branch_target);
        let e = fetch_release(&t, &src()).unwrap_err();
        assert!(e.contains("cannot compose"));
    }

    #[test]
    fn cache_round_trip_and_corruption_is_detected() {
        let image = b"cached firmware bytes".to_vec();
        let dir = tmp_dir("roundtrip");
        let rel = CachedRelease {
            fw: format!("{TAG}-g{}", &SHA40[..7]),
            sha256_hex: sha256_hex(&image),
            bytes: image.clone(),
        };
        store_release(&dir, TAG, &rel).expect("store succeeds");
        let back = load_cached_release(&dir, TAG).expect("load succeeds")
            .expect("cache present");
        assert_eq!(back.fw, rel.fw);
        assert_eq!(back.sha256_hex, rel.sha256_hex);
        assert_eq!(back.bytes, image);

        // a flipped byte in the cached image: hash fails, refused
        let bin = cache_bin(&dir, TAG);
        let mut corrupted = image.clone();
        corrupted[0] ^= 0xFF;
        fs::write(&bin, &corrupted).unwrap();
        assert!(load_cached_release(&dir, TAG).is_err());
    }

    #[test]
    fn absent_cache_is_a_miss_not_an_error() {
        let dir = tmp_dir("absent");
        assert!(load_cached_release(&dir, TAG).expect("absent is Ok").is_none());
    }

    #[test]
    fn ensure_cached_serves_from_cache_after_the_first_fetch() {
        let image = b"the one true image".to_vec();
        let digest = format!("sha256:{}", sha256_hex(&image));
        let t = FixtureTransport::new()
            .serve(&api_url(), api_body(&digest))
            .serve(&asset_url(), image.clone());
        let dir = tmp_dir("ensure");

        let (rel, outcome) = ensure_cached_release(&t, &src(), &dir).expect("first call fetches");
        assert_eq!(outcome, CacheOutcome::FetchedFresh);
        assert_eq!(rel.bytes, image);
        assert_eq!(t.hits(), 2);

        // restart: served from disk, zero network traffic
        let (rel, outcome) = ensure_cached_release(&t, &src(), &dir).expect("second call loads");
        assert_eq!(outcome, CacheOutcome::CacheHit);
        assert_eq!(rel.bytes, image);
        assert_eq!(t.hits(), 2, "no re-fetch for a cached, verified release");
    }

    #[test]
    fn corrupt_cache_is_refetched_and_overwritten() {
        let image = b"fresh verified bytes".to_vec();
        let digest = format!("sha256:{}", sha256_hex(&image));
        let t = FixtureTransport::new()
            .serve(&api_url(), api_body(&digest))
            .serve(&asset_url(), image.clone());
        let dir = tmp_dir("poison");
        fs::create_dir_all(&dir).unwrap();
        // a poison cache: bytes that match nothing, stale meta
        fs::write(cache_bin(&dir, TAG), b"poison").unwrap();
        fs::write(
            cache_meta(&dir, TAG),
            format!(r#"{{"fw":"x","sha256":"{}"}}"#, sha256_hex(b"not poison")),
        )
        .unwrap();

        let (rel, outcome) =
            ensure_cached_release(&t, &src(), &dir).expect("poison cache is repaired");
        assert_eq!(outcome, CacheOutcome::FetchedFresh);
        assert_eq!(rel.bytes, image, "the verified fetch replaced the poison cache");
    }

    #[test]
    fn cache_dir_lands_beside_the_data_directory() {
        assert_eq!(cache_dir("data/solar.db"), PathBuf::from("data/ota"));
        assert_eq!(cache_dir("solar.db"), PathBuf::from("ota"));
        assert_eq!(cache_dir("/srv/solar.db"), PathBuf::from("/srv/ota"));
    }
}
