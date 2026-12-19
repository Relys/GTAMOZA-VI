/**
 * MozaVI port (local change): ikt's force-feedback model (ikt Manual Transmission, WheelInput.cpp PlayFFBGround),
 * as a second model next to today's bridge model. Port plan batch 3 item 1 (comparison plan 5.8-5.16, 5.20, 5.21,
 * 5.29, 5.31, 7.10).
 *
 * ikt computes its FFB inside the game every frame and plays it through DirectInput as three effects: a constant
 * force (SAT + road detail + soft lock, through the optional LUT), a "damper" (ikt creates it as a DirectInput
 * friction condition) and a 200 ms square-wave collision jolt. Here MozaVI sends what that model reads in a binary
 * packet (moza-re/mozavi/FFB-PACKET.md, UDP 29758, "MZFB"); this file reads the packet and works out the SAT,
 * detail, damper and collision the way ikt does. The FFB host (tools/ffb-host/Program.cs) then adds the soft lock
 * from the live rim position, applies the LUT and plays it at its own loop rate.
 *
 * Boats (port plan batch 3 item 3, plan 5.19): ikt's water model (PlayFFBWater) from the same packet's boat fields.
 *
 * Written from ikt's logic (formulas and defaults); no ikt code is copied. Only used with the model set to 'ikt'.
 */
import fs from 'node:fs'
import type { IktFfbDebug, IktFfbSettings } from '../../shared/types'
import { DEFAULT_SAT_SOURCE } from '../../shared/types'

// ---- the packet (FFB-PACKET.md version 3; MozaVI.cpp FfbHead / FfbWheel) -------------------------------------
const HEAD_V1 = 136
/** Version 2 (batch 3 item 3) adds steerMult at 136. */
const HEAD_V2 = 140
/** Version 3 (2026-12-16) adds the game's tyre model: tyreGrip and frontAlign in the head, 7 fields per wheel. */
const HEAD_V3 = 148
const WHEEL_V1 = 52
const WHEEL_V3 = 80

export const FH_DRIVING = 1 << 0
export const FH_ENGINE_KNOWN = 1 << 1
export const FH_ENGINE_RUNNING = 1 << 2
export const FH_BURST_KNOWN = 1 << 5
export const FH_IN_WATER = 1 << 6
export const FH_NEW_CAR = 1 << 11
export const FH_OTHER_INPUT = 1 << 12
/** Version 3: the game's tyre model was read (latSlipOpt is the tyres' own peak; the tyre fields are valid). */
export const FH_TYRE_KNOWN = 1 << 13
/** The tyre-force SAT's scale (see the SAT): its peak lands near 1, as ikt's curve does. */
const FORCE_SAT_SCALE = 1.5
/** The tyre-force SAT is capped at ikt's curve times this (see the SAT loop). */
const FORCE_ON_CENTRE_CAP = 1.25
// Low-speed fix (2026-12-16): the game's tyre data is used from GAME_MIN_SPEED going forwards, its sign taken as + until
// learnt (the low-speed log showed the game's slip angle and side force in ikt's convention: + on both front tyres in a
// right turn at 4-5 m/s; at full lock at a crawl the inner and outer tyres cancel). Below that and in reverse,
// LOW_SPEED_CENTRE (ikt units at full lock) stands in for the steering geometry's self-centring.
const GAME_MIN_SPEED = 1.0
const LOW_SPEED_CENTRE = 2500
// Highway wobble fix (2026-12-16; not in ikt): a viscous damper against the rim's speed, played by the FFB host at its
// own loop rate. ikt's damper is a friction effect, which does little against a hands-off oscillation, and the SAT
// arrives ~50-100 ms late (script tick plus the host's ramp), so at 55 mph with relaxed hands the rim wobbled side to
// side. VISC_MAX is the force per unit of rim speed (rim range per second) at full road speed.
// 2026-12-17: 9000 -> 4500. At full strength (from 25 m/s) it made quick steering heavy and, its rim speed being
// smoothed over ~30 ms, kicked the rim left and right at speed (user: "jerks really hard to the left and right").
// 2026-12-17: tried 0 (the base's own 15% damping alone): bad wobbles when speeding (user), so back to 4500.
// 2026-12-18: 9000. The wobble log (hands off, 2026-12-18 00:27) showed a swing growing from 16 to 99 deg over 5 s at
// ~1 Hz with 4500: the car's yaw lags the rim, so the tyre force feeds the swing; at 1 Hz the 20 ms lag is not it.
// 9000 was tried on 2026-12-16 with ~50 ms lag and a 4000 cap and jerked; the lag is now ~20 ms and the host's cap 7000.
const VISC_MAX = 9000

const FW_DOWN = 1 << 0
const FW_STEERED = 1 << 1
const FW_FRONT = 1 << 4
const FW_BURST = 1 << 5
const FW_BURST_FULL = 1 << 6

export type FfbPacketWheel = {
  flags: number
  corner: number
  slipAngle: number
  vLat: number
  vLong: number
  contactVLong: number
  tyreSpeed: number
  slipRatio: number
  load: number
  steerAngle: number
  compression: number
  compSpeed: number
  posX: number
  posY: number
  /** Version 3, with FH_TYRE_KNOWN: rad, the game's lateral slip angle (its own sign; 0 if not sent). */
  gameSlip: number
  /** Version 3: rad, the tyre's peak slip angle (0 if not sent). */
  peakSlip: number
  /** Version 3, with FH_TYRE_KNOWN: the tyre's grip from the game's tyre model (1 on the road block); else 1. */
  grip: number
  /** Version 3: N, the game's lateral tyre force (0 if not sent). */
  forceLat: number
}

export type FfbPacket = {
  version: number
  domain: number
  seq: number
  timeMs: number
  flags: number
  dt: number
  speed: number
  velX: number
  velY: number
  velZ: number
  yawRate: number
  /** m/s, forward body-velocity change since the last packet (0 with FH_NEW_CAR). */
  dvY: number
  accY: number
  collision: number
  steerIn: number
  rimRange: number
  softLock: number
  submerged: number
  steeredRestLoad: number
  latSlipOpt: number
  /** ikt's SteeringMult for this vehicle (version 2; 1 in a version 1 packet). */
  steerMult: number
  /** Version 3, with FH_TYRE_KNOWN: the steered tyres' mean grip; else 1. */
  tyreGrip: number
  wheels: FfbPacketWheel[]
}

/** True when the datagram is MozaVI's FFB packet (the FFB host's axis JSON on the same port starts with "{"). */
export function isFfbPacket(msg: Buffer): boolean {
  return msg.length >= 4 && msg[0] === 0x4d && msg[1] === 0x5a && msg[2] === 0x46 && msg[3] === 0x42 // "MZFB"
}

// ---- MozaVI's physics-rate tyre data ("MZFW", [ffb] FastPacket, 2026-12-16) ----------------------------------------
// 16-byte head (magic, u32 seq, u32 microseconds, u8 count, 3 pad) + 24 bytes a wheel (u8 corner, u8 flags 1 down
// 2 tyre known, u16 pad, f32 gameSlip, forceLat, load, compression, slipRatio), from every physics step (at most every
// 8 ms). Merged into the last full packet (mergeFfbFast) so ikt's model runs at that rate on fresh tyre data.
export type FfbFastWheel = {
  corner: number
  down: boolean
  tyreKnown: boolean
  gameSlip: number
  forceLat: number
  load: number
  compression: number
  slipRatio: number
}
export type FfbFast = { seq: number; timeUs: number; wheels: FfbFastWheel[] }

export function isFfbFastPacket(msg: Buffer): boolean {
  return msg.length >= 16 && msg[0] === 0x4d && msg[1] === 0x5a && msg[2] === 0x46 && msg[3] === 0x57 // "MZFW"
}

export function parseFfbFast(msg: Buffer): FfbFast | null {
  if (!isFfbFastPacket(msg)) return null
  const count = Math.min(msg.readUInt8(12), 6)
  if (msg.length < 16 + 24 * count) return null
  const f = (o: number) => {
    const v = msg.readFloatLE(o)
    return Number.isFinite(v) ? v : 0
  }
  const wheels: FfbFastWheel[] = []
  for (let i = 0; i < count; i++) {
    const b = 16 + 24 * i
    const fl = msg.readUInt8(b + 1)
    wheels.push({
      corner: msg.readUInt8(b),
      down: (fl & 1) !== 0,
      tyreKnown: (fl & 2) !== 0,
      gameSlip: f(b + 4),
      forceLat: f(b + 8),
      load: f(b + 12),
      compression: f(b + 16),
      slipRatio: f(b + 20),
    })
  }
  return { seq: msg.readUInt32LE(4), timeUs: msg.readUInt32LE(8), wheels }
}

/** The merge's state: the last fast packet's time and each corner's compression (for the suspension speeds). */
export type FfbFastState = { prevUs: number | null; prevComp: Map<number, number> }
export function newFfbFastState(): FfbFastState {
  return { prevUs: null, prevComp: new Map() }
}

/**
 * The last full packet with a fast packet's wheel data in it: tyre slip, side force, load, suspension (its speed over
 * the fast interval), ground contact and slip ratio by corner; dt the fast interval; dv the one passed in (the full
 * packet's velocity change, taken once, so collisions still play) else 0; FH_NEW_CAR only when asked. The body motion
 * (speed, velocity, body slip angles) stays the full packet's: the game updates it once per frame.
 */
export function mergeFfbFast(
  base: FfbPacket,
  fast: FfbFast,
  st: FfbFastState,
  dv: number,
  newCar: boolean,
): FfbPacket {
  const iv = st.prevUs === null ? 0 : ((fast.timeUs - st.prevUs) >>> 0) / 1e6
  st.prevUs = fast.timeUs
  const dt = iv > 0.002 && iv < 0.05 ? iv : 0.008
  if (newCar) st.prevComp.clear()
  const wheels = base.wheels.map((w) => {
    const fw = fast.wheels.find((x) => x.corner === w.corner)
    if (!fw) return { ...w }
    const prev = st.prevComp.get(w.corner)
    st.prevComp.set(w.corner, fw.compression)
    return {
      ...w,
      flags: fw.down ? w.flags | FW_DOWN : w.flags & ~FW_DOWN,
      load: fw.load,
      compression: fw.compression,
      compSpeed: prev === undefined ? 0 : (fw.compression - prev) / dt,
      slipRatio: fw.slipRatio,
      gameSlip: fw.tyreKnown ? fw.gameSlip : w.gameSlip,
      forceLat: fw.tyreKnown ? fw.forceLat : w.forceLat,
    }
  })
  return {
    ...base,
    timeMs: Math.floor(fast.timeUs / 1000),
    dt,
    flags: newCar ? base.flags | FH_NEW_CAR : base.flags & ~FH_NEW_CAR,
    dvY: dv,
    accY: 0,
    wheels,
  }
}

/** Reads one packet; null if it is short or not version 1+. Later versions only add fields at the end. */
export function parseFfbPacket(msg: Buffer): FfbPacket | null {
  if (!isFfbPacket(msg) || msg.length < HEAD_V1) return null
  const version = msg.readUInt16LE(4)
  const headSize = msg.readUInt16LE(6)
  const wheelSize = msg.readUInt16LE(8)
  const wheelCount = Math.min(msg.readUInt8(10), 6)
  if (version < 1 || headSize < HEAD_V1 || wheelSize < WHEEL_V1) return null
  if (msg.length < headSize + wheelCount * wheelSize) return null
  const f = (o: number) => {
    const v = msg.readFloatLE(o)
    return Number.isFinite(v) ? v : 0
  }
  const flags = msg.readUInt32LE(20)
  const tyreKnown = version >= 3 && (flags & FH_TYRE_KNOWN) !== 0
  const wheelsV3 = tyreKnown && wheelSize >= WHEEL_V3
  const wheels: FfbPacketWheel[] = []
  for (let i = 0; i < wheelCount; i++) {
    const b = headSize + i * wheelSize
    wheels.push({
      flags: msg.readUInt8(b),
      corner: msg.readUInt8(b + 1),
      slipAngle: f(b + 4),
      vLat: f(b + 8),
      vLong: f(b + 12),
      contactVLong: f(b + 16),
      tyreSpeed: f(b + 20),
      slipRatio: f(b + 24),
      load: f(b + 28),
      steerAngle: f(b + 32),
      compression: f(b + 36),
      compSpeed: f(b + 40),
      posX: f(b + 44),
      posY: f(b + 48),
      gameSlip: wheelsV3 ? f(b + 52) : 0,
      peakSlip: wheelsV3 ? f(b + 56) : 0,
      grip: wheelsV3 ? f(b + 64) || 1 : 1,
      forceLat: wheelsV3 ? f(b + 68) : 0,
    })
  }
  return {
    version,
    domain: msg.readUInt8(11),
    seq: msg.readUInt32LE(12),
    timeMs: msg.readUInt32LE(16),
    flags,
    dt: f(24),
    speed: f(28),
    velX: f(32),
    velY: f(36),
    velZ: f(40),
    yawRate: f(44),
    dvY: f(60),
    accY: f(72),
    collision: f(80),
    steerIn: f(88),
    rimRange: f(108),
    softLock: f(112),
    submerged: f(116),
    steeredRestLoad: f(120),
    latSlipOpt: f(124),
    steerMult: headSize >= HEAD_V2 && version >= 2 ? f(136) || 1 : 1,
    tyreGrip: tyreKnown && headSize >= HEAD_V3 ? f(140) || 1 : 1,
    wheels,
  }
}

// ---- the force lookup table (ikt LUTFile, WheelDirectInput AssignLut) ---------------------------------------
export type IktLut = { points: [number, number][]; status: string }

/** Most LUT points sent to the FFB host (the whole table goes in one UDP datagram, at most ~64 KB). */
export const IKT_LUT_MAX_POINTS = 512

/** A LUT value to 4 decimals: the host's table has 10000 steps, so nothing finer is played. */
const lutRound = (v: number) => Math.round(v * 10000) / 10000

/**
 * ikt's LUT file: one "in|out" pair per line (both 0..1), input force -> output force. ikt rejects a table whose
 * first output is not 0 or whose last is not 1 (within 0.01), and plays without it. Relative paths are resolved by
 * the caller. Values are rounded to 4 decimals, and a table longer than IKT_LUT_MAX_POINTS is thinned to that many
 * evenly spread points (first and last kept; the host interpolates linearly between them, as ikt does).
 */
export function loadIktLut(file: string): IktLut {
  if (!file) return { points: [], status: 'none' }
  let text: string
  try {
    text = fs.readFileSync(file, 'utf8')
  } catch {
    return { points: [], status: `cannot open ${file}` }
  }
  const map = new Map<number, number>()
  for (const token of text.split(/\s+/)) {
    if (!token) continue
    const m = /^(-?[\d.]+(?:e-?\d+)?)\|(-?[\d.]+(?:e-?\d+)?)$/i.exec(token)
    if (!m) continue // ikt logs and skips a bad line
    const input = Number(m[1])
    const output = Number(m[2])
    if (!Number.isFinite(input) || !Number.isFinite(output)) continue
    map.set(lutRound(Math.max(0, Math.min(1, input))), lutRound(Math.max(0, Math.min(1, output))))
  }
  let points = [...map.entries()].sort((a, b) => a[0] - b[0])
  if (points.length === 0) return { points: [], status: 'empty, not used' }
  if (Math.abs(points[0][1]) > 0.01) return { points: [], status: 'first value is not 0, not used' }
  if (Math.abs(points[points.length - 1][1] - 1) > 0.01) return { points: [], status: 'last value is not 1, not used' }
  const read = points.length
  if (read > IKT_LUT_MAX_POINTS) {
    const all = points
    points = []
    for (let i = 0; i < IKT_LUT_MAX_POINTS; i++) points.push(all[Math.round((i * (read - 1)) / (IKT_LUT_MAX_POINTS - 1))])
  }
  return { points, status: read > points.length ? `${points.length} points (of ${read})` : `${points.length} points` }
}

// ---- ikt's maths ------------------------------------------------------------------------------------------------
/** ikt's map(): linear, not clamped. */
function map(x: number, x1: number, x2: number, y1: number, y2: number): number {
  if (x2 === x1) return y1
  return ((x - x1) * (y2 - y1)) / (x2 - x1) + y1
}

function clamp(n: number, a: number, b: number): number {
  return Math.max(a, Math.min(b, n))
}

/** ikt GetProfiledFFBValue: profile 0 rises fast then eases into 1; profile 1 is plain gamma. */
export function iktProfiled(x: number, gamma: number, profile: number): number {
  if (profile === 0) return x + (1 - x) * (Math.pow(x, gamma) * (gamma + 1 - gamma * x))
  return Math.pow(x, gamma)
}

/**
 * ikt calcSlipRatio: |slip| 0..opt -> 0..1, then down to 0 at 2.5 x opt; shaped by the response curve, which is
 * normalised for the tyres' optimum slip angle (SlipOptMin..Max -> SlipOptMinMult..MaxMult). Signed as the slip.
 * ikt clamps the normaliser with std::clamp(v, minMult, maxMult) while minMult (1.6) > maxMult (1.0). That is
 * undefined in C++, but ikt ships an MSVC build, whose clamp tests the upper bound first: ikt plays maxMult (1.0)
 * whenever the mapped value is above it (any slip opt below SlipOptMax, 25 deg) and minMult (1.6) otherwise. The
 * same tests in the same order here, so the curve is what ikt plays (with bounds in order it is a plain clamp).
 */
// MozaVI port (local change, 2026-12-16): the game's slip angle and side force carry the game's own sign, whose
// relation to ikt's slip angle (+ when the wheel moves left of where it points) is not known for certain. It is
// learnt per wheel corner while cornering: 30 packets in a row (~1.6 s) at over 8 m/s, both angles past 2 deg and
// agreeing on the relation, then kept for the app session (the game's convention is the same for every car). Until a
// wheel has it, that wheel uses ikt's own body angle. The first version took the size from the game and the sign from
// the body angle: driving straight, the front tyres' opposite toe forces then added up instead of cancelling, and the
// rim pulled hard to one side (user, 2026-12-16).
type GameSignLearn = { slip: number; force: number; votes: number; voteSlip: number; voteForce: number }
const gameSign: GameSignLearn[] = [0, 1, 2, 3].map(() => ({ slip: 0, force: 0, votes: 0, voteSlip: 0, voteForce: 0 }))
function learnGameSign(w: FfbPacketWheel, speed: number): GameSignLearn {
  const L = gameSign[w.corner & 3]!
  if (L.slip !== 0) return L
  const big = 2 / DEG
  if (speed > 8 && Math.abs(w.slipAngle) > big && Math.abs(w.gameSlip) > big && Math.abs(w.gameSlip) < 0.6 && w.forceLat !== 0) {
    const vs = w.gameSlip * w.slipAngle > 0 ? 1 : -1
    const vf = w.forceLat * w.slipAngle > 0 ? 1 : -1
    L.votes = vs === L.voteSlip && vf === L.voteForce ? L.votes + 1 : 1
    L.voteSlip = vs
    L.voteForce = vf
    if (L.votes >= 30) {
      L.slip = vs
      L.force = vf
      console.log(`[ikt-ffb] tyre data sign learnt for corner ${w.corner}: slip ${vs > 0 ? '+' : '-'}, force ${vf > 0 ? '+' : '-'}`)
    }
  } else if (Math.abs(w.slipAngle) > big) {
    L.votes = 0
  }
  return L
}

function calcSlipRatio(slip: number, slipOpt: number, s: IktFfbSettings): number {
  const postOptRatio = 2.5
  const postOptMin = 0
  const a = Math.abs(slip)
  let r: number
  if (a <= slipOpt) r = map(a, 0, slipOpt, 0, 1)
  else if (a <= postOptRatio * slipOpt) r = map(a, slipOpt, postOptRatio * slipOpt, 1, postOptMin)
  else r = postOptMin
  let normVal = map((slipOpt * 180) / Math.PI, s.slipOptMin, s.slipOptMax, s.slipOptMinMult, s.slipOptMaxMult)
  normVal = normVal > s.slipOptMaxMult ? s.slipOptMaxMult : normVal < s.slipOptMinMult ? s.slipOptMinMult : normVal
  const y = iktProfiled(clamp(r, 0, 1), s.responseCurve * normVal, s.ffbProfile)
  return y * Math.sign(slip)
}

/** ikt's soft lock (calculateSoftLock), in the steering frame (+ = right): past the car's lock the force walls off
 *  to 40000 at the rim's end, and the damper goes full while turning further out, 0 while turning back. */
export function iktSoftLock(
  total: number,
  damper: number,
  steer: number,
  steerSpeed: number,
  lockMult: number,
): { total: number; damper: number } {
  if (!(lockMult > 1)) return { total, damper }
  const eff = lockMult * steer
  if (eff > 1) return { total: map(eff, 1, lockMult, total, -40000), damper: steerSpeed > 0 ? 10000 : 0 }
  if (eff < -1) return { total: map(eff, -1, -lockMult, total, 40000), damper: steerSpeed < 0 ? 10000 : 0 }
  return { total, damper }
}

// ---- ikt's water model settings (port plan batch 3 item 3) -------------------------------------------------------
/**
 * ikt's [FORCE_FEEDBACK] SATFactor, Gamma and MaxSpeed (ScriptSettings defaults 0.8, 0.75, 80), used only by its water
 * model. The settings type (shared/types.ts IktFfbSettings) has no fields for them yet, so ikt's defaults are used; a
 * settings object that carries these keys overrides them.
 */
export type IktWaterSettings = { waterSatFactor: number; waterGamma: number; waterMaxSpeed: number }
export const DEFAULT_IKT_WATER: IktWaterSettings = { waterSatFactor: 0.8, waterGamma: 0.75, waterMaxSpeed: 80 }

function waterSettings(s: IktFfbSettings): IktWaterSettings {
  const o = s as IktFfbSettings & Partial<IktWaterSettings>
  const pick = (v: number | undefined, d: number, lo: number, hi: number) =>
    typeof v === 'number' && Number.isFinite(v) ? clamp(v, lo, hi) : d
  return {
    waterSatFactor: pick(o.waterSatFactor, DEFAULT_IKT_WATER.waterSatFactor, 0, 10),
    waterGamma: pick(o.waterGamma, DEFAULT_IKT_WATER.waterGamma, 0.01, 5),
    waterMaxSpeed: pick(o.waterMaxSpeed, DEFAULT_IKT_WATER.waterMaxSpeed, 1, 500),
  }
}

// ---- the model state, per car -----------------------------------------------------------------------------------
export type IktState = {
  lastLongSlip: number
  detailHist: number[]
  prevSeq: number | null
  lost: number
  prevTimeMs: number | null
  intervalSm: number
  collisionSeq: number
  prevSteerIn: number
}

export function newIktState(): IktState {
  return {
    lastLongSlip: 1,
    detailHist: [],
    prevSeq: null,
    lost: 0,
    prevTimeMs: null,
    intervalSm: 0.052,
    collisionSeq: 0,
    prevSteerIn: 0,
  }
}

export type IktForces = {
  /** ikt's model owns the wheel for this packet (it plays, or releases it while not driving). */
  owns: boolean
  state: IktFfbDebug['state']
  /** Constant force, steering frame (+ pushes the rim to the right), SAT + detail, before the soft lock. */
  force: number
  /** ikt's damper (a DirectInput friction coefficient, 0..10000), before the soft lock. */
  damper: number
  /** Collision jolt magnitude (0..10000); a new jolt when collisionSeq changes. */
  collision: number
  collisionSeq: number
  /** Rim range / soft lock (ikt AngleMax / AngleCar): > 1 plays the soft lock wall. */
  lockMult: number
  /** Viscous damping (force per rim range per second), played by the host against the rim's speed; 0 if missing. */
  visc?: number
  dt: number
  debug: IktFfbDebug
}

const DEG = 180 / Math.PI
/** ikt's frame time (GET_FRAME_TIME at 60 fps), for its per-frame collision and detail windows. */
const IKT_FRAME_S = 1 / 60

/**
 * One packet through ikt's ground model, or for a boat its water model (iktWaterForces). `lutActive`: a valid LUT is
 * loaded (ikt then skips AntiDeadForce). Aircraft and trains do not play it (owns false: the bridge model keeps
 * playing them; ikt plays no FFB there). Not driving, or another input driving: owns true with no force (ikt plays no
 * wheel FFB then).
 */
export function computeIktForces(
  p: FfbPacket,
  s: IktFfbSettings,
  st: IktState,
  lutActive: boolean,
  lutStatus: string,
  now: number,
): IktForces {
  if (p.flags & FH_NEW_CAR) {
    st.lastLongSlip = 1
    st.detailHist = []
  }
  if (st.prevSeq !== null) {
    const gap = (p.seq - st.prevSeq - 1) >>> 0
    if (gap > 0 && gap < 1000) st.lost += gap
  }
  st.prevSeq = p.seq
  if (st.prevTimeMs !== null) {
    const iv = ((p.timeMs - st.prevTimeMs) >>> 0) / 1000
    if (iv > 0 && iv < 1) st.intervalSm += (iv - st.intervalSm) * 0.1
  }
  st.prevTimeMs = p.timeMs

  const dt = clamp(p.dt > 0 ? p.dt : st.intervalSm, 0.004, 0.25)
  const lockMult = p.softLock > 0 && p.rimRange > 0 ? p.rimRange / p.softLock : 0
  const debug: IktFfbDebug = {
    at: now,
    state: 'play',
    domain: p.domain,
    seq: p.seq,
    lost: st.lost,
    rateHz: st.intervalSm > 0 ? Math.round(10 / st.intervalSm) / 10 : 0,
    speed: p.speed,
    sat: 0,
    detail: 0,
    damper: 0,
    total: 0,
    final: 0,
    collision: 0,
    longSlip: st.lastLongSlip,
    longSlipMult: 1,
    velFac: 0,
    weightFactor: 0,
    slipRatio: 0,
    steerIn: p.steerIn,
    lockMult,
    lut: lutStatus,
    wheels: [],
  }
  const idle = (state: IktFfbDebug['state'], owns: boolean): IktForces => {
    debug.state = state
    return { owns, state, force: 0, damper: 0, collision: 0, collisionSeq: st.collisionSeq, lockMult: 0, dt, debug }
  }
  if (!(p.flags & FH_DRIVING)) return idle('idle', true)
  if (p.flags & FH_OTHER_INPUT) return idle('other', true)
  if (p.domain === 3) return iktWaterForces(p, s, st, lutActive, dt, lockMult, debug)
  if (p.domain !== 1 && p.domain !== 2) return idle('domain', false)

  const wheels = p.wheels
  const burstKnown = (p.flags & FH_BURST_KNOWN) !== 0
  const bike = p.domain === 2 || wheels.length === 2
  const steered = wheels.filter((w) => w.flags & FW_STEERED)

  // ---- SAT (ikt calculateSat): the front wheels' slip angles ----
  // ikt: bikes use the front wheel; a vehicle with one steered wheel its wheel 0; the rest wheels 0 and 1.
  let satWheels: FfbPacketWheel[]
  if (bike) satWheels = wheels.filter((w) => w.flags & FW_FRONT).slice(0, 1)
  else if (steered.length === 1) satWheels = wheels.filter((w) => w.corner === 0).slice(0, 1)
  else satWheels = [0, 1].map((c) => wheels.find((w) => w.corner === c)).filter((w): w is FfbPacketWheel => !!w)
  if (satWheels.length === 0 && wheels.length > 0) satWheels = [wheels[0]]

  const slipOpt = p.latSlipOpt > 0.01 ? p.latSlipOpt : (22.5 * Math.PI) / 180
  // MozaVI port (local change, 2026-12-16): the SAT source (settings "Tyre data"). The game's slip angle is clamped
  // at a crawl, so below 3 m/s ikt's own angle stands in (the SAT fades out below 2 m/s anyway). The game's values
  // keep their own signs, turned into ikt's convention per wheel by learnGameSign (above).
  const source = s.satSource ?? DEFAULT_SAT_SOURCE
  // 2026-12-16: from 1 m/s (was 3), and only going forwards.
  const gameOk = p.version >= 3 && (p.flags & FH_TYRE_KNOWN) !== 0 && p.speed > GAME_MIN_SPEED && p.velY > 0.5
  let forceWheels = 0
  let slipRatio = 0
  let longSlip = 0
  let maxLoad = 0
  for (const w of satWheels) {
    const learnt = gameOk && source !== 'body' && w.peakSlip > 0.002 ? learnGameSign(w, p.speed) : null
    // Until learnt (above 8 m/s), the game's sign is taken as + (see GAME_MIN_SPEED). ikt's own body slip angle is the
    // fallback only with Tyre data = body: in GTA VI at a crawl it reads toward the inside of the turn (-21 deg on the
    // inner front at full lock, low-speed log 2026-12-16), so its SAT pulled the rim on to full lock. A game slip angle
    // past 57 deg (it reads up to 84 at a standstill) is not used.
    const useGame = !!learnt && Math.abs(w.gameSlip) < 1.0
    const slipSign = learnt?.slip || 1
    const forceSign = learnt?.force || 1
    const slip = useGame ? w.gameSlip * slipSign : source === 'body' ? w.slipAngle : 0
    let r: number
    if (useGame && source === 'gameForce' && w.forceLat !== 0 && p.steeredRestLoad > 1) {
      // The game's side force times a pneumatic trail: the trail is longest with no slip and shrinks to 0 at 2.5 x the
      // peak slip angle (ikt's falloff point), so the torque peaks a little before the force does and goes light as
      // the tyre slides. Over the steered wheels' rest load, x FORCE_SAT_SCALE: on the road tyre driven on
      // 2026-12-16 (side force / load about 0.35 at 1 deg, 0.8 at 4, 1.0 from the 6.75 deg peak) that tops out near 1
      // at about 5 deg, the level ikt's curve reaches at its peak. Load, grip, surface and damage (burst tyres too) are
      // in the game's force already, so ikt's weight, grip, burst and long-slip factors are not applied to it.
      const trail = clamp(1 - Math.abs(w.gameSlip) / (2.5 * w.peakSlip), 0, 1)
      // Signed: the two front tyres' toe forces cancel when driving straight.
      const m = (w.forceLat * forceSign * trail * FORCE_SAT_SCALE) / p.steeredRestLoad
      // Never steeper than ikt's own curve (on the game's slip angle and peak) x FORCE_ON_CENTRE_CAP: the game's
      // tyre force rises about 3 x as fast near centre as ikt's linear curve, and with the force updated only every
      // script tick (~52 ms) that stiff a spring oscillated at road speed off centre (user, 2026-12-16). Past the
      // curve's peak the force is the smaller one again, so the wheel still goes light as the tyre slides.
      const cap = Math.abs(calcSlipRatio(slip, w.peakSlip, s)) * clamp(w.grip, 0, 2) * FORCE_ON_CENTRE_CAP
      r = Math.sign(m) * Math.min(Math.abs(clamp(m, -1.5, 1.5)), cap)
      forceWheels++
    } else {
      r = calcSlipRatio(slip, useGame ? w.peakSlip : slipOpt, s)
      // ikt multiplies by the tyre's grip (and wet grip): version 3 sends the game's tyre grip (1 on the road, less on
      // the off-road block); wet grip is not known in GTA VI and is taken as 1.
      r *= clamp(w.grip, 0, 2)
      // ikt tests "burst" first, then "completely burst"
      if (burstKnown && w.flags & FW_BURST) r *= 0.25
      else if (burstKnown && w.flags & FW_BURST_FULL) r *= 0.1
    }
    slipRatio += r
    // Long slip: tyre speed against ground speed, whichever is larger over the other (each at least 1).
    // The tyre speed is taken along the direction of travel (+ rolling with it), so the game's spin sign does
    // not matter; ikt's tyre speed is + forward.
    const amp = Math.hypot(w.vLat, w.vLong)
    const tyre = Math.abs(w.contactVLong) > 0.5 ? w.tyreSpeed * Math.sign(w.contactVLong) : Math.abs(w.tyreSpeed)
    const thisLong = tyre >= amp ? tyre / Math.max(1, amp) : amp / Math.max(1, tyre)
    longSlip += thisLong
    if (w.load > maxLoad) maxLoad = w.load
    debug.wheels.push({
      corner: w.corner,
      angleDeg: Math.round(slip * DEG * 100) / 100,
      slipRatio: Math.round(r * 1000) / 1000,
      longSlip: Math.round(thisLong * 100) / 100,
      load: Math.round(w.load),
    })
  }
  const n = Math.max(1, satWheels.length)
  slipRatio /= n
  longSlip = clamp(longSlip / n, 1, 10)
  // Let the long slip rise slowly (ikt: lerp at 1 x frame time) so GTA's ABS jerks do not shake the rim.
  if (longSlip > st.lastLongSlip) longSlip = st.lastLongSlip + (longSlip - st.lastLongSlip) * Math.min(1, dt)
  st.lastLongSlip = longSlip
  const longSlipMult = clamp(map(longSlip, 1, 2, 1, 0), 0.2, 1)
  // Long slip is unstable at a crawl: fade the SAT in from 0.5 to 2 m/s.
  const velFac = clamp(map(p.speed, 0.5, 2, 0, 1), 0, 1)
  // Heavier under braking, lighter when the front unloads, 0 in the air: the heaviest steered wheel's load over its
  // design load (ikt: mass x front bias / 2; here MozaVI's learnt rest load of the steered wheels).
  let weightFactor = p.steeredRestLoad > 1 ? maxLoad / p.steeredRestLoad : 1
  if (weightFactor < 1) weightFactor = Math.pow(Math.max(0, weightFactor), 2.5)
  // The tyre-force SAT carries load and long slip itself (see above): no weight or long-slip factor on it.
  const forceSat = forceWheels === satWheels.length && forceWheels > 0
  let sat = s.satAmpMult * 10000 * slipRatio * velFac * (forceSat ? 1 : weightFactor * longSlipMult)
  // 2026-12-17 (not in ikt): lighter at highway speed, as speed-sensitive power steering. The tyres' SAT stiffens with
  // speed, and with ~20-40 ms from the game to the rim that stiff a spring wobbled hands-off and was hard to push off
  // centre (user). x1 up to 20 m/s (45 mph), down to x0.6 at 35 m/s (78 mph) and above.
  sat *= clamp(map(p.speed, 20, 35, 1, 0.6), 0.6, 1)
  // AntiDeadForce: lift a non-zero SAT above the wheel's own deadzone (not with a LUT, which does that itself)
  if (!lutActive && s.antiDeadForce > 0) {
    const adf = s.antiDeadForce
    if (sat > 0) sat = map(sat, 0, 10000, adf, 10000)
    else if (sat < 0) sat = map(sat, -10000, 0, -10000, -adf)
  }
  // The slip angle is + when the wheel moves to the left of where it points (it points right of its path), and
  // the SAT turns it back into its path: to the left, i.e. - in the steering frame.
  // Low-speed self-centring (2026-12-16; not in ikt), against the rim's position: fades in from 0.3 to 1 m/s and out
  // from 2 to 6 m/s going forwards (the tyres' SAT takes over), or from 6 to 10 m/s in reverse, where the tyre data is
  // not used.
  const rev = p.velY < -0.3
  const centreFade =
    clamp(map(p.speed, 0.3, 1, 0, 1), 0, 1) * clamp(rev ? map(p.speed, 6, 10, 1, 0) : map(p.speed, 2, 6, 1, 0), 0, 1)
  const centre = -s.satAmpMult * LOW_SPEED_CENTRE * clamp(p.steerIn, -1, 1) * centreFade
  const satSteer = -sat + centre

  // ---- detail (ikt calculateDetail): front suspension speeds, averaged over ikt's DetailMAW window ----
  // ikt plays 1000 x DetailMult x (FR - FL) in its DirectInput frame, where + is to the left (see the soft lock and
  // the water SAT), so a right-front compression pushes the rim left. In the steering frame (+ right) that is FL - FR.
  // (ikt's comment says "left should pull left", but this is what it plays.)
  // ikt averages DetailMAW game frames (3 at ~60 fps, ~50 ms); each packet's compSpeed is already a change over the
  // packet interval (~52 ms), so the window is DetailMAW frames' worth of packets (1 at ~19 Hz), not DetailMAW packets.
  // Divided by the window length even while fewer samples are held, as ikt divides by DetailMAW.
  let detail = 0
  const fl = wheels.find((w) => w.corner === 0)
  const fr = wheels.find((w) => w.corner === 1)
  if (wheels.length > 2 && fl && fr) {
    const win = Math.max(1, Math.round((s.detailMaw * IKT_FRAME_S) / dt))
    st.detailHist.push(fl.compSpeed - fr.compSpeed)
    while (st.detailHist.length > win) st.detailHist.shift()
    const sum = st.detailHist.reduce((a, b) => a + b, 0)
    detail = clamp(1000 * s.detailMult * (sum / win), -s.detailLim, s.detailLim)
  }

  // ---- damper (ikt calculateDamper, gain 50) ----
  let damper = 0
  {
    const dMax = s.damperMax
    const dMin = s.damperMin
    let d = s.damperMinSpeed > 0 ? map(Math.abs(p.velY), 0, s.damperMinSpeed, dMax, dMin) : dMin
    d = Math.max(d, dMin)
    const inAir = steered.filter((w) => !(w.flags & FW_DOWN)).length
    const offGround = steered.length > 0 ? inAir / steered.length : 0
    d *= 1 - offGround
    for (const w of steered) {
      if (burstKnown && w.flags & FW_BURST) d *= 0.75
      else if (burstKnown && w.flags & FW_BURST_FULL) d *= 0.5
    }
    d *= clamp(p.tyreGrip, 0, 2)  // ikt: x the tyre grip (version 3; else 1)
    d = clamp(d, dMin, dMax * 2)
    if (p.flags & FH_ENGINE_KNOWN && !(p.flags & FH_ENGINE_RUNNING)) d *= 2
    damper = Math.round(d * 50)
  }

  // ---- collision (ikt PlayFFBGround): above 5 g of forward/back deceleration, 500..10000 for 5..50 g ----
  // ikt's g is one game frame's velocity change over its frame time (~16.7 ms at 60 fps). A crash lands within a
  // frame or two, and the packet's dv spans ~52 ms, so dv / dt would read ~3x less than ikt does: the packet's
  // velocity change is taken as an impulse at ikt's frame time instead (sustained braking reads ~3x more than in
  // ikt, still under 5 g up to ~1.6 g).
  let collision = 0
  const g = Math.abs(p.dvY) / IKT_FRAME_S / 9.81
  if (g > 5) {
    collision = Math.round(clamp(map(g, 5, 50, 500, 10000) * s.collisionMult, -10000, 10000))
    st.collisionSeq = (st.collisionSeq + 1) >>> 0
  }

  const total = Math.round(satSteer + detail)
  // Estimate of ikt's final force for the readout: the soft lock at the packet's rim position
  const steerSpeed = (p.steerIn - st.prevSteerIn) / dt
  st.prevSteerIn = p.steerIn
  const lock = iktSoftLock(total, damper, p.steerIn, steerSpeed, lockMult)

  debug.sat = Math.round(satSteer)
  debug.detail = Math.round(detail)
  debug.damper = clamp(Math.round(lock.damper), -10000, 10000)
  debug.total = total
  // Unclamped, like ikt's FFBFin readout (shown red past 10000, where the wheel clips)
  debug.final = Math.round(lock.total)
  debug.collision = collision
  debug.longSlip = Math.round(longSlip * 100) / 100
  debug.longSlipMult = Math.round(longSlipMult * 100) / 100
  debug.velFac = Math.round(velFac * 100) / 100
  debug.weightFactor = Math.round(weightFactor * 100) / 100
  debug.slipRatio = Math.round(slipRatio * 1000) / 1000

  return {
    owns: true,
    state: 'play',
    force: total,
    damper: clamp(damper, 0, 10000),
    // From 4 to 12 m/s in to full, x0 off the ground (the steered wheels' share in the air, as the damper).
    visc: Math.round(
      // 2026-12-17: full from 12 m/s (27 mph), was 25: with the friction cut to 7.5% (realism pass) the rim wobbled
      // without settling at 30-40 mph, where this was only half in (user).
      VISC_MAX * clamp(map(p.speed, 4, 12, 0, 1), 0, 1) *
        // 2026-12-18: and stronger past highway speed on a curve, (speed / 31 m/s)^1.2 from 70 mph: x1.56 at 100 mph,
        // x2.2 at 134 mph, x3.1 at 180 mph, at most x3.3 (the host's own limit); a swing did not settle at 104 mph and
        // faster cars need more (user).
        clamp(Math.pow(Math.max(p.speed, 31) / 31, 1.2), 1, 3.3) *
        (steered.length > 0 ? 1 - steered.filter((w) => !(w.flags & FW_DOWN)).length / steered.length : 1),
    ),
    collision,
    collisionSeq: st.collisionSeq,
    lockMult,
    dt,
    debug,
  }
}

/**
 * MozaVI port (local change), port plan batch 3 item 3 (plan 5.19): ikt's water model (WheelInput PlayFFBWater with
 * calculateSatNonWheel and calculateDamper) for a boat. Written from ikt's logic; see FFB-PACKET.md "Boats".
 * - In the water: submerged > 0.1 (FH_IN_WATER, MozaVI's read of GET_ENTITY_SUBMERGED_LEVEL).
 * - Damper: the ground damper with an off-ground share of 0.25 in the water and 1 out of it (no wheels: no burst or
 *   grip factors), doubled with the engine off, x 50.
 * - SAT: ikt's proportional controller (gain 1, no I or D, so no state) on the sideways speed, scaled down towards
 *   MaxSpeed, against the sideways speed the yaw rate asks for; x 750 (ikt's gain when not hovering) x SATAmpMult.
 *   Out of the water: 0. ikt's hover branch (gain 100) has no GTA VI counterpart.
 * - No detail (ikt's needs three or more wheels) and no collision jolt (ikt's water model plays none).
 * ikt's DirectInput force is + to the left, so the steering frame (+ right) gets -SAT, as the soft lock above.
 */
function iktWaterForces(
  p: FfbPacket,
  s: IktFfbSettings,
  st: IktState,
  lutActive: boolean,
  dt: number,
  lockMult: number,
  debug: IktFfbDebug,
): IktForces {
  const w = waterSettings(s)
  const inWater = (p.flags & FH_IN_WATER) !== 0

  // ---- damper (ikt calculateDamper, gain 50) ----
  let d = s.damperMinSpeed > 0 ? map(Math.abs(p.velY), 0, s.damperMinSpeed, s.damperMax, s.damperMin) : s.damperMin
  d = Math.max(d, s.damperMin)
  d *= 1 - (inWater ? 0.25 : 1)
  d = clamp(d, s.damperMin, s.damperMax * 2)
  if (p.flags & FH_ENGINE_KNOWN && !(p.flags & FH_ENGINE_RUNNING)) d *= 2
  const damper = Math.round(d * 50)

  // ---- SAT (ikt calculateSatNonWheel(750, yaw rate)) ----
  const speed = p.speed
  const maxSpeed = w.waterMaxSpeed
  const spdMap = Math.pow(Math.min(speed, maxSpeed * 2) / (maxSpeed * 2), w.waterGamma) * maxSpeed
  const spdRatio = speed === 0 ? 1 : spdMap / speed
  const steerMult = p.steerMult > 0 ? p.steerMult : 1
  const expectedX = spdMap * -Math.sin(p.yawRate / steerMult)
  // ikt's PID gets (actual = the expected sideways speed, setpoint = the measured one x SATFactor): error = setpoint -
  // actual, output = 1 x error.
  const error = p.velX * spdRatio * w.waterSatFactor - expectedX
  let sat = s.satAmpMult * 750 * -error
  if (!lutActive && s.antiDeadForce > 0) {
    const adf = s.antiDeadForce
    if (sat > 0) sat = map(sat, 0, 10000, adf, 10000)
    else if (sat < 0) sat = map(sat, -10000, 0, -10000, -adf)
  }
  if (Math.abs(speed) <= 0.1) sat *= speed // ikt Math::Near(speed, 0, 0.1)
  if (!inWater) sat = 0
  if (!Number.isFinite(sat)) sat = 0
  const satSteer = -sat

  const total = Math.round(satSteer)
  const steerSpeed = (p.steerIn - st.prevSteerIn) / dt
  st.prevSteerIn = p.steerIn
  const lock = iktSoftLock(total, damper, p.steerIn, steerSpeed, lockMult)
  debug.sat = Math.round(satSteer)
  debug.detail = 0
  debug.damper = clamp(Math.round(lock.damper), -10000, 10000)
  debug.total = total
  debug.final = Math.round(lock.total)
  debug.collision = 0
  return {
    owns: true,
    state: 'play',
    force: total,
    damper: clamp(damper, 0, 10000),
    collision: 0,
    collisionSeq: st.collisionSeq,
    lockMult,
    dt,
    debug,
  }
}
