/**
 * MozaVI port (local change, 2026-12-17): the Wheelbase card. The R5 base's own settings (what Pit House's wheelbase
 * page sets), read and written over the base's serial port (electron/moza/wheelbase.ts), so Pit House need not run.
 * Only while Pit House is closed (it holds the port). Rotation is shown, not written: it must match the profile's
 * wheel angle, which the steering mapping uses.
 */
import { useState } from 'react'
import { Button } from './Button'
import { Card } from './Card'
import { Slider } from './Slider'
import { useI18n } from '../i18n/useI18n'
import type { WheelbaseValues } from '../../shared/types'

type Key = Exclude<keyof WheelbaseValues, 'rotation'>
const ROWS: { key: Key; min: number; max: number; step: number; unit: string; label: string; desc: string }[] = [
  { key: 'ffbStrength', min: 0, max: 100, step: 1, unit: '%', label: 'Game FFB strength', desc: 'Scales the force the app sends.' },
  { key: 'torque', min: 50, max: 100, step: 5, unit: '%', label: 'Torque output', desc: "The base's maximum torque." },
  { key: 'damper', min: 0, max: 100, step: 1, unit: '%', label: 'Natural damping', desc: 'Always on, run by the base with no delay. 10-20% steadies the wheel.' },
  { key: 'friction', min: 0, max: 100, step: 1, unit: '%', label: 'Natural friction', desc: 'Always on. A little takes the edge off; the app adds its own.' },
  { key: 'inertia', min: 100, max: 500, step: 10, unit: '', label: 'Natural inertia', desc: "Rim weight feel (Pit House's 100-500 scale)." },
  { key: 'maxWheelSpeed', min: 0, max: 200, step: 5, unit: '%', label: 'Maximum wheel speed', desc: 'How fast the base lets the rim spin. Low values feel heavy when you turn quickly; 100% is the default.' },
  { key: 'spring', min: 0, max: 100, step: 1, unit: '%', label: 'Spring', desc: 'Pulls to centre always; fights the tyre forces. Keep at 0.' },
]

export function WheelbasePanel() {
  const { t } = useI18n()
  const [base, setBase] = useState<Partial<WheelbaseValues> | null>(null)
  const [edit, setEdit] = useState<Partial<WheelbaseValues>>({})
  const [msg, setMsg] = useState<string>(t('wheelbase.idle'))
  const [busy, setBusy] = useState(false)

  const run = async (write: boolean) => {
    const api = window.gtamoza
    if (!api?.mozaReadWheelbase) return
    setBusy(true)
    setMsg(write ? t('wheelbase.writing') : t('wheelbase.reading'))
    const changed = Object.fromEntries(
      Object.entries(edit).filter(([k, v]) => base?.[k as keyof WheelbaseValues] !== v),
    ) as Partial<WheelbaseValues>
    const r = write ? await api.mozaWriteWheelbase(changed) : await api.mozaReadWheelbase()
    setBusy(false)
    if (!r.ok) {
      setMsg(r.busy ? t('wheelbase.busy') : `${t('wheelbase.failed')} ${r.error ?? ''}`)
      return
    }
    setBase(r.values)
    setEdit({})
    setMsg(write ? t('wheelbase.written') : t('wheelbase.read'))
  }

  const value = (k: Key) => edit[k] ?? base?.[k]
  const dirty = Object.entries(edit).some(([k, v]) => base?.[k as keyof WheelbaseValues] !== v)

  return (
    <Card
      title={t('wheelbase.title')}
      subtitle={t('wheelbase.subtitle')}
      actions={
        <div style={{ display: 'flex', gap: 8 }}>
          <Button variant="secondary" disabled={busy} onClick={() => void run(false)}>
            {t('wheelbase.readBtn')}
          </Button>
          <Button variant="primary" disabled={busy || !dirty} onClick={() => void run(true)}>
            {t('wheelbase.applyBtn')}
          </Button>
        </div>
      }
    >
      <div className="stack" style={{ padding: '4px 16px 12px', gap: 12 }}>
        <p className="hardware-hint">{msg}</p>
        {base ? (
          <>
            <p className="hardware-hint">
              {t('wheelbase.rotation')} {base.rotation ?? '?'}°
            </p>
            {ROWS.map((r) =>
              value(r.key) == null ? null : (
                <Slider
                  key={r.key}
                  label={r.label}
                  description={r.desc}
                  value={value(r.key)!}
                  min={r.min}
                  max={r.max}
                  step={r.step}
                  unit={r.unit}
                  disabled={busy}
                  onChange={(v) => setEdit((e) => ({ ...e, [r.key]: v }))}
                />
              ),
            )}
          </>
        ) : null}
      </div>
    </Card>
  )
}
