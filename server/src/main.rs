//! main.rs — service entry point: `just run` (or `cargo run` from server/).
//!
//! Or `resync --from YYYY-MM-DD` / `resync --full` (ticket 04): re-walk
//! local history through the remote upsert path instead of serving.
//!
//! Starts three things:
//!   1. the 60 s Envoy poller (folds samples into buckets, persists)
//!   2. the 1 s TCP pusher (complete ScreenState JSON line per tick)
//!   3. the accept loop for board connections (this thread)
//!
//! Ctrl-C stops the service; the board keeps its last rendered frame.

use std::net::TcpListener;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use chrono::NaiveDate;

use solar_push_server::buckets::{self, DayState};
use solar_push_server::clock::local_parts;
use solar_push_server::config;
use solar_push_server::envoy::EnvoyClient;
use solar_push_server::ota::{OtaMode, OtaParams};
use solar_push_server::push::{now_epoch, serve_with_ota, OtaServeState};
use solar_push_server::remote_push::RemotePusher;
use solar_push_server::releases;
use solar_push_server::resync::{self, ResyncTarget};
use solar_push_server::store;

/// `resync --help` / usage text (ticket 04, specs/spec-remote-history.md).
const RESYNC_HELP: &str = "resync — re-walk local history through the remote upsert path

USAGE:
    solar-push-server resync --from YYYY-MM-DD   push every local day on/after FROM (inclusive)
    solar-push-server resync --full              push the entire local history
    solar-push-server resync --help              this text

Environment (required, checked before anything is pushed):
    REMOTE_URL   remote base URL (POST <REMOTE_URL>/ingest)
    PUSH_TOKEN   ingest bearer token

With either unset, resync fails with a nonzero exit and pushes nothing.
Every day is upserted idempotently on (date, bucket_idx), so resync is
safe to repeat and to run while the steady-state pusher is active; days
with no local row are skipped and pushed nowhere.";

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.first().map(|s| s.as_str()) == Some("resync") {
        std::process::exit(resync_cli(&args[1..]));
    }

    let cfg = match config::load("config.toml") {
        Ok(c) => c,
        Err(e) => {
            eprintln!("solar-push-server: {e}");
            std::process::exit(1);
        }
    };

    let conn = match store::open(&cfg.db_path) {
        Ok(c) => c,
        Err(e) => {
            eprintln!("solar-push-server: cannot open db {}: {e}", cfg.db_path);
            std::process::exit(1);
        }
    };
    let conn = Arc::new(Mutex::new(conn));

    // load today's row, or start fresh; retain historical days for Daily/Weekly views
    let now = now_epoch();
    let today = local_parts(now).date;
    let state = Arc::new(Mutex::new({
        let c = conn.lock().unwrap_or_else(|e| e.into_inner());
        let mut st = store::load_today(&c, &today).unwrap_or_else(|| {
            println!("[state] fresh day {today}");
            DayState::new(&today)
        });
        let hist = store::load_history(&c, &today, st.last_wh);
        st.history_days_kwh = hist.days_kwh;
        st.history_weeks_kwh = hist.weeks_kwh;
        st
    }));
    {
        let st = state.lock().unwrap_or_else(|e| e.into_inner());
        println!(
            "[state] {} loaded: {} buckets set, peak {} W, last wh {}, {} history day(s)",
            st.date,
            st.kwh.iter().filter(|k| **k >= 0.0).count(),
            st.peak_w,
            st.last_wh,
            st.history_days_kwh.iter().filter(|k| **k >= 0.0).count()
        );
    }

    // OTA startup: fetch/verify/cache the configured release; a fetch
    // failure only disables OTA for this run.
    let mut ota_serve: Option<OtaServeState> = None;
    if cfg.ota.enabled {
        let src = releases::ReleaseSource::from_config(&cfg.ota);
        let dir = releases::cache_dir(&cfg.db_path);
        match releases::ensure_cached_release(&releases::HttpTransport::new(), &src, &dir) {
            Ok((rel, outcome)) => {
                let origin = match outcome {
                    releases::CacheOutcome::CacheHit => "cache",
                    releases::CacheOutcome::FetchedFresh => "fetched + cached",
                };
                let mode = match cfg.ota.mode {
                    OtaMode::Auto => "auto",
                    OtaMode::LogOnly => "log-only",
                };
                println!(
                    "[ota] verified release {} ready (sha256 {}, {} bytes, {origin}, mode {mode})",
                    rel.fw,
                    rel.sha256_hex,
                    rel.bytes.len()
                );
                ota_serve = Some(OtaServeState {
                    params: OtaParams::from_config(&cfg.ota),
                    release: Some(rel),
                });
            }
            Err(e) => {
                eprintln!("[ota] {e} — OTA unavailable this run; push stream continues")
            }
        }
    }

    // Envoy poller thread
    {
        let state = state.clone();
        let conn = conn.clone();
        let envoy = EnvoyClient::new(&cfg.envoy_host, &cfg.envoy_token);
        // remote-history pusher: env-configured (specs/spec-remote-history.md);
        // unset REMOTE_URL/PUSH_TOKEN = disabled (one-time log), identical polling;
        // optional REMOTE_PUSH_INTERVAL_S (default 1800 s) spaces out push ATTEMPTS
        // so quiet periods let the remote's Neon Postgres sleep (its free tier
        // suspends compute after ~5 idle minutes and CU-hours are finite)
        let mut remote = RemotePusher::from_env();
        let interval = cfg.poll_interval_s.max(5);
        let mut consecutive_failures: u32 = 0;
        std::thread::spawn(move || loop {
            let t0 = std::time::Instant::now();
            let mut prepared = None;
            match envoy.fetch() {
                Ok(r) => {
                    if consecutive_failures > 0 {
                        println!(
                            "[poll] recovered after {consecutive_failures} consecutive failed poll(s)"
                        );
                        consecutive_failures = 0;
                    }
                    let now = now_epoch();
                    let lp = local_parts(now);
                    let mut st = state.lock().unwrap_or_else(|e| e.into_inner());
                    buckets::apply_sample(
                        &mut st,
                        &buckets::Sample {
                            wh_today: r.wh_today,
                            watts_now: r.watts_now,
                            now,
                        },
                        &lp.date,
                        lp.bucket,
                    );
                    st.wh_7day = r.wh_7day;
                    let c = conn.lock().unwrap_or_else(|e| e.into_inner());
                    let saved = store::save_today(&c, &st);
                    if let Err(e) = &saved {
                        eprintln!("[poll] db save failed: {e}");
                    }
                    let hist = store::load_history(&c, &lp.date, st.last_wh);
                    st.history_days_kwh = hist.days_kwh;
                    st.history_weeks_kwh = hist.weeks_kwh;
                    println!(
                        "[poll] {} W, {} Wh today, {} Wh 7d ({:?})",
                        r.watts_now,
                        r.wh_today,
                        r.wh_7day,
                        t0.elapsed()
                    );
                    // snapshot the remote batch cheaply under the state lock;
                    // the actual push happens AFTER the lock is released (see
                    // below) so the 1 s board feed is never delayed by the remote.
                    // Spec: push only after the SUCCESSFUL SQLite write — a
                    // failed save pushes nothing (and advances no snapshot);
                    // `resync` reconciles local and remote if they diverge.
                    prepared = if saved.is_ok() {
                        remote.as_ref().map(|rp| rp.prepare(&st))
                    } else {
                        None
                    };
                }
                Err(e) => {
                    consecutive_failures += 1;
                    eprintln!(
                        "[poll] Envoy poll failed — serving cached state \
                         (consecutive failures: {consecutive_failures})"
                    );
                    for line in e.lines() {
                        eprintln!("[poll]   {line}");
                    }
                    if consecutive_failures % 10 == 0 {
                        eprintln!(
                            "[poll] WARNING: {consecutive_failures} consecutive Envoy polls \
                             failed; the board is still being served cached data"
                        );
                    }
                }
            }
            if let Some(rp) = remote.as_mut() {
                // The cycle's full remote step (see remote_push.rs): the
                // current-day batch rides in (None when the SQLite save
                // failed); a pending midnight closeout — armed whenever the
                // last successful push predates the live day — is rebuilt
                // from the old day's FINAL SAVED SQLite row here, obeying
                // the SAME interval gate and combined into ONE ingest with
                // the current day when due, so the gate can never silently
                // drop the previous date's final rows (review P1).
                let prep = prepared.take();
                rp.push_cycle(prep, |date| {
                    let c = conn.lock().unwrap_or_else(|e| e.into_inner());
                    store::load_today(&c, date)
                });
            }
            let spent = t0.elapsed();
            if spent < Duration::from_secs(interval) {
                std::thread::sleep(Duration::from_secs(interval) - spent);
            }
        });
    }

    let listener = match TcpListener::bind(("0.0.0.0", cfg.listen_port)) {
        Ok(l) => l,
        Err(e) => {
            eprintln!(
                "solar-push-server: cannot bind 0.0.0.0:{}: {e}",
                cfg.listen_port
            );
            std::process::exit(1);
        }
    };
    println!(
        "[push] listening on 0.0.0.0:{} (board: PUSH_SERVER_HOST/PORT in secrets.h)",
        cfg.listen_port
    );
    if let Err(e) = serve_with_ota(listener, state, ota_serve) {
        eprintln!("[push] accept loop failed: {e}");
        std::process::exit(1);
    }
}

/// The resync CLI: parse the target, check env config (before anything
/// else is read — the clear unset-CONFIG error exits nonzero with nothing
/// pushed), then walk local dates through the shared upsert path.
fn resync_cli(args: &[String]) -> i32 {
    let target = match resync_target(args) {
        Ok(Some(t)) => t,
        Ok(None) => return 0, // --help already printed
        Err(()) => return 1,
    };
    let url = std::env::var("REMOTE_URL").ok().filter(|u| !u.trim().is_empty());
    let token = std::env::var("PUSH_TOKEN").ok().filter(|t| !t.trim().is_empty());
    let (Some(url), Some(token)) = (url, token) else {
        eprintln!(
            "resync: REMOTE_URL and PUSH_TOKEN must both be set in the environment — \
             no destination, nothing was pushed"
        );
        eprintln!("{RESYNC_HELP}");
        return 1;
    };
    let cfg = match config::load("config.toml") {
        Ok(c) => c,
        Err(e) => {
            eprintln!("solar-push-server: {e}");
            return 1;
        }
    };
    let conn = match store::open(&cfg.db_path) {
        Ok(c) => c,
        Err(e) => {
            eprintln!("solar-push-server: cannot open db {}: {e}", cfg.db_path);
            return 1;
        }
    };
    let (start, end) = match resync::resolve(&conn, &target) {
        Ok(Some(range)) => range,
        Ok(None) => {
            println!("[resync] no local day rows in SQLite — nothing to push");
            return 0;
        }
        Err(e) => {
            eprintln!("solar-push-server: {e}");
            return 1;
        }
    };
    match resync::run(&conn, start, end, url.trim(), token.trim()) {
        Ok(summary) => {
            println!("{}", resync::format_summary(&start, &end, &summary));
            resync::exit_code(&summary)
        }
        Err(e) => {
            eprintln!("solar-push-server: {e}");
            1
        }
    }
}

/// Parse `resync`'s flags: exactly one of `--from YYYY-MM-DD` / `--full`
/// (anything else is usage), or `--help`. `Ok(None)` = help already
/// printed (exit 0), `Err(())` = usage error (exit 1).
fn resync_target(args: &[String]) -> Result<Option<ResyncTarget>, ()> {
    if args.iter().any(|a| a == "--help" || a == "-h") {
        println!("{RESYNC_HELP}");
        return Ok(None);
    }
    match args {
        [flag, val] if flag == "--from" => {
            match NaiveDate::parse_from_str(val, "%Y-%m-%d") {
                Ok(from) => Ok(Some(ResyncTarget::From { from })),
                Err(_) => {
                    eprintln!("resync: --from expects YYYY-MM-DD, got '{val}'");
                    Err(())
                }
            }
        }
        [flag] if flag == "--full" => Ok(Some(ResyncTarget::Full)),
        _ => {
            eprintln!("resync: expected exactly one of --from YYYY-MM-DD or --full");
            eprintln!("{RESYNC_HELP}");
            Err(())
        }
    }
}
