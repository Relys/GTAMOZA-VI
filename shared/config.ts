/**
 * Single source of truth for the repository links and names.
 */
export const GITHUB_OWNER = 'Relys'
export const GITHUB_REPO = 'GTAMOZA-VI'

/** Window title, shortcuts, installer display name (spaces OK). Kept from GTA Moza Drive so settings carry over. */
export const APP_DISPLAY_NAME = 'GTA Moza Drive'

export const GITHUB_REPO_URL = `https://github.com/${GITHUB_OWNER}/${GITHUB_REPO}`
export const GITHUB_RELEASES_URL = `${GITHUB_REPO_URL}/releases/latest`

/** Where users get ViceHook (the .asi loader MozaVI runs in). */
export const VICEHOOK_URL = 'https://github.com/0x000NULL/vicehook/releases/latest'

export const APP_CONFIG = {
  displayName: APP_DISPLAY_NAME,
  github: {
    owner: GITHUB_OWNER,
    repo: GITHUB_REPO,
    repoUrl: GITHUB_REPO_URL,
    releasesUrl: GITHUB_RELEASES_URL,
  },
  viceHookUrl: VICEHOOK_URL,
  support: {
    patreonUrl: 'https://www.patreon.com/sylerthecreator',
    venmoUrl: 'https://venmo.com/u/sylerclayton',
  },
} as const
