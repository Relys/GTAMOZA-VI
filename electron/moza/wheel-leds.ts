/**
 * MozaVI port (local change, 2026-12-17): the wheel's RPM LED strip from the game's RPM, over the base's serial port
 * (boxflat's protocol; the shared hold in moza-port.ts). The wheel is device 23, reached through the base's port;
 * write group 63:
 *   telemetry-mode     id [28, 0], 1 byte: 1 = telemetry (the LEDs follow what is sent)
 *   send-rpm-telemetry id [26, 0], 2 bytes: bitmask of lit LEDs, little-endian, bit 0 = LED 1 (10 LEDs)
 * 2026-12-18: the ES wheel (the user's) ignores those; it takes boxflat's "old-send-telemetry" instead: write group 65,
 * id [253, 222], 4 bytes, big-endian bitmask (bit 0 = LED 1), no mode command. On the user's R5 + ES the wheel's settings
 * answer at the base's address (19; also 18), not boxflat's wheel addresses (23, 21): sent to 19 and 18, it lit all off
 * then all on as sent (user, 2026-12-18). The ES reported indicator mode 1 and the "Normal" timings.
 * Only while Pit House is closed (it holds the port otherwise; the open fails and is retried every 5 s). The port is
 * held only while the game sends in-car telemetry, and let go 5 s after that stops, so Pit House can open it again.
 */
import { acquireMozaPort, mozaFrame, mozaPortHeld, releaseMozaPort, writeMoza } from './moza-port'

const ES_GROUP = 65
const ES_IDS = [19, 18]
const LEDS = 10
/** RPM (MozaVI's scale: 0.2 idle .. 1 limiter) where the first LED lights, where all are lit, and where they flash. */
const RPM_FIRST = 0.55
const RPM_ALL = 0.9
const RPM_FLASH = 0.95
const RELEASE_MS = 5000
const MIN_GAP_MS = 20
const KEEPALIVE_MS = 1000
const OWNER = 'leds'

let acquiring = false
let lastLiveAt = 0
let lastMask = -1
let lastSentAt = 0
let loggedBusy = false

/** The LED mask to the ES wheel (both addresses); true if written. */
function sendMask(mask: number): boolean {
  const be = [(mask >>> 24) & 255, (mask >>> 16) & 255, (mask >>> 8) & 255, mask & 255]
  let ok = true
  for (const id of ES_IDS) ok = writeMoza(mozaFrame(ES_GROUP, id, [253, 222], be)) && ok
  return ok
}

function maskFor(rpm: number, now: number): number {
  if (rpm >= RPM_FLASH) return Math.floor(now / 100) % 2 === 0 ? (1 << LEDS) - 1 : 0
  const n = Math.max(0, Math.min(LEDS, Math.ceil(((rpm - RPM_FIRST) / (RPM_ALL - RPM_FIRST)) * LEDS)))
  return (1 << n) - 1
}

async function start() {
  if (acquiring) return
  acquiring = true
  try {
    if (await acquireMozaPort(OWNER)) {
      lastMask = -1
      loggedBusy = false
      console.log('[wheel-leds] RPM LEDs on')
    } else if (!loggedBusy) {
      loggedBusy = true
      console.log('[wheel-leds] COM port busy (Pit House open?); RPM LEDs off')
    }
  } finally {
    acquiring = false
  }
}

function stop() {
  if (!mozaPortHeld(OWNER)) return
  sendMask(0)
  releaseMozaPort(OWNER)
}

/** From each telemetry packet: the RPM while driving a car with the wheel, else null. */
export function updateWheelLeds(rpm: number | null) {
  const now = Date.now()
  if (rpm != null) lastLiveAt = now
  if (!mozaPortHeld(OWNER)) {
    if (rpm != null) void start()
    return
  }
  if (now - lastLiveAt > RELEASE_MS) return stop()
  const mask = rpm == null ? 0 : maskFor(rpm, now)
  if (mask === lastMask && now - lastSentAt < KEEPALIVE_MS) return
  if (now - lastSentAt < MIN_GAP_MS) return
  if (sendMask(mask)) {
    lastMask = mask
    lastSentAt = now
  }
}

/** Once a second: the game's telemetry stopped, let the port go after RELEASE_MS. */
export function tickWheelLeds() {
  if (mozaPortHeld(OWNER) && Date.now() - lastLiveAt > RELEASE_MS) stop()
}

export function disposeWheelLeds() {
  stop()
}
