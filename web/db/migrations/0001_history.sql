-- 0001_history.sql — remote history schema (spec-remote-history, ticket 01)
--
-- Two tables, both keyed on the host-local date string stored VERBATIM:
-- TEXT 'YYYY-MM-DD', never a date/timestamp type (the remote must never
-- re-derive a timezone; day boundaries are computed by the Rust server in
-- America/Los_Angeles — see specs/spec-history-tab.md Known Assumptions).
--
-- history_bucket — the 96-entry 15-minute series expanded to one row per
-- (date, bucket_idx). This key makes every ingest upsert idempotent and the
-- resync trivially safe. kwh/wh_start are NULL = no data (the local SQLite
-- -1.0/−1 sentinels map to NULL); never written as a fake zero.
--
-- history_day — the day-metadata sidecar, exactly one row per date
-- (PRIMARY KEY (date) makes duplicates impossible). Chosen over denormalizing
-- the metadata onto every bucket row so that the future GET /history is a
-- _single_ query — a LEFT JOIN on date:
--
--   SELECT b.date, b.bucket_idx, b.kwh, b.wh_start,
--          d.peak_w, d.last_wh, d.last_ts
--   FROM history_bucket b
--   LEFT JOIN history_day d USING (date)
--   WHERE b.date >= :from AND b.date <= :to
--   ORDER BY b.date, b.bucket_idx
--
-- ('YYYY-MM-DD' text compares lexicographically = chronologically, so the
-- range filter needs no date parsing either.)

CREATE TABLE history_bucket (
  date       TEXT             NOT NULL CHECK (date ~ '^[0-9]{4}-[0-9]{2}-[0-9]{2}$'),
  bucket_idx SMALLINT         NOT NULL CHECK (bucket_idx BETWEEN 0 AND 95),
  kwh        DOUBLE PRECISION NULL,
  wh_start   DOUBLE PRECISION NULL,
  PRIMARY KEY (date, bucket_idx)
);

CREATE TABLE history_day (
  date    TEXT         NOT NULL PRIMARY KEY CHECK (date ~ '^[0-9]{4}-[0-9]{2}-[0-9]{2}$'),
  peak_w  INTEGER      NULL,
  last_wh INTEGER      NULL,
  last_ts BIGINT       NULL
);
