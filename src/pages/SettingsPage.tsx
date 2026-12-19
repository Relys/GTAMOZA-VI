import { Button, Card, Select, Toggle } from '../components'
import { useToast } from '../components/Toast'
import { APP_CONFIG } from '../config'
import { translate } from '../i18n/messages'
import { useI18n } from '../i18n/useI18n'
import { useAppStore } from '../stores/AppStore'
import type { AppLocale, AppTheme } from '../types'

export function SettingsPage() {
  const { settings, updateAppSettings, version } = useAppStore()
  const toast = useToast()
  const { t } = useI18n()

  return (
    <div className="page">
      <div className="page-header">
        <div>
          <p className="page-kicker">{t('settings.kicker')}</p>
          <h1 className="page-title">{t('settings.title')}</h1>
          <p className="page-desc">{t('settings.desc')}</p>
        </div>
      </div>

      <Card title={t('settings.appearance')}>
        <div className="setting-row">
          <div>
            <div className="field-label">{t('settings.theme')}</div>
            <div className="field-hint">{t('settings.themeHint')}</div>
          </div>
          <div style={{ width: 180 }}>
            <Select
              value={settings.theme}
              options={[
                { value: 'dark', label: t('settings.theme.dark') },
                { value: 'light', label: t('settings.theme.light') },
                { value: 'system', label: t('settings.theme.system') },
              ]}
              onChange={(value) => {
                void updateAppSettings({ theme: value as AppTheme }).then(() =>
                  toast.push({ title: t('settings.themeUpdated'), tone: 'success' }),
                )
              }}
            />
          </div>
        </div>
      </Card>

      <Card title={t('settings.general')}>
        <div className="setting-row">
          <div>
            <div className="field-label">{t('settings.language')}</div>
            <div className="field-hint">{t('settings.languageHint')}</div>
          </div>
          <div style={{ width: 180 }}>
            <Select
              value={settings.locale}
              options={[
                { value: 'en', label: 'English' },
                { value: 'ru', label: 'Русский' },
              ]}
              onChange={(value) => {
                const locale = value as AppLocale
                void updateAppSettings({ locale }).then(() =>
                  toast.push({
                    title: translate(locale, 'settings.languageUpdated'),
                    tone: 'success',
                  }),
                )
              }}
            />
          </div>
        </div>
        <div className="setting-row">
          <div>
            <div className="field-label">{t('settings.startWithWindows')}</div>
            <div className="field-hint">{t('settings.startWithWindowsHint')}</div>
          </div>
          <Toggle
            checked={settings.startWithWindows}
            onChange={(startWithWindows) => {
              void updateAppSettings({ startWithWindows })
            }}
          />
        </div>
        <div className="setting-row">
          <div>
            <div className="field-label">{t('settings.minimizeToTray')}</div>
            <div className="field-hint">{t('settings.minimizeToTrayHint')}</div>
          </div>
          <Toggle
            checked={settings.minimizeToTray}
            onChange={(minimizeToTray) => {
              void updateAppSettings({ minimizeToTray })
            }}
          />
        </div>
      </Card>

      <Card title={t('setup.title')}>
        <div className="field-row">
          <span className="field-label">{t('setup.rerunHint')}</span>
          <Button size="sm" onClick={() => window.dispatchEvent(new Event('gtamoza:setup'))}>
            {t('setup.rerun')}
          </Button>
        </div>
      </Card>

      <Card title={t('settings.about')}>
        <div className="field-row">
          <span className="field-label">{t('settings.currentVersion')}</span>
          <strong>{version}</strong>
        </div>
        <div className="field-row">
          <span className="field-label">{t('settings.support')}</span>
          <div style={{ display: 'flex', gap: 8 }}>
            <Button size="sm" variant="ghost" onClick={() => void window.gtamoza?.openExternal(APP_CONFIG.support.patreonUrl)}>
              Patreon
            </Button>
            <Button size="sm" variant="ghost" onClick={() => void window.gtamoza?.openExternal(APP_CONFIG.support.venmoUrl)}>
              Venmo
            </Button>
          </div>
        </div>
      </Card>
    </div>
  )
}
