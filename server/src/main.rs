//! main.rs — service entry point: `just run` (or `cargo run` from server/).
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

use solar_push_server::buckets::{self, DayState};
use solar_push_server::clock::local_parts;
use solar_push_server::config;
use solar_push_server::envoy::EnvoyClient;
use solar_push_server::ota::{OtaMode, OtaParams};
use solar_push_server::push::{now_epoch, serve_with_ota, OtaServeState};
use solar_push_server::releases;
use solar_push_server::store;

fn main() {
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

    // OTA startup: fetch / verify / cache the configured release and log
    // it. The verified image is then wired into the connection loop: a
    // board whose hello reports a different build is offered the update
    // as paced base64 chunks on this same socket (spec-ota). Any fetch
    // failure only disables OTA for this run — the 1 s push stream is
    // unaffected either way.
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
        let interval = cfg.poll_interval_s.max(5);
        std::thread::spawn(move || loop {
            let t0 = std::time::Instant::now();
            match envoy.fetch() {
                Ok(r) => {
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
                    if let Err(e) = store::save_today(&c, &st) {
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
                }
                Err(e) => eprintln!("[poll] {e} — serving cached state"),
            }
            // first poll runs immediately at startup; then every interval
            let spent = t0.elapsed();
            if spent < Duration::from_secs(interval) {
                std::thread::sleep(Duration::from_secs(interval) - spent);
            }
        });
    }

    // TCP pusher: accept loop on this thread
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
