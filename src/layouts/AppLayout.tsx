import { useEffect, useState } from 'react'
import { Sidebar } from '../components'
import { SetupWizard } from '../components/SetupWizard'
import { TitleBar } from '../components/TitleBar'
import { useI18n } from '../i18n/useI18n'
import { useAppStore } from '../stores/AppStore'
import { DashboardPage } from '../pages/DashboardPage'
import { SteeringPage } from '../pages/SteeringPage'
import { EffectsPage } from '../pages/EffectsPage'
import { ProfilesPage } from '../pages/ProfilesPage'
import { SettingsPage } from '../pages/SettingsPage'
import type { PageId } from '../types'

function renderPage(page: PageId) {
  switch (page) {
    case 'dashboard':
      return <DashboardPage />
    case 'steering':
      return <SteeringPage />
    case 'effects':
      return <EffectsPage />
    case 'profiles':
      return <ProfilesPage />
    case 'settings':
      return <SettingsPage />
    default:
      return <DashboardPage />
  }
}

function LoadingScreen() {
  const { t } = useI18n()
  return (
    <div className="app-shell">
      <TitleBar deviceConnected={false} deviceName="" />
      <div
        style={{
          height: '100%',
          display: 'grid',
          placeItems: 'center',
          color: 'var(--text-secondary)',
        }}
      >
        {t('common.loading')}
      </div>
    </div>
  )
}

export function AppLayout() {
  const { page, setPage, device, ready, settings, updateAppSettings } = useAppStore()
  // First-run setup: open until finished or skipped once; Settings -> Run setup again reopens it.
  const [setupOpen, setSetupOpen] = useState(false)
  useEffect(() => {
    if (ready && !settings.setupDone) setSetupOpen(true)
  }, [ready, settings.setupDone])
  useEffect(() => {
    const open = () => setSetupOpen(true)
    window.addEventListener('gtamoza:setup', open)
    return () => window.removeEventListener('gtamoza:setup', open)
  }, [])

  if (!ready) return <LoadingScreen />

  return (
    <div className="app-shell">
      <TitleBar deviceConnected={device.connected} deviceName={device.name} />
      <div className="app-body">
        <Sidebar active={page} onNavigate={setPage} />
        <main className="content">{renderPage(page)}</main>
      </div>
      <SetupWizard
        open={setupOpen}
        onFinish={() => {
          setSetupOpen(false)
          if (!settings.setupDone) void updateAppSettings({ setupDone: true })
        }}
      />
    </div>
  )
}
