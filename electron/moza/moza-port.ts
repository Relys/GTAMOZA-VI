/**
 * MozaVI port (local change, 2026-12-17): one shared hold on the MOZA base's serial port (boxflat's protocol) for the
 * wheel's RPM LEDs (wheel-leds.ts) and the Wheelbase card (wheelbase.ts). Windows gives a COM port to one program, so
 * this only opens while Pit House is closed. Users acquire and release it; it closes when none holds it.
 */
import { findMozaPort, loadSerial } from './serial-pedals'

export const MOZA_START = 0x7e
const MAGIC = 13

export type MozaFrame = { group: number; device: number; payload: Buffer }

type Port = {
  isOpen: boolean
  open: (cb: (err: Error | null) => void) => void
  close: (cb?: (err: Error | null) => void) => void
  write: (data: Buffer) => void
  on: (event: 'data' | 'error' | 'close', cb: (data?: Buffer) => void) => void
}

let port: Port | null = null
let opening: Promise<boolean> | null = null
let nextTryAt = 0
let lastError: string | null = null
const owners = new Set<string>()
const listeners = new Set<(f: MozaFrame) => void>()
let rx = Buffer.alloc(0)

/** A frame: start, length (command id + payload bytes), group, device, id, payload, checksum (sum + 13). */
export function mozaFrame(group: number, device: number, id: number[], payload: number[]): Buffer {
  const body = [MOZA_START, id.length + payload.length, group, device, ...id, ...payload]
  const sum = body.reduce((a, b) => a + b, MAGIC) & 0xff
  return Buffer.from([...body, sum])
}

/** Replies come with the group's top bit set and the device id's nibbles swapped (boxflat). */
export function nibbleSwap(b: number): number {
  return ((b & 0x0f) << 4) | ((b & 0xf0) >> 4)
}

function parse() {
  let i = 0
  while (i + 5 <= rx.length) {
    if (rx[i] !== MOZA_START) {
      i++
      continue
    }
    const len = rx[i + 1]!
    if (len < 1 || len > 64) {
      i++
      continue
    }
    const wire = len + 5
    if (i + wire > rx.length) break
    const f: MozaFrame = {
      group: rx[i + 2]!,
      device: rx[i + 3]!,
      payload: Buffer.from(rx.subarray(i + 4, i + 4 + len)),
    }
    for (const cb of listeners) cb(f)
    i += wire
  }
  rx = Buffer.from(rx.subarray(i))
}

function closeNow() {
  const p = port
  port = null
  rx = Buffer.alloc(0)
  if (!p) return
  try {
    if (p.isOpen) p.close()
  } catch {
    // ignore
  }
  console.log('[moza-port] COM port let go')
}

async function openNow(force: boolean): Promise<boolean> {
  if (port?.isOpen) return true
  if (!force && Date.now() < nextTryAt) return false
  nextTryAt = Date.now() + 5000
  const SP = loadSerial()
  const path = SP ? await findMozaPort() : null
  if (!SP || !path) {
    lastError = 'MOZA COM port not found'
    return false
  }
  const next = new SP({ path, baudRate: 115200, autoOpen: false, lock: false }) as unknown as Port
  return await new Promise<boolean>((resolve) => {
    next.open((err) => {
      if (err) {
        lastError = /access|denied|busy/i.test(err.message) ? 'busy' : err.message
        resolve(false)
        return
      }
      port = next
      lastError = null
      next.on('data', (chunk) => {
        if (!Buffer.isBuffer(chunk)) return
        rx = Buffer.concat([rx, chunk])
        if (rx.length > 8192) rx = rx.subarray(rx.length - 4096)
        parse()
      })
      next.on('error', () => closeNow())
      next.on('close', () => {
        port = null
      })
      console.log('[moza-port] COM port open', path)
      resolve(true)
    })
  })
}

/** Holds the port for owner; false if it cannot be opened (Pit House holds it: lastError "busy"). force: no backoff. */
export async function acquireMozaPort(owner: string, force = false): Promise<boolean> {
  if (!opening) opening = openNow(force).finally(() => (opening = null))
  const ok = port?.isOpen ? true : await opening
  if (ok) owners.add(owner)
  return ok
}

export function releaseMozaPort(owner: string) {
  owners.delete(owner)
  if (owners.size === 0) closeNow()
}

export function mozaPortHeld(owner: string): boolean {
  return owners.has(owner) && !!port?.isOpen
}

export function writeMoza(buf: Buffer): boolean {
  if (!port?.isOpen) return false
  try {
    port.write(buf)
    return true
  } catch {
    closeNow()
    return false
  }
}

export function onMozaFrame(cb: (f: MozaFrame) => void): () => void {
  listeners.add(cb)
  return () => listeners.delete(cb)
}

export function mozaPortError(): string | null {
  return lastError
}
