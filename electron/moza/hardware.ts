/**
 * MozaVI port (local change, 2026-12-17): the Hardware card. Which parts are fitted: a clutch pedal, an H-shifter,
 * a handbrake. A MOZA base's USB report always carries the clutch axis and the accessory buttons, fitted or not, so
 * "plugged in" cannot be read; "seen in use" can: a clutch press (over half way for 250 ms) or any shifter gear
 * (buttons 65-128) marks it, and the mark is kept. The handbrake's input is found by Detect: pull it (an axis of the
 * base's report moves) or press it (a button in button mode). Each part can also be set by hand (yes / no).
 * The result goes to MozaVI with every controls packet (hwC / hwS / hwH, and hb: the handbrake 0..1).
 */
import { BrowserWindow } from 'electron'
import { DEFAULT_HARDWARE, type HardwareSettings, type HardwareStatus } from '../../shared/types'

export type HardwareOut = { hwC: 0 | 1; hwS: 0 | 1; hwH: 0 | 1; hb: number }

const CLUTCH_SEEN_LEVEL = 0.5
const CLUTCH_SEEN_MS = 250
const DETECT_MS = 10_000
/** Raw counts an axis must move during Detect to count as the handbrake (of 65535). */
const DETECT_MIN_TRAVEL = 12_000
const HB_DEADZONE = 0.04
/** Counts the other way from rest still read as rest (noise), not as a pull all the way round. */
const HB_BACK_SLACK = 6000
const EMIT_MS = 100

let cfg: HardwareSettings = { ...DEFAULT_HARDWARE }
let persist: ((patch: Partial<HardwareSettings>) => void) | null = null
let clutchAbove = 0
let lastClutch = 0
let lastGearHeld = false
let lastHb = 0
let hbFullDirty = false
let hbLogRaw = -99999
let hbLastMoved = 0
let lastEmit = 0
let lastDetect: HardwareStatus['lastDetect'] = null

type Detect = {
  until: number
  base: number[]
  baseBtns: number[]
  travel: number[]
  extreme: number[]
  dir: number[]
}
let detect: Detect | null = null

export function setHardwareSettings(
  next: HardwareSettings,
  persistFn?: (patch: Partial<HardwareSettings>) => void,
) {
  cfg = { ...next }
  if (persistFn) persist = persistFn
  emit(true)
}

export function getHardwareSettings(): HardwareSettings {
  return { ...cfg }
}

function save(patch: Partial<HardwareSettings>) {
  cfg = { ...cfg, ...patch }
  persist?.(patch)
  emit(true)
}

/** Forget what was seen and the handbrake's input (the modes stay). */
export function forgetHardware() {
  detect = null
  lastDetect = null
  save({ seenClutch: false, seenShifter: false, hbAxis: -1, hbRest: 0, hbFull: 0, hbButton: 0 })
}

export function startHandbrakeDetect() {
  detect = { until: Date.now() + DETECT_MS, base: [], baseBtns: [], travel: [], extreme: [], dir: [] }
  lastDetect = null
  emit(true)
}

function clutchOn() {
  return cfg.clutch === 'yes' || (cfg.clutch === 'auto' && cfg.seenClutch)
}
function shifterOn() {
  return cfg.shifter === 'yes' || (cfg.shifter === 'auto' && cfg.seenShifter)
}
function hbSource(): 'none' | 'axis' | 'button' {
  return cfg.hbAxis >= 1 ? 'axis' : cfg.hbButton >= 1 ? 'button' : 'none'
}
function handbrakeOn() {
  return cfg.handbrake === 'yes' || (cfg.handbrake === 'auto' && hbSource() !== 'none')
}

function btnHeld(btns: number[], n: number) {
  const i = n - 1
  const w = btns[i >> 5] ?? 0
  return ((w >>> (i & 31)) & 1) === 1
}

/**
 * The axis's move from `from`, the short way round the 16-bit circle: a handbrake whose full pull passes 65535 wraps to
 * 0 in the base's report (seen 2026-12-18 after a Pit House calibration: the last part of the pull read as released).
 */
function circDelta(raw: number, from: number) {
  return ((((raw - from + 32768) % 65536) + 65536) % 65536) - 32768
}
/** The move from `from` going round the circle in direction dir (+1 / -1); a little the other way stays negative. */
function dirDelta(raw: number, from: number, dir: number, slack = HB_BACK_SLACK) {
  const d = (((dir * (raw - from)) % 65536) + 65536) % 65536
  return dir * (d > 65536 - slack ? d - 65536 : d)
}

function handbrakeValue(rawAxes: number[], btns: number[]): number {
  if (cfg.hbAxis >= 1) {
    const raw = rawAxes[cfg.hbAxis]
    const span = cfg.hbFull - cfg.hbRest
    if (raw == null || Math.abs(span) < 2000) return 0
    // The slack for noise the other way from rest is only what the learned range leaves over: a handbrake using the
    // whole 16 bits (seen 2026-12-18: rest 32768, full pull all the way round to 32767) gets none.
    // Past 60000 counts it is a full-range axis (rest at one end, full pull one count short of rest at the other):
    // no slack at all, and the full point is the whole range, so the top of the pull is not read as rest.
    const fullRange = Math.abs(span) >= 60000
    if (fullRange && Math.abs(span) !== 65535) {
      cfg = { ...cfg, hbFull: cfg.hbRest + Math.sign(span) * 65535 }
      hbFullDirty = true
    }
    const slack = fullRange ? 0 : Math.max(0, Math.min(HB_BACK_SLACK, (65536 - Math.abs(span)) / 2))
    const moved = dirDelta(raw, cfg.hbRest, Math.sign(span), slack)
    const prevMoved = hbLastMoved
    hbLastMoved = moved
    // Pulled further than Detect saw (a later calibration widened the range): the full point moves out to it, when the
    // pull got there smoothly (no jump from the other end), up to the whole 16-bit range.
    if (Math.sign(moved) === Math.sign(span) && Math.abs(moved) > Math.abs(span) + 300 &&
        Math.abs(moved - prevMoved) < 8000 && Math.abs(moved) <= 65535) {
      cfg = { ...cfg, hbFull: cfg.hbRest + moved }
      hbFullDirty = true
    }
    const v = Math.max(0, Math.min(1, moved / (cfg.hbFull - cfg.hbRest)))
    if (Math.abs(raw - hbLogRaw) > 4000) {  // a trace of the pull for checking the range (every ~4000 counts)
      hbLogRaw = raw
      console.log('[hardware] handbrake raw', raw, 'moved', moved, 'value', v.toFixed(2))
    }
    if (hbFullDirty && v < 0.2) {
      hbFullDirty = false
      console.log('[hardware] handbrake: full point now', cfg.hbFull)
      save({ hbFull: cfg.hbFull })
    }
    return v <= HB_DEADZONE ? 0 : (v - HB_DEADZONE) / (1 - HB_DEADZONE)
  }
  if (cfg.hbButton >= 1) return btnHeld(btns, cfg.hbButton) ? 1 : 0
  return 0
}

function runDetect(rawAxes: number[], btns: number[], exclude: Set<number>, now: number) {
  const d = detect!
  if (d.base.length === 0) {
    d.base = rawAxes.slice()
    d.baseBtns = btns.slice()
    d.travel = rawAxes.map(() => 0)
    d.extreme = rawAxes.slice()
    d.dir = rawAxes.map(() => 0)
    return
  }
  // A button newly held (handbrake in button mode)
  for (let w = 0; w < 4; w++) {
    const fresh = ((btns[w] ?? 0) & ~(d.baseBtns[w] ?? 0)) >>> 0
    if (fresh) {
      const bit = 31 - Math.clz32(fresh & -fresh)
      detect = null
      lastDetect = 'button'
      console.log('[hardware] handbrake: button', w * 32 + bit + 1)
      save({ hbButton: w * 32 + bit + 1, hbAxis: -1, hbRest: 0, hbFull: 0 })
      return
    }
  }
  let best = -1
  for (let i = 1; i < rawAxes.length && i < d.base.length; i++) {
    if (exclude.has(i)) continue
    // The pull's direction is the first clear move (short way round); after that the axis is followed that way, so a
    // pull past 65535 (or below 0) keeps counting instead of reading as a move the other way.
    if (!d.dir[i]) {
      const first = circDelta(rawAxes[i]!, d.base[i]!)
      if (Math.abs(first) > 4000) d.dir[i] = Math.sign(first)
    }
    const moved = d.dir[i] ? dirDelta(rawAxes[i]!, d.base[i]!, d.dir[i]!) : circDelta(rawAxes[i]!, d.base[i]!)
    const delta = Math.abs(moved)
    if (delta > d.travel[i]!) {
      d.travel[i] = delta
      d.extreme[i] = d.base[i]! + moved  // past 65535 or below 0 when the axis wrapped
    }
    if (best < 0 || d.travel[i]! > d.travel[best]!) best = i
  }
  const travel = best >= 0 ? d.travel[best]! : 0
  // Pulled and let go again (back within a fifth of its travel), or the window ran out with a pull seen
  const released =
    best >= 0 && travel >= DETECT_MIN_TRAVEL && Math.abs(d.dir[best] ? dirDelta(rawAxes[best]!, d.base[best]!, d.dir[best]!) : circDelta(rawAxes[best]!, d.base[best]!)) < travel * 0.2
  if (released || now >= d.until) {
    detect = null
    if (best >= 0 && travel >= DETECT_MIN_TRAVEL) {
      lastDetect = 'axis'
      console.log('[hardware] handbrake: axis', best, 'rest', d.base[best], 'full', d.extreme[best])
      save({ hbAxis: best, hbRest: d.base[best]!, hbFull: d.extreme[best]!, hbButton: 0 })
    } else {
      lastDetect = 'none'
      emit(true)
    }
  }
}

/**
 * Every controls packet: watch for the parts in use, run Detect, and give MozaVI the result.
 * btns: the four 32-button words (1-32, 33-64, 65-96, 97-128); pedalAxes: steering and the pedals' axes.
 */
export function observeHardware(
  clutch: number,
  rawAxes: number[],
  btns: number[],
  pedalAxes: { throttle: number; brake: number; clutch: number },
): HardwareOut {
  const now = Date.now()
  lastClutch = clutch
  if (clutch > CLUTCH_SEEN_LEVEL) {
    if (!clutchAbove) clutchAbove = now
    else if (!cfg.seenClutch && now - clutchAbove >= CLUTCH_SEEN_MS) {
      console.log('[hardware] clutch pedal seen in use')
      save({ seenClutch: true })
    }
  } else clutchAbove = 0

  // Shifter gears: buttons 65-128, less the handbrake's own button if it sits there
  const hbBit = cfg.hbButton > 64 ? cfg.hbButton - 65 : -1
  const g2 = hbBit >= 0 && hbBit < 32 ? (btns[2] ?? 0) & ~(1 << hbBit) : (btns[2] ?? 0)
  const g3 = hbBit >= 32 ? (btns[3] ?? 0) & ~(1 << (hbBit - 32)) : (btns[3] ?? 0)
  lastGearHeld = (g2 | g3) !== 0
  if (lastGearHeld && !cfg.seenShifter && !detect) {
    console.log('[hardware] H-shifter seen in use')
    save({ seenShifter: true })
  }

  if (detect) {
    const exclude = new Set([0, pedalAxes.throttle, pedalAxes.brake])
    if (clutchOn()) exclude.add(pedalAxes.clutch)
    runDetect(rawAxes, btns, exclude, now)
  }

  const hbOn = handbrakeOn()
  lastHb = hbOn ? handbrakeValue(rawAxes, btns) : 0
  emit(false)
  return {
    hwC: clutchOn() ? 1 : 0,
    hwS: shifterOn() ? 1 : 0,
    hwH: hbOn ? 1 : 0,
    hb: Math.round(lastHb * 1000) / 1000,
  }
}

export function getHardwareStatus(): HardwareStatus {
  const src = hbSource()
  return {
    clutch: { on: clutchOn(), seen: cfg.seenClutch, value: lastClutch },
    shifter: { on: shifterOn(), seen: cfg.seenShifter, gearHeld: lastGearHeld },
    handbrake: {
      on: handbrakeOn(),
      source: src,
      index: src === 'axis' ? cfg.hbAxis : src === 'button' ? cfg.hbButton : 0,
      value: lastHb,
    },
    detectingMs: detect ? Math.max(0, detect.until - Date.now()) : 0,
    lastDetect,
  }
}

function emit(force: boolean) {
  const now = Date.now()
  if (!force && now - lastEmit < EMIT_MS) return
  lastEmit = now
  const payload = { settings: getHardwareSettings(), status: getHardwareStatus() }
  for (const win of BrowserWindow.getAllWindows()) {
    if (!win.isDestroyed()) win.webContents.send('moza:hardware', payload)
  }
}
