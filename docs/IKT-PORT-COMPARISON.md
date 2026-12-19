# ikt Manual Transmission vs MozaVI: full comparison

Date: 2026-12-10.

You asked to port everything from ikt (the GTA V "Manual Transmission" mod) and to see every difference and why it exists. This document compares ikt's source with MozaVI (the GTA VI plugin) and with the GTAMOZA app that drives your wheel.

How it was done:
- Nine areas were reviewed: manual shifting, the automatic, engine/clutch/pedals, driving assists, steering and force feedback, input, HUD and telemetry, menu and settings, and vehicle data.
- Everything was read only. Nothing was built or run.
- Each area was checked twice. A second reviewer corrected mistakes and added missed features. Those corrections are applied below. A third pass checked the settings list for anything left out.
- ikt's code is described in our own words. No ikt code or images are copied.

## Words used in this document

- **N, R, 1st...**: neutral, reverse, gears.
- **MT**: the manual-transmission mode (ikt's main switch, and MozaVI's `[gearbox] Enable`).
- **rpm 0.2..1.0**: ikt's rev scale. 0.2 is idle, 1.0 is the rev limiter. MozaVI rebuilds this scale from GTA VI's engine speed.
- **Clutch value**: in this text, "clutch pressed" means disengaged (pedal down). The game's own number runs the other way (1 = engaged).
- **Script tick**: one run of the plugin's main loop. Under larp it runs about 19 times a second (about 52 ms). ikt ran about 60 times a second.
- **Physics step**: the game's own simulation step, several per frame. MozaVI's hooks run here, so they are faster than the script tick.
- **Hook**: MozaVI intercepts one game function and changes its inputs or results, only for your car.
- **NOP patch**: ikt's method. It blanks out pieces of game code, which affects every car.
- **RE**: reverse engineering, i.e. finding a field or function in the game's code.
- **ini**: the settings file (`MozaVI.ini`). "New key" means a new setting in it.
- **FFB**: force feedback on the wheel. **SAT**: self-aligning torque, the force that pulls the wheel straight.
- **ADZ**: anti-deadzone, a minimum value added so the game reacts to small pedal or force inputs.
- **The app**: GTAMOZA. It reads the wheel and pedals and plays FFB through **ffb-host**.
- **Bridge.cs**: the original GTA V bridge. Project rule: the app and MozaVI behave like Bridge.cs unless GTA VI forces a change. ikt behaviour is added on top, usually as an option.
- **SDK**: the GTA VI modding notes (native list, offsets).
- **Telemetry**: the data MozaVI sends to the app (UDP port 29755).

## At a glance

One row per area. "Partial / different" means it exists but works differently or is incomplete. The same ikt feature can appear in more than one area, because each area looks at it from its own side (for example H-pattern appears under shifting, input and menu).

| Area | Features | Same | Partial / different | Missing | App side | Not applicable |
|---|---|---|---|---|---|---|
| 1. Manual shifting | 31 | 6 | 11 | 13 | 0 | 1 |
| 2. Automatic | 25 | 10 | 9 | 6 | 0 | 0 |
| 3. Engine, clutch, pedals | 30 | 2 | 15 | 11 | 0 | 2 |
| 4. Driving assists | 28 | 1 | 12 | 14 | 0 | 1 |
| 5. Steering and FFB | 36 | 1 | 9 | 20 | 4 | 2 |
| 6. Input and bindings | 30 | 0 | 13 | 14 | 3 | 0 |
| 7. HUD, telemetry, NPC | 31 | 1 | 14 | 10 | 2 | 4 |
| 8. Menu, settings, main loop | 46 | 1 | 27 | 13 | 3 | 2 |
| 9. Vehicle data and memory | 31 | 6 | 19 | 6 | 0 | 0 |
| 10. Extras (completeness check) | 3 | 0 | 0 | 1 | 0 | 2 |
| **Total** | **291** | **28** | **129** | **108** | **12** | **14** |

The short version:
- The core of ikt's sequential gearbox and ikt's default automatic is already ported faithfully.
- There are a handful of real bugs, mostly for clutch-pedal users and around shifting edge cases. They are cheap to fix.
- The big missing blocks are: H-pattern, per-vehicle settings, ESP / LSD / launch control / AWD / adaptive cruise, ikt's FFB model, ikt's steering ratio, and ATCU (ikt's second automatic).
- Most of the missing blocks are now possible, because MozaVI's brake-pass hook can write per-wheel brake and drive torque. Earlier plans thought this was impossible.
- Update 2026-12-10: batches 0-3 are now ported (123 same, 120 different, 21 blocked, 8 skipped, 9 not applicable, 10 app side). Nothing has been driven yet.

The table above and sections 1-10 describe MozaVI **before** the port. What MozaVI does now is in "Port status" below.

## Port status (2026-12-10)

Batches 0-3 of the port plan are in the code (MozaVI.cpp, hud*.cpp, MozaVI-API.h, FFB-PACKET.md and the GTAMOZA app files marked "MozaVI port (local change)"). Each batch had its own three-lens review and fixes, and a final cross-batch review fixed 12 more findings. Batch 4 (the blocked items) is not done. This section is written from the current code, not from the plan.

Nothing here has been driven in the game yet. Items that also need a live reverse-engineering check are marked **(live RE check)**; the in-game checklist is `MOZAVI-TEST-LIST.md` beside this file.

**Status words**
- **Same**: ported and works as ikt does, once its option is on (if ikt also has it off by default).
- **Different**: ported, but it works differently, or its default is not ikt's. The "Why" column says why and, where there is one, which setting gives ikt's behaviour.
- **Blocked**: cannot be ported until something is found in GTA VI (see "Cannot port yet").
- **Skipped**: left out on purpose.
- **N/A**: does not apply to GTA VI or to this setup.
- **App side**: not MozaVI's job; the GTAMOZA app or the MOZA software does it.

**Why tags**
- **[GTA VI]**: GTA VI forces it: a missing native, an unknown field, the ~19 Hz script tick (ikt ran at ~60 Hz), or different vehicle references.
- **[Choice]**: a deliberate MozaVI choice, usually to keep MozaVI's earlier behaviour as the default. The setting for ikt's behaviour is given.
- **[Setup]**: the wheel or app setup: a MOZA R5 with spring-back buttons and paddles, no H-shifter, no clutch pedal (the third pedal is the handbrake), and input that arrives from the app over UDP.

Where a row names a key, the menu page (F11) is in brackets. A key in a car file (`MozaVI-Vehicles\*.ini`, Car files page) overrides the global one for that car.

### Defaults that changed

Every new option defaults to MozaVI's previous behaviour, except these deliberate changes:

| Setting or fix | New default | What changed | Old behaviour |
|---|---|---|---|
| `[gearbox] FullClutchDisconnect` (Gearbox: Full clutch disconnects) | 1 | A fully pressed clutch (the driver's, or the 10-90% hold of every downshift) cuts the drive as N does, so the downshift blip revs a free engine (ikt). | 0 (2 = driver's clutch only) |
| `[auto] SkidLockExclude` (Automatic: Skid test as ikt) | 1 | ikt's skid test: locked and dragging wheels are left out, so braking lock-ups no longer block upshifts. | 0 |
| `[debug] SurfaceSettle` (ini only) | 2 | A surface reading must repeat before it replaces the old one, so the surface readout and the surface sent to the app stop flickering. | 1 |
| Two paddle presses in one tick | always | Two quick presses give two gears, as ikt at 60 Hz. | one gear |
| Both-paddle combo | always (with `BothPaddlesMode=1`) | The combo only switches the mode: the press of the first paddle (up to 250 ms earlier) is undone. | stray shift (e.g. D -> N) |
| Pause key | always | Pressing pause lets go of the gear pin until the physics runs again; the same gear is taken back after. A drivetrain that goes quiet for 30 ticks also lets go. | gear pinned on |
| Drive log off | always | Switching Drive log off (Developer page) closes `MozaVI-drive.csv` at once; switching it on starts a new file and keeps the old one as `-drive.prev.csv`. | file stayed open until unload |
| `[gearbox] NeutralOnEnableInR` (Gearbox: N when MT turns on in R) | 1 | New key. 1 keeps the old behaviour (MT on in R gives N). 0 is ikt. | (same as 1) |
| `[hud] Always` (HUD: HUD in every vehicle) | 1 | New key. 1 keeps the old behaviour (HUD in any vehicle). 0 is ikt (wheeled vehicles only). | (same as 1) |

All of batch 0's other fixes change behaviour only where MozaVI was wrong (clutch-pedal users, the speed limiter, cruise cancel, MT toggle on foot and so on); they are listed in the batch 0 status below.

### Differences per mode

Each table lists only what differs from ikt in that mode, plus what is blocked. The features that work as ikt are named in one line under each table. The counts are features, not rows.

#### Manual, sequential (paddles)

| Feature | Status | Why, and the setting for ikt's behaviour |
|---|---|---|
| Gear takeover (1.1) | Different | [GTA VI] No known shift-code addresses, so the gear is pinned by narrowing the gearbox's allowed range in a hook, every physics step, on your car only. It lets go after 400 ms without app input [Setup]. |
| Shift time (1.3) | Different | [GTA VI] No transmission-upgrade factor (the vehicle-mod natives are not in this build); GTA VI has one clutch rate plus a global downshift factor. |
| Press order in one tick (1.5) | Different | [Setup] The app sends press counters with no order, so within one ~52 ms tick all up presses count before the down presses. |
| Both-paddle mode switch (1.14) | Different | [Choice] Both paddles switch manual and automatic (Bridge.cs heritage) and undo the press before them. `[gearbox] BothPaddlesMode=0` turns it off. |
| Mode cycle (1.14, 6.11) | Different | [Choice] The shift-mode button toggles manual and automatic; sequential or H is the `[gearbox] HPattern` setting, not a third step. |
| N and full clutch (1.6, 1.29) | Different | [GTA VI] The drive is cut by an effective ratio of 0, because clutch 0 alone still drives a GTA VI car; ikt writes a negative clutch. |
| Clutch floor and fake revs (1.7) | Different | [GTA VI] No 0.6 clutch floor in 2nd and up and no fake revs with the clutch in; those were GTA V workarounds (live check). |
| Upshift cut, downshift blip timing (1.11, 1.12) | Different | [GTA VI] Applied through the injected pedal at the ~19 Hz tick. `[pedals] PhysicsThrottle=1` applies them to the engine's throttle every physics step as ikt **(live RE check)**. |
| Blip strength (1.12) | Different | [Choice] The blip is the larger of your throttle and the blip, so it never lowers your pedal; ikt replaces it. No setting. |
| Downshift protection (1.10) | Different | [Choice] MozaVI's own speed estimate unless `[gearbox] IktSpeedEstimate=1`; "TOO FAST" on the HUD unless `[hud] DsProtStyle=flash` (ikt's notice). No beep [GTA VI]: no sound native. |
| Automatic clutch (no pedal) | Different | [Setup] `[gearbox] AutoClutch=1`: with no clutch pedal the clutch opens by itself in 1st, R and when braking. `AutoClutch=0` is ikt (always engaged without a pedal). |
| MT on in R (1.8, 8.8) | Different | [Choice] Also gives N. `[gearbox] NeutralOnEnableInR=0` for ikt. |
| Engine damage (1.20) | Different | [GTA VI] `[engine] RPMDamage` is per second (ikt per frame; ~6 per second is ikt's 0.1 per frame) and defaults to 0. `[engine] MisshiftDamage` defaults to 20 [Choice]; 5 is ikt. Health natives not checked in game. |
| Engine lock (1.21) | Different | [GTA VI] A brake torque on the driven wheels in the brake-pass hook, not ikt's wheel power. With AutoClutch and no pedal the wrong-way lock skips 1st and R [Setup]. |
| In-gear limiter (1.22) | Different | [Choice] Off by default. `[engine] InGearLimiter=1` for ikt (ikt's is always on). |
| Limiter bounce (3.13) | Different | [Choice] `[gearbox] LimiterBounce` can turn it off (ikt cannot); the handbrake case is off unless `[engine] LimiterBounceHandbrake=1`. |
| Engine braking (3.8) | Different | [Choice] Brake input on every wheel by default; `[engine] EngineBrakeMode=wheel` brakes the driven wheels only, closer to ikt. ikt writes negative wheel power; the drive sign is not confirmed in GTA VI. |
| Stall jolt (3.1) | Different | [Choice] `[ffb] StallJolt=0` by default; 1 for ikt. |
| Pedal shape and rules (3.18-3.21) | Different | [Choice] Bridge.cs pedals by default. `[pedals] Mode=ikt` and `IktPedalLogic=1` for ikt. |
| Shifts while on the phone (8.6) | Different | [Choice] `[gearbox] IgnoreShiftsUI` (off) is MozaVI's extension to the wheel paddles; ikt drops only controller shift taps. |
| Simple bikes (1.30) | Different | [GTA VI] A bike is any two-wheeler; there is no vehicle-class native. |
| CVT, electric, no-clutch cars (1.24) | Different | Electric (2026-12-16): `[gearbox] ElectricStock`, from the game's own electric test; MozaVI's gearbox, stalling, creep, limiter, damage, cut, blip and launch control stand aside, the driver's clutch is ignored and a carried-over stall ends. [GTA VI] CVT still has no flag (still blocked). |

Same as ikt (13): shift curve (1.2), queueing (1.4), two presses per tick (1.5), AutoGear1 (1.13), MT toggle (1.15), ClutchShiftS (1.9), stalling (1.23), push start (3.2), throttle start (3.3), creep (3.7), hill gravity (3.22), look back in R (3.23), clutch button (3.26).
Counts: Same 13, Different 21, Blocked 1.

#### Manual, H-pattern (`[gearbox] HPattern=1`, H-pattern shifter page)

| Feature | Status | Why, and the setting for ikt's behaviour |
|---|---|---|
| Shifter input (1.16) | Different | [Setup] Only the wheelbase's 64 buttons reach MozaVI through the app; a separate USB shifter does not yet. Slots are `[buttons] HGear1..HGear10, HReverse`. |
| Quick throws at 19 Hz (1.16) | Different | [GTA VI] The gear follows the slot held now, not the order of presses and releases, so a 2 -> 3 throw inside one tick goes to 3 (ikt's order would give N there). |
| Spring-back buttons (1.16) | Different | [Setup] `[gearbox] HPatternLatch=1` keeps the gear after the button is let go (pressing it again gives N). 0 (default) is ikt. |
| Shift clutch without a pedal (1.16) | Different | [Setup] `[gearbox] HPatternClutch=1` (default) runs MozaVI's shift clutch, cut and blip between forward gears when you have no clutch pedal. 0 is ikt's instant change. |
| Engagement check (1.17) | Different | [Setup] With AutoClutch and no clutch pedal the clutch counts as pressed, so a shift never misses. Use `ClutchPedal=1` (or `AutoClutch=0`) to get ikt's check with `ClutchShiftH=1, RPMTolerance=0.2`. |
| Miss-shift damage (1.17) | Different | [Choice] `[engine] MisshiftDamage` defaults to 20; 5 is ikt. |
| Mode cycle (1.14) | Different | [Choice] H is a setting of the manual; the shift-mode button toggles manual and automatic. |
| Shared manual rows | Different | The manual rows above for N, full clutch, cut and blip timing, AutoClutch, damage units, engine lock and pedals apply here too. |
| Gear rattle (1.19) | Blocked | [GTA VI] No sound-play native. |

Same as ikt (7): paddles do nothing in H; slots above the top gear do nothing; leaving H in a gear above 1st clears N (by any path); the rev-match check is signed by direction; `[gearbox] StallH=1`; H keys `[keys] HR, H1..H10, HN` with `[gearbox] HPatternKeyboard=0`; a controller driving switches H to sequential (ikt's BlockHShift).
Counts: Same 7, Different 8, Blocked 1.

#### ikt's automatic, load logic (`[gearbox] IktAutomatic=1`, Automatic page)

| Feature | Status | Why, and the setting for ikt's behaviour |
|---|---|---|
| How it is chosen (2.1) | Different | [Choice] `IktAutomatic=1` makes both paddles or the shift-mode button go to ikt's automatic (0: the game's); `[gearbox] StartMode` picks the mode at load. ikt cycles S, H, A. |
| N -> D while rolling (1.25, 2.3) | Different | [Choice] `[auto] NeutralToDrive=smart` picks the lowest gear under 90% rpm. `first` is ikt. |
| Auto logic in N (2.4) | Skipped | [Choice] Not run in N, so N stays N. ikt runs it and can leave N by itself (likely an ikt bug). |
| Skid test (2.10) | Different | [GTA VI] No wheel slip vector is known; each driven wheel's slip is measured against its own contact velocity. Lock exclusion is ikt's (`[auto] SkidLockExclude=1`, new default). |
| Evaluation rate | Different | [GTA VI] The rules are ikt's, but they are decided at the ~19 Hz tick and the waits use the wall clock. |
| Shift execution (2.14) | Different | As the manual: cut and blip at 19 Hz unless `PhysicsThrottle=1`, blip never lowers your pedal, no upgrade factor [GTA VI]. |
| P/R/N/D buttons (1.26, 2.5) | Different | [Setup] `[gearbox] AutoSelectLatch=1` (default) keeps P on with spring-back buttons; 0 is ikt's gated selector. A D press while in D keeps the gear (ikt drops to 1st) [Choice]. |
| Paddles during a shift (2.2) | Different | [Choice] Edge cases: D -> N only from 1st and N -> R only from N on 1st (as ikt), but a press into N or R cancels a running shift, where ikt lets it finish. |
| Tuning ranges (2.22) | Different | [Choice] The menu uses ikt's ranges; the ini accepts wider values (EcoRate at least 0.01). |
| CVT paddle stepping (2.6) | Blocked | [GTA VI] No CVT flag. |

Same as ikt (12): remembered throttle and EcoRate (2.7), engine load (2.8), upshift rule (2.9), downshift rule (2.11), kickdown search (2.12), wait times (2.13), braking and coasting (2.19), clutch ignored (2.20), no stall/damage/lock (2.21), readouts (2.23: `[debug] HudAuto`, drive-log columns), HUD (2.24), hunting after a downshift (2.25).
MozaVI-only extras for your braking issue, all off by default so the logic stays ikt's: `[auto] BrakeClearsHang`, `BrakeHangRate`, `CoastDownshiftRPM`, `DownshiftHoldMult`, `KickdownMargin` (Automatic page).
Counts: Same 12, Different 8, Skipped 1, Blocked 1.

#### ATCU (`[auto] UsingATCU=1`, Automatic: ATCU shift logic)

| Feature | Status | Why, and the setting for ikt's behaviour |
|---|---|---|
| Shift point cap (2.16) | Different | [GTA VI] Nobody has seen a GTA VI engine reach the very top in gear, so `[auto] AtcuRpmCap=0.97` caps the shift point and rpm at or above 0.99 counts as reached. `AtcuRpmCap=1.0` is ikt. |
| Evaluation rate | Different | [GTA VI] ~19 Hz tick. |
| Skid test | Different | [GTA VI] As the load logic, with ikt's ATCU threshold 3.5. |
| Selection, N -> D, P/R/N/D, paddles | Different | Shared with the load logic above. |
| CVT | Blocked | [GTA VI] No CVT flag. |

Same as ikt (4): shift points from gear spacing (2.15), upshift index (2.16, apart from the cap), one-gear downshifts and the stop rule (2.17), the switch per car (2.18).
Counts: Same 4, Different 4, Blocked 1.

#### The game's gearbox, or MT off

MozaVI has two ways to let the game shift: MT off (`[gearbox] Enable=0`, ikt's MT off), and its "automatic (game)" (`IktAutomatic=0`, or `StartMode=game`), which ikt does not have.

| Feature | Status | Why, and the setting for ikt's behaviour |
|---|---|---|
| The game's automatic as a mode (2.1) | Different | [Choice] Bridge.cs heritage. `IktAutomatic=1` makes the automatic ikt's. |
| Pedals | Different | [Choice] Bridge.cs's stop-then-brake reverse and shaping (`[pedals] Mode=ikt` for ikt's shape). |
| HUD with MT off | Different | [Choice] MozaVI's HUD stays on (mode in blue); ikt hides it unless AlwaysHUD. `[hud] Enable=0` hides it always. |
| Throttle start (3.3, 8.46) | Same | Works with the clutch (pedal, button or key); there is no N here. |

Same as ikt (5): the game shifts; assists (ABS, TCS, ESC, LSD, AWD), cruise and the speed limiter keep working; steering and FFB as set; the MT toggle; throttle start.
Counts: Same 5, Different 3, Blocked 0.

### Status per feature

Numbers are the feature numbers of sections 1-10. "=" points to the row with the details.

#### 1. Manual shifting

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 1.1 | Gearbox takeover, gear and clutch write | Different | `[gearbox] Enable` (Settings) | [GTA VI] Range pinning in a hook every physics step, your car only; released after 400 ms without app input [Setup]. |
| 1.2 | Shift sequence and auto-clutch curve | Same | - | Timed by the wall clock [GTA VI]; the curve is ikt's. |
| 1.3 | Shift time, ClutchRateMult, upgrade | Different | `[gearbox] ClutchRateMult` (Gearbox: Shift speed, 0.05..20) | [GTA VI] No upgrade factor; one clutch rate plus a global downshift factor. |
| 1.4 | Queueing, mode change mid-shift | Same | - | Only a switch to or from the game's gearbox ends the shift (in its target gear). |
| 1.5 | Sequential paddles R-N-1..top | Different | paddles; `[keys] ShiftUp, ShiftDown`; `[controller] ShiftUp, ShiftDown` | [Setup] Ups before downs inside one tick. Two presses per tick and the combo are fixed. |
| 1.6 | Sequential N | Different | `[gearbox] DefaultNeutral` (Gearbox: Start in neutral) | [GTA VI] Effective ratio 0 instead of a negative clutch and fake revs. Telemetry has `neutral`. |
| 1.7 | Clutch pedal to game clutch | Different | `[gearbox] ClutchPedal`, `ClutchThreshold` (Gearbox) | [GTA VI] No 0.6 floor or fake revs (GTA V workarounds). Ignored in ikt's automatic as ikt. |
| 1.8 | Start state | Different | `DefaultNeutral`, `NeutralOnEnableInR` (Gearbox) | [Choice] MT on takes the game's gear, N in R; `NeutralOnEnableInR=0` for ikt. No CVT exception [GTA VI]. |
| 1.9 | ClutchShiftingS | Same | `[gearbox] ClutchShiftS=0` (Gearbox: Clutch needed to shift) | - |
| 1.10 | DownshiftProtect | Different | `[gearbox] DownshiftProtect`, `IktSpeedEstimate`; `[hud] DsProtStyle` | [Choice] Own speed estimate and "TOO FAST" by default; no beep [GTA VI]. |
| 1.11 | UpshiftCut | Different | `[gearbox] UpshiftCut`; `[pedals] PhysicsThrottle` (Pedals and extras) | [GTA VI] 19 Hz unless PhysicsThrottle=1 (live RE check). |
| 1.12 | DownshiftBlip | Different | `[gearbox] DownshiftBlip`; `[pedals] PhysicsThrottle, BlipMode` | [Choice] Never lowers your pedal; [GTA VI] 19 Hz unless PhysicsThrottle=1. `BlipMode=match` is a MozaVI extra. |
| 1.13 | AutoGear1 | Same | `[gearbox] AutoGear1` (Gearbox: Back to 1st when stopped) | - |
| 1.14 | Shift-mode switch | Different | `[buttons] ShiftMode`, `[gearbox] BothPaddlesMode`, `HPattern`, `[keys] ToggleH` | [Choice] Toggle manual and automatic; H is a setting. |
| 1.15 | MT on/off | Same | `[buttons] Toggle` (hold), `[keys] Toggle`, Settings: Manual transmission | Driver's seat only (fixed). Off also restarts a stalled engine [Choice]. |
| 1.16 | H-pattern | Different | `[gearbox] HPattern, HPatternLatch, HPatternClutch`; `[buttons] HGear1..HGear10, HReverse` (H-pattern shifter) | [Setup] Wheelbase buttons only; latch and shift-clutch options for spring-back buttons and no clutch pedal. |
| 1.17 | H engagement check, miss-shift | Different | `[gearbox] ClutchShiftH, RPMTolerance`; `[engine] MisshiftDamage` | [Setup] Never misses with AutoClutch and no pedal; damage default 20 [Choice]. |
| 1.18 | H keyboard keys | Same | `[keys] HR, H1..H10, HN`; `[gearbox] HPatternKeyboard` (Keyboard and input) | Needs `[keys] Enable=1`. |
| 1.19 | Gear rattle | Blocked | - | [GTA VI] No sound native. |
| 1.20 | Over-rev damage | Different | `[engine] EngineDamage, RPMDamage` (Engine) | [GTA VI] Per second, default 0. |
| 1.21 | Engine lock | Different | `[engine] EngineLocking` (Engine: Engine lock) | [GTA VI] Brake torque in the brake-pass hook. |
| 1.22 | In-gear limiter | Different | `[engine] InGearLimiter, FinalGearRPMLimit` (Engine) | [Choice] Off by default; ikt's is always on. |
| 1.23 | Stalling per mode | Same | `[gearbox] Stall, StallH` (Gearbox, H-pattern shifter) | - |
| 1.24 | CVT, electric, no-clutch | Different | `[gearbox] ElectricStock` (Gearbox: Electric cars: single speed) | Electric: as ikt (no clutch, stall, creep, limiter, damage, H check); the game's single-speed drive. [GTA VI] CVT: no flag yet. |
| 1.25 | Automatic R/N/D on paddles | Different | `[auto] NeutralToDrive` (Automatic) | [Choice] smart; `first` for ikt. |
| 1.26 | P/R/N/D buttons | Different | `[gearbox] UseShifterForAuto, AutoSelectLatch`; `[buttons] AutoPark, AutoReverse, AutoNeutral, AutoDrive` (P / R / N / D buttons) | [Setup] P latches by default; `AutoSelectLatch=0` for ikt. |
| 1.27 | MT API | Different | MozaVI-API.h; `[hud] ShiftHint` (HUD: Shift hint arrow) | [GTA VI] Vehicle as a 16-byte reference; no AI ignore list or steering animation. |
| 1.28 | Controller shifting extras | Same | `[controller] Enable, HoldTimeMs, MaxTapTimeMs, IgnoreShiftsUI` (Controller) | Ported in batch 3; the game still sees the pad presses [GTA VI]. |
| 1.29 | Full-clutch disconnect | Different | `[gearbox] FullClutchDisconnect=1` (Gearbox: Full clutch disconnects) | [GTA VI] Ratio 0, not a negative clutch. Default changed to ikt's. |
| 1.30 | SimpleBike | Different | `[gearbox] SimpleBike` (Gameplay assists: Simple bikes) | [GTA VI] Bike = two wheels. |
| 1.31 | Per-vehicle shift settings | Different | `MozaVI-Vehicles\*.ini` (Car files) | [GTA VI] By model only; no plate native. |

#### 2. Automatic gearbox

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 2.1 | How the automatic is selected | Different | `[gearbox] IktAutomatic, StartMode` (Settings) | [Choice] Manual and automatic toggle; the game's automatic as an option. |
| 2.2 | R/N/D on the paddles | Different | paddles | [Choice] Edge cases during a running shift. |
| 2.3 | N -> D while rolling | Different | `[auto] NeutralToDrive` (Automatic: N to D while rolling) | [Choice] smart; `first` for ikt. |
| 2.4 | Auto logic while in N | Skipped | - | [Choice] N stays N. |
| 2.5 | P/R/N/D buttons | Different | = 1.26 | [Setup] P latches by default. |
| 2.6 | CVT paddle stepping | Blocked | - | [GTA VI] No CVT flag. |
| 2.7 | ThrottleHang, EcoRate | Same | `[auto] EcoRate` (Automatic: Eco rate, 0.01..0.50) | ini floor 0.01 (fixed). |
| 2.8 | Engine load | Same | - | rpm rebuilt from engine speed [GTA VI]. |
| 2.9 | Upshift rule | Same | `[auto] UpshiftLoad, NextGearMinRPM` | At 19 Hz [GTA VI]. |
| 2.10 | Skid detection | Different | `[auto] SkidLockExclude=1` (Automatic: Skid test as ikt) | [GTA VI] Slip against contact velocity; lock exclusion as ikt (new default). |
| 2.11 | Downshift rule | Same | `[auto] DownshiftLoad, CurrGearMinRPM` | ikt's menu ranges now. |
| 2.12 | Kickdown target | Same | `[auto] KickdownMargin=0.9` (Automatic: Kickdown max rpm) | 0.9 is ikt's. |
| 2.13 | Shift wait times | Same | `[auto] UpshiftTimeoutMult, DownshiftTimeoutMult` | Wall clock [GTA VI]. |
| 2.14 | How automatic shifts run | Different | = 1.11, 1.12 | [GTA VI] No upgrade factor; cut and blip at 19 Hz by default. |
| 2.15 | ATCU shift points | Same | `[auto] UsingATCU` (Automatic: ATCU shift logic) | - |
| 2.16 | ATCU upshift | Different | `[auto] AtcuRpmCap=0.97` (Automatic: ATCU top shift rpm) | [GTA VI] Engine top in gear unconfirmed; 1.0 for ikt. |
| 2.17 | ATCU downshift | Same | `[auto] UsingATCU` | - |
| 2.18 | ATCU switch and settings | Same | `[auto] UsingATCU` (global or per car file) | - |
| 2.19 | Braking and coasting | Same | extras: `[auto] BrakeClearsHang, BrakeHangRate, CoastDownshiftRPM` | Extras off by default. |
| 2.20 | Clutch ignored in the automatic | Same | - | Fixed in batch 0. |
| 2.21 | What does not run in the automatic | Same | - | Damage and lock are gated off too. |
| 2.22 | Tuning defaults and ranges | Different | Automatic page | [Choice] Menu ranges ikt's; ini wider. |
| 2.23 | Debug readouts | Same | `[debug] HudAuto` (Automatic or Developer: Show automatic readout); `[debug] DriveLog` | Drive log has engine_load, up_req, dn_req, atcu_up, atcu_dn, skid_slip, skid_limit. |
| 2.24 | HUD in the automatic | Same | - | - |
| 2.25 | Gear hunting after a downshift | Same | extra: `[auto] DownshiftHoldMult=0` | ikt's design; the extra is off. |

#### 3. Engine, clutch and pedals

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 3.1 | Stalling (and stall jolt) | Different | `[gearbox] Stall, StallingRPM, StallingRate, StallingSlip` (Gearbox); `[ffb] StallJolt` (Engine) | [Choice] Jolt off by default (1 for ikt); rpm scale rebuilt [GTA VI]. |
| 3.2 | Push start | Same | `[engine] PushStartReverse=1, PushStartNeedsStall=0` (Engine) | - |
| 3.3 | Throttle start | Same | `[gearbox] ThrottleStart` (Gearbox) | Fixed: clutch button or key, automatic, MT off. |
| 3.4 | Engine on/off button | Same | `[buttons] Engine`, `[keys] Engine`, `[controller] Engine` | - |
| 3.5 | DisableAutostart, LeaveEngineRunning | Same | `[engine] DisableAutostart, LeaveEngineRunning` (Engine) | Uses GET_VEHICLE_PED_IS_ENTERING (ikt's native is missing) [GTA VI]; not checked in game. |
| 3.6 | Starting animation | Blocked | - | [GTA VI] No TASK_PLAY_ANIM or clip found. |
| 3.7 | Creep | Same | `[gearbox] Creep, CreepIdleThrottle, CreepIdleRPM, CreepADZ` (Gearbox) | Fixed in batch 0. Injected at 19 Hz [GTA VI]. |
| 3.8 | Engine braking | Different | `[gearbox] EngineBrake, EngineBrakePower, EngineBrakeThreshold`; `[engine] EngineBrakeMode` | [Choice] Brake input by default; `wheel` closer to ikt. Gates as ikt. |
| 3.9 | Engine damage | Different | = 1.20 | [GTA VI] Per second. |
| 3.10 | Engine lock | Different | = 1.21 | [GTA VI] Brake torque. |
| 3.11 | Clutch write | Different | = 1.29 | [GTA VI] Ratio 0. |
| 3.12 | Fake revs in N or clutch in | Different | - | [GTA VI] GTA VI revs freely by itself once the drive is cut; no rpm write is needed. |
| 3.13 | Rev limiter bounce | Different | `[gearbox] LimiterBounce`; `[engine] LimiterBounceHandbrake` (Gearbox) | [Choice] Handbrake case off by default; 1 for ikt. |
| 3.14 | In-gear rev limiter | Different | = 1.22 | [Choice] Off by default. |
| 3.15 | Throttle and brake write | Different | `[pedals] PhysicsThrottle` | [GTA VI] Pedals go in as game input at 19 Hz; only cut and blip can use the throttle hook. |
| 3.16 | Analog handbrake | Different | `[pedals] HandbrakeAnalog` (Pedals and extras) | [Choice] On/off at 55% by default; 1 for ikt. |
| 3.17 | Handbrake button | Same | `[buttons] Handbrake` (Wheel buttons) | Fixed: works with ClutchPedal=0. |
| 3.18 | Forward gear pedal logic | Different | `[pedals] IktPedalLogic` (Pedals and extras) | [Choice] Off by default. |
| 3.19 | Burnout while rolling back | Different | `[pedals] IktPedalLogic=1` | [GTA VI] Driven wheels get no brake and twice the game's drive in the brake-pass hook (ikt writes 2x the handling drive force) (live RE check). |
| 3.20 | Reverse gear pedal logic | Different | `[pedals] IktPedalLogic` | [Choice] Off by default. |
| 3.21 | Pedal shape | Different | `[pedals] Mode, ThrottleGamma, ThrottleADZ, BrakeGamma, BrakeADZ` | [Choice] Bridge.cs by default; `Mode=ikt`. |
| 3.22 | Hill gravity | Same | `[misc] HillGravity` (Pedals and extras, Gameplay assists) | - |
| 3.23 | Look back when reversing | Same | `[misc] AutoLookBack` | - |
| 3.24 | Clutch needed to shift | Same | = 1.9 | - |
| 3.25 | Keyboard and pad reverse | Skipped | - | [Choice] No separate brake-to-reverse for the keyboard or pad; with `[input] AutoDetect` they use the same pedal logic as the wheel. |
| 3.26 | Clutch button | Same | `[buttons] Clutch` (Wheel buttons) | - |
| 3.27 | SimpleBike | Different | = 1.30 | [GTA VI] |
| 3.28 | Cars without a clutch | Different | = 1.24 | Electric cars skip the clutch (2026-12-16). [GTA VI] No general no-clutch flag. |
| 3.29 | Brake lights while entering | Blocked | - | [GTA VI] No brake-light native. |
| 3.30 | Gear rattle sound | Blocked | - | [GTA VI] No sound native. |

#### 4. Driving assists

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 4.1 | ABS | Different | `[assists] ABS, ABSNearLock=1` (Driving assists) | [Choice] Near-locked wheels count (a sliding GTA VI wheel seldom reads exactly 0); `ABSNearLock=0` for ikt. Steps aside on handbrake and burnout as ikt. Brake sign (live RE check). |
| 4.2 | ABS filter | Same | `[assists] ABSFilter` | - |
| 4.3 | ABS lamp flash on the car | Blocked | - | [GTA VI] No brake-light write. |
| 4.4 | TCS by braking | Different | `[assists] TCSMode=0, TCSBrakeMult, TCSBrakeAllWheels` | [Choice] Driven wheels only; `TCSBrakeAllWheels=1` for ikt. Clamp fixed. |
| 4.5 | TCS by cutting throttle | Different | `[assists] TCSMode=1, TCSCutPath` | [Choice] Scales the spinning wheels' drive; `TCSCutPath=hook` cuts the engine throttle as ikt (live RE check). |
| 4.6 | ESP oversteer | Different | `[assists] ESP, ESPOver*` (Stability control) | [GTA VI] Tyre grip angle: each tyre's peak slip angle from the game's tyre model (`ESPLateralGame=1`, 2026-12-16), `ESPLateralOpt` as the fallback; wheel places from bones (native unchecked). Brake: a share of the car's own full brake on that wheel (learnt when the driver brakes; the lock torque until then), and none on a wheel it is locking, as the game's ABS has already run when it is added (ikt's goes in before GTA V's ABS). |
| 4.7 | ESP understeer | Different | `[assists] ESPUnder*` | [GTA VI] Same as 4.6. |
| 4.8 | LSD | Different | `[assists] LSD, LSDViscosity, LSDScale` (Limited-slip differential) | [GTA VI] Moves drive between the wheels; ikt's negative brake does not work in GTA VI. |
| 4.9 | How assists combine | Same | - | ESP, then TCS, then ABS, as ikt. |
| 4.10 | Assists and the handbrake | Different | = 3.16 | [Choice] |
| 4.11 | Assist toggle buttons | Same | `[buttons] ToggleABS, ToggleTCS, ToggleESP, ToggleLSD, CycleAssists`; `[keys]` same (Wheel buttons: assists) | LSD button is extra. |
| 4.12 | Dashboard lamps | Same | `[hud] LampList` (HUD: Lamp row as ikt) | ABS, TCS, ESC, LSD, BRK, LC. |
| 4.13 | Launch control | Different | `[assists] LaunchControl, LaunchControlRPM, LaunchControlSlipMin/Max, LaunchControlIktSum` (Launch control) | [Choice] RPM 0.65 (ikt 0.625); ikt's slip-sum quirk off (`LaunchControlIktSum=1` for ikt). |
| 4.14 | Launch control HUD | Same | - | LC lamp. |
| 4.15 | Cruise: holding speed | Different | `[cruise] CruiseIkt` (Cruise control: Start as ikt) | [Choice] Starts from your pedal, speed gates; 1 for ikt. |
| 4.16 | Cruise: set speed | Different | `[cruise] CruiseFromCurrent, CruiseSpeed, CruiseResume` | [Choice] Current speed; `CruiseFromCurrent=0` for ikt's stored 36 m/s. |
| 4.17 | Cruise: turning off | Same | - | Fixed: clutch 0.25, clutch pedal or button only. |
| 4.18 | Adaptive cruise | Different | `[cruise] Adaptive, CruiseAdaptiveFixRay` and distances (Cruise control) | [Choice] Rays point ahead (fixes ikt's ray); `CruiseAdaptiveFixRay=0` for ikt. Probe answers a tick later [GTA VI]. |
| 4.19 | Speed limiter | Same | `[assists] SpeedLimiter, SpeedLimit` | Fixed in batch 0. |
| 4.20 | Where the assist throttle goes | Different | - | [GTA VI] Cruise, limiter and creep use the injected pedal at 19 Hz. |
| 4.21 | AWD traction | Different | `[assists] AWD, AWDUseTraction, AWDTractionLoss*` (Adaptive AWD) | [GTA VI] Drive torque moved between axles each step; the drive-bias field is unknown. |
| 4.22 | AWD over/understeer | Different | `[assists] AWDUseOversteer, AWDUseUndersteer` and angles | [GTA VI] As 4.21. |
| 4.23 | AWD custom split | Different | `[assists] AWDUseCustomBaseBias, AWDCustomBaseBias, AWDBiasAtMaxTransfer` | [GTA VI] As 4.21. ikt's manual AWD keys are not read (ikt switched that mode off). |
| 4.24 | AWD gauge | Different | `[debug] AWDInfo` (Adaptive AWD: Show AWD on screen) | [Choice] Text, no gauge texture. |
| 4.25 | Per-vehicle assists | Same | Car files | - |
| 4.26 | BRK lamp | Same | `[hud] BrkLamp` (HUD: BRK lamp) | - |
| 4.27 | Cruise menu page | Same | Cruise control page (Active row, `[cruise] MaxAccel=4`) | - |
| 4.28 | LSD status, launch help | Same | Limited-slip differential and Launch control pages | - |

#### 5. Steering and force feedback

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 5.1 | Steering ratio and soft lock | Different | `[steering] Mode, SoftLockCar, SoftLockBike, SoftLockBoat, AngleMax, WheelRange` (Steering) | [Choice] Bridge.cs mapping by default; `Mode=ikt` for ikt. |
| 5.2 | Steering gamma and deadzone | App side | MOZA app; `[steering] Gamma` in ikt mode | - |
| 5.3 | Steering anti-deadzone | Different | `[steering] AntiDeadzone` (Steering, Pedals and extras) | [Choice] 0 by default; ikt's is 0.25. |
| 5.4 | Steering multiplier | Same | `[steering] SteeringMult` | ikt mode only. |
| 5.5 | Taking over steering | Same | - | Through the wheel-steer hook. |
| 5.6 | Steering with the engine off | Different | `[steering] EngineOffSteer` (Steering) | [Choice] Off by default (live RE check). |
| 5.7 | Reset on vehicle change | Same | - | - |
| 5.8 | SAT | Different | `[ffb] Model=ikt` or the app's "Force feedback model" card | [GTA VI] Since 2026-12-16 (FFB packet v3): the game's own slip angle, peak slip angle and tyre grip (app "Tyre data"; ikt's body-motion slip as an option), or the game's lateral tyre force x a pneumatic trail; wet grip unknown (1); rest load learnt per car. |
| 5.9 | SAT response curve | Same | app ikt settings | Includes ikt's clamp quirk. |
| 5.10 | Long-slip effect | Same | app ikt settings | - |
| 5.11 | Speed weighting | Same | app ikt settings | - |
| 5.12 | Burst tyre effect | Same | - | Tyre indices taken as GTA V's (not checked). |
| 5.13 | Road detail | Different | app ikt settings | [GTA VI] Averaged over 19 Hz packets. |
| 5.14 | Damper | Same | app ikt settings | Played as a DirectInput friction effect, as ikt. |
| 5.15 | Soft lock force | Different | `[steering] Mode=ikt` | [Setup] ffb-host adds it from the live rim; none with bridge steering. |
| 5.16 | Collision effect | Different | app ikt settings | [GTA VI] g from a 52 ms velocity change x 60. |
| 5.17 | Stall jolt | Different | `[ffb] StallJolt` | [Choice] Off by default; both app models play it. |
| 5.18 | FFB with other inputs | Same | `[controller] WheelFfbOff=1` | Wheel released while the pad or keyboard drives. |
| 5.19 | FFB in water | Different | app (domain boat) | [GTA VI] Amphibious and hovering vehicles cannot be told apart; water settings fixed at ikt's defaults (no UI yet) [Choice]. |
| 5.20 | AntiDeadForce | Same | app ikt settings | - |
| 5.21 | Force LUT | Same | app ikt settings (LUT file) | - |
| 5.22 | FFB gains | App side | app | - |
| 5.23 | Per-vehicle steering | Same | Car files (`[steering]` keys) | - |
| 5.24 | Custom pad steering | Same | `[controller] Steering=ikt, SteerTime, CenterTime, Gamma, SteeringReduction, SteeringMult` (Controller) | - |
| 5.25 | Countersteer assist | Same | `[controller] CountersteerMult, CountersteerLimit` | - |
| 5.26 | Mouse steering | Skipped | - | [Setup] Wheel setup. |
| 5.27 | Steering wheel bone rotation | Blocked | - | [GTA VI] No bone write. |
| 5.28 | Driver hand sync | Blocked | - | [GTA VI] As 5.27. |
| 5.29 | FFB debug display | Same | app "Live (ikt)" card | - |
| 5.30 | Logitech LEDs | N/A | - | [Setup] MOZA hardware. |
| 5.31 | How force gets to the wheel | Different | `[ffb] Model, PacketPort=29758` | [Setup] The app computes the force and ffb-host plays it. The packet goes to UDP 29758, the port where ffb-host already sends its axis feed to the app; the app tells them apart by the first bytes ("MZFB" or "{"). |
| 5.32 | Which vehicles get FFB | Different | `[steering] IktDomains` (Gameplay assists: ikt vehicle types) | [Choice] Off by default. |
| 5.33 | Which input steers | Different | `[input] AutoDetect` (Keyboard and input) | [Choice] Off by default. |
| 5.34 | Blocking arcade controls | Blocked | - | [GTA VI] ViceHook reports DISABLE_CONTROL_ACTION "not in this game build", and one call would last one frame against the 19 Hz tick anyway. Needs larp's button claim (G-096). |
| 5.35 | Reset on pause | App side | - | - |
| 5.36 | FFB device setup | App side | - | - |

#### 6. Input and bindings

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 6.1 | Last-used input detection | Different | `[input] AutoDetect`, `WheelWakeSteer=20`, `WheelWakeButtons=1` (Keyboard and input) | [Choice] Off by default; no manual "Active input" selector. ikt takes the wheel back only on a pedal past half; MozaVI also does on a 20 deg rim turn (only while the wheel's FFB is let go) or any wheel button or paddle press (not the menu's). Set both to Off for ikt. The wheel's FFB stops while another input drives, in both app models. `[input] OtherInputStock=1` (default): a controller without the Controller layer, or the keyboard without Keyboard keys, drives the stock game (its gearbox, reverse and pedals; MozaVI steps aside as with MT off), and the wheel then carries on in the game's gear; ikt keeps its gearbox for every input (0). Wheel priority (MozaVI's own; ikt switches on any trigger or W / S at once), so a controller can aim and shoot from the car while the wheel drives: `[input] PadNeedsStick=1` (default): while the wheel drives, the pad takes over only with its left stick past ~37% plus a trigger; `[input] WheelPriorityMs=3000`: W / S (and, with PadNeedsStick 0, a trigger alone) wait that long after the last wheel pedal, paddle, button or cruise on; keys or triggers held when the wheel takes back are ignored until let go. |
| 6.2 | How bindings are set | Different | menu learn rows (Wheel buttons pages) | [Setup] Buttons by MOZA diagram number from the app; keys are typed in the ini. |
| 6.3 | Shift buttons | Same | paddles, `[keys] ShiftUp/ShiftDown`, `[controller]` | Combo fixed. |
| 6.4 | Keyboard controls | Same | `[keys] Enable` and ikt's key names (Keyboard and input) | Only while the game window is in front, as ikt. |
| 6.5 | Controller tap/hold | Different | `[controller] Enable` (Controller) | [GTA VI] The game still gets the bound pad presses (no button claim, G-096). |
| 6.6 | Controller analog clutch/throttle | Same | `[controller] Clutch` | - |
| 6.7 | Clutch sources | Same | pedal, `[buttons] Clutch`, `[keys] Clutch`, `[controller] Clutch` | - |
| 6.8 | Handbrake sources | Different | third pedal, `[buttons] Handbrake` | [Choice] No MozaVI handbrake key; the game's own handbrake key works. |
| 6.9 | Engine button | Same | = 3.4 | - |
| 6.10 | Toggle MT button | Same | = 1.15 | - |
| 6.11 | Shift mode button | Different | = 1.14 | [Choice] |
| 6.12 | H-pattern shifter | Different | = 1.16 | [Setup] |
| 6.13 | P/R/N/D buttons | Different | = 1.26 | [Setup] |
| 6.14 | Indicators | Different | `[buttons] IndicatorSelfCancel` (Wheel buttons: car) | [Choice] Off by default; the indicator buttons are the app's (21, 34) [Setup]. |
| 6.15 | Horn | Same | `[buttons] Horn` | Game control not checked in game. |
| 6.16 | Lights | Different | `[buttons] Lights` | [GTA VI] Lights only; high beams and flash have no known control. |
| 6.17 | Look and camera | Same | `[buttons] LookBack, LookLeft, LookRight, Camera` | - |
| 6.18 | Auto look-back | Same | = 3.23 | - |
| 6.19 | Radio | Different | `[buttons] RadioNext, RadioPrev` | [GTA VI] Radio off has no known control. |
| 6.20 | Assist toggles | Same | = 4.11 | - |
| 6.21 | Cruise buttons | Same | `[buttons] Cruise, CruiseUp, CruiseDown`; `[keys] ToggleCC, CCInc, CCDec` | - |
| 6.22 | Button sends a key | Same | `[keys] Button1..Button64` | One key per button, as ikt. |
| 6.23 | Axis calibration | App side | - | - |
| 6.24 | Steering deadzone | App side | - | - |
| 6.25 | Pedal gamma | Different | = 3.21 | [Choice] |
| 6.26 | Pedal mapping | Blocked | - | [GTA VI] ThrottleP/BrakeP fields and the brake-light native not found; pedals go in as game input. |
| 6.27 | Wheel plug in/out | App side | - | - |
| 6.28 | RPM LEDs | Blocked | - | [Setup] No known way for the app to light the MOZA rim's LEDs. MozaVI already sends `engineRpm` and `redline`. |
| 6.29 | Stop pad shake | Same | `[input] StopPadShake` (Wheel buttons: car) | - |
| 6.30 | Menu shortcut | Same | `[menu] CheatString` | - |

#### 7. HUD, telemetry and NPC features

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 7.1 | When the HUD shows | Different | `[hud] Always=1` (HUD: HUD in every vehicle) | [Choice] Every vehicle by default; 0 for ikt. |
| 7.2 | Gear display, top gear colour | Different | `[hud] TopGearColor` (HUD) | [Choice] Empty keeps the old colour; `255,63,63` for ikt. |
| 7.3 | Shift mode display | Same | - | MANUAL, H-PATTERN, AUTO (dash) or ikt's letters (ikt style). |
| 7.4 | Speedometer | Different | `[hud] Speedo, SpeedoUseDrivetrain=0` (HUD: Speed unit, Speed from the wheels) | [GTA VI] No dash-speed field. 0 (default) is the body speed MozaVI always showed; 1 is ikt's driven-wheel speed. |
| 7.5 | RPM bar colours | Different | `[hud] RpmColors` (HUD) | [Choice] `ikt` for ikt. |
| 7.6 | HUD styling | Different | `[hud] Style` and positions (HUD) | [Choice] Dash dial by default; `Style=ikt` for ikt's text HUD. |
| 7.7 | Dashboard lamps | Same | = 4.12 | - |
| 7.8 | Downshift protection notice | Different | `[hud] DsProtStyle` (HUD: Downshift refused) | [Choice] `flash` for ikt. |
| 7.9 | Wheel and pedal display | Same | `[hud] WheelPedalDisplay`, places (HUD) | - |
| 7.10 | FFB bar | Same | app "Live (ikt)" card | - |
| 7.11 | Mouse steering bar | Skipped | - | [Setup] |
| 7.12 | DashHook gauges | Blocked | - | [GTA VI] No dashboard hook. |
| 7.13 | SimHub UDP | Different | `[telemetry] Codemasters, Port=20777` (Developer: SimHub telemetry) | [Choice] Only to 127.0.0.1. |
| 7.14 | Notification mechanism | Different | `[hud] NotifyLevel` | [GTA VI] ViceHook's on-screen notice, not the game's feed. |
| 7.15 | Notification list | Same | - | - |
| 7.16 | Timers | Same | `[timers] Enable, Timer0Unit...` (Developer: Speed timers) | - |
| 7.17 | Debug info | Same | Developer page | - |
| 7.18 | Gearing info | Same | `[debug] GearingInfo` | - |
| 7.19 | Per-wheel info | Different | `[debug] WheelInfo` | [Choice] A text list, not drawn over each wheel. |
| 7.20 | Surface display | Different | `[debug] SurfacesKey, SurfaceSettle=2` | [GTA VI] Probes under the car instead of each wheel's material; settle stops the flicker. |
| 7.21 | G-force display | Same | `[debug] GForce` and places | - |
| 7.22 | NPC gearbox | Skipped | - | [Choice] MozaVI does not drive other cars' gearboxes. |
| 7.23 | NPC brake lights | N/A | - | [GTA VI] No brake-light native. |
| 7.24 | Assists only for the driver | Same | - | Fixed in batch 0. |
| 7.25 | NPC info overlay | Different | `[debug] NpcInfo, NpcInfoRange` (Developer: Other cars' info) | [Choice] Cars on screen, not a cone ahead; no NPC pedals [GTA VI]. Car list native and its memory (live RE check). |
| 7.26 | Dashboard style | Different | `[hud] Style, Icons` | [Choice] Own overlay. |
| 7.27 | Update check notice | Skipped | - | [Choice] |
| 7.28 | Hide HUD when not playing | Different | `[misc] PlayerCheck` (Gameplay assists: Pause when not playing) | [GTA VI] No cutscene or player-control native; IS_PLAYER_PLAYING stands in. Off by default [Choice]. |
| 7.29 | FFB debug | App side | - | - |
| 7.30 | AWD debug | Same | `[debug] AWDInfo` | - |
| 7.31 | Texture icons | Same | `[hud] Icons` (HUD: Icons from PNG files) | User-supplied PNGs. |

#### 8. Menu, settings and main loop

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 8.1 | Start-up checks | N/A | - | [GTA VI] One game version; hooks checked at load. |
| 8.2 | Mod folder | N/A | - | MozaVI.ini beside the plugin. |
| 8.3 | Settings files | Different | MozaVI.ini, MozaVI-Vehicles | [Choice] One ini instead of three. |
| 8.4 | When settings are saved | Same | - | Each menu change is saved at once. |
| 8.5 | Menu | Different | `[menu] Key` (F11) | [GTA VI] Own overlay menu; game menu drawing not verified. |
| 8.6 | Shifting blocked in menus or on the phone | Different | `[gearbox] IgnoreShiftsUI` (Gameplay assists); `[controller] IgnoreShiftsUI=1` (Controller) | [Choice] ikt's switch covers controller taps only (that is `[controller] IgnoreShiftsUI`); the `[gearbox]` key is MozaVI's extension to the paddles, off. |
| 8.7 | Status rows | Same | Settings page | - |
| 8.8 | Enable MT | Different | = 1.8 | [Choice] |
| 8.9 | Gearbox selector | Different | = 2.1, 1.14 | [Choice] |
| 8.10 | Active input selector | App side | = 6.1 | - |
| 8.11 | Features page | Same | Gearbox, Engine pages | - |
| 8.12 | Finetuning page | Same | Gearbox: Clutch bite point | Fixed in batch 0. |
| 8.13 | Shifting options page | Same | Gearbox page | - |
| 8.14 | Automatic finetuning page | Same | Automatic page | - |
| 8.15 | Gameplay assists page | Same | Gameplay assists page | - |
| 8.16 | Misc page | Different | Gameplay assists, Developer pages | [Choice] Rows spread over those pages; no update check. |
| 8.17 | Controls tree | App side | - | - |
| 8.18 | Assists tree | Same | Driving assists and its sub-pages | - |
| 8.19 | HUD tree | Same | HUD page | - |
| 8.20 | Developer page | Same | Developer page | - |
| 8.21 | Update checker | Skipped | - | [Choice] |
| 8.22 | Per-vehicle config files | Different | Car files | [GTA VI] No plate native. |
| 8.23 | Per-vehicle inheritance | Same | - | - |
| 8.24 | Per-vehicle menu | Same | Car files page | - |
| 8.25 | TrainerV | Skipped | - | [Choice] |
| 8.26 | DashHook and other mod hooks | N/A | - | - |
| 8.27 | Unload | Same | - | - |
| 8.28 | NPC thread | N/A | - | - |
| 8.29 | Main loop | Different | - | [GTA VI] ~19 Hz tick plus physics hooks. |
| 8.30 | Player availability | Different | = 7.28 | [GTA VI] |
| 8.31 | Vehicle availability | Same | - | The hook's data is used only for your car (final-review fix). |
| 8.32 | Reset on vehicle change | Same | - | - |
| 8.33 | Vehicle type filter | Different | `[steering] IktDomains` | [Choice] Off by default; amphibious and hover not detected [GTA VI]. |
| 8.34 | SimpleBike | Different | = 1.30 | [GTA VI] |
| 8.35 | Electric and CVT cars | Different | `[gearbox] ElectricStock` (Gearbox: Electric cars: single speed) | [GTA VI] Electric from the game's own test (0x14542a040 on model info +0x5c: model tag 0xfa032743), since 2026-12-16; MozaVI's gearbox stands aside, the game's single-speed drive goes on. CVT still has no flag. |
| 8.36 | Pause | Same | - | Pause key or a quiet drivetrain releases the gear pin (default change). |
| 8.37 | MT toggle on foot | Same | - | Fixed. |
| 8.38 | Assist hotkeys | Same | = 4.11 | ikt's cycle order. |
| 8.39 | Engine on entering and exiting | Same | = 3.5 | - |
| 8.40 | Notifications level | Same | `[hud] NotifyLevel=1` (Developer: Notifications) | - |
| 8.41 | Keyboard bindings | Same | = 6.4 | - |
| 8.42 | Keyboard indicators | Different | = 6.14 | [Choice] |
| 8.43 | Stop pad shake | Same | = 6.29 | - |
| 8.44 | RPM LEDs | Blocked | = 6.28 | [Setup] |
| 8.45 | Menu navigation keys | Same | `[menu] Key, BackKey, X, Y, Pad, PadOpen` | - |
| 8.46 | Throttle start with MT off | Same | = 3.3 | - |

#### 9. Vehicle data and memory

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 9.1 | How car memory is reached | N/A | - | [GTA VI] Fixed offsets and hooks for 1.0.2.1. |
| 9.2 | Patches only with player control | Blocked | - | [GTA VI] No IS_PLAYER_CONTROL_ON; PlayerCheck covers most cases. |
| 9.3 | RPM read | Same | - | The eng+0xd0 factor question had no code change; confirm rpm reaches 1.0 at the limiter in game. |
| 9.4 | RPM write | Same | - | Limiter bounce. |
| 9.5 | Gear read | Same | - | - |
| 9.6 | Gear write | Same | - | By range pinning (1.1). |
| 9.7 | Gear top speeds | Same | - | - |
| 9.8 | Clutch value | Different | = 1.29 | [GTA VI] |
| 9.9 | Throttle field | Different | `[pedals] PhysicsThrottle` | [GTA VI] Throttle-shaping hook for cut and blip only (live RE check). |
| 9.10 | Turbo | Blocked | - | [GTA VI] Field not found. |
| 9.11 | Wheel spin read | Same | - | - |
| 9.12 | Engine and wheel flags | Same | - | - |
| 9.13 | Speed estimates | Different | `[gearbox] IktSpeedEstimate` (Automatic: ikt speed estimate) | [Choice] Off by default; used by downshift protection and the in-gear limiter only (shown on WheelInfo). |
| 9.14 | Suspension | Same | - | In the FFB packet. |
| 9.15 | Steering | Different | = 5.1 | [Choice] |
| 9.16 | Handling data | Different | `[debug] GearingInfo` | [GTA VI] Handling reader without the upgrade factor. |
| 9.17 | Brake write | Same | - | Brake-pass hook. |
| 9.18 | Wheel power | Same | - | Brake-pass hook (rec+0x2c). |
| 9.19 | ABS flags | Same | - | - |
| 9.20 | Handbrake | Different | = 3.16 | [Choice] |
| 9.21 | Dash speed | Blocked | - | [GTA VI] Field not found; see 7.4. |
| 9.22 | Vehicle class and type | Different | - | [GTA VI] Type from model info (+0x1dc); electric from the game's own test (0x14542a040, 2026-12-16); CVT and no-clutch flags not found. |
| 9.23 | Body acceleration | Same | - | - |
| 9.24 | Tyre contact, burst | Same | - | Tyre indices not checked. |
| 9.25 | Wheel spin write | Different | `[pedals] IktPedalLogic` | [GTA VI] No spin field is written; drive and brake in the brake-pass hook stand in (live RE check). |
| 9.26 | Light states | Different | = 6.16 | [GTA VI] |
| 9.27 | Debug readouts | Same | Developer page | - |
| 9.28 | In-gear limiter | Different | = 1.22 | [Choice] |
| 9.29 | AWD data | Different | = 4.21 | [GTA VI] |
| 9.30 | Bone writes | Blocked | - | [GTA VI] |
| 9.31 | ikt's UDP output | Different | = 7.13 | [Choice] |

#### 10. Extras

| # | ikt feature | Status | ini key (menu page) | Why |
|---|---|---|---|---|
| 10.1 | Hide the player in first person | Different | `[misc] HidePlayerInFPV` (Gameplay assists) | [GTA VI] Uses the in-car cinematic first-person camera native; ikt's view-mode native is missing. |
| 10.2 | Add-On Spawner cache | N/A | - | - |
| 10.3 | Custom first-person camera | N/A | - | Removed from ikt itself. |

#### Counts

A feature that appears in several areas is counted in each, as in "At a glance".

| Area | Features | Same | Different | Blocked | Skipped | N/A | App side |
|---|---|---|---|---|---|---|---|
| 1. Manual shifting | 31 | 8 | 21 | 2 | 0 | 0 | 0 |
| 2. Automatic | 25 | 15 | 8 | 1 | 1 | 0 | 0 |
| 3. Engine, clutch, pedals | 30 | 10 | 15 | 4 | 1 | 0 | 0 |
| 4. Driving assists | 28 | 11 | 16 | 1 | 0 | 0 | 0 |
| 5. Steering and FFB | 36 | 15 | 12 | 3 | 1 | 1 | 4 |
| 6. Input and bindings | 30 | 14 | 11 | 2 | 0 | 0 | 3 |
| 7. HUD, telemetry, NPC | 31 | 12 | 13 | 1 | 3 | 1 | 1 |
| 8. Menu, settings, main loop | 46 | 24 | 12 | 2 | 2 | 4 | 2 |
| 9. Vehicle data and memory | 31 | 14 | 11 | 5 | 0 | 1 | 0 |
| 10. Extras | 3 | 0 | 1 | 0 | 0 | 2 | 0 |
| **Total** | **291** | **123** | **120** | **21** | **8** | **9** | **10** |

Before the port the same 291 features were 28 same, 129 partial or different and 108 missing. Most of today's "Different" rows are a default kept at MozaVI's old behaviour (the ikt setting is in the row) or a GTA VI limit on how the same rule is applied.

## Why things differ

Every difference below is tagged with one of these reasons.

- **[GTA VI]: GTA VI forces it.** The game works differently, or a needed function or field is not known. Example: ikt blanks out GTA V's shift code. GTA VI has no known address for that, so MozaVI instead pins the gear by narrowing the gearbox's allowed range inside a hook.
- **[Hardware]: your hardware.** You have a MOZA R5 with paddles, no H-shifter, and a third pedal used as the handbrake. Example: AutoClutch stops the car stalling in 1st when you brake, because you have no clutch pedal to press.
- **[App]: the app owns it.** The GTAMOZA app reads the wheel and plays FFB, so that work lives there, not in MozaVI. Example: wheel calibration and steering deadzone are app settings.
- **[Choice]: MozaVI's choice.** A deliberate design decision, usually to match Bridge.cs or to be safer. Example: cruise control starts at your current speed, while ikt resumes a stored speed of 130 km/h.
- **[Bug]: a bug.** MozaVI does something wrong or misses an ikt rule by accident. Example: with a clutch pedal, the pedal still opens the clutch in ikt's automatic. ikt ignores it there.
- **[Not yet]: not ported yet.** Nothing stops it; it just has not been done. Example: ESP (stability control).

Plan words used in each entry:
- **None**: nothing to do.
- **Fix**: correct MozaVI to match ikt (or to work properly).
- **Port**: add the ikt behaviour.
- **Option**: add it as a setting that is off by default, so your current behaviour does not change.
- **Skip**: not worth it or not possible; the reason is given.
- Effort: small (an hour or two), medium (a day), large (several days), blocked (needs RE or a test first).

---

## 1. Manual shifting

### 1.1 Gearbox takeover and gear/clutch write (Same)
- **ikt:** Blanks out five pieces of GTA V gearbox code for every car (shift up, shift down, clutch drop at low rpm, clutch drop at the limiter, throttle lift during shifts). Because every car is affected, ikt has to run its own gearbox for NPC cars. Writes current gear = next gear = its held gear, and the clutch, once per tick. Default `MT_OPTIONS.Enable = true`.
- **MozaVI:** Hooks the gearbox update for your car only. Before and after each update it pins the gear (allowed max = min = engaged = wanted = held gear) and writes the clutch. In N it also sets the effective gear ratio to 0. Runs every physics step. If the app's input is older than 400 ms, or the car has no wheels, the game drives.
- **Differences and why:**
  - Range pinning instead of code patches. [GTA VI] No known shift-code addresses; as a bonus NPC cars stay stock.
  - Writes every physics step, not every tick. [GTA VI] The 19 Hz tick is too slow.
  - Honours the game's own gear limits (missions). [Choice]
  - Lets go after 400 ms without app input. [App] Input arrives over the network from the app.
- **Plan:** None.

### 1.2 Shift sequence and auto-clutch curve (Same)
- **ikt:** Shift progress p runs 0..1 over the shift time. Upshift: clutch goes in over the first 10%, gear swaps, clutch jumps to 0.8 and releases to 0 by the end. Downshift: clutch in over 10%, gear swaps, clutch held fully in until 90%, then released. A safety value above 1.25 aborts to the target gear. Game clutch = 1 - max(shift clutch, driver pedal).
- **MozaVI:** Same curve and swap point. Same formula for the clutch.
- **Differences and why:**
  - Uses the wall clock, so pausing mid-shift finishes the shift. [GTA VI] The hook runs off the script thread and has no cheap game-timer read.
  - No state enum and no 1.25 abort. [Choice] Same information; the abort cannot happen with this curve.
- **Plan:** None.

### 1.3 Shift time, ClutchRateMult, transmission upgrade (Partial)
- **ikt:** Shift time = 900 ms / rate. Rate = the car's up- or down-shift clutch rate x `SHIFT_OPTIONS.ClutchRateMult` (1.0), x 1..2 if a transmission upgrade is fitted. Menu 0.05..20.
- **MozaVI:** 900 / (car clutch rate x ClutchRateMult). Downshifts also use a global game factor. A bad rate read falls back to 250 ms. ini allows 0.05..20, menu only 0.25..4.
- **Differences and why:**
  - One clutch rate plus a global downshift factor. [GTA VI] That is GTA VI's handling layout.
  - No upgrade speed-up. [GTA VI] The vehicle-mod natives are not in the SDK.
  - Narrower menu range. [Choice]
- **Plan:** Fix (small): widen the menu to 0.05..20. Upgrade factor is blocked until a vehicle-mod read exists.

### 1.4 Shift queueing and mode changes during a shift (Same)
- **ikt:** A new shift while one is running first commits the pending gear, then starts the new one. A mode change leaves a running shift alone.
- **MozaVI:** Same queueing. But a mode switch cancels a shift that has not swapped yet (first 10%), so you stay in the old gear.
- **Differences and why:**
  - Mode switch drops an unswapped shift. [Choice] A simplification; minor.
- **Plan:** Fix (small): in the mode-change block, commit the pending gear before clearing the shift. (Turning MT on cannot hit this case, so only the mode-change block needs it.)

### 1.5 Sequential paddles: R - N - 1 - ... - top (Partial)
- **ikt:** One press per tick. Up: R goes to N; N to 1st; else the next gear if not at top. Down: 1st to N; N to R; else DownshiftProtect check, then the gear below. In R a down press does nothing; in top an up press does nothing. No speed check on N->R. Presses are judged against the held gear, so a second press inside the first 10% of a shift re-targets the same gear. `MT_OPTIONS.ShiftMode = 0` (sequential).
- **MozaVI:** Same table. The app sends press counters. Up to 4 presses per tick each way, all ups first, then all downs.
- **Differences and why:**
  - Counters instead of single presses, so a short press is never lost. [App]
  - Two presses in the same ~52 ms tick give only +1 gear. ikt at 60 fps would already have swapped and gives +2. [Bug] Caused by the slow tick.
  - Ups are processed before downs inside a tick, whatever order you pressed them. [Bug] Counters carry no order.
  - Pressing both paddles to switch mode also counts one up and one down press each, so it causes stray shifts (for example D->N in ikt's automatic). [Bug] Found by the input reviewer.
  - No CVT branch and no "clutch to shift" check. [Not yet] See 1.9 and 1.24.
- **Plan:** Fix (small): for the 2nd and later press in a tick, step from the pending target instead of the held gear. Drop paddle presses that belong to a both-paddle combo (in the app or in MozaVI). Optional later: the app sends the press order.

### 1.6 Sequential neutral and what N does (Partial)
- **ikt:** N is a flag with the gear held at 1st. In N, or with the clutch fully in, ikt writes a negative clutch value (-5 below 1 m/s, else -0.5) to fully disconnect, and fakes engine revving. Limiter bounce: in N, with the clutch fully in, or with the handbrake on, if rpm stays at 1.0 for 25 ms with throttle, rpm drops to 0.975 and throttle to 0 (gives pops). Other mods can ask "is it in N?". `GAMEPLAY_ASSISTS.DefaultNeutral = true`.
- **MozaVI:** In N the gear stays 1st, clutch 0, and effective ratio 0 after each update; GTA VI then revs freely by itself. Limiter bounce exists (`LimiterBounce=1`) but only for N or mid-shift. HUD shows N. Telemetry reports N as gear 1.
- **Differences and why:**
  - Ratio-0 write instead of negative clutch plus fake revs. [GTA VI] In GTA VI clutch 0 alone still drove the car (your test, 2026-12-10).
  - Bounce ignores the driver's clutch pedal and the handbrake. [Not yet / Bug] See 3.13.
  - Telemetry has no neutral flag. [Not yet]
- **Plan:** Port (small): bounce when `engaged < 0.05 || (manual and clutch pedal >= 0.99) || handbrake > 0.55` (handbrake part after a test). Telemetry gains `"neutral"` and `"mode"`; `gear` stays as is for Bridge.cs compatibility.

### 1.7 Driver's clutch pedal to game clutch (Partial)
- **ikt:** Normally game clutch = 1 - pedal. In 2nd and up, when not shifting, the pedal only takes the game clutch down to 0.6. With the pedal past 0.4 and throttle, ikt fakes revs. Pedal fully in: negative clutch to fully disconnect. In the automatic the pedal is ignored. "Pressed" means pedal > 0.85 (`MT_PARAMS.ClutchCatchpoint = 0.15`).
- **MozaVI:** Clutch = 1 - max(shift clutch, pedal), linear in every gear. Pedal used only with `ClutchPedal=1`. No fake revs. Still applies in ikt's automatic.
- **Differences and why:**
  - No 0.6 floor or fake revs. [GTA VI] That was a GTA V workaround. Not yet tested whether GTA VI revs with the clutch in, in 2nd and up.
  - No full disconnect when the pedal is floored. [Bug] See 1.29.
  - Pedal still works in ikt's automatic. [Bug]
- **Plan:** Fix (small): use 0 instead of the pedal while in ikt's automatic. Test 3rd gear, pedal floored, throttle. If revs do not rise, add `[gearbox] ClutchFreeRev=1` that pushes engine speed up while the clutch is open.

### 1.8 Start state: N on entry, MT on, resume (Same)
- **ikt:** On any vehicle change (re-entering counts) the box resets to N if DefaultNeutral (not on CVT). Turning MT on keeps the old held gear.
- **MozaVI:** New car or re-entry: 1st or N per DefaultNeutral. MT on: continues in the game's current gear (N if DefaultNeutral or in R). A short app hiccup resumes the held gear.
- **Differences and why:**
  - MT on uses the game's gear, not a stale one. [Choice] Avoids a sudden gear jump.
  - Hiccup resume. [App] The network link can pause.
  - No CVT exception. [GTA VI] No CVT flag known.
- **Plan:** None.

### 1.9 Clutch needed to shift sequentially (ClutchShiftingS) (Missing)
- **ikt:** When on, every paddle press is ignored unless the clutch is pressed. CVT cars are exempt (their branch runs first). Key `MT_OPTIONS.ClutchShiftingS = false`.
- **MozaVI:** Paddles always shift.
- **Differences and why:** Absent. [Not yet] Skipped earlier because you have no clutch pedal.
- **Plan:** Option (small): `[gearbox] ClutchShiftS=0`. Works with the clutch pedal or the new clutch button (3.26).

### 1.10 DownshiftProtect (Partial)
- **ikt:** Off by default. Refuses a downshift if the lower gear would be over the limiter. Shows an indicator and can beep. `SHIFT_OPTIONS.DownshiftProtect = false`.
- **MozaVI:** Same rule using its own speed estimate. Shows "TOO FAST" for 1.2 s and logs it.
- **Differences and why:**
  - Different speed estimate. [GTA VI] See 9.13 for ikt's estimator, which can be ported.
  - No beep. [GTA VI] No sound natives known.
  - Warning shown 1.2 s. [Choice] Readable at 19 Hz.
- **Plan:** Option (small): telemetry gets a `"dsProt"` counter so the app can beep. Key `[hud] DsProtSound=0` (off keeps today's behaviour).

### 1.11 UpshiftCut (Partial)
- **ikt:** On by default. During an upshift, only while the driver's clutch pedal is exactly 0 (always in automatic): throttle fades to 0 as the clutch goes in, stays 0 at full clutch, and returns as the clutch comes back below 0.4. If the cut is off, ikt free-revs the engine during the shift. `SHIFT_OPTIONS.UpshiftCut = true`.
- **MozaVI:** Same shape, applied through the injected accelerator at ~19 Hz.
- **Differences and why:**
  - No "driver's clutch at 0" check, so the cut still runs while a clutch-pedal user is clutching. [Bug]
  - No free-rev. [GTA VI] GTA VI's engine follows the clutch by itself (not yet tested during shifts).
  - About 5 updates per 250 ms shift. [GTA VI] Only control injection is available today (see 9.9 for the physics-rate option).
- **Plan:** Fix (small): only cut when in ikt's automatic or the clutch pedal is below 0.02.

### 1.12 DownshiftBlip (Partial)
- **ikt:** On by default. During a downshift, with the driver's clutch at 0, if rpm is below 1.15 x the rpm the lower gear needs: throttle 1 while the clutch is fully in, fading during the release. This replaces the driver's throttle. No brake check, so it blips while braking. `SHIFT_OPTIONS.DownshiftBlip = true`.
- **MozaVI:** Same trigger, with the target rpm converted to GTA VI's scale. Uses max(driver throttle, blip), so it never lowers your throttle. Computed in the same tick it is used.
- **Differences and why:**
  - max() instead of replacing. [Choice] Avoids taking throttle away.
  - Target rpm rescaled. [GTA VI] GTA VI's rpm has an idle offset.
  - No "driver's clutch at 0" check. [Bug]
  - Whether revs rise during the clutch-in phase is untested; see 1.29. [Not yet]
- **Plan:** Fix (small): same clutch check as 1.11. Option: `[gearbox] BlipOverride=0` (1 = ikt's replace).

### 1.13 AutoGear1: back to 1st when stopped (Same)
- **ikt:** Sequential only. Throttle < 0.1, speed < 0.1 m/s, gear above 1st: drop to 1st at once. `GAMEPLAY_ASSISTS.AutoGear1 = false`.
- **MozaVI:** Same, using your pedal; not in N, not mid-shift.
- **Differences and why:** Uses the pedal and adds guards. [Choice]
- **Plan:** None.

### 1.14 Shift-mode switch (Partial)
- **ikt:** The ToggleH key or button cycles Sequential -> H-pattern -> Automatic. Leaving H in a gear above 1st clears N. On a controller H is skipped. Notification "Mode: X". Mode is per vehicle config, not saved on change.
- **MozaVI:** The ShiftMode button, or both paddles, toggles manual <-> automatic. Automatic is ikt's (`IktAutomatic=1`, your setting) or the game's (code default). `StartMode` sets the mode at load.
- **Differences and why:**
  - No H mode. [Not yet / Hardware]
  - The game's gearbox as an "automatic", and both-paddle switching. [Choice] Bridge.cs heritage.
  - No per-vehicle mode. [Not yet]
- **Plan:** Port (small): with `[gearbox] HShifter=1`, the button cycles S -> H -> A. HUD letter H. Clear N when leaving to a gear above first.
- **Final review note:** Leaving H by any path (the mode switch, HPattern off in the menu, `MT_SetShiftMode`, a car file, a controller taking over) now clears N when the held gear is above 1st, as ikt's setShiftMode. In ikt's automatic a paddle goes N -> R only from N on 1st, as ikt.

### 1.15 MT on/off toggle (Same)
- **ikt:** Hold the Toggle button 500 ms (or a key). Saves, notifies, reloads settings, reverts patches.
- **MozaVI:** Same hold, or the menu. Saves `[gearbox] Enable`, notifies. Turning off restarts a stalled engine.
- **Differences and why:** Restart on off. [Choice] See also 8.37: MozaVI accepts the toggle on foot.
- **Plan:** None here (gating fix in 8.37).

### 1.16 H-pattern shifting on the wheel (Missing)
- **ikt:** Buttons for R and 1..10 (often a separate shifter device). Pressing a slot shifts to that gear (if it exists). Releasing any slot goes to N. Releasing R also selects 1st + N. Shifts are instant; you work the clutch yourself. Stalling in H uses its own key (`MT_OPTIONS.EngineStalling = true`).
- **MozaVI:** None.
- **Differences and why:**
  - Absent. [Hardware] You have no H-shifter; others do.
  - The app forwards only the wheelbase's 64 buttons. A separate USB shifter would not arrive. [App]
- **Plan:** Option (medium): `[gearbox] HShifter=0`, `[buttons] HR=0, H1..H7=0`, a menu page "H-shifter" that learns each slot. Important: at 19 Hz a quick 2->3 throw can put a release and a press in the same tick. ikt (presses first, then releases) would end in N there. MozaVI must apply releases first, or simply use "slot held now = that gear, none = N". Blocker: the app must forward a separate shifter's buttons.

### 1.17 H-pattern engagement check, miss-shift to N, damage (Missing)
- **ikt:** If `ClutchShiftingH = true` and the car has a clutch: the gear goes in only if the clutch is pressed or rpm is within `RPMTolerance = 0.2` of what the gear needs. Otherwise the box stays in N, and with `EngineDamage` the engine loses `MisshiftDamage = 5.0` health per try.
- **MozaVI:** None.
- **Differences and why:** Goes with H-pattern. [Not yet] The rpm target needs GTA VI scaling. [GTA VI]
- **Plan:** Option (small, after 1.16): `[gearbox] ClutchShiftH=1, RPMTolerance=0.2, MisshiftDamage=5.0`. With AutoClutch and no pedal, count the clutch as pressed, or every shift from rest fails. Engine health natives exist but are untested.
- **Final review note:** The rev-match check is signed by direction, as ikt's (signed wheel speed, negative reverse ratio): a gear against the way the car rolls (1st rolling back, R rolling forward, past 0.5 m/s of body speed) needs a negative rpm and misses.

### 1.18 H-pattern keyboard keys (Missing)
- **ikt:** Keys for R, 1..10 and an N toggle. Wheel users can enable them with `MT_OPTIONS.HPatternKeyboard = false`.
- **MozaVI:** None. MozaVI already receives keys.
- **Plan:** Option (small, after 1.16): `[keys] HR, H1..H7, HN`, `[gearbox] HPatternKeyboard=0`.

### 1.19 Gear rattle on a failed H shift (Missing)
- **ikt:** H mode, box in N, shifter held in a slot, clutch not pressed: plays a grinding sound (twice for volume). Stops on release, engine off, or clutch.
- **MozaVI:** None.
- **Differences and why:** No in-game sound functions known. [GTA VI] Needs an H-shifter. [Hardware]
- **Plan:** Option (small, after 1.16): telemetry `"grind"` so the app plays a sound (and optionally a rumble), or MozaVI plays a wav file. `[hud] GrindSound=1`.

### 1.20 Engine damage from over-revving (Missing)
- **ikt:** Not in automatic, not on electric or single-gear cars, not in top gear. rpm > 0.98 and throttle > 0.98: engine health drops by `MT_PARAMS.RPMDamage = 0.1` per frame (about 6 per second). `MT_OPTIONS.EngineDamage = false`.
- **MozaVI:** None.
- **Differences and why:** Old plans thought there was no engine-health function. The SDK now lists one. [Not yet]
- **Plan:** Option (small): `[gearbox] EngineDamage=0, RPMDamage=0.1`, scaled to per-second. Test the native first.

### 1.21 Engine lock on a bad downshift or wrong direction (Missing)
- **ikt:** Manual modes only. If the car is far over the gear's top speed (1.15x + 3.3 m/s) or moving against the gear (R going forward, forward gear going back), and the clutch is not pressed: the driven wheels are dragged hard (force 60 x (1 - clutch)), rpm pinned to 1 or 0, optional damage. `MT_OPTIONS.EngineLocking = false`.
- **MozaVI:** None. DownshiftProtect is the only guard.
- **Differences and why:** Earlier thought impossible. Now per-wheel drive torque can be written through the brake-pass hook. [Not yet]
- **Plan:** Option (medium): `[gearbox] EngineLock=0`. Details in 3.10.

### 1.22 In-gear rev / speed limiter (Missing)
- **ikt:** Correction from the verifier: there is no working `HardLimiter` key (it is in the shipped ini but never read). The limiter always runs unless `DEBUG.DisableRPMLimit = true`. `MT_OPTIONS.FinalGearRPMLimit = true` makes top gear limited too. It runs in every mode, the automatic included. Above the gear's top speed at the limiter, ikt cuts the throttle so the car cannot keep pulling, and lets the engine rev with your pedal.
- **MozaVI:** None. Only the HUD flashes at the limiter.
- **Differences and why:** Waiting for a test: GTA VI's own limiter may already hold the speed. [Not yet]
- **Plan:** Option (small): first log a full-throttle pull in 2nd downhill. Then `[gearbox] InGearLimiter=0` and `FinalGearRPMLimit=1`. Off keeps today's behaviour; ikt's effective default is on.

### 1.23 Stalling per shift mode (Partial)
- **ikt:** H mode stalls if `EngineStalling = true`; sequential stalls if `EngineStallingS = false` is turned on. Never in automatic.
- **MozaVI:** One `Stall` key (code default 0, your ini 1). Manual only.
- **Differences and why:** No separate H key. [Not yet]
- **Plan:** Option (small, with H): `[gearbox] StallH=1`.

### 1.24 CVT, electric and no-clutch cars (Missing)
- **ikt:** CVT (a handling flag) and electric cars have no clutch: no stall, creep, damage, lock, limiter or H check. CVT never uses N; paddles just step gears.
- **MozaVI:** Every car is treated as a manual with a clutch, except single-gear cars, which are left to the game.
- **Differences and why:** No CVT or electric flag known. [GTA VI] There is a "gearless" byte in the gearbox (+0xf5) that could serve (see 9.22).
- **Plan:** Port (small): use the gearbox "gearless" byte and a per-vehicle `NoClutch` key. Proper flags need RE.

### 1.25 ikt's automatic: R/N/D on the paddles (Different)
- **ikt:** Up: R->N, N->D (1st). Down: 1st->N (only from 1st), N->R. Higher gears: paddles do nothing.
- **MozaVI:** Same, except N->D while rolling picks a gear that keeps rpm under 90%, not 1st.
- **Differences and why:** [Choice] Avoids slamming 1st at speed.
- **Plan:** Option (small): `[auto] NeutralToDrive=smart` (or `first` for ikt). See 2.3.

### 1.26 Direct P/R/N/D buttons for the automatic (Missing)
- **ikt:** With `MT_OPTIONS.UseShifterForAuto = false` turned on, P/R/N/D buttons replace the paddles. P held = N + handbrake. R only below 5 m/s. Without an N button, releasing P/R/D drops to N (meant for a gated shifter).
- **MozaVI:** Paddles only.
- **Plan:** Option (small). Full details in 2.5.

### 1.27 MT API for other mods (Missing)
- **ikt:** The DLL exports functions: version, active, set active, is N, shift mode get/set, shift indicator (up/down hint from load and speed), eco rate, managed vehicle, plus an AI-ignore list and steering animation toggles.
- **MozaVI:** No exports. Telemetry carries only the engaged gear.
- **Differences and why:** No consumer yet. [Not yet] AI list and animations do not apply. [GTA VI]
- **Plan:** Port (medium): add the exports and telemetry fields `"neutral"`, `"mode"`, `"shiftHint"`. Optional HUD shift arrow `[hud] ShiftHint=0`.

### 1.28 Controller-only shifting extras (Not applicable)
- **ikt:** Tap vs hold on controller buttons, ignoring taps while a menu or phone is open, H blocked on controller.
- **MozaVI:** Wheel-only.
- **Plan:** Skip here. The controller layer is covered in 6.5 if wanted.

### 1.29 Full-clutch disconnect (Partial) - added by the verifier
- **ikt:** Whenever the total clutch (pedal or shift) reaches fully in, ikt writes a negative clutch value that cuts all drive. On every downshift the shift clutch is fully in from 10% to 90% of the shift. So the engine is free while the blip revs it.
- **MozaVI:** Only N writes the "ratio 0" disconnect. A floored clutch pedal, or the 80% hold of every downshift, writes clutch 0 only. Your own test showed clutch 0 alone still drives the car in GTA VI.
- **Differences and why:** [Bug] The GTA VI finding was applied to N only. Likely effects: the downshift blip may push the car, the engine may not reach the rev-match point, and a clutch-pedal user cannot fully declutch.
- **Plan:** Fix (small, needs a test): also write ratio 0 whenever the total clutch is >= 0.99. Option `[gearbox] FullClutchDisconnect=1` to switch it off if a jolt appears. Test 1: downshift at speed with blip on (revs should rise, no surge). Test 2: clutch pedal floored in 3rd (car should coast like N).

### 1.30 SimpleBike (Missing) - added by the verifier
- **ikt:** `GAMEPLAY_ASSISTS.SimpleBike = false`. On bikes: clutch pedal ignored outside shifts, no stalling, no creep.
- **MozaVI:** Bikes are treated like cars.
- **Differences and why:** No vehicle-class function known. [Not yet] Two wheels is a usable stand-in.
- **Plan:** Option (small): `[gearbox] SimpleBike=0`, bike = 2 wheels.

### 1.31 Per-vehicle shift settings (Missing) - added by the verifier
- **ikt:** Config files per car model (or model + plate) override shift mode, clutch settings, cut/blip/protect, rate, tolerance and more.
- **MozaVI:** One global section.
- **Plan:** Port (medium). Full design in 8.22-8.24.

---

## 2. Automatic gearbox

ikt has two automatics: the default one (load based, below) and ATCU (by Nyconing, an option). MozaVI has ported the default one faithfully. ATCU is not ported.

### Your drive recording, explained

From `MozaVI-drive.prev.csv` and `ViceHook.log`:

**Coasting stays in 6th.** From 105 to 58 km/h off throttle, the box stayed in 6th. Why: ikt remembers your last throttle (the "throttle hang") and lets it fade slowly, only 0.05 per second (`EcoRate`). It fell from 0.985 to 0.776. Engine "load" = remembered throttle minus rpm position, which rose only from 0.34 to 0.48. A load downshift needs about 0.6-0.65 here (DownshiftLoad 0.5 x the ratio between the two gears). The other downshift rule (speed below 27% of the gear's top speed) was not met either. So ikt's design holds 6th until near idle. This is ikt's eco behaviour, not a MozaVI bug.

**Braking goes 5 -> 3 -> 1.** While braking, the remembered throttle is still about 0.9, because braking does not clear it. When a downshift fires, ikt's "kickdown" search picks the lowest gear whose rpm would stay at or below about 0.82. That skips gears. The log shows 5->3 at 62 km/h (load 0.61, rpm 0.42) and 3->1 at 25 km/h. During that downshift the blip also fires while you brake (ikt's blip has no brake check either).

**Hunting after a downshift.** After a load downshift ikt can upshift again 0.26-0.28 s later (log: 6->3 then 3->4; 6->2 then 2->3). The window between "pick this gear" and "leave it upward" is only 0.012 load. Also ikt's design (2.25).

**How to change it:**
1. Port ATCU (`[auto] UsingATCU=0`, ikt's key). ATCU steps down one gear at a time whenever speed falls below the lower gear's line, so braking goes 5-4-3-2-1 and coasting downshifts too. Side effect: it holds higher revs when cruising.
2. MozaVI-only options for ikt's logic, default off: `BrakeClearsHang` (braking drops the remembered throttle, so downshifts become single steps), `CoastDownshiftRPM` (off-throttle downshift one gear below a set point), `DownshiftHoldMult` (blocks the quick re-upshift).

### 2.1 How the automatic is selected (Different)
- **ikt:** `MT_OPTIONS.ShiftMode` 0 S, 1 H, 2 A, cycled by ToggleH. With MT off the game's gearbox drives.
- **MozaVI:** Manual <-> automatic toggle. Automatic = ikt's (`IktAutomatic=1`, your ini) or the game's (code default 0). `StartMode=manual|auto|game`.
- **Differences and why:** No H. [Hardware] Game gearbox as "automatic". [Choice] Bridge.cs heritage. StartMode instead of a saved ShiftMode. [Choice]
- **Plan:** None.

### 2.2 R/N/D on the paddles (Different, minor)
- **ikt:** Up: R->N, N->D (1st). Down: 1st->N, N->R. Higher gears: nothing. A press during a running shift does not cancel it: a D->N press during 1->2 ends in 2nd with N set.
- **MozaVI:** Same map. But a press cancels a running shift and leaves N in 1st. Also MozaVI still runs the auto logic in the same tick as the press; ikt skips it.
- **Differences and why:** [Choice] Edge cases; MozaVI's handling is arguably better.
- **Plan:** None.

### 2.3 N -> D while rolling (Different)
- **ikt:** Always 1st, then upshifts one gear every ~0.28 s, hitting the limiter briefly.
- **MozaVI:** Jumps to the lowest gear that stays under 90% rpm.
- **Differences and why:** [Choice] Avoids slamming 1st at speed.
- **Plan:** Option (small): `[auto] NeutralToDrive=smart|first` (default smart).

### 2.4 Auto logic while in N (Different)
- **ikt:** Still runs in N. Coasting fast in N can make it upshift to 2nd and leave N by itself. Probably an ikt bug.
- **MozaVI:** Skipped in N. N stays N.
- **Differences and why:** [Choice]
- **Plan:** Skip. Hidden `[auto] RunInNeutral=0` only if exact ikt behaviour is ever wanted.

### 2.5 Direct P/R/N/D buttons (Missing)
- **ikt:** `UseShifterForAuto = false`. Buttons P (held: N + handbrake), R (only below 5 m/s), D (1st), N. If N is not assigned, releasing P/R/D drops to N, which suits a gated shifter.
- **MozaVI:** Paddles only.
- **Differences and why:** [Not yet] The release-to-N rule would misbehave on push buttons. [Hardware]
- **Plan:** Option (medium): `[buttons] AutoPark, AutoReverse, AutoNeutral, AutoDrive` (0 = off), `[gearbox] UseShifterForAuto=0`, `AutoSelectLatch=1` (P latches, because a button is momentary). Paddles keep working too.

### 2.6 CVT paddle stepping (Missing)
- **ikt:** CVT cars: paddles step +1/-1, never N.
- **MozaVI:** No CVT detection.
- **Plan:** Skip until a CVT flag is found (blocked; see 9.22).

### 2.7 ThrottleHang / EcoRate (Same)
- **ikt:** In forward gears, not mid-shift: remembered throttle = your throttle if higher, else it decays by EcoRate per second. Cruise and the speed limiter count as throttle. Braking does nothing to it. `AUTO_PARAMS.EcoRate = 0.05` (menu 0.01-0.50).
- **MozaVI:** Same. Not updated in N, R, mid-shift or stalled. Reset per car.
- **Differences and why:** Updated at 19 Hz with real time steps. [GTA VI] Same result. EcoRate can be set to 0 (never fades). [Choice] Harmful.
- **Plan:** Fix (small): menu range 0.01-0.50, ini floor 0.01.

### 2.8 Engine load (Same)
- **ikt:** load = remembered throttle - (rpm - 0.2) / 0.8, not clamped.
- **MozaVI:** Same, on MozaVI's rebuilt rpm scale.
- **Differences and why:** rpm comes from engine speed with GTA VI's own idle. [GTA VI]
- **Plan:** None.

### 2.9 Upshift rule (Same)
- **ikt:** Below top gear, all of: upshift wait passed; load < `UpshiftLoad = 0.12`; speed > `NextGearMinRPM = 0.33` x next gear's top speed; not skidding; clutch not slipping. Then shift up.
- **MozaVI:** Same, logged.
- **Differences and why:** rpm scale and skid test approximated, 19 Hz. [GTA VI]
- **Plan:** None.

### 2.10 Skid detection (Partial)
- **ikt:** Skidding if the average speed of the "non-locked" wheels differs from body speed by more than 2.4 m/s, or a driven wheel's slip vector exceeds 2.4. Correction: "non-locked" excludes locked wheels and any wheel slower than half the fastest wheel. That stops braking lock-ups from counting as a skid.
- **MozaVI:** Uses the driven-wheel average plus the body's sideways speed. No exclusion of locked or dragging wheels. Fixed 2.4.
- **Differences and why:** No known wheel slip vector. [GTA VI] No lock exclusion. [Not yet] Under braking a locked driven wheel can count as a skid (blocks upshifts; with ATCU it would matter more).
- **Plan:** Port (small): drop wheels below half the fastest wheel; use per-wheel contact velocities (GTA VI has them) as the slip vector; threshold 2.4 normally, 3.5 for ATCU.

### 2.11 Downshift rule (Partial)
- **ikt:** Above 1st, if (downshift wait passed and load > `DownshiftLoad = 0.50` x ratio between the two gears) or speed < `CurrGearMinRPM = 0.27` x this gear's top speed: downshift to the kickdown target. ikt tests up and down separately, so both could fire in one tick.
- **MozaVI:** Same rule, but "else if", so only one fires.
- **Differences and why:** With ikt's menu ranges both cannot be true at once. With MozaVI's wider menu they could. [Choice]
- **Plan:** Fixed by narrowing the menu (2.22).

### 2.12 Kickdown target search (Same)
- **ikt:** Picks the lowest gear whose expected rpm is <= 0.9 and whose load is >= 0.9 x UpshiftLoad. One shift, may skip gears.
- **MozaVI:** Same.
- **Plan:** None. This is what gives 5->3->1 under braking.

### 2.13 Shift wait times (Same)
- **ikt:** Wait = shift duration x `UpshiftTimeoutMult = 1.0` / `DownshiftTimeoutMult = 1.0`, both counted from the last upshift only.
- **MozaVI:** Same.
- **Differences and why:** Wall clock. [GTA VI] Menu 0-5 instead of 0-10. [Choice]
- **Plan:** None (menu ranges in 2.22).

### 2.14 How automatic shifts are executed (Same)
- **ikt / MozaVI:** Same auto-clutch sequence, queueing, cut and blip as manual.
- **Differences and why:** No upgrade factor. [GTA VI]
- **Plan:** None.

### 2.15 ATCU: shift points from gear spacing (Missing)
- **ikt:** For each gear, a "power intersection" rpm: 1.0 in top gear; otherwise between 0.8 (close ratios) and 1.0 (wide ratios). Correction: it is 0.99 when the next gear's ratio is below 0.6 x this gear's ratio, i.e. the next gear is much taller. Speed prediction = gear top speed x rpm. Only gear ratios are needed, no torque curve.
- **MozaVI:** Not present. All inputs exist.
- **Differences and why:** [Not yet] An earlier plan wrongly thought it needed a torque curve.
- **Plan:** Option (small): helper functions next to the existing gear maths.

### 2.16 ATCU upshift (Missing)
- **ikt:** Target rpm = shift point x (0.93..1.0 depending on throttle). Upshifts when both rpm and wheel speed reach the target (average of two indexes > 1.0). No wait times.
- **MozaVI:** Not present.
- **Differences and why:** [Not yet] Caution from the verifier: for wide-ratio gears the engine must reach 0.99-1.0 on MozaVI's scale. Your recording peaks at 0.94, and nobody has confirmed a GTA VI engine reaches the top in gear. If it does not, ATCU would sit on the limiter.
- **Plan:** Option (small): compute both indexes on one scale; cap the target at about 0.97 or treat rpm >= 0.99 as "reached". Test on a wide-ratio car.

### 2.17 ATCU downshift (Missing)
- **ikt:** One gear down when speed falls below the lower gear's line (shift point minus 0.1 rpm, at least 2.5 m/s below), or when nearly stopped (< 1 m/s). No load term, no kickdown, no waits.
- **MozaVI:** Not present.
- **Plan:** Option (small). If an upshift fired the same tick, skip the downshift.

### 2.18 ATCU switch and settings (Missing)
- **ikt:** `AUTO_PARAMS.UsingATCU = false`, per vehicle. The menu says it ignores the load settings; in code it still uses EcoRate x 1.4.
- **MozaVI:** Not present.
- **Plan:** Option (small): `[auto] UsingATCU=0` plus a menu row with help text.

### 2.19 Braking and coasting behaviour (Same)
- **ikt / MozaVI:** Identical logic; your drive reproduces ikt. See "Your drive recording" above.
- **Plan:** Option (small): ATCU (2.15-2.18) and the MozaVI-only `[auto] BrakeClearsHang=0`, `BrakeHangRate=2.0`, `CoastDownshiftRPM=0` (try 0.40). Add load and threshold columns to the drive log.

### 2.20 Clutch pedal ignored in the automatic (Partial)
- **ikt:** In automatic, every feature treats the clutch as released: gearbox clutch, creep, engine braking, cut/blip, hill gravity.
- **MozaVI:** With `ClutchPedal=1` the pedal still acts in ikt's automatic. With your setting (`ClutchPedal=0`) no effect.
- **Differences and why:** [Bug]
- **Plan:** Fix (small): one shared clutch value that is 0 in ikt's automatic.

### 2.21 What does not run in the automatic (Same)
- **ikt:** No stall, no AutoGear1, no engine damage or lock. Creep still runs.
- **MozaVI:** Same.
- **Plan:** None. When damage and lock are ported, gate them off in the automatic.

### 2.22 Automatic tuning: defaults and ranges (Partial)
- **ikt:** Defaults 0.12 / 0.50 / 0.33 / 0.27 / 0.05 / 1.0 / 1.0, ATCU off (doc/settings.md has stale values). Menu: Up 0.01-0.20, Down 0.30-1.00, min rpm 0.20-0.50, Eco 0.01-0.50, waits 0-10 / 0.05-10. Per vehicle.
- **MozaVI:** Same keys and defaults, global only, wider ranges.
- **Differences and why:** Wider ranges. [Choice] No ATCU, no per-vehicle. [Not yet]
- **Plan:** Port (small): use ikt's menu ranges; keep wide ini clamps except EcoRate >= 0.01.

### 2.23 Automatic debug readouts (Partial)
- **ikt:** Debug HUD shows load against the up and down thresholds (or ATCU indexes).
- **MozaVI:** Each auto shift is logged. The drive log has the remembered throttle but not load or thresholds.
- **Plan:** Port (small): drive-log columns `engine_load, up_req, dn_req` (or ATCU indexes); optional `[debug] HudAuto=0`.

### 2.24 HUD in the automatic (Same)
- **ikt:** Letter A; gear number; P with handbrake, N, R.
- **MozaVI:** Same; mid-shift it shows the target gear. [Choice]
- **Plan:** None.

### 2.25 Gear hunting after a downshift (Same) - added by the verifier
- **ikt:** See "Hunting" above. Design, not a port error.
- **MozaVI:** Same, maybe slightly more often at 19 Hz.
- **Plan:** Option (small): `[auto] DownshiftHoldMult=0` (off). At 2.0, blocks an upshift for 2 shift-durations after an auto downshift. Optional `KickdownMargin=0.9`.

---

## 3. Engine, clutch and pedals

### 3.1 Stalling (Different)
- **ikt:** Stalls when clutch is engaged above `StallingThreshold`, rpm below `StallingRPM`, and speed below the gear's minimum. Builds up over time (`StallingRate`). Shakes the wheel (stall jolt).
- **MozaVI:** Same idea, ported. Stops the engine via the native. No jolt on the wheel. Stall state is in telemetry (`stalled`, `stallSeq`).
- **Differences and why:** rpm comes from MozaVI's rebuilt scale. [GTA VI] No jolt because FFB is in the app. [App]
- **Plan:** Port (small): the app plays a jolt when `stallSeq` changes. `[ffb] StallJolt=0`.
- **Final review note:** Played with both app FFB models: the bridge model's square wave, and with the ikt model a collision jolt at DetailLim / 2 (ikt functionEngStall). Stalls made while the wheel plays nothing (Game FFB off, a controller driving) are not jolted later.

### 3.2 Push start (Partial)
- **ikt:** Stalled engine restarts when rolling in gear with clutch released above a speed. Works in reverse too.
- **MozaVI:** Ported for forward gears.
- **Differences and why:** No reverse. No "only after a stall" switch. [Not yet]
- **Plan:** Option (small): `[engine] PushStartReverse=1`, `PushStartNeedsStall=0`.

### 3.3 Start by pressing the throttle (Different)
- **ikt:** Engine off + clutch pressed (or neutral) + throttle starts it. Correction from the verifier: the clutch button or key also counts, and it works in the automatic too.
- **MozaVI:** Only in the manual with the clutch pedal axis.
- **Differences and why:** Check lives in the manual path only. [Bug]
- **Plan:** Fix (small): move the check to the main tick; accept button, key or pedal; allow in both modes.

### 3.4 Engine on/off button (Same)
- **ikt / MozaVI:** One button toggles the engine.
- **Plan:** None.

### 3.5 Auto-start, DisableAutostart, LeaveEngineRunning (Different)
- **ikt:** `DisableAutostart` stops the game starting the engine when you enter. `LeaveEngineRunning` keeps it running when you leave (short tap of exit). Long press turns it off.
- **MozaVI:** Entering clears "key off" and "stalled", and the Bridge.cs throttle auto-start can restart the engine. No leave-running.
- **Differences and why:** Different natives. MozaVI should use `GET_VEHICLE_PED_IS_ENTERING` (0xF92691AED837A5FC), not "trying to enter". Exit input is `INPUT_VEH_EXIT` (0xFEFAB9B4). [Not yet]
- **Plan:** Port (medium): `[engine] DisableAutostart=0`, `LeaveEngineRunning=0`, tap limit 250 ms. Only force a start when a flag is set.

### 3.6 Starting animation (Missing)
- **ikt:** Plays a key-turn animation when starting.
- **MozaVI:** None.
- **Differences and why:** Blocked only by `TASK_PLAY_ANIM` and a suitable clip. The anim-dictionary natives exist. Use flag 32 so you keep control. [GTA VI]
- **Plan:** Blocked (RE: find TASK_PLAY_ANIM and a clip).

### 3.7 Creep (Partial)
- **ikt:** In gear, clutch released, no throttle: the car creeps at idle. Scaled by the clutch.
- **MozaVI:** Ported. Bug: the clutch pedal still gates it in the automatic, and the clutch scaling uses a different ratio.
- **Differences and why:** [Bug]
- **Plan:** Fix (small): use the shared clutch value from 2.20; match ikt's scaling.

### 3.8 Engine braking (Different)
- **ikt:** Above a speed in gear and off throttle, applies extra braking that grows with rpm. Correction: the speed checks use signed speeds and there is no (1 - clutch) factor.
- **MozaVI:** Uses brake pressure through the brake-pass hook, with a (1 - clutch) factor and unsigned speeds.
- **Differences and why:** Different write path (ikt writes wheel brake torque). [GTA VI] Gates differ. [Bug]
- **Plan:** Fix (small): match the gates. Option (medium): `[engine] EngineBrakeMode=brake|wheel`.

### 3.9 Over-rev engine damage (Missing)
- **ikt:** `EngineDamage`: money-shift damages the engine. `RPMDamage`: time on the limiter damages it.
- **MozaVI:** None.
- **Differences and why:** [Not yet] Engine health native exists.
- **Plan:** Option (small): `[engine] EngineDamage=0`, `RPMDamage=0`, `MisshiftDamage=20`.

### 3.10 Engine lock (wheels lock on a money-shift) (Missing)
- **ikt:** `EngineLocking`: downshifting far too low locks the driven wheels. Correction: the lock length also scales by 60 x (1 - clutch), driven wheels only.
- **MozaVI:** None.
- **Differences and why:** [Not yet] Possible through the brake-pass hook.
- **Plan:** Option (medium): `[engine] EngineLocking=0`.

### 3.11 Clutch write to the game (Partial)
- **ikt:** Writes clutch each tick: 1.0 engaged, lower when pressed. At full press it disconnects the drive.
- **MozaVI:** Writes the clutch. Bugs: full press does not disconnect the drive in a gear (only N does); the pedal still acts in the automatic.
- **Differences and why:** [Bug]
- **Plan:** Fix (small): `[clutch] FullClutchDisconnect=1` (test; uses effective ratio = 0 like N). See 9.8.

### 3.12 Fake revs in neutral or clutch in (Partial)
- **ikt:** Raises rpm with throttle when the clutch is in or in N.
- **MozaVI:** Ported through the rpm write.
- **Differences and why:** rpm scale rebuilt. [GTA VI]
- **Plan:** None.

### 3.13 Rev limiter bounce (Partial)
- **ikt:** At the limiter, throttle is cut briefly so rpm bounces. Uses the engine throttle field.
- **MozaVI:** Ported. Ignores the clutch pedal, resets its timer too often, and also runs with the handbrake.
- **Differences and why:** [Bug]
- **Plan:** Fix (small): include the clutch, keep the timer, write engine +0x30. `[engine] LimiterBounceHandbrake=0`.

### 3.14 In-gear rev limiter (Missing)
- **ikt:** Caps rpm in gear. Correction: its fake revs use your throttle, not full throttle.
- **MozaVI:** Game's own limiter only.
- **Plan:** Option (small): `[engine] InGearLimiter=0`, `FinalGearRPMLimit=1`.

### 3.15 Throttle and brake handling (Different)
- **ikt:** Writes throttle and brake directly into the car each frame.
- **MozaVI:** Sends them as game inputs at ~19 Hz.
- **Differences and why:** No verified per-frame write. [GTA VI] A throttle hook (0x14519da80) is known.
- **Plan:** Option (medium): `[pedals] PhysicsThrottle=0`.

### 3.16 Analog handbrake (Partial)
- **ikt:** Third pedal or axis as an analog handbrake.
- **MozaVI:** Handbrake from an axis, but on/off at 55%.
- **Differences and why:** The game's handbrake force likely follows the input. [Choice] 
- **Plan:** Port (small): send the raw value first; `SET_VEHICLE_HANDBRAKE` (0x91BE51AEC4E99710) as fallback.

### 3.17 Handbrake button (Same)
- **ikt / MozaVI:** Button pulls the handbrake.
- **Differences and why:** In MozaVI it only works with `ClutchPedal=1`. [Bug]
- **Plan:** Fix (small).

### 3.18 Forward gear pedal logic (Partial)
- **ikt:** In forward gears: throttle drives, brake brakes. Correction: rev and brake tricks only in the "rolling back" branch.
- **MozaVI:** Ported, simpler.
- **Plan:** Port (small).

### 3.19 Burnout while rolling back (Missing)
- **ikt:** Rolling backwards in a forward gear (body speed <= -0.5 m/s): throttle and brake together allow a burnout.
- **MozaVI:** Not present.
- **Plan:** Port (medium).

### 3.20 Reverse gear pedal logic (Partial)
- **ikt:** Correction: rolling forward in R above 0.5 throttle is never injected; between 0.5 and 2 m/s nothing; above 2 m/s the handbrake is forced if the clutch is not pressed, and brake works on Brake.
- **MozaVI:** Simpler swap of pedals.
- **Plan:** Port (small).

### 3.21 Pedal shape (gamma, deadzones) (Different)
- **ikt:** Its own gamma and anti-deadzone per pedal.
- **MozaVI:** Bridge.cs shaping, plus the MOZA app.
- **Plan:** Option (small): `[pedals] Mode=bridge|ikt`.

### 3.22 Hill gravity (Missing)
- **ikt:** Pushes the car back on hills when stopped in N or clutch in. Also in automatic N. Uses an entity force native; uphill and downhill forces have separate gates.
- **MozaVI:** None.
- **Differences and why:** [Not yet] The force native exists.
- **Plan:** Option (small): `[misc] HillGravity=0`.

### 3.23 Look back when reversing (Missing)
- **ikt:** Camera looks back in reverse.
- **MozaVI:** None. Look-behind input (0x9959A6F0) is known.
- **Plan:** Option (small): `[misc] AutoLookBack=0`.

### 3.24 Clutch needed to shift (sequential) (Missing)
- **ikt:** `ClutchShiftingS`: sequential shifts only with clutch in.
- **MozaVI:** None.
- **Plan:** Option (small): `[gearbox] ClutchShiftS=0`.

### 3.25 Keyboard/controller reverse (Not applicable)
- **ikt:** Brake to reverse on keyboard/pad.
- **MozaVI:** Wheel only. [Hardware]
- **Plan:** Skip.

### 3.26 Clutch button on the wheel (Missing) - missed earlier
- **ikt:** A button can act as a full clutch.
- **MozaVI:** None.
- **Plan:** Option (small): `[buttons] Clutch=0`.

### 3.27 SimpleBike (Missing)
- **ikt:** Bikes without clutch or stall.
- **MozaVI:** Same logic for all.
- **Plan:** Option (small): `[gearbox] SimpleBike=0`. Needs a bike check (9.22). Same item as 8.34.

### 3.28 Cars without a clutch (Partial)
- **ikt:** Detects them and skips the clutch.
- **MozaVI:** Not detected. [GTA VI]
- **Plan:** Blocked (RE: flag).

### 3.29 Brake lights while entering (Missing)
- **ikt:** Brake lights at standstill.
- **MozaVI:** None. `SET_VEHICLE_BRAKE_LIGHTS` not found. [GTA VI]
- **Plan:** Blocked.

### 3.30 Gear rattle sound (Not applicable)
- **ikt:** Sound on a missed shift.
- **MozaVI:** No sound path. [GTA VI]
- **Plan:** Skip.

---

## 4. Driving assists

GTA VI gave MozaVI one key new tool: the brake-pass hook. It lets MozaVI set the brake on each wheel and move drive between wheels after the game computes them. That makes ESP, LSD, launch control and AWD control possible. They are missing because nobody has written them yet, not because the game blocks them.

### 4.1 ABS (Partial)
- **ikt:** Releases a wheel's brake when it locks. Off while the handbrake is pulled or during a burnout.
- **MozaVI:** Ported on the brake-pass hook. Does not cancel for handbrake or burnout.
- **Differences and why:** [Bug]
- **Plan:** Fix (small): cancel on handbrake/burnout. Option: `[assists] ABSNearLock=1`.

### 4.2 ABS filter (cars with game ABS) (Same)
- **ikt / MozaVI:** Skip cars that already have ABS (unless forced).
- **Plan:** None.

### 4.3 ABS lamp flash on the car (Missing)
- **ikt:** Flashes brake lights when ABS acts.
- **MozaVI:** None. Brake-light write not found. [GTA VI]
- **Plan:** Blocked.

### 4.4 TCS by braking (Partial)
- **ikt:** Brakes a spinning driven wheel.
- **MozaVI:** Ported. Bug: the brake clamp is 2 x max torque; ikt clamps to max torque. MozaVI learns max torque at runtime.
- **Differences and why:** [Bug] [GTA VI]
- **Plan:** Fix (small). Option: `[assists] TCSBrakeAllWheels=0`.

### 4.5 TCS by cutting throttle (Different)
- **ikt:** Cuts the throttle in the car directly.
- **MozaVI:** Lowers the injected throttle at 19 Hz.
- **Differences and why:** No per-frame throttle write verified. [GTA VI]
- **Plan:** Option (medium): `[assists] TCSCutPath=input|hook` with the throttle hook (9.9).

### 4.6 ESP: oversteer (Missing)
- **ikt:** When the rear slides, brakes the outer front wheel (and some rear). Correction: the extra rear brake is capped at `OverMaxComp` as an absolute value.
- **MozaVI:** None.
- **Differences and why:** [Not yet] Now possible via the brake-pass hook.
- **Plan:** Port (medium): `[assists] ESP=0` plus ikt's ESP thresholds.

### 4.7 ESP: understeer (Missing)
- **ikt:** When the front slides, brakes the inner rear.
- **MozaVI:** None. [Not yet]
- **Plan:** Port (medium), with 4.6.

### 4.8 LSD (limited-slip differential) (Missing)
- **ikt:** Brakes the faster driven wheel (viscous style; it even uses a negative brake on the slower one).
- **MozaVI:** None.
- **Differences and why:** The negative-brake trick does not work in GTA VI. Instead MozaVI can move drive (rec+0x2c) between the two wheels. [GTA VI]
- **Plan:** Port (medium): `[assists] LSD=0`, `LSDViscosity=10`, `LSDScale=1.0`.

### 4.9 How assists combine (Partial)
- **ikt:** ABS, TCS, ESP and LSD each add brake, then the sum is written.
- **MozaVI:** ABS and TCS only.
- **Plan:** Port with 4.6-4.8.

### 4.10 Assists and the handbrake (Different)
- **ikt:** Analog handbrake value feeds assists (ABS off while pulled).
- **MozaVI:** Handbrake is on/off at 55%.
- **Plan:** With 3.16.

### 4.11 Assist toggle buttons (Missing)
- **ikt:** Buttons/keys toggle ABS, TCS, ESP, LSD, and cycle all.
- **MozaVI:** Menu only.
- **Plan:** Option (small): `[buttons] ToggleABS, ToggleTCS, ToggleESP, ToggleLSD, CycleAssists` (0 = off). Cycle rule as in ikt (see 8.38).

### 4.12 Dashboard lamps for assists (Partial)
- **ikt:** Lamps for ABS, TCS, ESP, BRK on the HUD. Correction: launch control forces the TCS lamp only when TCS is disabled.
- **MozaVI:** ABS and TCS in telemetry and overlay.
- **Plan:** Port (small) with each assist.

### 4.13 Launch control (Missing)
- **ikt:** Hold brake + throttle at standstill: rpm held at a set point; release brake to launch. Correction: ikt has a quirk where it adds values instead of picking one.
- **MozaVI:** None. [Not yet]
- **Plan:** Port (medium): `[assists] LaunchControl=0`, `LaunchControlRPM=0.65`, `LaunchControlIktSum=0` (the quirk, off).

### 4.14 Launch control HUD (Missing)
- **ikt:** "LC" text and state.
- **Plan:** Port (small) with 4.13.

### 4.15 Cruise control: how it holds speed (Partial)
- **ikt:** A controller adds throttle or brake to hold speed. Correction: starting it seeds the controller with your current throttle, which can surge while you still hold the pedal.
- **MozaVI:** Ported without that seed.
- **Differences and why:** [Choice] MozaVI avoids the surge.
- **Plan:** Option (small): `[cruise] CruiseIkt=0`.

### 4.16 Cruise control: set speed (Different)
- **ikt:** Button sets speed to a stored value (`CruiseControlSpeed=36` m/s) or the current speed.
- **MozaVI:** Current speed only.
- **Plan:** Option (small): `[cruise] CruiseSpeed=36`, `CruiseFromCurrent=1`, `CruiseResume=0`.

### 4.17 Cruise control: turning off (Different)
- **ikt:** Brake, or clutch above 0.25.
- **MozaVI:** Brake, or clutch above 0.55, even without a clutch pedal.
- **Differences and why:** [Bug]
- **Plan:** Fix (small): 0.25, and only with `ClutchPedal=1`.

### 4.18 Adaptive cruise (Missing)
- **ikt:** Slows for a car ahead using a ray test. Correction: distance is from the car's centre, and the rotation-speed native works.
- **MozaVI:** None. [Not yet]
- **Plan:** Port (medium): `[cruise] Adaptive=0`, `CruiseAdaptiveFixRay=1`.

### 4.19 Speed limiter (Partial)
- **ikt:** Caps speed by cutting throttle only when your throttle is above the limiter's output.
- **MozaVI:** Ported. Bugs: missing "throttle above limit" check; creep can push past the cap.
- **Differences and why:** [Bug]
- **Plan:** Fix (small).

### 4.20 Where the assist throttle goes (Different)
- **ikt:** Directly in the car.
- **MozaVI:** Through game input at 19 Hz.
- **Plan:** Option (medium): `[pedals] PhysicsThrottle=0` (9.9).

### 4.21 AWD traction control (Missing)
- **ikt:** For AWD cars, shifts drive to the axle with grip.
- **MozaVI:** None. Possible by moving rec+0x2c. [Not yet]
- **Plan:** Port (large).

### 4.22 AWD oversteer/understeer help (Missing)
- **ikt:** Shifts drive front or rear to fight slides.
- **Plan:** Port (large) with 4.21.

### 4.23 AWD custom split (Missing)
- **ikt:** Per-car front/rear drive split.
- **Plan:** Port (large) with 4.21.

### 4.24 AWD gauge (Not applicable)
- **ikt:** Gauge texture on the HUD.
- **MozaVI:** No texture HUD. [Choice]
- **Plan:** Skip; show as text with 4.21 if wanted.

### 4.25 Per-vehicle assist settings (Missing)
- **ikt:** Assists set per car.
- **Plan:** With per-vehicle files (8.22).

### 4.26 BRK lamp (Missing) - missed earlier
- **ikt:** Lamp when the handbrake is on.
- **Plan:** Option (small) in the overlay.

### 4.27 Cruise control menu page (Partial) - missed earlier
- **ikt:** Active toggle, speed, max acceleration (0.5-40, default 4).
- **MozaVI:** Partial.
- **Plan:** Port (small): `[cruise] MaxAccel=4`.

### 4.28 LSD status and launch instructions (Missing) - missed earlier
- **ikt:** Help text and LSD status line.
- **Plan:** Port (small) with 4.8/4.13.

---

## 5. Steering and force feedback (FFB)

Big picture: in ikt, the mod itself computes FFB and sends it to the wheel through DirectInput. In MozaVI, the GTAMOZA app and its ffb-host compute FFB from telemetry, using the Bridge.cs model. So most ikt FFB features are "missing" in the sense that the app uses a different model, not that the wheel has no FFB. The plan is to add ikt's model to the app as a selectable mode, fed by a new FFB packet on UDP port 29758. Correction (port review): 29758 is not a free port. It is where ffb-host already sends its wheel-axis JSON to the app. Both now share it: the app reads the first bytes ("MZFB" = MozaVI's packet, "{" = the host's axis JSON) and passes each to its handler (FFB-PACKET.md, "Transport").

### 5.1 Steering ratio and soft lock (Different)
- **ikt:** 1:1 steering. Wheel rotation is set per vehicle type: car 720, bike 180, boat 360 degrees. Steering angle follows the rim.
- **MozaVI:** Fixed 50 degree steering mapping (Bridge.cs). Rotation set in the MOZA app.
- **Differences and why:** [Choice] Bridge.cs baseline. Correction: the app's linearity setting of about 72.5 equals gamma 1.0, not 50.
- **Plan:** Option (medium): `[steering] Mode=bridge|ikt`, `SoftLockCar=720`, `SoftLockBike=180`, `SoftLockBoat=360`, `Gamma=1.0`, `AngleMax=0` (0 = per car), `SteeringMult=1.0`.

### 5.2 Steering gamma and deadzone (App side)
- **ikt:** Steering gamma and deadzone in the mod. Correction: there is no INVERT key; inversion is done by swapping min and max during calibration.
- **MozaVI:** Done in the MOZA app.
- **Plan:** None.

### 5.3 Anti-deadzone for steering (Missing)
- **ikt:** Adds a minimum to the game's steering input to beat the game deadzone.
- **MozaVI:** None.
- **Plan:** Option (small): `[steering] AntiDeadzone=0`.

### 5.4 Steering multiplier (Missing)
- **ikt:** `SteeringMult` scales the steering angle.
- **Plan:** Option (small) with 5.1.

### 5.5 Taking over steering from the game (Same)
- **ikt / MozaVI:** Both patch out the game's own steering smoothing so the rim drives the wheels directly (MozaVI through the wheel-steer hook).
- **Plan:** None.

### 5.6 Steering with the engine off (Partial)
- **ikt:** Writes the steering angle directly when the engine is off, so the wheels still turn.
- **MozaVI:** Partial.
- **Plan:** Port (small).

### 5.7 Changing vehicles (Partial)
- **ikt:** Resets steering and FFB state per car.
- **MozaVI:** Partial reset.
- **Plan:** Port (small).

### 5.8 Self-aligning torque (SAT) (Missing)
- **ikt:** Main FFB force from the front tyre slip angle and load.
- **MozaVI:** App uses Bridge.cs forces from speed and lateral acceleration.
- **Differences and why:** [App] [Choice] Most inputs already exist in telemetry (W_VLONG, LOAD, SLIP, COMPRESSION). Only two fields (+0xb90, +0xb70) are new.
- **Plan:** Port (large): part of the ikt FFB model in the app.

### 5.9 SAT response curve (Missing)
- **ikt:** Curve shaping the SAT.
- **Plan:** With 5.8.

### 5.10 Long-slip effect (Missing)
- **ikt:** FFB lightens under wheelspin or lock.
- **Plan:** With 5.8.

### 5.11 Speed weighting (Missing)
- **ikt:** FFB weight changes with speed.
- **Plan:** With 5.8.

### 5.12 Burst tyre grip effect (Missing)
- **ikt:** Burst tyres change the FFB.
- **Plan:** With 5.8; tyre burst native exists.

### 5.13 Road detail (Different)
- **ikt:** Detail from suspension movement.
- **MozaVI:** App detail model.
- **Plan:** Option with 5.8.

### 5.14 Damper (Different)
- **ikt:** Damper strong at standstill, fading with speed. Burst tyres lower it (x0.75 / x0.5).
- **MozaVI:** App damper; its gate is fully open from about 2.55 m/s.
- **Plan:** Option with 5.8.

### 5.15 Soft lock force (Missing)
- **ikt:** A wall force at the end of the steering range.
- **MozaVI:** Hardware lock from the MOZA app only.
- **Plan:** With 5.1/5.8.

### 5.16 Collision effect (Different)
- **ikt:** Jolt on impact.
- **MozaVI:** App collision effect, different shape.
- **Plan:** Option with 5.8.

### 5.17 Stall jolt (Missing)
- **Plan:** See 3.1: `[ffb] StallJolt=0`.

### 5.18 FFB with other input devices (Missing)
- **ikt:** Simple damper (raw 40/10000) when driving with keyboard or pad.
- **MozaVI:** Wheel only. [Hardware]
- **Plan:** Skip unless the controller layer is ported.

### 5.19 FFB in water (boats) (Missing)
- **ikt:** Boat force model.
- **Plan:** Port (large).

### 5.20 AntiDeadForce (Missing)
- **ikt:** Minimum force to overcome the wheel's own deadzone. Tip: set it to the highest value before the rim moves.
- **Plan:** With 5.8. The MOZA app may already have this.

### 5.21 Force lookup table (LUT) (Missing)
- **ikt:** Linearisation table for the wheel.
- **Plan:** With 5.8.

### 5.22 FFB gains (App side)
- **ikt:** Gain settings in the mod.
- **MozaVI:** In the GTAMOZA app.
- **Plan:** None.

### 5.23 Per-vehicle steering (Missing)
- **ikt:** Per-car soft lock and steering reduction (`CSSteeringReduction`).
- **Plan:** With per-vehicle files (8.22).

### 5.24 Custom pad steering (Missing)
- **ikt:** Smoothed steering for controllers.
- **MozaVI:** Wheel only. XInput is already read, so not a blocker.
- **Plan:** Port (large), only if a pad mode is wanted.

### 5.25 Countersteer assist (Missing)
- **ikt:** Helps countersteer on controllers.
- **Plan:** With 5.24.

### 5.26 Mouse steering (Not applicable)
- **ikt:** Steer with the mouse; disables look left/right and up/down.
- **MozaVI:** [Hardware]
- **Plan:** Skip.

### 5.27 Steering wheel bone rotation (Missing)
- **ikt:** Turns the in-car steering wheel model to match the rim.
- **MozaVI:** None. Bone write not found. [GTA VI]
- **Plan:** Blocked.

### 5.28 Driver hand animation sync (Missing)
- **ikt:** Driver's arms follow the rim.
- **Plan:** Blocked (same as 5.27).

### 5.29 FFB debug display (Missing)
- **ikt:** FFB values on screen (`DEBUG.DisplayInfo`, not a separate FFB key).
- **Plan:** With 5.8 in the app.

### 5.30 Logitech LEDs (Not applicable)
- **MozaVI:** MOZA hardware. [Hardware]
- **Plan:** Skip (see 6.28 for RPM LEDs).

### 5.31 How force gets to the wheel (Different)
- **ikt:** DirectInput from inside the game.
- **MozaVI:** UDP telemetry to the app, which drives the wheel.
- **Plan:** Port (large): new packet on 29758 with the ikt inputs. 29758 is the ffb-host axis-feed port; the packet shares it, told apart by its "MZFB" start (see the section 5 note).

### 5.32 Which vehicles get FFB (Different) - missed earlier
- **ikt:** Car, bike, boat domains.
- **MozaVI:** Cars and anything with wheels.
- **Plan:** Option (small): `[steering] IktDomains=0`.

### 5.33 Which input steers (Different) - missed earlier
- **ikt:** Detects the last used device.
- **MozaVI:** Wheel always.
- **Plan:** Option: `[steering] InputDetect=0` (with 6.1).

### 5.34 Blocking arcade controls (Missing) - missed earlier
- **ikt:** Disables game controls that fight the wheel.
- **MozaVI:** `DISABLE_CONTROL_ACTION` not found. [GTA VI]
- **Plan:** Blocked.

### 5.35 Reset on pause (App side) - missed earlier
- **MozaVI:** App mutes FFB when telemetry stops (1.5 s).
- **Plan:** None.

### 5.36 FFB device setup (App side) - missed earlier
- **MozaVI:** In the app.
- **Plan:** None.

---

## 6. Input and bindings

ikt reads the wheel, keyboard and controller itself. MozaVI gets wheel buttons and axes from the GTAMOZA app over UDP (port 29757). This is the root of most differences here. [App]

### 6.1 Last-used input detection (Different)
- **ikt:** Switches between wheel, keyboard and pad based on what you touched last. Correction: with `DisableInputDetect` you get a manual "Active input" selector, and keys only work when the game window has focus.
- **MozaVI:** Wheel always.
- **Plan:** Option (medium): `[input] AutoDetect=0`.

### 6.2 How bindings are set (Partial)
- **ikt:** In-game wizard: press a button to bind. BACKSPACE cancels; RIGHT skips a gear in the H-pattern wizard. Hat switch has 8 directions (ids 3600-31500).
- **MozaVI:** Button numbers in the ini or the app.
- **Plan:** Port (small): document button numbers; wizard later.

### 6.3 Shift buttons (Partial)
- **ikt:** Shift up/down buttons, keys and pad.
- **MozaVI:** Wheel paddles. Bug: pressing both paddles for the combo also shifts.
- **Differences and why:** [Bug]
- **Plan:** Fix (small): suppress the shift when the combo fires.

### 6.4 Keyboard controls (Missing)
- **ikt:** Full key set for shifting, clutch, engine, etc.
- **MozaVI:** None.
- **Plan:** Option (medium): `[keys] Enable=0` plus one key per action.

### 6.5 Controller tap/hold layer (Missing)
- **ikt:** Pad buttons with tap and hold actions.
- **MozaVI:** None. Also blocked: hiding pad shifts from the game needs larp's button claim (G-096).
- **Plan:** Skip unless wanted.

### 6.6 Controller analog clutch/throttle (Missing)
- **ikt:** Triggers as pedals.
- **Plan:** With 6.5.

### 6.7 Clutch sources (Partial)
- **ikt:** Pedal axis, button, key, pad.
- **MozaVI:** Pedal axis only.
- **Plan:** With 3.26 and 6.4.

### 6.8 Handbrake sources (Partial)
- **ikt:** Axis, button, key.
- **MozaVI:** Axis and button.
- **Plan:** With 3.16/3.17.

### 6.9 Engine button (Partial)
- **ikt:** Button, key, pad.
- **MozaVI:** Wheel button.
- **Plan:** With 6.4.

### 6.10 Toggle MT button (Partial)
- **ikt:** Button, key, pad.
- **MozaVI:** Wheel button and app.
- **Plan:** See 8.37 for the on-foot bug.

### 6.11 Shift mode button (Partial)
- **ikt:** Cycles S/H/A. Correction: `IktAutomatic` defaults to off in code, but your ini sets 1.
- **MozaVI:** Manual/auto toggle.
- **Plan:** With the H-pattern (1.14, 1.16).

### 6.12 H-pattern shifter (Missing)
- **ikt:** Buttons per gear, plus R.
- **Plan:** Port (medium). See 1.16-1.18.

### 6.13 P/R/N/D buttons (Missing)
- **Plan:** See 2.5.

### 6.14 Indicators (Partial)
- **ikt:** Buttons for left, right, hazard.
- **MozaVI:** Partial through game input.
- **Plan:** Option (small): MozaVI-owned indicators with self-cancel after a turn.

### 6.15 Horn button (Missing)
- **Plan:** Option (small): `[buttons] Horn=0`.

### 6.16 Lights button (Missing)
- **ikt:** Lights, high beams, flash.
- **MozaVI:** None. Lights native exists; high beams not found.
- **Plan:** Option (small): `[buttons] Lights=0`. High beams blocked.

### 6.17 Look and camera buttons (Missing)
- **Plan:** Option (small): `[buttons] LookBack=0`, `LookLeft=0`, `LookRight=0`, `Camera=0`.

### 6.18 Auto look-back button (Missing)
- **Plan:** See 3.23.

### 6.19 Radio buttons (Missing)
- **Plan:** Option (small): `[buttons] RadioNext=0`, `RadioPrev=0`. Radio off blocked.

### 6.20 Assist toggle buttons (Missing)
- **Plan:** See 4.11.

### 6.21 Cruise buttons (Different)
- **ikt:** `CruiseControl`, set speed `CruiseControlSpeed=36`, `CruiseControlMaxAcceleration=4`, `CruiseControlAdaptive`.
- **MozaVI:** One cruise button.
- **Plan:** See 4.15-4.18, 4.27.

### 6.22 Button sends a keyboard key (TO_KEYBOARD) (Missing)
- **ikt:** Any wheel button can send a key. Correction: only one key per button loads.
- **Plan:** Option (small): `[keys] Button{N}=` list.

### 6.23 Axis calibration (App side)
- **MozaVI:** MOZA app.
- **Plan:** None.

### 6.24 Steering deadzone (App side)
- **ikt:** Default 2% (not 1% as some docs say).
- **MozaVI:** MOZA app.
- **Plan:** None.

### 6.25 Pedal gamma (Different)
- **Plan:** See 3.21.

### 6.26 Pedal mapping (Partial)
- **ikt:** Combined or split pedals, writes ThrottleP/BrakeP fields.
- **MozaVI:** Game input injection.
- **Differences and why:** Brake-light native and ThrottleP/BrakeP fields not found. [GTA VI]
- **Plan:** Partly blocked.

### 6.27 Plugging the wheel in and out (App side)
- **MozaVI:** ffb-host already re-acquires the wheel. Missing: rescan on device arrival; zero FFB when the game loses focus.
- **Plan:** App (small).

### 6.28 RPM LEDs (Missing)
- **ikt:** Logitech LEDs.
- **MozaVI:** No redline/max rpm field in telemetry.
- **Plan:** Option (small): add `rpm` and `redline` to telemetry; app drives MOZA LEDs.
- **Port status:** Moved to blocked. MozaVI now sends `engineRpm` and `redline`, but the app has no known way to light the MOZA rim's LEDs. See "Cannot port yet" 14.

### 6.29 Stop pad shake (Missing) - missed earlier
- **ikt:** Stops controller rumble while driving with a wheel.
- **Plan:** Option (small): `[input] StopPadShake=0`, using `STOP_CONTROL_SHAKE` (0x38C16A305E8CDC8D).

### 6.30 Menu shortcuts (Different) - missed earlier
- **ikt:** Typed cheat string opens the menu.
- **MozaVI:** App or hotkey.
- **Plan:** Option (small): `[menu] CheatString=` (empty = off).

---

## 7. HUD, telemetry and NPC features

ikt draws its HUD inside the game. MozaVI draws its own overlay window and sends telemetry to the app. Game draw natives (_DRAW_RECT, _DRAW_SPRITE) exist but are not verified, so the own window is a choice backed by lack of verified paths. [Choice] [GTA VI]

### 7.1 When the HUD shows (Partial)
- **ikt:** Only in a vehicle with wheels, driver seat.
- **MozaVI:** Whenever telemetry is live; also shows with no wheels.
- **Plan:** Fix (small): require wheels > 0. Option `[hud] Always=1`.

### 7.2 Gear display (Partial)
- **ikt:** Gear number; top gear in red (255,63,63).
- **MozaVI:** Gear number, no top-gear colour.
- **Plan:** Option (small): `[hud] TopGearColor=255,63,63`.

### 7.3 Shift mode display (Same)
- **ikt / MozaVI:** S/H/A letter (MozaVI: M/A).
- **Plan:** None.

### 7.4 Speedometer (Partial)
- **ikt:** Speed from the dash value, km/h or mph.
- **MozaVI:** Speed of the body (`GET_ENTITY_SPEED`). Correction (port review): an earlier note said MozaVI showed the drivetrain speed; it never did. ikt's drivetrain speed (`UseDrivetrain`, its default on cars without a dash speedo) reads high during a burnout and 0 when the wheels lock.
- **Plan:** Option (small): `[hud] SpeedoUseDrivetrain=0` (default: the body speed, as MozaVI always showed; 1 = ikt's driven-wheel speed), `Speedo=kph|mph|ms|off`.

### 7.5 RPM bar (Partial)
- **ikt:** Bar with redline colour (255,92,0). Correction: on stall the colour fade starts from white.
- **MozaVI:** Bar, simpler colours.
- **Plan:** Option (small): colours as ikt.

### 7.6 HUD styling (Partial)
- **ikt:** Position, size, font, colours per element.
- **MozaVI:** Fewer options.
- **Plan:** Port (small) as needed.

### 7.7 Dashboard lamps (Partial)
- **ikt:** ABS, TCS, ESP, BRK, LC. Correction: LC forces the TCS lamp only when TCS is off.
- **MozaVI:** ABS, TCS.
- **Plan:** With area 4.

### 7.8 Downshift protection notice (Different)
- **ikt:** Text notice.
- **MozaVI:** Log and overlay text.
- **Plan:** Option (small): `[hud] DsProtStyle=text|flash|off`.

### 7.9 Wheel and pedal display (Missing)
- **ikt:** Shows rim angle and pedal bars.
- **Plan:** Port (medium) in the overlay.

### 7.10 FFB bar (App side)
- **Plan:** App (large, with 5.8).

### 7.11 Mouse steering bar (Not applicable)
- **Plan:** Skip.

### 7.12 DashHook (dashboard gauges in the car) (Missing)
- **ikt:** Uses another mod to drive in-car gauges.
- **Plan:** Blocked (no DashHook for GTA VI).

### 7.13 SimHub UDP output (Different)
- **ikt:** Sends Codemasters format on port 20777.
- **MozaVI:** Own JSON telemetry on 29755.
- **Differences and why:** [Choice] Codemasters format would let SimHub read it directly. Halve both lateral and forward G when mapping.
- **Plan:** Option (medium): `[telemetry] Codemasters=0`, `Port=20777`.

### 7.14 Notification mechanism (Partial)
- **ikt:** Game notifications. Correction: one global handle; any "replace" message replaces the last of any kind.
- **MozaVI:** Overlay text and log.
- **Plan:** Port (small) with 8.40.

### 7.15 Notification list (Partial)
- **ikt:** Messages for MT on/off, mode, assists, cruise.
- **MozaVI:** Most present; cruise messages differ.
- **Plan:** Port (small).

### 7.16 Timers (Missing)
- **ikt:** User timers (e.g. 0-100) in the developer menu: `Timer{N}Unit`, `LimA`, `LimB`, `Tolerance`, rising and falling.
- **Plan:** Option (small): `[timers]` list.

### 7.17 Debug info (Partial)
- **ikt:** Many debug readouts (`DEBUG.DisplayInfo`).
- **MozaVI:** Log and drive CSV.
- **Plan:** Port (small).

### 7.18 Gearing info (Missing)
- **ikt:** Gear ratios and top speeds on screen.
- **Plan:** Port (small) with 7.17.

### 7.19 Per-wheel info (Missing)
- **ikt:** Per-wheel slip, load, brake.
- **Plan:** Port (small) with 7.17.

### 7.20 Traction and surface display (Partial)
- **ikt:** Surface material and grip.
- **MozaVI:** Present, but flickers.
- **Plan:** Fix (small).

### 7.21 G-force display (Missing)
- **ikt:** G meter. Correction: needs the centripetal part from world velocity change; halve lateral G too; no extra +1 g.
- **Plan:** Option (small).

### 7.22 NPC gearbox (Not applicable)
- **ikt:** Fake gearbox sounds for NPC cars (own thread).
- **Plan:** Skip. [GTA VI]

### 7.23 NPC brake lights (Not applicable)
- **Plan:** Skip (brake-light native not found).

### 7.24 Assists only for the driver (Partial)
- **ikt:** Assists act only when you drive.
- **MozaVI:** Assists can act when you are a passenger.
- **Differences and why:** [Bug]
- **Plan:** Fix (small): driver check.

### 7.25 NPC info overlay (Missing)
- **ikt:** Shows other cars' gear and rpm.
- **Plan:** Port (large), low value.

### 7.26 Dashboard style (Different)
- **ikt:** Gauge textures.
- **MozaVI:** Text overlay.
- **Plan:** See 7.31.

### 7.27 Update check notice (Not applicable)
- **Plan:** Skip.

### 7.28 Hide HUD when the player is not available (Missing) - missed earlier
- **ikt:** HUD hidden in cutscenes, when arrested, dead.
- **Plan:** With 8.30.

### 7.29 FFB debug (App side) - missed earlier
- **Plan:** App.

### 7.30 AWD debug (Missing) - missed earlier
- **Plan:** With 4.21.

### 7.31 Texture icons (Missing) - missed earlier
- **ikt:** PNG icons for lamps and gauges.
- **Plan:** Option (medium): load user-supplied PNGs in the overlay.

---

## 8. Menu, settings and main loop

### 8.1 Start-up checks (Different)
- **ikt:** Checks game version and patterns; disables features that fail.
- **MozaVI:** Hooks verified by larp/ViceHook at load; one version (1.0.2.1).
- **Plan:** None.

### 8.2 Mod folder (Partial)
- **ikt:** `ManualTransmission\` folder next to the game.
- **MozaVI:** Plugin folder with its ini.
- **Plan:** None.

### 8.3 Settings files (Partial)
- **ikt:** `settings_general.ini`, `settings_controls.ini`, `settings_wheel.ini`, per-vehicle folder.
- **MozaVI:** One ini plus app settings.
- **Plan:** Keep one ini; add per-vehicle folder (8.22).

### 8.4 When settings are saved (Different)
- **ikt:** On every menu change.
- **MozaVI:** On menu close / app save.
- **Plan:** None.

### 8.5 Menu (Partial)
- **ikt:** In-game menu (NativeUI style).
- **MozaVI:** Own overlay menu plus the app.
- **Plan:** Add missing pages below.

### 8.6 Shifting blocked while in menus or on the phone (Partial)
- **ikt:** Correction (port review): ikt's `Controller.IgnoreShiftsUI` (on by default) drops only controller shift taps while a menu or the phone is open. Its wheel and keyboard shift buttons still shift.
- **MozaVI:** Ignores shifts in its own menu only.
- **Plan:** Option (small): `[gearbox] IgnoreShiftsUI=0`, using `IS_PED_RUNNING_MOBILE_PHONE_TASK` (0x2AFE52F782F25775). This is MozaVI's extension of ikt's rule to the wheel paddles, so it is off by default. ikt's own rule for the pad came with the controller layer as `[controller] IgnoreShiftsUI=1`.

### 8.7 Status rows at the top of the menu (Missing)
- **ikt:** Shows MT state, mode, device.
- **Plan:** Port (small).

### 8.8 Enable MT (Partial)
- **ikt:** Turning MT on sets N only if `DefaultNeutral` is on.
- **MozaVI:** Also forces N when you are in R. Correction from the verifier.
- **Plan:** Option (small): match ikt.

### 8.9 Gearbox selector (Partial)
- **ikt:** S/H/A.
- **MozaVI:** Manual/auto.
- **Plan:** With H-pattern.

### 8.10 Active input selector (App side)
- **Plan:** With 6.1.

### 8.11 Features page (Partial)
- **ikt:** Toggles for stall, damage, lock, cut, blip, protect, hill gravity.
- **MozaVI:** Some present.
- **Plan:** Add rows as features are ported.

### 8.12 Finetuning page (Partial)
- **ikt:** Clutch threshold, stall values, rpm damage.
- **MozaVI:** Bug: `ClutchThreshold` is in the ini but not in the menu.
- **Plan:** Fix (small).

### 8.13 Shifting options page (Partial)
- **Plan:** Add rows (ClutchShiftS, cut, blip settings).

### 8.14 Automatic finetuning page (Partial)
- **Plan:** See 2.22 (ranges, ATCU row).

### 8.15 Gameplay assists page (Partial)
- **ikt:** Hill gravity, auto look-back, hide player.
- **MozaVI:** Partial. Correction: hill gravity natives exist.
- **Plan:** Port (small).

### 8.16 Misc page (Missing)
- **ikt:** Update check, UDP, etc.
- **Plan:** Port (small) for useful rows.

### 8.17 Controls tree (App side)
- **Plan:** None.

### 8.18 Assists tree (Partial)
- **Plan:** Add with area 4.

### 8.19 HUD tree (Partial)
- **Plan:** Add with area 7.

### 8.20 Developer page (Partial)
- **ikt:** Debug toggles, timers (`Timer{N}Unit/LimA/LimB/Tolerance`, rising and falling).
- **Plan:** Port (small) with 7.16/7.17.

### 8.21 Update checker (Missing)
- **ikt:** Checks for new versions (compares version text, so "1.10" < "1.9").
- **Plan:** Skip.

### 8.22 Per-vehicle config files (Missing)
- **ikt:** `Vehicles\*.ini` keyed by model (and plate).
- **MozaVI:** Global only.
- **Plan:** Port (medium): `MozaVI-Vehicles\*.ini` keyed by model hash. No plate native found.

### 8.23 Per-vehicle inheritance (Missing)
- **ikt:** Vehicle file overrides only listed keys; rest from global.
- **Plan:** With 8.22.

### 8.24 Per-vehicle menu (Missing)
- **ikt:** Create/edit configs for the current car.
- **Plan:** With 8.22.

### 8.25 TrainerV (Missing)
- **ikt:** Support for another mod's trainer.
- **Plan:** Skip.

### 8.26 DashHook and other mod hooks (Not applicable)
- **Plan:** Skip.

### 8.27 Unload (Same)
- **ikt / MozaVI:** Restore patches on unload.
- **Plan:** None.

### 8.28 NPC thread (Not applicable)
- **Plan:** Skip.

### 8.29 Main loop (Different)
- **ikt:** Every frame.
- **MozaVI:** Script tick at ~19 Hz plus physics-rate hooks.
- **Differences and why:** [GTA VI]
- **Plan:** None.

### 8.30 Player availability (Missing)
- **ikt:** Pauses MT when arrested, dead, in cutscene. Correction: ikt does not release the gear then. `IS_PLAYER_BEING_ARRESTED` takes a Ped.
- **Plan:** Option (small): `[misc] PlayerCheck=0`.

### 8.31 Vehicle availability (Partial)
- **Plan:** Port (small).

### 8.32 Reset on vehicle change (Partial)
- **Plan:** Port (small).

### 8.33 Vehicle type filter (Partial)
- **ikt:** Cars, bikes, boats, (not trains in practice), amphibious.
- **MozaVI:** Model info +0x1dc gives the type; amphibious types 6/7.
- **Plan:** Port (small).

### 8.34 SimpleBike (Missing)
- **Plan:** See 3.27.

### 8.35 Electric and CVT cars (Missing)
- **ikt:** No gears for electric; CVT stepping.
- **MozaVI:** Correction: turning MT on (or switching mode) in a car with 1 gear or less locks the gear, because the early return comes after those blocks. [Bug]
- **Plan:** Fix (small) the lock. CVT/electric blocked (9.22).

### 8.36 Pause (Missing)
- **ikt:** Resets FFB and state on pause.
- **MozaVI:** Correction: nothing releases the gear pin when the drivetrain goes stale. The app mutes FFB after 1.5 s.
- **Plan:** Fix (small): release on stale. Detect pause with `INPUT_FRONTEND_PAUSE` (0xD82E0BD2) / alternate (0x4A903C11), or pause bytes.

### 8.37 MT toggle while on foot (Partial)
- **ikt:** Only in a vehicle.
- **MozaVI:** Works on foot. [Bug]
- **Plan:** Fix (small).

### 8.38 Assist hotkeys (Partial)
- **ikt:** Cruise uses the stored speed. Cycle: next = (count == 0) ? 3 : count - 1.
- **Plan:** With 4.11/4.16.

### 8.39 Engine on entering and exiting (Partial)
- **Plan:** See 3.5.

### 8.40 Notifications level (Partial)
- **Plan:** Option (small): `[hud] NotifyLevel=1`.

### 8.41 Keyboard bindings (Missing) - missed earlier
- **Plan:** See 6.4.

### 8.42 Keyboard indicators (Different) - missed earlier
- **Plan:** See 6.14.

### 8.43 Stop pad shake (Missing) - missed earlier
- **Plan:** See 6.29.

### 8.44 RPM LEDs (App side) - missed earlier
- **Plan:** See 6.28. Blocked: no known way to drive the MOZA LEDs.

### 8.45 Menu navigation keys (Partial) - missed earlier
- **Plan:** Option (small): `[menu] Key=`, `X=`, `Y=`.

### 8.46 Throttle start with MT off (Partial) - missed earlier
- **Plan:** Fix with 3.3.

---

## 9. Vehicle data and memory

ikt reads and writes GTA V car memory at known offsets. MozaVI uses GTA VI offsets found by reverse engineering, plus hooks. Where ikt writes a value every frame, MozaVI often has to use a hook or game input instead. [GTA VI]

### 9.1 How car memory is reached (Different)
- **ikt:** Pattern scans for GTA V offsets.
- **MozaVI:** Fixed offsets for 1.0.2.1 and hooks via larp/ViceHook.
- **Plan:** None.

### 9.2 When patches are active (Different)
- **ikt:** Patches only while you have control (`IS_PLAYER_CONTROL_ON`).
- **MozaVI:** Hooks always installed; logic gated per tick.
- **Plan:** Blocked (control native not found); 8.30 covers most cases.

### 9.3 RPM read (Same)
- **ikt / MozaVI:** Read rpm each tick. MozaVI rebuilds 0.2-1.0 from engine speed (eng+0x34, +0x70, +0x74).
- **Plan:** Fix (small): check a possible factor bug with eng+0xd0.

### 9.4 RPM write (Partial)
- **ikt:** Writes rpm for fake revs and the limiter. Correction: ikt has no LimiterBounce setting; bounce conditions differ.
- **MozaVI:** Writes rpm.
- **Plan:** See 3.13.

### 9.5 Gear read (Same)
- **Plan:** None.

### 9.6 Gear write (Same)
- **ikt / MozaVI:** Pin the gear (MozaVI by narrowing the gear range; N by zeroing the effective ratio +0x84).
- **Plan:** Option: instant-upshift hook (0x14519b080).

### 9.7 Gear top speeds (Same)
- **Plan:** None.

### 9.8 Clutch value (Partial)
- **ikt:** Correction: ikt's clutch above 1st runs 1.0 down to 0.6, and is negative at full press (to disconnect).
- **MozaVI:** Clutch 0..1; no disconnect at full press.
- **Plan:** Fix (small) with 3.11; harden with +0x50/+0x54.

### 9.9 Throttle field (Different)
- **ikt:** Writes the car's throttle each frame. Correction: `ThrottleControl` patches the ThrottleP store.
- **MozaVI:** Game input at 19 Hz. A throttle hook is known.
- **Plan:** Option (medium): `[pedals] PhysicsThrottle=0`, `BlipMode=throttle|match`.

### 9.10 Turbo (Missing)
- **ikt:** Reads and writes turbo pressure.
- **Plan:** Blocked (field not found).

### 9.11 Wheel spin read (Same)
- **Plan:** None.

### 9.12 Engine and wheel state flags (Same)
- **ikt / MozaVI:** Engine running, wheel on ground, etc.
- **Plan:** None.

### 9.13 Speed estimates (Partial)
- **ikt:** "Non-locked" wheel speed and an estimated speed.
- **MozaVI:** Drivetrain speed.
- **Plan:** Port (small).

### 9.14 Suspension (Partial)
- **ikt:** Suspension travel for road detail (`DetailMAW`).
- **MozaVI:** Compression in telemetry.
- **Plan:** With 5.13.

### 9.15 Steering (Different)
- **ikt:** Correction: writes the steering input; writes the angle only with the engine off. 720 degree lock by default; per-car lock only with a vehicle config.
- **MozaVI:** Wheel-steer hook, fixed mapping.
- **Plan:** See 5.1.

### 9.16 Handling data (Partial)
- **ikt:** Reads shift time and more. Correction: 900 ms base shift time times the upgrade factor.
- **MozaVI:** Partial.
- **Plan:** Port (medium): handling reader.

### 9.17 Brake write (Partial)
- **ikt:** Writes per-wheel brake.
- **MozaVI:** Brake-pass hook, rec+0x38.
- **Plan:** None; this is the basis for area 4.

### 9.18 Wheel power (Partial)
- **ikt:** Writes per-wheel power.
- **MozaVI:** rec+0x2c in the brake-pass hook. Engine braking differs (3.8).
- **Plan:** With 3.8/4.8.

### 9.19 ABS flags (Partial)
- **ikt:** Correction: ABS counted if any of 4 bits is set; lamp inferred.
- **Plan:** With 4.2.

### 9.20 Handbrake (Partial)
- **ikt:** Correction: the game's handbrake force likely follows the input.
- **MozaVI:** On/off at 55%; rec+0x3c.
- **Plan:** See 3.16.

### 9.21 Dash speed (Different)
- **Plan:** See 7.4.

### 9.22 Vehicle class and type (Partial)
- **ikt:** Car, bike, boat, CVT, electric, no clutch.
- **MozaVI:** Model info +0x1dc for type. Gearbox byte +0xf5 might mean "gearless". No CVT/electric flag.
- **Plan:** RE: confirm +0xf5; find CVT/electric flags.

### 9.23 Body acceleration (Partial)
- **ikt:** From velocity change per frame.
- **MozaVI:** Partial. `GET_FRAME_TIME` exists.
- **Plan:** With 7.21.

### 9.24 Tyre contact (Partial)
- **ikt:** Correction: a burst tyre makes the damper lower (x0.75 / x0.5).
- **Plan:** With 5.14.

### 9.25 Wheel spin write (Missing)
- **ikt:** Writes wheel spin for burnouts and locks.
- **Plan:** Port (medium) if a field is found; else use brake/drive.

### 9.26 Light states (Partial)
- **ikt:** Lights, high beam, brake lights.
- **MozaVI:** Correction: `SET_VEHICLE_LIGHTS` (0x629F0A0E952CAE7D) exists; only high beams and brake lights are blocked.
- **Plan:** With 6.16.

### 9.27 Debug readouts (Missing)
- **Plan:** With 7.17.

### 9.28 In-gear limiter (Missing) - missed earlier
- **Plan:** See 3.14.

### 9.29 AWD data (Missing) - missed earlier
- **Plan:** See 4.21.

### 9.30 Bone writes (Missing) - missed earlier
- **Plan:** Blocked (5.27).

### 9.31 ikt's UDP output (Different) - missed earlier
- **Plan:** See 7.13.

---

## 10. Extras found by the completeness check

### 10.1 Hide the player in first-person view (Missing)
- **ikt:** Hides the player model in first person so it does not block the view.
- **MozaVI:** None. Natives exist: `IS_FIRST_PERSON_CAMERA_ACTIVE` (0xA24C1D341C6E0D53), `SET_ENTITY_VISIBLE` (0x1794B4FCC84D812F).
- **Plan:** Option (small): `[misc] HidePlayerInFPV=0`.

### 10.2 Add-On Spawner cache (Not applicable)
- **ikt:** Reads another mod's car list.
- **Plan:** Skip.

### 10.3 Custom first-person camera (Not applicable)
- **ikt:** Removed from ikt in 5.6.0.
- **Plan:** Skip.

---

## Port plan

Rule for every batch: new options are off by default, so MozaVI keeps driving the way it does today until you turn them on. The exceptions are the bug fixes in batch 0, which change behaviour on purpose; each one says so. Numbers in brackets point to the feature above.

**Status (2026-12-10):** batches 0-3 are done in the code; batch 4 is not. Each item below starts with its status: **Done**, **Done, differs** (how it differs is in "Port status"), **Open** or **Blocked**. Nothing has been tested in the game yet; see `MOZAVI-TEST-LIST.md`.

### Batch 0: bug fixes (do first)

1. **Done.** Full clutch press disconnects the drive in any gear (3.11, 1.29, 9.8). `[gearbox] FullClutchDisconnect=1` (the plan said `[clutch]`; the key is in `[gearbox]`). 1 also covers the shift's own full clutch (ikt); 2 = the driver's clutch only; 0 = off. Changes behaviour; test on a car first.
2. **Done.** Clutch pedal has no effect in ikt's automatic: gearbox clutch, creep, engine braking, cut/blip, hill gravity (2.20, 3.7). Only matters with `ClutchPedal=1`.
3. **Done.** Upshift cut and downshift blip respect the clutch gate like ikt (1.11, 1.12).
4. **Done.** Two paddle presses in one tick give two shifts, not one (area 1).
5. **Done.** Pressing both paddles for the combo no longer also shifts (6.3). The press of the first paddle (up to 250 ms before) is undone; if its shift has already swapped gears, the box goes back through the clutch.
6. **Done.** Changing mode during a shift finishes or cancels it cleanly (1.14). Between the manual and ikt's automatic the shift runs on (ikt); to or from the game's gearbox it ends in its target gear.
7. **Done.** ABS steps aside during handbrake and burnout (4.1).
8. **Done.** TCS brake clamp at max torque, not 2x (4.4).
9. **Done.** Cruise cancels at clutch 0.25, and only with a clutch pedal (4.17). The Clutch button counts too.
10. **Done.** Speed limiter only cuts when your throttle is above its output; creep cannot pass the cap (4.19).
11. **Done.** Assists only act when you are the driver (7.24).
12. **Done.** MT toggle only works in a vehicle (8.37). The menu row still works anywhere, as ikt's menu.
13. **Done.** Throttle start works with clutch button/key, in the automatic and with MT off (3.3, 8.46).
14. **Done.** Limiter bounce: include the clutch, keep its timer, write engine throttle; `[engine] LimiterBounceHandbrake=0` (3.13).
15. **Done.** Handbrake button works with `ClutchPedal=0` (3.17).
16. **Done.** `ClutchThreshold` row added to the menu (8.12) (Gearbox: Clutch bite point).
17. **Done.** Cars with 1 gear or less no longer lock the gear when MT is turned on or the mode changes (8.35).
18. **Open (live check).** Check the possible engine-speed factor bug at eng+0xd0 (9.3). No code change was made: rpm is still built from eng +0x34, +0x70 and +0x74. Confirm in game that the HUD's rpm reaches the limiter at the limiter.
19. **Done.** HUD only shows in vehicles with wheels; `[hud] Always=1` keeps today's behaviour (7.1). Default 1, so nothing changes until you set 0.
20. **Done.** Release the gear pin when the drivetrain goes stale (pause, loading) (8.36). Also at once on the pause key, until the physics runs again.
21. **Done.** Enable MT only sets N when ikt would (8.8). `[gearbox] NeutralOnEnableInR=1` keeps today's behaviour (default 1).
22. **Done.** EcoRate floor 0.01 and ikt's menu ranges for the automatic and shift speed (2.7, 2.11, 2.22).
23. **Done.** Engine braking gates match ikt (signed speeds, no clutch factor) (3.8).
24. **Done.** Surface/traction readout stops flickering (7.20). `[debug] SurfaceSettle=2` (1 = the old behaviour).

### Batch 1: small options

Automatic:
1. **Done, differs.** ATCU: `[auto] UsingATCU=0`, with the rpm guard (`AtcuRpmCap=0.97`) (2.15-2.18).
2. **Done.** Braking and coasting: `[auto] BrakeClearsHang=0`, `BrakeHangRate=2.0`, `CoastDownshiftRPM=0` (2.19).
3. **Done.** Anti-hunting: `[auto] DownshiftHoldMult=0`, `KickdownMargin=0.9` (2.25).
4. **Done.** N to D: `[auto] NeutralToDrive=smart` (today) or `first` (ikt) (2.3).
5. **Done, differs.** Better skid test (lock exclusion, contact velocities): `[auto] SkidLockExclude=1`. Matches ikt; set 0 for today's test (2.10). A default change.
6. **Done.** Drive-log columns `engine_load, up_req, dn_req` (also `atcu_up, atcu_dn, skid_slip, skid_limit`); `[debug] HudAuto=0` (2.23).

Engine, clutch, pedals:

7. **Done.** `[gearbox] ClutchShiftS=0` (1.9, 3.24).
8. **Done.** `[buttons] Clutch=0` (3.26).
9. **Done.** `[engine] PushStartReverse=1`, `PushStartNeedsStall=0` (3.2). Reverse push start is new behaviour but only when stalled.
10. **Done, differs.** `[engine] EngineDamage=0`, `RPMDamage=0` (per second), `MisshiftDamage=20` (3.9).
11. **Done.** `[engine] InGearLimiter=0`, `FinalGearRPMLimit=1` (3.14).
12. **Done.** `[misc] HillGravity=0` (3.22).
13. **Done.** `[misc] AutoLookBack=0` (3.23).
14. **Done.** `[ffb] StallJolt=0`, app plays it on `stallSeq` (3.1), in both app FFB models.
15. **Done.** `[pedals] HandbrakeAnalog=0` (raw analog handbrake) (3.16).
16. **Done.** `[pedals] Mode=bridge` (today) or `ikt` (3.21).
17. **Done.** `[pedals] IktPedalLogic=0` (ikt forward/reverse pedal rules) (3.18, 3.20).

Assists and cruise:

18. **Done.** `[buttons] ToggleABS, ToggleTCS, ToggleESP, ToggleLSD, CycleAssists` (0 = off) (4.11).
19. **Done.** `[cruise] CruiseIkt=0`, `CruiseSpeed=36`, `CruiseFromCurrent=1`, `CruiseResume=0`, `MaxAccel=4`, menu Active row (4.15, 4.16, 4.27).
20. **Done.** `[assists] ABSNearLock=1`, `TCSBrakeAllWheels=0` (4.1, 4.4).
21. **Done.** BRK lamp and lamp list (4.12, 4.26): `[hud] BrkLamp=0`, `LampList=0`.

Input:

22. **Done.** `[buttons] Horn, Lights, LookBack, LookLeft, LookRight, Camera, RadioNext, RadioPrev` (0 = off) (6.15-6.19). The game controls they press are not yet seen to work.
23. **Done.** MozaVI-owned indicators with self-cancel: `[buttons] IndicatorSelfCancel=0` (6.14).
24. **Done.** `[keys] Button{N}=` (TO_KEYBOARD) (6.22).
25. **Done.** `[input] StopPadShake=0` (6.29).
26. **Done.** `[menu] CheatString=`, `Key=`, `X=`, `Y=` (6.30, 8.45).
27. **Done in part.** Telemetry fields `engineRpm` (the plan's `rpm`; the JSON's `rpm` stays the 0.2..1.0 value), `redline`, `neutral`, `mode`, `shiftHint` are sent. **Blocked:** app RPM LEDs (6.28): no known way to light the MOZA rim's LEDs ("Cannot port yet" 14).

HUD and menu:

28. **Done.** `[hud] TopGearColor=`, `Speedo=kph`, `SpeedoUseDrivetrain=0`, RPM colours (`RpmColors`), `DsProtStyle=text`, `NotifyLevel=1` (7.2, 7.4, 7.5, 7.8, 8.40). Correction: the plan had `SpeedoUseDrivetrain=1` as today's behaviour. It is the other way round: 0 (default) is the body speed MozaVI's HUD always showed, and 1 is ikt's driven-wheel speed (ikt's default on a car without a dash speedo).
29. **Done.** Timers `[timers]`, G-force, gearing and per-wheel debug (7.16-7.19, 7.21).
30. **Done.** Menu status rows, gameplay assists page, developer page (8.7, 8.15, 8.20).
31. **Done.** `[gearbox] IgnoreShiftsUI=0` (8.6). Correction: ikt's own rule covers controller shift taps only; this key is MozaVI's extension of it to the wheel paddles (and covers the pad too when on). ikt's pad rule is `[controller] IgnoreShiftsUI=1` (batch 3 item 4).
32. **Done.** `[misc] PlayerCheck=0` (8.30, 7.28).

Vehicles:

33. **Done.** Vehicle type filter: `[steering] IktDomains=0` (5.32, 8.33).
34. **Done.** `[gearbox] SimpleBike=0` (3.27, 8.34).
35. **Done.** `[misc] HidePlayerInFPV=0` (10.1).
36. **Done.** `[steering] AntiDeadzone=0` (5.3).
37. **Done, differs.** ikt speed estimates (9.13): `[gearbox] IktSpeedEstimate=0`. Correction of the plan's scope ("for skid and HUD"): the estimate feeds downshift protection and the in-gear limiter only. The skid test does not need it (`SkidLockExclude=1` already uses ikt's non-locked wheel mean, which is what ikt's skid test reads), and the HUD speed does not use it (ikt's speedo reads the dash value). The estimates are shown on `[debug] WheelInfo`.
38. **Done.** Engine-off steering (`[steering] EngineOffSteer=0`), reset on vehicle change and availability (5.6, 5.7, 8.31, 8.32).

### Batch 2: medium

1. **Done, differs.** H-pattern: buttons per gear, engagement check, miss-shift to N, keyboard keys. `[gearbox] HPattern=0`, `HPatternLatch=0`, `HPatternClutch=1`, `ClutchShiftH=1`, `RPMTolerance=0.2`, `StallH=1`, `HPatternKeyboard=0`; `[buttons] HGear1..HGear10, HReverse`; `[keys] HR, H1..H10, HN` (1.16-1.18, 6.12). A separate USB shifter still does not reach MozaVI (the app forwards the wheelbase's buttons only).
2. **Done, differs.** P/R/N/D buttons: `[buttons] AutoPark, AutoReverse, AutoNeutral, AutoDrive`, `[gearbox] UseShifterForAuto=0`, `AutoSelectLatch=1` (2.5).
3. **Done, differs.** Per-vehicle configs: `MozaVI-Vehicles\*.ini` by model hash (or ikt's ModelName), inheriting from the global ini, with a menu (Car files) (8.22-8.24, 1.31, 4.25, 5.23). No plates.
4. **Done.** ikt steering: `[steering] Mode=bridge`, `SoftLockCar=720`, `SoftLockBike=180`, `SoftLockBoat=360`, `Gamma=1.0`, `AngleMax=0`, `SteeringMult=1.0`, `WheelRange=0` (5.1, 5.4).
5. **Done, differs.** Engine braking on the wheels: `[engine] EngineBrakeMode=brake` (3.8). `wheel` writes a brake torque on the driven wheels, not ikt's negative wheel power.
6. **Done, differs.** ESP: `[assists] ESP=1` (on by default, ikt's is off) and ikt's ESP thresholds (4.6, 4.7). Tyre grip angle from the game's tyre model (`ESPLateralGame=1`), else `ESPLateralOpt`.
7. **Done, differs.** LSD: `[assists] LSD=0`, `LSDViscosity=10`, `LSDScale=1.0` (4.8, 4.28). Moves drive between the wheels.
8. **Done, differs.** Launch control: `[assists] LaunchControl=0`, `LaunchControlRPM=0.65`, `LaunchControlSlipMin=1.0`, `LaunchControlSlipMax=2.0`, `LaunchControlIktSum=0` (4.13, 4.14).
9. **Done, differs.** Adaptive cruise: `[cruise] Adaptive=0`, `CruiseAdaptiveFixRay=1` and ikt's distance keys (4.18).
10. **Done (live RE check).** Physics throttle hook: `[pedals] PhysicsThrottle=0`, `BlipMode=throttle`, `[assists] TCSCutPath=input` (3.15, 4.5, 4.20, 9.9). The hook goes in only when one of these needs it; if its code does not match, MozaVI logs it and keeps its usual paths.
11. **Done, differs.** Engine lock: `[engine] EngineLocking=0` (3.10).
12. **Done, differs (live RE check).** Rolling-back burnout (3.19), with `IktPedalLogic`.
13. **Done.** `[engine] DisableAutostart=0`, `LeaveEngineRunning=0` (3.5).
14. **Done.** Keyboard layer: `[keys] Enable=0` (6.4).
15. **Done.** Input detection: `[input] AutoDetect=0` (6.1, 5.33).
16. **Done, differs.** SimHub: `[telemetry] Codemasters=0`, `Port=20777` (7.13). Local address only.
17. **Done.** Wheel and pedal display in the overlay (7.9): `[hud] WheelPedalDisplay=0`.
18. **Done.** Texture icons from user PNGs (7.31): `[hud] Icons=0`.
19. **Done, differs.** Handling reader (shift time, upgrade) (9.16). The upgrade factor is still blocked ("Cannot port yet" 1).
20. **Done, differs.** MT API for other mods (1.27): `MozaVI-API.h`. `MT_GetManagedVehicleRef` instead of an int handle; no AI ignore list or steering-animation toggle.
21. **Done, differs (live RE check).** Wheel spin write (9.25): no spin field is written. The burnout's effect is made with drive and brake torque in the brake-pass hook instead.

### Batch 3: large

1. **Done, differs.** ikt FFB model in the GTAMOZA app, selectable, fed by a new packet on UDP 29758: SAT, curves, long slip, speed weight, burst grip, detail, damper, soft lock, collision, AntiDeadForce, LUT, FFB bar and debug (5.8-5.16, 5.20, 5.21, 5.29, 5.31, 7.10). `[ffb] Model=bridge` keeps today's FFB; the app's "Force feedback model" card can also switch it without the ini. Correction: 29758 is not a new port. It is the port where ffb-host already sends its axis feed to the app, and the two share it: the app tells MozaVI's packet ("MZFB") from the host's JSON ("{"). `[ffb] PacketPort` can move the packet.
2. **Done, differs.** AWD control: traction, over/understeer, custom split, debug (4.21-4.23, 7.30). `[assists] AWD=1` with `AWDUseTraction`, `AWDUseOversteer` and `AWDUseUndersteer` on by default (ikt's are off) and ikt's other AWD keys; `[debug] AWDInfo=0`.
3. **Done, differs.** Boat FFB (5.19). Water settings are ikt's defaults with no menu yet.
4. **Done, differs.** Controller layer: tap/hold, analog, pad steering, countersteer, FFB for other inputs (5.18, 5.24, 5.25, 6.5, 6.6): `[controller] Enable=0` and its keys (Controller page). The game still sees bound pad presses.
5. **Done, differs (live RE check).** NPC info overlay (7.25): `[debug] NpcInfo=0`, `NpcInfoRange=50`.

### Batch 4: blocked (needs reverse engineering)

**Not started.** See "Cannot port yet" below: 14 items (RPM LEDs added).

### Skipped on purpose

Update checker (8.21, 7.27), NPC gearbox and brake lights (7.22, 7.23, 8.28), TrainerV (8.25), DashHook-style mod hooks (8.26), Add-On Spawner cache (10.2), custom FPV camera (10.3), mouse steering (5.26, 7.11), Logitech LEDs (5.30), keyboard/pad reverse (3.25), auto logic in N (2.4). Controller-only shifting extras (1.28) are no longer skipped: they came with the controller layer (batch 3 item 4).

---

## Cannot port yet

These need something found in GTA VI first. Each line says what to find.

1. **Transmission upgrade factor** (1.3, 9.16): find the upgrade level or handling field that scales shift time. Unblocks exact shift times.
2. **In-game sounds** (gear rattle 1.19, 3.30): find a sound play native or the engine sound object. Unblocks rattle on miss-shift.
3. **CVT cars** (2.6, 1.24): find a CVT flag (the gearbox byte +0xf5 is unconfirmed). Unblocks CVT paddle stepping. Electric cars are done (2026-12-16, `[gearbox] ElectricStock`).
4. **Steering wheel model and driver hands** (5.27, 5.28, 9.30): find a bone rotation write. Unblocks the in-car wheel following the rim and hiding it in first person.
5. **Starting animation** (3.6): find `TASK_PLAY_ANIM` and a key-turn clip.
6. **Brake lights and ABS flash** (3.29, 4.3, 7.23): find `SET_VEHICLE_BRAKE_LIGHTS` or the light-state field. Also needed for some pedal mapping (6.26).
7. **Turbo** (9.10): find the turbo pressure field.
8. **High beams, light flash, radio off, look snap** (6.16, 6.19): find the natives or inputs.
9. **Blocking the game's own controls** (5.34): `DISABLE_CONTROL_ACTION` is in the SDK's native list, but ViceHook reports it "not in this game build" when MozaVI calls it, so MozaVI no longer calls it (blockGameControls is kept but unused). Even once callable, one call lasts one frame against a ~19 Hz script tick. Needs larp's button claim (G-096). Unblocks stopping arcade inputs from fighting the wheel.
10. **Hiding pad shifts from the game** (6.5): larp's button claim (G-096).
11. **Plate-based vehicle configs** (8.22): find a plate text native. Model hash works without it.
12. **Player control and cutscene state** (9.2, 8.30): find `IS_PLAYER_CONTROL_ON` and a cutscene check. `IS_PLAYER_PLAYING` stands in for `[misc] PlayerCheck` (unverified).
13. **In-car gauges (DashHook)** (7.12): needs a GTA VI dashboard hook.
14. **RPM LEDs on the MOZA rim** (6.28, 8.44; moved here from batch 1 item 27): find how the MOZA software lights the rim's LEDs (a command the app or ffb-host can send). MozaVI already sends `engineRpm` and `redline`.

Also worth finding: the ThrottleP/BrakeP fields (6.26), amphibious and hover detection (8.33), and whether the engine reaches the top of the rpm range in gear (needed for safe ATCU, 2.16, and for the eng+0xd0 question, 9.3).

Live reverse-engineering checks for code that is ported but rests on unverified game facts (all in `MOZAVI-TEST-LIST.md`): the throttle-shaping hook (`[pedals] PhysicsThrottle`, `BlipMode=match`, `TCSCutPath=hook`); the burnout's drive and brake writes that stand in for a wheel-spin write (9.25); the brake sign the assists write (ABS, TCS, ESC, engine lock); the nearby-vehicle list and its memory (`[debug] NpcInfo`); the slip angle approximated from body motion and wheel places (ikt FFB model, ESC); the FFB directions on the rim (SAT, detail, soft lock, boat SAT); tyre-burst indices; the engine-health, entering, phone, player, camera and control natives marked "corroborated" in MozaVI.cpp.
