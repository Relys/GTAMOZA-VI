/**
 * MozaVI port (local change, 2026-12-17): the Wheelbase card. Reads and writes the R5 base's own settings over its
 * serial port (boxflat's serial.yml `base:` table; base device 19, read group 40, write group 41, 2-byte big-endian
 * values), so Pit House need not run. Units as boxflat's base panel shows them:
 *   limit (id 1) and max-angle (id 23): rotation / 2      ffb-strength (2): % x 10     torque (18): % (50..100)
 *   damper (7), friction (8), spring (9): % x 10          inertia (4): natural inertia 100..500, x 10
 *   speed (10): maximum wheel speed, % x 10 (0..200)
 * boxflat has no save command: the base keeps what is written. Only while Pit House is closed.
 */
import type { WheelbaseResult, WheelbaseValues } from '../../shared/types'
import { acquireMozaPort, mozaFrame, mozaPortError, nibbleSwap, onMozaFrame, releaseMozaPort, writeMoza } from './moza-port'

const BASE = 19
const READ = 40
const WRITE = 41
const OWNER = 'wheelbase'

type Field = { key: keyof WheelbaseValues; id: number; toRaw: (v: number) => number; fromRaw: (r: number) => number }
const FIELDS: Field[] = [
  { key: 'rotation', id: 1, toRaw: (v) => Math.round(v / 2), fromRaw: (r) => r * 2 },
  { key: 'ffbStrength', id: 2, toRaw: (v) => Math.round(v * 10), fromRaw: (r) => Math.round(r / 10) },
  { key: 'torque', id: 18, toRaw: (v) => Math.round(v), fromRaw: (r) => r },
  { key: 'damper', id: 7, toRaw: (v) => Math.round(v * 10), fromRaw: (r) => Math.round(r / 10) },
  { key: 'friction', id: 8, toRaw: (v) => Math.round(v * 10), fromRaw: (r) => Math.round(r / 10) },
  { key: 'spring', id: 9, toRaw: (v) => Math.round(v * 10), fromRaw: (r) => Math.round(r / 10) },
  { key: 'inertia', id: 4, toRaw: (v) => Math.round(v * 10), fromRaw: (r) => Math.round(r / 10) },
  { key: 'maxWheelSpeed', id: 10, toRaw: (v) => Math.round(v * 10), fromRaw: (r) => Math.round(r / 10) },
]
const LIMITS: Record<keyof WheelbaseValues, [number, number]> = {
  rotation: [90, 2700],
  ffbStrength: [0, 100],
  torque: [50, 100],
  damper: [0, 100],
  friction: [0, 100],
  spring: [0, 100],
  inertia: [100, 500],
  maxWheelSpeed: [0, 200],
}

const sleep = (ms: number) => new Promise<void>((r) => setTimeout(r, ms))

async function readAll(): Promise<Partial<WheelbaseValues>> {
  const got: Partial<WheelbaseValues> = {}
  const off = onMozaFrame((f) => {
    if ((f.group & 0x7f) !== READ || f.payload.length < 3) return
    const dev = nibbleSwap(f.device)
    if (dev !== BASE && dev !== 18) return
    const field = FIELDS.find((x) => x.id === f.payload[0])
    if (field) got[field.key] = field.fromRaw(f.payload.readUIntBE(1, 2))
  })
  try {
    for (let attempt = 0; attempt < 3 && Object.keys(got).length < FIELDS.length; attempt++) {
      for (const f of FIELDS) if (got[f.key] == null) writeMoza(mozaFrame(READ, BASE, [f.id], [0, 1]))
      const until = Date.now() + 400
      while (Date.now() < until && Object.keys(got).length < FIELDS.length) await sleep(25)
    }
  } finally {
    off()
  }
  return got
}

async function withPort(work: () => Promise<Partial<WheelbaseValues>>): Promise<WheelbaseResult> {
  if (!(await acquireMozaPort(OWNER, true))) {
    const err = mozaPortError()
    return { ok: false, busy: err === 'busy', error: err, values: {} }
  }
  try {
    const values = await work()
    const ok = Object.keys(values).length > 0
    return { ok, busy: false, error: ok ? null : 'no reply from the base', values }
  } finally {
    releaseMozaPort(OWNER)
  }
}

export function readWheelbase(): Promise<WheelbaseResult> {
  return withPort(readAll)
}

/** Writes the given settings (clamped to boxflat's ranges), then reads everything back. */
export function writeWheelbase(patch: Partial<WheelbaseValues>): Promise<WheelbaseResult> {
  return withPort(async () => {
    for (const f of FIELDS) {
      const v = patch[f.key]
      if (v == null || !Number.isFinite(v)) continue
      const [lo, hi] = LIMITS[f.key]
      const raw = f.toRaw(Math.min(hi, Math.max(lo, v)))
      const bytes = [(raw >> 8) & 0xff, raw & 0xff]
      writeMoza(mozaFrame(WRITE, BASE, [f.id], bytes))
      if (f.key === 'rotation') writeMoza(mozaFrame(WRITE, BASE, [23], bytes)) // max-angle with it (boxflat)
      console.log(`[wheelbase] ${f.key} = ${v} (raw ${raw})`)
      await sleep(30)
    }
    await sleep(100)
    return await readAll()
  })
}
