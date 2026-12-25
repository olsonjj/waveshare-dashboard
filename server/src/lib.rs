//! solar-push-server — host side of the push-based solar dashboard.
//! 60 s Envoy polling, SQLite persistence, and a 1 s newline-delimited
//! JSON push of the complete screen state (`specs/spec.md`, contract.rs).

pub mod buckets;
pub mod clock;
pub mod config;
pub mod contract;
pub mod envoy;
pub mod logging;
pub mod ota;
pub mod push;
pub mod remote_push;
pub mod releases;
pub mod resync;
pub mod store;
