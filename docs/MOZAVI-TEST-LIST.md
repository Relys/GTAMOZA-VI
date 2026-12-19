# MozaVI in-game test list (ikt port, batches 0-3)

Date: 2026-12-10. Nothing in batches 0-3 has been driven yet. This list says what to set, what to do and what should happen, most important first. The details of each feature and how it differs from ikt are in `IKT-PORT-COMPARISON.md`, section "Port status".

Items marked **(live RE check)** rest on a game fact that reverse engineering found but nobody has seen working. If one of them does the opposite of what is written, stop using that option and note what happened: that is the finding.

## Before you start

- [ ] Copy `%LOCALAPPDATA%\larp\mods\MozaVI.ini` somewhere safe. Every menu change is saved to it at once.
- [ ] Menu: F11 (or your wheel's Menu button 38). Delete goes back a page. Page names below are the menu's.
- [ ] Where to look: the HUD, MozaVI's log (lines starting `gearbox:`, `auto:`, `drive log:`, `drivetrain`), and the drive log `MozaVI-drive.csv` beside the plugin (your ini has `[debug] DriveLog=1`).
- [ ] Your current setup, used below unless a line says otherwise: `IktAutomatic=1`, `ClutchPedal=0`, `AutoClutch=1`, `Stall=1`, `Creep=1`, `EngineBrake=1`, `DefaultNeutral=1`, `BothPaddlesMode=1`, paddles 13 / 14.
- [ ] After an ini edit or a new MozaVI build, restart the game (VODKA, play-vodka.cmd, has no Insert reload). Menu changes need no restart.

## 1. What changed by default (test these first)

These act without any setting change, so a problem here affects every drive.

- [ ] **Full clutch disconnect, downshift.** Set: nothing (`[gearbox] FullClutchDisconnect=1`, Gearbox: Full clutch disconnects). Do: manual, 4th at about 80 km/h, off the throttle, paddle down twice. Expect: each downshift blips the revs up while the car does not surge or jolt forward; the revs meet the lower gear smoothly. If it jolts, try `2` (driver's clutch only) and `0` (off) and note which is better.
- [ ] **Full clutch disconnect, clutch held.** Set: Wheel buttons: Clutch (hold) on a free button. Do: 3rd at 50 km/h, hold the Clutch button, add throttle. Expect: the car coasts like N and the engine revs freely. Let go: it drives again.
- [ ] **Two quick paddle presses.** Do: manual, 2nd, tap up twice as fast as you can. Expect: 4th, not 3rd. Same down.
- [ ] **Both paddles (mode switch).** Do: manual, 3rd, press both paddles (one slightly before the other, as usual). Expect: the mode changes (HUD AUTO) and the gear stays 3rd; the log says `gearbox: both paddles: the press before them undone`. In ikt's automatic in D, both paddles back to manual: no stray D -> N.
- [ ] **Both paddles right after a real shift.** Do: shift up, then within a quarter second press both paddles. Expect: if the shift had already happened, the box goes back through the clutch to the old gear (no jolt); then the mode switches.
- [ ] **Pause releases the gear.** Do: drive in 3rd, press Esc (pause), wait, resume. Expect: log `gearbox: pause key, gear pin released until the drivetrain moves`, then `gearbox: resumed in gear index ...`; you are still in 3rd and the car drives normally. Also try a loading screen (a fast travel or mission start): log `drivetrain stale, gear pin released`, and the same gear after.
- [ ] **Surface readout settle.** Set: `[debug] SurfacesKey=` a free key (for example F6), reload. Do: open the readout, drive over road seams, kerbs and onto grass. Expect: the surface changes only when you really change surface; no one-frame flicker. `[debug] SurfaceSettle=1` brings the old flicker back for comparison.
- [ ] **Skid test as ikt.** Set: nothing (`[auto] SkidLockExclude=1`, Automatic: Skid test as ikt); ABS off. Do: ikt's automatic, brake hard enough to lock wheels at 100 km/h, then accelerate. Expect: the automatic still upshifts normally afterwards; locked wheels no longer count as a skid (drive log `skid_slip` stays under `skid_limit` while the wheels are locked). Set 0 to compare with the old test.
- [ ] **N when MT turns on in R (unchanged default).** Set: `[gearbox] DefaultNeutral=0` for this test. Do: MT off (Settings: Manual transmission), reverse a little in the game's gearbox, MT on. Expect: N (`NeutralOnEnableInR=1`). Then Gearbox: N when MT turns on in R off, repeat: stays in R (ikt). Put `DefaultNeutral` back to 1.
- [ ] **HUD in every vehicle (unchanged default).** Do: get into a helicopter or boat. Expect: the HUD shows (`[hud] Always=1`). HUD: HUD in every vehicle off: no HUD there (ikt), still shown in cars and bikes.
- [ ] **Drive log closes when switched off.** Do: Developer: Drive log off while driving. Expect: log `drive log: off, file closed`; `MozaVI-drive.csv` opens in Excel while the game runs. Switch on again: a new file starts and the old one is now `MozaVI-drive.prev.csv`.
- [ ] **Car changed directly (final review fix).** Do: drive a car in 3rd, switch straight into another car without walking (a mission swap, a spawn, or a character switch if available). Expect: the new car starts in N with no gear from the old car; the log may say `drivetrain not yet seen for this car` for a moment, then the new car drives normally.

## 2. Your issue: the automatic downshifts 5 -> 3 -> 1 while braking

Use the same car and road each time. Mode: ikt's automatic (both paddles). Turn on Automatic: Show automatic readout (`[debug] HudAuto=1`): it shows the load against the up and down thresholds (or ATCU's indexes) and the skid test.

- [ ] **Baseline (ikt).** Set: all extras off (defaults). Do: 100 km/h in top gear, brake firmly to 20 km/h. Expect: as before: kickdowns that skip gears (log `auto: down 5->3 (...)`, then `3->1`). Coasting from 100 km/h off the throttle holds the gear until very slow. This is ikt's design; it is the reference.
- [ ] **Braking clears throttle.** Set: Automatic: Braking clears throttle on (`[auto] BrakeClearsHang=1`), Braking clear rate 2.0. Do: the same brake. Expect: one gear at a time (5-4-3-2-1), no upshift while the brake is pressed, the readout's remembered throttle falling while you brake. A light brake fades it less. If downshifts come too late, raise the rate (4-6).
- [ ] **Coast downshift.** Set: Automatic: Coast downshift rpm 40% (`[auto] CoastDownshiftRPM=0.40`), Braking clears throttle off. Do: from 100 km/h lift off and coast without braking. Expect: one gear down each time the revs fall under 40% (log `auto: down x->y (coasting; ...)`), and no coasting upshift into a gear that would be under 50%. Try 0.35 and 0.45.
- [ ] **Both together.** Set: Braking clears throttle on and Coast downshift 40%. Do: mixed braking and coasting in town. Expect: smooth single downshifts, no 5 -> 3 -> 1 jumps, no hunting.
- [ ] **ATCU.** Set: Automatic: ATCU shift logic on (`[auto] UsingATCU=1`), the two extras off. Do: the same brake and coast; then full throttle through the gears; then cruise at 80 km/h. Expect: braking and coasting step down one gear at a time as speed falls; full-throttle upshifts happen near the top of the revs without sitting on the limiter (`AtcuRpmCap=0.97`); cruising holds higher revs than the load logic. Log `auto: ATCU up / down`. If upshifts sit on the limiter, lower ATCU top shift rpm; if they come early on a wide-ratio car, try 1.0.
- [ ] **Hunting.** Set: Automatic: Downshift hold x2 (`[auto] DownshiftHoldMult=2`). Do: half throttle at 60 km/h, then press to 80% (kickdown), then ease back. Expect: no upshift within about two shift times of the kickdown (without it: up again after ~0.3 s).
- [ ] **Kickdown margin.** Set: Automatic: Kickdown max rpm 0.8. Do: the baseline brake. Expect: fewer skipped gears than at 0.9.
- [ ] **Readout and log.** Expect: the drive log has filled `engine_load, up_req, dn_req` (ATCU: `atcu_up, atcu_dn`) in D and empty in N, R and the manual. Keep the CSV of the setting you prefer.

## 3. Manual, sequential

- [ ] **Basic table.** Expect: up R -> N -> 1 -> ... top; down top ... 1 -> N -> R; N -> R at once; in R a down press does nothing; in top an up press does nothing.
- [ ] **Shift speed menu range.** Gearbox: Shift speed goes from 0.05 to 20 (ikt's range).
- [ ] **Downshift protection.** Set: Gearbox: Downshift protection on. Do: 4th at high revs, paddle down. Expect: refused, "TOO FAST" on the HUD. HUD: Downshift refused: flash shows ikt's "DOWNSHIFT PROTECTION" in amber at the screen's centre. Automatic: ikt speed estimate on: same test, should still refuse correctly.
- [ ] **Clutch needed to shift.** Set: Gearbox: Clutch needed to shift on, a Clutch button learnt. Expect: paddles do nothing unless the Clutch button is held (log `ignored: clutch not pressed`).
- [ ] **Shifts on the phone.** Set: Gameplay assists: Ignore shifts on the phone on. Do: take the phone out, press paddles. Expect: no shift (log `ignored: phone open`). Off: paddles shift as before.
- [ ] **Limiter bounce on handbrake.** Set: Gearbox: Limiter bounce on handbrake on. Do: stopped in 1st, handbrake pulled, full throttle. Expect: the revs bounce at the limiter (as in N).
- [ ] **One-gear vehicles.** Do: turn MT on and switch mode in a single-gear vehicle (an electric car or a cart if one has one gear). Expect: the vehicle still drives; the gear is never locked.

## 4. Throttle hook (live RE check)

- [ ] **Hook goes in.** Set: Pedals and extras: Shift cut and blip in physics on (`[pedals] PhysicsThrottle=1`). Expect: log `pedals: throttle hook on`. If it says `failed`, MozaVI keeps its usual paths: note the line.
- [ ] **Upshift cut in physics.** Do: full throttle, upshift 2 -> 3. Expect: a short, clean throttle cut through the shift, no rev flare; it feels quicker than with the option off.
- [ ] **Blip in physics.** Do: 4th to 3rd at 70 km/h off the throttle. Expect: a sharp blip during the clutch-out part, no surge.
- [ ] **Rev-match blip.** Set: Pedals and extras: Downshift blip: Rev match (`BlipMode=match`). Do: the same downshift. Expect: the revs jump straight to what the lower gear needs; never below where they were.
- [ ] **TCS on the engine throttle.** Set: Driving assists: Traction control on, TCS works by: Cut the power, TCS power cut on: Engine throttle (ikt) (`TCSCutPath=hook`). Do: full throttle from rest in a powerful rear-drive car. Expect: the revs drop when the wheels spin and the car pulls away with little wheelspin. If the revs rise instead, note it.

## 5. H-pattern (needs buttons learnt)

Set: H-pattern shifter: Manual shifting: H-pattern; learn HGear1..HGear6 and HReverse on free wheel buttons (H-pattern buttons page). Your R5 buttons spring back, so also set Gear stays after letting go on (`HPatternLatch=1`).

- [ ] **Select gears.** Expect: each button selects its gear; pressing the engaged gear's button again gives N; the paddles do nothing; the HUD shows H-PATTERN.
- [ ] **Shift clutch without a pedal.** Expect: 2 -> 3 goes through MozaVI's shift clutch (cut and blip as a paddle shift). Shift clutch without a pedal off: instant change (ikt).
- [ ] **Engagement check.** With your setup (no clutch pedal, AutoClutch on) a shift never misses. Optional: set `AutoClutch=0`, then a shift to a gear far from the road speed misses to N (log `H miss-shift`); 1st while rolling backwards above 0.5 m/s misses (final review fix).
- [ ] **Leaving H.** Do: in 3rd, switch Manual shifting back to sequential (or both paddles to the automatic and back). Expect: you are in 3rd, not N (final review fix).
- [ ] **H keys.** Set: Keyboard and input: Keyboard keys on, H keys with the wheel on. Expect: the `[keys]` H keys select gears too.

## 6. P / R / N / D buttons (needs buttons learnt)

Set: P / R / N / D buttons: Use P / R / N / D buttons on; learn the four buttons.

- [ ] **Select.** In ikt's automatic: P gives N with the handbrake held; R only below 5 m/s; D from N or R picks the gear N to D picks; N gives N. The paddles still work.
- [ ] **P latch.** P stays on until R, N, D or a paddle takes it out of N (P stays on: on, default).
- [ ] **P held, latch off (final review fix).** Set: P stays on off. Do: hold P and press the paddles and `[keys]` shift keys. Expect: nothing changes while P is held; the log does not repeat "P (button)".

## 7. Engine

- [ ] **Stall and restart.** Already on. Do: 2nd from rest without throttle. Expect: stall; throttle start or the Engine button restarts.
- [ ] **Push start.** Do: stalled, roll downhill in 2nd above walking pace. Expect: the engine starts. In R rolling backwards: starts too (Engine: Push start in reverse).
- [ ] **Throttle start in every mode.** Set: Gearbox: Throttle start on, a Clutch button learnt. Expect: with the engine off, Clutch button + full throttle starts it in the manual, ikt's automatic and with MT off.
- [ ] **No auto-start, leave running.** Set: Engine: No engine auto-start on, Tap exit leaves engine on on. Expect: getting into a car with the engine off leaves it off; a short tap of exit leaves the engine running, a long press turns it off. (Natives not yet checked.)
- [ ] **Engine damage (live check).** Set: Engine: Engine damage on, Limiter damage 6, Money-shift damage 20. Do: hold the limiter in 2nd; do one money shift. Expect: the car's engine gets damaged (smoke or lower performance); the log shows each 10% step. If nothing changes, the health natives do not work.
- [ ] **In-gear limiter.** Set: Engine: In-gear rev limiter on. Do: full throttle down a steep hill in 2nd. Expect: the car stops gaining speed at the gear's top speed; the revs stay at the limiter.
- [ ] **Engine lock (live RE check).** Set: Engine: Engine lock on. Do: 5th at 120 km/h, paddle down to 2nd with Downshift protection off. Expect: the driven wheels lock briefly and the revs slam to the limiter. If the car speeds up instead, the brake sign is wrong.
- [ ] **Engine braking on the wheels.** Set: Engine: Engine braking acts on: Driven wheels (ikt). Expect: off-throttle braking in gear feels like before but only on the driven axle.
- [ ] **Stall jolt.** Set: Engine: Stall jolt on. Do: stall the car. Expect: a short shake on the rim, with either FFB model.

## 8. Pedals

- [ ] **ikt pedal shape.** Set: Pedals and extras: Pedal shape: ikt. Expect: a direct throttle with a 25% start (anti-deadzone); no Bridge.cs smoothing.
- [ ] **Analog handbrake.** Set: Pedals and extras: Analog handbrake on. Expect: the third pedal brakes the rear progressively, not on/off at 55%.
- [ ] **ikt pedal rules and the rolling-back burnout (live RE check).** Set: Pedals and extras: ikt pedal rules on. Do: on a hill, 1st, roll backwards faster than walking pace, then press the throttle; separately, roll back and press only the brake. Expect: throttle: the driven wheels spin forward (burnout) and the car stops rolling back and drives on; brake alone: a full stop. In R rolling forward: the throttle does nothing, the brake brakes. This stands in for ikt's wheel-spin write.
- [ ] **Hill gravity.** Set: Pedals and extras: Hill gravity on. Expect: stopped in N on a slope, the car rolls down the slope.
- [ ] **Look back in reverse.** Set: Look back in reverse on. Expect: the camera looks back while in R.

## 9. Assists (brake sign: live RE check)

For each: a car without the game's own ABS. If an assist makes a wheel spin faster or the car speed up, the brake sign is wrong: turn it off and note it.

- [ ] **ABS.** Set: Driving assists: ABS on. Do: full brake at 80 km/h while steering. Expect: the car steers while braking, no long lock-up; it stands aside while the handbrake is pulled. ABS on nearly locked wheels off: ikt's test only (may act later).
- [ ] **TCS, brake mode.** Set: Traction control on, TCS works by: Brake the wheel. Do: full throttle from rest. Expect: the spinning wheel is braked, less wheelspin. TCS brakes every wheel on: ikt's version.
- [ ] **TCS, power mode.** Set: TCS works by: Cut the power (default). Expect: less wheelspin, the TCS lamp lit while it acts.
- [ ] **ESC.** Set: Stability control on. Do: provoke oversteer in a fast corner; then understeer by turning in too fast. Expect: oversteer: the car straightens (outer front braked); understeer: the nose tucks in (inner rear braked); ESC lamp.
- [ ] **LSD.** Set: Limited-slip differential on. Do: full throttle out of a tight turn. Expect: less inside-wheel spin; LSD lamp.
- [ ] **Adaptive AWD.** Set: Adaptive AWD on and On traction loss on (Adaptive AWD page), Show AWD on screen on. Do: an AWD car, full throttle on gravel. Expect: the on-screen front share moves when one axle slips.
- [ ] **Launch control.** Set: Launch control on. Do: stop, hold the brake, full throttle; then release the brake. Expect: the revs hold near 65% while staged (LC lamp yellow), then a launch with limited wheelspin (LC orange) until 1st is left.
- [ ] **Assist buttons.** Set: Wheel buttons: assists: learn ABS, TCS, ESC, Cycle assists. Expect: each press toggles and is saved; Cycle goes ABS+TCS+ESC, ABS+TCS, ABS, none.
- [ ] **Passenger.** Do: ride as a passenger. Expect: no assist acts.

## 10. Cruise control (needs buttons)

Set: Driving assists: Cruise control on; Wheel buttons: assists: Cruise on/off, Cruise +, Cruise -.

- [ ] **Basic.** Cruise on at 80 km/h: holds the speed; + / - change it by 5; brake, throttle over 20% or handbrake turn it off.
- [ ] **ikt set speed.** Set: Cruise control: Start at the current speed off. Expect: cruise goes to the stored set speed (130 km/h); + / - change and save it.
- [ ] **Resume.** Set: Resume the last speed on. Expect: after a brake, the on button resumes the last set speed.
- [ ] **Adaptive (natives not checked).** Set: Cruise control: Adaptive on. Do: cruise behind a slower car. Expect: it slows and follows at about one to two seconds; brakes if the gap closes fast.

## 11. Steering and force feedback (directions on the rim: live RE check)

- [ ] **ikt steering.** Set: Steering: Steering: ikt. Expect: the car's wheels follow the rim 1:1 over 720 degrees lock to lock (cars), 180 (bikes), 360 (boats); past that the wheels stop turning.
- [ ] **ikt FFB model on.** Set: Steering: FFB model: ikt, or the app's FFB page, card "Force feedback model": ikt. Expect: the app's "Live (ikt)" card shows SAT, damper, detail and a packet rate near 19/s with no losses.
- [ ] **SAT direction.** Do: steady turn left, then right, at 40 km/h. Expect: the rim pulls back toward centre in both, with the same strength each side; it lightens when the front tyres slide (past about 22 degrees of slip). If it pushes away from centre, the sign is wrong.
- [ ] **Slip angle approximation.** Do: watch the card's per-wheel slip in a steady turn and a straight. Expect: near 0 on a straight, both fronts the same sign in a turn, growing with speed and lock. Odd values with "nominal" wheel places mean the bone positions were not read.
- [ ] **Road detail direction.** Do: drive with the right wheels over a kerb. Expect: a kick on the rim to the left (a right-front compression pushes the rim left).
- [ ] **Soft lock wall.** With Steering: ikt: turn past the soft lock. Expect: a firm wall on the rim at the soft lock, not past the MOZA hardware lock, and it lets go when you turn back.
- [ ] **Collision.** Do: hit a wall at 50 km/h. Expect: one short square jolt.
- [ ] **Boat.** Do: drive a boat with the ikt model. Expect: a damper and a centring force that follows the boat's turn; none out of the water.
- [ ] **Bridge model unchanged.** Set: FFB model back to bridge. Expect: the FFB is exactly as before the port.
- [ ] **Engine-off steering (live check).** Set: Steering: Steer with the engine off on. Do: engine off, turn the rim. Expect: the road wheels turn.
- [ ] **Steering anti-deadzone.** Set: Steering anti-deadzone 0.25. Expect: small rim movements steer a little sooner.

## 12. Input

- [ ] **Keyboard keys.** Set: Keyboard and input: Keyboard keys on. Expect: ikt's default keys shift, toggle MT and the mode, only while the game window is in front.
- [ ] **Input detection.** Set: Detect the input on. Do: drive with the keyboard (W/S), then a controller's triggers, then the wheel. Expect: whichever you used last drives; with the keyboard or pad the game steers itself; the gearbox and assists carry on.
- [ ] **Controller layer.** Set: Controller: Controller layer on. Expect: tap A / X shifts up / down, hold B switches the mode, left stick up is the clutch, stall gives a pad rumble, and the wheel FFB lets go while the pad drives. The game still also sees the pad buttons (known).

## 13. Car buttons (game controls: not yet seen to work)

Set: Wheel buttons: car: learn the ones you want.

- [ ] Horn (hold), Lights, Look back / left / right (left + right together look back), Camera, Radio next / previous: each does the game's action. If Lights does nothing, report it (another headlight control exists to try).
- [ ] Indicators cancel after a turn on: indicate, turn more than 20% of the wheel's range and back: the indicator turns off.
- [ ] Stop controller rumble on: no pad rumble while the wheel drives.
- [ ] `[keys] Button{N}`: a wheel button sends its key.

## 14. HUD and debug

- [ ] HUD: Style: ikt; Top gear colour 255,63,63; RPM bar colours: ikt; Speed from the wheels on (reads high in a burnout); Lamp row as ikt; BRK lamp; Shift hint arrow; Wheel and pedals. Each shows as described on its menu row.
- [ ] Icons from PNG files: with ikt's icon PNGs (texture_abs.png ...) in the `MozaVI-Icons` folder beside the plugin, the lamps use them (read once; a later change needs a game restart).
- [ ] Developer: Speed timers (0-100 km/h notice), G meter, Gearing info, Wheel info, Notifications levels.
- [ ] **Other cars' info and its memory (live RE check).** Set: Developer: Other cars' info on. Expect: model, speed, gear and rpm over nearby cars. Leave it on for an hour: the log lists the list's memory addresses at the first call and after about 1, 10 and 60 minutes; the game's memory use in Task Manager should not keep climbing. If it climbs, turn it off.

## 15. Vehicles, car files and the rest

- [ ] **Car files.** Car files page: make a file for the current car, change a setting (for example Stalling off). Expect: the change goes into `MozaVI-Vehicles\<name>.ini`, another car keeps the global value, and getting back in this car uses the file.
- [ ] **ikt vehicle types.** Set: Gameplay assists: ikt vehicle types on. Expect: in a plane or helicopter no MozaVI controls or HUD; in a boat the wheel and pedals but no gearbox.
- [ ] **Simple bikes.** Set: Simple bikes on. Expect: on a motorbike no stalling and no creep.
- [ ] **Pause when not playing (natives not checked).** Set: Gameplay assists: Pause when not playing on. Expect: during death or arrest the HUD hides and MozaVI stops; the gear is kept.
- [ ] **Hide player in first person.** Set: Hide player in first person on. Expect: the driver's body is hidden in the in-car first-person camera and shown again in other cameras. (The Insert-reload case from the final review cannot happen under VODKA, which has no reload.)
- [ ] **SimHub.** Set: Developer: SimHub telemetry on. Expect: SimHub set to DiRT / Codemasters on port 20777 shows speed, rpm and gear.
- [ ] **MT API.** Only if another mod uses it: `MT_IsActive`, `MT_NeutralGear`, `MT_GetShiftMode` match the HUD.
- [ ] **Telemetry.** The app sees `neutral`, `mode`, `shiftHint`, `engineRpm` and `redline` in MozaVI's telemetry.
- [ ] **Engine-speed check (batch 0 item 18).** Do: hold the limiter in N. Expect: the HUD's rev counter reaches the limiter; note if it stops short.
