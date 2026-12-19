/**
 * MozaVI port (local change, 2026-12-17): the Hardware card. Which parts are fitted (a clutch pedal, an H-shifter, a
 * handbrake): seen in use, or set by hand. MozaVI ([hardware] FromApp) sets its clutch, H-pattern and handbrake
 * options from it. The detection itself runs in the main process (electron/moza/hardware.ts).
 */
import { useEffect, useState } from 'react'
import { Badge } from './Badge'
import { Button } from './Button'
import { Card } from './Card'
import { Select } from './Select'
import { useI18n } from '../i18n/useI18n'
import type { HardwareSettings, HardwareStatus, HwMode } from '../../shared/types'

type State = { settings: HardwareSettings; status: HardwareStatus }

function Meter({ value }: { value: number }) {
  const pct = Math.round(Math.max(0, Math.min(1, value)) * 100)
  return (
    <div style={{ height: 8, borderRadius: 4, background: 'var(--surface-active)', overflow: 'hidden' }}>
      <div style={{ width: `${pct}%`, height: '100%', background: 'var(--accent)' }} />
    </div>
  )
}

export function HardwarePanel() {
  const { t } = useI18n()
  const [state, setState] = useState<State | null>(null)

  useEffect(() => {
    const api = window.gtamoza
    if (!api?.mozaGetHardware) return
    void api.mozaGetHardware().then(setState)
    return api.onMozaHardware(setState)
  }, [])

  if (!state) return null
  const { settings: s, status: st } = state
  const modes = [
    { value: 'auto', label: t('hw.modeAuto') },
    { value: 'yes', label: t('hw.modeYes') },
    { value: 'no', label: t('hw.modeNo') },
  ]
  const set = (patch: Partial<HardwareSettings>) => {
    void window.gtamoza?.mozaSetHardware(patch).then(setState)
  }
  const fitted = (on: boolean) => <Badge tone={on ? 'success' : 'default'}>{on ? t('hw.on') : t('hw.off')}</Badge>
  const detecting = st.detectingMs > 0
  const hbSource =
    st.handbrake.source === 'axis'
      ? t('hw.hbAxis', { n: String(st.handbrake.index) })
      : st.handbrake.source === 'button'
        ? t('hw.hbButton', { n: String(st.handbrake.index) })
        : t('hw.hbNone')

  const row = (title: string, badge: React.ReactNode, mode: HwMode, onMode: (m: HwMode) => void, body: React.ReactNode) => (
    <div className="stack" style={{ gap: 6, paddingBottom: 10, borderBottom: '1px solid var(--border)' }}>
      <div style={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 12 }}>
        <strong>{title}</strong>
        {badge}
      </div>
      <Select label={t('hw.mode')} value={mode} options={modes} onChange={(v) => onMode(v as HwMode)} />
      {body}
    </div>
  )
  const hint = (text: string) => <span style={{ color: 'var(--text-secondary)', fontSize: 12 }}>{text}</span>

  return (
    <Card title={t('hw.title')} subtitle={t('hw.subtitle')}>
      <div className="stack" style={{ padding: '4px 16px 12px', gap: 12 }}>
        {row(
          t('hw.clutch'),
          fitted(st.clutch.on),
          s.clutch,
          (clutch) => set({ clutch }),
          <>
            {hint(st.clutch.seen ? t('hw.seen') : t('hw.clutchHint'))}
            <Meter value={st.clutch.value} />
          </>,
        )}
        {row(
          t('hw.shifter'),
          fitted(st.shifter.on),
          s.shifter,
          (shifter) => set({ shifter }),
          hint(
            (st.shifter.seen ? t('hw.seen') : t('hw.shifterHint')) +
              ' · ' +
              (st.shifter.gearHeld ? t('hw.inGear') : t('hw.neutral')),
          ),
        )}
        {row(
          t('hw.handbrake'),
          fitted(st.handbrake.on),
          s.handbrake,
          (handbrake) => set({ handbrake }),
          <>
            <div style={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 12 }}>
              {hint(
                detecting
                  ? t('hw.detecting', { s: String(Math.ceil(st.detectingMs / 1000)) })
                  : st.lastDetect === 'none'
                    ? t('hw.detectNone')
                    : `${hbSource}${st.handbrake.source === 'none' ? ' · ' + t('hw.hbHint') : ''}`,
              )}
              <Button size="sm" disabled={detecting} onClick={() => void window.gtamoza?.mozaDetectHandbrake()}>
                {t('hw.detect')}
              </Button>
            </div>
            <Meter value={st.handbrake.value} />
          </>,
        )}
        <div>
          <Button size="sm" variant="ghost" onClick={() => void window.gtamoza?.mozaForgetHardware().then(setState)}>
            {t('hw.forget')}
          </Button>
        </div>
      </div>
    </Card>
  )
}
