// dashboard.tsx — web port of the board's two-tab dashboard (see
// firmware/src/dashboard_ui.cpp + ui_tokens.h for the mirrored design tokens;
// palette lives in dashboard.css). One seam: the production GET /history
// endpoint, polled every 60 s — a 30-day window serves both tabs (Solar:
// today's buckets + 7-day yield; History: 30 daily / 26 weekly kWh bars).
// "Today"/the anchor date comes from the payload (the pusher's date), never
// the browser clock, so off-timezone viewers see the day the server fills.
import { useEffect, useState } from 'react'
import type { HistoryBucketRow, HistoryDay, HistoryResponse } from '~/history.ts'

const POLL_MS = 60_000
const BUCKETS_PER_DAY = 96 // 15-minute slots; index 0 = 12:00 AM (device parity)
const HOUR_SPAN_MIN = 15
const N_HIST_DAYS = 30 // device: 30 daily bars
const N_HIST_WEEKS = 26 // device: 26 Mon-Sun weekly bars

// Pure derivations — exported for the (future) harness unit seam.
export function fmtDate(d: Date): string {
  const pad = (n: number) => String(n).padStart(2, '0')
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`
}

// "YYYY-MM-DD" (verbatim-text territory; parse-free arithmetic lives in UTC).
function offsetDate(anchor: string, deltaDays: number): string {
  const t = Date.UTC(+anchor.slice(0, 4), +anchor.slice(5, 7) - 1, +anchor.slice(8, 10))
  return fmtDate(new Date(t + deltaDays * 86_400_000 + new Date(t).getTimezoneOffset() * 60_000))
}

// Monday of the anchor's local Mon–Sun week (device: local_date_offset).
export function weekStartOf(date: string): string {
  const d = new Date(+date.slice(0, 4), +date.slice(5, 7) - 1, +date.slice(8, 10))
  const back = d.getDay() === 0 ? 6 : d.getDay() - 1
  return fmtDate(new Date(d.getFullYear(), d.getMonth(), d.getDate() - back))
}

export function sumKwh(rows: HistoryBucketRow[]): number {
  return rows.reduce((acc, r) => acc + (r.kwh ?? 0), 0)
}

// Latest date across both collections in ONE pass — verbatim dates compare
// lexicographically = chronologically (the same property the /history range
// filter relies on), so no parse and no sort. O(n) over the whole payload
// per render instead of the previous two O(n log n) sorts
// (vercel-react-best-practices: js-min-max-loop, js-combine-iterations).
export function latestDate(rows: HistoryBucketRow[], days: HistoryDay[]): string | null {
  let max: string | null = null
  for (const r of rows) if (max === null || r.date > max) max = r.date
  for (const d of days) if (max === null || d.date > max) max = d.date
  return max
}

// The in-flight bucket's kWh is the energy accrued in the current 15-minute
// slot, so ×4 slots/hour gives the trailing-quarter average kW ("now-ish"
// power, ≤ 1 poll stale). No kWh sample ⇒ not measurable right now.
export function currentKw(rows: HistoryBucketRow[]): number | null {
  const last = rows.at(-1) ?? null
  if (!last || last.kwh === null) return null
  return last.kwh * (60 / HOUR_SPAN_MIN)
}

// The device's day chart: 96 slots, amber bars, the newest slot green,
// negative/missing slots render no bar.
export function chartSeries(rows: HistoryBucketRow[]): number[] {
  const slots = Array<number>(BUCKETS_PER_DAY).fill(NaN)
  for (const r of rows) {
    if (r.bucket_idx === null || r.bucket_idx < 0 || r.bucket_idx >= BUCKETS_PER_DAY) continue
    slots[r.bucket_idx] = r.kwh ?? NaN
  }
  return slots
}

// The device rounds the grid up to a 2.0 kWh multiple so the 4-interval
// labels stay clean; floor of 2.0 keeps the all-morning-zero grid stable.
export function niceMax(kwhMax: number): number {
  return Math.max(2.0, Math.ceil(kwhMax / 2.0) * 2.0)
}

const kwhFmt = (kwh: number) => kwh.toFixed(2)
const kwFmt = (kw: number) => (kw < 10 ? kw.toFixed(2) : Math.round(kw).toString())
const wFmt = (w: number) => w.toLocaleString('en-US')

function clockOf(tsMs: number): string {
  const d = new Date(tsMs)
  const pad = (n: number) => String(n).padStart(2, '0')
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`
}

// "Mon D" (device MONTH_ABBR form, used by the BEST DAY/week cards).
function dayLabel(date: string): string {
  const months = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec']
  return `${months[+date.slice(5, 7) - 1]} ${+date.slice(8, 10)}`
}

// "M/D" (device x-axis label form).
function mdOf(date: string): string {
  return `${+date.slice(5, 7)}/${+date.slice(8, 10)}`
}

/* ---------------- history-tab derivations (device parity) ---------------- */

// 30 daily totals anchored at `anchor` (index 29 = anchor = today); missing
// days are gaps (NaN), never 0.0. One pass over the window's rows.
export function dailySeries(
  rows: HistoryBucketRow[],
  anchor: string,
  n = N_HIST_DAYS,
): { dates: string[]; totals: number[] } {
  const dates = Array.from({ length: n }, (_, i) => offsetDate(anchor, i - (n - 1)))
  const totals = dates.map(() => NaN)
  const byDate = new Map<string, number>()
  for (const r of rows) {
    if (r.kwh === null) continue
    byDate.set(r.date, (byDate.get(r.date) ?? 0) + r.kwh)
  }
  for (let i = 0; i < n; i++) {
    const v = byDate.get(dates[i])
    if (v !== undefined) totals[i] = v
  }
  return { dates, totals }
}

// 26 Mon–Sun totals anchored at the anchor's week (index 25 = current week,
// the LIVE bar); missing weeks are gaps. The web port derives weeks from the
// same 30-day window as daily (the device reads its own SQLite instead).
export function weeklySeries(
  rows: HistoryBucketRow[],
  anchor: string,
  n = N_HIST_WEEKS,
): { starts: string[]; totals: number[] } {
  const currentMonday = weekStartOf(anchor)
  const starts = Array.from({ length: n }, (_, i) => offsetDate(currentMonday, (i - (n - 1)) * 7))
  const totals = starts.map(() => NaN)
  const byWeek = new Map<string, number>()
  for (const r of rows) {
    if (r.kwh === null) continue
    const ws = weekStartOf(r.date)
    byWeek.set(ws, (byWeek.get(ws) ?? 0) + r.kwh)
  }
  for (let i = 0; i < n; i++) {
    const v = byWeek.get(starts[i])
    if (v !== undefined) totals[i] = v
  }
  return { starts, totals }
}

// The device's summary semantics: total/avg/best are over RECORDED periods
// only (gaps excluded); the pill shows "N / <window>".
export function histSummary(totals: number[]): { count: number; total: number; avg: number; bestIdx: number } {
  let count = 0
  let total = 0
  let bestIdx = -1
  totals.forEach((v, i) => {
    if (!Number.isFinite(v)) return
    count += 1
    total += v
    if (bestIdx === -1 || v >= totals[bestIdx]) bestIdx = i
  })
  return { count, total, avg: count > 0 ? total / count : 0, bestIdx }
}

// Device ymax: step-multiple ceil (4.0 kWh per interval daily, 40.0 weekly).
export function histYmax(peakKwh: number, mode: 'daily' | 'weekly'): number {
  const step = mode === 'daily' ? 4.0 : 40.0
  return Math.max(step, Math.ceil(peakKwh / step) * step)
}

type Load =
  | { state: 'loading' }
  | { state: 'error'; message: string }
  | { state: 'ready'; payload: HistoryResponse; fetchedAt: number }

function useDashboardData(): Load {
  const [load, setLoad] = useState<Load>({ state: 'loading' })

  useEffect(() => {
    let alive = true
    // One request serves both tabs: the trailing 30 days give today's
    // buckets, the 7-day yield, and the history window.
    async function pull() {
      const today = fmtDate(new Date())
      const from = fmtDate(new Date(Date.now() - (N_HIST_DAYS - 1) * 86_400_000))
      try {
        const res = await fetch(`/history?from=${from}&to=${today}`)
        if (!res.ok) throw new Error(`GET /history → ${res.status}`)
        const payload = (await res.json()) as HistoryResponse
        if (alive) setLoad({ state: 'ready', payload, fetchedAt: Date.now() })
      } catch (cause) {
        if (alive) setLoad({ state: 'error', message: (cause as Error).message })
      }
    }
    void pull()
    const timer = setInterval(pull, POLL_MS)
    return () => {
      alive = false
      clearInterval(timer)
    }
  }, [])

  return load
}

function Pill(props: { text: string; className: string }) {
  return (
    <span className={`inline-flex items-center gap-1 rounded-full px-2.5 py-1 text-[11px] font-semibold tracking-wide ${props.className}`}>
      {props.text}
    </span>
  )
}

function Card(props: { accent: string; title: string; children: React.ReactNode }) {
  return (
    <section className="relative overflow-hidden rounded-lg border border-dash-border bg-dash-panel p-5 pl-6">
      {/* the device's 4px left accent bar (card_accent) */}
      <span className="absolute top-3 bottom-3 left-0 w-1 rounded-full" style={{ background: props.accent }} />
      <h2 className="text-[11px] font-semibold tracking-[0.18em] text-dash-dim">{props.title}</h2>
      {props.children}
    </section>
  )
}

function TabButton(props: { text: string; active: boolean; onClick: () => void }) {
  return (
    <button
      onClick={props.onClick}
      className={`pointer-events-auto rounded-md border px-3.5 py-1.5 text-xs font-semibold tracking-[0.14em] transition-colors ${
        props.active
          ? 'border-dash-amber/60 bg-dash-amber-tint text-dash-amber'
          : 'border-dash-border bg-dash-panel text-dash-dim hover:border-dash-dim hover:text-dash-text'
      }`}
    >
      {props.text}
    </button>
  )
}

type Tab = 'solar' | 'history'

/* Static JSX hoisted out of render paths (rendering-hoist-jsx): identical
 * every render, built once at module load. Shared element objects are
 * immutable, so reuse across renders is safe. */
const DAY_X_AXIS = (
  <div className="mt-1 flex text-[10px] text-dash-faint">
    <span className="flex-1">12:00 AM</span>
    <span className="flex-1 text-center">6:00 AM</span>
    <span className="flex-1 text-center">12:00 PM</span>
    <span className="flex-1 text-center">6:00 PM</span>
    <span className="w-2 text-right">24</span>
  </div>
)

// Device-parity x-index tables (dashboard_ui.cpp XIDX_D / XIDX_W constant
// tables) — allocated once, not per render of HistoryPanel.
const XIDX_D: readonly number[] = [0, 5, 10, 15, 20, 25, 29]
const XIDX_W: readonly number[] = [0, 5, 10, 15, 20, 25]

export default function Dashboard() {
  const load = useDashboardData()
  const [tab, setTab] = useState<Tab>('solar')

  const body = load.state === 'ready' ? load.payload : null
  const rows = body?.rows ?? []
  const daysMeta = body?.days ?? []

  // payload-anchored "today": the pusher's date, one pass, no sort
  const today = latestDate(rows, daysMeta)
  const todayRows = rows.filter((r) => r.date === today)
  const slots = todayRows.length > 0 ? chartSeries(todayRows) : []
  const activeLast = slots.toReversed().findIndex((v) => !Number.isNaN(v))
  const lastLiveIdx = activeLast === -1 ? -1 : BUCKETS_PER_DAY - 1 - activeLast

  const yieldToday = todayRows.length > 0 ? sumKwh(todayRows) : null
  const todayMeta = daysMeta.find((d) => d.date === today)
  const peakW = todayMeta?.peak_w ?? null
  const nowKw = currentKw(todayRows)
  const lastUpdated = todayMeta?.last_ts !== null && todayMeta?.last_ts ? clockOf(todayMeta.last_ts * 1000) : null
  const live = load.state === 'ready' // ready ⇒ served within this poll round

  // Trailing-7-day yield from the daily series (gaps excluded, like the device).
  const dailyToday = today ? dailySeries(rows, today) : { dates: [], totals: [] }
  const yieldWeek = dailyToday.totals.slice(-7).reduce((a, v) => a + (Number.isFinite(v) ? v : 0), 0)

  const kwhMax = niceMax(
    slots.reduce((m, v) => (Number.isFinite(v) && v > m ? v : m), 0),
  )

  return (
    <div className="min-h-dvh bg-dash-bg text-dash-text" style={{ fontFamily: 'ui-sans-serif, system-ui, sans-serif' }}>
      <div className="mx-auto max-w-5xl px-4 py-6">
        {/* header: the two device tabs + LIVE / network pills */}
        <header className="mb-4 flex items-center justify-between gap-3 rounded-lg border border-dash-border bg-dash-panel-deep px-4 py-3">
          <div className="flex items-center gap-2">
            <TabButton text="SOLAR TELEMETRY" active={tab === 'solar'} onClick={() => setTab('solar')} />
            <TabButton text="HISTORY" active={tab === 'history'} onClick={() => setTab('history')} />
            {live && <Pill text="LIVE" className="ml-1 bg-dash-amber-tint text-dash-amber" />}
          </div>
          <div className="flex items-center gap-3">
            {lastUpdated && <Pill text={`Last updated: ${lastUpdated}`} className="bg-dash-amber-tint text-dash-amber" />}
            {load.state === 'error' && <Pill text="NETWORK LOST" className="bg-[#2A1210] text-dash-danger" />}
          </div>
        </header>

        {tab === 'solar' && (
          <>
            <div className="grid gap-4 sm:grid-cols-2">
              <Card accent="var(--color-dash-amber)" title="CURRENT POWER">
                <div className="mt-1 flex items-baseline gap-3">
                  <span className="text-6xl leading-none font-light tabular-nums text-dash-amber" title="last 15-min slot × 4 (trailing-quarter kW)">
                    {nowKw === null ? '–' : kwFmt(nowKw)}
                  </span>
                  <span className="text-lg text-dash-dim">kW</span>
                </div>
                <div className="mt-2 flex items-center gap-2 text-sm text-dash-green">
                  {/* the device's green "up" triangle */}
                  <span className="inline-block h-0 w-0 border-x-[6px] border-b-[8px] border-x-transparent border-b-dash-green" />
                  {peakW === null ? 'Peak — kW' : `Peak ${kwFmt(peakW / 1000)} kW`}
                </div>
              </Card>

              <Card accent="var(--color-dash-green)" title="TOTAL YIELD TODAY">
                <div className="mt-1 flex items-baseline gap-3">
                  <span className="text-6xl leading-none font-light tabular-nums text-dash-green">
                    {yieldToday === null ? '–' : kwhFmt(yieldToday)}
                  </span>
                  <span className="text-lg text-dash-dim">kWh</span>
                </div>
                <div className="mt-2 text-sm text-dash-green">7 Day Yield {kwhFmt(yieldWeek)} kWh</div>
              </Card>
            </div>

            {/* day chart: SOLAR GENERATION - TODAY (96 × 15-min bars, last = live) */}
            <section className="mt-4 rounded-lg border border-dash-border bg-dash-panel p-4">
              <div className="mb-3 flex items-baseline justify-between">
                <h2 className="text-xs font-semibold tracking-[0.18em] text-dash-text">SOLAR GENERATION - TODAY</h2>
                <span className="text-[11px] text-dash-faint">{today ? `day ${today} · times browser-local` : 'no data'}</span>
              </div>
              <div className="relative h-56">
                {/* grid: 4 intervals over niceMax, matching the device labels (max/4 × 4) */}
                {[0.25, 0.5, 0.75, 1].map((f) => (
                  <div
                    key={f}
                    className="absolute inset-x-0 border-t border-dash-grid"
                    style={{ bottom: `${f * 100}%` }}
                  >
                    <span className="absolute -top-2 right-0 text-[10px] tabular-nums text-dash-faint" style={{ right: 0 }}>
                      {kwhFmt(kwhMax * f)}
                    </span>
                  </div>
                ))}
                <div className="absolute inset-x-0 bottom-0 border-t border-dash-grid" />
                <div className="flex h-full items-end gap-[2px]">
                  {Array.from({ length: BUCKETS_PER_DAY }, (_, i) => {
                    const v = slots[i] ?? NaN
                    const h = Number.isFinite(v) ? (v / kwhMax) * 100 : 0
                    const isLive = i === lastLiveIdx
                    return (
                      <div key={i} className="flex h-full flex-1 items-end" title={`${fmtSlot(i)} — ${Number.isFinite(v) ? `${kwhFmt(v)} kWh` : 'no data'}`}>
                        <div
                          className="w-full rounded-sm transition-[height] duration-500"
                          style={{
                            height: `${h}%`,
                            background: isLive ? 'var(--color-dash-green)' : h > 0 ? 'var(--color-dash-amber)' : 'transparent',
                          }}
                        />
                      </div>
                    )
                  })}
                </div>
              </div>
              {/* x-axis: quarter-day boundaries (device labels every 6 h) */}
              {DAY_X_AXIS}
            </section>

            {/* day metadata: what the Rust day-table holds, shown verbatim */}
            <section className="mt-4 grid gap-4 sm:grid-cols-3">
              <Card accent="var(--color-dash-cyan)" title="LAST RECORDED WH">
                <div className="mt-1 text-2xl font-light tabular-nums">
                  {todayMeta?.last_wh === null || todayMeta?.last_wh === undefined ? '–' : wFmt(todayMeta.last_wh)}
                  <span className="ml-2 text-xs text-dash-dim">Wh · ts {todayMeta?.last_ts ?? '–'}</span>
                </div>
              </Card>
              <Card accent="var(--color-dash-cyan)" title="PEAK POWER">
                <div className="mt-1 text-2xl font-light tabular-nums">
                  {peakW === null ? '–' : wFmt(peakW)}
                  <span className="ml-2 text-xs text-dash-dim">W</span>
                </div>
              </Card>
              <Card accent="var(--color-dash-cyan)" title="RECORDED DAYS">
                <div className="mt-1 text-2xl font-light tabular-nums">
                  {daysMeta.length}
                  <span className="ml-2 text-xs text-dash-dim">in window</span>
                </div>
              </Card>
            </section>
          </>
        )}

        {tab === 'history' && today && <HistoryPanel rows={rows} anchor={today} />}
        {tab === 'history' && !today && (
          <p className="mt-8 text-sm text-dash-dim">No history yet — waiting for the first push.</p>
        )}

        {load.state === 'error' && (
          <p className="mt-4 text-sm text-dash-danger">Could not reach /history — retrying every 60 s. ({load.message})</p>
        )}
        <p className="mt-4 text-[11px] text-dash-faint">
          web port of the 7&quot; device dashboard · data from GET /history (Neon, pushed by the Rust server every 60 s)
        </p>
      </div>
    </div>
  )
}

// bucket_idx → "6:15 AM" (slot START; index i spans i*15 .. (i+1)*15 min).
export function fmtSlot(idx: number): string {
  const minutes = idx * HOUR_SPAN_MIN
  const h24 = Math.floor(minutes / 60)
  const mm = String(minutes % 60).padStart(2, '0')
  const h12 = h24 % 12 === 0 ? 12 : h24 % 12
  return `${h12}:${mm} ${h24 < 12 ? 'AM' : 'PM'}`
}

/* ------------------------------- history tab ------------------------------ */

// The History panel: chart (daily 30 / weekly 26 bars, last = live), the
// window-total card (pill "N / window", hero total, avg line) and the
// best-period card — device parity from build_history_summary_cards.
function HistoryPanel(props: { rows: HistoryBucketRow[]; anchor: string }) {
  const [mode, setMode] = useState<'daily' | 'weekly'>('daily')
  const daily = dailySeries(props.rows, props.anchor)
  const weekly = weeklySeries(props.rows, props.anchor)

  const active = mode === 'daily' ? daily : weekly
  const values = active.totals
  const n = values.length
  const liveIdx = n - 1 // last index = the LIVE period (device pooling)
  const { count, total, avg, bestIdx } = histSummary(values)
  const ymax = histYmax(
    values.reduce((m, v) => (Number.isFinite(v) && v > m ? v : m), 0),
    mode,
  )

  // x-axis labels: every 5th index + the live period (device XIDX tables)
  const xIdxs = mode === 'daily' ? XIDX_D : XIDX_W
  const xLabel = (idx: number): string => {
    if (idx === liveIdx) return mode === 'daily' ? 'Today' : 'This wk'
    return mdOf(mode === 'daily' ? (active as { dates: string[] }).dates[idx] : (active as { starts: string[] }).starts[idx])
  }
  const bestLabel =
    bestIdx === -1
      ? 'No data yet'
      : mode === 'daily'
        ? dayLabel((active as { dates: string[] }).dates[bestIdx])
        : `Wk of ${dayLabel((active as { starts: string[] }).starts[bestIdx])}`

  return (
    <>
      <div className="grid gap-4 sm:grid-cols-2">
        {/* left: window total (device: 30 DAY TOTAL / 26 WEEK TOTAL) */}
        <Card accent="var(--color-dash-green)" title={mode === 'daily' ? '30 DAY TOTAL' : '26 WEEK TOTAL'}>
          <div className="absolute top-4 right-4">
            <Pill text={`${count} / ${mode === 'daily' ? '30 days' : '26 wks'}`} className="bg-dash-amber-tint text-dash-amber" />
          </div>
          <div className="mt-1 flex items-baseline gap-3">
            <span className="text-6xl leading-none font-light tabular-nums">{count === 0 ? '––.–' : total.toFixed(1)}</span>
            <span className="text-lg font-semibold text-dash-green">kWh</span>
          </div>
          <div className="mt-2 flex items-center gap-2 text-sm text-dash-green">
            <span className="inline-block h-0 w-0 border-x-[6px] border-b-[8px] border-x-transparent border-b-dash-green" />
            {count === 0 ? `Avg --.- kWh / ${mode === 'daily' ? 'day' : 'wk'}` : `Avg ${avg.toFixed(1)} kWh / ${mode === 'daily' ? 'day' : 'wk'}`}
          </div>
        </Card>

        {/* right: best period (amber card) */}
        <Card accent="var(--color-dash-amber)" title={mode === 'daily' ? 'BEST DAY' : 'BEST WEEK'}>
          <div className="mt-1 flex items-baseline gap-3">
            <span className="text-6xl leading-none font-light tabular-nums">{bestIdx === -1 ? '––.–' : values[bestIdx].toFixed(1)}</span>
            <span className="text-lg font-semibold text-dash-amber">kWh</span>
          </div>
          <div className="mt-2 flex items-center gap-2 text-sm text-dash-green">
            <span className="inline-block h-0 w-0 border-x-[6px] border-b-[8px] border-x-transparent border-b-dash-green" />
            {bestLabel}
          </div>
        </Card>
      </div>

      {/* chart card + mode toggle */}
      <section className="mt-4 rounded-lg border border-dash-border bg-dash-panel p-4">
        <div className="mb-3 flex items-center justify-between">
          <h2 className="text-xs font-semibold tracking-[0.18em] text-dash-text">
            {mode === 'daily' ? 'SOLAR GENERATION - 30 DAYS' : 'SOLAR GENERATION - 26 WEEKS'}
          </h2>
          <div className="flex overflow-hidden rounded-md border border-dash-border text-[10px] font-semibold tracking-widest">
            {(['daily', 'weekly'] as const).map((m) => (
              <button
                key={m}
                onClick={() => setMode(m)}
                className={`px-3 py-1.5 ${mode === m ? 'bg-dash-amber-tint text-dash-amber' : 'text-dash-dim hover:text-dash-text'}`}
              >
                {m.toUpperCase()}
              </button>
            ))}
          </div>
        </div>
        <div className="relative h-64">
          {/* y grid: 4 intervals, integer labels when integral (device y labels) */}
          {[1, 0.75, 0.5, 0.25, 0].map((f) => {
            const val = ymax * f
            return (
              <div key={f} className="absolute inset-x-0 border-t border-dash-grid" style={{ bottom: `${f * 100}%` }}>
                <span className="absolute -top-2 left-0 text-[10px] tabular-nums text-dash-faint">{val === Math.floor(val) ? String(Math.round(val)) : val.toFixed(1)}</span>
              </div>
            )
          })}
          <div className="flex h-full items-end px-6">
            <div className="flex h-full flex-1 items-end gap-1">
              {Array.from({ length: n }, (_, i) => {
                const v = values[i]
                const h = Number.isFinite(v) ? (v / ymax) * 100 : 0
                const isBest = i === bestIdx && count > 1
                return (
                  <div key={i} className="flex h-full flex-1 items-end" title={histTooltip(active, i, mode)}>
                    <div
                      className={`mx-auto w-3/5 rounded-sm transition-[height] duration-500 ${i === liveIdx ? 'rounded-t' : ''}`}
                      style={{
                        height: `${h}%`,
                        background: i === liveIdx ? 'var(--color-dash-green)' : isBest ? 'var(--color-dash-yellow)' : h > 0 ? 'var(--color-dash-amber)' : 'transparent',
                      }}
                    />
                  </div>
                )
              })}
            </div>
          </div>
        </div>
        <div className="mt-1 flex px-6 text-[10px] text-dash-faint">
          {xIdxs.map((idx) => (
            <span key={idx} className="flex-1">{xLabel(idx)}</span>
          ))}
          <span className="w-1" />
        </div>
      </section>
    </>
  )
}

function histTooltip(active: { dates?: string[]; starts?: string[]; totals: number[] }, idx: number, mode: 'daily' | 'weekly'): string {
  const v = active.totals[idx]
  const kwh = Number.isFinite(v) ? `${v.toFixed(2)} kWh` : 'no data'
  if (mode === 'daily') return `${active.dates?.[idx] ?? ''} — ${kwh}`
  return `Wk of ${active.starts?.[idx] ?? ''} — ${kwh}`
}
