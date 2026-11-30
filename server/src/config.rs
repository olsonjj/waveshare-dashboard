//! config.rs — server-local configuration (TOML).
//!
//! `server/config.toml` is gitignored (secrets); `config.example.toml`
//! is the committed template. Envoy host + bearer token must never be
//! committed (they used to live in the firmware's `secrets.h`).

use serde::Deserialize;

use crate::ota::{OtaMode, OTA_CHUNK_BINARY_MAX};

#[derive(Debug, Deserialize)]
pub struct Config {
    pub envoy_host: String,
    pub envoy_token: String,
    #[serde(default = "default_listen_port")]
    pub listen_port: u16,
    #[serde(default = "default_db_path")]
    pub db_path: String,
    #[serde(default = "default_poll_interval_s")]
    pub poll_interval_s: u64,
    /// OTA firmware updates (specs/spec-ota.md). Absent section =
    /// disabled — existing configs and the 1 s push stream are
    /// unaffected.
    #[serde(default)]
    pub ota: OtaConfig,
}

/// The `[ota]` section. Defaults are the spec's pacing posture; they are
/// only meaningful when `enabled = true` (the default-off default keeps
/// a minimal config exactly as it was before OTA existed).
#[derive(Debug, Deserialize)]
pub struct OtaConfig {
    #[serde(default)]
    pub enabled: bool,
    #[serde(default = "default_ota_mode")]
    pub mode: OtaMode,
    /// Binary bytes per chunk line. Capped at the board's
    /// `OTA_CHUNK_BINARY_MAX` (firmware/src/ota_receiver.h) so base64 +
    /// JSON framing fits the board's 4096-byte line buffer.
    #[serde(default = "default_chunk_size")]
    pub chunk_size: u32,
    /// Chunks in flight before the server waits for ota_acks — the
    /// radio-pacing knob.
    #[serde(default = "default_ack_window")]
    pub ack_window: u32,
    /// GitHub release source: `"owner/name"` + release tag.
    #[serde(default)]
    pub repo: String,
    #[serde(default)]
    pub tag: String,
    /// Release asset filename (what the CI workflow attaches).
    #[serde(default = "default_asset")]
    pub asset: String,
    /// Seconds a board-rejected release is not re-offered (poison-image
    /// backoff).
    #[serde(default = "default_backoff_s")]
    pub backoff_s: i64,
}

impl Default for OtaConfig {
    fn default() -> Self {
        OtaConfig {
            enabled: false,
            mode: default_ota_mode(),
            chunk_size: default_chunk_size(),
            ack_window: default_ack_window(),
            repo: String::new(),
            tag: String::new(),
            asset: default_asset(),
            backoff_s: default_backoff_s(),
        }
    }
}

fn default_listen_port() -> u16 {
    8421
}
fn default_db_path() -> String {
    "data/solar.db".to_string()
}
fn default_poll_interval_s() -> u64 {
    60
}
fn default_ota_mode() -> OtaMode {
    OtaMode::Auto // the spec's default: hands-off updates are the point
}
fn default_chunk_size() -> u32 {
    OTA_CHUNK_BINARY_MAX // 2048: the board's own cap
}
fn default_ack_window() -> u32 {
    4
}
fn default_asset() -> String {
    "firmware.bin".to_string()
}
fn default_backoff_s() -> i64 {
    3600
}

/// Validate the `[ota]` section when OTA is enabled, so a bad pacing or
/// release-source value fails loudly at startup instead of misbehaving
/// against a live board.
fn validate_ota(ota: &OtaConfig) -> Result<(), String> {
    if ota.chunk_size == 0 || ota.chunk_size > OTA_CHUNK_BINARY_MAX {
        return Err(format!(
            "ota.chunk_size {} is outside 1..={OTA_CHUNK_BINARY_MAX} (the board's OTA_CHUNK_BINARY_MAX: a chunk line's base64 + JSON framing must fit its 4096-byte line buffer)",
            ota.chunk_size
        ));
    }
    if ota.ack_window == 0 {
        return Err("ota.ack_window must be at least 1".to_string());
    }
    if ota.backoff_s < 0 {
        return Err(format!("ota.backoff_s {} is negative", ota.backoff_s));
    }
    if ota.repo.trim().is_empty() || !ota.repo.contains('/') {
        return Err(format!("ota.repo {:?} must be \"owner/name\"", ota.repo));
    }
    // mirror of pre_build_version.py's tag gate: git ref names can
    // legally contain "/", which would nest the cache path ({tag}.bin)
    // and can never exact-match a board build identity — so the tag is
    // cache-filename-safe and identity-compatible by construction
    if ota.tag.trim().is_empty()
        || !ota
            .tag
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'+' | b'-'))
    {
        return Err(format!(
            "ota.tag {:?} is not a valid release tag: only [A-Za-z0-9._+-] are allowed (mirrors pre_build_version.py)",
            ota.tag
        ));
    }
    Ok(())
}

/// Load the config file at `path`. The error string is printed verbatim
/// at startup so a missing config tells the operator exactly what to do.
pub fn load(path: &str) -> Result<Config, String> {
    let raw = std::fs::read_to_string(path).map_err(|e| {
        format!("cannot read {path}: {e} — copy config.example.toml to config.toml and fill it in")
    })?;
    let cfg: Config = toml::from_str(&raw).map_err(|e| format!("cannot parse {path}: {e}"))?;
    if cfg.envoy_host.trim().is_empty() {
        return Err(format!("{path}: envoy_host is empty"));
    }
    if cfg.envoy_token.trim().is_empty() {
        return Err(format!("{path}: envoy_token is empty"));
    }
    if cfg.ota.enabled {
        validate_ota(&cfg.ota).map_err(|e| format!("{path}: {e}"))?;
    }
    Ok(cfg)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_full_config() {
        let cfg = load("config.example.toml").expect("example config parses");
        assert!(!cfg.envoy_host.is_empty());
        assert!(!cfg.envoy_token.is_empty());
        assert_eq!(cfg.listen_port, 8421);
        assert_eq!(cfg.db_path, "data/solar.db");
        assert_eq!(cfg.poll_interval_s, 60);
    }

    #[test]
    fn minimal_config_uses_defaults() {
        std::fs::write(
            "/tmp/solar-push-test-minimal.toml",
            "envoy_host = \"192.168.1.5\"\nenvoy_token = \"t\"\n",
        )
        .unwrap();
        let cfg = load("/tmp/solar-push-test-minimal.toml").unwrap();
        assert_eq!(cfg.listen_port, 8421);
        assert_eq!(cfg.db_path, "data/solar.db");
        assert_eq!(cfg.poll_interval_s, 60);
    }

    #[test]
    fn missing_or_empty_credentials_are_rejected() {
        assert!(load("/tmp/solar-push-test-nonexistent.toml").is_err());
        std::fs::write(
            "/tmp/solar-push-test-empty.toml",
            "envoy_host = \"\"\nenvoy_token = \"t\"\n",
        )
        .unwrap();
        assert!(load("/tmp/solar-push-test-empty.toml").is_err());
    }

    #[test]
    fn parses_full_config_with_ota_section() {
        let cfg = load("config.example.toml").expect("example config parses");
        assert!(cfg.ota.enabled);
        assert_eq!(cfg.ota.mode, OtaMode::Auto);
        assert_eq!(cfg.ota.chunk_size, 2048);
        assert_eq!(cfg.ota.ack_window, 4);
        assert_eq!(cfg.ota.repo, "olsonjj/waveshare-dashboard");
        assert!(!cfg.ota.tag.is_empty());
        assert_eq!(cfg.ota.asset, "firmware.bin");
        assert_eq!(cfg.ota.backoff_s, 3600);
    }

    #[test]
    fn absent_ota_section_defaults_to_disabled() {
        std::fs::write(
            "/tmp/solar-push-test-no-ota.toml",
            "envoy_host = \"192.168.1.5\"\nenvoy_token = \"t\"\n",
        )
        .unwrap();
        let cfg = load("/tmp/solar-push-test-no-ota.toml").unwrap();
        assert!(!cfg.ota.enabled);
        assert_eq!(cfg.ota.mode, OtaMode::Auto);
        assert_eq!(cfg.ota.chunk_size, 2048);
        assert_eq!(cfg.ota.ack_window, 4);
    }

    #[test]
    fn enabled_ota_section_is_validated_at_startup() {
        let base = "envoy_host = \"h\"\nenvoy_token = \"t\"\n\n[ota]\nenabled = true\nrepo = \"o/n\"\ntag = \"v1\"\n";
        // chunk size over the board's constant: rejected
        std::fs::write(
            "/tmp/solar-push-test-ota-chunk.toml",
            format!("{base}chunk_size = 2049\n"),
        )
        .unwrap();
        let e = load("/tmp/solar-push-test-ota-chunk.toml").unwrap_err();
        assert!(e.contains("2048"), "names the board's cap: {e}");

        std::fs::write(
            "/tmp/solar-push-test-ota-window.toml",
            format!("{base}ack_window = 0\n"),
        )
        .unwrap();
        assert!(load("/tmp/solar-push-test-ota-window.toml").is_err());

        std::fs::write(
            "/tmp/solar-push-test-ota-repo.toml",
            format!("{base}repo = \"just-a-name\"\n"),
        )
        .unwrap();
        assert!(load("/tmp/solar-push-test-ota-repo.toml").is_err());

        // git tags may contain "/", but the OTA tag may not: it becomes a
        // cache filename and must match a board identity
        let base_no_tag =
            "envoy_host = \"h\"\nenvoy_token = \"t\"\n\n[ota]\nenabled = true\nrepo = \"o/n\"\n";
        std::fs::write(
            "/tmp/solar-push-test-ota-tag.toml",
            format!("{base_no_tag}tag = \"v1/feature/x\"\n"),
        )
        .unwrap();
        let e = load("/tmp/solar-push-test-ota-tag.toml").unwrap_err();
        assert!(e.contains("pre_build_version.py"), "names the mirrored gate: {e}");

        std::fs::write(
            "/tmp/solar-push-test-ota-tag-empty.toml",
            format!("{base_no_tag}tag = \"\"\n"),
        )
        .unwrap();
        assert!(load("/tmp/solar-push-test-ota-tag-empty.toml").is_err());

        // a disabled section is never validated (a half-configured OTA
        // block must not block the push server from starting)
        std::fs::write(
            "/tmp/solar-push-test-ota-off.toml",
            "envoy_host = \"h\"\nenvoy_token = \"t\"\n\n[ota]\nenabled = false\nrepo = \"garbage\"\nchunk_size = 99999\n",
        )
        .unwrap();
        assert!(load("/tmp/solar-push-test-ota-off.toml").is_ok());
    }
}
