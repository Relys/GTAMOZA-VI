import { contextBridge, ipcRenderer } from 'electron'
import type {
  AppSettings,
  EffectsSettings,
  FfbSettings,
  HardwareSettings,
  HardwareStatus,
  SetupProfile,
  SetupStatus,
  WheelbaseResult,
  WheelbaseValues,
  IktFfbDebug,
  MozaBaseSync,
  MozaSerialStatus,
  PedalAxisMap,
  PedalFloors,
  ProfileSettings,
  ProfilesStore,
  SteeringSettings,
} from '../shared/types'

export type MozaHardwareStatus = {
  connected: boolean
  name: string
  model: string
  firmware?: string
  productId?: number
  serialNumber?: string
  maxTorqueNm?: number
  path?: string
}

export type MozaLiveSample = {
  timestamp: number
  rawAxis: number
  steeringAngle: number
  torque: number
  throttle: number
  brake: number
  clutch: number
  throttleRaw: number
  brakeRaw: number
  clutchRaw: number
  rawAxes: number[]
  connected: boolean
}

export type MozaFfbTestState = {
  active: boolean
  mode: 'constant' | 'sine' | 'spring' | 'damper' | 'pulse'
  strength: number
}

const api = {
  loadSettings: (): Promise<AppSettings> => ipcRenderer.invoke('settings:load'),
  saveSettings: (patch: Partial<AppSettings>): Promise<AppSettings> =>
    ipcRenderer.invoke('settings:save', patch),

  loadProfiles: (): Promise<ProfilesStore> => ipcRenderer.invoke('profiles:load'),
  createProfile: (name: string, fromId?: string): Promise<ProfilesStore> =>
    ipcRenderer.invoke('profiles:create', name, fromId),
  deleteProfile: (id: string): Promise<ProfilesStore> =>
    ipcRenderer.invoke('profiles:delete', id),
  renameProfile: (id: string, name: string): Promise<ProfilesStore> =>
    ipcRenderer.invoke('profiles:rename', id, name),
  selectProfile: (id: string): Promise<ProfilesStore> =>
    ipcRenderer.invoke('profiles:select', id),
  updateProfileSettings: (
    id: string,
    settings: ProfileSettings,
  ): Promise<ProfilesStore> =>
    ipcRenderer.invoke('profiles:updateSettings', id, settings),
  resetProfile: (id: string): Promise<ProfilesStore> =>
    ipcRenderer.invoke('profiles:reset', id),
  restoreSettingsBackup: (): Promise<{
    profiles: ProfilesStore
    settings: AppSettings
    ok: boolean
    path: string | null
  }> => ipcRenderer.invoke('settings:restoreBackup'),

  openExternal: (url: string): Promise<void> =>
    ipcRenderer.invoke('shell:openExternal', url),

  windowMinimize: () => ipcRenderer.invoke('window:minimize'),
  windowMaximizeToggle: (): Promise<boolean> =>
    ipcRenderer.invoke('window:maximizeToggle'),
  windowClose: () => ipcRenderer.invoke('window:close'),
  windowIsMaximized: (): Promise<boolean> =>
    ipcRenderer.invoke('window:isMaximized'),
  onWindowState: (
    callback: (state: { maximized: boolean; fullscreen: boolean }) => void,
  ) => {
    const listener = (
      _event: Electron.IpcRendererEvent,
      state: { maximized: boolean; fullscreen: boolean },
    ) => callback(state)
    ipcRenderer.on('window:state', listener)
    return () => ipcRenderer.removeListener('window:state', listener)
  },

  shouldUseDarkColors: (): Promise<boolean> =>
    ipcRenderer.invoke('system:shouldUseDarkColors'),
  onSystemThemeChanged: (
    callback: (payload: { shouldUseDarkColors: boolean }) => void,
  ) => {
    const listener = (
      _event: Electron.IpcRendererEvent,
      payload: { shouldUseDarkColors: boolean },
    ) => callback(payload)
    ipcRenderer.on('theme:systemChanged', listener)
    return () => ipcRenderer.removeListener('theme:systemChanged', listener)
  },

  getAppVersion: (): Promise<string> => ipcRenderer.invoke('app:getVersion'),
  setupGetStatus: (): Promise<SetupStatus> => ipcRenderer.invoke('setup:getStatus'),
  setupInstallMozaVI: (): Promise<{ ok: boolean; error?: string; status: SetupStatus }> =>
    ipcRenderer.invoke('setup:installMozaVI'),
  setupApplyProfile: (p: SetupProfile): Promise<{ ok: boolean; error?: string }> =>
    ipcRenderer.invoke('setup:applyProfile', p),
  setupPickModsDir: (): Promise<SetupStatus> => ipcRenderer.invoke('setup:pickModsDir'),
  setupResetModsDir: (): Promise<SetupStatus> => ipcRenderer.invoke('setup:resetModsDir'),
  mozaGetStatus: (): Promise<MozaHardwareStatus> => ipcRenderer.invoke('moza:getStatus'),
  mozaGetSample: (): Promise<MozaLiveSample> => ipcRenderer.invoke('moza:getSample'),
  mozaSetProfileSettings: (payload: {
    steering: SteeringSettings
    ffb: FfbSettings
    effects?: EffectsSettings
  }): Promise<boolean> => ipcRenderer.invoke('moza:setProfileSettings', payload),
  mozaSetPedalAxisMap: (map: PedalAxisMap): Promise<PedalAxisMap> =>
    ipcRenderer.invoke('moza:setPedalAxisMap', map),
  mozaGetPedalAxisMap: (): Promise<PedalAxisMap> =>
    ipcRenderer.invoke('moza:getPedalAxisMap'),
  mozaSetPedalFloors: (floors: PedalFloors): Promise<PedalFloors> =>
    ipcRenderer.invoke('moza:setPedalFloors', floors),
  mozaGetPedalFloors: (): Promise<PedalFloors> =>
    ipcRenderer.invoke('moza:getPedalFloors'),
  mozaBeginPedalCalStep: (): Promise<{ ok: boolean; baseline: number[] | null }> =>
    ipcRenderer.invoke('moza:beginPedalCalStep'),
  mozaEndPedalCalStep: (): Promise<{
    ok: boolean
    floors: PedalFloors
    axisMap: PedalAxisMap
  }> => ipcRenderer.invoke('moza:endPedalCalStep'),
  mozaLockPedalFloor: (
    role: 'throttle' | 'brake' | 'clutch',
  ): Promise<{
    ok: boolean
    reason?: string
    floors: PedalFloors
    axisMap: PedalAxisMap
  }> => ipcRenderer.invoke('moza:lockPedalFloor', role),
  mozaStartFfbTest: (payload: {
    mode: MozaFfbTestState['mode']
    strength: number
  }): Promise<MozaFfbTestState> => ipcRenderer.invoke('moza:startFfbTest', payload),
  mozaStopFfbTest: (): Promise<MozaFfbTestState> => ipcRenderer.invoke('moza:stopFfbTest'),
  mozaGetFfbTestState: (): Promise<MozaFfbTestState> =>
    ipcRenderer.invoke('moza:getFfbTestState'),
  mozaGetBaseSync: (): Promise<MozaBaseSync | null> =>
    ipcRenderer.invoke('moza:getBaseSync'),
  mozaGetSerialStatus: (): Promise<MozaSerialStatus> =>
    ipcRenderer.invoke('moza:getSerialStatus'),
  mozaRefreshBaseSync: (): Promise<{
    status: MozaSerialStatus
    sync: MozaBaseSync | null
  }> => ipcRenderer.invoke('moza:refreshBaseSync'),
  onMozaStatus: (callback: (status: MozaHardwareStatus) => void) => {
    const listener = (
      _event: Electron.IpcRendererEvent,
      status: MozaHardwareStatus,
    ) => callback(status)
    ipcRenderer.on('moza:status', listener)
    return () => ipcRenderer.removeListener('moza:status', listener)
  },
  onMozaSample: (callback: (sample: MozaLiveSample) => void) => {
    const listener = (
      _event: Electron.IpcRendererEvent,
      sample: MozaLiveSample,
    ) => callback(sample)
    ipcRenderer.on('moza:sample', listener)
    return () => ipcRenderer.removeListener('moza:sample', listener)
  },
  onMozaBaseSync: (callback: (sync: MozaBaseSync) => void) => {
    const listener = (_event: Electron.IpcRendererEvent, sync: MozaBaseSync) =>
      callback(sync)
    ipcRenderer.on('moza:baseSync', listener)
    return () => ipcRenderer.removeListener('moza:baseSync', listener)
  },
  mozaGetPaddleState: (): Promise<{
    indL: boolean
    indR: boolean
    learnedL: number
    learnedR: number
    lastEventAt: number
  }> => ipcRenderer.invoke('moza:getPaddleState'),
  mozaResetPaddleLearn: (): Promise<{
    indL: boolean
    indR: boolean
    learnedL: number
    learnedR: number
    lastEventAt: number
  }> => ipcRenderer.invoke('moza:resetPaddleLearn'),
  onMozaPaddle: (
    callback: (event: {
      at: number
      source: 'button' | 'axis'
      button?: number
      role: string
      indL: boolean
      indR: boolean
      learnedL: number
      learnedR: number
      message: string
    }) => void,
  ) => {
    const listener = (
      _event: Electron.IpcRendererEvent,
      event: Parameters<typeof callback>[0],
    ) => callback(event)
    ipcRenderer.on('moza:paddle', listener)
    return () => ipcRenderer.removeListener('moza:paddle', listener)
  },

  gtaOpenFfbLogs: (): Promise<{ ok: boolean; path: string | null; dir: string }> =>
    ipcRenderer.invoke('gta:openFfbLogs'),
  gtaGetLinkStatus: (): Promise<{
    connected: boolean
    lastAt: number | null
    inVehicle: boolean
    vehicle: string
    speedKmh: number
    ffbHostRunning: boolean
  }> => ipcRenderer.invoke('gta:getLinkStatus'),
  gtaStartFfbHost: (): Promise<boolean> => ipcRenderer.invoke('gta:startFfbHost'),
  onGtaLink: (
    callback: (status: {
      connected: boolean
      lastAt: number | null
      inVehicle: boolean
      vehicle: string
      speedKmh: number
      ffbHostRunning: boolean
      gameRunning: boolean
      pluginMissing: boolean
    }) => void,
  ) => {
    const listener = (
      _event: Electron.IpcRendererEvent,
      status: {
        connected: boolean
        lastAt: number | null
        inVehicle: boolean
        vehicle: string
        speedKmh: number
        ffbHostRunning: boolean
        gameRunning: boolean
        pluginMissing: boolean
      },
    ) => callback(status)
    ipcRenderer.on('gta:link', listener)
    return () => ipcRenderer.removeListener('gta:link', listener)
  },
  onGtaTelemetry: (
    callback: (sample: {
      v: number
      t: number
      inVehicle: boolean
      speed: number
      rpm: number
      gear: number
      steer: number
      throttle: number
      brake: number
      lateral: number
      yawRate: number
      wheelSlip: number
      collision: number
      surface: string
      vehicle: string
    }) => void,
  ) => {
    const listener = (_event: Electron.IpcRendererEvent, sample: unknown) =>
      callback(sample as never)
    ipcRenderer.on('gta:telemetry', listener)
    return () => ipcRenderer.removeListener('gta:telemetry', listener)
  },
  /** MozaVI port (local change): ikt FFB model readout (null = model bridge). */
  gtaGetIktFfb: (): Promise<IktFfbDebug | null> => ipcRenderer.invoke('gta:getIktFfb'),
  onGtaIktFfb: (callback: (debug: IktFfbDebug | null) => void) => {
    const listener = (_event: Electron.IpcRendererEvent, debug: IktFfbDebug | null) => callback(debug)
    ipcRenderer.on('gta:iktFfb', listener)
    return () => ipcRenderer.removeListener('gta:iktFfb', listener)
  },
  /** MozaVI port (local change, 2026-12-17): the Hardware card. */
  mozaGetHardware: (): Promise<{ settings: HardwareSettings; status: HardwareStatus }> =>
    ipcRenderer.invoke('moza:getHardware'),
  mozaSetHardware: (
    patch: Partial<HardwareSettings>,
  ): Promise<{ settings: HardwareSettings; status: HardwareStatus }> => ipcRenderer.invoke('moza:setHardware', patch),
  mozaDetectHandbrake: (): Promise<HardwareStatus> => ipcRenderer.invoke('moza:detectHandbrake'),
  mozaForgetHardware: (): Promise<{ settings: HardwareSettings; status: HardwareStatus }> =>
    ipcRenderer.invoke('moza:forgetHardware'),
  /** MozaVI port (local change, 2026-12-17): the Wheelbase card. */
  mozaReadWheelbase: (): Promise<WheelbaseResult> => ipcRenderer.invoke('moza:readWheelbase'),
  mozaWriteWheelbase: (patch: Partial<WheelbaseValues>): Promise<WheelbaseResult> =>
    ipcRenderer.invoke('moza:writeWheelbase', patch),
  /** MozaVI port (local change, 2026-12-17): MozaVI.ini [buttons], for the Wheel buttons card (null: no file). */
  mozaGetWheelButtons: (): Promise<Record<string, string> | null> => ipcRenderer.invoke('moza:getWheelButtons'),
  onMozaHardware: (callback: (state: { settings: HardwareSettings; status: HardwareStatus }) => void) => {
    const listener = (
      _event: Electron.IpcRendererEvent,
      state: { settings: HardwareSettings; status: HardwareStatus },
    ) => callback(state)
    ipcRenderer.on('moza:hardware', listener)
    return () => ipcRenderer.removeListener('moza:hardware', listener)
  },
}

contextBridge.exposeInMainWorld('gtamoza', api)

export type GtamozaApi = typeof api
