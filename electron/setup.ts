/**
 * First-run setup for GTA VI: checks what MozaVI needs (larp / VODKA's mods folder, ViceHook, the FFB helper),
 * installs the bundled MozaVI.asi (and a starting MozaVI.ini) into the mods folder, and writes the starting profile
 * the setup wizard picks into MozaVI.ini.
 *
 * The mods folder is where larp-based loaders (larp, VODKA, ...) look for ViceHook.dll and .asi plugins:
 * LARP_MODS_DIR if set, else %LOCALAPPDATA%\larp\mods. The wizard can point it elsewhere (setup.modsDir).
 */
import { app, dialog, BrowserWindow } from 'electron'
import crypto from 'node:crypto'
import fs from 'node:fs'
import path from 'node:path'
import type { SetupProfile, SetupStatus } from '../shared/types'

let modsDirOverride = ''

export function setModsDirOverride(dir: string): void {
  modsDirOverride = dir.trim()
}

export function defaultModsDir(): string {
  const env = process.env.LARP_MODS_DIR?.trim()
  if (env) return env
  const local = process.env.LOCALAPPDATA || path.join(app.getPath('home'), 'AppData', 'Local')
  return path.join(local, 'larp', 'mods')
}

export function modsDir(): string {
  return modsDirOverride || defaultModsDir()
}

/** The MozaVI.asi and default ini shipped with the app (packaged: resources/mozavi; from source: mozavi/build). */
function bundledDir(): string | null {
  const candidates = [
    path.join(process.resourcesPath ?? '', 'mozavi'),
    path.join(app.getAppPath(), 'mozavi', 'dist'),
    path.join(process.cwd(), 'mozavi', 'dist'),
  ]
  for (const dir of candidates) {
    if (fs.existsSync(path.join(dir, 'MozaVI.asi'))) return dir
  }
  return null
}

function ffbHelperFound(): boolean {
  return [
    path.join(process.resourcesPath ?? '', 'ffb-host', 'gtamoza-ffb.exe'),
    path.join(app.getAppPath(), 'tools', 'ffb-host', 'dist', 'gtamoza-ffb.exe'),
    path.join(process.cwd(), 'tools', 'ffb-host', 'dist', 'gtamoza-ffb.exe'),
  ].some((p) => fs.existsSync(p))
}

function sha256(file: string): string | null {
  try {
    return crypto.createHash('sha256').update(fs.readFileSync(file)).digest('hex')
  } catch {
    return null
  }
}

/** .asi files in the mods folder that look like old copies: ViceHook loads every .asi there, so a backup loads too. */
function strayPlugins(dir: string): string[] {
  try {
    return fs
      .readdirSync(dir)
      .filter((f) => /\.asi$/i.test(f) && f.toLowerCase() !== 'mozavi.asi' && /mozavi|before|backup|bak|old|copy/i.test(f))
  } catch {
    return []
  }
}

export function getSetupStatus(): SetupStatus {
  const dir = modsDir()
  const bundle = bundledDir()
  const installed = path.join(dir, 'MozaVI.asi')
  const installedHash = fs.existsSync(installed) ? sha256(installed) : null
  const bundledHash = bundle ? sha256(path.join(bundle, 'MozaVI.asi')) : null
  return {
    modsDir: dir,
    modsDirIsDefault: !modsDirOverride,
    modsDirExists: fs.existsSync(dir),
    viceHook: fs.existsSync(path.join(dir, 'ViceHook.dll')),
    mozaviInstalled: installedHash !== null,
    mozaviCurrent: installedHash !== null && installedHash === bundledHash,
    mozaviBundled: bundledHash !== null,
    iniExists: fs.existsSync(path.join(dir, 'MozaVI.ini')),
    ffbHelper: ffbHelperFound(),
    strayPlugins: strayPlugins(dir),
  }
}

function stamp(): string {
  const d = new Date()
  const p = (n: number) => String(n).padStart(2, '0')
  return `${d.getFullYear()}${p(d.getMonth() + 1)}${p(d.getDate())}-${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}`
}

/**
 * Copies the bundled MozaVI.asi into the mods folder (the old one, and any stray .asi copies, go to the mods-backup
 * folder beside it) and a starting MozaVI.ini if there is none. An existing ini is kept.
 */
export function installMozaVI(): { ok: boolean; error?: string; status: SetupStatus } {
  const bundle = bundledDir()
  const dir = modsDir()
  try {
    if (!bundle) throw new Error('MozaVI.asi is not bundled with this build (build it: npm run build:mozavi)')
    fs.mkdirSync(dir, { recursive: true })
    const backup = path.join(path.dirname(dir), 'mods-backup')
    const target = path.join(dir, 'MozaVI.asi')
    const moveToBackup = (file: string, name: string) => {
      fs.mkdirSync(backup, { recursive: true })
      fs.renameSync(file, path.join(backup, name))
    }
    if (fs.existsSync(target) && sha256(target) !== sha256(path.join(bundle, 'MozaVI.asi'))) {
      moveToBackup(target, `MozaVI.before-${stamp()}.asi`)
    }
    for (const f of strayPlugins(dir)) moveToBackup(path.join(dir, f), f)
    fs.copyFileSync(path.join(bundle, 'MozaVI.asi'), target)
    const ini = path.join(dir, 'MozaVI.ini')
    const defIni = path.join(bundle, 'MozaVI.default.ini')
    if (!fs.existsSync(ini) && fs.existsSync(defIni)) fs.copyFileSync(defIni, ini)
    return { ok: true, status: getSetupStatus() }
  } catch (e) {
    return { ok: false, error: e instanceof Error ? e.message : String(e), status: getSetupStatus() }
  }
}

/** Sets key=value in [section] of an ini's text, keeping comments and every other line. */
export function setIniValue(text: string, section: string, key: string, value: string): string {
  const eol = text.includes('\r\n') ? '\r\n' : '\n'
  const lines = text.length ? text.split(/\r?\n/) : []
  const secRe = /^\s*\[([^\]]+)\]\s*$/
  let inSec = false
  let secEnd = -1
  for (let i = 0; i < lines.length; i++) {
    const m = secRe.exec(lines[i]!)
    if (m) {
      if (inSec) break
      inSec = m[1]!.trim().toLowerCase() === section.toLowerCase()
      if (inSec) secEnd = i + 1
      continue
    }
    if (!inSec) continue
    const kv = /^\s*([^=;#]+?)\s*=/.exec(lines[i]!)
    if (kv && kv[1]!.toLowerCase() === key.toLowerCase()) {
      lines[i] = `${key}=${value}`
      return lines.join(eol)
    }
    if (lines[i]!.trim()) secEnd = i + 1
  }
  if (secEnd < 0) {
    if (lines.length && lines[lines.length - 1]!.trim()) lines.push('')
    lines.push(`[${section}]`, `${key}=${value}`)
  } else {
    lines.splice(secEnd, 0, `${key}=${value}`)
  }
  return lines.join(eol)
}

/** Writes the wizard's starting profile into MozaVI.ini (made from the default if it is missing). */
export function applySetupProfile(p: SetupProfile): { ok: boolean; error?: string } {
  try {
    const dir = modsDir()
    const ini = path.join(dir, 'MozaVI.ini')
    let text = ''
    if (fs.existsSync(ini)) text = fs.readFileSync(ini, 'utf8')
    else {
      const bundle = bundledDir()
      const defIni = bundle ? path.join(bundle, 'MozaVI.default.ini') : ''
      if (defIni && fs.existsSync(defIni)) text = fs.readFileSync(defIni, 'utf8')
      fs.mkdirSync(dir, { recursive: true })
    }
    const startMode = p.gearbox === 'auto' ? 'auto' : p.gearbox === 'game' ? 'game' : 'manual'
    text = setIniValue(text, 'gearbox', 'StartMode', startMode)
    if (p.gearbox === 'auto') text = setIniValue(text, 'gearbox', 'IktAutomatic', '1')
    text = setIniValue(text, 'gearbox', 'HPattern', p.gearbox === 'hpattern' ? '1' : '0')
    text = setIniValue(text, 'hardware', 'FromApp', '1')
    text = setIniValue(text, 'camera', 'CameraMode', String(Math.max(0, Math.min(3, Math.round(p.camera)))))
    fs.writeFileSync(ini, text, 'utf8')
    return { ok: true }
  } catch (e) {
    return { ok: false, error: e instanceof Error ? e.message : String(e) }
  }
}

export async function pickModsDir(win: BrowserWindow | null): Promise<string | null> {
  const opts = { title: 'The mods folder (where ViceHook.dll goes)', defaultPath: modsDir(), properties: ['openDirectory', 'createDirectory'] as Array<'openDirectory' | 'createDirectory'> }
  const r = win ? await dialog.showOpenDialog(win, opts) : await dialog.showOpenDialog(opts)
  return r.canceled || !r.filePaths[0] ? null : r.filePaths[0]
}
