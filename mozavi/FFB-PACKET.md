# MozaVI FFB packet (version 3)

Port plan batch 3 item 1 (comparison plan 5.8-5.16, 5.20, 5.21, 5.29, 5.31, 7.10). MozaVI sends this packet so the GTAMOZA app can play ikt's force-feedback model (ikt `WheelInput.cpp`: `PlayFFBGround`, `PlayFFBWater`). The source of truth is `FfbHead` / `FfbWheel` in `MozaVI.cpp` (above `emitIdle`). If you change one, change the other.

## When it is sent

- Every script tick (about 19 times a second under larp; ikt ran about 60), next to the JSON telemetry on 29755. The JSON is unchanged.
- Only while one of these is true:
  - `MozaVI.ini` has `[ffb] Model=ikt` (default `bridge`). The menu row is "FFB model" on the Steering page.
  - The app asks for it. It adds `"ffbIkt":1` to its controls JSON (UDP 29757, or `%TEMP%\gtamoza_controls.json`). The request lapses 1 s after the last controls packet. An app that never sends the key never gets the packet.
- While neither is true, nothing is sent and no socket is opened for it. Today's traffic is unchanged.
- Driving: a full packet with `FH_DRIVING` and the wheel records.
- Not driving (on foot, a passenger, an aircraft or train with `IktDomains`, PlayerCheck pause): an idle packet. It is a head only, with `wheelCount` 0, `domain` 0 and no `FH_DRIVING`. Release all forces on it (ikt plays FFB only for the driver).

## Transport

- UDP to `127.0.0.1:[ffb] PacketPort` (default 29758). The ini cannot pick 29755, 29756 or 29757.
- 29758 is also the port where the FFB host sends its JSON axis feed to the app (`electron/moza/bridge.ts`, `ffbAxisSocket`). That handler drops anything that is not JSON, so this packet does no harm there.
- To read it, check the first 4 bytes. `MZFB` means this packet. `{` means the host's axis JSON.
- Byte order is little-endian. The structs are packed, with no padding. `f32` is an IEEE float.
- Read `version`, `headSize` and `wheelSize`. Wheel record `i` starts at `headSize + i * wheelSize`.
- Later versions only add fields at the end of either struct. A reader for version 1 keeps working if it uses those sizes.
- Version 2 (batch 3 item 3) added `steerMult` at the end of the head (head 140 bytes). A version 1 head (136 bytes) has none: read it as 1.
- Version 3 (2026-12-16) added the game's own tyre model: `tyreGrip` and `frontAlign` at the end of the head (148 bytes), seven fields at the end of each wheel record (80 bytes), and the `FH_TYRE_KNOWN` flag. With that flag, `latSlipOpt` is the tyres' own peak slip angle. Without it, or in an older packet, read the grips and `frontAlign` as 1.

## Head (148 bytes in version 3; 140 in version 2; 136 in version 1)

| Off | Type | Name | Meaning |
|---|---|---|---|
| 0 | char[4] | magic | `MZFB` |
| 4 | u16 | version | 3 |
| 6 | u16 | headSize | 148 |
| 8 | u16 | wheelSize | 80 |
| 10 | u8 | wheelCount | wheel records that follow (0..6) |
| 11 | u8 | domain | 0 none (idle), 1 car, 2 bike (two wheels), 3 boat, 4 aircraft, 5 train |
| 12 | u32 | seq | +1 per packet |
| 16 | u32 | timeMs | MozaVI's clock: Unix ms, low 32 bits (the JSON `t` is the full value) |
| 20 | u32 | flags | FH_* below |
| 24 | f32 | dt | seconds since the last tick (0.004..0.25) |
| 28 | f32 | speed | m/s, `GET_ENTITY_SPEED` |
| 32 | f32 x3 | velX, velY, velZ | m/s, body velocity in body axes: x right, y forward, z up |
| 44 | f32 x3 | yawRate, pitchRate, rollRate | rad/s about the body's up, right and forward axes (right-hand rule; yaw + = turning left) |
| 56 | f32 x3 | dvX, dvY, dvZ | m/s, body-velocity change since the last packet (0 with `FH_NEW_CAR`) |
| 68 | f32 x3 | accX, accY, accZ | m/s², dv / dt, the true value. The JSON's accelerations are doubled for Bridge.cs; these are not. |
| 80 | f32 | collision | MozaVI's collision pulse 0..1 (JSON `collision`) |
| 84 | f32 | collisionHard | its hardness (JSON `colHard`) |
| 88 | f32 | steerIn | rim position -1..1 over the rim's whole range, as the app sent it (0 if the app is not live) |
| 92 | f32 | steerOut | steering MozaVI gave the game this tick, -1..1, + right, after `[steering] Mode` |
| 96 | f32 | roadWheelAngle | rad, mean steer angle of the steered wheels, + left |
| 100 | f32 | roadWheelLock | rad, road-wheel angle at full steering (bridge 50 deg; ikt mode: AngleMax or the car's lock, x SteeringMult) |
| 104 | f32 | carLock | rad, the car's own steering lock from its handling (0 = not read) |
| 108 | f32 | rimRange | deg lock to lock: `[steering] WheelRange`, else the app's `wheelAngle`, else 900 |
| 112 | f32 | softLock | deg lock to lock for this vehicle: `[steering] SoftLockCar` (720) / `SoftLockBike` (180) / `SoftLockBoat` (360) with `[steering] Mode=ikt`; 0 with `Mode=bridge` (its steering uses the whole rim, so no soft lock wall) |
| 116 | f32 | submerged | 0..1 `GET_ENTITY_SUBMERGED_LEVEL` on boats; -1 = not read |
| 120 | f32 | steeredRestLoad | N, the steered wheels' mean load at rest, learnt per car (0 = not yet) |
| 124 | f32 | latSlipOpt | rad, the tyres' best slip angle. With `FH_TYRE_KNOWN`: the steered tyres' mean peak slip angle from the game's tyre model (wheel +0xb70). Otherwise `[assists] ESPLateralOpt` (22.5 deg). |
| 128 | u8 x4 | surface, surfL, surfMid, surfR | combined surface and the three lane probes: 0 none, 1 asphalt, 2 kerb, 3 dirt, 4 grass, 5 sand |
| 132 | u8 | steerMode | `[steering] Mode`: 0 bridge, 1 ikt |
| 133 | u8 | wheelsDown | wheels touching the ground |
| 134 | u8 x2 | reserved | 0 |
| 136 | f32 | steerMult | version 2: ikt's `SteeringMult` for this vehicle: `[steering] SteeringMult` in ikt mode, 1 in bridge mode. ikt's water model divides the yaw rate by it. |
| 140 | f32 | tyreGrip | version 3: the steered tyres' mean grip: their active grip block's peak friction, times the wheel's grip multiplier (+0xbe0), over the tyre's road peak friction. 1 on the road block; the off-road block reads less (0.72 on the tyre seen so far). 1 without `FH_TYRE_KNOWN`. |
| 144 | f32 | frontAlign | version 3: 0..1. 1 while the steered tyres are within their peak slip angle. Past it, it falls linearly to 0 at 2.5 x the peak (ikt's SAT shape). Mean over the steered wheels; a wheel in the air or below 3 m/s counts as 1. 1 without `FH_TYRE_KNOWN`. |

Head flags (`FH_*`):

| Bit | Name | Meaning |
|---|---|---|
| 0 | DRIVING | the player drives this vehicle |
| 1 | ENGINE_KNOWN | the drivetrain hook sees the car, so bit 2 means something |
| 2 | ENGINE_RUNNING | engine turning (ikt doubles its damper when the engine is off) |
| 3 | AIRBORNE | not on all wheels |
| 4 | PLACES_BONES | wheel `posX`/`posY` come from the wheel bones. Otherwise they are nominal: ±0.8 m across, ±1.3 m along (bikes: 0, ±0.7 m). |
| 5 | BURST_KNOWN | the burst bits were read (four wheels or fewer) |
| 6 | IN_WATER | submerged > 0.1 (ikt's test) |
| 7 | APP_INPUT | the app's controls are live |
| 8 | SRC_INI | sent because `[ffb] Model=ikt` |
| 9 | SRC_APP | sent because the app asked |
| 10 | STALLED | MozaVI's stall |
| 11 | NEW_CAR | first packet for this vehicle, or the first since the packet was off. Reset filters (ikt resets its FFB state per car). |
| 12 | OTHER_INPUT | `[input] AutoDetect`: keyboard or controller drives. ikt plays no wheel FFB then. With `[controller] Enable=1`, set only while `[controller] WheelFfbOff=1` (the same rule as the JSON's `otherInput`). |
| 13 | TYRE_KNOWN | version 3: the game's tyre model was read. `latSlipOpt`, `tyreGrip`, `frontAlign` and the wheel tyre fields are valid. |

## Wheel record (80 bytes in version 3; 52 in versions 1 and 2)

Records follow the game's wheel order. Use `corner` and the flags, not the index.

| Off | Type | Name | Meaning |
|---|---|---|---|
| 0 | u8 | flags | FW_* below |
| 1 | u8 | corner | 0 front left, 1 front right, 2 rear left, 3 rear right (bikes: 0/1 front, 2/3 rear) |
| 2 | u16 | reserved | 0 |
| 4 | f32 | slipAngle | rad, `atan2(vLat, abs(vLong))`. + when the wheel moves to the left of where it points. 0 below 0.05 m/s. |
| 8 | f32 | vLat | m/s, the wheel's velocity across its heading, + left |
| 12 | f32 | vLong | m/s, the same along its heading, + forward |
| 16 | f32 | contactVLong | m/s, the game's contact longitudinal velocity (wheel +0xb94) |
| 20 | f32 | tyreSpeed | m/s, spin (+0x14) x radius (+0x1290), signed as the game's spin |
| 24 | f32 | slipRatio | the game's slip ratio (+0xb64) |
| 28 | f32 | load | N, normal load (+0xbbc) |
| 32 | f32 | steerAngle | rad, + left (+0x11d4) |
| 36 | f32 | compression | m, suspension compression (+0x80; 0 in the air) |
| 40 | f32 | compSpeed | m/s, its change per second since the last packet (+ compressing; 0 with `FH_NEW_CAR`) |
| 44 | f32 | posX | m, the wheel's place in the body, + right |
| 48 | f32 | posY | m, + forward |
| 52 | f32 | gameSlip | version 3: rad, the lateral slip angle the game's tyre force uses: atan(+0xb60), the game's sign. At a crawl +0xb60 is clamped to ±10, so this reads about ±84 deg there. |
| 56 | f32 | peakSlip | version 3: rad, the tyre's peak slip angle: atan(+0xb70). The most side force is here. |
| 60 | f32 | peakRatio | version 3: the tyre's peak slip ratio (+0xb74) |
| 64 | f32 | grip | version 3: this tyre's grip, as `tyreGrip` |
| 68 | f32 | forceLat | version 3: N, the game's lateral tyre force from its last physics step (the tyre force function +0x4ea9610, hooked). Same sign as `gameSlip`. |
| 72 | f32 | forceLong | version 3: N, the longitudinal tyre force from the same call |
| 76 | f32 | temp | version 3: deg C, the tyre's temperature (+0xbd8; about 11-14 at rest, 160+ after a long slide) |

The tyre fields are 0 when that tyre cannot be read; the head's `FH_TYRE_KNOWN` covers the steered tyres only.

Wheel flags (`FW_*`):

| Bit | Name | Meaning |
|---|---|---|
| 0 | DOWN | touching the ground |
| 1 | STEERED | steered wheel |
| 2 | DRIVEN | driven wheel |
| 3 | LEFT | left side |
| 4 | FRONT | corner 0 or 1 |
| 5 | BURST | tyre burst or flat (`IS_VEHICLE_TYRE_BURST`, not completely) |
| 6 | BURST_FULL | tyre burst completely |
| 7 | HANDBRAKE | a handbrake wheel |

## How the velocities and slip angles are made

ikt measures the slip angle from the wheel bone's velocity against the tyre's traction vector. Neither is known in GTA VI. MozaVI derives the angle from the body's motion instead:

- The wheel's velocity in the body is `(velX - yawRate * posY, velY + yawRate * posX)`. ESP's understeer test uses the same formula.
- That velocity is split along and across the wheel's heading. The heading is the body's, turned by `steerAngle`.

Because of this:
- `vLat` and `slipAngle` depend on `posX`/`posY`. They are only as good as the wheel places. If `FH_PLACES_BONES` is clear, the places are nominal.
- The slip angle uses `abs(vLong)`, so it stays within ±90 deg when reversing.

## What ikt's model takes from it (for the app side)

This is in our own words. It lists the inputs and ikt's default settings, not ikt's code.

- **SAT** (`calculateSat`): front wheels only. On a bike that is the wheel with `FW_FRONT`. On a car it is ikt's wheels 0 and 1; use the two `FW_FRONT` wheels.
  - Slip ratio: |slipAngle| maps 0..`latSlipOpt` to 0..1. Above that it falls to 0 at 2.5 x `latSlipOpt`.
  - The ratio is shaped by ikt's response curve. `ResponseCurve` is 1.0. The curve is normalised over `SlipOptMin` 7.5 deg (x1.6) to `SlipOptMax` 25 deg (x1.0). ikt clamps that factor with min 1.6 above max 1.0; its MSVC build tests the upper bound first, so it plays x1.0 for any slip opt below 25 deg and x1.6 otherwise, and the app does the same. `FFBProfile` is 0.
  - Burst tyres multiply the ratio: a burst tyre x0.25, completely burst x0.10.
  - Long slip per wheel: the larger of tyre speed and ground speed (`hypot(vLat, vLong)`), divided by the other, each at least 1. Average it, clamp to 1..10, and let rises lag at about 1 x frame time. A factor maps 1..2 to 1..0, clamped 0.2..1.
  - Speed fade: `speed` 0.5..2 m/s maps to 0..1.
  - Weight transfer: the heaviest steered wheel's `load` divided by its design load. Use `steeredRestLoad`. Below 1, raise it to the power 2.5.
  - Force = 10000 x `SATAmpMult` (1.0) x slip ratio x fade x weight factor x long-slip factor.
  - Anti-dead force: `AntiDeadForce` is 0. When it is not 0, the force is remapped from 0..10000 to ADF..10000, keeping its sign.
- **Damper** (`calculateDamper`): forward speed |velY| maps 0..`DamperMinSpeed` (6.4 m/s) to `DamperMax` (100) .. `DamperMin` (40).
  - Multiply by (1 - the share of steered wheels in the air).
  - Steered burst tyres multiply it: burst x0.75, completely x0.5.
  - Clamp to `DamperMin`..2 x `DamperMax`.
  - Double it with the engine off. Then multiply by the gain (50).
- **Detail** (`calculateDetail`): 1000 x `DetailMult` (4.0) x (right front `compSpeed` - left front `compSpeed`), in ikt's DirectInput frame (+ = left), so -(FR - FL) in the steering frame: a right-front compression pushes the rim left. ikt averages `compSpeed` over `DetailMAW` (3) frames at ~60 fps (~50 ms); each packet's `compSpeed` already spans ~52 ms, so the app averages over round(`DetailMAW` x (1/60) / `dt`) packets (1 at ~19 Hz). Limit it to ±`DetailLim` (5000).
- **Soft lock** (`calculateSoftLock`): `effSteer = (rimRange / softLock) x steerIn`. Past ±1 the constant force goes linearly to ±40000 at the rim's end. The damper becomes 10000 while turning further out, and 0 while turning back. None when `softLock` is 0 (bridge steering).
- **Collision**: ikt's g is one frame's |velocity change| / its frame time (~16.7 ms) / 9.81. A crash lands within a frame or two, but `dvY` spans ~52 ms, so the app uses g = |`dvY`| x 60 / 9.81 (not |`accY`|, which reads ~3x less). Above 5 g, play a collision force that maps 5..50 g to 500..10000, x `CollisionMult` (2.5).
- **Boats** (`PlayFFBWater`, plan 5.19, batch 3 item 3), `domain` 3. A boat has no wheel records.
  - In water when `submerged` > 0.1 (`FH_IN_WATER`).
  - Damper: as on the ground (|`velY`|, `DamperMax` .. `DamperMin`), times 1 minus an off-ground share of 0.25 in water and 1 out of it, clamped to `DamperMin`..2 x `DamperMax`, doubled with the engine off, x 50. There are no wheels, so no burst or grip factors.
  - SAT (ikt `calculateSatNonWheel`, gain 750): a proportional controller (gain 1) on the sideways speed against what the yaw rate asks for.
    - `spdMap` = (min(`speed`, 2 x `MaxSpeed`) / (2 x `MaxSpeed`))^`Gamma` x `MaxSpeed`; `spdRatio` = `spdMap` / `speed` (1 at 0 m/s).
    - expected sideways speed = `spdMap` x -sin(`yawRate` / `steerMult`).
    - error = `velX` x `spdRatio` x `SATFactor` - expected.
    - SAT = `SATAmpMult` x 750 x -error, then AntiDeadForce as on the ground (not with a LUT), then x `speed` below 0.1 m/s.
    - Defaults: `SATFactor` 0.8, `Gamma` 0.75, `MaxSpeed` 80.
  - The SAT is 0 out of the water. There is no detail (no wheels) and no collision jolt in ikt's water model.
  - The soft lock is the ground one with `softLock` = `[steering] SoftLockBoat` (360) (0, none, with bridge steering).
  - Sign: ikt's DirectInput force is + to the left (its soft lock walls off with +40000 past full right), so the app's steering-frame force is -SAT.
  - Not in GTA VI yet: ikt also plays this model for amphibious cars in the water and for hovering vehicles (gain 100). Those cannot be told apart here, so cars get the ground model. The engine bits are clear while the drivetrain hook does not see the boat; the app then treats the engine as running.
- **Not available in GTA VI**:
  - Wet grip. ikt multiplies the SAT and damper by the tyre grip and the wet grip. Version 3 sends the tyre grip (`grip`, `tyreGrip`); take the wet grip as 1.
  - Handling mass and centre of mass. Use `steeredRestLoad` instead.
  - `fTractionCurveLateral`: version 3 sends the game's own equivalent, the tyre's peak slip angle, as `latSlipOpt` (6.75 deg on the road block of the tyre seen so far, 8 deg off-road). Without `FH_TYRE_KNOWN` it comes from the ini.
  - The hover transform ratio.

## Rate

- ikt runs this every frame at about 60 Hz. MozaVI's script tick is about 19 Hz.
- The app should run its own FFB loop. It should hold or interpolate the last packet's values and smooth steps, mainly the SAT and detail.
- Use `dt` and `seq` to spot gaps. A missing `seq` means a packet was lost.

## App side (GTAMOZA, implemented)

Marked "MozaVI port (local change)" in the app.

- **Model switch**: the FFB page, card "Force feedback model": Bridge (default) or ikt. Stored in `settings.json` as `iktFfb` (`AppSettings.iktFfb`, `shared/types.ts`), with ikt's `[FORCE_FEEDBACK]` defaults and menu ranges.
  - With Bridge, nothing changes: no `ffbIkt` key in the controls, and the bridge commands to the FFB host are as before.
  - With ikt, the controls carry `"ffbIkt":1`, so MozaVI sends this packet without any ini change.
- **Reading**: `electron/moza/bridge.ts` passes `MZFB` datagrams from 29758 to `onIktFfbPacket` (`electron/gta/telemetry-bridge.ts`). `electron/gta/ikt-ffb.ts` parses the packet and computes SAT, detail, damper and collision as listed above.
- **Who plays**:
  - Car or bike, driving: ikt's model.
  - Not driving, or `FH_OTHER_INPUT`: ikt's model, with no force.
  - Boat, driving: ikt's water model (batch 3 item 3, above). Its settings are ikt's defaults (`DEFAULT_IKT_WATER` in `ikt-ffb.ts`); the settings type in `shared/types.ts` has no water fields yet.
  - Aircraft or train: the bridge model (ikt plays no FFB there).
  - No packet for 500 ms: the bridge model again.
- **FFB host** (`tools/ffb-host/Program.cs`, `IktFfb`): gets `{"model":"ikt", force, damper, collision, collisionSeq, lockMult, steerSign, gain, dt, lutSeq, lut?}` on 29756. `lutSeq` names the app's LUT (0 none); the `lut` points (at most 512, 4 decimals) come only when it changes and once a second, and the host keeps the table between. It then:
  - ramps the force over the packet interval;
  - adds the soft lock from the live rim;
  - clamps, then applies the LUT;
  - plays ikt's damper as a native DirectInput friction effect (ikt's own effect type), with a computed fallback;
  - plays the 200 ms collision square wave;
  - scales everything by the app's Overall strength.
  
  Any bridge command switches the host back and zeroes the friction.
- **Tyre model (version 3)**: the ikt panel's "Tyre data" picks the SAT's source (`IktFfbSettings.satSource`):
  - "Game's slip angle and grip peak" (`gameSlip`): ikt's curve, with `gameSlip` (signed) over this wheel's `peakSlip`, x its `grip`.
  - "Game's tyre force" (`gameForce`): `forceLat` (signed) x a trail of 1 - |`gameSlip`| / (2.5 x `peakSlip`), over `steeredRestLoad`, x 1.5 (peak near 1), clamped to 1.5. No weight, grip, burst or long-slip factor: the game's force has them. Capped at 1.25 x ikt's curve on `gameSlip`/`peakSlip` x `grip` (the force alone is ~3 x steeper near centre and oscillated at road speed with the ~52 ms update).
  - "Slip from body motion" (`body`): ikt's way, with `latSlipOpt` and `grip`.
  - Default: `gameForce` (2026-12-16, after the physics-rate packet; the user found it drove much better). Was `body`.
  - Both game sources keep the game's signs, turned into ikt's convention per wheel corner by a sign learnt while cornering (30 packets in a row over 8 m/s with both angles past 2 deg agreeing; kept for the app session). Until learnt, and below 3 m/s or without `FH_TYRE_KNOWN`, that wheel uses `body`. (Taking the size from the game and the sign from the body angle made the two front tyres' toe forces add up when driving straight: a hard pull to one side, 2026-12-16.) The damper is x `tyreGrip`.
- **Bridge model**: not this packet. MozaVI's JSON telemetry carries the same tyre data as `frontAlign`, `tyreGrip` and `tyrePeak` (degrees), left out when unknown. The bridge model multiplies its centering by 1 - GripLoss x (1 - `frontAlign`), smoothed (FFB page, "Grip loss", default 60%). It uses `tyreGrip` for the tyre load in place of its own surface estimate.
- **Readout**: "Live (ikt)" card on the FFB page shows ikt's DisplayInfo values (FFBSat, FFBFin, Damper, Detail), the FFB bar, the per-wheel slip and the packet rate and losses. It uses IPC `gta:iktFfb`.

## Physics-rate tyre data ("MZFW", `[ffb] FastPacket=1`, 2026-12-16)

The full packet goes out once per script tick (~19 Hz). While it is on and the brake-pass hook is in, MozaVI also sends this from the brake pass, at most every 8 ms, to the same port:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | "MZFW" |
| 4 | u32 | sequence |
| 8 | u32 | time, microseconds (QPC; wraps) |
| 12 | u8 | wheel count (up to 6), then 3 pad bytes |
| 16 + 24 i | u8, u8, u16 | corner; flags (1 on the ground, 2 tyre data known); pad |
| +4 .. +20 | f32 x 5 | gameSlip (rad), forceLat (N), load (N), compression, slipRatio |

The body's velocity only changes once per game frame, so the app keeps the last full packet as the base and merges each MZFW into it by corner (suspension speed over the fast interval; the full packet's velocity change and new-car flag go on the next fast packet once) and runs ikt's model per fast packet. The FFB host runs ikt's passes every 4 ms (bridge: 15.6 ms).
