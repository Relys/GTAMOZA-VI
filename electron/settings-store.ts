import fs from 'node:fs'
import path from 'node:path'
import { app } from 'electron'
import {
  DEFAULT_APP_SETTINGS,
  DEFAULT_HARDWARE,
  DEFAULT_IKT_FFB,
  DEFAULT_PEDAL_AXIS_MAP,
  DEFAULT_PEDAL_FLOORS,
  type AppLocale,
  type AppSettings,
  type AppTheme,
  type HardwareSettings,
  type HwMode,
  type IktFfbSettings,
  type PedalAxisMap,
  type PedalFloorPoint,
  type PedalFloors,
} from './types'

const FILE_NAME = 'settings.json'

function settingsPath() {
  return path.join(app.getPath('userData'), FILE_NAME)
}

function isTheme(value: unknown): value is AppTheme {
  return value === 'dark' || value === 'light' || value === 'system'
}

function isLocale(value: unknown): value is AppLocale {
  return value === 'en' || value === 'ru'
}

function normalizePedalMap(raw: Partial<PedalAxisMap> | null | undefined): PedalAxisMap {
  const clampIdx = (n: unknown, fallback: number) =>
    typeof n === 'number' && Number.isFinite(n) && n >= 1 && n <= 7 ? Math.round(n) : fallback
  return {
    throttle: clampIdx(raw?.throttle, DEFAULT_PEDAL_AXIS_MAP.throttle),
    brake: clampIdx(raw?.brake, DEFAULT_PEDAL_AXIS_MAP.brake),
    clutch: clampIdx(raw?.clutch, DEFAULT_PEDAL_AXIS_MAP.clutch),
  }
}

function normalizeFloorPoint(raw: unknown): PedalFloorPoint | null {
  if (!raw || typeof raw !== 'object') return null
  const p = raw as Partial<PedalFloorPoint>
  if (
    typeof p.axis !== 'number' ||
    typeof p.rest !== 'number' ||
    typeof p.extreme !== 'number' ||
    (p.dir !== 1 && p.dir !== -1)
  ) {
    return null
  }
  const axis = Math.round(p.axis)
  if (axis < 1 || axis > 7) return null

  const linear = Math.abs(p.extreme - p.rest)
  let maxTravel =
    typeof p.maxTravel === 'number' && Number.isFinite(p.maxTravel)
      ? Math.max(0, Math.round(p.maxTravel))
      : 0

  // Full unwrap travel is ~0..64000; modular 65535 junk saves are rejected.
  if (maxTravel >= 65_000) return null
  if (maxTravel > 64_000) maxTravel = 64_000

  if (linear < 800) {
    if (maxTravel < 10_000) return null
    return {
      axis,
      rest: p.rest,
      extreme: p.extreme,
      dir: p.dir,
      maxTravel,
    }
  }

  const direct =
    p.dir === 1
      ? Math.max(0, p.extreme - p.rest)
      : Math.max(0, p.rest - p.extreme)
  if (!maxTravel) maxTravel = direct
  if (maxTravel < 800 && direct < 800) return null
  maxTravel = Math.min(64_000, Math.max(maxTravel, direct))

  return {
    axis,
    rest: p.rest,
    extreme: p.extreme,
    dir: p.dir,
    maxTravel,
  }
}

function normalizePedalFloors(raw: Partial<PedalFloors> | null | undefined): PedalFloors {
  return {
    throttle: normalizeFloorPoint(raw?.throttle) ?? DEFAULT_PEDAL_FLOORS.throttle,
    brake: normalizeFloorPoint(raw?.brake) ?? DEFAULT_PEDAL_FLOORS.brake,
    clutch: normalizeFloorPoint(raw?.clutch) ?? DEFAULT_PEDAL_FLOORS.clutch,
  }
}

/**
 * MozaVI port (local change): ikt's FFB settings, each clamped to ikt's menu range (ScriptMenu.cpp); a missing or
 * bad value takes ikt's default. Missing block (older settings.json) = model 'bridge', today's FFB.
 */
function normalizeIktFfb(raw: Partial<IktFfbSettings> | null | undefined): IktFfbSettings {
  const d = DEFAULT_IKT_FFB
  const num = (v: unknown, fallback: number, lo: number, hi: number, int = false) => {
    if (typeof v !== 'number' || !Number.isFinite(v)) return fallback
    const c = Math.max(lo, Math.min(hi, v))
    return int ? Math.round(c) : c
  }
  return {
    model: raw?.model === 'ikt' ? 'ikt' : 'bridge',
    satAmpMult: num(raw?.satAmpMult, d.satAmpMult, 0.05, 10),
    responseCurve: num(raw?.responseCurve, d.responseCurve, 0.01, 5),
    ffbProfile: num(raw?.ffbProfile, d.ffbProfile, 0, 1, true),
    slipOptMin: num(raw?.slipOptMin, d.slipOptMin, 1, 45),
    slipOptMinMult: num(raw?.slipOptMinMult, d.slipOptMinMult, 0.1, 5),
    slipOptMax: num(raw?.slipOptMax, d.slipOptMax, 1, 45),
    slipOptMaxMult: num(raw?.slipOptMaxMult, d.slipOptMaxMult, 0.1, 5),
    damperMax: num(raw?.damperMax, d.damperMax, 0, 200, true),
    damperMin: num(raw?.damperMin, d.damperMin, 0, 200, true),
    damperMinSpeed: num(raw?.damperMinSpeed, d.damperMinSpeed, 0, 40),
    detailMult: num(raw?.detailMult, d.detailMult, 0, 10),
    detailLim: num(raw?.detailLim, d.detailLim, 0, 20000, true),
    detailMaw: num(raw?.detailMaw, d.detailMaw, 1, 100, true),
    collisionMult: num(raw?.collisionMult, d.collisionMult, 0, 10),
    antiDeadForce: num(raw?.antiDeadForce, d.antiDeadForce, 0, 10000, true),
    lutFile: typeof raw?.lutFile === 'string' ? raw.lutFile.trim() : d.lutFile,
    // MozaVI port (local change, 2026-12-16): kept (it was dropped here, so the Tyre data menu could not be changed)
    satSource:
      raw?.satSource === 'body' || raw?.satSource === 'gameSlip' || raw?.satSource === 'gameForce'
        ? raw.satSource
        : d.satSource,
  }
}

function normalize(raw: Partial<AppSettings> | null | undefined): AppSettings {
  return {
    theme: isTheme(raw?.theme) ? raw.theme : DEFAULT_APP_SETTINGS.theme,
    locale: isLocale(raw?.locale) ? raw.locale : DEFAULT_APP_SETTINGS.locale,
    startWithWindows:
      typeof raw?.startWithWindows === 'boolean'
        ? raw.startWithWindows
        : DEFAULT_APP_SETTINGS.startWithWindows,
    minimizeToTray:
      typeof raw?.minimizeToTray === 'boolean'
        ? raw.minimizeToTray
        : DEFAULT_APP_SETTINGS.minimizeToTray,
    selectedProfileId:
      typeof raw?.selectedProfileId === 'string' && raw.selectedProfileId
        ? raw.selectedProfileId
        : DEFAULT_APP_SETTINGS.selectedProfileId,
    pedalAxisMap: normalizePedalMap(raw?.pedalAxisMap),
    pedalFloors: normalizePedalFloors(raw?.pedalFloors),
    iktFfb: normalizeIktFfb(raw?.iktFfb),
    hardware: normalizeHardware(raw?.hardware),
    setupDone: raw?.setupDone === true,
    modsDir: typeof raw?.modsDir === 'string' ? raw.modsDir.slice(0, 1024) : '',
  }
}

/** MozaVI port (local change, 2026-12-17): the Hardware card; a missing or bad value takes the default. */
function normalizeHardware(raw: Partial<HardwareSettings> | null | undefined): HardwareSettings {
  const d = DEFAULT_HARDWARE
  const mode = (v: unknown, f: HwMode): HwMode => (v === 'auto' || v === 'yes' || v === 'no' ? v : f)
  const int = (v: unknown, f: number, lo: number, hi: number) =>
    typeof v === 'number' && Number.isFinite(v) ? Math.max(lo, Math.min(hi, Math.round(v))) : f
  return {
    clutch: mode(raw?.clutch, d.clutch),
    shifter: mode(raw?.shifter, d.shifter),
    handbrake: mode(raw?.handbrake, d.handbrake),
    seenClutch: raw?.seenClutch === true,
    seenShifter: raw?.seenShifter === true,
    hbAxis: int(raw?.hbAxis, d.hbAxis, -1, 7),
    hbRest: int(raw?.hbRest, d.hbRest, 0, 65535),
    // The full point may lie past 65535 or below 0: a pull that wraps round the 16 bits (hardware.ts).
    hbFull: int(raw?.hbFull, d.hbFull, -65535, 131071),
    hbButton: int(raw?.hbButton, d.hbButton, 0, 128),
  }
}

export function loadSettings(): AppSettings {
  const file = settingsPath()
  const dir = path.dirname(file)
  if (!fs.existsSync(dir)) {
    fs.mkdirSync(dir, { recursive: true })
  }
  if (!fs.existsSync(file)) {
    const settings = normalize(DEFAULT_APP_SETTINGS)
    fs.writeFileSync(file, JSON.stringify(settings, null, 2), 'utf8')
    return settings
  }

  try {
    const parsed = JSON.parse(fs.readFileSync(file, 'utf8')) as Partial<AppSettings>
    return normalize(parsed)
  } catch {
    return normalize(DEFAULT_APP_SETTINGS)
  }
}

export function saveSettings(patch: Partial<AppSettings>): AppSettings {
  const current = loadSettings()
  const next = normalize({
    ...current,
    ...patch,
    // MozaVI port (local change): a partial ikt FFB patch keeps the other ikt settings
    iktFfb: patch.iktFfb ? normalizeIktFfb({ ...current.iktFfb, ...patch.iktFfb }) : current.iktFfb,
    hardware: patch.hardware ? normalizeHardware({ ...current.hardware, ...patch.hardware }) : current.hardware,
  })
  fs.writeFileSync(settingsPath(), JSON.stringify(next, null, 2), 'utf8')
  return next
}
