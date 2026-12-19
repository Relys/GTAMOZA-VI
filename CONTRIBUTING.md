# Contributing

Thanks for helping. Issues and pull requests are welcome.

## Building

See **Build from source** in the README. In short: `npm ci`, `npm run build:native`, `npm run dev`.

Before a pull request:

```powershell
npm run typecheck
npm run build
npm run build:mozavi   # if you changed mozavi/
```

## Where things are

- **MozaVI** (`mozavi/MozaVI.cpp`): one large file, in sections marked `// ----`. Settings are read in `loadConfig`,
  listed in the in-game menu (search for `add(`) and documented in comments beside their `Config` fields. A new
  setting needs all three.
- **Game addresses** are for GTA VI build 1.0.2.1. Every hook and read checks the code it expects first (a prologue
  or byte pattern) and turns itself off, with a log line, where the code differs. Keep that for anything new.
- **The FFB packet** is described in `mozavi/FFB-PACKET.md`; its structs in `MozaVI.cpp` and the reader in
  `electron/gta/ikt-ffb.ts` must stay in step.
- **The app**: `electron/` (main process), `src/` (React UI), `shared/` (types and defaults both use). UI text is in
  `src/i18n/messages.ts`, English and Russian; add both.
- **Reverse engineering**: `re/` has the probes and scripts used to find offsets; `docs/IKT-PORT-COMPARISON.md` maps
  ikt's Manual Transmission features to MozaVI.

## Testing in game

`docs/MOZAVI-TEST-LIST.md` is the checklist. MozaVI logs to `ViceHook.log` in the mods folder (lines starting
`MozaVI:`), and can record a drive to `MozaVI-drive.csv` (`[debug] DriveLog=1` in the ini, or "Drive log" in the menu).

## Pull requests

- One change per pull request, with what you tested in game.
- Say which game build and loader you used.
