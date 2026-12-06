//! envoy.rs — Enphase IQ Gateway poller (host side).
//!
//! GET https://<envoy>/ivp/pdm/energy; cert verification is disabled —
//! the gateway's self-signed TLS on our own LAN (same trust decision as
//! the board's direct path).
//!
//! `watts_peak_today` is NOT read from the Envoy: the server tracks
//! max(watts_now) observed today (spec "Implementation Decisions"); the
//! inverters endpoint is out of scope this version.

use std::error::Error as _;
use std::time::Duration;

use serde::Deserialize;

#[derive(Debug, Default, Deserialize)]
#[serde(rename_all = "camelCase", default)]
struct Pcu {
    #[serde(default)]
    watts_now: u32,
    #[serde(default)]
    watt_hours_today: u32,
    #[serde(default)]
    watt_hours_seven_days: u32,
}

#[derive(Debug, Default, Deserialize)]
struct Production {
    #[serde(default)]
    pcu: Pcu,
}

#[derive(Debug, Default, Deserialize)]
struct EnergyResponse {
    #[serde(default)]
    production: Production,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct EnvoyReading {
    pub watts_now: u32,
    pub wh_today: u32,
    pub wh_7day: u32,
}

/// Parse the /ivp/pdm/energy response body. Missing fields count as 0
/// (the same defaulting the board's ArduinoJson filter performed).
pub fn parse_energy_json(body: &str) -> Result<EnvoyReading, String> {
    let r: EnergyResponse =
        serde_json::from_str(body).map_err(|e| format!("energy JSON parse failed: {e}"))?;
    Ok(EnvoyReading {
        watts_now: r.production.pcu.watts_now,
        wh_today: r.production.pcu.watt_hours_today,
        wh_7day: r.production.pcu.watt_hours_seven_days,
    })
}

/// The operator-facing text for a failed poll. reqwest's own Display stops
/// at the top-level error, so append the cause chain and, where we recognize
/// the failure, a hint that points at the fix.
fn describe_request_error(e: &reqwest::Error) -> String {
    describe_error("envoy request failed", e)
}

/// `prefix` is the stage that failed ("envoy request failed" for connect/send,
/// "envoy body read failed" for reading the response body), kept stable so
/// existing log matches survive.
fn describe_error(prefix: &str, e: &reqwest::Error) -> String {
    let mut out = format!("{prefix}: {e}");
    let mut source = e.source();
    while let Some(cause) = source {
        out.push_str(&format!("\ncaused by: {cause}"));
        source = cause.source();
    }
    if e.is_timeout() {
        out.push_str(
            "\nhint: no response within the poll timeout — the Envoy is slow/overloaded, \
             or the network path is dropping packets",
        );
    } else if let Some(hint) = lan_block_hint(e) {
        out.push_str(&format!("\nhint: {hint}"));
    }
    out
}

/// macOS's Local Network filter drops LAN traffic with ENETUNREACH /
/// EHOSTUNREACH when the responsible app's permission is missing or its
/// filter session is stale. Find the OS errno in the cause chain and map it
/// to the remedy.
#[cfg(target_os = "macos")]
fn lan_block_hint(e: &reqwest::Error) -> Option<&'static str> {
    let mut source: Option<&(dyn std::error::Error + 'static)> = Some(e);
    while let Some(cause) = source {
        if let Some(io) = cause.downcast_ref::<std::io::Error>() {
            if let Some(hint) = errno_hint(io.raw_os_error()) {
                return Some(hint);
            }
        }
        source = cause.source();
    }
    None
}

#[cfg(not(target_os = "macos"))]
fn lan_block_hint(_e: &reqwest::Error) -> Option<&'static str> {
    None
}

#[cfg(target_os = "macos")]
fn errno_hint(errno: Option<i32>) -> Option<&'static str> {
    match errno? {
        // EHOSTUNREACH is the Local Network TCC block's signature (it can
        // also be a genuine routing failure, so phrase the hint as a check).
        65 => Some(
            "cannot reach the Envoy: macOS's Local Network filter (TCC) is one \
             possible cause, but a wrong gateway address or a broken network route \
             looks the same. Check the Envoy host/IP and this Mac's network, then \
             System Settings > Privacy & Security > Local Network; if the hosting \
             app is already allowed, toggle it off/on to rebuild the filter session \
             and restart the server.",
        ),
        51 => Some(
            "no route to the Envoy's LAN — check this Mac's Wi-Fi/Ethernet and that \
             the gateway is on the same network",
        ),
        61 => Some(
            "the Envoy refused the TCP connection — the gateway is reachable but its \
             HTTPS service is not accepting connections",
        ),
        _ => None,
    }
}

pub struct EnvoyClient {
    host: String,
    token: String,
    http: reqwest::blocking::Client,
}

impl EnvoyClient {
    pub fn new(host: &str, token: &str) -> Self {
        let http = reqwest::blocking::Client::builder()
            .danger_accept_invalid_certs(true) // self-signed LAN gateway
            .timeout(Duration::from_secs(8))
            .build()
            .expect("reqwest client builds");
        EnvoyClient {
            host: host.to_string(),
            token: token.to_string(),
            http,
        }
    }

    /// One poll; errors are logged and retried on the next tick.
    pub fn fetch(&self) -> Result<EnvoyReading, String> {
        let url = format!("https://{}/ivp/pdm/energy", self.host);
        let resp = self
            .http
            .get(&url)
            .bearer_auth(&self.token)
            .header("Accept", "application/json")
            .send()
            .map_err(|e| describe_request_error(&e))?;
        if !resp.status().is_success() {
            let status = resp.status();
            return Err(match status.as_u16() {
                401 | 403 => format!(
                    "envoy HTTP status {status} — the gateway rejected envoy_token \
                     (expired or revoked); mint a new token and update config.toml"
                ),
                _ => format!("envoy HTTP status {status}"),
            });
        }
        let body = resp
            .text()
            .map_err(|e| describe_error("envoy body read failed", &e))?;
        parse_energy_json(&body)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const FIXTURE: &str = r#"{
      "production": {
        "type": "PCU",
        "activeCount": 12,
        "pcu": {
          "wattsNow": 3840,
          "wattHoursToday": 21651,
          "wattHoursSevenDays": 987650,
          "wattHoursLifetime": 23456789
        },
        "acb": { "wattsNow": 0, "wattHoursToday": 0, "wattHoursSevenDays": 0 }
      },
      "consumption": { "standard": { "wattsNow": 0 } }
    }"#;

    #[test]
    fn parses_fixture_into_reading() {
        let r = parse_energy_json(FIXTURE).unwrap();
        assert_eq!(
            r,
            EnvoyReading {
                watts_now: 3840,
                wh_today: 21651,
                wh_7day: 987_650
            }
        );
    }

    #[test]
    fn missing_fields_default_to_zero() {
        let r = parse_energy_json(r#"{"production":{"pcu":{"wattsNow":42}}}"#).unwrap();
        assert_eq!(r.watts_now, 42);
        assert_eq!(r.wh_today, 0);
        assert_eq!(r.wh_7day, 0);
    }

    #[test]
    fn garbage_body_is_an_error() {
        assert!(parse_energy_json("<html>not json</html>").is_err());
        assert!(parse_energy_json("").is_err());
    }

    #[test]
    fn request_error_message_includes_the_cause_chain() {
        // Bind then drop a localhost port so the connect is refused fast and
        // deterministically (no external network involved).
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        drop(listener);
        let client = reqwest::blocking::Client::builder()
            .timeout(Duration::from_secs(2))
            .build()
            .unwrap();
        let e = client
            .get(format!("http://{addr}/"))
            .send()
            .expect_err("nothing is listening on the dropped port");
        let msg = describe_request_error(&e);
        assert!(msg.starts_with("envoy request failed:"), "{msg}");
        assert!(msg.contains("\ncaused by:"), "{msg}");
    }

    #[test]
    fn body_read_error_keeps_prefix_and_cause_chain() {
        use std::io::{Read, Write};

        // Serve a response whose Content-Length promises more than is sent,
        // then close: reqwest's `.text()` fails while reading the body.
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let server = std::thread::spawn(move || {
            if let Ok((mut sock, _)) = listener.accept() {
                sock.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
                let mut buf = [0u8; 1024];
                let _ = sock.read(&mut buf);
                let _ = sock
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 64\r\n\r\n{\"production\":");
            }
        });
        let client = reqwest::blocking::Client::builder()
            .timeout(Duration::from_secs(2))
            .build()
            .unwrap();
        let resp = client.get(format!("http://{addr}/")).send().unwrap();
        let e = resp
            .text()
            .expect_err("body is shorter than Content-Length");
        let msg = describe_error("envoy body read failed", &e);
        assert!(msg.starts_with("envoy body read failed:"), "{msg}");
        assert!(msg.contains("\ncaused by:"), "{msg}");
        server.join().unwrap();
    }
}

#[cfg(all(test, target_os = "macos"))]
mod macos_tests {
    use super::*;

    #[test]
    fn ehostunreach_maps_to_the_local_network_hint() {
        let hint = errno_hint(Some(65)).expect("EHOSTUNREACH has a hint");
        assert!(hint.contains("Local Network"), "{hint}");
        assert!(hint.contains("toggle it off/on"), "{hint}");
    }

    #[test]
    fn unknown_or_missing_errno_has_no_hint() {
        assert!(errno_hint(Some(9999)).is_none());
        assert!(errno_hint(None).is_none());
    }
}
