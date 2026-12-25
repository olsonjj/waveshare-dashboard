//! envoy.rs — Enphase IQ Gateway poller (host side).
//!
//! GET https://<envoy>/ivp/pdm/energy; cert verification is disabled —
//! the gateway's self-signed TLS on our own LAN (same trust decision as
//! the board's direct path).
//!
//! On macOS, if the Local Network filter blocks this non-Apple process
//! (EHOSTUNREACH/ENETUNREACH) while `/usr/bin/curl` still connects, the
//! poll retries through curl. reqwest remains the primary path; the token
//! is passed to curl on stdin, never in argv.
//!
//! `watts_peak_today` is NOT read from the Envoy: the server tracks
//! max(watts_now) observed today (spec "Implementation Decisions"); the
//! inverters endpoint is out of scope this version.

use std::error::Error as _;
use std::time::Duration;

use serde::Deserialize;

use crate::elogln;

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

/// Walk the reqwest cause chain for the first OS errno, if any.
#[cfg(target_os = "macos")]
fn io_errno(e: &reqwest::Error) -> Option<i32> {
    let mut source: Option<&(dyn std::error::Error + 'static)> = Some(e);
    while let Some(cause) = source {
        if let Some(io) = cause.downcast_ref::<std::io::Error>() {
            if let Some(errno) = io.raw_os_error() {
                return Some(errno);
            }
        }
        source = cause.source();
    }
    None
}

/// macOS's Local Network filter drops LAN traffic with ENETUNREACH /
/// EHOSTUNREACH when the responsible app's permission is missing or its
/// filter session is stale.
#[cfg(target_os = "macos")]
fn is_local_network_block_errno(errno: Option<i32>) -> bool {
    matches!(errno, Some(51 | 65))
}

#[cfg(target_os = "macos")]
fn is_local_network_block(e: &reqwest::Error) -> bool {
    is_local_network_block_errno(io_errno(e))
}

#[cfg(target_os = "macos")]
fn lan_block_hint(e: &reqwest::Error) -> Option<&'static str> {
    errno_hint(io_errno(e))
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

fn http_status_error(status: u16) -> String {
    match status {
        401 | 403 => format!(
            "envoy HTTP status {status} — the gateway rejected envoy_token \
             (expired or revoked); mint a new token and update config.toml"
        ),
        _ => format!("envoy HTTP status {status}"),
    }
}

pub struct EnvoyClient {
    host: String,
    token: String,
    http: reqwest::blocking::Client,
    #[cfg(target_os = "macos")]
    curl_fallback_warned: std::sync::atomic::AtomicBool,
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
            #[cfg(target_os = "macos")]
            curl_fallback_warned: std::sync::atomic::AtomicBool::new(false),
        }
    }

    /// One poll; errors are logged and retried on the next tick.
    pub fn fetch(&self) -> Result<EnvoyReading, String> {
        let url = format!("https://{}/ivp/pdm/energy", self.host);
        let resp = match self
            .http
            .get(&url)
            .bearer_auth(&self.token)
            .header("Accept", "application/json")
            .send()
        {
            Ok(resp) => resp,
            Err(e) => {
                #[cfg(target_os = "macos")]
                {
                    if is_local_network_block(&e) {
                        return self.fetch_via_curl(&e);
                    }
                }
                return Err(describe_request_error(&e));
            }
        };
        if !resp.status().is_success() {
            return Err(http_status_error(resp.status().as_u16()));
        }
        let body = resp
            .text()
            .map_err(|e| describe_error("envoy body read failed", &e))?;
        parse_energy_json(&body)
    }

    /// macOS's Local Network filter can block non-Apple processes while
    /// Apple's `/usr/bin/curl` still connects. Retry through curl with the
    /// same URL/token; the token goes through stdin, never argv.
    #[cfg(target_os = "macos")]
    fn fetch_via_curl(&self, request_error: &reqwest::Error) -> Result<EnvoyReading, String> {
        use std::io::Write as _;
        use std::process::{Command, Stdio};
        use std::sync::atomic::Ordering;

        if !self.curl_fallback_warned.swap(true, Ordering::Relaxed) {
            elogln!("[envoy] macOS local-network block detected; retrying via /usr/bin/curl");
        }

        let config = curl_config(&self.host, &self.token);
        let mut child = Command::new("/usr/bin/curl")
            .args(["-q", "-K", "-"])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| format!("could not start /usr/bin/curl: {e}"))?;
        let write_result = child
            .stdin
            .take()
            .expect("curl stdin is piped")
            .write_all(config.as_bytes());
        if let Err(e) = write_result {
            // Close stdin (already dropped), then make sure a failed write
            // can't leave a running or zombie curl behind.
            let _ = child.kill();
            let _ = child.wait();
            return Err(format!("could not write /usr/bin/curl config: {e}"));
        }
        let output = child
            .wait_with_output()
            .map_err(|e| format!("could not wait for /usr/bin/curl: {e}"))?;
        if !output.status.success() {
            let exit = output
                .status
                .code()
                .map_or_else(|| "signal".to_string(), |c| c.to_string());
            return Err(format!(
                "{}\n  /usr/bin/curl fallback failed (exit {exit}): {}",
                describe_request_error(request_error),
                String::from_utf8_lossy(&output.stderr).trim()
            ));
        }

        let stdout = String::from_utf8_lossy(&output.stdout);
        let (body, status) = parse_curl_output(&stdout).map_err(|e| {
            format!(
                "{}\n  /usr/bin/curl fallback output was unreadable: {e}",
                describe_request_error(request_error)
            )
        })?;
        if !(200..300).contains(&status) {
            return Err(http_status_error(status));
        }
        parse_energy_json(body)
    }
}

#[cfg(target_os = "macos")]
const CURL_STATUS_MARKER: &str = "__SOLAR_HTTP_STATUS__:";

/// Quote a value for curl's `-K` config-file syntax. Values reach curl on
/// stdin, so the Envoy token never appears in the process argument list.
#[cfg(target_os = "macos")]
fn curl_config_quote(value: &str) -> String {
    let mut out = String::with_capacity(value.len());
    for c in value.chars() {
        match c {
            '\\' => out.push_str("\\\\"),
            '"' => out.push_str("\\\""),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            _ => out.push(c),
        }
    }
    out
}

#[cfg(target_os = "macos")]
fn curl_config(host: &str, token: &str) -> String {
    format!(
        "url = \"https://{host}/ivp/pdm/energy\"\n\
         header = \"Authorization: Bearer {token}\"\n\
         header = \"Accept: application/json\"\n\
         insecure\n\
         noproxy = \"*\"\n\
         silent\n\
         show-error\n\
         connect-timeout = 4\n\
         max-time = 8\n\
         write-out = \"\\n{marker}%{{http_code}}\"\n",
        host = curl_config_quote(host),
        token = curl_config_quote(token),
        marker = CURL_STATUS_MARKER,
    )
}

#[cfg(target_os = "macos")]
fn parse_curl_output(stdout: &str) -> Result<(&str, u16), String> {
    let (body, status) = stdout
        .rsplit_once(CURL_STATUS_MARKER)
        .ok_or_else(|| "missing HTTP status marker in /usr/bin/curl output".to_string())?;
    let status = status
        .trim()
        .parse::<u16>()
        .map_err(|_| format!("invalid HTTP status in /usr/bin/curl output: {status:?}"))?;
    Ok((body.strip_suffix('\n').unwrap_or(body), status))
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

    #[test]
    fn http_status_error_keeps_the_token_hint() {
        let msg = http_status_error(401);
        assert!(msg.contains("envoy HTTP status 401"), "{msg}");
        assert!(msg.contains("envoy_token"), "{msg}");
        assert_eq!(http_status_error(500), "envoy HTTP status 500");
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

    #[test]
    fn local_network_errnos_are_recognized() {
        assert!(is_local_network_block_errno(Some(65)));
        assert!(is_local_network_block_errno(Some(51)));
        assert!(!is_local_network_block_errno(Some(61)));
        assert!(!is_local_network_block_errno(Some(9999)));
        assert!(!is_local_network_block_errno(None));
    }

    #[test]
    fn curl_config_carries_url_token_and_status_marker() {
        let cfg = curl_config("192.168.182.102", "tok.en");
        assert!(
            cfg.contains("url = \"https://192.168.182.102/ivp/pdm/energy\""),
            "{cfg}"
        );
        assert!(
            cfg.contains("header = \"Authorization: Bearer tok.en\""),
            "{cfg}"
        );
        assert!(cfg.contains("insecure"), "{cfg}");
        assert!(cfg.contains("noproxy = \"*\""), "{cfg}");
        assert!(cfg.contains("max-time = 8"), "{cfg}");
        assert!(
            cfg.contains("write-out = \"\\n__SOLAR_HTTP_STATUS__:%{http_code}\""),
            "{cfg}"
        );
    }

    #[test]
    fn curl_config_escapes_quotes_and_backslashes() {
        assert_eq!(curl_config_quote("a\"b\\c"), "a\\\"b\\\\c");
        assert_eq!(curl_config_quote("line\nbreak"), "line\\nbreak");
    }

    #[test]
    fn curl_output_splits_body_from_status() {
        let (body, status) =
            parse_curl_output("{\"production\":{}}\n__SOLAR_HTTP_STATUS__:200").unwrap();
        assert_eq!(status, 200);
        assert_eq!(body, "{\"production\":{}}");
    }

    #[test]
    fn curl_output_requires_a_valid_status_marker() {
        assert!(parse_curl_output("{}").is_err());
        assert!(parse_curl_output("__SOLAR_HTTP_STATUS__:nope").is_err());
    }
}
