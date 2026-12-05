// dates.test.ts — regression tests for the pure calendar helpers
// (src/dates.ts). Pins the DST fix: the former offsetDate mixed the
// anchor's local UTC offset with 24 h UTC steps, which shifted windows
// by a day across transitions. Reproductions (TZ-independent now — the
// helpers do no local-time conversions, so these pass under any TZ):
//
//   TZ=America/Los_Angeles, before the fix:
//     offsetDate("2026-03-09", -1) → 2026-03-07   (should be 2026-03-08)
//     offsetDate("2026-11-01", +1) → 2026-11-01   (should be 2026-11-02)
//
// Run: node --test test/dates.test.ts
import { strict as assert } from 'node:assert'
import { test } from 'node:test'

import { offsetDate, weekStartOf } from '../src/dates.ts'

test('offsetDate steps whole days exactly across a spring-forward (2026-03-08, LA)', () => {
  assert.equal(offsetDate('2026-03-09', -1), '2026-03-08') // was 2026-03-07
  assert.equal(offsetDate('2026-03-08', -1), '2026-03-07')
  assert.equal(offsetDate('2026-03-07', 1), '2026-03-08')
  assert.equal(offsetDate('2026-03-08', 1), '2026-03-09')
})

test('offsetDate steps whole days exactly across a fall-back (2026-11-01, LA)', () => {
  assert.equal(offsetDate('2026-11-01', 1), '2026-11-02') // was 2026-11-01
  assert.equal(offsetDate('2026-10-31', 1), '2026-11-01')
  assert.equal(offsetDate('2026-11-02', -1), '2026-11-01')
  assert.equal(offsetDate('2026-11-01', -1), '2026-10-31')
})

test('offsetDate is exact in the far window (30-day history, 26 weeks back)', () => {
  assert.equal(offsetDate('2026-03-09', -29), '2026-02-08')
  assert.equal(offsetDate('2026-03-09', -365), '2025-03-09') // no leap day in between
  assert.equal(offsetDate('2028-03-09', -366), '2027-03-09') // leap-year window
})

test('offsetDate round-trips a zero shift', () => {
  assert.equal(offsetDate('2024-02-29', 0), '2024-02-29')
})

test('weekStartOf lands on a Monday for every weekday', () => {
  // 2026-03-09 is a Monday
  assert.equal(weekStartOf('2026-03-09'), '2026-03-09')
  assert.equal(weekStartOf('2026-03-07'), '2026-03-02') // Sat → Mon
  assert.equal(weekStartOf('2026-03-08'), '2026-03-02') // Sun → Mon
  assert.equal(weekStartOf('2026-03-10'), '2026-03-09') // Tue → Mon
  // across the fall-back: 2026-11-01 is a Sunday
  assert.equal(weekStartOf('2026-11-01'), '2026-10-26')
  assert.equal(weekStartOf('2026-11-02'), '2026-11-02')
})

test('all computed dates are well-formed YYYY-MM-DD', () => {
  for (const d of [offsetDate('2026-01-01', -400), offsetDate('2026-06-15', 40), weekStartOf('2030-12-31')]) {
    assert.match(d, /^\d{4}-\d{2}-\d{2}$/)
  }
})
