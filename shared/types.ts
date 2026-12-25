export type AppTheme = 'dark' | 'light' | 'system'
export type AppLocale = 'en' | 'ru'

export type SteeringSettings = {
  wheelAngle: number
  sensitivity: number
  linearity: number
  deadzone: number
  saturation: number
  softLock: boolean
  centerOffset: number
}

export type FfbSettings = {
  overallStrength: number
  maximumTorque: number
  selfAligningTorque: number
  damping: number
  friction: number
  inertia: number
  smoothing: number
  slewRate: number
  enabled: boolean
  /**
   * MozaVI port (local change, 2026-12-16): 0..100, how much the centering lightens when the front tyres slide past
   * their peak slip angle (the game's tyre model, sent by MozaVI). Missing in older profiles: DEFAULT_GRIP_LOSS.
   */
  gripLoss?: number
}

/** Default for FfbSettings.gripLoss. */
export const DEFAULT_GRIP_LOSS = 60

/** Base settings read from MOZA serial (Pit House / boxflat). */
/** MozaVI port (local change, 2026-12-17): the R5 base's own settings, in boxflat's / Pit House's units. */
export type WheelbaseValues = {
  rotation: number
  ffbStrength: number
  torque: number
  damper: number
  friction: number
  spring: number
  inertia: number
  maxWheelSpeed: number
}
export type WheelbaseResult = { ok: boolean; busy: boolean; error: string | null; values: Partial<WheelbaseValues> }

export type MozaBaseSync = {
  at: number
  connected: boolean
  steering: Partial<SteeringSettings>
  ffb: Partial<FfbSettings>
  raw: {
    limitHalf: number
    wheelAngleDeg: number
    ffbStrength: number
    torquePct: number
    damper: number
    friction: number
    spring: number
    inertia: number
    softLock: boolean
  }
}

export type MozaSerialStatus = {
  portOpen: boolean
  pedalsLive: boolean
  baseLive: boolean
  path: string | null
  /** Why COM is not usable right now (Pit House typically). */
  busy: boolean
  lastError: string | null
  wheelAngleDeg: number | null
}

export type EffectId =
  | 'road'
  | 'kerb'
  | 'grass'
  | 'suspension'
  | 'wheelSlip'
  | 'abs'
  | 'collision'
  | 'engine'

export type EffectSettings = {
  enabled: boolean
  strength: number
}

export type EffectsSettings = Record<EffectId, EffectSettings>

export type ProfileSettings = {
  steering: SteeringSettings
  ffb: FfbSettings
  effects: EffectsSettings
}

export type Profile = {
  id: string
  name: string
  settings: ProfileSettings
  createdAt: string
  updatedAt: string
}

export type PedalAxisMap = {
  /** HID axis index after report id (0 = steering X). */
  throttle: number
  brake: number
  clutch: number
}

/** Locked rest/floor for one pedal after manual calibration. */
export type PedalFloorPoint = {
  axis: number
  rest: number
  extreme: number
  dir: 1 | -1
  /** Peak unwrap travel at lock — used as 100% scale after restart. */
  maxTravel: number
}

export type PedalFloors = {
  throttle: PedalFloorPoint | null
  brake: PedalFloorPoint | null
  clutch: PedalFloorPoint | null
}

/**
 * Pedals plugged into the R5 base (SR-P Lite bundle) — Linux/boxflat ABS map:
 * Z=throttle, RZ=brake, Throttle=clutch. Y is clutch paddles, not a foot pedal.
 */
export const DEFAULT_PEDAL_AXIS_MAP: PedalAxisMap = {
  throttle: 2,
  brake: 5,
  /** HID "Throttle" usage on R5 bundle — foot clutch (not Y paddles). */
  clutch: 6,
}

export const DEFAULT_PEDAL_FLOORS: PedalFloors = {
  throttle: null,
  brake: null,
  clutch: null,
}

/**
 * MozaVI port (local change): which force-feedback model plays the wheel. 'bridge' (default) is today's model
 * (Bridge.cs-style, from the JSON telemetry). 'ikt' is ikt's Manual Transmission model (WheelInput.cpp
 * PlayFFBGround), fed by MozaVI's binary FFB packet (moza-re/mozavi/FFB-PACKET.md). Port plan batch 3 item 1.
 */
export type FfbModel = 'bridge' | 'ikt'

/**
 * MozaVI port (local change): ikt's [FORCE_FEEDBACK] settings (settings_wheel.ini), with ikt's defaults.
 * Only used while `model` is 'ikt'. Boat (water) settings come with the boat model (batch 3 item 3).
 */
export type IktFfbSettings = {
  model: FfbModel
  /** SATAmpMult: self-aligning torque strength. */
  satAmpMult: number
  /** ResponseCurve: gamma of the SAT response over the slip angle. */
  responseCurve: number
  /** FFBProfile: 0 = ikt's linear-then-rise curve, 1 = plain gamma. */
  ffbProfile: number
  /** SlipOptMin / SlipOptMinMult / SlipOptMax / SlipOptMaxMult: response-curve normalisation (deg, x). */
  slipOptMin: number
  slipOptMinMult: number
  slipOptMax: number
  slipOptMaxMult: number
  /** DamperMax at standstill, DamperMin from DamperMinSpeed (m/s) up. */
  damperMax: number
  damperMin: number
  damperMinSpeed: number
  /** DetailMult, DetailLim, DetailMaw: road detail from the front suspension. */
  detailMult: number
  detailLim: number
  detailMaw: number
  /** CollisionMult: crash jolt strength. */
  collisionMult: number
  /** AntiDeadForce: minimum SAT force (0..10000), for wheels with a deadzone. Not used with a LUT. */
  antiDeadForce: number
  /** LUTFile: force lookup table, lines of "in|out" (0..1). Empty = none. Relative = the app's data folder. */
  lutFile: string
  /**
   * MozaVI port (local change, 2026-12-16): where the SAT comes from. 'body': ikt's slip angle, worked out from the
   * body's motion; 'gameSlip': the game's own slip angle (FFB packet v3) through ikt's curve; 'gameForce': the game's
   * lateral tyre force times a pneumatic trail that shrinks to 0 at 2.5 x the tyre's peak slip angle. Both game
   * sources fall back to 'body' without the tyre data. Missing in older settings: DEFAULT_SAT_SOURCE.
   */
  satSource?: IktSatSource
}

export type IktSatSource = 'body' | 'gameSlip' | 'gameForce'
// 'gameForce' since 2026-12-16 (later): with the tyre data at physics rate (MZFW) and the near-centre cap, the user
// found it drove "a lot better" than 'body' (ikt's own model), which stays an option.
export const DEFAULT_SAT_SOURCE: IktSatSource = 'gameForce'

/**
 * MozaVI port (local change): ikt's defaults (ScriptSettings.hpp), for the "ikt defaults" button and for values missing
 * in an older settings.json (which stays on the bridge model). A fresh install starts on SHIPPED_IKT_FFB.
 */
export const DEFAULT_IKT_FFB: IktFfbSettings = {
  model: 'bridge',
  satAmpMult: 1.0,
  responseCurve: 1.0,
  ffbProfile: 0,
  slipOptMin: 7.5,
  slipOptMinMult: 1.6,
  slipOptMax: 25.0,
  slipOptMaxMult: 1.0,
  damperMax: 100,
  damperMin: 40,
  damperMinSpeed: 6.4,
  detailMult: 4.0,
  detailLim: 5000,
  detailMaw: 3,
  collisionMult: 2.5,
  antiDeadForce: 0,
  lutFile: '',
  satSource: DEFAULT_SAT_SOURCE,
}

/**
 * The force model a fresh install starts on (2026-12-24): ikt's model with the strengths the Outback profile was tuned
 * with. Without MozaVI's force packet the app falls back to the bridge model by itself.
 */
export const SHIPPED_IKT_FFB: IktFfbSettings = {
  model: 'ikt',
  satAmpMult: 0.75,
  responseCurve: 1,
  ffbProfile: 0,
  slipOptMin: 7.5,
  slipOptMinMult: 1.6,
  slipOptMax: 25,
  slipOptMaxMult: 1,
  damperMax: 60,
  damperMin: 15,
  damperMinSpeed: 8,
  detailMult: 2,
  detailLim: 5000,
  detailMaw: 3,
  collisionMult: 1.5,
  antiDeadForce: 0,
  lutFile: '',
  satSource: 'gameForce',
}

/** MozaVI port (local change): live readout of ikt's model (ikt's DEBUG DisplayInfo "Ground FFB" and FFB bar). */
export type IktFfbDebug = {
  at: number
  /** Why ikt's model does or does not play: off (model bridge), wait (no packet), idle (not driving),
   *  other (keyboard / pad drives), domain (aircraft, train or an unknown domain: the bridge model plays; boats use
   *  ikt's water model and show play), host (FFB host off), play. */
  state: 'off' | 'wait' | 'idle' | 'other' | 'domain' | 'host' | 'play'
  domain: number
  seq: number
  lost: number
  rateHz: number
  speed: number
  sat: number
  detail: number
  damper: number
  /** SAT + detail (before the soft lock, which the FFB host adds from the live rim). */
  total: number
  /** Final constant force estimated with the soft lock at the packet's rim position (ikt's FFBFin). */
  final: number
  collision: number
  longSlip: number
  longSlipMult: number
  velFac: number
  weightFactor: number
  slipRatio: number
  steerIn: number
  lockMult: number
  lut: string
  wheels: { corner: number; angleDeg: number; slipRatio: number; longSlip: number; load: number }[]
}

export type AppSettings = {
  theme: AppTheme
  locale: AppLocale
  startWithWindows: boolean
  minimizeToTray: boolean
  selectedProfileId: string
  pedalAxisMap: PedalAxisMap
  pedalFloors: PedalFloors
  /** MozaVI port (local change): FFB model choice and ikt's FFB settings (default: SHIPPED_IKT_FFB). */
  iktFfb: IktFfbSettings
  /** MozaVI port (local change, 2026-12-17): which parts are fitted (the Hardware card). */
  hardware: HardwareSettings
  /** The first-run setup wizard was finished or skipped. */
  setupDone: boolean
  /** The mods folder the wizard installs MozaVI into ('' = LARP_MODS_DIR or %LOCALAPPDATA%\\larp\\mods). */
  modsDir: string
}

/** The setup wizard's checks (electron/setup.ts). */
export type SetupStatus = {
  modsDir: string
  modsDirIsDefault: boolean
  modsDirExists: boolean
  /** ViceHook.dll is in the mods folder (the loader for .asi plugins). */
  viceHook: boolean
  mozaviInstalled: boolean
  /** The installed MozaVI.asi is the one bundled with this app. */
  mozaviCurrent: boolean
  mozaviBundled: boolean
  iniExists: boolean
  /** gtamoza-ffb.exe (the force-feedback helper) was found. */
  ffbHelper: boolean
  /** Old .asi copies in the mods folder (ViceHook loads every .asi there). */
  strayPlugins: string[]
}

/** The starting profile the wizard writes into MozaVI.ini. */
export type SetupProfile = {
  gearbox: 'auto' | 'manual' | 'hpattern' | 'game'
  /** [camera] CameraMode 0..3. */
  camera: number
}

/**
 * MozaVI port (local change, 2026-12-17): the Hardware card. 'auto': fitted once the app has seen it in use (a clutch
 * press, a shifter gear, the handbrake found by Detect); 'yes' / 'no' set it by hand. MozaVI ([hardware] FromApp) sets
 * its clutch, H-pattern and handbrake options from the result.
 */
export type HwMode = 'auto' | 'yes' | 'no'

export type HardwareSettings = {
  clutch: HwMode
  shifter: HwMode
  handbrake: HwMode
  /** Seen in use (auto mode). */
  seenClutch: boolean
  seenShifter: boolean
  /** The handbrake's input, found by Detect: a USB axis of the base (1..7, -1 none) or a button (1..128, 0 none). */
  hbAxis: number
  /** Raw axis counts at rest and fully pulled (from Detect). */
  hbRest: number
  hbFull: number
  hbButton: number
}

export const DEFAULT_HARDWARE: HardwareSettings = {
  clutch: 'auto',
  shifter: 'auto',
  handbrake: 'auto',
  seenClutch: false,
  seenShifter: false,
  hbAxis: -1,
  hbRest: 0,
  hbFull: 0,
  hbButton: 0,
}

/** Live state of the Hardware card. */
export type HardwareStatus = {
  clutch: { on: boolean; seen: boolean; value: number }
  shifter: { on: boolean; seen: boolean; gearHeld: boolean }
  handbrake: { on: boolean; source: 'none' | 'axis' | 'button'; index: number; value: number }
  /** ms left in the handbrake Detect window (0 = not detecting). */
  detectingMs: number
  /** The last Detect's result (null: none run since the app started). */
  lastDetect: 'axis' | 'button' | 'none' | null
}

export type ProfilesStore = {
  profiles: Profile[]
  selectedProfileId: string
  /** Bump when shipping a new log-tuned FFB preset (migrates saved profiles). */
  tuningRevision?: number
}

/**
 * Factory baseline — locked from the live Default profile (2026-08-13).
 * Used for new profiles, reset (non-preset), and as the base for builtin templates.
 */
export const DEFAULT_STEERING: SteeringSettings = {
  wheelAngle: 900,
  sensitivity: 95,
  linearity: 28,
  deadzone: 2,
  saturation: 100,
  softLock: true,
  centerOffset: 0,
}

/**
 * Factory FFB baseline — MOZA/Pit House–aligned column for GTA Story Mode
 * (Game Force ≈ 100%, Wheel Spring 0%, mid damper/friction/inertia like other titles).
 */
export const DEFAULT_FFB: FfbSettings = {
  overallStrength: 100,
  maximumTorque: 5.5,
  selfAligningTorque: 52,
  damping: 48,
  friction: 16,
  inertia: 18,
  smoothing: 12,
  slewRate: 60,
  enabled: true,
  gripLoss: DEFAULT_GRIP_LOSS,
}

/** Factory effects — Forza-busy road/kerb/suspension; impacts still punch through. */
export const DEFAULT_EFFECTS: EffectsSettings = {
  road: { enabled: true, strength: 82 },
  kerb: { enabled: true, strength: 94 },
  grass: { enabled: true, strength: 74 },
  suspension: { enabled: true, strength: 88 },
  wheelSlip: { enabled: true, strength: 58 },
  abs: { enabled: true, strength: 38 },
  collision: { enabled: true, strength: 88 },
  engine: { enabled: true, strength: 28 },
}

/** The profile a fresh install starts on; it cannot be deleted. */
export const DEFAULT_PROFILE_ID = 'outback'

/**
 * The Outback profile, tuned in GTA VI on a MOZA R5: linear 1000 deg steering, light road texture, no engine buzz.
 * Shipped as the default profile since 2026-12-24.
 */
export function createOutbackProfileSettings(): ProfileSettings {
  return {
    steering: {
      wheelAngle: 1000,
      sensitivity: 50,
      linearity: 72,
      deadzone: 0,
      saturation: 100,
      softLock: true,
      centerOffset: 0,
    },
    ffb: {
      overallStrength: 100,
      maximumTorque: 5,
      selfAligningTorque: 85,
      damping: 55,
      friction: 14,
      inertia: 10,
      smoothing: 18,
      slewRate: 60,
      enabled: true,
      gripLoss: 60,
    },
    effects: {
      road: { enabled: true, strength: 30 },
      kerb: { enabled: true, strength: 45 },
      grass: { enabled: true, strength: 55 },
      suspension: { enabled: true, strength: 40 },
      wheelSlip: { enabled: true, strength: 50 },
      abs: { enabled: true, strength: 38 },
      collision: { enabled: true, strength: 88 },
      engine: { enabled: true, strength: 0 },
    },
  }
}

/** Stored in profiles.json — bump to re-apply DEFAULT_* / builtin FFB presets. */
export const FFB_TUNE_REVISION = 33

export function createDefaultProfileSettings(): ProfileSettings {
  return {
    steering: { ...DEFAULT_STEERING },
    ffb: { ...DEFAULT_FFB },
    effects: structuredClone(DEFAULT_EFFECTS),
  }
}

export const DEFAULT_APP_SETTINGS: AppSettings = {
  theme: 'dark',
  locale: 'en',
  startWithWindows: false,
  minimizeToTray: true,
  selectedProfileId: DEFAULT_PROFILE_ID,
  pedalAxisMap: { ...DEFAULT_PEDAL_AXIS_MAP },
  pedalFloors: { ...DEFAULT_PEDAL_FLOORS },
  iktFfb: { ...SHIPPED_IKT_FFB },
  hardware: { ...DEFAULT_HARDWARE },
  setupDone: false,
  modsDir: '',
}

