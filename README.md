<p align="center">
  <img src="build/icon.png" alt="GTAMOZA-VI" width="120" />
</p>

<h1 align="center">GTAMOZA-VI</h1>

<p align="center">
  <strong>MOZA wheel driving for GTA VI</strong><br />
  force feedback · manual and automatic gearboxes · clutch, H-shifter and handbrake · first-person driving
</p>

<p align="center">
  <a href="https://www.twitch.tv/relys/clip/RudeCorrectCarrotDoubleRainbow-TCxKYXY1JwpXajib">
    <img src="docs/images/clip-thumb.jpg" alt="Watch the clip: GTA VI driven with a MOZA wheel" width="720" />
  </a><br />
  <sub><a href="https://www.twitch.tv/relys/clip/RudeCorrectCarrotDoubleRainbow-TCxKYXY1JwpXajib">Watch the 25-second clip on Twitch</a></sub>
</p>

<p align="center">
  If this saved you some time, you can support it on <a href="https://www.patreon.com/sylerthecreator">Patreon</a> or <a href="https://venmo.com/u/sylerclayton">Venmo</a>.
</p>

GTAMOZA-VI is two parts that work together:

- **MozaVI** (`mozavi/`), a plugin that runs inside GTA VI. It feeds your wheel, pedals and shifter to the car, runs
  the gearbox, clutch, stalling, TCS / ABS / ESC and the camera, and sends the car's state out for force feedback.
- **The app** (Electron, at the root of this repository), which runs beside the game. It reads the MOZA base and
  pedals, plays force feedback on the base, and has the setup wizard, profiles and hardware detection.

It is a port of [GTA Moza Drive](https://github.com/GoblinThug/GTAMOZA) (GTA V) to GTA VI. Much of MozaVI's driving
model follows ikt's [Manual Transmission](https://github.com/E66666666/GTAVManualTransmission) mod for GTA V.

The app's interface is in English and Russian.

## What you need

| | |
|---|---|
| Windows 10 / 11, x64 | |
| GTA VI, build 1.0.2.1 | MozaVI reads the game's memory at addresses for this build. Other builds: MozaVI turns those parts off and logs it. |
| A larp-based loader (larp, VODKA, ...) | Runs the game on PC and loads plugins from its **mods folder** (`%LOCALAPPDATA%\larp\mods`, or `LARP_MODS_DIR`). |
| [ViceHook](https://github.com/0x000NULL/vicehook/releases/latest) | The `.asi` plugin loader. `ViceHook.dll` goes in the mods folder. |
| A MOZA wheel base on USB | R3 / R5 / R9 / R12 / R16 ... Pedals, clutch, H-shifter and handbrake are optional. |

## Install

1. Install ViceHook: copy `ViceHook.dll` into the mods folder.
2. Run the GTAMOZA-VI installer (or the portable exe) from [Releases](https://github.com/Relys/GTAMOZA-VI/releases).
3. The setup wizard opens on first start. It:
   - checks the mods folder, ViceHook, the wheel base and the force-feedback helper;
   - installs `MozaVI.asi` into the mods folder (an older MozaVI, and old `.asi` copies that ViceHook would also load,
     move to `mods-backup` beside it) and a starting `MozaVI.ini` if you have none;
   - finds your clutch, H-shifter and handbrake;
   - writes a starting gearbox and camera into `MozaVI.ini`.

   Run it again any time from **Settings → Setup**.
4. Start the game through your loader and get into a car. The Dashboard shows **MozaVI live** once the game and the
   app are talking.

In game, **F11** opens MozaVI's menu (every setting, saved to `MozaVI.ini` as you change it).
`docs/MozaVI.example-es-wheel.ini` is a complete setup for a MOZA R5 with the ES wheel, SR-P pedals with clutch,
HGP shifter and a handbrake; `wheel-map/` shows its button map.

### Tips

- Keep your loader's own first-person option off: MozaVI's camera modes switch first person themselves (the wheel's
  Camera button cycles them).
- Only one MozaVI may be in the mods folder: ViceHook loads every `.asi` there, backups included.
- The setup wizard and the Hardware card tell MozaVI which parts you have (`[hardware] FromApp=1`).

## Build from source

Everything builds from this repository; nothing prebuilt is downloaded except the usual npm / NuGet packages.

Needs: Node.js 22, Visual Studio 2019 or 2022 with the C++ desktop workload (MSVC x64), CMake 3.21+, .NET 8 SDK.

```powershell
npm ci
npm run build:native   # MozaVI.asi (CMake, mozavi/dist) and gtamoza-ffb.exe (self-contained, tools/ffb-host/dist)
npm run dev            # the app from source, with hot reload
npm run pack:win       # installer and portable exe in release/
```

- `npm run build:mozavi` builds only the plugin. With several Visual Studio versions installed, set
  `CMAKE_GENERATOR` (for example `Visual Studio 16 2019`) if CMake picks one without the C++ tools.
- MozaVI's own third-party code (MinHook, ViceHook's SDK headers) is in `mozavi/third_party` with its licenses.
- Releases: pushing a tag `vX.Y.Z` runs `.github/workflows/release.yml`, which builds everything on GitHub's Windows
  runner and makes a draft release with SHA-256 sums.

## Repository

| Path | |
|---|---|
| `electron/`, `src/`, `shared/` | The app: main process (MOZA serial / HID, FFB, MozaVI link, setup), React UI, shared types |
| `tools/ffb-host/` | `gtamoza-ffb.exe`, the DirectInput force-feedback host (.NET 8) |
| `mozavi/` | The game plugin (C++), its HUD, `MozaVI-API.h` (an API for other mods), `FFB-PACKET.md` |
| `docs/` | The in-game test list, the comparison with ikt's mod, the surface materials table, an example ini |
| `re/` | Reverse-engineering probes and scripts used to find the game's offsets (`probe/`, `vehscan/`, `tools/`) |
| `wheel-map/` | The ES wheel's button map |

## How it talks

- MozaVI → app: telemetry JSON on UDP 29755, FFB packets on 29758 (`mozavi/FFB-PACKET.md`).
- App → MozaVI: wheel, pedals and buttons on UDP 29757 and 29759 (steering at physics rate).
- All on `127.0.0.1`; nothing leaves the PC.

## License

MIT (`LICENSE`). Based on GTA Moza Drive by Goblin_Thug (MIT). Third-party code keeps its own license:
`mozavi/third_party/README.md`.

## Credits

- **ikt** ([E66666666](https://github.com/E66666666)): MozaVI's gearbox, clutch, stalling, engine braking, driving
  assists and much of its force-feedback model are ported from ikt's
  [Manual Transmission](https://github.com/E66666666/GTAVManualTransmission) for GTA V. That project publishes no
  license; the port is credited here and throughout `mozavi/MozaVI.cpp`, and `docs/IKT-PORT-COMPARISON.md` maps each
  feature to ikt's original. If you are ikt and want something changed, open an issue.
- **Goblin_Thug**: [GTA Moza Drive](https://github.com/GoblinThug/GTAMOZA), the app this is built on (MIT).
- **ViceHook** ([0x000NULL/vicehook](https://github.com/0x000NULL/vicehook)) and **MinHook** (TsudaKageyu):
  see `mozavi/third_party/README.md`.
- The ES wheel picture in the wheel map is MOZA's product photo of their ES wheel.
