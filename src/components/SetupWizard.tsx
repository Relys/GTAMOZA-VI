import { useCallback, useEffect, useMemo, useState } from 'react'
import { CheckCircle2, ChevronRight, Cog, Download, FolderOpen, Gauge, PackageCheck, Sparkles } from 'lucide-react'
import { Button } from './Button'
import { Select } from './Select'
import { StatusIndicator } from './StatusIndicator'
import { HardwarePanel } from './HardwarePanel'
import { useI18n } from '../i18n/useI18n'
import type { MessageKey } from '../i18n/messages'
import { useAppStore } from '../stores/AppStore'
import { APP_CONFIG } from '../config'
import type { SetupProfile, SetupStatus } from '../../shared/types'

type Tone = 'online' | 'offline' | 'warning'
type CheckRow = { id: string; label: string; detail?: string; ok: boolean; tone: Tone }
type StepId = 'welcome' | 'deps' | 'install' | 'hardware' | 'profile' | 'done'

const STEPS: { id: StepId; icon: typeof Sparkles; title: MessageKey; body: MessageKey }[] = [
  { id: 'welcome', icon: Sparkles, title: 'setup.welcome.title', body: 'setup.welcome.body' },
  { id: 'deps', icon: FolderOpen, title: 'setup.deps.title', body: 'setup.deps.body' },
  { id: 'install', icon: PackageCheck, title: 'setup.install.title', body: 'setup.install.body' },
  { id: 'hardware', icon: Gauge, title: 'setup.hw.title', body: 'setup.hw.body' },
  { id: 'profile', icon: Cog, title: 'setup.profile.title', body: 'setup.profile.body' },
  { id: 'done', icon: CheckCircle2, title: 'setup.done.title', body: 'setup.done.body' },
]

function CheckList({ rows }: { rows: CheckRow[] }) {
  if (!rows.length) return null
  return (
    <ul className="onboard-checks">
      {rows.map((row) => (
        <li key={row.id} className={`onboard-check ${row.ok ? 'is-ok' : 'is-wait'}`}>
          <StatusIndicator status={row.tone} />
          <div className="onboard-check-text">
            <span className="onboard-check-label">{row.label}</span>
            {row.detail ? <span className="onboard-check-detail">{row.detail}</span> : null}
          </div>
        </li>
      ))}
    </ul>
  )
}

type Props = { open: boolean; onFinish: () => void }

/** First-run setup for GTA VI (electron/setup.ts does the work). Docked at the side so the app stays usable. */
export function SetupWizard({ open, onFinish }: Props) {
  const { t } = useI18n()
  const { device, gta, settings } = useAppStore()
  const [index, setIndex] = useState(0)
  const [collapsed, setCollapsed] = useState(false)
  const [status, setStatus] = useState<SetupStatus | null>(null)
  const [busy, setBusy] = useState(false)
  const [note, setNote] = useState<{ ok: boolean; text: string } | null>(null)
  const [profile, setProfile] = useState<SetupProfile>({ gearbox: 'auto', camera: 3 })

  const step = STEPS[index]!
  const Icon = step.icon
  const isLast = index === STEPS.length - 1

  const refresh = useCallback(async () => {
    const s = await window.gtamoza?.setupGetStatus()
    if (s) setStatus(s)
  }, [])

  useEffect(() => {
    if (!open) return
    void refresh()
    const timer = window.setInterval(() => void refresh(), 2000)
    return () => window.clearInterval(timer)
  }, [open, refresh])

  useEffect(() => setNote(null), [index])

  // A fitted H-shifter suggests the H-pattern start (only while the user has not picked one).
  const [gearPicked, setGearPicked] = useState(false)
  useEffect(() => {
    if (gearPicked) return
    const hw = settings.hardware
    const shifter = hw.shifter === 'yes' || (hw.shifter === 'auto' && hw.seenShifter)
    setProfile((p) => ({ ...p, gearbox: shifter ? 'hpattern' : 'auto' }))
  }, [settings.hardware, gearPicked])

  const rows = useMemo((): CheckRow[] => {
    const s = status
    const row = (id: string, label: MessageKey, ok: boolean, okText: string, waitText: MessageKey, warn = false): CheckRow => ({
      id,
      label: t(label),
      ok,
      tone: ok ? 'online' : warn ? 'warning' : 'offline',
      detail: ok ? okText : t(waitText),
    })
    switch (step.id) {
      case 'deps':
        return [
          row('mods', 'setup.check.modsDir', Boolean(s?.modsDirExists), s?.modsDir ?? '', 'setup.check.modsDirMissing'),
          row('vh', 'setup.check.viceHook', Boolean(s?.viceHook), t('setup.ok'), 'setup.check.viceHookMissing'),
          row('base', 'setup.check.base', device.connected, device.name || t('setup.ok'), 'setup.check.baseMissing'),
          row('ffb', 'setup.check.ffb', Boolean(s?.ffbHelper), t('setup.ok'), 'setup.check.ffbMissing', true),
        ]
      case 'install': {
        const mozavi: CheckRow = {
          id: 'asi',
          label: t('setup.check.mozavi'),
          ok: Boolean(s?.mozaviCurrent),
          tone: s?.mozaviCurrent ? 'online' : s?.mozaviInstalled ? 'warning' : 'offline',
          detail: !s?.mozaviBundled
            ? t('setup.check.mozaviNotBundled')
            : s.mozaviCurrent
              ? t('setup.check.mozaviCurrent')
              : s.mozaviInstalled
                ? t('setup.check.mozaviOld')
                : t('setup.check.mozaviMissing'),
        }
        return [
          mozavi,
          {
            id: 'ini',
            label: t('setup.check.ini'),
            ok: true,
            tone: 'online',
            detail: s?.iniExists ? t('setup.check.iniFound') : t('setup.check.iniNew'),
          },
          {
            id: 'stray',
            label: t('setup.check.stray'),
            ok: !s?.strayPlugins.length,
            tone: s?.strayPlugins.length ? 'warning' : 'online',
            detail: s?.strayPlugins.length ? s.strayPlugins.join(', ') : t('setup.check.strayNone'),
          },
        ]
      }
      case 'done':
        return [
          row('vh', 'setup.check.viceHook', Boolean(s?.viceHook), t('setup.ok'), 'setup.check.viceHookMissing'),
          row('asi', 'setup.check.mozavi', Boolean(s?.mozaviCurrent), t('setup.check.mozaviCurrent'), 'setup.check.mozaviMissing'),
          row('base', 'setup.check.base', device.connected, device.name || t('setup.ok'), 'setup.check.baseMissing'),
          row('link', 'setup.check.link', gta.connected, t('dashboard.storyMode'), 'setup.check.linkWait', true),
        ]
      default:
        return []
    }
  }, [step.id, status, device.connected, device.name, gta.connected, t])

  const stepOk =
    step.id === 'deps'
      ? Boolean(status?.modsDirExists && status.viceHook && device.connected)
      : step.id === 'install'
        ? Boolean(status?.mozaviCurrent)
        : true

  const run = async (fn: () => Promise<void>) => {
    setBusy(true)
    try {
      await fn()
    } finally {
      setBusy(false)
    }
  }

  const install = () =>
    run(async () => {
      const r = await window.gtamoza?.setupInstallMozaVI()
      if (!r) return
      setStatus(r.status)
      setNote({ ok: r.ok, text: r.ok ? t('setup.installed') : r.error ?? '' })
    })

  const saveProfile = () =>
    run(async () => {
      const r = await window.gtamoza?.setupApplyProfile(profile)
      if (!r) return
      setNote({ ok: r.ok, text: r.ok ? t('setup.saved') : r.error ?? '' })
      void refresh()
    })

  if (!open) return null

  if (collapsed) {
    return (
      <button type="button" className="onboard-chip" onClick={() => setCollapsed(false)}>
        <span className={`onboard-chip-dot ${stepOk ? 'is-ok' : 'is-wait'}`} />
        <span className="onboard-chip-text">
          <strong>{t('setup.title')}</strong>
          <span>
            {t('setup.step', { current: index + 1, total: STEPS.length })} · {stepOk ? t('setup.ok') : t('setup.waiting')}
          </span>
        </span>
        <ChevronRight size={16} />
      </button>
    )
  }

  return (
    <aside className="onboard-dock setup-dock" role="dialog" aria-modal="false" aria-label={t('setup.title')}>
      <div className="onboard-dock-head">
        <div>
          <p className="onboard-kicker">{t('setup.step', { current: index + 1, total: STEPS.length })}</p>
          <h2 className="onboard-title">{t(step.title)}</h2>
        </div>
        <Button variant="ghost" onClick={() => setCollapsed(true)}>
          {t('setup.minimize')}
        </Button>
      </div>

      <div className="onboard-progress" aria-hidden>
        <div className="onboard-progress-bar" style={{ width: `${((index + 1) / STEPS.length) * 100}%` }} />
      </div>

      <div className="onboard-dock-body">
        <div className="onboard-icon" aria-hidden>
          <Icon size={26} strokeWidth={1.75} />
        </div>
        <p className="onboard-body">{t(step.body)}</p>

        <CheckList rows={rows} />

        {step.id === 'deps' ? (
          <div className="setup-actions-row">
            <Button size="sm" disabled={busy} onClick={() => run(async () => setStatus((await window.gtamoza?.setupPickModsDir()) ?? status))}>
              <FolderOpen size={14} /> {t('setup.chooseFolder')}
            </Button>
            {status && !status.modsDirIsDefault ? (
              <Button size="sm" variant="ghost" disabled={busy} onClick={() => run(async () => setStatus((await window.gtamoza?.setupResetModsDir()) ?? status))}>
                {t('setup.defaultFolder')}
              </Button>
            ) : null}
            {status && !status.viceHook ? (
              <Button size="sm" variant="ghost" onClick={() => void window.gtamoza?.openExternal(APP_CONFIG.viceHookUrl)}>
                <Download size={14} /> {t('setup.getViceHook')}
              </Button>
            ) : null}
          </div>
        ) : null}

        {step.id === 'install' ? (
          <div className="setup-actions-row">
            <Button variant="primary" size="sm" disabled={busy || !status?.mozaviBundled || status.mozaviCurrent} onClick={() => void install()}>
              <PackageCheck size={14} /> {status?.mozaviInstalled ? t('setup.updateBtn') : t('setup.installBtn')}
            </Button>
          </div>
        ) : null}

        {step.id === 'hardware' ? <HardwarePanel /> : null}

        {step.id === 'profile' ? (
          <div className="setup-profile">
            <Select
              label={t('setup.profile.gearbox')}
              value={profile.gearbox}
              options={(['auto', 'manual', 'hpattern', 'game'] as const).map((g) => ({ value: g, label: t(`setup.gear.${g}` as MessageKey) }))}
              onChange={(v) => {
                setGearPicked(true)
                setProfile((p) => ({ ...p, gearbox: v as SetupProfile['gearbox'] }))
              }}
            />
            <Select
              label={t('setup.profile.camera')}
              value={String(profile.camera)}
              options={[0, 1, 2, 3].map((c) => ({ value: String(c), label: t(`setup.cam.${c}` as MessageKey) }))}
              onChange={(v) => setProfile((p) => ({ ...p, camera: Number(v) }))}
            />
            <div className="setup-actions-row">
              <Button variant="primary" size="sm" disabled={busy || !status?.modsDirExists} onClick={() => void saveProfile()}>
                {t('setup.saveProfile')}
              </Button>
            </div>
          </div>
        ) : null}

        {note ? <p className={`onboard-verdict ${note.ok ? 'is-ok' : 'is-wait'}`}>{note.text}</p> : null}
      </div>

      <div className="onboard-actions">
        {index > 0 ? (
          <Button variant="ghost" onClick={() => setIndex((i) => i - 1)}>
            {t('setup.back')}
          </Button>
        ) : (
          <Button variant="ghost" onClick={onFinish}>
            {t('setup.skip')}
          </Button>
        )}
        <div className="onboard-actions-right">
          {step.id === 'deps' || step.id === 'install' || step.id === 'done' ? (
            <Button variant="ghost" onClick={() => void refresh()}>
              {t('setup.recheck')}
            </Button>
          ) : null}
          <Button variant="primary" onClick={() => (isLast ? onFinish() : setIndex((i) => i + 1))}>
            {isLast ? t('setup.finish') : stepOk ? t('setup.next') : t('setup.nextAnyway')}
          </Button>
        </div>
      </div>
    </aside>
  )
}
