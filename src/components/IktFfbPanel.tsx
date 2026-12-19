/**
 * MozaVI port (local change): FFB model choice (today's bridge model or ikt's Manual Transmission model), ikt's
 * FFB settings with ikt's defaults, and ikt's live readout (its DEBUG "Ground FFB" values and FFB bar). Port plan
 * batch 3 item 1 (comparison plan 5.8-5.16, 5.20, 5.21, 5.29, 7.10). Settings live in AppSettings.iktFfb.
 */
import { useEffect, useRef, useState } from 'react'
import { Button } from './Button'
import { Card } from './Card'
import { Input } from './Input'
import { Select } from './Select'
import { Slider } from './Slider'
import { useI18n } from '../i18n/useI18n'
import type { MessageKey } from '../i18n/messages'
import { useAppStore } from '../stores/AppStore'
import {
  DEFAULT_IKT_FFB,
  DEFAULT_SAT_SOURCE,
  type IktFfbDebug,
  type IktFfbSettings,
  type IktSatSource,
} from '../../shared/types'

const SAVE_DELAY_MS = 350
const STALE_MS = 1500

const STATE_KEYS: Record<IktFfbDebug['state'], MessageKey> = {
  off: 'ikt.stateOff',
  wait: 'ikt.stateWait',
  idle: 'ikt.stateIdle',
  other: 'ikt.stateOther',
  domain: 'ikt.stateDomain',
  host: 'ikt.stateHost',
  play: 'ikt.statePlay',
}

const CORNERS = ['FL', 'FR', 'RL', 'RR']

function ForceBar({ value, max, signed }: { value: number; max: number; signed: boolean }) {
  const clipped = Math.abs(value) > max
  const v = Math.max(-max, Math.min(max, value))
  const pct = (Math.abs(v) / max) * (signed ? 50 : 100)
  const left = signed ? (v >= 0 ? 50 : 50 - pct) : 0
  return (
    <div
      style={{
        position: 'relative',
        height: 10,
        borderRadius: 5,
        background: 'var(--surface-active)',
        overflow: 'hidden',
      }}
    >
      {signed ? (
        <div style={{ position: 'absolute', left: '50%', top: 0, bottom: 0, width: 1, background: 'var(--border-strong)' }} />
      ) : null}
      <div
        style={{
          position: 'absolute',
          left: `${left}%`,
          width: `${pct}%`,
          top: 0,
          bottom: 0,
          background: clipped ? 'var(--error)' : 'var(--accent)',
        }}
      />
    </div>
  )
}

function Readout({ label, value, warn }: { label: string; value: string | number; warn?: boolean }) {
  return (
    <div style={{ display: 'flex', justifyContent: 'space-between', gap: 12, fontFamily: 'var(--font-mono)', fontSize: 12 }}>
      <span style={{ color: 'var(--text-secondary)' }}>{label}</span>
      <span style={{ color: warn ? 'var(--error)' : 'var(--text-primary)' }}>{value}</span>
    </div>
  )
}

export function IktFfbPanel() {
  const { settings, updateAppSettings, activeSettings } = useAppStore()
  const { t } = useI18n()
  const saved = settings.iktFfb ?? DEFAULT_IKT_FFB
  const [draft, setDraft] = useState<IktFfbSettings>(saved)
  const saveTimer = useRef<ReturnType<typeof setTimeout> | null>(null)
  const latest = useRef<IktFfbSettings>(saved)
  const [debug, setDebug] = useState<IktFfbDebug | null>(null)
  const [now, setNow] = useState(() => Date.now())
  const ffbOff = !activeSettings.ffb.enabled

  // Follow the stored settings when nothing is waiting to be saved (another window, a backup restore).
  // MozaVI port (local change): the store trims the LUT path, so a path that differs only by the spaces around it
  // keeps what is typed (a pause right after a space in "C:\My LUTs\..." must not drop the space mid-typing).
  useEffect(() => {
    if (saveTimer.current) return
    const typed = latest.current.lutFile
    const next = typed !== saved.lutFile && typed.trim() === saved.lutFile ? { ...saved, lutFile: typed } : saved
    latest.current = next
    setDraft(next)
  }, [saved])

  useEffect(() => {
    const api = window.gtamoza
    if (!api?.onGtaIktFfb) return
    void api.gtaGetIktFfb?.().then((d) => setDebug(d))
    const unsub = api.onGtaIktFfb((d) => setDebug(d))
    const timer = setInterval(() => setNow(Date.now()), 500)
    return () => {
      unsub()
      clearInterval(timer)
    }
  }, [])

  // Leaving the page with a change still waiting: save it now
  const updateRef = useRef(updateAppSettings)
  updateRef.current = updateAppSettings
  useEffect(
    () => () => {
      if (!saveTimer.current) return
      clearTimeout(saveTimer.current)
      saveTimer.current = null
      void updateRef.current({ iktFfb: latest.current })
    },
    [],
  )

  // Sliders fire on every step: keep the change local and save once the slider rests
  const change = (patch: Partial<IktFfbSettings>, immediate = false) => {
    latest.current = { ...latest.current, ...patch }
    setDraft(latest.current)
    if (saveTimer.current) clearTimeout(saveTimer.current)
    const flush = () => {
      saveTimer.current = null
      void updateRef.current({ iktFfb: latest.current })
    }
    if (immediate) flush()
    else saveTimer.current = setTimeout(flush, SAVE_DELAY_MS)
  }

  const ikt = draft.model === 'ikt'
  const off = ffbOff || !ikt
  const f2 = (v: number) => v.toFixed(2)
  const state: IktFfbDebug['state'] = !ikt
    ? 'off'
    : !debug || now - debug.at > STALE_MS
      ? 'wait'
      : debug.state

  return (
    <>
      <Card title={t('ikt.modelTitle')} subtitle={t('ikt.modelSubtitle')}>
        <div className="stack" style={{ padding: '4px 16px 8px' }}>
          <Select
            label={t('ikt.model')}
            value={draft.model}
            disabled={ffbOff}
            options={[
              { value: 'bridge', label: t('ikt.modelBridge') },
              { value: 'ikt', label: t('ikt.modelIkt') },
            ]}
            onChange={(v) => change({ model: v === 'ikt' ? 'ikt' : 'bridge' }, true)}
          />
        </div>
      </Card>

      {ikt ? (
        <>
          <Card title={t('ikt.liveTitle')} subtitle={t(STATE_KEYS[state])}>
            <div className="stack" style={{ padding: '4px 16px 12px', gap: 6 }}>
              {/* ikt's FFB bar: the constant force it plays (red past 10000, where the wheel clips) */}
              <Readout label="FFBFin" value={debug?.final ?? 0} warn={Math.abs(debug?.final ?? 0) > 10000} />
              <ForceBar value={state === 'play' ? (debug?.final ?? 0) : 0} max={10000} signed />
              <Readout label="Damper" value={debug?.damper ?? 0} />
              <ForceBar value={state === 'play' ? (debug?.damper ?? 0) : 0} max={10000} signed={false} />
              {state === 'play' && debug ? (
                <>
                  <Readout label="FFBSat" value={debug.sat} warn={Math.abs(debug.sat) > 10000} />
                  <Readout label="Detail" value={debug.detail} />
                  <Readout label="Collision" value={debug.collision} />
                  <Readout label={t('ikt.rdSlip')} value={debug.slipRatio.toFixed(3)} />
                  <Readout label={t('ikt.rdLongSlip')} value={`${f2(debug.longSlip)} (x${f2(debug.longSlipMult)})`} />
                  <Readout label={t('ikt.rdSpeedFade')} value={`x${f2(debug.velFac)}`} />
                  <Readout label={t('ikt.rdWeight')} value={`x${f2(debug.weightFactor)}`} />
                  <Readout label={t('ikt.rdSoftLock')} value={debug.lockMult > 1 ? `x${f2(debug.lockMult)}` : '-'} />
                  {debug.wheels.map((w) => (
                    <Readout
                      key={w.corner}
                      label={`[${CORNERS[w.corner] ?? w.corner}]`}
                      value={`${w.angleDeg.toFixed(1)} deg  ${t('ikt.rdSlip')} ${w.slipRatio.toFixed(2)}  ${t('ikt.rdLongSlip')} ${w.longSlip.toFixed(2)}  ${w.load} N`}
                    />
                  ))}
                </>
              ) : null}
              {debug && state !== 'wait' ? (
                <Readout
                  label={t('ikt.rdPacket')}
                  value={`#${debug.seq}  ${debug.rateHz} Hz  ${t('ikt.rdLost')} ${debug.lost}`}
                />
              ) : null}
              <Readout label="LUT" value={debug?.lut ?? (draft.lutFile ? '...' : 'none')} />
            </div>
          </Card>

          <Card title={t('ikt.satTitle')} subtitle={t('ikt.satSubtitle')}>
            <div className="stack" style={{ padding: '4px 16px 8px' }}>
              <Slider
                label={t('ikt.satAmpMult')}
                description={t('ikt.satAmpMultDesc')}
                value={draft.satAmpMult}
                min={0.05}
                max={10}
                step={0.05}
                disabled={off}
                formatValue={(v) => `x${v.toFixed(2)}`}
                onChange={(satAmpMult) => change({ satAmpMult })}
              />
              <Slider
                label={t('ikt.responseCurve')}
                description={t('ikt.responseCurveDesc')}
                value={draft.responseCurve}
                min={0.01}
                max={5}
                step={0.01}
                disabled={off}
                formatValue={(v) => v.toFixed(2)}
                onChange={(responseCurve) => change({ responseCurve })}
              />
              <Select
                label={t('ikt.ffbProfile')}
                value={String(draft.ffbProfile)}
                disabled={off}
                options={[
                  { value: '0', label: t('ikt.ffbProfile0') },
                  { value: '1', label: t('ikt.ffbProfile1') },
                ]}
                onChange={(v) => change({ ffbProfile: v === '1' ? 1 : 0 }, true)}
              />
              <Select
                label={t('ikt.satSource')}
                value={draft.satSource ?? DEFAULT_SAT_SOURCE}
                disabled={off}
                options={[
                  { value: 'gameForce', label: t('ikt.satSourceGameForce') },
                  { value: 'body', label: t('ikt.satSourceBody') },
                  { value: 'gameSlip', label: t('ikt.satSourceGameSlip') },
                ]}
                onChange={(v) => change({ satSource: v as IktSatSource }, true)}
              />
            </div>
          </Card>

          <Card title={t('ikt.damperTitle')} subtitle={t('ikt.damperSubtitle')}>
            <div className="stack" style={{ padding: '4px 16px 8px' }}>
              <Slider
                label={t('ikt.damperMax')}
                description={t('ikt.damperMaxDesc')}
                value={draft.damperMax}
                min={0}
                max={200}
                disabled={off}
                onChange={(damperMax) => change({ damperMax })}
              />
              <Slider
                label={t('ikt.damperMin')}
                description={t('ikt.damperMinDesc')}
                value={draft.damperMin}
                min={0}
                max={200}
                disabled={off}
                onChange={(damperMin) => change({ damperMin })}
              />
              <Slider
                label={t('ikt.damperMinSpeed')}
                description={t('ikt.damperMinSpeedDesc')}
                value={draft.damperMinSpeed}
                min={0}
                max={40}
                step={0.2}
                disabled={off}
                formatValue={(v) => `${v.toFixed(1)} m/s`}
                onChange={(damperMinSpeed) => change({ damperMinSpeed })}
              />
            </div>
          </Card>

          <Card title={t('ikt.detailTitle')} subtitle={t('ikt.detailSubtitle')}>
            <div className="stack" style={{ padding: '4px 16px 8px' }}>
              <Slider
                label={t('ikt.detailMult')}
                description={t('ikt.detailMultDesc')}
                value={draft.detailMult}
                min={0}
                max={10}
                step={0.1}
                disabled={off}
                formatValue={(v) => `x${v.toFixed(1)}`}
                onChange={(detailMult) => change({ detailMult })}
              />
              <Slider
                label={t('ikt.detailLim')}
                description={t('ikt.detailLimDesc')}
                value={draft.detailLim}
                min={0}
                max={20000}
                step={100}
                disabled={off}
                onChange={(detailLim) => change({ detailLim })}
              />
              <Slider
                label={t('ikt.detailMaw')}
                description={t('ikt.detailMawDesc')}
                value={draft.detailMaw}
                min={1}
                max={100}
                disabled={off}
                onChange={(detailMaw) => change({ detailMaw })}
              />
              <Slider
                label={t('ikt.collisionMult')}
                description={t('ikt.collisionMultDesc')}
                value={draft.collisionMult}
                min={0}
                max={10}
                step={0.1}
                disabled={off}
                formatValue={(v) => `x${v.toFixed(1)}`}
                onChange={(collisionMult) => change({ collisionMult })}
              />
            </div>
          </Card>

          <Card title={t('ikt.wheelTitle')} subtitle={t('ikt.wheelSubtitle')}>
            <div className="stack" style={{ padding: '4px 16px 8px' }}>
              <Slider
                label={t('ikt.antiDeadForce')}
                description={t('ikt.antiDeadForceDesc')}
                value={draft.antiDeadForce}
                min={0}
                max={10000}
                step={100}
                disabled={off}
                onChange={(antiDeadForce) => change({ antiDeadForce })}
              />
              <Input
                label={t('ikt.lutFile')}
                hint={t('ikt.lutFileDesc')}
                value={draft.lutFile}
                disabled={off}
                spellCheck={false}
                onChange={(e) => change({ lutFile: e.target.value })}
              />
            </div>
          </Card>

          <details className="ffb-advanced">
            <summary className="ffb-advanced-summary">{t('ikt.advancedTitle')}</summary>
            <Card subtitle={t('ikt.advancedSubtitle')}>
              <div className="stack" style={{ padding: '4px 16px 8px' }}>
                <Slider
                  label={t('ikt.slipOptMin')}
                  value={draft.slipOptMin}
                  min={1}
                  max={45}
                  step={0.5}
                  disabled={off}
                  formatValue={(v) => `${v.toFixed(1)} deg`}
                  onChange={(slipOptMin) => change({ slipOptMin })}
                />
                <Slider
                  label={t('ikt.slipOptMinMult')}
                  value={draft.slipOptMinMult}
                  min={0.1}
                  max={5}
                  step={0.05}
                  disabled={off}
                  formatValue={(v) => `x${v.toFixed(2)}`}
                  onChange={(slipOptMinMult) => change({ slipOptMinMult })}
                />
                <Slider
                  label={t('ikt.slipOptMax')}
                  value={draft.slipOptMax}
                  min={1}
                  max={45}
                  step={0.5}
                  disabled={off}
                  formatValue={(v) => `${v.toFixed(1)} deg`}
                  onChange={(slipOptMax) => change({ slipOptMax })}
                />
                <Slider
                  label={t('ikt.slipOptMaxMult')}
                  value={draft.slipOptMaxMult}
                  min={0.1}
                  max={5}
                  step={0.05}
                  disabled={off}
                  formatValue={(v) => `x${v.toFixed(2)}`}
                  onChange={(slipOptMaxMult) => change({ slipOptMaxMult })}
                />
                <div>
                  <Button
                    variant="secondary"
                    disabled={off}
                    onClick={() => change({ ...DEFAULT_IKT_FFB, model: draft.model, lutFile: draft.lutFile }, true)}
                  >
                    {t('ikt.reset')}
                  </Button>
                </div>
              </div>
            </Card>
          </details>
        </>
      ) : null}
    </>
  )
}
