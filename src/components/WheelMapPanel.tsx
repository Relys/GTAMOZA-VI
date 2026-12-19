/**
 * MozaVI port (local change, 2026-12-17): the Wheel buttons card. The MOZA ES diagram (the user's own image, with its
 * button numbers and leader lines) with what each button does, from MozaVI.ini [buttons] (read by the main process,
 * moza:getWheelButtons). Re-read when the window gets focus, so ini edits show up. Labels are English only.
 */
import { useEffect, useState } from 'react'
import { Card } from './Card'
import { useI18n } from '../i18n/useI18n'
import wheelImage from '../assets/es-wheel.webp'

type Buttons = Record<string, string>

// Where each button's label goes (the diagram's 2964x1590 frame; the image sits at x 560). end: right-aligned.
const SLOTS: Record<number, { x: number; y: number; end?: boolean; prefix?: string; small?: boolean }> = {
  21: { x: 690, y: 125, end: true },
  20: { x: 690, y: 248, end: true },
  19: { x: 690, y: 372, end: true },
  13: { x: 690, y: 496, end: true },
  22: { x: 690, y: 940, end: true },
  23: { x: 690, y: 1063, end: true },
  24: { x: 690, y: 1188, end: true },
  25: { x: 690, y: 1311, end: true },
  34: { x: 2272, y: 125 },
  33: { x: 2272, y: 248 },
  32: { x: 2272, y: 372 },
  14: { x: 2272, y: 496 },
  4: { x: 2272, y: 610, prefix: 'Y' },
  2: { x: 2372, y: 709, prefix: 'B' },
  3: { x: 2400, y: 758, prefix: 'X', small: true },
  1: { x: 2272, y: 806, prefix: 'A' },
  35: { x: 2272, y: 940 },
  36: { x: 2272, y: 1063 },
  37: { x: 2272, y: 1188 },
  38: { x: 2272, y: 1311 },
}

// MozaVI.ini [buttons] keys: the main function, or a second one in brackets (menu: / phone:).
const MAIN: [string, string][] = [
  ['Toggle', 'MozaVI on/off'],
  ['Menu', 'Open menu'],
  ['PhoneOpen', 'Phone'],
  ['Engine', 'Engine on/off'],
  ['ShiftMode', 'Shift mode: manual / auto'],
  ['Cruise', 'Cruise on/off'],
  ['CruiseUp', 'Cruise +'],
  ['CruiseDown', 'Cruise −'],
  ['Handbrake', 'Handbrake (hold)'],
  ['Horn', 'Horn'],
  ['LookBack', 'Look back'],
  ['LookLeft', 'Look left'],
  ['LookRight', 'Look right'],
  ['Camera', 'Camera'],
  ['Lights', 'Lights'],
  ['HighBeam', 'High beam'],
  ['Wipers', 'Wipers'],
  ['WiperSpeed', 'Wiper speed'],
  ['RadioNext', 'Radio next'],
  ['RadioPrev', 'Radio previous'],
  ['PadA', 'Xbox A'],
  ['PadB', 'Xbox B'],
  ['PadX', 'Xbox X (fight back)'],
  ['PadY', 'Xbox Y (exit car)'],
  ['PadLB', 'Xbox LB (gun / weapon wheel)'],
  ['PadRB', 'Xbox RB'],
  ['DriveByAim', 'auto: aim'],
  ['DriveByFire', 'auto: fire'],
  ['PhoneSelect', 'Phone select'],
  ['PhoneBack', 'Phone back'],
]
const SECOND: [string, string][] = [
  ['MenuSelect', 'menu: select'],
  ['MenuBack', 'menu: back'],
]
// The paddles are the app's gear paddles, not MozaVI.ini buttons.
const FIXED: Record<number, string> = { 13: 'Shift down', 14: 'Shift up' }

function labels(b: Buttons): Record<number, string> {
  const main: Record<number, string[]> = {}
  const second: Record<number, string[]> = {}
  const put = (to: Record<number, string[]>, n: number, text: string) => {
    if (n > 0 && SLOTS[n]) (to[n] ??= []).push(text)
  }
  for (const [n, text] of Object.entries(FIXED)) put(main, Number(n), text)
  for (const [key, text] of MAIN) put(main, Number(b[key] ?? 0), text)
  for (const [key, text] of SECOND) put(second, Number(b[key] ?? 0), text)
  const out: Record<number, string> = {}
  for (const n of Object.keys(SLOTS).map(Number)) {
    let m = main[n] ?? []
    // Phone select / back only when the button has nothing else (they are phone-only otherwise).
    if (m.length > 1) m = m.filter((t) => t !== 'Phone select' && t !== 'Phone back')
    const s = second[n] ?? []
    let text = m.join(' / ')
    if (s.length) text = text ? `${text} (${s.join(', ')})` : s.map((t) => t.replace(/^menu: /, 'Menu ')).join(', ')
    if (!text) text = '(free)'
    out[n] = SLOTS[n].prefix ? `${SLOTS[n].prefix}: ${text}` : text
  }
  return out
}

export function WheelMapPanel() {
  const { t } = useI18n()
  const [buttons, setButtons] = useState<Buttons | null | undefined>(undefined)

  useEffect(() => {
    const api = window.gtamoza
    if (!api?.mozaGetWheelButtons) return
    const load = () => void api.mozaGetWheelButtons().then(setButtons)
    load()
    window.addEventListener('focus', load)
    return () => window.removeEventListener('focus', load)
  }, [])

  if (buttons === undefined) return null
  if (buttons === null)
    return (
      <Card title={t('wheelmap.title')} subtitle={t('wheelmap.subtitle')}>
        <p className="hardware-hint">{t('wheelmap.missing')}</p>
      </Card>
    )

  const text = labels(buttons)
  const dpadStick = Number(buttons.DpadStick ?? 0) > 0
  const font = { fontFamily: 'Segoe UI, Arial, sans-serif', fill: '#1f2a44' }
  return (
    <Card title={t('wheelmap.title')} subtitle={t('wheelmap.subtitle')}>
      <div style={{ padding: '4px 16px 12px' }}>
        <svg
          viewBox="0 0 2964 1590"
          style={{ width: '100%', height: 'auto', display: 'block', background: '#fff', borderRadius: 8 }}
          role="img"
          aria-label={t('wheelmap.title')}
        >
          <image href={wheelImage} x={560} y={0} width={1844} height={1440} />
          {Object.entries(SLOTS).map(([n, s]) => (
            <text
              key={n}
              x={s.x}
              y={s.y}
              textAnchor={s.end ? 'end' : 'start'}
              dominantBaseline="central"
              fontSize={s.small ? 34 : 42}
              {...font}
            >
              {text[Number(n)]}
            </text>
          ))}
          <text x={595} y={709} textAnchor="end" dominantBaseline="central" fontSize={42} {...font}>
            {dpadStick ? 'Look around' : 'Phone / menu'}
          </text>
          <text x={1482} y={1490} textAnchor="middle" fontSize={36} fontFamily="Segoe UI, Arial, sans-serif" fill="#5b6478">
            Phone open: d-pad moves, A selects, B backs out. HGP shifter: gears 114–120, R 113.
          </text>
          <text x={1482} y={1545} textAnchor="middle" fontSize={36} fontFamily="Segoe UI, Arial, sans-serif" fill="#5b6478">
            {dpadStick
              ? 'D-pad looks around in the car (phone controls while the phone is out, menu controls in the menu).'
              : 'D-pad: phone and MozaVI menu.'}
          </text>
        </svg>
      </div>
    </Card>
  )
}
