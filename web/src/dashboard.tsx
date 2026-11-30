// dashboard.tsx — web replication of the board's Solar tab (see
// firmware/src/dashboard_ui.cpp + ui_tokens.h for the mirrored design tokens;
// palette lives in dashboard.css). Scoping: live data only — one seam,
// the production GET /history endpoint, polled every 60 s. Everything on
// the page derives from that single 7-day pull, so the page is "live"
// exactly as live as the pusher's cadence (in-flight bucket updated each
// poll; LAST BUCKET on the chart renders green like the device's live bar).
import { useEffect, useState } from 'react'
import type { HistoryBucketRow, HistoryResponse } from '~/history.ts'

const POLL_MS = 60_000
const BUCKETS_PER_DAY = 96 // 15-minute slots; index 0 = 12:00 AM (device parity)
const HOUR_SPAN_MIN = 15

// Pure derivations — exported for the (future) harness unit seam.
export function fmtDate(d: Date): string {
  const pad = (n: number) => String(n).padStart(2, '0')
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`
}

export function sumKwh(rows: HistoryBucketRow[]): number {
  return rows.reduce((acc, r) => acc + (r.kwh ?? 0), 0)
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

type Load =
  | { state: 'loading' }
  | { state: 'error'; message: string }
  | { state: 'ready'; payload: HistoryResponse; fetchedAt: number }

function useDashboardData(): Load {
  const [load, setLoad] = useState<Load>({ state: 'loading' })

  useEffect(() => {
    let alive = true
    // One request serves the whole page: the trailing 7 days gives today's
    // buckets + the 7-day yield; "today" is read from the payload itself
    // (the pusher's date) instead of browser-local midnight, so a browser
    // in another timezone still shows the day the server is filling.
    async function pull() {
      const today = fmtDate(new Date())
      const weekAgo = fmtDate(new Date(Date.now() - 6 * 86_400_000))
      try {
        const res = await fetch(`/history?from=${weekAgo}&to=${today}`)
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

export default function Dashboard() {
  const load = useDashboardData()

  // Derivations over the payload (empty until ready — the page renders the
  // loading shell from the same layout, no layout shift on first fill).
  const body = load.state === 'ready' ? load.payload : null
  const rows = body?.rows ?? []
  const daysMeta = body?.days ?? []

  const rowDates = rows.map((r) => r.date)
  const today = rowDates.length > 0 ? rowDates.toSorted().at(-1)! : (daysMeta.map((d) => d.date).toSorted().at(-1) ?? null)
  const todayRows = rows.filter((r) => r.date === today)
  const slots = todayRows.length > 0 ? chartSeries(todayRows) : []
  const lastSlot = slots.findIndex((v) => !Number.isNaN(v))
  const activeLast = slots.toReversed().findIndex((v) => !Number.isNaN(v))
  const lastLiveIdx = activeLast === -1 ? -1 : BUCKETS_PER_DAY - 1 - activeLast

  const yieldToday = todayRows.length > 0 ? sumKwh(todayRows) : null
  const yieldWeek = sumKwh(rows)
  const todayMeta = daysMeta.find((d) => d.date === today)
  const peakW = todayMeta?.peak_w ?? null
  const nowKw = currentKw(todayRows)
  const lastUpdated = todayMeta?.last_ts !== null && todayMeta?.last_ts ? clockOf(todayMeta.last_ts * 1000) : null
  const live = load.state === 'ready' // ready ⇒ served within this poll round

  const kwhMax = niceMax(
    slots.reduce((m, v) => (Number.isFinite(v) && v > m ? v : m), 0),
  )

  return (
    <div className="min-h-dvh bg-dash-bg text-dash-text" style={{ fontFamily: 'ui-sans-serif, system-ui, sans-serif' }}>
      <div className="mx-auto max-w-5xl px-4 py-6">
        {/* header: title + LIVE / network pills (device: SOLAR TELEMETRY header) */}
        <header className="mb-4 flex items-center justify-between gap-3 rounded-lg border border-dash-border bg-dash-panel-deep px-4 py-3">
          <div className="flex items-center gap-3">
            <h1 className="text-sm font-bold tracking-[0.18em]">SOLAR TELEMETRY</h1>
            {live && <Pill text="LIVE" className="bg-dash-amber-tint text-dash-amber" />}
          </div>
          <div className="flex items-center gap-3">
            {lastUpdated && <Pill text={`Last updated: ${lastUpdated}`} className="bg-dash-amber-tint text-dash-amber" />}
            {load.state === 'error' && <Pill text="NETWORK LOST" className="bg-[#2A1210] text-dash-danger" />}
          </div>
        </header>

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
            <div className="mt-2 text-sm text-dash-green">
              {!Number.isFinite(yieldWeek) ? '' : `7 Day Yield ${kwhFmt(yieldWeek)} kWh`}
            </div>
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
                      style={{ height: `${h}%`, background: isLive ? 'var(--color-dash-green)' : h > 0 ? 'var(--color-dash-amber)' : 'transparent' }}
                    />
                  </div>
                )
              })}
            </div>
          </div>
          {/* x-axis: quarter-day boundaries (device labels every 6 h) */}
          <div className="mt-1 flex text-[10px] text-dash-faint">
            <span className="flex-1">12:00 AM</span>
            <span className="flex-1 text-center">6:00 AM</span>
            <span className="flex-1 text-center">12:00 PM</span>
            <span className="flex-1 text-center">6:00 PM</span>
            <span className="w-2 text-right">24</span>
          </div>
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
              <span className="ml-2 text-xs text-dash-dim">in last 7</span>
            </div>
          </Card>
        </section>

        {load.state === 'error' && (
          <p className="mt-4 text-sm text-dash-danger">Could not reach /history — retrying every 60 s. ({load.message})</p>
        )}
        <p className="mt-4 text-[11px] text-dash-faint">
          web port of the 7&quot; device dashboard · data from GET /history (Neon, pushed by the Rust server every 60 s) · {lastSlot >= 0 ? `last slot ${fmtSlot(lastLiveIdx)}` : ''}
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
