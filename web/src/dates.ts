// dates.ts — pure "YYYY-MM-DD" calendar helpers for the dashboard
// (the harness unit seam, tested by test/dates.test.ts).
//
// All arithmetic is UTC-only, on purpose:
//
//  - The server's dates are Pacific "YYYY-MM-DD" strings. Stepping them
//    with the anchor's local UTC offset (the previous offsetDate) is
//    wrong across a DST transition: the offset belongs to the anchor,
//    not the target, so windows shifted by ±1 h — e.g. under
//    TZ=America/Los_Angeles, 2026-03-09 − 1 day yielded 2026-03-07 and
//    2026-11-01 + 1 day yielded 2026-11-01.
//
//  - In UTC there is no transition to cross: DST is a local-time
//    concept, so ±24 h steps on Date.UTC milliseconds are exact.
//
//  - The requested range uses the UTC "today", which is never behind
//    the server's Pacific date, so a viewer in any timezone still
//    includes the server's current day in [from, to]. Display anchors
//    ("today", best day/week) come from the payload, never the clock.
export function fmtUtc(d: Date): string {
  const pad = (n: number) => String(n).padStart(2, '0')
  return `${d.getUTCFullYear()}-${pad(d.getUTCMonth() + 1)}-${pad(d.getUTCDate())}`
}

// Parse a "YYYY-MM-DD" string into a UTC Date (midnight UTC).
export function parseUtcDate(date: string): Date {
  return new Date(
    Date.UTC(+date.slice(0, 4), +date.slice(5, 7) - 1, +date.slice(8, 10)),
  )
}

// "YYYY-MM-DD" shifted by whole calendar days — no parsing, no local
// time, no DST edge (24 h steps on the UTC timeline are exact).
export function offsetDate(anchor: string, deltaDays: number): string {
  const d = parseUtcDate(anchor)
  d.setUTCDate(d.getUTCDate() + deltaDays)
  return fmtUtc(d)
}

// Monday of the anchor's Mon–Sun week (device: local_date_offset).
// Day-of-week is date-based, so UTC getters give the same weekday the
// browser-local form used to — without touching local time.
export function weekStartOf(date: string): string {
  const dow = parseUtcDate(date).getUTCDay()
  const back = dow === 0 ? 6 : dow - 1
  return offsetDate(date, -back)
}
