// MozaVI.asi: GTAMOZA's game bridge for GTA VI (Xbox Series 1.0.2.1, PE timestamp 1794606036) under larp + ViceHook.
//
// It speaks the protocol of GTAMOZA's Bridge.cs (SHVDN, GTA V) unchanged, so the GTAMOZA app and its force-feedback
// model work as they are:
//   - telemetry out: UDP 127.0.0.1:29755, JSON {"v":2,...}, every script tick (~18 Hz under larp);
//   - controls in:   UDP 127.0.0.1:29757 (or %TEMP%\gtamoza_controls.json): steer, throttle, brake, clutch, indL, indR,
//     gearUp / gearDown / gearMode (press counters from the wheel's paddles: a manual gearbox, not in Bridge.cs).
//   - steer in (MozaVI's own, 2026-12-16): UDP 127.0.0.1:29759, 12 bytes "MZS1", u32 sequence, f32 the controls'
//     steer, sent by the app with every controls packet (~500 Hz). The steering hook reads it at physics rate, so the
//     road wheels follow the rim within milliseconds instead of once per script tick (50-60 ms).
//   - FFB packet out (port plan batch 3, not in Bridge.cs): UDP 127.0.0.1:29758, binary "MZFB" (FFB-PACKET.md), only
//     with [ffb] Model=ikt or while the app's controls carry "ffbIkt":1 (its ikt FFB model); otherwise nothing.
//
// Where each value comes from in GTA VI is in ../../gtavi-moza-re.md. In short: natives for speed, velocity, rotation,
// body health, collisions, controls and the surface probe; the car's wheel objects for spin (+0x14), contact (+0xa0),
// compression (+0x80 = +0x84 spring + +0x88 tyre), steering angle (+0x11d4) and tyre radius (+0x1290); the engine and
// gearbox objects, found by one read-only hook on the drivetrain update (0x145198890), for rpm and gear.
//
// The control logic (smoothing, pedal curves, stop-then-brake reverse, handbrake from the clutch paddle) follows
// Bridge.cs: GTAMOZA, Copyright (c) GoblinThug, MIT License. Everything else is new; the GTA VI offsets used are
// facts found in this project's own analysis and in Manual-6 / REDLINE (no code from them).
//
// Rule: only what GTA VI forces differs from Bridge.cs; each difference says why where it is made. F11 shows the
// surface materials under the car (a test aid for sorting them).

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <vector>
#include <atomic>
#include <utility>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cctype>
#include <cstddef>
#include <iterator>
#include <mutex>
#include <share.h>

#include <Xinput.h>
#pragma comment(lib, "xinput.lib")

#include "MinHook.h"
#include "main.h"
#pragma warning(push)
#pragma warning(disable : 4189)  // the SDK's invoke<void> leaves its result unused
#include "nativecaller.h"
#pragma warning(pop)
#include "types.h"
#include "hud.h"

namespace {

constexpr uint32_t kBuild = 1794606036;
// Wheel buttons the app forwards (MOZA diagram numbers 1-128; accessories on the base, as the HGP shifter, are above 64).
constexpr int kWheelButtons = 128;

// ---- GTA VI 1.0.2.1 ------------------------------------------------------------------------------------------

constexpr uintptr_t RVA_NATIVE_LOCK = 0xaad44e0;
constexpr uintptr_t RVA_LOCK_ENTER = 0x4b40;
constexpr uintptr_t RVA_LOCK_LEAVE = 0x4d9dab0;
constexpr uintptr_t RVA_RESOLVE_ENTITY = 0x7ba630;  // (Entity* ref) -> entity object
constexpr uintptr_t RVA_WHEEL_COMP = 0x515d910;     // (entity id) -> wheel component (+0x94 count, +0x98 wheels)
constexpr uintptr_t RVA_DRIVETRAIN = 0x5198890;     // (ctx: +0x8 wheel set (+0x2e8 wheels), +0x10 sim state)
constexpr uint8_t kDrvPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
// (wheel, angle rad): sets one wheel's steer angle (+0x12bc = angle x per-wheel factor +0x1300 when the wheel steers).
// Its main caller 0x5135ca0 makes the angle from steer input x handling lock (+0x8) and rate-limits it first.
constexpr uintptr_t RVA_WHEEL_STEER = 0x5136380;
constexpr uint8_t kSteerPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x60};

// Wheel object.
constexpr uintptr_t W_SPIN = 0x14;        // f32 angular speed, rad/s
constexpr uintptr_t W_CONTACT = 0xa0;     // u32, non-zero on the ground
constexpr uintptr_t W_STEER = 0x11d4;     // f32 steer angle, front wheels (opposite sign to MOVE_LR)
constexpr uintptr_t W_FLAGS = 0x1198;     // u64; 0x2 left, 0x4 handbrake, 0x8 steered, 0x10 driven (GTA V layout)
constexpr uintptr_t W_BONE = 0x11a0;      // i16 0x1e/0x1f front, 0x20/0x21 rear
constexpr uintptr_t W_RADIUS = 0x1290;    // f32 tyre radius, m
// f32, likely tyre temperature (VehScan recording, 2026-12-09): ~11.2 at rest, rear tyres up to ~179 in a burnout,
// back to ~11.2 within ~5 s; rises on wheels that skid or drag. Not named by anything in the game: a candidate.
constexpr uintptr_t W_TEMP = 0xbd8;
// Engine (sim state +0x2a0) and gearbox (sim state +0x2a8).
constexpr uintptr_t E_SPEED = 0x34, E_TOP = 0x70, E_IDLE = 0x74;               // rad/s
// f32 the engine's throttle (-1..1, the engine uses its magnitude). From the exe: the drivetrain update copies
// eng+0x30..+0x4c to a work block (0x145199350), and the game's own limiter (0x14519c830) writes 0 to the copy's
// +0x0 when the copy's +0x4 (eng+0x34, the speed) reaches the cut point. Recomputed every physics step.
constexpr uintptr_t E_THROTTLE = 0x30;
constexpr uintptr_t G_ENGAGED = 0xc4, G_REVERSE = 0xe4, G_FIRST = 0xe8;         // i32
// Manual gearbox (2026-12-10; the method is from Manual-6's SPEC.md, facts only, checked against the exe): at the end
// of the gearbox update the game clamps the gear it wants (+0xcc) between +0xdc (lowest allowed) and +0xd8 (highest),
// then shifts to it with its own clutch, timer and torque cut. +0xd4 = number of gear indices, +0x28 = ratio table.
constexpr uintptr_t G_EFF_RATIO = 0x84;  // f32: ratio[engaged] x final drive, 0 = neutral
constexpr uintptr_t G_CLUTCH = 0x58, G_CLUTCH_TARGET = 0x60, G_HANDLING = 0x8;  // f32, f32, ptr
constexpr uintptr_t H_CLUTCH_RATE = 0x2c;  // handling: clutch rate (the game scales it for downshifts)
constexpr uintptr_t RVA_DOWNSHIFT_RATE_SCALE = 0x5fc6edc;  // float the game multiplies the rate by on a downshift
constexpr uintptr_t G_WANTED = 0xcc, G_MAX = 0xd8, G_MIN = 0xdc, G_COUNT = 0xd4, G_RATIOS = 0x28;
constexpr uintptr_t RVA_GEARBOX = 0x5199c60;  // gearbox update (rcx gearbox; 14 arguments, 10 of them on the stack)
constexpr uint8_t kGbxPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
// Brake pass (assists): when it returns, a wheel group's drive torque rec+0x2c, brake rec+0x38 and handbrake rec+0x3c
// are final for the physics step and not yet used by the spin integrator. rcx ctx (as the drivetrain's); xmm1..3 and
// 8 stack slots, passed through. Records: sim = [ctx+0x10], rec(w) = sim + 0x6d0 + 0x70 x [sim+0x1320+4w].
constexpr uintptr_t RVA_BRAKE_PASS = 0x5192470;
constexpr uint8_t kBrakePrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                      0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x58};
constexpr uintptr_t W_COMPRESSION = 0x80;   // f32 suspension compression (> 0 loaded)
constexpr uintptr_t W_RUNFLAGS = 0x1190;    // u32; 0x4 / 0x8 burnout
constexpr uintptr_t W_SLIP = 0xb64;         // f32 slip ratio: (spin x r - v_long) / max(0.3, |v_long|)
constexpr uintptr_t W_VLONG = 0xb94;        // f32 contact longitudinal velocity, m/s
constexpr uintptr_t W_LOAD = 0xbbc;         // f32 normal load, N
// The game's tyre model (2026-12-16; re-probes.cpp "Drive mode, assists and the tyre model"): the tyre object sits at
// wheel +0xae0. Checked in a drive: +0xb60 is the slip the tyre force function gets, +0xb70 the tyre's peak.
constexpr uintptr_t W_TYRE_DATA = 0xae0;    // ptr the tyre's entry (PSO CTyreDataSet, 0xa8 bytes; +0x10 road peak mu)
constexpr uintptr_t W_TYRE_PERF = 0xae8;    // ptr the active performance block (the entry's road +0x0 or off-road
                                            // +0x20 one): +0x10 peak friction coefficient
constexpr uintptr_t W_LAT_SLIP = 0xb60;     // f32 tan of the lateral slip angle (clamped to +-10 at a crawl)
constexpr uintptr_t W_PEAK_LAT = 0xb70;     // f32 tan of the tyre's peak slip angle (the most side force)
constexpr uintptr_t W_PEAK_RATIO = 0xb74;   // f32 the tyre's peak slip ratio
constexpr uintptr_t W_GRIP_MULT = 0xbe0;    // f32 a grip multiplier on the friction (1.0 in every drive so far)
constexpr uint64_t WF_NATIVE_ABS = 0x100000;  // W_FLAGS: the car has the game's own ABS
// Throttle shaping ([pedals] PhysicsThrottle, BlipMode=match, [assists] TCSCutPath=hook; port plan batch 2 item 10).
// From the SDK's drivetrain notes (gta6-modding-sdk docs/drivetrain_abi.md and runtime/loader/src/drivetrain_consts.hpp,
// confirmed there in the disassembly, not yet run in game): void(gearbox* rcx, float* throttle rdx, float brake xmm2,
// u32 flag r9, then omega, the engine-side wheel speed, airborne, omegaNorm and dt in 5 stack slots). Its only caller
// is the drivetrain pre-step (0x14519b73e), which reloads the throttle from *rdx after the call, so a value written
// there after the original returns feeds the clutch, engine +0x30 and the engine torque of the same physics substep.
// The pre-step skips the call when no driven wheel passes its ground test (wheels in the air).
constexpr uintptr_t RVA_THROTTLE = 0x519da80;
constexpr uint8_t kThrPrologue[] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83,
                                    0xEC, 0x50, 0xC5, 0x78, 0x29, 0x44, 0x24, 0x40};
constexpr uintptr_t G_FINAL_DRIVE = 0x78;  // f32: the final drive (+0x84 = ratio[engaged] x this)

// Natives.
constexpr uint64_t N_PLAYER_PED_ID = 0x6471F11FF69D8A77ull;
constexpr uint64_t N_IS_PED_SITTING_IN_ANY_VEHICLE = 0x124601077D955A79ull;
constexpr uint64_t N_GET_VEHICLE_PED_IS_USING = 0xE5D157829F6B52FEull;
constexpr uint64_t N_GET_PED_IN_VEHICLE_SEAT = 0x8F49AC9944BF22DDull;
constexpr uint64_t N_GET_ENTITY_SPEED = 0x5ACC207E04945AEFull;
constexpr uint64_t N_GET_ENTITY_SPEED_VECTOR = 0x95BE623A0D24F67Eull;
constexpr uint64_t N_GET_ENTITY_ROTATION_VELOCITY = 0x9749C5EA51F1FB46ull;
constexpr uint64_t N_GET_ENTITY_COORDS = 0x6C660BB25792A0F9ull;
constexpr uint64_t N_GET_ENTITY_MODEL = 0x6DEF2C9A2589560Cull;
constexpr uint64_t N_IS_VEHICLE_ON_ALL_WHEELS = 0xD69AB11FF2A2EE6Aull;
constexpr uint64_t N_HAS_ENTITY_COLLIDED_WITH_ANYTHING = 0x38B06F0020E78AE1ull;
constexpr uint64_t N_GET_VEHICLE_BODY_HEALTH = 0x81CC3E91BDEEC47Aull;
constexpr uint64_t N_DAMAGED_BY_ANY_VEHICLE = 0x219A3BDC96A283D9ull;
constexpr uint64_t N_DAMAGED_BY_ANY_PED = 0xD2AD278166CB163Bull;
constexpr uint64_t N_DAMAGED_BY_ANY_OBJECT = 0x7F32DC598C4489C7ull;
constexpr uint64_t N_CLEAR_ENTITY_LAST_DAMAGE_ENTITY = 0xB23102F044E65382ull;
constexpr uint64_t N_GET_GAME_TIMER = 0x582C0998B0981713ull;
constexpr uint64_t N_START_SHAPE_TEST_LOS_PROBE = 0xC22B06F181160A27ull;
constexpr uint64_t N_GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL = 0xCB8BC0376085ADD5ull;
// Its core (0x4483120) writes the end and normal Vector3s with vmovaps: both must be 16-byte aligned (alignas(16)), or
// it faults. Found 2026-12-16 when [debug] SurfaceLabels crashed the game; the older callers were aligned by luck.
// Batch 2 items 6, 9 (ViceHook table ids, "corroborated"; not yet seen to work in GTA VI):
// GET_WORLD_POSITION_OF_ENTITY_BONE (entity, bone index) for ESP's wheel places (the wheel's bone +0x11a0 taken as
// the index), and GET_MODEL_DIMENSIONS (model, Vector3* min, Vector3* max; 16-byte vectors) for adaptive cruise's
// rays (ikt MultiCast). The rays use the LOS probe above (ikt: its synchronous twin; this one answers a tick later).
constexpr uint64_t N_GET_WORLD_POSITION_OF_ENTITY_BONE = 0xCB97E35A7D305AF1ull;
constexpr uint64_t N_GET_MODEL_DIMENSIONS = 0x2FAB58182347222Aull;
constexpr uint64_t N_GET_CONTROL_NORMAL = 0xACD84A9C13C36472ull;
constexpr uint64_t N_SET_CONTROL_VALUE_NEXT_FRAME = 0x045C4FA1175DA798ull;
constexpr uint64_t N_IS_CONTROL_JUST_PRESSED = 0x580417101DDB492Full;  // (group, joaat("input_...")) -> BOOL
constexpr uint64_t N_SET_VEHICLE_ENGINE_ON = 0x3465D18749B305EBull;
constexpr uint64_t N_DISABLE_CONTROL_ACTION = 0xFE99B66D079CF6BCull;  // (group, joaat("input_..."), related)
constexpr uint64_t N_SET_VEHICLE_INDICATOR_LIGHTS = 0x1561A233A564614Aull;
// ViceHook's native table names these "corroborated" (the name fits the code layout; behaviour not checked in game).
// SDK: GTA VI's engine health is 0..1 (1 - the mean damage of the engine parts), not GTA V's -4000..1000.
constexpr uint64_t N_GET_VEHICLE_ENGINE_HEALTH = 0xBC4DDF7E6F240053ull;
constexpr uint64_t N_SET_VEHICLE_ENGINE_HEALTH = 0x74B9AB107423A466ull;
// (entity, force type, force vec3, component, isDirectionRel, isForceRel, p8): ikt's hill gravity call.
constexpr uint64_t N_APPLY_FORCE_TO_ENTITY_CENTER_OF_MASS = 0xACCB24C8CE258313ull;

// joaat("INPUT_VEH_...").
constexpr Hash IN_ACCEL = 0x5B9FD4E2, IN_BRAKE = 0x6E1F639B, IN_HANDBRAKE = 0x65D24C98, IN_MOVE_LR = 0xF1E2852C;
// The RDR2-era car controls GTA VI's own scripts use (gta6-modding-sdk controls table): the GTA V pair above took the
// injected value (GET_CONTROL_NORMAL read it back) but did not move the car, so the pedals go to both pairs.
constexpr Hash IN_CAR_ACCEL = 0xB9F544B0, IN_CAR_BRAKE = 0xD1887B3F;
// MozaVI port (local change): GTA VI's boats have their own controls (gta6-modding-sdk controls.h:
// INPUT_VEH_BOAT_ACCELERATE / _BRAKE / _TURN_LR); the car pair did not drive a boat (user 2026-12-14). A boat has no
// steered wheels for the steering hook, so its rudder goes in as BOAT_TURN_LR (sign as MOVE_LR; to be checked in game).
constexpr Hash IN_BOAT_ACCEL = 0xB341E812, IN_BOAT_BRAKE = 0x428D5F39, IN_BOAT_TURN_LR = 0xD8DFCAB3;
// joaat("INPUT_FRONTEND_PAUSE") and its _ALTERNATE (both in this build's control table, gta6-modding-sdk).
constexpr Hash IN_PAUSE = 0xD82E0BD2, IN_PAUSE_ALT = 0x4A903C11;
// joaat("INPUT_LOOK_BEHIND") (gta6-modding-sdk controls table; ikt's ControlVehicleLookBehind), for AutoLookBack.
constexpr Hash IN_LOOK_BEHIND = 0x9959A6F0;
// The car's other wheel buttons ([buttons] Horn, Lights, Camera, RadioNext / RadioPrev, LookLeft / LookRight; ikt
// injects the same controls with SET_CONTROL_VALUE_NEXT_FRAME): joaat("INPUT_VEH_HORN"), "INPUT_VEH_HEADLIGHT",
// "INPUT_NEXT_CAMERA", "INPUT_VEH_NEXT_RADIO", "INPUT_VEH_PREV_RADIO", "INPUT_LOOK_LR" (all in this build's control
// table, gta6-modding-sdk controls.md). Not yet seen to work in GTA VI. This build also has INPUT_VEH_HEADLIGHT_NEXT
// (0xDE54E22B), the one to try if the headlight control does nothing.
constexpr Hash IN_HORN = 0x63A0D258, IN_HEADLIGHT = 0xF1301666, IN_NEXT_CAMERA = 0x7F8D09B8;
// joaat("INPUT_VEH_HEADLIGHT_NEXT") (0xDE54E22B, control 851) steps Off -> Low -> Full -> Auto; [buttons] HighBeam now
// sets the headlight state directly instead (carControlsTick).
constexpr Hash IN_NEXT_RADIO = 0x22E0F7E7, IN_PREV_RADIO = 0x9785CE13, IN_LOOK_LR = 0xA987235F;
constexpr Hash IN_LOOK_UD = 0xD2047988;  // joaat("INPUT_LOOK_UD") (as IN_LOOK_LR = joaat("INPUT_LOOK_LR"))
// [buttons] Phone...: joaat("INPUT_PHONE"), "INPUT_FRONTEND_UP" / _DOWN / _LEFT / _RIGHT / _ACCEPT / _CANCEL and
// "INPUT_CELLPHONE_CANCEL" (gta6-modding-sdk controls table; this build has no CELLPHONE_UP etc., so the phone is
// taken to read the frontend ones). The frontend set alone did not move the phone (user 2026-12-15), so the script
// pad set goes in beside it: "INPUT_SCRIPT_PAD_UP" / _DOWN / _LEFT / _RIGHT, "INPUT_SCRIPT_RDOWN" (A) and
// "INPUT_SCRIPT_RRIGHT" (B), which GTA VI's script UIs read.
constexpr Hash IN_SP_UP = 0x0DC15ADD, IN_SP_DOWN = 0xB1DA5574, IN_SP_LEFT = 0x1AF81D9E, IN_SP_RIGHT = 0x82A9B758;
constexpr Hash IN_SP_A = 0x37933367, IN_SP_B = 0x22A3B800;
constexpr Hash IN_PHONE = 0x4CF871D0, IN_FE_UP = 0x6319DB71, IN_FE_DOWN = 0x05CA7C52, IN_FE_LEFT = 0xA65EBAB4;
constexpr Hash IN_FE_RIGHT = 0xDEB34313, IN_FE_ACCEPT = 0xC7B5340A, IN_FE_CANCEL = 0x156F7119, IN_PHONE_CANCEL = 0xDD833287;
// STOP_CONTROL_SHAKE (int pad), [input] StopPadShake. ViceHook's table id for it; the plan's 0x38C16A305E8CDC8D is the
// NativeDB hash of the same native (handler 0x144bdc380 in both).
constexpr uint64_t N_STOP_CONTROL_SHAKE = 0xA1732372C73E95CFull;
// SET_CONTROL_SHAKE (int pad, int duration ms, int frequency 0..255), [controller] StallRumble (batch 3 item 4; ikt's
// stall rumble). ViceHook's table id, "corroborated" (handler 0x144bdbe10); not yet seen to work in GTA VI.
constexpr uint64_t N_SET_CONTROL_SHAKE = 0xECA72F2AB74C7793ull;
// [engine] DisableAutostart / LeaveEngineRunning (ikt Misc::UpdateEngineOnOff, plan 3.5; ViceHook table ids, as above):
// GET_VEHICLE_PED_IS_ENTERING (ped, bool) "corroborated" (the plan's 0xF92691AED837A5FC is its NativeDB hash; ikt's
// GET_VEHICLE_PED_IS_TRYING_TO_ENTER is not in this build), IS_CONTROL_PRESSED (group, control) "verified-high", and
// joaat("INPUT_VEH_EXIT") (gta6-modding-sdk controls.md; ikt's ControlVehicleExit).
constexpr uint64_t N_GET_VEHICLE_PED_IS_ENTERING = 0x27C85A0306D96E51ull;
constexpr uint64_t N_IS_CONTROL_PRESSED = 0x6A8DA5B50C5DE432ull;
constexpr Hash IN_VEH_EXIT = 0xFEFAB9B4;
// Batch 1 items 31, 32, 35 (ViceHook table ids, matched to the NativeDB names by handler RVA in
// vicehook/data/natives-1794606036.json; confidence as that table gives it):
// IS_PED_RUNNING_MOBILE_PHONE_TASK (ped, bool) "corroborated" ([gearbox] IgnoreShiftsUI, ikt isUIActive).
constexpr uint64_t N_IS_PED_RUNNING_MOBILE_PHONE_TASK = 0x7D0DA88AD501AD08ull;
// [misc] PlayerCheck (ikt Util::PlayerAvailable). IS_PLAYER_BEING_ARRESTED takes a ped in GTA VI ("guide-order-
// conflict": the argument order is not settled), IS_PED_DEAD_OR_DYING (ped, bool), GET_PLAYER_INDEX () and
// IS_PLAYER_PLAYING (player): false while the player is dead, arrested or in a switch. This build has no cutscene
// native and no IS_PLAYER_CONTROL_ON, so IS_PLAYER_PLAYING stands in for both (unverified).
constexpr uint64_t N_IS_PLAYER_BEING_ARRESTED = 0x9C3A7C8B37E7C516ull;
constexpr uint64_t N_IS_PED_DEAD_OR_DYING = 0x7736AFC7CCE82124ull;
constexpr uint64_t N_GET_PLAYER_INDEX = 0x26A8372BB81C7A4Full;
constexpr uint64_t N_IS_PLAYER_PLAYING = 0x93551A734004CA67ull;
// [misc] HidePlayerInFPV (ikt Misc.HidePlayerInFPV). ikt checks GET_FOLLOW_PED_CAM_VIEW_MODE() == 4, which this build
// lacks; IS_CINEMATIC_FIRST_PERSON_VEHICLE_INTERIOR_CAM_RENDERING () ("inferred-medium") is the closest: the in-car
// first person camera. IS_FIRST_PERSON_CAMERA_ACTIVE exists too but its three arguments are unknown, so it is not used.
// SET_ENTITY_VISIBLE (entity, visible) "corroborated" (ViceHook SDK natives.h; GTA V had a third argument, not here);
// IS_ENTITY_VISIBLE (entity).
constexpr uint64_t N_IS_CINEMATIC_FP_VEHICLE_CAM = 0x7A1B32DF74B52D9Aull;
constexpr uint64_t N_SET_ENTITY_VISIBLE = 0x37B27ED0E86B4B03ull;
constexpr uint64_t N_IS_ENTITY_VISIBLE = 0x805BFB3500369134ull;
// The FFB packet (batch 3 item 1; ikt reads both for its FFB): IS_VEHICLE_TYRE_BURST (vehicle, tyre index, completely)
// "inferred-medium" (ViceHook natives-1794606036.json), tyre indices taken as GTA V's (0 / 1 front left / right, 4 / 5
// rear; not yet checked in GTA VI); GET_ENTITY_SUBMERGED_LEVEL (entity) "corroborated", 0..1.
constexpr uint64_t N_IS_VEHICLE_TYRE_BURST = 0x0522993D57192214ull;
constexpr uint64_t N_GET_ENTITY_SUBMERGED_LEVEL = 0xC02617CEB5883C08ull;
// [debug] NpcInfo (batch 3 item 5; ViceHook table ids, "corroborated"; not yet seen to work in GTA VI).
// GET_PED_NEARBY_VEHICLES (ped, out cell): read from the exe (handler 0x144bcb6a0 -> 0x144beaa60), GTA VI ignores any
// array passed in and writes into the cell a pointer to a new script array it allocates: +0x8 count (u32), +0x10
// element size (u32), +0x14 bit 0 set = elements are 8-byte references, elements from +0x28; each vehicle is a
// 16-byte entity reference (the same as natives return).
// GET_SCREEN_COORD_FROM_WORLD_COORD (vector3, float* x, float* y) -> bool (handler 0x143c0c570 -> 0x1429e3070, the
// SDK's camera.world_to_screen): writes floats 0..1 and returns true on screen; -1, -1 and false off it.
constexpr uint64_t N_GET_PED_NEARBY_VEHICLES = 0x05DEF27D30079634ull;
constexpr uint64_t N_GET_SCREEN_COORD_FROM_WORLD_COORD = 0x3374F13934AF2850ull;

// ---- surface materials ---------------------------------------------------------------------------------------
// Every surface carries a material index, and GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL turns it into a 32-bit material
// ID through the game's material table at [0x14a9b33c0] (+0x18 count, +0x1c stride, +0x20 entries; each entry's +0x18
// points at its name). The ID is the game's hash of the name (0x4fc21d0). MozaVI read the
// whole table on 2026-12-16: 653 materials, from "road_tarmac" to "veg_hedge" (moza-re/gtavi-materials-1.0.2.1.csv).
//
// materials.h (made by tools/materials_h.py from that file) gives each one of GTAMOZA's five surface types by its name:
// rumble strips are kerbs; terrain, track, stunt, deform, pom, submerged and veg materials are sand, grass or dirt
// (gravel, mud, scree, leaves and the like count as dirt); everything else (roads, paths, concrete, metal, wood, hard
// rock, snow) is asphalt. Until then this table was guessed from what was being driven on; the names showed most guesses
// right, but 0x218e54fc, taken for a kerb, is terrain_grass_dead.
#include "materials.h"

constexpr int kMaxWheels = 6;
constexpr unsigned short kTelemetryPort = 29755, kControlPort = 29757;


// ---- small helpers ----------------------------------------------------------------------------------------------

uintptr_t g_base = 0;

bool copyGuarded(void* dst, uintptr_t src, size_t n) {
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(src), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::memset(dst, 0, n);
        return false;
    }
}

template <typename T>
T rd(uintptr_t at) {
    T v{};
    if (at > 0x10000) copyGuarded(&v, at, sizeof(T));
    return v;
}

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
float dot3(const float* a, const Vector3& b) { return a[0] * b.x + a[1] * b.y + a[2] * b.z; }
float softPedal(float x, float gamma) { return x <= 0 ? 0 : (x >= 1 ? 1 : std::pow(x, gamma)); }

uint64_t nowMs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return t / 10000 - 11644473600000ull;  // Unix ms, as Bridge.cs sends
}

void logf(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    char full[560];
    std::snprintf(full, sizeof full, "MozaVI: %s", line);
    logLine(full);
}

uintptr_t entityObject(const Entity& e) {
    using LockFn = void(__fastcall*)(uintptr_t);
    using ResolveFn = uintptr_t(__fastcall*)(const Entity*);
    const uintptr_t lock = g_base + RVA_NATIVE_LOCK;
    reinterpret_cast<LockFn>(g_base + RVA_LOCK_ENTER)(lock);
    uintptr_t p = 0;
    __try {
        p = reinterpret_cast<ResolveFn>(g_base + RVA_RESOLVE_ENTITY)(&e);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        p = 0;
    }
    reinterpret_cast<LockFn>(g_base + RVA_LOCK_LEAVE)(lock);
    return p > 0x10000 ? p : 0;
}

uintptr_t wheelComponent(uint32_t id) {
    using Fn = uintptr_t(__fastcall*)(uint32_t);
    __try {
        const uintptr_t w = reinterpret_cast<Fn>(g_base + RVA_WHEEL_COMP)(id);
        return w > 0x10000 ? w : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// ---- drivetrain hook: finds the player car's engine and gearbox ----------------------------------------------

std::atomic<uint64_t> g_playerWheel0{0};
std::atomic<uint64_t> g_engine{0}, g_gearbox{0};
std::atomic<uint32_t> g_drvSeq{0};
// Whose g_engine / g_gearbox they are: the first wheel object the hook matched, stored after them (release), so the
// script tick takes them as live only for the car it is in now (a seat change straight into another car, or a car
// warped in by a trainer, would otherwise run a tick on the old car's pointers).
std::atomic<uint64_t> g_drvWheel0{0};
std::atomic<int> g_inHook{0};
bool g_hooked = false;

using DrvFn = void(__fastcall*)(uint64_t, float, float, float, float);
DrvFn g_drvOrig = nullptr;

// [debug] NpcInfo (plan 7.25): other cars' engine and gearbox, noted by the drivetrain hook only while the overlay is
// on (one relaxed load otherwise). The hook runs for every car the physics steps, so the same match as the player's
// (the wheel set's first wheel object) finds any car's. A small direct-mapped table keyed by that wheel object: a
// slot is overwritten by the last car that hashed to it, and its key is cleared while it is rewritten, so a reader that
// sees the same key before and after reading the pointers has one car's pair (two cars writing one slot in the same
// instant could still mix them; for a debug readout that is acceptable). "at" is GetTickCount64's low 32 bits: a car
// the physics no longer steps (parked, asleep) goes stale and shows no gear or rpm.
constexpr int kNpcDrvSlots = 128;
struct NpcDrvSlot {
    std::atomic<uint64_t> wheel0{0}, eng{0}, gb{0};
    std::atomic<uint32_t> at{0};
};
NpcDrvSlot g_npcDrv[kNpcDrvSlots];
std::atomic<bool> g_npcDrvOn{false};
int npcDrvSlot(uint64_t wheel0) { return static_cast<int>(((wheel0 >> 4) * 0x9E3779B97F4A7C15ull) >> 57); }

// Read-only: the player's car is the one whose wheel set holds the player's first wheel object.
void __fastcall drvHook(uint64_t ctx, float a, float b, float c, float d) {
    g_inHook.fetch_add(1);
    const uint64_t w0 = g_playerWheel0.load(std::memory_order_relaxed);
    const bool npc = g_npcDrvOn.load(std::memory_order_relaxed);
    if (w0 || npc) {
        const uint64_t wset = rd<uint64_t>(ctx + 0x8);
        const uint64_t first = wset ? rd<uint64_t>(wset + 0x2e8) : 0;
        if (w0 && first == w0) {
            const uint64_t sim = rd<uint64_t>(ctx + 0x10);
            g_engine.store(rd<uint64_t>(sim + 0x2a0), std::memory_order_relaxed);
            g_gearbox.store(rd<uint64_t>(sim + 0x2a8), std::memory_order_relaxed);
            g_drvWheel0.store(first, std::memory_order_release);
            g_drvSeq.fetch_add(1, std::memory_order_relaxed);
        } else if (npc && first > 0x10000) {
            const uint64_t sim = rd<uint64_t>(ctx + 0x10);
            NpcDrvSlot& s = g_npcDrv[npcDrvSlot(first)];
            s.wheel0.store(0, std::memory_order_relaxed);
            s.eng.store(rd<uint64_t>(sim + 0x2a0), std::memory_order_relaxed);
            s.gb.store(rd<uint64_t>(sim + 0x2a8), std::memory_order_relaxed);
            s.at.store(static_cast<uint32_t>(GetTickCount64()), std::memory_order_relaxed);
            s.wheel0.store(first, std::memory_order_release);
        }
    }
    g_drvOrig(ctx, a, b, c, d);
    g_inHook.fetch_sub(1);
}
// The engine and gearbox the hook last saw for the car whose first wheel object is wheel0, if within the last second.
bool npcDrvFind(uint64_t wheel0, uintptr_t* eng, uintptr_t* gb) {
    if (wheel0 <= 0x10000) return false;
    const NpcDrvSlot& s = g_npcDrv[npcDrvSlot(wheel0)];
    if (s.wheel0.load(std::memory_order_acquire) != wheel0) return false;
    const uintptr_t e = s.eng.load(std::memory_order_relaxed), g = s.gb.load(std::memory_order_relaxed);
    const uint32_t at = s.at.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (s.wheel0.load(std::memory_order_relaxed) != wheel0) return false;
    if (static_cast<uint32_t>(GetTickCount64()) - at > 1000 || e <= 0x10000 || g <= 0x10000) return false;
    *eng = e, *gb = g;
    return true;
}

// ---- direct steering: Bridge.cs sets the car's steering angle itself (shaped x 50 deg). Here the same angle goes
// into the player's steered wheels as they are set, after the game's own steer rate limit.

constexpr float kSteerLockRad = 0.87266463f;  // Bridge.cs: 50 deg
// [steering] Mode=ikt: the most the road wheels turn (80 deg, AngleMax's own top). AngleMax or the car's lock times
// SteeringMult could ask for up to 160 deg, which the game's tyre model was never tried with (review).
constexpr float kSteerMaxRad = 1.3962634f;
std::atomic<uint64_t> g_playerWheels[6] = {};
std::atomic<float> g_steerAngle{0};
// [steering] SpeedSteer: the road wheels' share of the rim's angle at this speed (1 slow; set each tick, used in
// steerHook so the direct channel's angles get it too).
std::atomic<float> g_steerSpeedMul{1.0f};
std::atomic<uint64_t> g_steerUntil{0};  // GetTickCount64 ms; the override stops if the script stops refreshing it
// GetTickCount64 ms when the game last set one of the player's steered wheels through the hook ([steering]
// EngineOffSteer: when the game stops steering, e.g. with the engine off, MozaVI writes the angle itself).
std::atomic<uint64_t> g_steerHookAt{0};
bool g_steerHooked = false;

using SteerFn = void(__fastcall*)(uint64_t, float, float, float);  // rcx wheel, xmm1 angle; xmm2/3 passed through
SteerFn g_steerOrig = nullptr;

// Steering glitch log (2026-12-16, diagnostic; user: the wheel flicks to a big angle now and then). The hook keeps,
// per player wheel, the biggest one-call jump of the angle it hands the game, and counts calls with no override (the
// game's own angle goes in then). steerDiagTick logs them.
struct SteerDiag {
    std::atomic<uint32_t> lapsed{0}, jumps{0};
    std::atomic<float> jump{0}, from{0}, to{0};
    std::atomic<bool> jumpGame{false};
} g_sd;
float g_sdLast[6] = {};
bool g_sdLastOver[6] = {};
// Direct steering channel (2026-12-16; user: make the steering more responsive). The script tick (50-60 ms apart)
// used to set g_steerAngle, which the hook then held between ticks. Now the app also sends its steer alone to UDP
// 29759 with every controls packet; the hook drains that socket itself (at most every 0.5 ms, non-blocking, one
// thread at a time) and maps the newest rim position with the tick's own ikt steering numbers ([steering] Mode=ikt:
// range / soft lock, Gamma, the road-wheel lock), so the result equals what the next tick would have set, only
// sooner. Bridge mode keeps the tick's angle (its smoothing and boosts are per tick). Older apps send nothing: then
// the tick's angle as before. The in-car wheel and the hands take the newest rim position too (rimSteerNow).
constexpr unsigned short kSteerPort = 29759;
SOCKET g_steerRx = INVALID_SOCKET;
struct FastSteer {
    std::atomic<bool> on{false};  // the tick's ikt-mode wheel steering is live
    std::atomic<float> scale{1.0f}, gamma{1.0f}, lock{kSteerLockRad};
    std::atomic<float> x{0.0f};       // the newest rim position, -1..1 (the controls' steer)
    std::atomic<int64_t> at{0};       // QPC ticks when it came
    std::atomic<int64_t> polledAt{0};
    std::atomic<uint32_t> packets{0};
} g_fs;
// Fast pedals (2026-12-16): the app's 24-byte "MZS2" packet also carries the raw throttle, brake and clutch; the brake
// pass (fastPedals) scales the wheels' drive and brake by the newest pedal over the tick's, every physics step.
struct FastPedals {
    std::atomic<float> thr{0.0f}, brk{0.0f};  // the newest raw pedals, 0..1 (as the controls' throttle and brake)
    std::atomic<bool> have{false};            // an MZS2 packet came (older apps send MZS1: steer only)
    std::atomic<float> thrTick{-1.0f}, brkTick{-1.0f};  // the tick's injected pedal when it is the plain pedal; else -1
    std::atomic<bool> brkOnset{false};        // the tick allows a brake from nothing (driving forward, plain pedal)
    std::atomic<uint64_t> tickAt{0};
    std::atomic<uint32_t> thrSteps{0}, brkSteps{0}, onsets{0};
} g_fp;
int64_t qpcNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
int64_t qpcFreq() {
    static const int64_t f = [] {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        return q.QuadPart;
    }();
    return f;
}
void fastSteerPoll() {
    const SOCKET sock = g_steerRx;
    if (sock == INVALID_SOCKET) return;
    const int64_t now = qpcNow();
    int64_t prev = g_fs.polledAt.load(std::memory_order_relaxed);
    if (now - prev < qpcFreq() / 2000 || !g_fs.polledAt.compare_exchange_strong(prev, now)) return;
    char buf[64];
    for (int i = 0; i < 512; ++i) {
        const int n = recv(sock, buf, sizeof buf, 0);
        if (n <= 0) break;
        float v;
        const bool v2 = n == 24 && std::memcmp(buf, "MZS2", 4) == 0;
        if (!v2 && (n != 12 || std::memcmp(buf, "MZS1", 4) != 0)) continue;
        std::memcpy(&v, buf + 8, 4);
        if (!std::isfinite(v)) continue;
        if (v2) {
            float t, b;
            std::memcpy(&t, buf + 12, 4), std::memcpy(&b, buf + 16, 4);
            if (!std::isfinite(t) || !std::isfinite(b)) continue;
            g_fp.thr.store(clampf(t, 0.0f, 1.0f), std::memory_order_relaxed);
            g_fp.brk.store(clampf(b, 0.0f, 1.0f), std::memory_order_relaxed);
            g_fp.have.store(true, std::memory_order_relaxed);
        }
        g_fs.x.store(clampf(v, -1.0f, 1.0f), std::memory_order_relaxed);
        g_fs.at.store(qpcNow(), std::memory_order_relaxed);
        g_fs.packets.fetch_add(1, std::memory_order_relaxed);
    }
}
// The newest rim position from the direct channel, if one came in the last 100 ms.
bool fastRim(float* x) {
    fastSteerPoll();
    const int64_t at = g_fs.at.load(std::memory_order_relaxed);
    if (!at || qpcNow() - at > qpcFreq() / 10) return false;
    *x = g_fs.x.load(std::memory_order_relaxed);
    return true;
}
bool fastSteerAngle(float* angle) {
    float x;
    if (!g_fs.on.load(std::memory_order_relaxed) || !fastRim(&x)) return false;
    const float g = std::pow(std::fabs(x), g_fs.gamma.load(std::memory_order_relaxed));
    const float sh = clampf(g_fs.scale.load(std::memory_order_relaxed) * (x < 0 ? -g : g), -1.0f, 1.0f);
    *angle = -sh * g_fs.lock.load(std::memory_order_relaxed);
    return std::isfinite(*angle);
}
void __fastcall steerHook(uint64_t wheel, float angle, float x2, float x3) {
    g_inHook.fetch_add(1);
    if (rd<uint64_t>(wheel + W_FLAGS) & 8) {
        for (int i = 0; i < 6; ++i)
            if (g_playerWheels[i].load(std::memory_order_relaxed) == wheel) {
                const bool over = GetTickCount64() < g_steerUntil.load(std::memory_order_relaxed);
                if (over) {
                    float fast;
                    angle = fastSteerAngle(&fast) ? fast : g_steerAngle.load(std::memory_order_relaxed);
                    angle *= g_steerSpeedMul.load(std::memory_order_relaxed);  // [steering] SpeedSteer
                    g_steerHookAt.store(GetTickCount64(), std::memory_order_relaxed);
                } else {
                    g_sd.lapsed.fetch_add(1, std::memory_order_relaxed);
                }
                const float d = std::fabs(angle - g_sdLast[i]);
                if (d > 0.2f && std::isfinite(angle)) {
                    g_sd.jumps.fetch_add(1, std::memory_order_relaxed);
                    if (d > g_sd.jump.load(std::memory_order_relaxed))
                        g_sd.jump.store(d), g_sd.from.store(g_sdLast[i]), g_sd.to.store(angle),
                            g_sd.jumpGame.store(!over || !g_sdLastOver[i]);
                }
                g_sdLast[i] = angle, g_sdLastOver[i] = over;
                break;
            }
    }
    g_steerOrig(wheel, angle, x2, x3);
    g_inHook.fetch_sub(1);
}

// ---- settings: MozaVI.ini beside the plugin ([gearbox] section); read at load (Insert reloads). Missing keys take
// ikt's defaults (all extras off).
struct Config {
    bool downshiftProtect = false;  // ikt DownshiftProtect: refuse a downshift that would over-rev
    bool stall = false;             // ikt EngStallS: the engine stalls when the clutch drags it below idle
    bool creep = false;             // ikt ClutchCreep: idle throttle in gear below the idle-speed
    bool engineBrake = false;       // ikt EngBrake: extra engine braking above 75% rpm off-throttle
    float engineBrakePower = 0.0f;  // ikt EngBrakePower (0); here as brake input (GTA VI: per-wheel drive power not used yet)
    float engineBrakeThreshold = 0.75f;  // ikt EngBrakeThreshold
    float stallingRpm = 0.09f;      // ikt StallingRPM: stalls below this fraction of the gear's top speed
    float stallingRate = 3.75f;     // ikt StallingRate: build-up per second (also its decay)
    float stallingSlip = 0.40f;     // ikt StallingSlip: clutch engagement below which a stall does not build
    float clutchThreshold = 0.15f;  // ikt ClutchCatchpoint / ClutchThreshold: pedal past 1 - this = pressed
    bool clutchPedal = false;       // the app's third pedal is a clutch (ikt), not the handbrake
    bool autoClutch = true;         // MozaVI: no clutch pedal -> the clutch opens itself in 1st, R and braking
    // [gearbox] FullClutchDisconnect: ikt writes a negative clutch at full press, which cuts all drive; in GTA VI
    // clutch 0 alone still drove the car, so the drive is cut as in N (effective ratio 0). 1 (default, ikt): whenever
    // the total clutch is fully in (>= 99%), the driver's or the shift's own (the 10..90% hold of every downshift, so
    // the blip revs a free engine). 2: the driver's clutch only. 0: off (if a jolt appears). A behaviour change (1.29).
    int fullClutchDisconnect = 1;
    // [gearbox] NeutralOnEnableInR: turning MT on while the game is in R also gives N (MozaVI so far). 0: ikt, where
    // only DefaultNeutral decides (its readSettings on the toggle).
    bool neutralOnEnableInR = true;
    float creepIdleThrottle = 0.1f; // ikt CreepIdleThrottle
    float creepIdleRpm = 0.1f;      // ikt CreepIdleRPM: creep below this fraction of the gear's top speed
    float creepAdz = 0.25f;         // ikt's throttle anti-deadzone for the injected creep (0.25 + 0.75 x creep)
    bool upshiftCut = true;         // ikt UpshiftCut
    bool downshiftBlip = true;      // ikt DownshiftBlip
    float clutchRateMult = 1.0f;    // ikt ClutchRateMult: shift time = 0.9 / (clutch rate x this)
    bool autoGear1 = false;         // ikt AutoGear1: back to 1st when stopped
    // [auto] ikt's automatic (functionAShift) tunables
    float upshiftLoad = 0.12f, downshiftLoad = 0.50f, nextGearMinRpm = 0.33f, currGearMinRpm = 0.27f;
    float ecoRate = 0.05f, upshiftTimeoutMult = 1.0f, downshiftTimeoutMult = 1.0f;
    // [auto] UsingATCU: ikt's second automatic (AtcuLogic, by Nyconing) instead of the load logic above: shift points
    // from the gear spacing, one gear down at a time as speed falls. 0 (default, ikt): the load logic.
    bool usingAtcu = false;
    // [auto] AtcuRpmCap: ATCU's shift point is capped at this fraction of the limiter (ikt: up to 1.0). Nobody has
    // seen a GTA VI engine reach the very top in gear, so an uncapped wide-ratio shift point could leave ATCU on the
    // limiter; 0.97 by default (plan 2.16). At the limiter (rpm >= 0.99) the rpm half of the index counts as reached.
    float atcuRpmCap = 0.97f;
    // [auto] BrakeClearsHang (MozaVI, for ikt's load logic): the brake pedal fades the remembered throttle at
    // BrakeHangRate per second x pedal, and the automatic does not upshift while braking. Then braking downshifts one
    // gear at a time on the speed rule instead of ikt's kickdown 5 -> 3 -> 1. 0 (default): ikt (braking does nothing).
    bool brakeClearsHang = false;
    float brakeHangRate = 2.0f;
    // [auto] CoastDownshiftRPM (MozaVI, for ikt's load logic): off the throttle, below this rpm (0.2 idle .. 1.0
    // limiter) shift down one gear; no coasting upshift into a gear that would sit under it + 0.1. 0 (default): off,
    // as ikt (coasting holds the gear down to 27% of its top speed). Values up to 0.2 (idle) never act; the menu steps
    // from 0 straight to 0.25.
    float coastDownshiftRpm = 0.0f;
    // [auto] DownshiftHoldMult (MozaVI, for ikt's load logic): after an automatic downshift, no upshift for this many
    // shift times (ikt's quick re-upshift, 0.26 s after a downshift, plan 2.25). 0 (default): off, as ikt.
    float downshiftHoldMult = 0.0f;
    // [auto] KickdownMargin: ikt's kickdown picks the lowest gear whose rpm stays at or below this (ikt 0.9, default).
    // Lower skips fewer gears.
    float kickdownMargin = 0.9f;
    // [auto] NeutralToDrive: N -> D while rolling goes to the lowest gear under 90% rpm (0 "smart", MozaVI so far,
    // default) or always to 1st (1 "first", ikt; it then upshifts one gear at a time).
    int neutralToDrive = 0;
    // [auto] SkidLockExclude: the automatic's skid test as ikt's isSkidding: the mean speed of the wheels that are not
    // locked (nor slower than half the fastest) against the body, or a driven wheel's slip against its own contact
    // velocity. 1 (default, ikt; a deliberate change, plan 2.10 / batch 1 item 5): braking lock-ups no longer count as
    // a skid, so they stop blocking upshifts. 0: MozaVI's older test, the driven wheels against the body.
    bool skidLockExclude = true;
    bool limiterBounce = true;      // ikt's bouncing limiter in neutral / clutch open
    // [engine] LimiterBounceHandbrake (plan 3.13: [engine], with the later engine keys): ikt's bounce also runs while
    // the handbrake is on (handleRPM tests it beside N and the clutch). 0 (default): only N and the clutch fully open,
    // as MozaVI so far.
    bool limiterBounceHandbrake = false;
    bool iktAuto = false;           // automatic = ikt's own shift logic (true) or the game's gearbox (false)
    int startMode = 1;              // at load: 1 manual (ikt: MT on, sequential), 2 automatic, 0 the game's gearbox
    bool electricStock = true;  // [gearbox] ElectricStock: electric cars keep the game's single-speed drive (ikt)
    bool mtEnable = true;           // ikt's MT on/off ([gearbox] Enable, saved when toggled); off: the game drives
    bool bothPaddlesMode = true;    // MozaVI extra: both paddles switch manual / automatic (as the shift-mode button)
    bool defaultNeutral = true;     // ikt DefaultNeutral: a new car starts in N (else in 1st)
    bool throttleStart = false;     // ikt ThrottleStart: in N, full throttle starts the engine (always on while no
                                    // engine button is set, so a stalled car can be started)
    // [buttons]: wheel buttons for ikt's functions, by MOZA diagram number (0 none). Set from the menu (press to learn).
    int btnToggle = 0, btnShiftMode = 0, btnEngine = 0, btnMenu = 0;
    int btnUp = 0, btnDown = 0, btnLeft = 0, btnRight = 0, btnSelect = 0, btnBack = 0;
    int btnCruise = 0, btnCruiseUp = 0, btnCruiseDown = 0;
    int btnHandbrake = 0;  // held: the handbrake (beside the third pedal; the only one with ClutchPedal=1)
    // [buttons] ParkingBrakeSpeed (MozaVI's own, km/h): a tap of the Handbrake button below this speed sets the
    // parking brake, which stays on until the next tap (or a new car). Above it the button is the held handbrake as
    // before. 0 (default): off.
    float parkingBrakeKmh = 0.0f;
    // [assists] ikt's driving assists, off by default (ikt) except ESP and AWD (below). ABS and TCS act per wheel in the brake-pass hook.
    bool abs = false, absFilter = true;   // ikt ABS: release a locked wheel's brake; Filter: not on cars with the game's ABS
    bool tcs = false;                     // ikt TCS
    int tcsMode = 1;                      // 0 brake the spinning wheel, 1 cut its drive (ikt default)
    float tcsSlipMin = 1.20f, tcsSlipMax = 1.40f, tcsBrakeMult = 1.0f;
    // [assists] TCSLowSpeed (MozaVI, 2026-12-18; the user: TCS made grass hills from a standstill too hard): TCS reads
    // the slip against at least this road speed (m/s), so near a stop it allows a set wheelspin speed (TCSSlipMin - 1
    // of it: 1 m/s at 5) instead of a ratio of the game's 0.3 m/s floor (0.06 m/s), as real systems do. 0: ikt's.
    float tcsLowSpeed = 5.0f;
    // [assists] ABSNearLock: ABS also takes a wheel turning at under 5% of the road speed (slip below -0.95) as locked,
    // not only one that has stopped (ikt getWheelsLockedUp: rotation exactly 0). 1 (default): MozaVI so far, as GTA
    // VI's sliding wheel seldom reads exactly 0; 0: ikt's test only (ABS may act later).
    bool absNearLock = true;
    // [assists] TCSBrakeAllWheels: TCS brake mode as ikt GetTCSBrakes: once a driven wheel spins past TCSSlipMin,
    // every loaded wheel turning that much faster than the road is braked, not only the driven ones. 0 (default):
    // driven wheels only, as MozaVI so far.
    bool tcsBrakeAllWheels = false;
    // [assists] ESP (port plan batch 2 item 6, plan 4.6 / 4.7): ikt's stability control (ESC on screen), on a
    // four-wheeled car, by extra brake on single wheels in the brake-pass hook (as ABS and TCS). Oversteer: the body
    // moving more than ESPOverMin degrees off its heading above 10 m/s brakes the outer front wheel; past ESPOverMax
    // the outer rear as well. Understeer: the steered wheels sliding ESPUnderMin degrees past the tyre's best slip
    // angle above 5 m/s brakes the inner rear. The ...Comp values are the extra brake (1 = the wheel's full brake),
    // from ...MinComp at the start angle to ...MaxComp at the max angle; past it ikt carries on rising (so here), and
    // the extra rear brake stops at ESPOverMaxComp. ESPLateralOpt: the tyre's best slip angle in degrees; ikt reads
    // the handling's fTractionCurveLateral, which is not found in GTA VI (22.5: GTA V's usual value). Defaults ikt's.
    // [assists] LSD (item 7, plan 4.8 / 4.28): ikt's viscous limited-slip differential on a four-wheeled car: while
    // the throttle is on, a driven axle's faster wheel gives drive to the slower one, by (their speed difference /
    // their sum) / 2 x the axle's drive share x LSDViscosity x throttle x clutch x LSDScale (1 = the wheel's full
    // brake, as TCS's). ikt gives the slower wheel a negative brake, which GTA VI does not take; here the drive moves
    // between the two (the total stays, so it cannot speed the car up). Not while the handbrake, a burnout, ABS, TCS
    // or ESC acts (ikt). ESP on by default (MozaVI; ikt's is off, and with the game's tyre grip angle it acts at
    // the real limit), LSD off. ToggleESP / ToggleLSD / CycleAssists below switch them.
    bool esp = true, lsd = false;
    float espOverMin = 5.0f, espOverMax = 15.0f, espOverMinComp = 0.0f, espOverMaxComp = 1.0f;
    float espUnderMin = 5.0f, espUnderMax = 10.0f, espUnderMinComp = 0.0f, espUnderMaxComp = 1.0f;
    float espLatOpt = 22.5f;
    // [assists] ESPLateralGame (2026-12-16): ESC and AWD take each front tyre's own peak slip angle from the game's tyre
    // model (ikt reads the handling's fTractionCurveLateral); ESPLateralOpt only when it cannot be read. 0: always the ini.
    bool espLatGame = true;
    float lsdViscosity = 10.0f, lsdScale = 1.0f;
    // [assists] LaunchControl (item 8, plan 4.13 / 4.14): ikt's launch control, in MozaVI's manual or ikt's automatic,
    // in 1st with the engine running. Stop and hold the brake (staged), add throttle: the drive is cut (ikt's clutch
    // disconnect) and the throttle shut above LaunchControlRPM (0.2 idle .. 1.0 limiter; ikt's default is 0.625, the
    // plan's 0.65). Let the brake go: the clutch bites; past 2.5 m/s the throttle is cut while the driven wheels turn
    // LaunchControlSlipMin..SlipMax times faster than the road (ikt 1.0..2.0, before TCS), until both pedals are up
    // or 1st is left. LaunchControlIktSum: ikt's slip there is the sum of the slipping wheels' ratios unless one is
    // past TCSSlipMin (its average is only taken then), so it cuts more; 0 (default): the average always.
    // 0 (default): off.
    bool launchControl = false, lcIktSum = false;
    float lcRpm = 0.65f, lcSlipMin = 1.0f, lcSlipMax = 2.0f;
    // [assists] AWD (port plan batch 3 item 2, plan 4.21-4.23 / 7.30): ikt's adaptive AWD, on a four-wheeled car whose
    // four wheels are all driven. ikt rewrites the handling's front / rear drive bias; GTA VI's drive bias field is
    // not known, so the brake-pass hook moves drive torque (rec+0x2c) between the axles each physics step instead,
    // keeping the total. Biases are the front's share, 0..1. The base split: the game's own (measured from the drive
    // it gives each axle this step), or AWDCustomBaseBias with AWDUseCustomBaseBias=1 (ikt's custom split). Moved
    // towards AWDBiasAtMaxTransfer (ikt 0.5) by the largest of: AWDUseTraction (the strong axle's faster wheel
    // turning AWDTractionLossMin..Max times the other axle's mean speed, x throttle), AWDUseOversteer (the body
    // AWDOversteerMin..Max degrees off its heading, x throttle) and AWDUseUndersteer (the steered wheels sliding
    // AWDUndersteerMin..Max degrees past their grip, once ESC's understeer test passes, x throttle). ikt's
    // AWDCustomMin / Max are for its manual AWD mode, which ikt has switched off: not read. Defaults ikt's (its custom
    // bias default is 0.01). On by default with its traction, oversteer and understeer triggers (MozaVI; ikt's are
    // off). Only cars with all four wheels driven are touched; the custom split stays off. (A wheel locking under full
    // throttle on 2026-12-16 was a wrecked car, not AWD: it did the same with AWD off.)
    bool awd = true, awdUseCustomBias = false, awdTraction = true, awdOversteer = true, awdUndersteer = true;
    float awdCustomBias = 0.01f, awdBiasAtMax = 0.5f, awdTlMin = 1.05f, awdTlMax = 1.50f;
    float awdOsMin = 5.0f, awdOsMax = 15.0f, awdUsMin = 5.0f, awdUsMax = 15.0f;
    // [debug] AWDInfo (plan 7.30): ikt's AWD debug text on screen (its DisplayInfo lines: the transfer, the live front
    // share and what caused it). 0 (default): none; the AWD settings page shows the same while it is open.
    bool awdInfo = false;
    // [buttons] ToggleABS, ToggleTCS, ToggleESP, ToggleLSD, CycleAssists: wheel buttons that switch the assists from
    // the driver's seat (ikt's ToggleABS / ToggleTCS / ToggleESC / CycleAssists; ikt has no LSD button). Each switch is
    // saved to MozaVI.ini. Cycle as ikt: ABS+TCS+ESC -> ABS+TCS -> ABS -> none -> all. 0: none (default).
    int btnToggleAbs = 0, btnToggleTcs = 0, btnToggleEsp = 0, btnToggleLsd = 0, btnCycleAssists = 0;
    bool cruise = false;                  // ikt CruiseControl (buttons: on/off, +, -)
    // [cruise] MaxAccel: the most acceleration or slowing cruise asks for, m/s2 (ikt CruiseControlMaxAcceleration 4,
    // its menu 0.5..40). The older [assists] CruiseMaxAccel is still read; [cruise] MaxAccel wins when both are set.
    float cruiseMaxAccel = 4.0f;
    // [cruise] CruiseIkt: ikt's start: the cruise throttle starts from 0 (ikt SetActive) and there are no MozaVI speed
    // gates (on from any speed, not cancelled under 1 m/s). 0 (default): MozaVI so far: the cruise throttle starts
    // from your pedal, so lifting it does not dip the speed; on only above 5 m/s, off again under 1 m/s.
    bool cruiseIkt = false;
    // [cruise] CruiseSpeed: ikt's stored set speed, m/s (ikt CruiseControlSpeed 36 = 130 km/h); used with
    // CruiseFromCurrent=0, where Cruise + / - change it (on or off) and it is saved. CruiseFromCurrent: 1 (default,
    // MozaVI so far): the on button sets the current speed; 0: the stored speed, as ikt.
    float cruiseSpeed = 36.0f;
    bool cruiseFromCurrent = true;
    // [cruise] CruiseResume: the on button resumes the last set speed of this drive (after the brake or the throttle
    // turned cruise off), as a real car's resume. 0 (default): not, as before and as ikt.
    bool cruiseResume = false;
    // [cruise] Adaptive (item 9, plan 4.18): ikt's adaptive cruise: nine rays from the front bumper find a vehicle
    // or person ahead; from MaxFollowDistance (m) cruise slows toward its speed, holding about MinDistanceSpeedMult
    // seconds behind it (at least MinFollowDistance m past the bumper) and starting MaxDistanceSpeedMult seconds out;
    // it brakes once the gap is under MinDeltaBrakeMult x the closing speed (m/s) past MinFollowDistance, fully at
    // MaxDeltaBrakeMult x. The gap is from the car's centre (ikt). Defaults ikt's. 0 (default): off.
    // CruiseAdaptiveFixRay: ikt bends its rays with the turn but forgets to point them forward (each ray only reaches
    // sideways from the bumper, so it sees little more than what touches the bumper); 1 (default) points them ahead
    // by half of (the car's speed + 120 m), as ikt meant; 0: ikt's rays as written.
    bool cruiseAdaptive = false, cruiseFixRay = true;
    float ccMinFollow = 5.0f, ccMaxFollow = 100.0f, ccMinDistMult = 1.0f, ccMaxDistMult = 2.0f;
    float ccMinDeltaBrake = 2.4f, ccMaxDeltaBrake = 1.2f;
    bool speedLimiter = false;            // ikt SpeedLimiter
    float speedLimit = 33.3f;             // m/s (120 km/h)
    // [hud] Always: the HUD shows in any vehicle you drive (MozaVI so far, default). 0: only in vehicles with wheels,
    // as ikt (its HUD needs the road domain; helicopters, planes and boats get none). Not ikt's AlwaysHUD, which is
    // about MT off: MozaVI's HUD shows with MT off either way (mode in blue).
    bool hudAlways = true;
    // [gearbox] ClutchShiftS: ikt ClutchShiftingS: in MozaVI's manual a paddle press only shifts with the clutch
    // pressed (the pedal with ClutchPedal=1, or the Clutch wheel button). 0 (default, ikt): the paddles always shift.
    bool clutchShiftS = false;
    // [buttons] Clutch: a wheel button held is a fully pressed clutch (ikt's clutch button), with or without a clutch
    // pedal; it feeds driverClutchRaw(). 0: none (default).
    int btnClutch = 0;
    // [buttons] Horn, Lights, LookBack, LookLeft, LookRight, Camera, RadioNext, RadioPrev: ikt's car buttons
    // (WheelInput CheckButtons), as the game's own controls: the horn and the look buttons while held, the others on
    // each press. Left and right look together look back (ikt). 0: none (default).
    int btnHorn = 0, btnLights = 0, btnLookBack = 0, btnLookLeft = 0, btnLookRight = 0, btnCamera = 0;
    int btnHighBeam = 0;  // [buttons] HighBeam: toggles full beam (the car's headlight state, set directly)
    int btnWipers = 0, btnWiperSpeed = 0;  // [buttons] Wipers (on / off), WiperSpeed (intermittent, slow, fast)
    bool wipersAuto = true;  // [buttons] WipersAuto: the game runs the wipers by the rain; off: by hand (the buttons)
    int btnRadioNext = 0, btnRadioPrev = 0;
    // [buttons] Phone / PhoneDown / PhoneLeft / PhoneRight / PhoneSelect / PhoneBack (MozaVI's own; ikt has none): Phone
    // takes the phone out (INPUT_PHONE, the controller's d-pad up) and, while it is out, moves up in it; the others act
    // only while the phone is out (IS_PED_RUNNING_MOBILE_PHONE_TASK), as the game's frontend d-pad, accept and cancel.
    // There they win over the same button's other function (the horn or look back on A / B).
    int btnPhone = 0, btnPhoneDown = 0, btnPhoneLeft = 0, btnPhoneRight = 0, btnPhoneSelect = 0, btnPhoneBack = 0;
    // [buttons] PadA / PadB / PadX / PadY (MozaVI, 2026-12-17): a held wheel button is held as that Xbox button too,
    // always (the game's own pad actions: fight back while being pulled out, enter / exit ...), beside the button's
    // MozaVI function. Through the same XInput hook as the phone. 0: none (default).
    int btnPadA = 0, btnPadB = 0, btnPadX = 0, btnPadY = 0, btnPadLB = 0, btnPadRB = 0;  // and PadLB / PadRB
    // [buttons] PadSticks (2026-12-18): held as both thumbsticks clicked (L3 + R3), the game's slow motion.
    int btnPadSticks = 0;
    // [buttons] DriveByAim / DriveByFire (MozaVI, 2026-12-17): in the automatic (ikt's or the game's), these wheel
    // buttons (the paddles, 13 / 14) are held as the controller's LB (aim) and RB (fire) instead of shifting, and
    // both together are not the mode switch. In MozaVI's manual they shift as before. 0: off (default).
    int btnDriveByAim = 0, btnDriveByFire = 0;
    // [buttons] DpadStick (2026-12-17): in a car, the phone's d-pad buttons (Phone / PhoneDown / PhoneLeft /
    // PhoneRight) push the controller's right stick this far (0..1): look around, and slow fine aim while aiming. Not
    // while the phone is out (they drive it) or MozaVI's menu is open. 0: off (default).
    float dpadStick = 0.0f;
    // [buttons] DpadStickStart / DpadStickRampMs (2026-12-17): a d-pad direction starts at DpadStickStart x DpadStick
    // (a tap nudges the view) and reaches DpadStick after being held DpadStickRampMs. Start 1 or ramp 0: no ramp.
    float dpadStickStart = 0.3f, dpadStickRampMs = 400.0f;
    // [buttons] PhoneOpen (2026-12-17): the wheel button that takes the phone out (held as the controller's d-pad up),
    // while MozaVI's menu is closed; Phone then is only "up" inside the phone. 0: the Phone button does both (default).
    int btnPhoneOpen = 0;
    // [buttons] IndicatorSelfCancel: MozaVI keeps the indicator state itself (the app's indicator buttons still
    // toggle it, the same way) and turns a side off after a turn, as ikt: once the wheel has been past 20% of its
    // range and comes back under 10%. 0 (default): the app's state as it is, no self-cancel.
    bool indicatorSelfCancel = false;
    // [input] StopPadShake: ikt stops the controller's rumble while the wheel is the input (STOP_CONTROL_SHAKE every
    // tick). Here while the app is live. 0 (default): the game's rumble as it is.
    bool stopPadShake = false;
    // [engine] PushStartReverse: a push start also works rolling backwards in R (MozaVI so far, default 1; ikt's push
    // start never checks the gear). 0: forward gears only.
    bool pushStartReverse = true;
    // [engine] PushStartNeedsStall: only an engine that stalled push-starts, not one turned off with the engine button
    // (its key is off). 0 (default): both, as MozaVI so far (ikt assumes the ignition is on).
    bool pushStartNeedsStall = false;
    // [engine] EngineDamage: ikt EngDamage, the master switch for the two below (needs GTA VI's engine-health natives).
    // RPMDamage: engine health lost per second on the limiter at full throttle in any gear but top (ikt 0.1 a frame,
    // ~6 a second on GTA V's 0..1000 scale; 0 = off, default). MisshiftDamage: lost per money-shift downshift (the
    // lower gear over the limiter; ikt's miss-shift / engine-lock damage, 5 there; 20 here as the plan). 0 (default):
    // no damage, as ikt.
    bool engineDamage = false;
    float rpmDamage = 0.0f, misshiftDamage = 20.0f;
    // [engine] InGearLimiter: ikt functionLimiter: at the limiter above the gear's top speed the throttle is cut so the
    // car cannot pull past it; engine speed over the limiter is held at it. FinalGearRPMLimit (ikt, 1): also in top
    // gear. 0 (default): the game's own limiter only, as MozaVI so far (ikt's effective default is on).
    bool inGearLimiter = false, finalGearRpmLimit = true;
    // [misc] HillGravity: ikt's hill gravity: stopped (under 2 m/s) on a slope in N or with the clutch in, the car is
    // pushed down the slope by a force from its pitch. 0 (default, ikt).
    bool hillGravity = false;
    // [camera] AutoFirstPerson (MozaVI's own): first person at the wheel of a car, bike or boat. MozaVI holds the game's
    // view mode itself, as VODKA's first_person option does (no F7, works with the window in the background); the
    // title's own view comes back on getting out. The Camera button switches this ride between first and third person.
    // Keep VODKA's own first_person option off.
    // [camera] CameraMode, cycled by the Camera button and saved: 0 the game's own view everywhere (third person),
    // 1 first person everywhere (on foot and in every vehicle), 2 first person at the wheel of a car, bike or boat and
    // third person while reversing (AutoLookBack's look back), 3 as 2 but first person while reversing too. An old ini's
    // AutoFirstPerson=1 reads as 2.
    int cameraMode = 0;
    // [camera] ReverseLook: in first person, reversing (R, or still rolling back after it) holds the look stick so
    // the driver looks over a shoulder: 1 the right (default; a left-hand-drive car), 2 the left, 0 off. The d-pad's
    // left / right still turns the view while it is held.
    int reverseLook = 1;
    // [misc] AutoLookBack: ikt: the camera looks back while the car is in R. 0 (default, ikt).
    bool autoLookBack = false;
    // [ffb] StallJolt: on a stall the app shakes the wheel briefly (ikt plays a collision effect on a stall); MozaVI
    // sends "stallJolt" and a stall counter "stallSeq" in its telemetry for the app. 0 (default): no jolt.
    bool stallJolt = false;
    // [pedals] HandbrakeAnalog: the third pedal (or button) goes to the game's handbrake as it is, from 1% (ikt's
    // analog handbrake); 0 (default): on / off at 55%, as MozaVI so far.
    bool handbrakeAnalog = false;
    // [pedals] HandbrakeStrength / HandbrakeGameAt (MozaVI, 2026-12-18; the user: the game's handbrake control is all or
    // nothing): with HandbrakeAnalog and the brake-pass hook in, the pull is brake torque on the handbrake wheels
    // (Strength x the torque that locks the wheel at a full pull), and the game's own handbrake comes on too only past
    // GameAt (its slide and lock at the top of the pull).
    float handbrakeStrength = 1.2f, handbrakeGameAt = 0.95f;
    // [pedals] Mode: the throttle / brake shape. 0 "bridge" (default): Bridge.cs's smoothing and curves. 1 "ikt": ikt's
    // pow(pedal, Gamma), then its anti-deadzone ADZ + (1 - ADZ) x that above 1% (ThrottleGamma / BrakeGamma 1.0,
    // ThrottleADZ / BrakeADZ 0.25, ikt's defaults).
    int pedalMode = 0;
    float throttleGamma = 1.0f, throttleAdz = 0.25f, brakeGamma = 1.0f, brakeAdz = 0.25f;
    // [pedals] IktPedalLogic: ikt's pedal rules by direction in MozaVI's gearbox (HandlePedalsGround): rolling back in a
    // forward gear (clutch up, not N, off the throttle) the brake pedal goes to the accelerator control; rolling
    // forward in R the throttle does nothing and the brake works as a brake (above 2 m/s, with the handbrake). Not yet
    // checked in game. 0 (default): MozaVI's simple swap in R.
    bool iktPedalLogic = false;
    // [pedals] ReverseSwap: in R, the throttle goes to the game's brake control and the brake to its accelerator (ikt;
    // GTA VI too: in R its brake control drives backwards, its accelerator barely moves the car - drive log 2026-12-15,
    // brake control -25 km/h, accelerator -1 km/h). 1 (default): the swap. 0: no swap (an earlier reading that pointed
    // the other way came from a session with three copies of MozaVI loaded).
    bool reverseSwap = true;
    // [hud] SpeedoUseDrivetrain: the HUD's speed, as ikt's key. 0 (default): the body's speed (GET_ENTITY_SPEED), which
    // is what MozaVI's HUD has always shown (the plan took it for the drivetrain's; it is not) and ikt's
    // UseDrivetrain=0. 1: ikt's default on a car without a dash speedo: the mean speed of the driven wheels (spin x
    // radius), so it reads high in a burnout and 0 with the wheels locked (GTA VI has no dash-speed field known).
    bool speedoDrivetrain = false;
    // [hud] DsProtStyle: how a refused downshift (DownshiftProtect) shows. 0 "text" (default, MozaVI so far): "TOO FAST"
    // on the HUD. 1 "flash": ikt's "DOWNSHIFT PROTECTION" in amber (245,166,21) at the screen's centre (ikt DsProt X 0.5,
    // Y 0.3, Size 0.05), drawn by ViceHook for as long as the refusal shows. 2 "off": nothing.
    int dsProtStyle = 0;
    // [hud] NotifyLevel: ikt's notification filter. 0 debug and up, 1 info and up (default, ikt), 2 errors only, 3 none.
    // As ikt, notices of a level below this are not shown. Every MozaVI notice (mode, MT on/off, assists, cruise,
    // timers) is info level, as ikt sends these; MozaVI has no error notices yet, so 2 shows nothing, the same as 3.
    int notifyLevel = 1;
    // [timers] Enable: ikt's speed timers (Debug.Metrics.EnableTimers): a notice with the time from one speed to another
    // (from standing: 0 - 100 km/h). Timer0Unit (kph | mph | m/s), Timer0LimA, Timer0LimB, Timer0Tolerance, then Timer1...
    // up to Timer7 (ikt reads them until one has no unit). No timers set: ikt's two, 0 - 100 km/h and 0 - 60 mph,
    // tolerance 0.1. 0 (default, ikt): off.
    bool timers = false;
    // [debug] GForce: ikt's G meter (Debug.Metrics.GForce): lateral / longitudinal / vertical g as text and a dot with a
    // 15-point trail in a square box (ikt GForcePosX 0.075, GForcePosY 0.125, GForceSize 0.2). GearingInfo: ikt
    // DisplayGearingInfo, the car's gear ratios and each gear's top speed. WheelInfo: ikt DisplayWheelInfo (as text,
    // not over each wheel): per wheel driven / steered, speed, slip, load, compression, ground. All 0 (default, ikt).
    bool gforce = false, gearingInfo = false, wheelInfo = false;
    float gforceX = 0.075f, gforceY = 0.125f, gforceSize = 0.2f;
    // [debug] NpcInfo (plan 7.25; ikt's NPC info, Debug.DisplayNPCInfo): above the nearest other vehicles (up to 8),
    // their model, speed, gear and rpm (gear and rpm only while the physics steps them). NpcInfoRange: how far, m
    // (ikt: 50). 0 (default, ikt): off.
    bool npcInfo = false;
    float npcInfoRange = 50.0f;
    // [debug] SurfaceLabels (2026-12-16): the ground's material written on the ground around the player, in or out of
    // a car: known ones by MozaVI's surface name, unknown ones in red by their ID (and logged once), to tell what an
    // unknown material is by looking at it. Off by default.
    bool surfaceLabels = false;
    // [gearbox] IgnoreShiftsUI: paddle shifts do nothing while the phone is out (IS_PED_RUNNING_MOBILE_PHONE_TASK) or
    // MozaVI's menu is open. MozaVI's extension of ikt's Controller.IgnoreShiftsUI: ikt drops only controller (XInput /
    // native pad) shift taps there; its wheel and keyboard shift buttons still shift. 0 (default): the paddles shift,
    // as MozaVI so far (the menu already takes the paddles only when they are its learn target).
    bool ignoreShiftsUi = false;
    // [misc] PlayerCheck: ikt's PlayerAvailable: while the player is dead, being arrested, or not playing (a switch or
    // a scripted scene; this build has no cutscene native), MozaVI's manual and controls pause and the HUD hides. The
    // gear stays as it is (ikt does not release it either). 0 (default): no check, as MozaVI so far.
    bool playerCheck = false;
    // [steering] IktDomains: ikt's vehicle domains, from the model's type (model info +0x1dc): aircraft (planes,
    // helicopters, blimps) and trains get no MozaVI controls, steering, gearbox or HUD (the game's own input); boats get
    // the wheel and pedals but no gearbox or HUD. 0 (default): every vehicle as a car, as MozaVI so far.
    bool iktDomains = false;
    // [steering] WheelOnBikes (MozaVI's own, 2026-12-16): 0 (default): two-wheelers (motorbikes, scooters, bicycles) are
    // left to the game as aircraft are with IktDomains: no MozaVI controls, steering, gearbox, HUD or force feedback, the
    // third person camera, and the controller or keyboard rides them with the game's own controls (user: "bikes should
    // not be on racing wheel ... should be in 3rd person normal controls"). 1: the wheel rides them as before.
    bool wheelOnBikes = false;
    // [hardware] FromApp (MozaVI's own, 2026-12-17): the GTAMOZA app's Hardware card says which parts are fitted (a
    // clutch pedal, an H-shifter, a handbrake; seen in use or set by hand) and MozaVI follows it each time the app's
    // answer changes: clutch -> ClutchPedal on, AutoClutch and HPatternClutch off (none: the other way round);
    // H-shifter -> HPattern on (none: off, and UseShifterForAuto off until a shifter is back); handbrake -> the app's
    // handbrake value pulls the handbrake. 0: the ini's values only. Older apps send nothing: the ini decides.
    bool hwFromApp = true;
    // [gearbox] SimpleBike: ikt GameAssists.SimpleBike: on a two-wheeler no stalling, no clutch creep, and the driver's
    // clutch is ignored (the shifts still use their own). 0 (default, ikt).
    bool simpleBike = false;
    // [misc] HidePlayerInFPV: ikt Misc.HidePlayerInFPV: the player is hidden in the in-car first person camera, and
    // shown again on leaving it (or the car, or the option). 0 (default, ikt).
    bool hidePlayerInFpv = false;
    // [steering] AntiDeadzone: ikt Wheel.Steering.AntiDeadZone: the steering sent to the game's control (MOVE_LR) is
    // sign x ADZ + (1 - ADZ) x input, so a small wheel angle is not lost in the game's dead zone. The wheel angle
    // MozaVI sets directly is not changed. 0 (default): as MozaVI so far (ikt's default is 0.25).
    float steerAdz = 0.0f;
    // [gearbox] IktSpeedEstimate: ikt's speed estimates (VehicleData NonLockSpeed / EstimatedSpeed): the mean speed of
    // the wheels that are not locked, and under hard braking the speed carried on from the body's deceleration. 1: the
    // downshift protection and the in-gear limiter ([engine] InGearLimiter) use the estimated speed. 0 (default):
    // MozaVI so far (the faster of the driven wheels and the body for the protection, the body for the limiter). The
    // skid test does not read it: [auto] SkidLockExclude=1 already makes ikt's non-locked mean itself (ikt's isSkidding
    // reads NonLockSpeed, not the estimate). The HUD speed does not either (ikt's speedo uses the dash value); the
    // estimates are shown on [debug] WheelInfo.
    bool iktSpeedEstimate = false;
    // [steering] EngineOffSteer (ikt, plan 5.6): ikt writes the steering angle itself while the engine is off, as GTA V
    // stops steering then. MozaVI's steering goes through the game's own steer call (the hook), so if the game stops
    // making that call (engine off, or anything else), the wheels would stay put. 1: when the hook has not seen the
    // player's steered wheels for 150 ms with the engine off, MozaVI writes their angle directly (wheel +0x12bc =
    // angle x the wheel's factor +0x1300, as the steer call does). 0 (default): as MozaVI so far. Not yet seen in game.
    bool engineOffSteer = false;
    // ---- port plan batch 2 items 1, 2, 14, 15 ----
    // [gearbox] HPattern (ikt ShiftMode H, plan 1.16 / 6.12): MozaVI's manual mode is an H-pattern: a wheel button per
    // gear ([buttons] HGear1..HGear10, HReverse) selects that gear; the paddles do not shift (ikt runs no sequential
    // shifting in H). Both paddles / the shift-mode button still switch manual <-> automatic. 0 (default): sequential.
    bool hPattern = false;
    // [gearbox] HPatternLatch: 0 (default, ikt, for a real H shifter that holds its slot): letting a slot go is N.
    // 1 (MozaVI, for push buttons such as the R5's, which spring back): the gear stays after the button is let go, and
    // pressing the engaged gear's button again goes to N.
    bool hPatternLatch = false;
    // [gearbox] ClutchShiftH (ikt 1) and RPMTolerance (ikt 0.2): an H shift only goes in with the clutch pressed or the
    // engine speed within RPMTolerance of what the gear needs at this road speed (ikt functionHShiftTo); otherwise the
    // box stays in N (a miss-shift; with [engine] EngineDamage it costs MisshiftDamage). With AutoClutch and no clutch
    // pedal the clutch counts as pressed (the plan: else every shift from rest would miss). 0: every shift goes in.
    bool clutchShiftH = true;
    float rpmTolerance = 0.2f;
    // [gearbox] StallH (ikt EngStallH, MT_OPTIONS EngineStalling, default on): stalling in H mode. Stall above is ikt's
    // EngStallS, for sequential.
    bool stallH = true;
    // [gearbox] HPatternClutch (MozaVI, for a driver without a clutch pedal): with AutoClutch and no clutch pedal, a
    // change between two forward gears runs MozaVI's shift clutch (as a paddle shift, cut and blip included) unless the
    // driver's clutch is in. From or to N and R, and with a clutch pedal, the change is instant as ikt's. 0: always
    // instant (ikt: you work the clutch yourself).
    bool hPatternClutch = true;
    // [gearbox] HPatternKeyboard (ikt MT_OPTIONS HPatternKeyboard): the H keys ([keys] HR, H1..H10, HN) also work while
    // the wheel is the input (ikt: keyboard input only). Needs [keys] Enable. 0 (default, ikt).
    bool hPatternKeyboard = false;
    // [buttons] HGear1..HGear10, HReverse: the H-pattern's slots, by MOZA diagram number (ikt H1..H10, HR). 0: none.
    // Slots above the car's top gear do nothing (ikt). The app forwards the wheelbase's 128 buttons (the HGP on the base included), but a separate
    // USB shifter does not reach MozaVI yet.
    int btnHGear[10] = {};
    int btnHReverse = 0;
    // [gearbox] UseShifterForAuto (ikt MT_OPTIONS UseShifterForAuto, plan 2.5): in ikt's automatic the P / R / N / D
    // buttons ([buttons] AutoPark, AutoReverse, AutoNeutral, AutoDrive) select the gear; the paddles keep working too.
    // P is N with the handbrake held; R only below 5 m/s; D from N or R goes to the gear NeutralToDrive picks (a D
    // press while already in D keeps the gear; ikt drops to 1st). 0 (default): paddles only.
    bool useShifterForAuto = false;
    // [gearbox] BrakeReverse (MozaVI, 2026-12-18): in ikt's automatic with no stick selecting the gear, the pedals pick
    // R as a controller does: stopped, let the brake up, press it again and it is R (the brake pedal then drives
    // backwards); the accelerator in R goes back to 1st. The paddles keep working.
    bool brakeReverse = true;
    // [gearbox] AutoSelectLatch: 1 (default, for push buttons): P stays on until R, N, D or a paddle moves out of N.
    // 0 (ikt, for a gated selector that holds its slot): P only while held, and with no N button set, letting P, R or D
    // go is N.
    bool autoSelectLatch = true;
    int btnAutoPark = 0, btnAutoReverse = 0, btnAutoNeutral = 0, btnAutoDrive = 0;
    // [keys] Enable (ikt's [KEYBOARD] keys, plan 6.4): keyboard keys for MozaVI's functions, read with GetAsyncKeyState
    // only while the game's window is in front and MozaVI's menu is shut: ShiftUp, ShiftDown, Clutch (held), Engine,
    // Toggle (MT on/off), ToggleH (shift mode), HR, H1..H10, HN (H-pattern), ToggleABS, ToggleESC, ToggleTCS,
    // CycleAssists, ToggleCC, CCInc, CCDec (key names as parseKey; "0" or "none" unbinds). Unset keys take ikt's
    // defaults (kKbDefs). [keys] Button{N} works without this. 0 (default): no keyboard functions.
    bool keysEnable = false;
    // [input] AutoDetect (ikt's last-used input, plan 6.1 / 5.33; ikt DisableInputDetect=0): in a vehicle, the device
    // last used for throttle or brake drives: the keyboard ([keys] Throttle / Brake, ikt W / S), a controller (its
    // triggers past half) or the wheel (a pedal past half). With the keyboard or a controller MozaVI does not steer
    // (the game's own steering) and its pedals come from that device; the gearbox and assists carry on, also with the
    // app shut. 0 (default): the wheel always, as MozaVI so far.
    bool autoDetect = false;
    // [input] WheelWakeSteer / WheelWakeButtons (MozaVI's own, not ikt: ikt only takes the wheel back on a pedal past
    // half): while the keyboard or a controller drives, turning the rim this many degrees away from where it rested, or
    // pressing any wheel button or paddle, also gives the wheel back. 0 / off = ikt's pedals only.
    float wakeSteerDeg = 20.0f;
    bool wakeButtons = true;
    // [input] OtherInputStock (MozaVI's own; ikt keeps its gearbox for every input): while a controller (without the
    // [controller] layer) or the keyboard (without [keys] Enable) drives, MozaVI steps aside as with MT off: the game
    // shifts, reverses and takes the pedals itself, and a stall ends. Back on the wheel, the manual or ikt's automatic
    // carries on in the gear the game is in. 0: MozaVI's gearbox stays on for every input (ikt).
    bool otherInputStock = true;
    // [input] WheelPriorityMs (MozaVI's own; ikt switches at once): the wheel keeps driving while it was used (a pedal,
    // a paddle or a button) in the last this many ms, so a controller picked up to aim does not take over unless its
    // left stick steers too. 0: ikt.
    float wheelPriorityMs = 3000.0f;
    // [input] PadNeedsStick (MozaVI's own): while the wheel drives, the controller takes over only when its left stick
    // steers with a trigger, never on a trigger alone (aiming / shooting from the car). 0: the triggers alone, after
    // WheelPriorityMs.
    bool padNeedsStick = true;
    // [input] PadHoldMs (MozaVI's own, 2026-12-16): while the wheel drives, the controller's left stick and triggers
    // count only once held this long without a break, so a controller lying about and bumped (user: its stick read full
    // left / right in bursts, 8 hand-overs in 20 s) leaves the car to the wheel. The in-car wheel and hands go over to
    // the game's turn on the same held stick only. Once the controller drives it acts at once. 0: at once (ikt).
    float padHoldMs = 500.0f;
    // ---- port plan batch 3 item 4: ikt's controller layer (plan 5.18, 5.24, 5.25, 6.5, 6.6) ----
    // [controller] Enable: while a controller drives (AutoDetect's detection, which this switch also turns on), ikt's
    // controller functions, read with XInput (read only, as the menu's pad keys): ShiftUp / ShiftDown on a tap (let go
    // within MaxTapTimeMs), Toggle (MT on/off), ToggleShift (shift mode), CycleAssists, ToggleCC and Engine on a hold
    // (let go after HoldTimeMs; Engine only starts the engine unless ToggleEngine), Clutch as an analog clutch (ikt's
    // left stick up), the triggers as throttle and brake (as AutoDetect), ikt's pad steering ([controller] Steering),
    // a rumble on a stall and no wheel force feedback while the pad or keyboard drives. Controls: g_padBind ([controller]
    // ShiftUp=A ..., ikt's names and defaults). The game still sees every pad press (hiding a press from it needs
    // DISABLE_CONTROL_ACTION / larp's button claim, G-096: "Cannot port yet" 10), so a bound button also does its game
    // action. 0 (default): none of this; the controller is the game's (and AutoDetect's) as before.
    bool ctrlEnable = false;
    // [controller] HoldTimeMs (ikt 250, its menu 100..5000), MaxTapTimeMs (200, 50..1000), TriggerValue (0.75: a
    // trigger or stick bound as a button counts as pressed past this), ToggleEngine (0: the Engine hold only starts
    // the engine, ikt), CustomDeadzone with DeadzoneLeftThumb / DeadzoneRightThumb (0: XInput's own 7849 / 8689).
    float ctrlHoldMs = 250.0f, ctrlTapMs = 200.0f, ctrlTriggerValue = 0.75f;
    bool ctrlToggleEngine = false, ctrlCustomDz = false;
    float ctrlDzLeft = 7849.0f, ctrlDzRight = 8689.0f;
    // [controller] Steering (ikt CUSTOM_STEERING Mode): 1 "ikt" (ikt's default, its "Enhanced"): MozaVI steers the car
    // from the left stick (ikt CustomSteering): smoothed towards the stick (SteerTime) and back to the centre
    // (CenterTime; the share left after one second), shaped by Gamma, less lock at speed (SteeringReduction: ikt's
    // 0.15 + 0.9^(speed - 7.2) above 3 m/s, mixed in by this share; none on bikes, or on the handbrake with
    // NoReductionHandbrake), and above 3 m/s the countersteer assist: the direction of travel x CountersteerMult, up
    // to CountersteerLimit degrees, added. SteeringMult scales the wheels' angle (ikt's per-car multiplier). Road
    // vehicles only (ikt); boats keep the game's. 0 "game": the game steers from the stick as before.
    int ctrlSteer = 1;
    float csMult = 1.0f, csLimit = 15.0f, csGamma = 1.0f, csSteerTime = 0.01f, csCenterTime = 0.01f;
    float csReduction = 0.9f, csSteerMult = 1.0f;
    bool csNoReductionHb = false;
    // [controller] StallRumble (ikt: SET_CONTROL_SHAKE(0, 100, 255) on a stall while the controller drives) and
    // WheelFfbOff (ikt: no wheel force feedback while another input drives; the telemetry then carries
    // "otherInput":true and the app's bridge model lets the wheel go, as its ikt model does on the FFB packet's
    // FH_OTHER_INPUT). Both 1 within the layer (ikt).
    bool ctrlStallRumble = true, ctrlWheelFfbOff = true;
    // [controller] IgnoreShiftsUI (ikt Controller.IgnoreShiftsUI, default on): the layer's ShiftUp / ShiftDown taps do
    // nothing while the phone is out (the menu always takes the pad's presses). The layer is new, so ikt's default;
    // the wheel paddles keep [gearbox] IgnoreShiftsUI (off by default), which also covers the pad when on.
    bool ctrlIgnoreShiftsUi = true;
    // ---- port plan batch 2 item 4: ikt steering (plan 5.1, 5.4) ----
    // [steering] Mode: 0 "bridge" (default): Bridge.cs's mapping as before (the app's steer smoothed and shaped, onto a
    // fixed 50 deg road-wheel lock). 1 "ikt": ikt's soft lock (WheelInput DoSteering): the rim turns SoftLock degrees
    // lock to lock for the game's full steering, i.e. steer = (rim range / SoftLock) x sign(x) |x|^Gamma, clamped to
    // +-1, where x is the rim's position over its whole range as the app sends it (no smoothing). Full steering is the
    // road-wheel lock AngleMax, times SteeringMult. The angle still goes in through the steering hook (past the game's
    // steer rate limit), as in bridge mode. Past the soft lock the wheel only stops steering: the end-stop force is the
    // app's (port plan batch 3).
    int steerMode = 0;
    // [steering] SoftLockCar / SoftLockBike / SoftLockBoat: the soft lock, degrees lock to lock (ikt SteerAngleCar 720,
    // SteerAngleBike 180, SteerAngleBoat 360; bikes 540 here since 2026-12-16: 180 on a 1000 deg rim made a scooter
    // twitchy, ~25 deg of road wheel from a 7% rim step, user). Bike: a vehicle with two wheels (ikt: bikes and quads; no quad test
    // here); boat: anything not on the road (ikt: every other class). Gamma: ikt's steering gamma (1.0, linear).
    float softLockCar = 720.0f, softLockBike = 540.0f, softLockBoat = 360.0f, steerGamma = 1.0f;
    // [steering] AngleMax: ikt mode's road-wheel lock, degrees. 0 (default): the car's own steering lock (its handling
    // wheels component, read by the handling reader), as ikt (the game's full input is the car's lock); 50 deg when it
    // cannot be read. (ikt's SteerAngleMax is the rim's range: that is WheelRange below.)
    float steerAngleMax = 0.0f;
    // [steering] SteeringMult: ikt WSteeringMult (1.0): scales the road-wheel angle (ikt multiplies the wheels' own
    // steering multipliers by it). ikt mode only, so bridge mode stays as it is.
    float steerMult = 1.0f;
    // [steering] WheelRange: the rim's rotation, degrees lock to lock (ikt SteerAngleMax, 900). 0 (default): the
    // GTAMOZA app's wheel angle ("wheelAngle" in its controls packet, the MOZA rotation setting), else 900.
    float wheelRange = 0.0f;
    // [steering] WheelFollowsRim: the in-car steering wheel turns with the rim, one to one (WheelRange lock to lock),
    // in place of the game's own small turn. Cars with a "steeringwheel" part only. The driver's hands keep the game's.
    bool wheelFollowsRim = true;
    // [steering] HandsFullTurn: the driver's hands follow the rim, reaching their animation's full lock at this many
    // degrees of rim each way (the game's: at full steering, a few degrees of road wheel). 0: the game's own.
    // [steering] SpeedSteer (2026-12-17, not in ikt): slower steering at speed, as a real car's (variable-ratio or
    // speed-sensitive racks, and a driver's own care): the road wheels get (1 - SpeedSteer) of the rim's angle from
    // SpeedSteerFull m/s, easing in from SpeedSteerFrom. 0 = off. The rim's soft lock and range are unchanged.
    float speedSteer = 0.3f, speedSteerFrom = 13.0f, speedSteerFull = 31.0f;
    float handsFullTurn = 135.0f;  // the game's own wheel turns 135 deg at full steering (measured 2026-12-15)
    // ---- port plan batch 2 items 5, 10, 11, 12, 13 ----
    // [engine] EngineBrakeMode (plan 3.8): how [gearbox] EngineBrake acts. 0 "brake" (default, MozaVI so far): as brake
    // input to the game, so every wheel brakes, at the script tick. 1 "wheel" (ikt writes it on the driven wheels): a
    // brake torque on the driven wheels only, set in the brake-pass hook every physics step, as a share of the torque
    // that would lock each wheel (load x radius) x the same engine-braking amount. ikt writes negative wheel power;
    // a brake torque acts the same on a wheel rolling forward (engine braking only runs then) and needs no drive-sign
    // convention, which is not confirmed in GTA VI. Falls back to "brake" while the brake-pass hook is not in.
    int engineBrakeMode = 0;
    // [engine] EngineLocking (ikt MT_OPTIONS EngineLocking, plan 3.10 / 1.21): in MozaVI's manual, not in top gear or N,
    // with the clutch up: far over the gear's top speed (a money shift: 1.15 x it + 3.3 m/s, every wheel at least at
    // it) or moving against the gear (R rolling forward, a forward gear rolling back, above 2 m/s, engine running), the
    // driven wheels are dragged hard (a brake torque of 1.5 x their lock torque x how far the clutch is up, in the
    // brake-pass hook) and the rpm goes to the limiter (over-speed) or idle (wrong way). With [engine] EngineDamage the
    // lock costs MisshiftDamage x the clutch once per lock (the money-shift damage on the shift itself then stops). With
    // AutoClutch and no clutch pedal the wrong-way lock skips 1st and R (that clutch opens there by itself). 0
    // (default, ikt).
    bool engineLocking = false;
    // [engine] DisableAutostart (ikt GAMEPLAY_ASSISTS): a car whose engine is off when you get in stays off (the game's
    // auto-start is disabled while entering, and MozaVI's throttle auto-start waits for the ignition: the engine
    // button, a throttle start or a push start). A running car stays running. 0 (default): as before.
    bool disableAutostart = false;
    // [engine] LeaveEngineRunning (ikt): a short tap of the exit control (under 250 ms) leaves the engine as it was (on
    // if it was running); a long press always turns it off. 0 (default): the game decides, as before.
    bool leaveEngineRunning = false;
    // [pedals] PhysicsThrottle (plan 3.15 / 4.20 / 9.9; ikt writes its throttle into the car every frame): the upshift
    // cut and the downshift blip are applied to the game's own throttle in the throttle-shaping hook at every physics
    // step, following the shift's clutch as the gearbox hook moves it, instead of the injected accelerator at the
    // script tick (~19 Hz). Cruise, the speed limiter and creep stay on the injected pedal (they work at tick rate). The
    // hook goes in only when an option needs it; if it cannot (the code differs), MozaVI keeps its usual paths. 0
    // (default): as before.
    bool physicsThrottle = false;
    bool fastPedals = true;  // [pedals] FastPedals: the brake pass follows the newest pedals between ticks
    // [pedals] BlipMode: how the downshift blip ([gearbox] DownshiftBlip) revs the engine. 0 "throttle" (default, ikt):
    // throttle while the clutch is out. 1 "match" (MozaVI): the engine speed is set to what the new gear needs at the
    // driven wheels' speed (wheel spin x ratio x final drive), never lowered, while the clutch is open after the gear
    // swap; needs the throttle hook (without it: "throttle").
    int blipMode = 0;
    // [assists] TCSCutPath: where TCS's "cut the power" mode cuts. 0 "input" (default, MozaVI so far; the plan's name,
    // although it never was the injected pedal): the drive torque of the spinning driven wheels is scaled in the
    // brake-pass hook. 1 "hook" (ikt cuts the car's throttle): the engine's throttle is scaled in the throttle hook, so
    // the revs drop too. Without the throttle hook: "input".
    int tcsCutPath = 0;
    // ---- port plan batch 2 item 16 ----
    // [telemetry] Codemasters (plan 7.13; ikt's UDPTelemetry): while you drive, a Codemasters-format packet (the
    // 70-float "extradata" layout SimHub reads as DiRT / F1) goes to 127.0.0.1:Port every script tick, beside MozaVI's
    // own JSON telemetry for the app (unchanged). Port (ikt 20777; not the app's 29755 / 29757). Only this computer
    // (ikt also allows another address). 0 (default): off, and no socket is opened for it.
    bool cmTelemetry = false;
    int cmPort = 20777;
    // ---- port plan batch 3 item 1 (plan 5.8-5.16, 5.20, 5.21, 5.29, 5.31, 7.10) ----
    // [ffb] Model: which force-feedback model the GTAMOZA app plays. 0 "bridge" (default): Bridge.cs's, from the JSON
    // telemetry, as before; nothing else is sent. 1 "ikt": MozaVI also sends the FFB packet (sendFfbPacket, layout in
    // FFB-PACKET.md) every script tick, with what ikt's FFB model reads every frame (tyre slip angles, loads, wheel and
    // ground speeds, suspension, the body's motion, the soft lock). The packet also goes out while the app asks for it
    // ("ffbIkt":1 in its controls packet, the app's own model switch), so the ini is only needed without that switch.
    int ffbModel = 0;
    bool ffbFast = true;  // [ffb] FastPacket: the wheels' tyre data also from every physics step (ffbFastSend)
    // [ffb] PacketPort: where the FFB packet goes (127.0.0.1 only). 29758 (default, the port plan's): the port the app
    // already listens on for the FFB host's wheel axes; that handler drops anything that is not JSON, and the packet
    // starts with the bytes "MZFB", so the app tells the two apart. Not the telemetry or controls port.
    int ffbPort = 29758;
} g_cfg;
// ikt NotifyLevel levels (UI.hpp NotifyLevel): a notice shows if its level >= [hud] NotifyLevel. NL_UI (ikt's level
// 2, errors and up) is kept for ikt's scale but nothing sends at it yet.
enum NotifyLvl { NL_DEBUG = 0, NL_INFO = 1, NL_UI = 2 };
void notify(int level, const char* msg) {
    if (level >= g_cfg.notifyLevel) showNotification(msg);
}
// [timers]: up to 8 of ikt's value timers (Debug.Metrics.Timers).
struct TimerParams {
    int unit = 0;  // 0 km/h, 1 mph, 2 m/s
    float limA = 0, limB = 0, tol = 0.1f;
};
TimerParams g_timers[8];
int g_timerCount = 0;
unsigned g_timerSkipped = 0;  // [timers] entries not understood (bit per timer)
HudLayout g_hudLayout;  // [hud] section
char g_iniPath[MAX_PATH] = {};  // MozaVI.ini, beside the plugin (the menu saves here)
UINT g_menuKey = VK_F11;        // [menu] Key (larp: F9 stats, F10 settings, F7/F8; ViceMenu F4; Insert reloads)
UINT g_surfKey = 0;             // [debug] SurfacesKey: MozaVI's surface probe overlay (none by default)
// [debug] SurfaceSettle: probe results in a row a lane needs before its surface changes (updateSurfaces). 2 (default)
// drops single odd results (a miss, a one-frame material at a seam), which made the readout and the surface sent
// flicker; 1 is the old behaviour (every result at once). ikt reads each wheel's own material, so it has no such noise.
int g_surfSettle = 2;
UINT g_backKey = VK_DELETE;     // [menu] BackKey (Backspace is taken by the frame-generation overlay)
bool g_padEnable = true;        // [menu] Pad: the controller drives the menu too
bool g_driveLog = false;        // [debug] DriveLog: the drive recorder (MozaVI-drive.csv)
// [debug] HudAuto: ikt's automatic debug readout on screen (load against the up / down thresholds, or ATCU's
// indexes), as ikt's debug HUD. 0 (default): off.
bool g_hudAuto = false;
WORD g_padOpen = 0;  // [menu] PadOpen: controller buttons held 0.3 s open/close the menu (none by default)
// [menu] CheatString: typing these letters / digits in game opens the menu (ikt's menu cheat, "mtmenu" in ikt's
// settings_menu.ini). Empty (default): off.
char g_cheat[32] = {};
// [menu] X, Y: the menu panel's top left, as fractions of the game window (ikt's MenuX / MenuY move its menu). The
// defaults are where it has always been.
float g_menuX = 0.025f, g_menuY = 0.08f;
// [keys] Button{N}=key: wheel button N (MOZA diagram number) types that key while held (ikt's [TO_KEYBOARD]; one key
// per button, as ikt loads only one). Key names as parseKey; 0 is none (a digit key as 0x30 .. 0x39). None by default.
UINT g_btnKey[64] = {};
// [keys] Enable's keyboard functions (ikt's KeyboardControlType; the order of ikt's HR, H1..H10 first is kept, so an
// H key's index is its slot). g_kbKey: the bound virtual key, 0 none.
enum KbAction : int {
    KB_HR, KB_H1, KB_H10 = KB_H1 + 9, KB_HN, KB_SHIFTUP, KB_SHIFTDOWN, KB_CLUTCH, KB_THROTTLE, KB_BRAKE, KB_ENGINE,
    KB_TOGGLE, KB_TOGGLEH, KB_ABS, KB_ESC, KB_TCS, KB_CYCLE, KB_CC, KB_CCINC, KB_CCDEC, KB_COUNT
};
// ikt's key names in its [KEYBOARD] section, and its defaults (ScriptSettings: Toggle VK_OEM_5 "\", ToggleH VK_OEM_6
// "]", ShiftUp LSHIFT, ShiftDown LCTRL, Clutch Z, Engine X, Throttle W, Brake S; the rest unset).
struct KbDef { const char* key; UINT def; };
constexpr KbDef kKbDefs[KB_COUNT] = {
    {"HR", 0}, {"H1", 0}, {"H2", 0}, {"H3", 0}, {"H4", 0}, {"H5", 0}, {"H6", 0}, {"H7", 0}, {"H8", 0}, {"H9", 0},
    {"H10", 0}, {"HN", 0}, {"ShiftUp", VK_LSHIFT}, {"ShiftDown", VK_LCONTROL}, {"Clutch", 'Z'}, {"Throttle", 'W'},
    {"Brake", 'S'}, {"Engine", 'X'}, {"Toggle", VK_OEM_5}, {"ToggleH", VK_OEM_6}, {"ToggleABS", 0}, {"ToggleESC", 0},
    {"ToggleTCS", 0}, {"CycleAssists", 0}, {"ToggleCC", 0}, {"CCInc", 0}, {"CCDec", 0}};
UINT g_kbKey[KB_COUNT] = {};
// [controller] Enable's controls (batch 3 item 4; ikt's ControllerControlType and its XboxButtons names). A stick
// direction or trigger bound as a button is pressed past [controller] TriggerValue (ikt).
enum PadCtl : int {
    PADC_NONE, PADC_A, PADC_B, PADC_X, PADC_Y, PADC_DUP, PADC_DDOWN, PADC_DLEFT, PADC_DRIGHT, PADC_START, PADC_BACK, PADC_LTHUMB, PADC_RTHUMB,
    PADC_LSHOULDER, PADC_RSHOULDER, PADC_LT, PADC_RT, PADC_LS_LEFT, PADC_LS_RIGHT, PADC_LS_UP, PADC_LS_DOWN, PADC_RS_LEFT, PADC_RS_RIGHT,
    PADC_RS_UP, PADC_RS_DOWN, PADC_COUNT
};
const char* const kPadCtlName[PADC_COUNT] = {
    "none", "A", "B", "X", "Y", "DpadUp", "DpadDown", "DpadLeft", "DpadRight", "Start", "Back", "LeftThumb",
    "RightThumb", "LeftShoulder", "RightShoulder", "LeftTrigger", "RightTrigger", "LeftThumbLeft", "LeftThumbRight",
    "LeftThumbUp", "LeftThumbDown", "RightThumbLeft", "RightThumbRight", "RightThumbUp", "RightThumbDown"};
enum PadAction : int { PA_SHIFTUP, PA_SHIFTDOWN, PA_CLUTCH, PA_ENGINE, PA_TOGGLE, PA_TOGGLEH, PA_CYCLE, PA_CC, PA_COUNT };
// ikt's key names in its [CONTROLLER] section and its defaults (ScriptSettings: ShiftUp A, ShiftDown X, Clutch
// LeftThumbUp, Engine DpadDown, ToggleShift B; Toggle, CycleAssists and ToggleCC unset). ikt's ToggleLC has no MozaVI
// switch to bind (launch control is a menu setting) and its Throttle / Brake / SteerLeft / SteerRight are fixed here
// to the triggers and the left stick, as AutoDetect reads them.
struct PadDef { const char* key; int def; };
constexpr PadDef kPadDefs[PA_COUNT] = {{"ShiftUp", PADC_A}, {"ShiftDown", PADC_X}, {"Clutch", PADC_LS_UP},
                                       {"Engine", PADC_DDOWN}, {"Toggle", PADC_NONE}, {"ToggleShift", PADC_B},
                                       {"CycleAssists", PADC_NONE}, {"ToggleCC", PADC_NONE}};
int g_padBind[PA_COUNT] = {};

// Key names for MozaVI.ini: F1..F24, Delete, Home, End, PageUp, PageDown, Pause, ScrollLock, Backspace, Tab,
// Numpad0..Numpad9, NumpadPlus/Minus/Multiply/Divide/Decimal, one letter or digit, and (for [keys]) Space, Enter, Esc,
// Up, Down, Left, Right, Shift, Ctrl, Alt, LShift, RShift, LCtrl, RCtrl, LAlt, RAlt, CapsLock, Backslash, LBracket,
// RBracket, Semicolon, Quote, Comma, Period, Slash, Minus, Equals, Backtick, or a virtual-key code as 0x.. . 0 when
// not a key.
struct KeyName { const char* name; UINT vk; };
constexpr KeyName kKeyNames[] = {
    {"Delete", VK_DELETE}, {"Del", VK_DELETE}, {"Insert", VK_INSERT}, {"Home", VK_HOME}, {"End", VK_END},
    {"PageUp", VK_PRIOR}, {"PgUp", VK_PRIOR}, {"PageDown", VK_NEXT}, {"PgDn", VK_NEXT}, {"Pause", VK_PAUSE},
    {"ScrollLock", VK_SCROLL}, {"Backspace", VK_BACK}, {"Tab", VK_TAB}, {"NumpadPlus", VK_ADD},
    {"NumpadMinus", VK_SUBTRACT}, {"NumpadMultiply", VK_MULTIPLY}, {"NumpadDivide", VK_DIVIDE},
    {"NumpadDecimal", VK_DECIMAL}, {"Space", VK_SPACE}, {"Enter", VK_RETURN}, {"Return", VK_RETURN},
    {"Esc", VK_ESCAPE}, {"Escape", VK_ESCAPE}, {"Up", VK_UP}, {"Down", VK_DOWN}, {"Left", VK_LEFT},
    {"Right", VK_RIGHT}, {"Shift", VK_SHIFT}, {"Ctrl", VK_CONTROL}, {"Control", VK_CONTROL}, {"Alt", VK_MENU},
    {"LShift", VK_LSHIFT}, {"RShift", VK_RSHIFT}, {"LCtrl", VK_LCONTROL}, {"RCtrl", VK_RCONTROL},
    {"LAlt", VK_LMENU}, {"RAlt", VK_RMENU}, {"CapsLock", VK_CAPITAL},
    // the punctuation keys (US layout names), for ikt's [KEYBOARD] defaults (Toggle "\", ToggleH "]")
    {"Backslash", VK_OEM_5}, {"LBracket", VK_OEM_4}, {"RBracket", VK_OEM_6}, {"Semicolon", VK_OEM_1},
    {"Quote", VK_OEM_7}, {"Comma", VK_OEM_COMMA}, {"Period", VK_OEM_PERIOD}, {"Slash", VK_OEM_2},
    {"Minus", VK_OEM_MINUS}, {"Equals", VK_OEM_PLUS}, {"Backtick", VK_OEM_3}};
UINT parseKey(const char* t) {
    if (!t || !*t) return 0;
    for (const auto& k : kKeyNames)
        if (_stricmp(t, k.name) == 0) return k.vk;
    if (t[0] == '0' && (t[1] == 'x' || t[1] == 'X') && t[2]) {
        char* end = nullptr;
        const unsigned long v = std::strtoul(t + 2, &end, 16);
        return end && !*end && v > 0 && v < 0xFF ? static_cast<UINT>(v) : 0;
    }
    if ((t[0] == 'F' || t[0] == 'f') && std::isdigit(static_cast<unsigned char>(t[1]))) {
        const int n = std::atoi(t + 1);
        return n >= 1 && n <= 24 ? VK_F1 + n - 1 : 0;
    }
    if (_strnicmp(t, "Numpad", 6) == 0 && std::isdigit(static_cast<unsigned char>(t[6])) && !t[7])
        return VK_NUMPAD0 + (t[6] - '0');
    if (!t[1] && std::isalnum(static_cast<unsigned char>(t[0])))
        return static_cast<UINT>(std::toupper(static_cast<unsigned char>(t[0])));
    return 0;
}
void keyName(UINT vk, char* out, size_t n) {
    if (vk >= VK_F1 && vk <= VK_F24) { std::snprintf(out, n, "F%u", vk - VK_F1 + 1); return; }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { std::snprintf(out, n, "Num%u", vk - VK_NUMPAD0); return; }
    for (const auto& k : kKeyNames)
        if (k.vk == vk) { std::snprintf(out, n, "%s", k.vk == VK_DELETE ? "Del" : k.name); return; }
    if (vk < 0x80 && std::isalnum(static_cast<unsigned char>(vk))) std::snprintf(out, n, "%c", static_cast<char>(vk));
    else std::snprintf(out, n, "0x%02X", vk);
}

// Controller buttons for MozaVI.ini, joined with '+': A B X Y LB RB Back Start L3 R3 Up Down Left Right.
struct PadName { const char* name; WORD bit; };
constexpr PadName kPadNames[] = {
    {"A", XINPUT_GAMEPAD_A}, {"B", XINPUT_GAMEPAD_B}, {"X", XINPUT_GAMEPAD_X}, {"Y", XINPUT_GAMEPAD_Y},
    {"LB", XINPUT_GAMEPAD_LEFT_SHOULDER}, {"RB", XINPUT_GAMEPAD_RIGHT_SHOULDER}, {"Back", XINPUT_GAMEPAD_BACK},
    {"View", XINPUT_GAMEPAD_BACK}, {"Start", XINPUT_GAMEPAD_START}, {"Menu", XINPUT_GAMEPAD_START},
    {"L3", XINPUT_GAMEPAD_LEFT_THUMB}, {"LS", XINPUT_GAMEPAD_LEFT_THUMB}, {"R3", XINPUT_GAMEPAD_RIGHT_THUMB},
    {"RS", XINPUT_GAMEPAD_RIGHT_THUMB}, {"Up", XINPUT_GAMEPAD_DPAD_UP}, {"Down", XINPUT_GAMEPAD_DPAD_DOWN},
    {"Left", XINPUT_GAMEPAD_DPAD_LEFT}, {"Right", XINPUT_GAMEPAD_DPAD_RIGHT}};
WORD parsePad(const char* t) {
    WORD m = 0;
    char part[16];
    while (*t) {
        size_t n = 0;
        while (*t == ' ' || *t == '+') ++t;
        while (*t && *t != '+' && *t != ' ' && n < sizeof part - 1) part[n++] = *t++;
        part[n] = 0;
        if (!n) break;
        const char* nm = _strnicmp(part, "Dpad", 4) == 0 ? part + 4 : part;
        bool ok = false;
        for (const auto& k : kPadNames)
            if (_stricmp(nm, k.name) == 0) m |= k.bit, ok = true;
        if (!ok) return 0;
    }
    return m;
}
void padName(WORD m, char* out, size_t n) {
    out[0] = 0;
    WORD done = 0;
    for (const auto& k : kPadNames) {
        if (!(m & k.bit) || (done & k.bit)) continue;
        done |= k.bit;
        const size_t l = std::strlen(out);
        std::snprintf(out + l, n - l, "%s%s", l ? "+" : "", k.name);
    }
}

uint32_t g_hwEpoch = 0;  // [hardware] FromApp: a new config (load / reload): take the app's answer again

void loadConfig(HMODULE module) {
    char* path = g_iniPath;
    GetModuleFileNameA(module, path, MAX_PATH);
    if (char* slash = std::strrchr(path, 0x5c)) strcpy_s(slash + 1, MAX_PATH - (slash + 1 - path), "MozaVI.ini");
    auto b = [&](const char* key, bool def) { return GetPrivateProfileIntA("gearbox", key, def ? 1 : 0, path) != 0; };
    g_cfg.downshiftProtect = b("DownshiftProtect", g_cfg.downshiftProtect);
    g_cfg.stall = b("Stall", g_cfg.stall);
    g_cfg.creep = b("Creep", g_cfg.creep);
    g_cfg.engineBrake = b("EngineBrake", g_cfg.engineBrake);
    g_cfg.limiterBounce = b("LimiterBounce", g_cfg.limiterBounce);
    g_cfg.limiterBounceHandbrake =
        GetPrivateProfileIntA("engine", "LimiterBounceHandbrake", g_cfg.limiterBounceHandbrake ? 1 : 0, path) != 0;
    g_cfg.iktAuto = b("IktAutomatic", g_cfg.iktAuto);
    g_cfg.clutchPedal = b("ClutchPedal", g_cfg.clutchPedal);
    g_cfg.autoClutch = b("AutoClutch", g_cfg.autoClutch);
    g_cfg.fullClutchDisconnect =
        std::clamp(static_cast<int>(GetPrivateProfileIntA("gearbox", "FullClutchDisconnect", g_cfg.fullClutchDisconnect, path)), 0, 2);
    g_cfg.neutralOnEnableInR = b("NeutralOnEnableInR", g_cfg.neutralOnEnableInR);
    char buf[32] = {};
    GetPrivateProfileStringA("gearbox", "StartMode", "manual", buf, sizeof buf, path);
    g_cfg.startMode = _stricmp(buf, "auto") == 0 ? 2 : _stricmp(buf, "game") == 0 ? 0 : 1;
    auto fl = [&](const char* sec, const char* key, float& v, float lo, float hi) {
        char t[32] = {};
        GetPrivateProfileStringA(sec, key, "", t, sizeof t, path);
        if (t[0]) v = clampf(static_cast<float>(std::atof(t)), lo, hi);
    };
    fl("gearbox", "EngineBrakePower", g_cfg.engineBrakePower, 0, 1);
    fl("gearbox", "EngineBrakeThreshold", g_cfg.engineBrakeThreshold, 0, 1);
    fl("gearbox", "StallingRPM", g_cfg.stallingRpm, 0, 1);
    fl("gearbox", "StallingRate", g_cfg.stallingRate, 0, 50);
    fl("gearbox", "StallingSlip", g_cfg.stallingSlip, 0, 0.95f);
    fl("gearbox", "ClutchThreshold", g_cfg.clutchThreshold, 0.01f, 0.9f);
    fl("gearbox", "CreepIdleThrottle", g_cfg.creepIdleThrottle, 0, 1);
    fl("gearbox", "CreepIdleRPM", g_cfg.creepIdleRpm, 0, 1);
    fl("gearbox", "CreepADZ", g_cfg.creepAdz, 0, 1);
    fl("gearbox", "ClutchRateMult", g_cfg.clutchRateMult, 0.05f, 20);
    g_cfg.upshiftCut = b("UpshiftCut", g_cfg.upshiftCut);
    g_cfg.downshiftBlip = b("DownshiftBlip", g_cfg.downshiftBlip);
    g_cfg.autoGear1 = b("AutoGear1", g_cfg.autoGear1);
    g_cfg.mtEnable = b("Enable", g_cfg.mtEnable);
    g_cfg.electricStock = b("ElectricStock", g_cfg.electricStock);
    g_cfg.defaultNeutral = b("DefaultNeutral", g_cfg.defaultNeutral);
    g_cfg.bothPaddlesMode = b("BothPaddlesMode", g_cfg.bothPaddlesMode);
    g_cfg.throttleStart = b("ThrottleStart", g_cfg.throttleStart);
    auto btn = [&](const char* key, int& v) { v = std::clamp(static_cast<int>(GetPrivateProfileIntA("buttons", key, v, path)), 0, kWheelButtons); };
    btn("Toggle", g_cfg.btnToggle), btn("ShiftMode", g_cfg.btnShiftMode), btn("Engine", g_cfg.btnEngine);
    btn("Menu", g_cfg.btnMenu), btn("MenuUp", g_cfg.btnUp), btn("MenuDown", g_cfg.btnDown);
    btn("MenuLeft", g_cfg.btnLeft), btn("MenuRight", g_cfg.btnRight), btn("MenuSelect", g_cfg.btnSelect);
    btn("MenuBack", g_cfg.btnBack);
    btn("Cruise", g_cfg.btnCruise), btn("CruiseUp", g_cfg.btnCruiseUp), btn("CruiseDown", g_cfg.btnCruiseDown);
    btn("Handbrake", g_cfg.btnHandbrake);
    fl("buttons", "ParkingBrakeSpeed", g_cfg.parkingBrakeKmh, 0, 60);
    btn("Clutch", g_cfg.btnClutch);
    btn("ToggleABS", g_cfg.btnToggleAbs), btn("ToggleTCS", g_cfg.btnToggleTcs), btn("ToggleESP", g_cfg.btnToggleEsp);
    btn("ToggleLSD", g_cfg.btnToggleLsd), btn("CycleAssists", g_cfg.btnCycleAssists);
    btn("Horn", g_cfg.btnHorn), btn("Lights", g_cfg.btnLights), btn("LookBack", g_cfg.btnLookBack);
    btn("HighBeam", g_cfg.btnHighBeam), btn("Wipers", g_cfg.btnWipers), btn("WiperSpeed", g_cfg.btnWiperSpeed);
    btn("LookLeft", g_cfg.btnLookLeft), btn("LookRight", g_cfg.btnLookRight), btn("Camera", g_cfg.btnCamera);
    btn("RadioNext", g_cfg.btnRadioNext), btn("RadioPrev", g_cfg.btnRadioPrev);
    btn("Phone", g_cfg.btnPhone), btn("PhoneDown", g_cfg.btnPhoneDown), btn("PhoneLeft", g_cfg.btnPhoneLeft);
    btn("PhoneRight", g_cfg.btnPhoneRight), btn("PhoneSelect", g_cfg.btnPhoneSelect), btn("PhoneBack", g_cfg.btnPhoneBack);
    btn("PadA", g_cfg.btnPadA), btn("PadB", g_cfg.btnPadB), btn("PadX", g_cfg.btnPadX), btn("PadY", g_cfg.btnPadY);
    btn("PadLB", g_cfg.btnPadLB), btn("PadRB", g_cfg.btnPadRB), btn("PadSticks", g_cfg.btnPadSticks);
    btn("DriveByAim", g_cfg.btnDriveByAim), btn("DriveByFire", g_cfg.btnDriveByFire);
    fl("buttons", "DpadStick", g_cfg.dpadStick, 0.0f, 1.0f);
    fl("buttons", "DpadStickStart", g_cfg.dpadStickStart, 0.0f, 1.0f);
    fl("buttons", "DpadStickRampMs", g_cfg.dpadStickRampMs, 0.0f, 5000.0f);
    btn("PhoneOpen", g_cfg.btnPhoneOpen);
    g_cfg.indicatorSelfCancel =
        GetPrivateProfileIntA("buttons", "IndicatorSelfCancel", g_cfg.indicatorSelfCancel ? 1 : 0, path) != 0;
    g_cfg.stopPadShake = GetPrivateProfileIntA("input", "StopPadShake", g_cfg.stopPadShake ? 1 : 0, path) != 0;
    // [keys] Button1..Button64 (MOZA diagram numbers, as [buttons]). "0" is none, as everywhere else in MozaVI.ini,
    // not the digit key; the digit keys are written as their codes, 0x30 .. 0x39.
    for (int i = 0; i < 64; ++i) {
        char key[16], t[32] = {};
        std::snprintf(key, sizeof key, "Button%d", i + 1);
        GetPrivateProfileStringA("keys", key, "", t, sizeof t, path);
        g_btnKey[i] = t[0] == '0' && !t[1] ? 0 : parseKey(t);  // not a key name: none (scriptMain lists the ones taken)
    }
    g_cfg.clutchShiftS = b("ClutchShiftS", g_cfg.clutchShiftS);
    // [engine], [misc], [ffb], [pedals]: the batch 1 options (plan items 7-17).
    auto bs = [&](const char* sec, const char* key, bool def) { return GetPrivateProfileIntA(sec, key, def ? 1 : 0, path) != 0; };
    g_cfg.pushStartReverse = bs("engine", "PushStartReverse", g_cfg.pushStartReverse);
    g_cfg.pushStartNeedsStall = bs("engine", "PushStartNeedsStall", g_cfg.pushStartNeedsStall);
    g_cfg.engineDamage = bs("engine", "EngineDamage", g_cfg.engineDamage);
    fl("engine", "RPMDamage", g_cfg.rpmDamage, 0, 1000);
    fl("engine", "MisshiftDamage", g_cfg.misshiftDamage, 0, 1000);
    g_cfg.inGearLimiter = bs("engine", "InGearLimiter", g_cfg.inGearLimiter);
    g_cfg.finalGearRpmLimit = bs("engine", "FinalGearRPMLimit", g_cfg.finalGearRpmLimit);
    g_cfg.hillGravity = bs("misc", "HillGravity", g_cfg.hillGravity);
    {
        const int m = static_cast<int>(GetPrivateProfileIntA("camera", "CameraMode", -1, path));
        g_cfg.cameraMode = m >= 0 ? std::clamp(m, 0, 3) : (bs("camera", "AutoFirstPerson", false) ? 2 : 0);
        g_cfg.reverseLook = std::clamp(static_cast<int>(GetPrivateProfileIntA("camera", "ReverseLook", g_cfg.reverseLook, path)), 0, 2);
    }
    g_cfg.autoLookBack = bs("misc", "AutoLookBack", g_cfg.autoLookBack);
    g_cfg.stallJolt = bs("ffb", "StallJolt", g_cfg.stallJolt);
    g_cfg.handbrakeAnalog = bs("pedals", "HandbrakeAnalog", g_cfg.handbrakeAnalog);
    fl("pedals", "HandbrakeStrength", g_cfg.handbrakeStrength, 0.2f, 3.0f);
    fl("pedals", "HandbrakeGameAt", g_cfg.handbrakeGameAt, 0.5f, 1.01f);
    buf[0] = 0;
    GetPrivateProfileStringA("pedals", "Mode", "bridge", buf, sizeof buf, path);
    g_cfg.pedalMode = _stricmp(buf, "ikt") == 0 ? 1 : 0;
    fl("pedals", "ThrottleGamma", g_cfg.throttleGamma, 0.1f, 5.0f);
    fl("pedals", "ThrottleADZ", g_cfg.throttleAdz, 0, 0.99f);
    fl("pedals", "BrakeGamma", g_cfg.brakeGamma, 0.1f, 5.0f);
    fl("pedals", "BrakeADZ", g_cfg.brakeAdz, 0, 0.99f);
    g_cfg.iktPedalLogic = bs("pedals", "IktPedalLogic", g_cfg.iktPedalLogic);
    g_cfg.reverseSwap = bs("pedals", "ReverseSwap", g_cfg.reverseSwap);
    auto ba =[&](const char* key, bool def) { return GetPrivateProfileIntA("assists", key, def ? 1 : 0, path) != 0; };
    g_cfg.abs = ba("ABS", g_cfg.abs), g_cfg.absFilter = ba("ABSFilter", g_cfg.absFilter);
    g_cfg.tcs = ba("TCS", g_cfg.tcs);
    g_cfg.tcsMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("assists", "TCSMode", g_cfg.tcsMode, path)), 0, 1);
    fl("assists", "TCSSlipMin", g_cfg.tcsSlipMin, 1.0f, 3.0f);
    fl("assists", "TCSSlipMax", g_cfg.tcsSlipMax, 1.0f, 4.0f);
    if (g_cfg.tcsSlipMax < g_cfg.tcsSlipMin + 0.05f) g_cfg.tcsSlipMax = g_cfg.tcsSlipMin + 0.05f;
    fl("assists", "TCSBrakeMult", g_cfg.tcsBrakeMult, 0.0f, 5.0f);
    fl("assists", "TCSLowSpeed", g_cfg.tcsLowSpeed, 0.0f, 15.0f);
    g_cfg.absNearLock = ba("ABSNearLock", g_cfg.absNearLock);
    g_cfg.tcsBrakeAllWheels = ba("TCSBrakeAllWheels", g_cfg.tcsBrakeAllWheels);
    g_cfg.esp = ba("ESP", g_cfg.esp), g_cfg.lsd = ba("LSD", g_cfg.lsd);
    // ESP, LSD, launch control (batch 2 items 6-8): ikt's menu ranges.
    fl("assists", "ESPOverMin", g_cfg.espOverMin, 0, 90), fl("assists", "ESPOverMax", g_cfg.espOverMax, 0, 90);
    fl("assists", "ESPOverMinComp", g_cfg.espOverMinComp, 0, 10), fl("assists", "ESPOverMaxComp", g_cfg.espOverMaxComp, 0, 10);
    fl("assists", "ESPUnderMin", g_cfg.espUnderMin, 0, 90), fl("assists", "ESPUnderMax", g_cfg.espUnderMax, 0, 90);
    fl("assists", "ESPUnderMinComp", g_cfg.espUnderMinComp, 0, 10);
    fl("assists", "ESPUnderMaxComp", g_cfg.espUnderMaxComp, 0, 10);
    fl("assists", "ESPLateralOpt", g_cfg.espLatOpt, 1, 60);
    g_cfg.espLatGame = ba("ESPLateralGame", g_cfg.espLatGame);
    fl("assists", "LSDViscosity", g_cfg.lsdViscosity, 0, 100), fl("assists", "LSDScale", g_cfg.lsdScale, 0, 5);
    g_cfg.launchControl = ba("LaunchControl", g_cfg.launchControl);
    fl("assists", "LaunchControlRPM", g_cfg.lcRpm, 0.3f, 0.9f);
    fl("assists", "LaunchControlSlipMin", g_cfg.lcSlipMin, 0, 20), fl("assists", "LaunchControlSlipMax", g_cfg.lcSlipMax, 0, 20);
    if (g_cfg.lcSlipMax < g_cfg.lcSlipMin + 0.05f) g_cfg.lcSlipMax = g_cfg.lcSlipMin + 0.05f;
    g_cfg.lcIktSum = ba("LaunchControlIktSum", g_cfg.lcIktSum);
    // AWD (batch 3 item 2): ikt's key names and menu ranges.
    g_cfg.awd = ba("AWD", g_cfg.awd), g_cfg.awdUseCustomBias = ba("AWDUseCustomBaseBias", g_cfg.awdUseCustomBias);
    fl("assists", "AWDCustomBaseBias", g_cfg.awdCustomBias, 0.01f, 0.99f);
    fl("assists", "AWDBiasAtMaxTransfer", g_cfg.awdBiasAtMax, 0.01f, 0.99f);
    g_cfg.awdTraction = ba("AWDUseTraction", g_cfg.awdTraction);
    fl("assists", "AWDTractionLossMin", g_cfg.awdTlMin, 1, 2), fl("assists", "AWDTractionLossMax", g_cfg.awdTlMax, 1, 2);
    g_cfg.awdOversteer = ba("AWDUseOversteer", g_cfg.awdOversteer);
    fl("assists", "AWDOversteerMin", g_cfg.awdOsMin, 0, 90), fl("assists", "AWDOversteerMax", g_cfg.awdOsMax, 0, 90);
    g_cfg.awdUndersteer = ba("AWDUseUndersteer", g_cfg.awdUndersteer);
    fl("assists", "AWDUndersteerMin", g_cfg.awdUsMin, 0, 90), fl("assists", "AWDUndersteerMax", g_cfg.awdUsMax, 0, 90);
    g_cfg.awdInfo = bs("debug", "AWDInfo", g_cfg.awdInfo);
    g_cfg.cruise = ba("CruiseControl", g_cfg.cruise);
    // Adaptive cruise (item 9): ikt's menu ranges.
    g_cfg.cruiseAdaptive = bs("cruise", "Adaptive", g_cfg.cruiseAdaptive);
    g_cfg.cruiseFixRay = bs("cruise", "CruiseAdaptiveFixRay", g_cfg.cruiseFixRay);
    fl("cruise", "MinFollowDistance", g_cfg.ccMinFollow, 1, 50), fl("cruise", "MaxFollowDistance", g_cfg.ccMaxFollow, 50, 200);
    fl("cruise", "MinDistanceSpeedMult", g_cfg.ccMinDistMult, 0.1f, 10);
    fl("cruise", "MaxDistanceSpeedMult", g_cfg.ccMaxDistMult, 0.1f, 10);
    fl("cruise", "MinDeltaBrakeMult", g_cfg.ccMinDeltaBrake, 0.1f, 10);
    fl("cruise", "MaxDeltaBrakeMult", g_cfg.ccMaxDeltaBrake, 0.1f, 10);
    fl("assists", "CruiseMaxAccel", g_cfg.cruiseMaxAccel, 0.5f, 40.0f);  // the older key
    fl("cruise", "MaxAccel", g_cfg.cruiseMaxAccel, 0.5f, 40.0f);
    g_cfg.cruiseIkt = bs("cruise", "CruiseIkt", g_cfg.cruiseIkt);
    fl("cruise", "CruiseSpeed", g_cfg.cruiseSpeed, 5.0f, 139.0f);  // ikt: 0..500 km/h
    g_cfg.cruiseFromCurrent = bs("cruise", "CruiseFromCurrent", g_cfg.cruiseFromCurrent);
    g_cfg.cruiseResume = bs("cruise", "CruiseResume", g_cfg.cruiseResume);
    g_cfg.speedLimiter = ba("SpeedLimiter", g_cfg.speedLimiter);
    fl("assists", "SpeedLimit", g_cfg.speedLimit, 2.0f, 150.0f);
    fl("auto", "UpshiftLoad", g_cfg.upshiftLoad, 0, 1);
    fl("auto", "DownshiftLoad", g_cfg.downshiftLoad, 0, 2);
    fl("auto", "NextGearMinRPM", g_cfg.nextGearMinRpm, 0, 1);
    fl("auto", "CurrGearMinRPM", g_cfg.currGearMinRpm, 0, 1);
    fl("auto", "EcoRate", g_cfg.ecoRate, 0.01f, 10);  // ikt's menu floor: at 0 the remembered throttle never fades
    fl("auto", "UpshiftTimeoutMult", g_cfg.upshiftTimeoutMult, 0, 20);
    fl("auto", "DownshiftTimeoutMult", g_cfg.downshiftTimeoutMult, 0, 20);
    auto bAuto = [&](const char* key, bool def) { return GetPrivateProfileIntA("auto", key, def ? 1 : 0, path) != 0; };
    g_cfg.usingAtcu = bAuto("UsingATCU", g_cfg.usingAtcu);
    fl("auto", "AtcuRpmCap", g_cfg.atcuRpmCap, 0.5f, 1.0f);
    g_cfg.brakeClearsHang = bAuto("BrakeClearsHang", g_cfg.brakeClearsHang);
    fl("auto", "BrakeHangRate", g_cfg.brakeHangRate, 0, 50);
    fl("auto", "CoastDownshiftRPM", g_cfg.coastDownshiftRpm, 0, 0.9f);
    fl("auto", "DownshiftHoldMult", g_cfg.downshiftHoldMult, 0, 20);
    fl("auto", "KickdownMargin", g_cfg.kickdownMargin, 0.3f, 1.0f);
    buf[0] = 0;
    GetPrivateProfileStringA("auto", "NeutralToDrive", "smart", buf, sizeof buf, path);
    g_cfg.neutralToDrive = _stricmp(buf, "first") == 0 ? 1 : 0;
    g_cfg.skidLockExclude = bAuto("SkidLockExclude", g_cfg.skidLockExclude);

    // [hud]: MozaVI's own HUD window (hud.cpp), ikt's HUD layout. Positions are fractions of the game window.
    HudLayout& L = g_hudLayout;
    L.enable = GetPrivateProfileIntA("hud", "Enable", 1, path) != 0;
    g_cfg.hudAlways = GetPrivateProfileIntA("hud", "Always", 1, path) != 0;
    buf[0] = 0;
    GetPrivateProfileStringA("hud", "Style", "dash", buf, sizeof buf, path);
    L.style = _stricmp(buf, "ikt") == 0 ? 1 : 0;
    L.showUnit = GetPrivateProfileIntA("hud", "ShowUnit", 1, path) != 0;
    L.brkLamp = GetPrivateProfileIntA("hud", "BrkLamp", L.brkLamp ? 1 : 0, path) != 0;
    L.lampList = GetPrivateProfileIntA("hud", "LampList", L.lampList ? 1 : 0, path) != 0;
    buf[0] = 0;
    GetPrivateProfileStringA("hud", "Speedo", "kph", buf, sizeof buf, path);
    L.speedUnit = _stricmp(buf, "mph") == 0                                ? 1
                  : _stricmp(buf, "ms") == 0 || _stricmp(buf, "m/s") == 0 ? 2
                  : _stricmp(buf, "off") == 0                              ? 3  // ikt: any other value hides it
                                                                           : 0;
    auto f = [&](const char* key, float& v) {
        char t[32] = {};
        GetPrivateProfileStringA("hud", key, "", t, sizeof t, path);
        if (t[0]) v = static_cast<float>(std::atof(t));
    };
    f("X", L.x), f("Y", L.y), f("Size", L.size);
    f("GearX", L.gearX), f("GearY", L.gearY), f("ModeX", L.modeX), f("ModeY", L.modeY);
    f("SpeedX", L.speedX), f("SpeedY", L.speedY), f("TextSize", L.textSize);
    f("RpmX", L.rpmX), f("RpmY", L.rpmY), f("RpmWidth", L.rpmW), f("RpmHeight", L.rpmH), f("Redline", L.redline);
    // Batch 1 items 28, 29 ([hud], [timers], [debug]).
    {
        char t[48] = {};
        GetPrivateProfileStringA("hud", "TopGearColor", "", t, sizeof t, path);
        int r = 0, g = 0, bl = 0;
        L.topGearColor = sscanf_s(t, "%d , %d , %d", &r, &g, &bl) == 3
                             ? (std::clamp(r, 0, 255) << 16) | (std::clamp(g, 0, 255) << 8) | std::clamp(bl, 0, 255)
                             : -1;
    }
    buf[0] = 0;
    GetPrivateProfileStringA("hud", "RpmColors", "mozavi", buf, sizeof buf, path);
    L.rpmColors = _stricmp(buf, "ikt") == 0 || std::strcmp(buf, "1") == 0 ? 1 : 0;
    g_cfg.speedoDrivetrain = bs("hud", "SpeedoUseDrivetrain", g_cfg.speedoDrivetrain);
    buf[0] = 0;
    GetPrivateProfileStringA("hud", "DsProtStyle", "text", buf, sizeof buf, path);
    g_cfg.dsProtStyle = _stricmp(buf, "flash") == 0 ? 1 : _stricmp(buf, "off") == 0 ? 2 : 0;
    g_cfg.notifyLevel = std::clamp(static_cast<int>(GetPrivateProfileIntA("hud", "NotifyLevel", g_cfg.notifyLevel, path)), 0, 3);
    g_cfg.timers = bs("timers", "Enable", g_cfg.timers);
    g_timerCount = 0;
    for (int i = 0; i < 8; ++i) {
        char key[24], u[16] = {};
        std::snprintf(key, sizeof key, "Timer%dUnit", i);
        GetPrivateProfileStringA("timers", key, "", u, sizeof u, path);
        if (!u[0]) break;  // ikt: the list ends at the first timer without a unit
        TimerParams tp;
        tp.unit = _stricmp(u, "kph") == 0 ? 0 : _stricmp(u, "mph") == 0 ? 1 : _stricmp(u, "m/s") == 0 || _stricmp(u, "ms") == 0 ? 2 : -1;
        std::snprintf(key, sizeof key, "Timer%dLimA", i);
        fl("timers", key, tp.limA, -1000.0f, 1000.0f);
        std::snprintf(key, sizeof key, "Timer%dLimB", i);
        fl("timers", key, tp.limB, -1000.0f, 1000.0f);
        std::snprintf(key, sizeof key, "Timer%dTolerance", i);
        fl("timers", key, tp.tol, 0.0f, 100.0f);
        if (tp.unit < 0 || (tp.limA == 0 && tp.limB == 0) || tp.limA == tp.limB) {  // ikt skips these too
            g_timerSkipped |= 1u << i;  // logged by scriptMain (no logging from DllMain)
            continue;
        }
        g_timers[g_timerCount++] = tp;
    }
    if (g_timerCount == 0) {  // ikt's two default timers
        g_timers[0] = TimerParams{0, 0.0f, 100.0f, 0.1f};
        g_timers[1] = TimerParams{1, 0.0f, 60.0f, 0.1f};
        g_timerCount = 2;
    }
    g_cfg.gforce = bs("debug", "GForce", g_cfg.gforce);
    fl("debug", "GForcePosX", g_cfg.gforceX, 0.0f, 1.0f);
    fl("debug", "GForcePosY", g_cfg.gforceY, 0.0f, 1.0f);
    fl("debug", "GForceSize", g_cfg.gforceSize, 0.05f, 0.8f);
    g_cfg.gearingInfo = bs("debug", "GearingInfo", g_cfg.gearingInfo);
    g_cfg.wheelInfo = bs("debug", "WheelInfo", g_cfg.wheelInfo);
    g_cfg.npcInfo = bs("debug", "NpcInfo", g_cfg.npcInfo);  // batch 3 item 5
    g_cfg.surfaceLabels = bs("debug", "SurfaceLabels", g_cfg.surfaceLabels);
    fl("debug", "NpcInfoRange", g_cfg.npcInfoRange, 5.0f, 200.0f);
    // Items 31-38.
    g_cfg.ignoreShiftsUi = b("IgnoreShiftsUI", g_cfg.ignoreShiftsUi);
    g_cfg.simpleBike = b("SimpleBike", g_cfg.simpleBike);
    g_cfg.iktSpeedEstimate = b("IktSpeedEstimate", g_cfg.iktSpeedEstimate);
    g_cfg.playerCheck = bs("misc", "PlayerCheck", g_cfg.playerCheck);
    g_cfg.hidePlayerInFpv = bs("misc", "HidePlayerInFPV", g_cfg.hidePlayerInFpv);
    g_cfg.iktDomains = bs("steering", "IktDomains", g_cfg.iktDomains);
    g_cfg.wheelOnBikes = bs("steering", "WheelOnBikes", g_cfg.wheelOnBikes);
    g_cfg.hwFromApp = bs("hardware", "FromApp", g_cfg.hwFromApp);
    ++g_hwEpoch;
    fl("steering", "AntiDeadzone", g_cfg.steerAdz, 0.0f, 0.9f);
    g_cfg.engineOffSteer = bs("steering", "EngineOffSteer", g_cfg.engineOffSteer);
    // Batch 2 items 1, 2, 14, 15: H-pattern, P/R/N/D buttons, keyboard layer, input detection.
    g_cfg.hPattern = b("HPattern", g_cfg.hPattern);
    g_cfg.hPatternLatch = b("HPatternLatch", g_cfg.hPatternLatch);
    g_cfg.clutchShiftH = b("ClutchShiftH", g_cfg.clutchShiftH);
    fl("gearbox", "RPMTolerance", g_cfg.rpmTolerance, 0.0f, 1.0f);
    g_cfg.stallH = b("StallH", g_cfg.stallH);
    g_cfg.hPatternClutch = b("HPatternClutch", g_cfg.hPatternClutch);
    g_cfg.hPatternKeyboard = b("HPatternKeyboard", g_cfg.hPatternKeyboard);
    for (int i = 0; i < 10; ++i) {
        char key[16];
        std::snprintf(key, sizeof key, "HGear%d", i + 1);
        btn(key, g_cfg.btnHGear[i]);
    }
    btn("HReverse", g_cfg.btnHReverse);
    g_cfg.useShifterForAuto = b("UseShifterForAuto", g_cfg.useShifterForAuto);
    g_cfg.brakeReverse = b("BrakeReverse", g_cfg.brakeReverse);
    g_cfg.autoSelectLatch = b("AutoSelectLatch", g_cfg.autoSelectLatch);
    btn("AutoPark", g_cfg.btnAutoPark), btn("AutoReverse", g_cfg.btnAutoReverse);
    btn("AutoNeutral", g_cfg.btnAutoNeutral), btn("AutoDrive", g_cfg.btnAutoDrive);
    g_cfg.keysEnable = bs("keys", "Enable", g_cfg.keysEnable);
    for (int i = 0; i < KB_COUNT; ++i) {  // missing: ikt's default; "0" / "none" / not a key name: unbound
        char t[32] = {};
        GetPrivateProfileStringA("keys", kKbDefs[i].key, "", t, sizeof t, path);
        g_kbKey[i] = !t[0] ? kKbDefs[i].def : _stricmp(t, "none") == 0 || (t[0] == '0' && !t[1]) ? 0 : parseKey(t);
    }
    g_cfg.autoDetect = bs("input", "AutoDetect", g_cfg.autoDetect);
    fl("input", "WheelWakeSteer", g_cfg.wakeSteerDeg, 0.0f, 90.0f);  // the menu row's range
    g_cfg.wakeButtons = bs("input", "WheelWakeButtons", g_cfg.wakeButtons);
    g_cfg.otherInputStock = bs("input", "OtherInputStock", g_cfg.otherInputStock);
    fl("input", "WheelPriorityMs", g_cfg.wheelPriorityMs, 0.0f, 10000.0f);
    fl("input", "PadHoldMs", g_cfg.padHoldMs, 0.0f, 3000.0f);
    g_cfg.padNeedsStick = bs("input", "PadNeedsStick", g_cfg.padNeedsStick);
    // Batch 3 item 4: ikt's controller layer ([controller]).
    g_cfg.ctrlEnable = bs("controller", "Enable", g_cfg.ctrlEnable);
    for (int i = 0; i < PA_COUNT; ++i) {  // missing: ikt's default; "none", "0" or an unknown name: unbound
        char t[32] = {};
        GetPrivateProfileStringA("controller", kPadDefs[i].key, "", t, sizeof t, path);
        g_padBind[i] = kPadDefs[i].def;
        if (t[0]) {
            g_padBind[i] = PADC_NONE;
            for (int c = 1; c < PADC_COUNT; ++c)
                if (_stricmp(t, kPadCtlName[c]) == 0) g_padBind[i] = c;
        }
    }
    fl("controller", "HoldTimeMs", g_cfg.ctrlHoldMs, 100.0f, 5000.0f);
    fl("controller", "MaxTapTimeMs", g_cfg.ctrlTapMs, 50.0f, 1000.0f);
    fl("controller", "TriggerValue", g_cfg.ctrlTriggerValue, 0.25f, 1.0f);
    g_cfg.ctrlToggleEngine = bs("controller", "ToggleEngine", g_cfg.ctrlToggleEngine);
    g_cfg.ctrlCustomDz = bs("controller", "CustomDeadzone", g_cfg.ctrlCustomDz);
    fl("controller", "DeadzoneLeftThumb", g_cfg.ctrlDzLeft, 0.0f, 32767.0f);
    fl("controller", "DeadzoneRightThumb", g_cfg.ctrlDzRight, 0.0f, 32767.0f);
    buf[0] = 0;
    GetPrivateProfileStringA("controller", "Steering", "ikt", buf, sizeof buf, path);
    g_cfg.ctrlSteer = _stricmp(buf, "game") == 0 || (buf[0] == '0' && !buf[1]) ? 0 : 1;
    fl("controller", "CountersteerMult", g_cfg.csMult, 0.0f, 2.0f);
    fl("controller", "CountersteerLimit", g_cfg.csLimit, 0.0f, 360.0f);
    fl("controller", "Gamma", g_cfg.csGamma, 0.01f, 5.0f);
    fl("controller", "SteerTime", g_cfg.csSteerTime, 0.000001f, 0.9f);
    fl("controller", "CenterTime", g_cfg.csCenterTime, 0.000001f, 0.99f);
    fl("controller", "SteeringReduction", g_cfg.csReduction, 0.0f, 2.0f);
    fl("controller", "SteeringMult", g_cfg.csSteerMult, 0.01f, 2.0f);
    g_cfg.csNoReductionHb = bs("controller", "NoReductionHandbrake", g_cfg.csNoReductionHb);
    g_cfg.ctrlStallRumble = bs("controller", "StallRumble", g_cfg.ctrlStallRumble);
    g_cfg.ctrlWheelFfbOff = bs("controller", "WheelFfbOff", g_cfg.ctrlWheelFfbOff);
    g_cfg.ctrlIgnoreShiftsUi = bs("controller", "IgnoreShiftsUI", g_cfg.ctrlIgnoreShiftsUi);
    // Batch 2 item 4: ikt steering.
    buf[0] = 0;
    GetPrivateProfileStringA("steering", "Mode", "bridge", buf, sizeof buf, path);
    g_cfg.steerMode = _stricmp(buf, "ikt") == 0 ? 1 : 0;
    fl("steering", "SoftLockCar", g_cfg.softLockCar, 90.0f, 2880.0f);
    fl("steering", "SoftLockBike", g_cfg.softLockBike, 90.0f, 2880.0f);
    fl("steering", "SoftLockBoat", g_cfg.softLockBoat, 90.0f, 2880.0f);
    fl("steering", "Gamma", g_cfg.steerGamma, 0.1f, 5.0f);
    fl("steering", "AngleMax", g_cfg.steerAngleMax, 0.0f, 80.0f);
    fl("steering", "SteeringMult", g_cfg.steerMult, 0.1f, 2.0f);
    fl("steering", "WheelRange", g_cfg.wheelRange, 0.0f, 2700.0f);
    g_cfg.wheelFollowsRim = bs("steering", "WheelFollowsRim", g_cfg.wheelFollowsRim);
    fl("steering", "SpeedSteer", g_cfg.speedSteer, 0.0f, 0.7f);
    fl("steering", "SpeedSteerFrom", g_cfg.speedSteerFrom, 0.0f, 80.0f);
    fl("steering", "SpeedSteerFull", g_cfg.speedSteerFull, 1.0f, 100.0f);
    g_cfg.wipersAuto = bs("buttons", "WipersAuto", g_cfg.wipersAuto);
    fl("steering", "HandsFullTurn", g_cfg.handsFullTurn, 0.0f, 1350.0f);
    // Batch 2 items 5, 10, 11, 13: engine braking on the wheels, the throttle hook, engine lock, auto-start.
    buf[0] = 0;
    GetPrivateProfileStringA("engine", "EngineBrakeMode", "brake", buf, sizeof buf, path);
    g_cfg.engineBrakeMode = _stricmp(buf, "wheel") == 0 || _stricmp(buf, "wheels") == 0 ? 1 : 0;
    g_cfg.engineLocking = bs("engine", "EngineLocking", g_cfg.engineLocking);
    g_cfg.disableAutostart = bs("engine", "DisableAutostart", g_cfg.disableAutostart);
    g_cfg.leaveEngineRunning = bs("engine", "LeaveEngineRunning", g_cfg.leaveEngineRunning);
    g_cfg.physicsThrottle = bs("pedals", "PhysicsThrottle", g_cfg.physicsThrottle);
    g_cfg.fastPedals = bs("pedals", "FastPedals", g_cfg.fastPedals);
    buf[0] = 0;
    GetPrivateProfileStringA("pedals", "BlipMode", "throttle", buf, sizeof buf, path);
    g_cfg.blipMode = _stricmp(buf, "match") == 0 ? 1 : 0;
    buf[0] = 0;
    GetPrivateProfileStringA("assists", "TCSCutPath", "input", buf, sizeof buf, path);
    g_cfg.tcsCutPath = _stricmp(buf, "hook") == 0 ? 1 : 0;
    // Batch 2 item 16: SimHub's Codemasters packet. A port the app uses would feed it this packet: ikt's 20777 then.
    g_cfg.cmTelemetry = bs("telemetry", "Codemasters", g_cfg.cmTelemetry);
    g_cfg.cmPort = static_cast<int>(GetPrivateProfileIntA("telemetry", "Port", g_cfg.cmPort, path));
    if (g_cfg.cmPort < 1 || g_cfg.cmPort > 65535 || g_cfg.cmPort == kTelemetryPort || g_cfg.cmPort == kControlPort)
        g_cfg.cmPort = 20777;
    // Batch 3 item 1: the FFB packet for ikt's model in the app ([ffb] Model, PacketPort).
    buf[0] = 0;
    GetPrivateProfileStringA("ffb", "Model", "bridge", buf, sizeof buf, path);
    g_cfg.ffbModel = _stricmp(buf, "ikt") == 0 ? 1 : 0;
    g_cfg.ffbFast = bs("ffb", "FastPacket", g_cfg.ffbFast);
    g_cfg.ffbPort = static_cast<int>(GetPrivateProfileIntA("ffb", "PacketPort", 29758, path));
    // Not the telemetry or controls port, nor the app's FFB command port (29756): the packet would land in their JSON.
    if (g_cfg.ffbPort < 1024 || g_cfg.ffbPort > 65535 || g_cfg.ffbPort == kTelemetryPort ||
        g_cfg.ffbPort == kControlPort || g_cfg.ffbPort == 29756)
        g_cfg.ffbPort = 29758;
    // Batch 2 items 17, 18 and plan 1.27's arrow: [hud] WheelPedalDisplay (ikt's SteeringWheelInfo and its [HUD] keys
    // for the places), Icons, ShiftHint.
    L.wheelPedal = bs("hud", "WheelPedalDisplay", L.wheelPedal);
    L.wheelAlways = bs("hud", "AlwaysSteeringWheelInfo", L.wheelAlways);
    fl("hud", "SteeringWheelTextureX", L.wheelX, 0.0f, 1.0f), fl("hud", "SteeringWheelTextureY", L.wheelY, 0.0f, 1.0f);
    fl("hud", "SteeringWheelTextureSz", L.wheelSize, 0.01f, 0.5f);
    fl("hud", "PedalInfoX", L.pedalX, 0.0f, 1.0f), fl("hud", "PedalInfoY", L.pedalY, 0.0f, 1.0f);
    fl("hud", "PedalInfoW", L.pedalW, 0.005f, 0.5f), fl("hud", "PedalInfoH", L.pedalH, 0.01f, 0.8f);
    fl("hud", "PedalInfoPadX", L.pedalPadX, 0.0f, 0.2f), fl("hud", "PedalInfoPadY", L.pedalPadY, 0.0f, 0.2f);
    L.pedalBgA = std::clamp(static_cast<int>(GetPrivateProfileIntA("hud", "PedalBackgroundA", L.pedalBgA, path)), 0, 255);
    L.icons = bs("hud", "Icons", L.icons);
    L.shiftHint = bs("hud", "ShiftHint", L.shiftHint);

    // [menu] Key / BackKey (names: parseKey), Pad, PadOpen (controller buttons joined with '+').
    buf[0] = 0;
    GetPrivateProfileStringA("menu", "Key", "F11", buf, sizeof buf, path);
    if (const UINT k = parseKey(buf)) g_menuKey = k;
    buf[0] = 0;
    GetPrivateProfileStringA("menu", "BackKey", "Delete", buf, sizeof buf, path);
    if (const UINT k = parseKey(buf)) g_backKey = k;
    g_padEnable = GetPrivateProfileIntA("menu", "Pad", 1, path) != 0;
    // [menu] CheatString (letters and digits only, compared without case), X, Y.
    {
        char t[32] = {};
        GetPrivateProfileStringA("menu", "CheatString", "", t, sizeof t, path);
        size_t n = 0;
        for (const char* p = t; *p && n < sizeof g_cheat - 1; ++p)
            if (std::isalnum(static_cast<unsigned char>(*p))) g_cheat[n++] = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
        g_cheat[n] = 0;
    }
    fl("menu", "X", g_menuX, 0.0f, 0.95f);
    fl("menu", "Y", g_menuY, 0.0f, 0.95f);
    g_driveLog = GetPrivateProfileIntA("debug", "DriveLog", 0, path) != 0;
    g_hudAuto = GetPrivateProfileIntA("debug", "HudAuto", 0, path) != 0;
    buf[0] = 0;
    GetPrivateProfileStringA("debug", "SurfacesKey", "", buf, sizeof buf, path);
    g_surfKey = parseKey(buf);
    g_surfSettle = std::clamp(static_cast<int>(GetPrivateProfileIntA("debug", "SurfaceSettle", 2, path)), 1, 10);
    buf[0] = 0;
    GetPrivateProfileStringA("menu", "PadOpen", "", buf, sizeof buf, path);
    g_padOpen = parsePad(buf);  // empty or not understood: none
}

// ---- per-vehicle settings (port plan batch 2 item 3; ikt's Vehicles\*.ini, plan 8.22-8.24, 1.31, 4.25, 5.23) ---------
// ikt keeps a folder of vehicle configs: each names its models (and plates) and overrides only the settings it lists;
// the rest come from the base settings (ikt VehicleConfig LOAD_VAL: the base value is each key's default). MozaVI the
// same: MozaVI-Vehicles\*.ini beside MozaVI.ini, keyed by model hash ([ID] ModelHash=0x1234ABCD, several allowed, or
// ikt's ModelName=name ..., matched by joaat as ikt matches). No plates: this build has no plate-text native (port plan
// "Cannot port yet" 11). The first file in name order that names the car's model wins (ikt: the first alphabetically).
// A vehicle file holds kCarKeys only (the per-car settings: ikt's MT_OPTIONS, MT_PARAMS, DRIVING_ASSISTS,
// SHIFT_OPTIONS, AUTO_PARAMS and STEERING, under MozaVI.ini's own section and key names) and [gearbox] StartMode
// (ikt's per-car ShiftMode: the mode on getting in, manual or auto). Hardware, buttons, HUD, menu and debug settings
// stay in MozaVI.ini. While a file is active, a change to one of its keys (the menu, the assist buttons, cruise + / -)
// is saved to that file, as ikt saves changes into the active config; every other change goes to MozaVI.ini. No file
// is ever made except from the menu (Car files page). New per-car keys: add them to kCarKeys.
enum CarKeyType : unsigned char { CK_BOOL, CK_FLOAT, CK_INT, CK_CHOICE };
struct CarKey {
    const char* sec;
    const char* key;
    CarKeyType type;
    size_t off;                          // offsetof(Config, the field)
    float lo, hi;                        // FLOAT / INT: the range loadConfig clamps to
    const char* const* names = nullptr;  // CHOICE: the ini words, index = the value
    int n = 0;
};
const char* const kCkN2D[] = {"smart", "first"};
const char* const kCkSteer[] = {"bridge", "ikt"};
const char* const kCkEngBrake[] = {"brake", "wheel"};
const char* const kCkBlip[] = {"throttle", "match"};
const char* const kCkTcsCut[] = {"input", "hook"};
#define CK_B(s, k, f) CarKey{s, k, CK_BOOL, offsetof(Config, f), 0, 1}
#define CK_F(s, k, f, lo, hi) CarKey{s, k, CK_FLOAT, offsetof(Config, f), lo, hi}
#define CK_I(s, k, f, lo, hi) CarKey{s, k, CK_INT, offsetof(Config, f), lo, hi}
#define CK_C(s, k, f, nm) CarKey{s, k, CK_CHOICE, offsetof(Config, f), 0, 0, nm, static_cast<int>(std::size(nm))}
const CarKey kCarKeys[] = {
    // ikt MT_OPTIONS / MT_PARAMS / SHIFT_OPTIONS
    CK_B("gearbox", "Stall", stall), CK_F("gearbox", "StallingRPM", stallingRpm, 0, 1),
    CK_F("gearbox", "StallingRate", stallingRate, 0, 50), CK_F("gearbox", "StallingSlip", stallingSlip, 0, 0.95f),
    CK_F("gearbox", "ClutchThreshold", clutchThreshold, 0.01f, 0.9f), CK_B("gearbox", "Creep", creep),
    CK_F("gearbox", "CreepIdleThrottle", creepIdleThrottle, 0, 1), CK_F("gearbox", "CreepIdleRPM", creepIdleRpm, 0, 1),
    CK_F("gearbox", "CreepADZ", creepAdz, 0, 1), CK_B("gearbox", "EngineBrake", engineBrake),
    CK_F("gearbox", "EngineBrakePower", engineBrakePower, 0, 1),
    CK_F("gearbox", "EngineBrakeThreshold", engineBrakeThreshold, 0, 1), CK_B("gearbox", "UpshiftCut", upshiftCut),
    CK_B("gearbox", "DownshiftBlip", downshiftBlip), CK_F("gearbox", "ClutchRateMult", clutchRateMult, 0.05f, 20),
    CK_B("gearbox", "DownshiftProtect", downshiftProtect), CK_B("gearbox", "AutoGear1", autoGear1),
    CK_B("gearbox", "LimiterBounce", limiterBounce), CK_I("gearbox", "FullClutchDisconnect", fullClutchDisconnect, 0, 2),
    CK_B("gearbox", "ClutchShiftS", clutchShiftS), CK_B("gearbox", "HPattern", hPattern),
    CK_B("gearbox", "ClutchShiftH", clutchShiftH), CK_F("gearbox", "RPMTolerance", rpmTolerance, 0, 1),
    CK_B("gearbox", "StallH", stallH), CK_B("gearbox", "HPatternClutch", hPatternClutch),
    CK_B("engine", "LimiterBounceHandbrake", limiterBounceHandbrake), CK_B("engine", "EngineDamage", engineDamage),
    CK_F("engine", "RPMDamage", rpmDamage, 0, 1000), CK_F("engine", "MisshiftDamage", misshiftDamage, 0, 1000),
    CK_B("engine", "InGearLimiter", inGearLimiter), CK_B("engine", "FinalGearRPMLimit", finalGearRpmLimit),
    CK_C("engine", "EngineBrakeMode", engineBrakeMode, kCkEngBrake), CK_B("engine", "EngineLocking", engineLocking),
    CK_C("pedals", "BlipMode", blipMode, kCkBlip),
    // ikt DRIVING_ASSISTS (and MT_OPTIONS SpeedLimiter)
    CK_B("assists", "ABS", abs), CK_B("assists", "ABSFilter", absFilter), CK_B("assists", "ABSNearLock", absNearLock),
    CK_B("assists", "TCS", tcs), CK_I("assists", "TCSMode", tcsMode, 0, 1),
    CK_F("assists", "TCSSlipMin", tcsSlipMin, 1.0f, 3.0f), CK_F("assists", "TCSSlipMax", tcsSlipMax, 1.0f, 4.0f),
    CK_F("assists", "TCSBrakeMult", tcsBrakeMult, 0, 5), CK_F("assists", "TCSLowSpeed", tcsLowSpeed, 0, 15), CK_B("assists", "TCSBrakeAllWheels", tcsBrakeAllWheels),
    CK_C("assists", "TCSCutPath", tcsCutPath, kCkTcsCut),
    CK_B("assists", "ESP", esp), CK_B("assists", "LSD", lsd), CK_B("assists", "CruiseControl", cruise),
    CK_F("assists", "ESPOverMin", espOverMin, 0, 90), CK_F("assists", "ESPOverMax", espOverMax, 0, 90),
    CK_F("assists", "ESPOverMinComp", espOverMinComp, 0, 10), CK_F("assists", "ESPOverMaxComp", espOverMaxComp, 0, 10),
    CK_F("assists", "ESPUnderMin", espUnderMin, 0, 90), CK_F("assists", "ESPUnderMax", espUnderMax, 0, 90),
    CK_F("assists", "ESPUnderMinComp", espUnderMinComp, 0, 10),
    CK_F("assists", "ESPUnderMaxComp", espUnderMaxComp, 0, 10), CK_F("assists", "ESPLateralOpt", espLatOpt, 1, 60),
    CK_B("assists", "ESPLateralGame", espLatGame),
    CK_F("assists", "LSDViscosity", lsdViscosity, 0, 100), CK_F("assists", "LSDScale", lsdScale, 0, 5),
    CK_B("assists", "LaunchControl", launchControl), CK_F("assists", "LaunchControlRPM", lcRpm, 0.3f, 0.9f),
    CK_F("assists", "LaunchControlSlipMin", lcSlipMin, 0, 20), CK_F("assists", "LaunchControlSlipMax", lcSlipMax, 0, 20),
    CK_B("assists", "LaunchControlIktSum", lcIktSum),
    // ikt's AWD settings are per vehicle too (its VehicleConfig DRIVING_ASSISTS AWD...).
    CK_B("assists", "AWD", awd), CK_B("assists", "AWDUseCustomBaseBias", awdUseCustomBias),
    CK_F("assists", "AWDCustomBaseBias", awdCustomBias, 0.01f, 0.99f),
    CK_F("assists", "AWDBiasAtMaxTransfer", awdBiasAtMax, 0.01f, 0.99f), CK_B("assists", "AWDUseTraction", awdTraction),
    CK_F("assists", "AWDTractionLossMin", awdTlMin, 1, 2), CK_F("assists", "AWDTractionLossMax", awdTlMax, 1, 2),
    CK_B("assists", "AWDUseOversteer", awdOversteer), CK_F("assists", "AWDOversteerMin", awdOsMin, 0, 90),
    CK_F("assists", "AWDOversteerMax", awdOsMax, 0, 90), CK_B("assists", "AWDUseUndersteer", awdUndersteer),
    CK_F("assists", "AWDUndersteerMin", awdUsMin, 0, 90), CK_F("assists", "AWDUndersteerMax", awdUsMax, 0, 90),
    CK_F("cruise", "MaxAccel", cruiseMaxAccel, 0.5f, 40), CK_F("cruise", "CruiseSpeed", cruiseSpeed, 5, 139),
    CK_B("cruise", "Adaptive", cruiseAdaptive), CK_F("cruise", "MinFollowDistance", ccMinFollow, 1, 50),
    CK_F("cruise", "MaxFollowDistance", ccMaxFollow, 50, 200),
    CK_F("cruise", "MinDistanceSpeedMult", ccMinDistMult, 0.1f, 10),
    CK_F("cruise", "MaxDistanceSpeedMult", ccMaxDistMult, 0.1f, 10),
    CK_F("cruise", "MinDeltaBrakeMult", ccMinDeltaBrake, 0.1f, 10),
    CK_F("cruise", "MaxDeltaBrakeMult", ccMaxDeltaBrake, 0.1f, 10),
    CK_B("assists", "SpeedLimiter", speedLimiter), CK_F("assists", "SpeedLimit", speedLimit, 2, 150),
    // ikt AUTO_PARAMS (and MozaVI's options for ikt's automatic)
    CK_F("auto", "UpshiftLoad", upshiftLoad, 0, 1), CK_F("auto", "DownshiftLoad", downshiftLoad, 0, 2),
    CK_F("auto", "NextGearMinRPM", nextGearMinRpm, 0, 1), CK_F("auto", "CurrGearMinRPM", currGearMinRpm, 0, 1),
    CK_F("auto", "EcoRate", ecoRate, 0.01f, 10), CK_F("auto", "UpshiftTimeoutMult", upshiftTimeoutMult, 0, 20),
    CK_F("auto", "DownshiftTimeoutMult", downshiftTimeoutMult, 0, 20), CK_B("auto", "UsingATCU", usingAtcu),
    CK_F("auto", "AtcuRpmCap", atcuRpmCap, 0.5f, 1), CK_B("auto", "BrakeClearsHang", brakeClearsHang),
    CK_F("auto", "BrakeHangRate", brakeHangRate, 0, 50), CK_F("auto", "CoastDownshiftRPM", coastDownshiftRpm, 0, 0.9f),
    CK_F("auto", "DownshiftHoldMult", downshiftHoldMult, 0, 20), CK_F("auto", "KickdownMargin", kickdownMargin, 0.3f, 1),
    CK_C("auto", "NeutralToDrive", neutralToDrive, kCkN2D), CK_B("auto", "SkidLockExclude", skidLockExclude),
    // ikt STEERING (WSoftLock, WSteeringMult; here per vehicle type as in the base settings)
    CK_C("steering", "Mode", steerMode, kCkSteer), CK_F("steering", "SoftLockCar", softLockCar, 90, 2880),
    CK_F("steering", "SoftLockBike", softLockBike, 90, 2880), CK_F("steering", "SoftLockBoat", softLockBoat, 90, 2880),
    CK_F("steering", "Gamma", steerGamma, 0.1f, 5), CK_F("steering", "AngleMax", steerAngleMax, 0, 80),
    CK_F("steering", "SteeringMult", steerMult, 0.1f, 2), CK_F("steering", "AntiDeadzone", steerAdz, 0, 0.9f),
    // ikt STEERING CustomSteering SteeringMult / SteeringReduction (its pad steering, per vehicle; batch 3 item 4)
    CK_F("controller", "SteeringMult", csSteerMult, 0.01f, 2), CK_F("controller", "SteeringReduction", csReduction, 0, 2),
};
#undef CK_B
#undef CK_F
#undef CK_I
#undef CK_C
static_assert(sizeof(float) == sizeof(int), "per-car keys copy 4-byte fields");

const CarKey* carKeyOf(const char* sec, const char* key) {
    if (!sec || !key) return nullptr;
    for (const CarKey& k : kCarKeys)
        if (_stricmp(k.sec, sec) == 0 && _stricmp(k.key, key) == 0) return &k;
    return nullptr;
}
char* carField(Config& c, const CarKey& k) { return reinterpret_cast<char*>(&c) + k.off; }
size_t carFieldSize(const CarKey& k) { return k.type == CK_BOOL ? sizeof(bool) : sizeof(int); }

// A vehicle file's listed keys over c (unlisted keys keep c's value: inherited).
void readCarKeys(Config& c, const char* path) {
    for (const CarKey& k : kCarKeys) {
        char t[32] = {};
        GetPrivateProfileStringA(k.sec, k.key, "", t, sizeof t, path);
        if (!t[0]) continue;
        char* p = carField(c, k);
        switch (k.type) {
        case CK_BOOL: *reinterpret_cast<bool*>(p) = std::atoi(t) != 0; break;
        case CK_FLOAT: *reinterpret_cast<float*>(p) = clampf(static_cast<float>(std::atof(t)), k.lo, k.hi); break;
        case CK_INT:
            *reinterpret_cast<int*>(p) = std::clamp(std::atoi(t), static_cast<int>(k.lo), static_cast<int>(k.hi));
            break;
        case CK_CHOICE:
            for (int i = 0; i < k.n; ++i)
                if (_stricmp(t, k.names[i]) == 0) *reinterpret_cast<int*>(p) = i;
            break;
        }
    }
    if (c.tcsSlipMax < c.tcsSlipMin + 0.05f) c.tcsSlipMax = c.tcsSlipMin + 0.05f;  // as loadConfig
    if (c.lcSlipMax < c.lcSlipMin + 0.05f) c.lcSlipMax = c.lcSlipMin + 0.05f;
}
void copyCarKeys(Config& to, const Config& from) {
    for (const CarKey& k : kCarKeys)
        std::memcpy(carField(to, k), reinterpret_cast<const char*>(&from) + k.off, carFieldSize(k));
}
void carKeyText(const CarKey& k, const Config& c, char* out, size_t n) {
    const char* p = reinterpret_cast<const char*>(&c) + k.off;
    switch (k.type) {
    case CK_BOOL: std::snprintf(out, n, "%d", *reinterpret_cast<const bool*>(p) ? 1 : 0); break;
    case CK_FLOAT: std::snprintf(out, n, "%.4g", *reinterpret_cast<const float*>(p)); break;
    case CK_INT: std::snprintf(out, n, "%d", *reinterpret_cast<const int*>(p)); break;
    case CK_CHOICE: {
        const int v = *reinterpret_cast<const int*>(p);
        std::snprintf(out, n, "%s", v >= 0 && v < k.n ? k.names[v] : k.names[0]);
        break;
    }
    }
}

// The files found in MozaVI-Vehicles (scanCarFiles: at start and from the menu's Reload), in name order.
struct CarFile {
    char name[64] = {};       // the file name without .ini (ikt's config Name)
    char path[MAX_PATH] = {};
    uint32_t models[8] = {};  // [ID] ModelHash / ModelName
    int nModels = 0;
};
constexpr int kMaxCarFiles = 64;
CarFile g_carFiles[kMaxCarFiles];
int g_carFileCount = 0;
int g_carActive = -1;      // the file in use (an index into g_carFiles), -1: MozaVI.ini only
Config g_carBase;          // while a file is in use: the settings before it (its per-car keys go back on leaving)
uintptr_t g_carVehObj = 0; // the vehicle the file was chosen for (0: none, on foot)
uint32_t g_carModel = 0;   // its model hash (the menu's Car files page)

// GTA's joaat (one-at-a-time, lower case), as ikt matches its ModelName entries to GET_ENTITY_MODEL.
uint32_t joaat(const char* s) {
    uint32_t h = 0;
    for (; *s; ++s) {
        h += static_cast<uint8_t>(std::tolower(static_cast<unsigned char>(*s)));
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}
void carDir(char* out, size_t n) {
    std::snprintf(out, n, "%s", g_iniPath);
    if (char* slash = std::strrchr(out, 0x5c)) *slash = 0;
    const size_t l = std::strlen(out);
    std::snprintf(out + l, n - l, "\\MozaVI-Vehicles");
}
void scanCarFiles() {
    g_carFileCount = 0;
    char dir[MAX_PATH], pat[MAX_PATH];
    carDir(dir, sizeof dir);
    std::snprintf(pat, sizeof pat, "%s\\*.ini", dir);
    WIN32_FIND_DATAA fd{};
    const HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;  // no folder (the usual case): MozaVI.ini only
    do {
        const char* ext = std::strrchr(fd.cFileName, '.');
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !ext || _stricmp(ext, ".ini") != 0) continue;
        if (g_carFileCount >= kMaxCarFiles) {
            logf("car files: more than %d, the rest skipped", kMaxCarFiles);
            break;
        }
        CarFile& f = g_carFiles[g_carFileCount];
        f = CarFile{};
        std::snprintf(f.path, sizeof f.path, "%s\\%s", dir, fd.cFileName);
        std::snprintf(f.name, sizeof f.name, "%.*s", static_cast<int>(ext - fd.cFileName), fd.cFileName);
        char t[512] = {};
        // ModelHash: hex (0x...) or decimal, also negative (GTA V tools print hashes signed).
        GetPrivateProfileStringA("ID", "ModelHash", "", t, sizeof t, f.path);
        char* ctx = nullptr;
        for (char* tok = strtok_s(t, " ,;\t", &ctx); tok && f.nModels < 8; tok = strtok_s(nullptr, " ,;\t", &ctx)) {
            char* end = nullptr;
            const uint32_t v = tok[0] == '-' ? static_cast<uint32_t>(std::strtol(tok, &end, 10))
                                             : static_cast<uint32_t>(std::strtoul(tok, &end, 0));
            if (end != tok && !*end && v) f.models[f.nModels++] = v;
        }
        GetPrivateProfileStringA("ID", "ModelName", "", t, sizeof t, f.path);  // ikt's key: names, joaat-hashed
        ctx = nullptr;
        for (char* tok = strtok_s(t, " ,;\t", &ctx); tok && f.nModels < 8; tok = strtok_s(nullptr, " ,;\t", &ctx))
            f.models[f.nModels++] = joaat(tok);
        if (f.nModels) ++g_carFileCount;
        else logf("car files: %s names no model ([ID] ModelHash), skipped", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    std::sort(g_carFiles, g_carFiles + g_carFileCount,
              [](const CarFile& a, const CarFile& b) { return _stricmp(a.name, b.name) < 0; });
    logf("car files: %d in %s", g_carFileCount, dir);
}
int carFileFor(uint32_t model) {
    for (int i = 0; model && i < g_carFileCount; ++i)
        for (int j = 0; j < g_carFiles[i].nModels; ++j)
            if (g_carFiles[i].models[j] == model) return i;
    return -1;
}
// Where a setting is saved: the car file in use for its per-car keys (ikt: changes go to the active config), else
// MozaVI.ini. writeSetting saves it there; the name is for the log.
const char* settingPath(const char* sec, const char* key) {
    return g_carActive >= 0 && carKeyOf(sec, key) ? g_carFiles[g_carActive].path : g_iniPath;
}
const char* settingFileName(const char* sec, const char* key) {
    return g_carActive >= 0 && carKeyOf(sec, key) ? g_carFiles[g_carActive].name : "MozaVI.ini";
}
bool writeSetting(const char* sec, const char* key, const char* value) {
    return WritePrivateProfileStringA(sec, key, value, settingPath(sec, key)) != 0;
}

// ---- manual gearbox: MozaVI owns the player's gear, in the manner of ikt's Manual Transmission (sequential) ------
// ikt (GTA V) NOPs the game's up/down-shift stores and writes current + next gear every tick, runs its own clutch
// sequence for each shift (press over the first 10%, swap gear, release; time = 0.9 / the handling's clutch rate),
// cuts throttle on upshifts and blips on downshifts, and has N and R on the paddles. Here the game's own shifting is
// kept off by narrowing its allowed range (max = min = our gear) for the player's gearbox only (no code patches, so
// other cars are untouched), engaged +0xc4 and wanted +0xcc are written around every gearbox update, and the clutch
// +0x58 / +0x60 is written on every update: ikt's 1 - pedal (1 = engaged when not shifting; the user chose ikt's way
// over leaving the game's clutch in charge), 0 in neutral.
std::atomic<bool> g_manual{false};    // MozaVI owns the gearbox (manual, or ikt's automatic)
std::atomic<int> g_pedalGearReq{0};  // BrakeReverse: 1 to R, 2 to 1st (applyControls asks, updateManual does it)
std::atomic<bool> g_ownAuto{false};   // ikt's automatic: MozaVI picks the gear in D
std::atomic<bool> g_mtOff{false};     // ikt's MT off (its toggle): the game's gearbox, the paddles do nothing
std::atomic<int> g_lock{-1};             // gear index the gearbox is held in (-1: not driving)
std::atomic<int> g_next{-1};             // gear the current shift goes to
std::atomic<bool> g_neutral{false};      // N: gear stays at first, clutch held open (as ikt's FakeNeutral)
std::atomic<uint64_t> g_shiftStart{0};   // ms; 0 = no shift
std::atomic<int> g_shiftLen{250};        // ms
std::atomic<bool> g_shiftUp{false};
std::atomic<bool> g_shiftSwapped{false};
std::atomic<float> g_pedal{0};           // the shift's clutch pedal, 0 = engaged, 1 = open (ikt's ClutchVal)
std::atomic<float> g_clutchIn{0};        // driverClutch(), for the hook: 0 = up, 1 = floored (0 in ikt's automatic)
bool g_gbxHooked = false;
// [assists] LaunchControl: while ikt's launch control holds the revs (staged with the brake and the throttle down),
// the drive is cut as in N (ikt writes its clutch as -5: disconnected). Refreshed by the script tick each tick
// (GetTickCount64 ms, 0 not holding); older than 150 ms (the script stopped) counts as not holding.
std::atomic<uint64_t> g_lcHoldAt{0};
std::atomic<float> g_lcRpmCap{0};  // the hold's rev cap (0.2 idle .. 1.0 limiter), for the throttle hook
bool lcHolding() {
    const uint64_t at = g_lcHoldAt.load(std::memory_order_relaxed);
    return at && GetTickCount64() - at <= 150;
}

// ikt's shift curve. Upshift: press 0..0.1, swap, jump to 0.8 and release to 0 by 1.0. Downshift: press 0..0.1,
// swap, hold open to 0.9, release 0.9..1.0.
float shiftPedal(bool up, float p) {
    if (p <= 0.1f) return p / 0.1f;
    if (up) return 0.8f * (1.0f - (p - 0.1f) / 0.9f);
    return p < 0.9f ? 1.0f : 1.0f - (p - 0.9f) / 0.1f;
}

// xmm1 throttle, xmm2 idle, xmm3 top (rad/s); stack: engine speed, a flag byte, then eight more floats. All passed
// through. The function reads 14 arguments (stack slots up to [rsp+0x208] in its body, 1.0.2.1): until 2026-12-15 only
// 8 were declared here, so args 9-14 reached the game as whatever lay in the hook's own frame, for every car. The
// game's automatic then never asked for 2nd (the controller, MT off, NPCs); MozaVI's own gearbox hid it on the wheel.
using GbxFn = uint64_t(__fastcall*)(uint64_t, float, float, float, float, uint64_t, float, float, float, float, float,
                                    float, float, float);
GbxFn g_gbxOrig = nullptr;

uint64_t __fastcall gbxHook(uint64_t gb, float throttle, float idle, float top, float engine, uint64_t flag, float a7,
                            float a8, float a9, float a10, float a11, float a12, float a13, float a14) {
    g_inHook.fetch_add(1);
    const bool mine = g_manual.load(std::memory_order_relaxed) && g_lock.load(std::memory_order_relaxed) >= 0 &&
                      gb == g_gearbox.load(std::memory_order_relaxed);
    int savedMax = 0, savedMin = 0, gear = 0;
    float clutch = -1;  // < 0: leave the game's clutch alone
    if (mine) {
        // Advance the shift (ikt's updateShifting), here at the physics rate.
        float pedal = 0;
        const uint64_t start = g_shiftStart.load(std::memory_order_relaxed);
        if (start) {
            const float p = static_cast<float>(nowMs() - start) / static_cast<float>(g_shiftLen.load());
            if (p >= 1.0f) {
                g_lock.store(g_next.load());
                g_shiftStart.store(0);
            } else {
                pedal = shiftPedal(g_shiftUp.load(), p);
                if (p > 0.1f && !g_shiftSwapped.exchange(true)) g_lock.store(g_next.load());
            }
            clutch = 1.0f - std::max(pedal, g_clutchIn.load(std::memory_order_relaxed));
        } else {
            // ikt: not shifting = the clutch pedal (none: fully engaged), the game's own clutch overridden
            clutch = 1.0f - g_clutchIn.load(std::memory_order_relaxed);
        }
        g_pedal.store(pedal, std::memory_order_relaxed);
        if (g_neutral.load(std::memory_order_relaxed) || lcHolding()) clutch = 0;  // launch control: as N (ikt)
        savedMax = rd<int>(gb + G_MAX), savedMin = rd<int>(gb + G_MIN);
        gear = g_lock.load(std::memory_order_relaxed);
        if (gear < savedMin) gear = savedMin;  // the game's (mission) limits win
        if (gear > savedMax) gear = savedMax;
        *reinterpret_cast<int*>(gb + G_MAX) = gear;
        *reinterpret_cast<int*>(gb + G_MIN) = gear;
        *reinterpret_cast<int*>(gb + G_ENGAGED) = gear;  // ikt: SetGearCurr / SetGearNext
        *reinterpret_cast<int*>(gb + G_WANTED) = gear;
        if (clutch >= 0) *reinterpret_cast<float*>(gb + G_CLUTCH) = *reinterpret_cast<float*>(gb + G_CLUTCH_TARGET) = clutch;
    }
    const uint64_t r = g_gbxOrig(gb, throttle, idle, top, engine, flag, a7, a8, a9, a10, a11, a12, a13, a14);
    if (mine) {
        *reinterpret_cast<int*>(gb + G_MAX) = savedMax;
        *reinterpret_cast<int*>(gb + G_MIN) = savedMin;
        *reinterpret_cast<int*>(gb + G_ENGAGED) = gear;
        *reinterpret_cast<int*>(gb + G_WANTED) = gear;
        if (clutch >= 0) *reinterpret_cast<float*>(gb + G_CLUTCH) = *reinterpret_cast<float*>(gb + G_CLUTCH_TARGET) = clutch;
        // Neutral: the clutch alone still drove the car (user, 2026-12-10). The update stores the effective ratio
        // (ratio[engaged] x +0x78) at +0x84 and sets it to 0 itself between reverse and a forward gear; the
        // drivetrain (0x144ec73e0 reads it) treats 0 as nothing connected. Same here while in N.
        // ikt: the total clutch (max of the pedal and the shift's) fully in also disconnects (its negative clutch), so
        // the same ratio-0 cut. FullClutchDisconnect 1: clutch here is already 1 - that max, so one test covers the
        // pedal and the downshift's hold; 2: the driver's pedal only.
        const int fcd = g_cfg.fullClutchDisconnect;
        const bool floored = (fcd == 1 && clutch >= 0 && clutch <= 0.01f) ||
                             (fcd == 2 && g_clutchIn.load(std::memory_order_relaxed) >= 0.99f);
        if (g_neutral.load(std::memory_order_relaxed) || floored || lcHolding())
            *reinterpret_cast<float*>(gb + G_EFF_RATIO) = 0.0f;
    }
    g_inHook.fetch_sub(1);
    return r;
}

// ---- ikt's ABS and TCS, per wheel at physics rate (the brake-pass hook) ------------------------------------------
// MozaVI port (local change): ikt writes GTA V's per-wheel brake pressure and power; GTA VI's equivalents are the
// wheel group records the brake pass builds each step, overwritten here after it returns (never added to).
using BrakeFn = void(__fastcall*)(uint64_t, float, float, float, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t, uint64_t, uint64_t);
BrakeFn g_brakeOrig = nullptr;
bool g_brakeHooked = false, g_brakeTried = false;
std::atomic<uint32_t> g_absHits{0}, g_tcsHits{0};
std::atomic<bool> g_handbrakeHeld{false};  // MozaVI's handbrake (the clutch paddle), from the script tick
// The player sits in the driver's seat (script tick). ikt's assists act only for the driver; a passenger's car (its
// wheels are still the player's wheels here) is left to its driver.
std::atomic<bool> g_playerDriving{false};

float mapf(float x, float x0, float x1, float y0, float y1) { return y0 + (x - x0) * (y1 - y0) / (x1 - x0); }

// ---- wheel commands from the script tick (port plan batch 2 items 5, 11, 12), applied per physics step in the same
// brake-pass hook: engine braking on the driven wheels ([engine] EngineBrakeMode=wheel), the engine lock ([engine]
// EngineLocking), and ikt's rolling-back rules with [pedals] IktPedalLogic (the burnout: the driven wheels' brake let
// off and their drive doubled; "just brake": a full brake). The tick refreshes them; a command older than 150 ms (the
// script stopped, the car left) is dropped.
std::atomic<float> g_cmdEngBrake{0}, g_cmdLock{0};  // 0..1: engine braking amount; lock amount (how far the clutch is up)
std::atomic<bool> g_cmdBurnout{false}, g_cmdFullBrake{false};
std::atomic<float> g_cmdHandbrake{0.0f};  // HandbrakeAnalog on the wheels: the pull 0..1 (0: the game's handbrake only)
std::atomic<uint64_t> g_cmdAt{0};  // GetTickCount64 ms of the last refresh
// TCSCutPath=hook: the throttle factor TCS wants (1 none), set by the brake pass, used by the throttle hook.
std::atomic<float> g_tcsCut{1.0f};
std::atomic<uint64_t> g_tcsCutAt{0};
bool g_thrHooked = false, g_thrTried = false;  // the throttle-shaping hook (below)

// ---- ESP, LSD and launch control (port plan batch 2 items 6-8) -----------------------------------------------------
// ESP's verdict comes from the script tick (it needs the body's velocity and yaw rate, which natives give there; ikt
// works it out each frame too) and is applied at each physics step here: an extra brake on single wheels, as a factor
// of the wheel's full brake. Older than 150 ms (the script stopped, the car left): dropped.
std::atomic<uint64_t> g_espAt{0};
std::atomic<int> g_espFrontSide{0}, g_espUnderSide{0};  // the wheel to brake: -1 left, 1 right, 0 none
std::atomic<float> g_espFrontAdd{0}, g_espRearAdd{0}, g_espUnderAdd{0};  // oversteer front / rear, understeer rear
std::atomic<uint32_t> g_espHits{0}, g_lsdHits{0};
std::atomic<uint32_t> g_espLetGo{0};  // physics steps ESC held off a wheel it was locking
// Launch control's "controlling" state (past 2.5 m/s after a staged launch), from the tick, stale after 150 ms.
std::atomic<uint64_t> g_lcControlAt{0};
// LSD's live state for the menu (ikt's LSD status): each axle's (left - right) / (left + right) wheel speed, and when
// the LSD last moved drive (GetTickCount64 ms).
std::atomic<float> g_lsdFdd{0}, g_lsdRdd{0};
std::atomic<uint64_t> g_lsdSeenAt{0}, g_lsdActiveAt{0};
// ---- ikt's adaptive AWD (port plan batch 3 item 2) -----------------------------------------------------------------
// From the script tick (as ESP's verdict, stale after 150 ms): the body's slide angle (ikt's oversteer angle, degrees)
// and, when ESC's understeer test passes, the steered wheels' slide past their grip (degrees; else 0).
std::atomic<float> g_awdOverDeg{0}, g_awdUnderDeg{0};
std::atomic<uint64_t> g_awdAngAt{0};
// What the brake pass did, for the menu and [debug] AWDInfo (ikt's AWD status and debug text): the state (an
// AwdState), the game's own front share this step, the base (the game's or the custom one), the share written, the
// transfer (0..1), its source (an AwdSrc) and when it was last seen (GetTickCount64 ms).
enum AwdState { AWD_NONE, AWD_OK, AWD_NOT_AWD, AWD_NOT_FOUR, AWD_NO_DRIVE };
enum AwdSrc { AWDS_NA, AWDS_TRACTION_R, AWDS_TRACTION_F, AWDS_OVERSTEER, AWDS_UNDERSTEER };
std::atomic<int> g_awdState{AWD_NONE}, g_awdSrc{AWDS_NA};
std::atomic<float> g_awdGame{0}, g_awdBase{0}, g_awdLive{0}, g_awdRatio{0};
std::atomic<uint64_t> g_awdSeenAt{0};

// A four-wheeled car's wheel as ikt counts them: 0 left front, 1 right front, 2 left rear, 3 right rear.
// Side from the flags (0x2 left: seen on the test car), axle from the bone (0x1e / 0x1f front, 0x20 / 0x21 rear),
// else the steered flag.
int wheelCorner(uint64_t w) {
    const uint64_t f = rd<uint64_t>(w + W_FLAGS);
    const int16_t bone = rd<int16_t>(w + W_BONE);
    const bool front = bone == 0x1e || bone == 0x1f ? true : bone == 0x20 || bone == 0x21 ? false : (f & 0x8) != 0;
    return (front ? 0 : 2) + ((f & 0x2) ? 0 : 1);
}

// The torque that just locks a wheel: its load x tyre radius (as TCS's brake clamp; the record's unit is taken to be
// N m, as there; not confirmed in game).
float lockTorque(uint64_t w) {
    const float r = rd<float>(w + W_RADIUS);
    return std::max(0.0f, rd<float>(w + W_LOAD)) * (r > 0.05f && r < 2.0f ? r : 0.35f);
}

// Each wheel group's full brake: the brake torque the game gives it at the full pedal, learnt while the driver brakes
// (fastPedals: the record's brake over the injected pedal), per car (g_brakeFullFor, the car's first wheel). 0 until
// learnt. ESC's brake is a share of it, as ikt's is a share of the car's own brake (2026-12-16).
float g_brakeFull[10] = {};
uint64_t g_brakeFullFor = 0;

struct WheelCmdResult {
    uint32_t held = 0;     // wheel groups braked by engine braking or the lock (ABS leaves them alone)
    bool burnout = false;  // ikt's induced burnout this step (ABS and TCS stand aside, as for the game's own)
};

WheelCmdResult wheelCommands(uint64_t ctx) {
    WheelCmdResult res;
    const uint64_t at = g_cmdAt.load(std::memory_order_relaxed);
    if (!at || GetTickCount64() - at > 150) return res;
    const float engBrake = g_cmdEngBrake.load(std::memory_order_relaxed), lock = g_cmdLock.load(std::memory_order_relaxed);
    const bool burnout = g_cmdBurnout.load(std::memory_order_relaxed);
    const bool fullBrake = g_cmdFullBrake.load(std::memory_order_relaxed);
    const float hbPull = g_cmdHandbrake.load(std::memory_order_relaxed);
    if (engBrake <= 0.0f && lock <= 0.0f && !burnout && !fullBrake && hbPull <= 0.0f) return res;
    const uint64_t sim = rd<uint64_t>(ctx + 0x10);
    if (sim < 0x10000) return res;
    const int nrec = rd<int>(sim + 0x6c4);
    if (nrec <= 0 || nrec > 10) return res;
    res.burnout = burnout;
    uint32_t doubled = 0;  // groups whose drive was doubled already (several wheels can share one)
    for (int i = 0; i < 6; ++i) {
        const uint64_t w = g_playerWheels[i].load(std::memory_order_relaxed);
        if (!w) break;
        const int idx = rd<int>(sim + 0x1320 + 4 * i);
        if (idx < 0 || idx >= nrec) continue;
        float* rec = reinterpret_cast<float*>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idx));
        float& drive = rec[0x2c / 4];
        float& brake = rec[0x38 / 4];
        const bool driven = (rd<uint64_t>(w + W_FLAGS) & 0x10) != 0;
        const bool loaded = rd<float>(w + W_COMPRESSION) > 0.0f;
        if (burnout) {
            // ikt (HandlePedalsGround, rolling back in gear with the throttle): the driven wheels get no brake and
            // twice the drive (ikt: 2 x the handling drive force; here 2 x the drive the game gives for the pedal,
            // which keeps the game's own sign); the other wheels keep the game's brake from the brake pedal (ikt: the
            // handling brake force x the pedal).
            if (driven) {
                brake = 0.0f;
                if (!(doubled & (1u << idx))) drive *= 2.0f, doubled |= 1u << idx;
            }
            continue;
        }
        if (!loaded) continue;
        float t = 0.0f;
        // ikt "just brake" rolling back (SetBrakeP 1.0): the full brake on every wheel.
        if (fullBrake) t = 1.2f * lockTorque(w);
        bool held = false;
        // HandbrakeAnalog: the handbrake wheels (+0x1198 bit 0x4) braked by the pull; ABS leaves them alone (a
        // mechanical handbrake has none).
        if (hbPull > 0.0f && (rd<uint64_t>(w + W_FLAGS) & 0x4)) {
            t = std::max(t, hbPull * g_cfg.handbrakeStrength * lockTorque(w));
            held = true;
        }
        if (driven) {
            // Engine braking (ikt functionEngBrake: power x input x rpm on the driven wheels) and the engine lock
            // (ikt functionEngLock: 60 x (1 - clutch), driven wheels only), as brake torque against the roll.
            const float e = std::max(engBrake, 1.5f * lock) * lockTorque(w);
            if (e > 0.0f) t = std::max(t, e), held = true;
        }
        if (t > 0.0f) {
            brake = -std::max(std::fabs(brake), t);
            if (held) res.held |= 1u << idx;
        }
    }
    return res;
}

// ikt's viscous LSD (GetLSD / GetLSDBrakes, [assists] LSD), per driven axle of a four-wheeled car, after the brake
// pass. ikt: the axle's (left - right) / (left + right) wheel speed, halved, x the handling's drive bias for that axle
// x Viscosity x the car's throttle x its clutch, is a negative brake on the slower wheel; nothing unless it passes
// 0.05 somewhere; only while the driveshaft turns forwards. GTA VI takes no negative brake, so the amount (x LSDScale,
// 1 = the wheel's full brake as TCS's) moves from the faster wheel's drive to the slower one's (at most all of the
// faster one's). The drive bias: GTA VI's handling field is not known, so the axle's share of the drive (ikt's GTA V
// handling keeps 1 for a two-wheel-drive axle and about 1 for each axle of an even four-wheel-drive split, so x 2 when
// both axles drive). act: false while another assist acted this step (ikt), so only the status is kept.
void wheelLsd(uint64_t sim, int nrec, const uint64_t* wheels, bool act, uint64_t now) {
    const Config& c = g_cfg;
    int idxOf[4] = {-1, -1, -1, -1};
    uint64_t wOf[4] = {};
    for (int i = 0; i < 4; ++i) {
        const int k = wheelCorner(wheels[i]);
        if (idxOf[k] >= 0) return;  // two wheels on one corner: not a car ikt's LSD knows
        idxOf[k] = rd<int>(sim + 0x1320 + 4 * i), wOf[k] = wheels[i];
        if (idxOf[k] < 0 || idxOf[k] >= nrec) return;
    }
    const uint64_t gb = g_gearbox.load(std::memory_order_relaxed), eng = g_engine.load(std::memory_order_relaxed);
    if (!gb || !eng || rd<int>(gb + G_ENGAGED) == rd<int>(gb + G_REVERSE)) return;  // ikt: the driveshaft forwards
    const float throttle = clampf(std::fabs(rd<float>(eng + E_THROTTLE)), 0.0f, 1.0f);
    const float clutch = clampf(rd<float>(gb + G_CLUTCH), 0.0f, 1.0f);  // 1 engaged, as ikt's
    auto recOf = [&](int k) { return reinterpret_cast<float*>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idxOf[k])); };
    // Each axle: both wheels driven, each with its own wheel group (else drive cannot move between them).
    bool axleOk[2];
    float axleDrive[2], total = 0.0f;
    for (int a = 0; a < 2; ++a) {
        const int l = 2 * a, r = l + 1;
        axleOk[a] = idxOf[l] != idxOf[r] && (rd<uint64_t>(wOf[l] + W_FLAGS) & 0x10) && (rd<uint64_t>(wOf[r] + W_FLAGS) & 0x10);
        axleDrive[a] = axleOk[a] ? std::fabs(recOf(l)[0x2c / 4]) + std::fabs(recOf(r)[0x2c / 4]) : 0.0f;
        total += axleDrive[a];
    }
    float diff[2] = {0, 0}, amount[2] = {0, 0};
    for (int a = 0; a < 2; ++a) {
        if (!axleOk[a] || total <= 0.0f) continue;
        const float sL = rd<float>(wOf[2 * a] + W_SPIN), sR = rd<float>(wOf[2 * a + 1] + W_SPIN);
        if (sL == 0.0f || sR == 0.0f || sL + sR <= 0.0f) continue;  // ikt: 0 with a wheel stopped
        const float bias = axleOk[0] && axleOk[1] ? 2.0f * axleDrive[a] / total : 1.0f;
        diff[a] = (sL - sR) / (sL + sR);
        amount[a] = std::fabs(diff[a]) / 2.0f * bias * c.lsdViscosity * throttle * clutch;
    }
    g_lsdFdd.store(diff[0], std::memory_order_relaxed), g_lsdRdd.store(diff[1], std::memory_order_relaxed);
    g_lsdSeenAt.store(now, std::memory_order_relaxed);
    if (!act || std::max(amount[0], amount[1]) <= 0.05f) return;  // ikt: in use only past 0.05
    bool moved = false;
    for (int a = 0; a < 2; ++a) {
        if (amount[a] <= 0.0f) continue;
        const int slow = diff[a] > 0.0f ? 2 * a + 1 : 2 * a, fast = slow ^ 1;
        float& dFast = recOf(fast)[0x2c / 4];
        float& dSlow = recOf(slow)[0x2c / 4];
        if (dFast == 0.0f) continue;
        const float s = dFast > 0.0f ? 1.0f : -1.0f;
        const float t = std::min(amount[a] * c.lsdScale * 1.2f * lockTorque(wOf[slow]), std::fabs(dFast));
        if (t <= 0.0f) continue;
        dFast -= s * t, dSlow += s * t;
        moved = true;
    }
    if (moved) g_lsdActiveAt.store(now, std::memory_order_relaxed), g_lsdHits.fetch_add(1, std::memory_order_relaxed);
}

// ikt's adaptive AWD (AWD::Update, [assists] AWD), per physics step after the brake pass and before the other assists
// (ikt: its new bias feeds the game's drive, which its TCS, ESP and LSD then act on). ikt writes a new front / rear
// drive bias into the car's handling for the game's next step; GTA VI's drive bias field is not known, so the drive
// the brake pass just gave the wheel groups (rec+0x2c) is shared out again between the axles here instead: the total
// kept (ikt's bias pair always sums to 2, so its total drive stays too), each axle's part split between its wheel
// groups as the game split it. The game's own split is measured from that drive each step (ikt: the handling's
// original fDriveBiasFront); the writes do not feed back, as the brake pass rebuilds the records every step.
// ikt: four wheels, and drive on both axles (its original front bias strictly between 0 and 1), else nothing.
// Transfer (ikt GetTractionTransfer / GetOversteerTransfer / GetUndersteerTransfer): each a 0..1 ratio x the car's
// throttle; the largest wins (the first on a tie, as ikt's max_element) and moves the front share from the base
// towards AWDBiasAtMaxTransfer by it. No transfer: the base (the game's split, or the custom one).
void wheelAwd(uint64_t sim, int nrec, uint64_t now) {
    const Config& c = g_cfg;
    auto status = [&](int st) {
        g_awdState.store(st, std::memory_order_relaxed), g_awdSeenAt.store(now, std::memory_order_relaxed);
        if (st != AWD_OK) g_awdRatio.store(0.0f, std::memory_order_relaxed), g_awdSrc.store(AWDS_NA, std::memory_order_relaxed);
    };
    uint64_t wheels[6];
    int nw = 0;
    for (int i = 0; i < 6; ++i) {
        wheels[i] = g_playerWheels[i].load(std::memory_order_relaxed);
        if (!wheels[i]) break;
        nw = i + 1;
    }
    if (nw != 4) return status(AWD_NOT_FOUR);
    int idxOf[4] = {-1, -1, -1, -1};
    uint64_t wOf[4] = {};
    bool allDriven = true;
    for (int i = 0; i < 4; ++i) {
        const int k = wheelCorner(wheels[i]);
        if (idxOf[k] >= 0) return status(AWD_NOT_FOUR);  // two wheels on one corner
        idxOf[k] = rd<int>(sim + 0x1320 + 4 * i), wOf[k] = wheels[i];
        if (idxOf[k] < 0 || idxOf[k] >= nrec) return status(AWD_NOT_FOUR);
        allDriven &= (rd<uint64_t>(wheels[i] + W_FLAGS) & 0x10) != 0;
    }
    if (!allDriven) return status(AWD_NOT_AWD);  // ikt: full FWD or RWD is not for it
    // A wheel group shared by a front and a rear wheel: drive cannot move between the axles.
    for (int f = 0; f < 2; ++f)
        for (int r = 2; r < 4; ++r)
            if (idxOf[f] == idxOf[r]) return status(AWD_NOT_FOUR);
    auto drv = [&](int k) -> float& { return reinterpret_cast<float*>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idxOf[k]))[0x2c / 4]; };
    auto axle = [&](int a) { return idxOf[2 * a] == idxOf[2 * a + 1] ? drv(2 * a) : drv(2 * a) + drv(2 * a + 1); };
    const float dF = axle(0), dR = axle(1), total = dF + dR;
    // No drive this step (off the throttle, N, launch control's hold), or the axles pulling against each other.
    if (std::fabs(total) < 0.1f || dF * dR < 0.0f) return status(AWD_NO_DRIVE);
    const float game = dF / total;
    if (game <= 0.0f || game >= 1.0f) return status(AWD_NO_DRIVE);  // all on one axle this step (ikt: unsupported)
    const float base = c.awdUseCustomBias ? c.awdCustomBias : game;
    const float biasMax = c.awdBiasAtMax;
    const uint64_t eng = g_engine.load(std::memory_order_relaxed);
    const float throttle = eng ? clampf(std::fabs(rd<float>(eng + E_THROTTLE)), 0.0f, 1.0f) : 0.0f;  // ikt GetThrottle
    // ikt GetTyreSpeeds: each wheel's spin x its radius, m/s (forwards positive, as the LSD's).
    float ts[4];
    for (int k = 0; k < 4; ++k) {
        const float r = rd<float>(wOf[k] + W_RADIUS);
        ts[k] = rd<float>(wOf[k] + W_SPIN) * (r > 0.05f && r < 2.0f ? r : 0.35f);
    }
    float ratio = 0.0f, bias = base;
    int src = AWDS_NA;
    auto consider = [&](float r, float b, int s) {
        if (r > ratio) ratio = r, bias = b, src = s;
    };
    if (c.awdTraction) {
        // ikt: the strong (more driven) axle's faster wheel against the weak axle's mean speed, above 1 m/s.
        const float tlMin = c.awdTlMin, tlMax = std::max(c.awdTlMax, c.awdTlMin + 0.01f);
        const float avgF = (ts[0] + ts[1]) / 2.0f, avgR = (ts[2] + ts[3]) / 2.0f;
        const float maxF = std::max(ts[0], ts[1]), maxR = std::max(ts[2], ts[3]);
        if (base < 0.5f && avgF > 1.0f && maxR > avgF * tlMin) {
            const float r = clampf(mapf(maxR, avgF * tlMin, avgF * tlMax, 0.0f, 1.0f) * throttle, 0.0f, 1.0f);
            consider(r, clampf(mapf(r, 0.0f, 1.0f, base, biasMax), 0.0f, biasMax), AWDS_TRACTION_R);
        } else if (base > 0.5f && avgR > 1.0f && maxF > avgR * tlMin) {
            const float r = clampf(mapf(maxF, avgR * tlMin, avgR * tlMax, 0.0f, 1.0f) * throttle, 0.0f, 1.0f);
            consider(r, clampf(mapf(r, 0.0f, 1.0f, base, biasMax), biasMax, 1.0f), AWDS_TRACTION_F);
        }
    }
    const uint64_t angAt = g_awdAngAt.load(std::memory_order_relaxed);
    const bool angFresh = angAt && now - angAt <= 150;
    if (c.awdOversteer && angFresh) {
        // ikt: the slide angle past AWDOversteerMin while the driven wheels turn forwards faster than 1 m/s (its
        // mDiffSpeed, their mean tyre speed).
        const float deg = g_awdOverDeg.load(std::memory_order_relaxed);
        if (deg > c.awdOsMin && (ts[0] + ts[1] + ts[2] + ts[3]) / 4.0f > 1.0f) {
            const float r = clampf(mapf(deg, c.awdOsMin, std::max(c.awdOsMax, c.awdOsMin + 0.1f), 0.0f, 1.0f) * throttle, 0.0f, 1.0f);
            consider(r, clampf(mapf(r, 0.0f, 1.0f, base, biasMax), 0.0f, 1.0f), AWDS_OVERSTEER);
        }
    }
    if (c.awdUndersteer && angFresh) {
        // ikt: ESC's understeer test passed (its angle, above 5 m/s), and the angle past AWDUndersteerMin. ikt compares
        // the signed angle, so only one steering direction counts there; MozaVI's angle is its size (as its ESC's).
        const float deg = g_awdUnderDeg.load(std::memory_order_relaxed);
        if (deg > c.awdUsMin) {
            const float r = clampf(mapf(deg, c.awdUsMin, std::max(c.awdUsMax, c.awdUsMin + 0.1f), 0.0f, 1.0f) * throttle, 0.0f, 1.0f);
            consider(r, clampf(mapf(r, 0.0f, 1.0f, base, biasMax), 0.0f, 1.0f), AWDS_UNDERSTEER);
        }
    }
    g_awdGame.store(game, std::memory_order_relaxed), g_awdBase.store(base, std::memory_order_relaxed);
    g_awdLive.store(bias, std::memory_order_relaxed), g_awdRatio.store(ratio, std::memory_order_relaxed);
    g_awdSrc.store(src, std::memory_order_relaxed);
    status(AWD_OK);
    if (std::fabs(bias - game) < 1e-4f) return;
    // Share the total out: each axle's part, split between its wheel groups as the game had it.
    const float want[2] = {total * bias, total * (1.0f - bias)};
    for (int a = 0; a < 2; ++a) {
        float& dl = drv(2 * a);
        if (idxOf[2 * a] == idxOf[2 * a + 1]) {
            dl = want[a];
            continue;
        }
        float& dr = drv(2 * a + 1);
        const float sum = dl + dr;
        const float shareL = dl * dr >= 0.0f && std::fabs(sum) > 1e-6f ? dl / sum : 0.5f;
        dl = want[a] * shareL, dr = want[a] * (1.0f - shareL);
    }
}

void wheelAssists(uint64_t ctx, const WheelCmdResult& cmd) {
    const Config& c = g_cfg;
    // TCSCutPath=hook: a step that sets no cut drops the last one at once (thrPost would apply it for 100 ms more).
    const auto noHookCut = [] { g_tcsCutAt.store(0, std::memory_order_relaxed); };
    const uint64_t sim = rd<uint64_t>(ctx + 0x10);
    if (sim < 0x10000) return noHookCut();
    const int nrec = rd<int>(sim + 0x6c4);
    if (nrec <= 0 || nrec > 10) return noHookCut();
    uint64_t wheels[6];
    int nw = 0;
    bool nativeAbs = false, burnout = false;
    for (int i = 0; i < 6; ++i) {
        wheels[i] = g_playerWheels[i].load(std::memory_order_relaxed);
        if (!wheels[i]) break;
        nw = i + 1;
        nativeAbs |= (rd<uint64_t>(wheels[i] + W_FLAGS) & WF_NATIVE_ABS) != 0;
        burnout |= (rd<uint32_t>(wheels[i] + W_RUNFLAGS) & 0xC) != 0;
    }
    if (!nw) return noHookCut();
    const bool handbrake = g_handbrakeHeld.load(std::memory_order_relaxed);
    // ikt GetABS / GetTCS: both stand aside while the handbrake is pulled or the car is in a burnout (a locked rear on
    // the handbrake is wanted, not a skid to release). ikt's own induced burnout (IktPedalLogic rolling back) as well.
    burnout |= cmd.burnout;
    const uint64_t now = GetTickCount64();
    // Launch control past 2.5 m/s (ikt "controlling"): its own slip range cuts the power, and TCS's verdict is set
    // aside meanwhile (ikt: launch control overrides traction control).
    const uint64_t lcAt = g_lcControlAt.load(std::memory_order_relaxed);
    const bool lcOn = c.launchControl && lcAt && now - lcAt <= 150;
    const bool absOn = c.abs && !(c.absFilter && nativeAbs) && !burnout && !handbrake;
    const bool tcsOn = c.tcs && !burnout && !handbrake && !lcOn;
    // TCSCutPath=hook (ikt cuts the car's throttle): the cut goes to the throttle hook instead of the wheels' drive.
    // 1 (no cut) unless pass 1 below finds one. Launch control's cut goes the same way.
    const bool tcsHookCut = tcsOn && c.tcsMode == 1 && c.tcsCutPath == 1 && g_thrHooked;
    const bool lcHookCut = lcOn && c.tcsCutPath == 1 && g_thrHooked;
    // Neither (the handbrake pulled, a burnout, launch control ended): no cut from this step on, not the stale one.
    if (tcsHookCut || lcHookCut)
        g_tcsCut.store(1.0f, std::memory_order_relaxed), g_tcsCutAt.store(now, std::memory_order_relaxed);
    else
        noHookCut();
    // ESP (ikt GetESPBrakes): the tick's verdict, on a four-wheeled car (ikt).
    const uint64_t espAt = g_espAt.load(std::memory_order_relaxed);
    const bool espOn = c.esp && nw == 4 && espAt && now - espAt <= 150;
    const int espFront = espOn ? g_espFrontSide.load(std::memory_order_relaxed) : 0;
    const int espUnder = espOn ? g_espUnderSide.load(std::memory_order_relaxed) : 0;
    const float espFrontAdd = g_espFrontAdd.load(std::memory_order_relaxed);
    const float espRearAdd = g_espRearAdd.load(std::memory_order_relaxed);
    const float espUnderAdd = g_espUnderAdd.load(std::memory_order_relaxed);
    bool espActed = false, absActed = false, tcsActed = false;  // for the LSD below (ikt: only when none acts)
    uint32_t espDone = 0;  // wheel groups given ESP's brake (several wheels can share one)
    // Launch control's cut (ikt GetTCS, with LaunchControl's slip range): the slip ratios (tyre speed / road speed) of
    // the driven, loaded, powered wheels past the lower of TCSSlipMin and LaunchControlSlipMin are added up; ikt divides
    // by their number only when one is past TCSSlipMin (and not on the handbrake or in a burnout), else uses the sum
    // (LaunchControlIktSum); 0: always the average. The power falls from 1 at LaunchControlSlipMin to 0 at ...SlipMax.
    float lcCut = 1.0f;
    if (lcOn) {
        const float minLoss = std::min(c.tcsSlipMin, c.lcSlipMin);
        float sum = 0;
        int n = 0;
        bool loss = false;
        for (int i = 0; i < nw; ++i) {
            const int idx = rd<int>(sim + 0x1320 + 4 * i);
            if (idx < 0 || idx >= nrec) continue;
            const float drive = rd<float>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idx) + 0x2c);
            if (!(rd<uint64_t>(wheels[i] + W_FLAGS) & 0x10) || std::fabs(drive) <= 0.1f ||
                rd<float>(wheels[i] + W_COMPRESSION) <= 0.0f)
                continue;
            const float ratio = 1.0f + rd<float>(wheels[i] + W_SLIP);
            if (ratio > c.tcsSlipMin) loss = true;
            if (ratio > minLoss) sum += ratio, ++n;
        }
        if (handbrake || burnout) loss = false;
        const float avg = n == 0 ? 0.0f : c.lcIktSum && !loss ? sum : sum / n;
        lcCut = clampf(mapf(avg, c.lcSlipMin, std::max(c.lcSlipMax, c.lcSlipMin + 0.05f), 1.0f, 0.0f), 0.0f, 1.0f);
    }
    // TCSBrakeAllWheels (ikt GetTCS / GetTCSBrakes): ikt's traction loss is judged on the driven, loaded, powered
    // wheels only, but once there is one, every loaded wheel spinning past TCSSlipMin is braked.
    bool tractionLoss = false;
    if (tcsOn && c.tcsMode == 0 && c.tcsBrakeAllWheels) {
        for (int i = 0; i < nw && !tractionLoss; ++i) {
            const int idx = rd<int>(sim + 0x1320 + 4 * i);
            if (idx < 0 || idx >= nrec) continue;
            const float drive = rd<float>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idx) + 0x2c);
            const float sl = rd<float>(wheels[i] + W_SLIP), slD0 = drive < 0.0f ? -sl : sl;  // along the drive
            const float vl = std::fabs(rd<float>(wheels[i] + W_VLONG));
            const float slD = c.tcsLowSpeed > 0.3f ? slD0 * std::max(0.3f, vl) / std::max(vl, c.tcsLowSpeed) : slD0;
            tractionLoss = (rd<uint64_t>(wheels[i] + W_FLAGS) & 0x10) && std::fabs(drive) > 0.1f &&
                           rd<float>(wheels[i] + W_COMPRESSION) > 0.0f && 1.0f + slD > c.tcsSlipMin;
        }
    }
    // TCS throttle mode: the average slip of the driven, loaded wheels that are spinning up.
    float slipSum = 0;
    int slipN = 0;
    uint32_t scaled = 0;  // wheel groups already cut (several wheels can share one)
    for (int pass = 0; pass < 2; ++pass) {
        float cut = 1.0f;
        if (pass == 1 && lcOn) {
            if (lcCut >= 1.0f) break;
            cut = lcCut;
            if (lcHookCut) {
                g_tcsCut.store(cut, std::memory_order_relaxed);
                break;
            }
        } else if (pass == 1) {
            if (!(tcsOn && c.tcsMode == 1 && slipN > 0)) break;
            const float avg = 1.0f + slipSum / slipN;  // ikt's ratio: tyre speed / road speed
            if (avg <= c.tcsSlipMin) break;
            cut = clampf(mapf(avg, c.tcsSlipMin, std::max(c.tcsSlipMax, c.tcsSlipMin + 0.05f), 1.0f, 0.0f), 0.0f, 1.0f);
            g_tcsHits.fetch_add(1, std::memory_order_relaxed);
            tcsActed = true;
            if (tcsHookCut) {
                g_tcsCut.store(cut, std::memory_order_relaxed);
                break;
            }
        }
        for (int i = 0; i < nw; ++i) {
            const uint64_t w = wheels[i];
            const int idx = rd<int>(sim + 0x1320 + 4 * i);
            if (idx < 0 || idx >= nrec) continue;
            float* rec = reinterpret_cast<float*>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idx));
            float& drive = rec[0x2c / 4];
            float& brake = rec[0x38 / 4];
            const uint64_t flags = rd<uint64_t>(w + W_FLAGS);
            const bool loaded = rd<float>(w + W_COMPRESSION) > 0.0f;
            const float vLong = rd<float>(w + W_VLONG), spin = rd<float>(w + W_SPIN), slip = rd<float>(w + W_SLIP);
            const bool driven = (flags & 0x10) && std::fabs(drive) > 0.1f;
            // W_SLIP counts the tyre moving forward over the road as positive, whichever way the car goes (sign
            // review, 2026-12-16): the lock tests read it along the way the wheel rolls (-1 = locked, also in
            // reverse), TCS along the way the drive pushes (> 0 = spinning up, also in R).
            const float slipRoll = vLong < 0.0f ? -slip : slip;
            const float slipDrive = std::fabs(drive) > 0.1f ? (drive < 0.0f ? -slip : slip) : slipRoll;
            // TCS's slip: TCSLowSpeed as the least road speed (W_SLIP's floor is 0.3 m/s).
            const float slipTcs = c.tcsLowSpeed > 0.3f
                                      ? slipDrive * std::max(0.3f, std::fabs(vLong)) / std::max(std::fabs(vLong), c.tcsLowSpeed)
                                      : slipDrive;
            if (pass == 1) {
                if (driven && loaded && !(scaled & (1u << idx))) drive *= cut, scaled |= 1u << idx;
                continue;
            }
            // ESP (ikt GetESPBrakes): its extra brake on top of the pedal's, as a share of the wheel's full brake: the
            // brake the game gives it at the full pedal (g_brakeFull, learnt when the driver brakes; ikt: a share of
            // the car's own brake), until learnt the torque that just locks it. First, so ABS can still let a locking
            // wheel go and TCS's brake wins where larger (ikt: ESP, then the larger of it and TCS's, then the smaller
            // of that and ABS's).
            // 2026-12-16: ikt's ESP goes in before GTA V's own ABS; here the game's ABS has already run, so a wheel
            // ESP is locking (stopped, or under 5% of the road speed, loaded, above 1 m/s) gets no ESP brake this
            // step, whatever the ABS settings (it locked the inside front at 83 km/h in a drive: user, 2026-12-16).
            if (espOn && !(espDone & (1u << idx))) {
                const int k = wheelCorner(w);
                const int side = k & 1 ? 1 : -1;  // ikt: the left wheel when its angle is below 0, the right above
                float add = 0.0f;
                if (k < 2 && espFront == side) add += espFrontAdd;
                if (k >= 2 && espFront == side) add += espRearAdd;
                if (k >= 2 && espUnder == side) add += espUnderAdd;
                if (add > 0.0f) {
                    // 2026-12-17 (not in ikt): ESC brakes a wheel only while it still grips. Past 10% slip under
                    // braking its brake fades, and from 25% none, as a real ESC keeps the braked wheel rolling (the
                    // log: the front right at 5 m/s on a 23 m/s road, 77% slip, under full ESC brake at full
                    // throttle, and the car spun; the old test let go only past 95%).
                    if (loaded && std::fabs(vLong) > 1.0f && slipRoll < -0.10f)
                        add *= clampf(mapf(slipRoll, -0.10f, -0.25f, 1.0f, 0.0f), 0.0f, 1.0f);
                    const bool locking =
                        loaded && std::fabs(vLong) > 1.0f &&
                        (std::fabs(spin) < 1e-3f || slipRoll < -0.95f || add <= 0.0f);
                    const uint64_t w0 = g_playerWheel0.load(std::memory_order_relaxed);
                    const float full = g_brakeFullFor == w0 && idx < 10 && g_brakeFull[idx] > 0.0f
                                           ? g_brakeFull[idx]
                                           : lockTorque(w);
                    if (!locking) brake = -(std::fabs(brake) + add * full);
                    else g_espLetGo.fetch_add(1, std::memory_order_relaxed);
                    espDone |= 1u << idx, espActed = true;
                    g_espHits.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // ABS (ikt): a locked, loaded, braked wheel has its brake let off this step; it spins up and locks again
            // on its own, so it pulses at physics rate. Above 1 m/s only (the game's stop-hold lives in the brake).
            // ABSNearLock: a wheel all but stopped (under 5% of the road speed) counts too; ikt: stopped only.
            // Not a wheel held by engine braking or the engine lock above (ikt writes those as wheel power, which its
            // ABS does not release).
            if (absOn && brake < 0.0f && loaded && std::fabs(vLong) > 1.0f && !(cmd.held & (1u << idx)) &&
                (std::fabs(spin) < 1e-3f || (c.absNearLock && slipRoll < -0.95f))) {
                brake = 0.0f;
                g_absHits.fetch_add(1, std::memory_order_relaxed);
                absActed = true;
                continue;
            }
            if (!tcsOn || !loaded || slipDrive <= 0.0f) continue;
            if (!driven && !(tractionLoss && c.tcsMode == 0)) continue;  // TCSBrakeAllWheels: any wheel, in brake mode
            if (c.tcsMode == 1) {
                slipSum += slipTcs, ++slipN;
            } else if (1.0f + slipTcs > c.tcsSlipMin) {
                // TCS brake mode (ikt): brake the spinning wheel, up to the torque that locks it (load x radius).
                const float r = rd<float>(w + W_RADIUS);
                const float tmax = rd<float>(w + W_LOAD) * (r > 0.05f && r < 2.0f ? r : 0.35f) * 1.2f * c.tcsBrakeMult;
                const float hi = std::max(c.tcsSlipMax, c.tcsSlipMin + 0.05f);
                // ikt GetTCSBrakes: clamped to the full brake power (was 2x here).
                const float t = clampf(mapf(1.0f + slipTcs, c.tcsSlipMin, hi, 0.0f, tmax), 0.0f, tmax);
                brake = -std::max(std::fabs(brake), t);
                g_tcsHits.fetch_add(1, std::memory_order_relaxed);
                tcsActed = true;
            }
        }
    }
    // LSD (ikt GetLSD / GetLSDBrakes, [assists] LSD): four wheels, not on the handbrake or in a burnout, and only on a
    // step where ESC, TCS and ABS did nothing (ikt: the assists' brakes win over it).
    if (c.lsd && nw == 4 && !handbrake && !burnout) wheelLsd(sim, nrec, wheels, !(espActed || absActed || tcsActed), now);
}

// Lock log (2026-12-16, diagnostic; user: the car slows hard at full throttle with a wheel locked). Per brake pass on
// the player's car: each wheel group's brake as the game left it, after MozaVI's wheel commands and after the
// assists. The first locked, loaded wheel under throttle (spin x radius under 30% of its road speed, above 3 m/s) is
// kept for lockDiagTick to log.
struct LockDiag {
    std::atomic<uint32_t> n{0};
    std::atomic<int> corner{-1};
    std::atomic<float> vLong{0}, tyre{0}, brGame{0}, brCmd{0}, brOut{0}, drive{0}, thr{0};
    std::atomic<uint32_t> held{0}, esp{0}, abs{0}, tcs{0}, hb{0}, awd{0};
} g_ld;
float g_ldBr[2][10] = {};
void lockDiagSnap(uint64_t ctx, int stage) {  // stage 0: after the game, 1: after MozaVI's commands
    const uint64_t sim = rd<uint64_t>(ctx + 0x10);
    const int nrec = sim >= 0x10000 ? rd<int>(sim + 0x6c4) : 0;
    for (int r = 0; r < nrec && r < 10; ++r) g_ldBr[stage][r] = rd<float>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(r) + 0x38);
}
void lockDiagCheck(uint64_t ctx, const WheelCmdResult& cmd, uint32_t esp0, uint32_t abs0, uint32_t tcs0) {
    const uint64_t sim = rd<uint64_t>(ctx + 0x10);
    const int nrec = sim >= 0x10000 ? rd<int>(sim + 0x6c4) : 0;
    const uint64_t eng = g_engine.load(std::memory_order_relaxed);  // the game's throttle on the engine
    const float thr = eng ? std::fabs(rd<float>(eng + E_THROTTLE)) : 0.0f;
    if (nrec <= 0 || nrec > 10 || thr < 0.5f) return;
    for (int i = 0; i < 6; ++i) {
        const uint64_t w = g_playerWheels[i].load(std::memory_order_relaxed);
        if (!w) break;
        const int idx = rd<int>(sim + 0x1320 + 4 * i);
        if (idx < 0 || idx >= nrec) continue;
        const float v = rd<float>(w + W_VLONG), r = rd<float>(w + W_RADIUS);
        const float tyre = rd<float>(w + W_SPIN) * (r > 0.05f && r < 2.0f ? r : 0.35f);
        if (rd<float>(w + W_COMPRESSION) <= 0.0f || std::fabs(v) < 3.0f || std::fabs(tyre) > 0.3f * std::fabs(v)) continue;
        g_ld.n.fetch_add(1, std::memory_order_relaxed);
        if (g_ld.corner.load(std::memory_order_relaxed) >= 0) return;  // the first of this log period
        const float* rec = reinterpret_cast<const float*>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idx));
        g_ld.vLong = v, g_ld.tyre = tyre, g_ld.brGame = g_ldBr[0][idx], g_ld.brCmd = g_ldBr[1][idx];
        g_ld.brOut = rec[0x38 / 4], g_ld.drive = rec[0x2c / 4], g_ld.thr = thr, g_ld.held = cmd.held;
        g_ld.esp = g_espHits.load() - esp0, g_ld.abs = g_absHits.load() - abs0, g_ld.tcs = g_tcsHits.load() - tcs0;
        g_ld.hb = g_handbrakeHeld.load(std::memory_order_relaxed) ? 1u : 0u;
        g_ld.awd = (rd<uint32_t>(w + W_RUNFLAGS) & 0xC) ? 1u : 0u;  // reused: the game's burnout flags on this wheel
        g_ld.corner = wheelCorner(w);
        return;
    }
}
// [pedals] FastPedals (2026-12-16): the pedals reach the game as controls once per script tick (~19 Hz; bridge mode
// smooths them over a few ticks on top), so a press or a lift took 50-150 ms to reach the wheels. Here, at every
// physics step, the wheels' drive and brake are scaled by the newest pedal (direct channel, shaped as the tick shapes
// it, without the per-tick smoothing) over the pedal the tick injected, so the game's own pedal curve, brake bias and
// native ABS stay in, and MozaVI's commands and assists (after this) act on the result. Only while the tick says the
// injected pedal is the plain pedal (no cruise, limiter, cut, swap, reverse request, creep, engine braking...) and not
// during a shift. The throttle can only be eased or raised (up to 1.5 x) while some is on: a press from nothing waits
// for the tick. The brake can also start from nothing when driving forward, with each wheel group's brake per unit of
// pedal learnt while braking.
void ffbFastSend();  // [ffb] FastPacket (below readGameTyre)
// An electric car's power for the dash (2026-12-16): each physics step, the driven wheels' drive torque x their spin
// (motor power) and, above 1 m/s, the brakes' torque x spin (what regen would recover), in the record's units; the
// tick scales them by the car's peak. g_evPowerOn: the player's car is electric.
std::atomic<bool> g_evPowerOn{false};
std::atomic<float> g_evDrivePow{0.0f}, g_evBrakePow{0.0f};
void evPowerSample(uint64_t ctx) {
    if (!g_evPowerOn.load(std::memory_order_relaxed)) return;
    const uint64_t sim = rd<uint64_t>(ctx + 0x10);
    const int nrec = sim >= 0x10000 ? rd<int>(sim + 0x6c4) : 0;
    if (nrec <= 0 || nrec > 10) return;
    float drive = 0, brake = 0;
    for (int i = 0; i < 6; ++i) {
        const uintptr_t wp = g_playerWheels[i].load(std::memory_order_relaxed);
        if (!wp) break;
        const int idx = rd<int>(sim + 0x1320 + 4 * i);
        if (idx < 0 || idx >= nrec) continue;
        const uint64_t rec = sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idx);
        const float spin = std::fabs(rd<float>(wp + W_SPIN)), d = rd<float>(rec + 0x2c), b = rd<float>(rec + 0x38);
        if (!std::isfinite(spin) || !std::isfinite(d) || !std::isfinite(b)) continue;
        // Drive pushing the way the wheel turns (also in R, where both are negative; sign review, 2026-12-16).
        drive += std::max(0.0f, d * rd<float>(wp + W_SPIN));
        if (b < 0.0f && std::fabs(rd<float>(wp + W_VLONG)) > 1.0f) brake += -b * spin;
    }
    g_evDrivePow.store(drive, std::memory_order_relaxed), g_evBrakePow.store(brake, std::memory_order_relaxed);
}
float fastShape(float x, bool brake) {
    const Config& c = g_cfg;
    if (c.pedalMode == 1) {
        const float v = std::pow(clampf(x, 0.0f, 1.0f), brake ? c.brakeGamma : c.throttleGamma);
        const float adz = brake ? c.brakeAdz : c.throttleAdz;
        return v > 0.01f ? adz + (1.0f - adz) * v : 0.0f;
    }
    return brake ? softPedal(x, 0.88f) * 0.9f : softPedal(x, 0.82f) * 0.95f;
}
void fastPedals(uint64_t ctx) {
    float (&brakePerPedal)[10] = g_brakeFull;
    const uint64_t w0 = g_playerWheel0.load(std::memory_order_relaxed);
    if (g_brakeFullFor != w0) g_brakeFullFor = w0, std::fill(std::begin(brakePerPedal), std::end(brakePerPedal), 0.0f);
    if (!g_cfg.fastPedals || !g_fp.have.load(std::memory_order_relaxed)) return;
    const uint64_t at = g_fp.tickAt.load(std::memory_order_relaxed);
    if (!at || GetTickCount64() - at > 150 || g_shiftStart.load(std::memory_order_relaxed)) return;
    float rim;
    if (!fastRim(&rim)) return;  // polls the channel; false when nothing came in 100 ms
    const float tT = g_fp.thrTick.load(std::memory_order_relaxed), tB = g_fp.brkTick.load(std::memory_order_relaxed);
    const float ft = fastShape(g_fp.thr.load(std::memory_order_relaxed), false);
    const float fb = fastShape(g_fp.brk.load(std::memory_order_relaxed), true);
    const float thrRatio = tT >= 0.05f ? clampf(ft / tT, 0.0f, std::min(1.5f, 1.0f / tT)) : -1.0f;
    const float brkRatio = tB >= 0.02f ? clampf(fb / tB, 0.0f, std::min(2.0f, 1.0f / tB)) : -1.0f;
    const bool onset = brkRatio < 0.0f && tB >= 0.0f && fb > 0.02f && g_fp.brkOnset.load(std::memory_order_relaxed);
    if (thrRatio < 0.0f && brkRatio < 0.0f && !onset) return;
    const uint64_t sim = rd<uint64_t>(ctx + 0x10);
    if (sim < 0x10000) return;
    const int nrec = rd<int>(sim + 0x6c4);
    if (nrec <= 0 || nrec > 10) return;
    uint32_t done = 0;  // several wheels can share a record
    bool thrUsed = false, brkUsed = false, onsetUsed = false;
    for (int i = 0; i < 6; ++i) {
        const uint64_t w = g_playerWheels[i].load(std::memory_order_relaxed);
        if (!w) break;
        const int idx = rd<int>(sim + 0x1320 + 4 * i);
        if (idx < 0 || idx >= nrec || (done & (1u << idx))) continue;
        done |= 1u << idx;
        float* rec = reinterpret_cast<float*>(sim + 0x6d0 + 0x70 * static_cast<uint64_t>(idx));
        float& drive = rec[0x2c / 4];
        float& brake = rec[0x38 / 4];
        if (!std::isfinite(drive) || !std::isfinite(brake)) continue;
        if (thrRatio >= 0.0f && drive > 0.0f) drive *= thrRatio, thrUsed = true;
        if (brkRatio >= 0.0f) {
            // The record holds the brake as a negative torque (wheelCommands: -max(|brake|, t)).
            if (tB > 0.15f && brake < 0.0f) {
                float& k = brakePerPedal[idx];
                const float now = -brake / tB;
                k = k > 0.0f ? k + (now - k) * 0.1f : now;
            }
            brake *= brkRatio, brkUsed = true;
        } else if (onset && brakePerPedal[idx] > 0.0f) {
            brake = -std::max(std::fabs(brake), brakePerPedal[idx] * fb), onsetUsed = true;
        }
    }
    if (thrUsed) g_fp.thrSteps.fetch_add(1, std::memory_order_relaxed);
    if (brkUsed) g_fp.brkSteps.fetch_add(1, std::memory_order_relaxed);
    if (onsetUsed) g_fp.onsets.fetch_add(1, std::memory_order_relaxed);
}

void __fastcall brakeHook(uint64_t ctx, float a, float b, float d, uint64_t s5, uint64_t s6, uint64_t s7, uint64_t s8,
                          uint64_t s9, uint64_t s10, uint64_t s11, uint64_t s12) {
    g_inHook.fetch_add(1);
    g_brakeOrig(ctx, a, b, d, s5, s6, s7, s8, s9, s10, s11, s12);
    const uint64_t w0 = g_playerWheel0.load(std::memory_order_relaxed);
    if (w0 && g_playerDriving.load(std::memory_order_relaxed)) {
        const uint64_t wset = rd<uint64_t>(ctx + 0x8);
        if (wset && rd<uint64_t>(wset + 0x2e8) == w0) {
            // The tick's wheel commands first, then the assists on top (ikt: its assists act on the brakes it writes).
            lockDiagSnap(ctx, 0);
            fastPedals(ctx);  // the newest pedals first, so MozaVI's commands and assists act on them
            const WheelCmdResult cmd = wheelCommands(ctx);
            lockDiagSnap(ctx, 1);
            const uint32_t esp0 = g_espHits.load(), abs0 = g_absHits.load(), tcs0 = g_tcsHits.load();
            const Config& c = g_cfg;
            // AWD (batch 3 item 2) before the assists, which act on the drive it shares out (ikt). Not during ikt's
            // induced burnout, whose doubled drive stands in for ikt's own per-wheel power write.
            if (c.awd && !cmd.burnout) {
                const uint64_t sim = rd<uint64_t>(ctx + 0x10);
                const int nrec = sim >= 0x10000 ? rd<int>(sim + 0x6c4) : 0;
                if (nrec > 0 && nrec <= 10) wheelAwd(sim, nrec, GetTickCount64());
            }
            if (c.abs || c.tcs || c.esp || c.lsd || c.launchControl) wheelAssists(ctx, cmd);
            lockDiagCheck(ctx, cmd, esp0, abs0, tcs0);
            ffbFastSend();
            evPowerSample(ctx);
        }
    }
    g_inHook.fetch_sub(1);
}

// ---- the throttle-shaping hook (port plan batch 2 item 10: [pedals] PhysicsThrottle, BlipMode=match, [assists]
// TCSCutPath=hook) --------------------------------------------------------------------------------------------------
// ikt writes the car's throttle every frame (its ThrottleControl patch: shift cut, blip, TCS...). MozaVI injects the
// accelerator at the script tick, ~19 Hz, while the shift's clutch moves at physics rate in the gearbox hook (a 250 ms
// shift is ~5 ticks). Here the game's own shaped throttle is changed after it is made, for the player's gearbox only
// (no code patch: other cars are untouched), and only what an option asks for.
using ThrFn = void(__fastcall*)(uint64_t, float*, float, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
ThrFn g_thrOrig = nullptr;
std::atomic<bool> g_blipOk{false};  // the tick's blip test (rpm under 1.15 x what the new gear needs; ikt)

// BlipMode=match: the engine speed the new gear needs at the driven wheels' speed (mean |spin| x |ratio| x final drive),
// between idle and the top speed; 0 if it cannot be worked out.
float matchTarget(uint64_t gb, uint64_t eng, int gear) {
    const uintptr_t ratios = rd<uintptr_t>(gb + G_RATIOS);
    const float ratio = ratios > 0x10000 ? std::fabs(rd<float>(ratios + 4ull * static_cast<unsigned>(gear))) : 0.0f;
    const float fd = rd<float>(gb + G_FINAL_DRIVE);
    float spin = 0;
    int n = 0;
    for (const auto& a : g_playerWheels) {
        const uint64_t w = a.load(std::memory_order_relaxed);
        if (!w) break;
        if (rd<uint64_t>(w + W_FLAGS) & 0x10) spin += std::fabs(rd<float>(w + W_SPIN)), ++n;
    }
    const float idle = rd<float>(eng + E_IDLE), top = rd<float>(eng + E_TOP);
    if (!n || !(ratio > 0.01f) || !(fd > 0.01f) || !(top > idle + 1.0f) || !(idle > 0.0f)) return 0.0f;
    return clampf(spin / n * ratio * fd, idle, top);
}

// After the game shaped the throttle (*thr, -1..1; the engine uses its magnitude). SEH-guarded by the caller.
void thrPost(uint64_t gb, float* thr) {
    const Config& c = g_cfg;
    float t = *thr;
    bool changed = false;
    // TCSCutPath=hook: TCS's (or launch control's) cut from the brake pass (fresh within 100 ms; it stores 1 while not
    // cutting).
    if (((c.tcs && c.tcsMode == 1) || c.launchControl) && c.tcsCutPath == 1 &&
        GetTickCount64() - g_tcsCutAt.load(std::memory_order_relaxed) <= 100) {
        const float cut = g_tcsCut.load(std::memory_order_relaxed);
        if (cut < 1.0f) t *= clampf(cut, 0.0f, 1.0f), changed = true;
    }
    // Launch control holding the revs (ikt shuts the accelerator while the rpm is past LaunchControlRPM): the script
    // tick does it too, at its rate; here, with this hook in for another option, at every physics step as well.
    if (c.launchControl && lcHolding()) {
        const float cap = g_lcRpmCap.load(std::memory_order_relaxed);
        const uint64_t eng = g_engine.load(std::memory_order_relaxed);
        if (cap > 0.0f && eng) {
            const float idle = rd<float>(eng + E_IDLE), top = rd<float>(eng + E_TOP), spd = rd<float>(eng + E_SPEED);
            if (top > idle + 1.0f && idle > 0.0f && 0.2f + 0.8f * (spd - idle) / (top - idle) > cap) t = 0.0f, changed = true;
        }
    }
    // The shift (MozaVI's manual or ikt's automatic): ikt cuts and blips only while the driver's clutch is up, and not
    // into or out of R (MozaVI: the pedals swap there).
    const int lock = g_lock.load(std::memory_order_relaxed);
    if (g_manual.load(std::memory_order_relaxed) && lock >= 0 && g_shiftStart.load(std::memory_order_relaxed) &&
        g_clutchIn.load(std::memory_order_relaxed) < 0.02f) {
        const int rev = rd<int>(gb + G_REVERSE), next = g_next.load(std::memory_order_relaxed);
        const float pedal = g_pedal.load(std::memory_order_relaxed);
        const bool swapped = g_shiftSwapped.load(std::memory_order_relaxed);
        if (lock != rev && next != rev && next >= 0) {
            if (g_shiftUp.load(std::memory_order_relaxed)) {
                // ikt UpshiftCut, as applyControls has it, here on the clutch of this very physics step.
                if (c.physicsThrottle && c.upshiftCut) {
                    t *= !swapped ? clampf(1.0f - pedal / 0.4f, 0.0f, 1.0f) : (pedal >= 0.4f ? 0.0f : 1.0f);
                    changed = true;
                }
            } else if (c.downshiftBlip && swapped && g_blipOk.load(std::memory_order_relaxed)) {
                if (c.blipMode == 1) {
                    // BlipMode=match: while the clutch is still open (past 10%), the engine is brought up to the speed
                    // the new gear needs (never lowered: a driver's own blip may already be above it).
                    const uint64_t eng = g_engine.load(std::memory_order_relaxed);
                    if (eng && pedal > 0.1f) {
                        const float target = matchTarget(gb, eng, next);
                        if (target > 0.0f && rd<float>(eng + E_SPEED) < target)
                            *reinterpret_cast<float*>(eng + E_SPEED) = target;
                    }
                } else if (c.physicsThrottle) {
                    // ikt DownshiftBlip: full throttle while the clutch is out, easing off as it comes back in.
                    t = std::max(t, clampf((pedal - 0.9f) / 0.1f, 0.0f, 1.0f));
                    changed = true;
                }
            }
        }
    }
    if (changed) *thr = t;
}

void thrPostGuarded(uint64_t gb, float* thr) {
    __try {
        thrPost(gb, thr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall thrHook(uint64_t gb, float* thr, float brake, uint32_t flag, uint64_t a5, uint64_t a6, uint64_t a7,
                        uint64_t a8, uint64_t a9) {
    g_inHook.fetch_add(1);
    g_thrOrig(gb, thr, brake, flag, a5, a6, a7, a8, a9);
    if (thr && gb && gb == g_gearbox.load(std::memory_order_relaxed) && g_playerDriving.load(std::memory_order_relaxed))
        thrPostGuarded(gb, thr);
    g_inHook.fetch_sub(1);
}

bool hookAt(uintptr_t rva, const uint8_t* prologue, size_t n, void* detour, void** orig, const char* what) {
    uint8_t got[16] = {};
    if (!copyGuarded(got, g_base + rva, n) || std::memcmp(got, prologue, n) != 0) {
        logf("%s: prologue differs from 1.0.2.1; off", what);
        return false;
    }
    void* target = reinterpret_cast<void*>(g_base + rva);
    const MH_STATUS c = MH_CreateHook(target, detour, orig);
    const MH_STATUS e = c == MH_OK ? MH_EnableHook(target) : MH_UNKNOWN;
    if (c != MH_OK || e != MH_OK) {
        logf("%s: hook failed (%d, %d); off", what, static_cast<int>(c), static_cast<int>(e));
        return false;
    }
    return true;
}

void installPadHook();  // [buttons] Phone...: the XInput hook (below)
void installWheelBoneHook();  // [steering] WheelFollowsRim (below)
void installHandsHook();  // [steering] HandsFullTurn (below)
void installWiperHook();  // [buttons] Wipers (below)
void installHook() {
    if (MH_Initialize() != MH_OK) return;
    g_hooked = hookAt(RVA_DRIVETRAIN, kDrvPrologue, sizeof kDrvPrologue, reinterpret_cast<void*>(&drvHook),
                      reinterpret_cast<void**>(&g_drvOrig), "drivetrain (rpm, gear)");
    g_steerHooked = hookAt(RVA_WHEEL_STEER, kSteerPrologue, sizeof kSteerPrologue, reinterpret_cast<void*>(&steerHook),
                           reinterpret_cast<void**>(&g_steerOrig), "wheel steer (direct steering)");
    if (!g_steerHooked) logf("steering falls back to INPUT_VEH_MOVE_LR only");
    g_gbxHooked = hookAt(RVA_GEARBOX, kGbxPrologue, sizeof kGbxPrologue, reinterpret_cast<void*>(&gbxHook),
                         reinterpret_cast<void**>(&g_gbxOrig), "gearbox update (manual gearbox)");
    installPadHook();
    installWheelBoneHook();
    installHandsHook();
    installWiperHook();  // [buttons] Wipers
}

// The brake-pass hook goes in only once something switched on needs it (at load or from the menu): ABS, TCS, ESC,
// the LSD, launch control, AWD, engine braking on the wheels, the engine lock, or ikt's pedal rules (their rolling-back
// burnout and full brake).
bool brakeHookWanted() {
    const Config& c = g_cfg;
    return c.abs || c.tcs || c.esp || c.lsd || c.launchControl || c.awd || (c.engineBrake && c.engineBrakeMode == 1) ||
           c.engineLocking || c.iktPedalLogic || c.fastPedals || c.handbrakeAnalog;
}
void ensureBrakeHook() {
    if (g_brakeHooked || g_brakeTried || !brakeHookWanted() || !g_hooked) return;
    g_brakeTried = true;
    g_brakeHooked = hookAt(RVA_BRAKE_PASS, kBrakePrologue, sizeof kBrakePrologue, reinterpret_cast<void*>(&brakeHook),
                           reinterpret_cast<void**>(&g_brakeOrig), "brake pass (ABS, TCS, wheel commands)");
    logf("assists: brake-pass hook %s", g_brakeHooked
                                            ? "on"
                                            : "failed (engine braking stays on the brake input; no engine lock or "
                                              "rolling-back burnout)");
}
// The throttle hook goes in only once an option needs it ([pedals] PhysicsThrottle, BlipMode=match, [assists]
// TCSCutPath=hook with TCS cutting the power or launch control on). If its code differs from 1.0.2.1 it stays off
// (logged) and each option
// falls back to MozaVI's usual path.
bool throttleHookWanted() {
    const Config& c = g_cfg;
    return c.physicsThrottle || c.blipMode == 1 || (((c.tcs && c.tcsMode == 1) || c.launchControl) && c.tcsCutPath == 1);
}
void ensureThrottleHook() {
    if (g_thrHooked || g_thrTried || !throttleHookWanted() || !g_hooked) return;
    g_thrTried = true;
    g_thrHooked = hookAt(RVA_THROTTLE, kThrPrologue, sizeof kThrPrologue, reinterpret_cast<void*>(&thrHook),
                         reinterpret_cast<void**>(&g_thrOrig), "throttle shaping (physics throttle)");
    logf("pedals: throttle hook %s", g_thrHooked ? "on"
                                                 : "failed (shift cut and blip stay on the injected pedal, TCS cuts "
                                                   "the wheels' drive)");
}

void removeHook() {
    g_steerUntil.store(0);
    g_manual.store(false);
    if (!g_hooked && !g_steerHooked && !g_gbxHooked) return;
    MH_DisableHook(MH_ALL_HOOKS);
    for (int i = 0; i < 200 && g_inHook.load() != 0; ++i) Sleep(5);
    MH_Uninitialize();
    g_hooked = g_steerHooked = g_gbxHooked = g_brakeHooked = g_thrHooked = false;
}

// ---- UDP ---------------------------------------------------------------------------------------------------------

SOCKET g_tx = INVALID_SOCKET, g_rx = INVALID_SOCKET;
sockaddr_in g_telemetryTo{};
bool g_wsa = false;

void openSockets() {
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return;
    g_wsa = true;
    g_tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    g_telemetryTo.sin_family = AF_INET;
    g_telemetryTo.sin_port = htons(kTelemetryPort);
    g_telemetryTo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_rx != INVALID_SOCKET) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kControlPort);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        u_long nb = 1;
        int big = 1 << 20;
        setsockopt(g_rx, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&big), sizeof big);
        if (bind(g_rx, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ioctlsocket(g_rx, FIONBIO, &nb) != 0) {
            logf("UDP %u bind failed (%d); controls from the file only", kControlPort, WSAGetLastError());
            closesocket(g_rx);
            g_rx = INVALID_SOCKET;
        }
    }
    // The direct steering channel (see steerHook); without it the tick's angle steers as before.
    SOCKET st = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (st != INVALID_SOCKET) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kSteerPort);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        u_long nb = 1;
        if (bind(st, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ioctlsocket(st, FIONBIO, &nb) != 0) {
            logf("UDP %u bind failed (%d); steering at the script tick's rate only", kSteerPort, WSAGetLastError());
            closesocket(st);
        } else {
            g_steerRx = st;
        }
    }
}

// [telemetry] Codemasters (port plan batch 2 item 16, plan 7.13): its own socket, opened the first time a packet goes
// out with the option on and closed when it is switched off, so nothing is opened while it is off.
SOCKET g_cmTx = INVALID_SOCKET;
void cmSocket(bool want) {
    if (!want) {
        if (g_cmTx != INVALID_SOCKET) closesocket(g_cmTx), g_cmTx = INVALID_SOCKET, logf("telemetry: Codemasters UDP off");
        return;
    }
    if (g_cmTx != INVALID_SOCKET || !g_wsa) return;
    g_cmTx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_cmTx != INVALID_SOCKET) logf("telemetry: Codemasters UDP to 127.0.0.1:%d", g_cfg.cmPort);
}

// The Codemasters packet ("extradata" 3 with the later fields, 70 little-endian floats; the order is Codemasters'
// format, the values follow what ikt's UDPTelemetry fills). Fields MozaVI has nothing for stay 0, as in ikt.
enum CmField {
    CM_TIME, CM_LAP_TIME, CM_LAP_DIST, CM_DIST, CM_X, CM_Y, CM_Z, CM_SPEED, CM_WVX, CM_WVY, CM_WVZ,
    CM_PITCH, CM_ROLL, CM_YAW, CM_XD, CM_YD, CM_ZD,
    CM_SUSP_POS,           // 4: rear left, rear right, front left, front right
    CM_SUSP_VEL = CM_SUSP_POS + 4,
    CM_WHEEL_SPEED = CM_SUSP_VEL + 4,
    CM_THROTTLE = CM_WHEEL_SPEED + 4, CM_STEER, CM_BRAKE, CM_CLUTCH, CM_GEAR, CM_ACC_LAT, CM_ACC_LONG, CM_LAP,
    CM_ENGINE_RPM, CM_SLIPRO, CM_RACE_POS, CM_KERS, CM_KERS_MAX, CM_DRS, CM_TC, CM_ABS, CM_FUEL, CM_FUEL_CAP, CM_IN_PITS,
    CM_SECTOR, CM_SECTOR1, CM_SECTOR2, CM_BRAKE_TEMP, CM_TYRE_PSI = CM_BRAKE_TEMP + 4, CM_LAPS_DONE = CM_TYRE_PSI + 4,
    CM_LAPS, CM_TRACK_LEN, CM_PREV_LAP, CM_MAX_RPM, CM_IDLE_RPM, CM_MAX_GEARS, CM_SESSION, CM_DRS_OK, CM_TRACK, CM_FLAGS,
    CM_COUNT
};
static_assert(CM_COUNT == 70, "Codemasters extradata packet: 70 floats");

void sendCodemasters(const float* pkt) {
    if (g_cmTx == INVALID_SOCKET) return;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<u_short>(g_cfg.cmPort));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // this computer only
    sendto(g_cmTx, reinterpret_cast<const char*>(pkt), CM_COUNT * static_cast<int>(sizeof(float)), 0,
           reinterpret_cast<const sockaddr*>(&to), sizeof to);
}

void closeSockets() {
    if (g_tx != INVALID_SOCKET) closesocket(g_tx);
    if (g_rx != INVALID_SOCKET) closesocket(g_rx);
    if (g_cmTx != INVALID_SOCKET) closesocket(g_cmTx);
    const SOCKET st = g_steerRx;  // the hooks are off by now (removeHook runs first)
    g_steerRx = INVALID_SOCKET;
    if (st != INVALID_SOCKET) closesocket(st);
    g_tx = g_rx = g_cmTx = INVALID_SOCKET;
    // No WSACleanup: this runs from DllMain on unload, where it is not safe. Winsock stays loaded (one reference).
}

void sendTelemetry(const char* json, int len) {
    if (g_tx != INVALID_SOCKET)
        sendto(g_tx, json, len, 0, reinterpret_cast<const sockaddr*>(&g_telemetryTo), sizeof g_telemetryTo);
}

// ---- controls in --------------------------------------------------------------------------------------------------

struct Controls {
    float steer = 0, throttle = 0, brake = 0, clutch = 0;
    float wheelAngle = 0;  // the rim's rotation, degrees lock to lock, as the app sends it (0 not sent; [steering] Mode=ikt)
    // "ffbIkt": 1 while the app plays ikt's FFB model and wants the FFB packet (batch 3 item 1); absent (older apps) = 0.
    bool ffbIkt = false;
    // The app's Hardware card ([hardware] FromApp): 1 fitted, 0 not; -1 not sent (an older app). hb: the app's
    // handbrake, 0..1 (its axis or button), with hwH 1.
    int hwC = -1, hwS = -1, hwH = -1;
    float hb = 0;
    bool indL = false, indR = false;
    // Manual gearbox, from the paddles (MozaVI port, local change in the app): press counters, so a lost packet
    // loses no press. gearMode counts manual/automatic toggles.
    uint32_t gearUp = 0, gearDown = 0, gearMode = 0;
    bool hasGear = false;
    // Wheel buttons (the app's raw DirectInput buttons, MozaVI port): edges counted per packet, so a press shorter
    // than a script tick is not lost. press = presses; hold = releases after a hold of 500 ms or more (ikt's toggle).
    // btns = buttons 1-64, btnsX = 65-128 (wheelbase accessories: the HGP shifter's gears are in the 110s). Read
    // them with btnDown.
    uint64_t btns = 0, btnsX = 0;
    bool hasBtns = false;
    uint32_t press[kWheelButtons] = {}, hold[kWheelButtons] = {};
    uint64_t downAt[kWheelButtons] = {};
    uint64_t at = 0;
    bool has = false;
    uint32_t packets = 0;
} g_in;

// Wheel button d (MOZA diagram number, 1-128) held in the last packet.
bool btnDown(int d) {
    if (d <= 0 || d > kWheelButtons) return false;
    return (((d <= 64 ? g_in.btns : g_in.btnsX) >> ((d - 1) & 63)) & 1) != 0;
}

// [keys] Enable / [input] AutoDetect: the keyboard as read this script tick (pollKeyboard): keys held, and presses
// since the last tick (a key down now that was up last tick).
struct KbState {
    bool held[KB_COUNT] = {};
    int press[KB_COUNT] = {};
} g_kb;
// A press of a [keys] function this tick (0 without [keys] Enable).
int kbPresses(int a) { return g_cfg.keysEnable ? g_kb.press[a] : 0; }
// [controller] Enable (batch 3 item 4): the controller layer's actions this script tick (padLayerTick), all 0 unless
// it is on and the controller drives: taps of ShiftUp / ShiftDown, holds of Engine, Toggle, ToggleShift, CycleAssists
// and ToggleCC, and the Clutch control's analog value (0..1).
struct PadOut {
    int shiftUp = 0, shiftDown = 0, engine = 0, toggle = 0, toggleH = 0, cycle = 0, cc = 0;
    float clutch = 0.0f;
} g_pad;
// [input] AutoDetect: the device that drives (ikt's PrevInput). DEV_WHEEL always without AutoDetect.
enum InputDev { DEV_WHEEL, DEV_KEYBOARD, DEV_PAD };
int g_input = DEV_WHEEL;
bool g_rimSteers = true;  // see the in-car wheel / hands code
bool g_otherInput = false;  // AutoDetect, and the keyboard or a controller drives: no app needed, no MozaVI steering
// [input] OtherInputStock: that input drives the stock game (MozaVI's gearbox, pedals and steering step aside).
// g_fromStock: set while it does, so the gearbox carries on in the game's gear when the wheel takes over again.
bool g_stockInput = false, g_fromStock = false;

float readKey(const char* json, const char* key, float fallback) {
    char token[32];
    std::snprintf(token, sizeof token, "\"%s\":", key);
    const char* p = std::strstr(json, token);
    if (!p) return fallback;
    p += std::strlen(token);
    char* end = nullptr;
    const float v = std::strtof(p, &end);
    return end == p ? fallback : v;
}

// primary: UDP, or the file when UDP never bound (then the file is the only, so not a stale, source).
// Steering glitch log: the app's biggest steer step between two packets, and the longest gap, since the last log.
std::atomic<float> g_sdInJump{0}, g_sdInFrom{0}, g_sdInTo{0};
std::atomic<uint32_t> g_sdInGap{0};
void parseControls(const char* json, bool fromUdp) {
    {
        static float prev = 0;
        static uint64_t prevAt = 0;
        const float st = clampf(readKey(json, "steer", g_in.steer), -1, 1);
        const float d = std::fabs(st - prev);
        if (d > g_sdInJump.load(std::memory_order_relaxed)) g_sdInJump = d, g_sdInFrom = prev, g_sdInTo = st;
        const uint64_t now = nowMs();
        if (prevAt && now - prevAt > g_sdInGap.load(std::memory_order_relaxed))
            g_sdInGap = static_cast<uint32_t>(std::min<uint64_t>(now - prevAt, 60000));
        prev = st, prevAt = now;
        if (!fromUdp) g_sdInGap = 0xFFFFu;  // marks the file fallback in the log
    }
    g_in.steer = clampf(readKey(json, "steer", g_in.steer), -1, 1);
    g_in.throttle = clampf(readKey(json, "throttle", g_in.throttle), 0, 1);
    g_in.brake = clampf(readKey(json, "brake", g_in.brake), 0, 1);
    g_in.clutch = clampf(readKey(json, "clutch", g_in.clutch), 0, 1);
    // "wheelAngle": null while the app does not know it; out of the app's own 90..2700 range: not taken.
    const float wa = readKey(json, "wheelAngle", -1.0f);
    if (wa >= 90.0f && wa <= 2700.0f) g_in.wheelAngle = wa;
    g_in.ffbIkt = readKey(json, "ffbIkt", 0.0f) >= 0.5f;  // every packet says it; an app without the switch never does
    if (std::strstr(json, "\"hwC\":")) {  // the Hardware card (absent from older apps: left at -1)
        g_in.hwC = readKey(json, "hwC", 0.0f) >= 0.5f ? 1 : 0;
        g_in.hwS = readKey(json, "hwS", 0.0f) >= 0.5f ? 1 : 0;
        g_in.hwH = readKey(json, "hwH", 0.0f) >= 0.5f ? 1 : 0;
        g_in.hb = clampf(readKey(json, "hb", 0.0f), 0, 1);
    }
    g_in.indL = readKey(json, "indL", g_in.indL ? 1.f : 0.f) >= 0.5f;
    g_in.indR = readKey(json, "indR", g_in.indR ? 1.f : 0.f) >= 0.5f;
    if (std::strstr(json, "\"gearUp\":")) {
        // Press counters only move forward: an older value (the file fallback lagging UDP) is ignored. A big step
        // back is the app restarting from 0; updateManual takes that as a new baseline (review).
        const auto take = [&](const char* key, uint32_t& v) {
            const uint32_t n = static_cast<uint32_t>(readKey(json, key, static_cast<float>(v)));
            const int32_t d = static_cast<int32_t>(n - v);
            if (d >= 0 || (fromUdp && n < 16)) v = n;
        };
        take("gearUp", g_in.gearUp), take("gearDown", g_in.gearDown), take("gearMode", g_in.gearMode);
        g_in.hasGear = true;
    }
    const char* b = fromUdp ? std::strstr(json, "\"btns\":") : nullptr;  // buttons from UDP only (no stale edges)
    if (b) {
        const uint64_t lo = std::strtoull(b + 7, nullptr, 10) & 0xffffffffull;
        const char* bh = std::strstr(json, "\"btnsHi\":");
        const uint64_t hi = bh ? std::strtoull(bh + 9, nullptr, 10) & 0xffffffffull : 0;
        // Buttons 65-128 (the app's btns2 / btns3, absent from older apps: then none held).
        const char* b2 = std::strstr(json, "\"btns2\":");
        const char* b3 = std::strstr(json, "\"btns3\":");
        const uint64_t x2 = b2 ? std::strtoull(b2 + 8, nullptr, 10) & 0xffffffffull : 0;
        const uint64_t x3 = b3 ? std::strtoull(b3 + 8, nullptr, 10) & 0xffffffffull : 0;
        const uint64_t m = lo | hi << 32, mx = x2 | x3 << 32, now = nowMs();
        const uint64_t was = g_in.hasBtns ? g_in.btns : m, wasX = g_in.hasBtns ? g_in.btnsX : mx;
        for (int i = 0; i < kWheelButtons; ++i) {
            const bool d = ((i < 64 ? m : mx) >> (i & 63)) & 1, wd = ((i < 64 ? was : wasX) >> (i & 63)) & 1;
            if (d && !wd) ++g_in.press[i], g_in.downAt[i] = now;
            if (!d && wd && now - g_in.downAt[i] >= 500) ++g_in.hold[i];
        }
        g_in.btns = m, g_in.btnsX = mx, g_in.hasBtns = true;
    }
    g_in.at = nowMs();
    g_in.has = true;
}

uint64_t g_lastUdpAt = 0;  // the last UDP controls packet (ms)

void pollControls() {
    bool gotUdp = false;
    if (g_rx != INVALID_SOCKET) {
        char buf[2048];
        for (;;) {
            const int n = recv(g_rx, buf, sizeof buf - 1, 0);
            if (n <= 0) break;
            buf[n] = 0;
            if (n < 3) continue;
            parseControls(buf, true);
            ++g_in.packets;
            gotUdp = true;
            g_lastUdpAt = nowMs();
        }
    }
    static bool fileMode = false;  // reading the file (UDP gone, or never bound)
    if (gotUdp || (g_lastUdpAt && nowMs() - g_lastUdpAt < 1000)) {  // the file only while UDP is really gone (it lags)
        fileMode = false;
        return;
    }
    static bool needBase = false;  // just fell back from UDP: the file holds an older state, so baseline it
    if (!fileMode && g_lastUdpAt) needBase = true;
    fileMode = true;
    // File fallback, as Bridge.cs: read only when no UDP arrived this frame (it may be up to ~80 ms stale).
    static uint64_t lastFile = 0;
    const uint64_t now = nowMs();
    if (now - lastFile < 16) return;
    lastFile = now;
    wchar_t path[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, path);
    if (n == 0 || n > MAX_PATH - 32) return;
    wcscat_s(path, L"gtamoza_controls.json");
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    static FILETIME lastWrite{};
    FILETIME wt{};
    GetFileTime(f, nullptr, nullptr, &wt);
    if (needBase) {
        needBase = false;
        lastWrite = wt;  // not replayed: it can be up to 250 ms older than the last UDP packet (review)
    } else if (CompareFileTime(&wt, &lastWrite) != 0) {
        lastWrite = wt;
        char buf[2048];
        DWORD got = 0;
        if (ReadFile(f, buf, sizeof buf - 1, &got, nullptr) && got > 2) {
            buf[got] = 0;
            parseControls(buf, g_rx == INVALID_SOCKET);  // the only source when UDP never bound: buttons too
        }
    }
    CloseHandle(f);
}

// ---- per-frame state ----------------------------------------------------------------------------------------------

// The vehicle's domain (vehDomain, [steering] IktDomains; also ikt steering's soft lock by vehicle type).
enum Domain { DOM_ROAD, DOM_WATER, DOM_AIR, DOM_RAIL };

struct State {
    // telemetry
    Vector3 prevLv{};
    float prevSpeed = 0, prevVert = 0, prevBody = -1, collisionPulse = 0, collisionHard = 0.55f;
    int prevWheelsDown = 4;
    const char* prevSurfMid = "asphalt";
    uint64_t prevT = 0;
    float steerSeenMax = 0.30f;  // largest front steer angle seen (adapts to the car's lock)
    // surface probes: three in flight, one per lane
    int probe[3] = {};
    uint32_t mat[3] = {};
    int hit[3] = {};
    // the reading waiting to replace hit / mat (SurfaceSettle), and how many results in a row have given it
    uint32_t candMat[3] = {};
    int candHit[3] = {}, candRuns[3] = {};
    // controls
    float steerSm = 0, throttleSm = 0, brakeSm = 0;
    bool stopped = false, needBrakeRelease = false, reverse = false, brakePrev = false;
    bool pedalRev = false;  // BrakeReverse: R came from the brake pedal (the brake drives backwards)
    bool pedalRevPend = false;  // BrakeReverse: R asked for, not in yet
    bool prevIndL = false, prevIndR = false, prevHazards = false;
    // IndicatorSelfCancel: MozaVI's own indicator state, the app's last state (its changes are the presses), and ikt's
    // BlinkerTicks (1 a side just went on, 2 the wheel has turned past 20%).
    bool indSeeded = false, ownIndL = false, ownIndR = false, appIndL = false, appIndR = false;
    int blinkerTicks = 0;
    int shiftHint = 0;  // ikt MT_GetShiftIndicator: 1 shift up, 2 shift down, 0 none (gearboxExtras -> telemetry)
    uint32_t frame = 0;
    uint32_t lastDrvSeq = 0;
    float lastSentLr = 0;
    int drvStale = 0;
    bool drvLivePrev = true;
    bool paused = false;    // the pause key was pressed and the drivetrain has not moved since (tick)
    uint32_t pauseSeq = 0;  // the drivetrain counter at that press
    // ikt gearbox extras (gearboxExtras -> applyControls)
    float stallProgress = 0, creep = 0, engBrake = 0, throttleHang = 0;
    bool blipOk = false, drivingPrev = false, entered = false, heldNeutral = false, needStart = false;
    bool keyOff = false;      // the engine button turned the engine off (ikt IgnitionState::Off)
    bool mtOnReq = false;     // MT just turned on: carry on from the game's gear (updateManual)
    int modeReq = 0;          // shift-mode button presses for updateManual
    // [gearbox] HPattern: the slot the gearbox last acted on (-1 none, 0 R, 1..10 a gear) and hSync: take the slot held
    // now as it is, without shifting (a new car, a mode change: the lever must move first, as ikt acts on changes only).
    int hSlot = -1;
    bool hSync = true;
    bool hWas = false;  // H was active at updateManual's last tick (leaving it clears N above 1st, ikt setShiftMode)
    // [gearbox] UseShifterForAuto: P is on (N with the handbrake held; applyControls pulls it, the HUD shows P).
    bool autoPark = false;
    // ikt's cruise control and speed limiter
    bool cruiseOn = false;
    float cruiseSet = 0, cruiseThr = 0, limTerm = 0;
    float cruiseLast = 0;  // the last set speed of this drive (CruiseResume); 0 none
    int cruiseReq = 0;     // the menu's Active row: 1 on, -1 off (the script tick acts on it while driving)
    float aFwd = 0, tickDt = 0.05f;   // true forward acceleration (m/s2) and the tick's dt, for the two above
    uint64_t absLampUntil = 0, tcsLampUntil = 0;
    bool limiterActive = false;
    float effThrottle = 0;
    float outAccel = 0, outBrake = 0;  // what applyControls injected last (after the R swap: the game's controls)    // the accelerator after cruise and the limiter (last tick), for the extras
    int heldGear = -1;
    uint64_t lastUpshift = 0;
    float wheelSpeedPrev = 0, fwdPrev = 0, radiusPrev = 0;  // last tick's, for updateManual (runs before the wheels)
    bool stalled = false, limCut = false;
    bool gearLimCut = false;  // InGearLimiter: at the limiter above the gear's top speed (gearboxExtras -> applyControls)
    bool inReverse = false;   // the game's engaged gear is R this tick (AutoLookBack)
    bool electric = false;    // the car is electric (vehIsElectric), this tick
    bool parkBrake = false;   // [buttons] ParkingBrakeSpeed: set by a slow tap, until the next tap or a new car
    float pendingDamage = 0;  // EngineDamage: money-shift damage noted by updateManual, applied in gearboxExtras
    uint32_t stallSeq = 0;    // stalls so far (telemetry "stallSeq": the app's StallJolt)
    uint64_t stallGraceUntil = 0;  // no stall build-up before this (ms): just restarted
    uint64_t limSince = 0, lastAutoShift = 0;
    uint64_t lastAutoDown = 0;  // the automatic's last downshift (ms), for DownshiftHoldMult
    // ikt's automatic this tick, for the drive log and HudAuto (ikt's debug readout): autoValid while it ran (in D,
    // not shifting); load and its thresholds (ikt EngineLoad / UpshiftLoad / DownshiftLoad); ATCU's two indexes
    // (ikt upshiftingIndex / downshiftingIndex, a shift past 1) when atcu; the skid measure (m/s) and its threshold.
    bool autoValid = false, autoAtcu = false;
    float autoLoad = 0, autoUpReq = 0, autoDnReq = 0, atcuUp = 0, atcuDn = 0, skidSlip = 0, skidLimit = 2.4f;
    int gbRev = 0, gbFirst = 1;
    // manual gearbox
    bool gearSeen = false;
    uint32_t lastUp = 0, lastDown = 0, lastMode = 0;
    uint64_t lastGearbox = 0, refusedUntil = 0;
    // The gearbox just before the last paddle press (updateManual): a both-paddle combo undoes that press.
    struct PaddleUndo {
        uint64_t at = 0, gb = 0, start = 0;  // start: the shift then in progress (0 none)
        int lock = -1, next = -1, len = 250;
        bool neutral = false, up = false, swapped = false;
        bool ups = false, downs = false;  // which paddles that tick pressed (only the one the combo misses is undone)
    } undo;
    // ikt's speed estimates (VehicleData, plan 9.13; [gearbox] IktSpeedEstimate): nonLock the mean surface speed of
    // the wheels that are not locked, est the estimated speed (m/s, last tick's for updateManual), estUsed whether the
    // estimate was carried on from the body's deceleration last tick.
    float nonLockSpeed = 0, estSpeed = 0;
    bool estUsed = false;
    // [timers] (ikt ValueTimer): per timer, when it started (ms, 0 none) and whether it fired since the last reset.
    uint64_t timerStart[8] = {};
    bool timerFired[8] = {};
    // [debug] GForce: the world velocity last tick and ikt's 15-point trail of (lateral, longitudinal) g.
    Vector3 gPrevWv{};
    bool gHavePrev = false;
    float gTrail[15][2] = {};
    int gTrailN = 0, gTrailAt = 0;
    // Item 38 (ikt update_vehicle): the vehicle last driven (entity object), to reset per-car state on a change.
    uintptr_t lastVehObj = 0;
    // [misc] HidePlayerInFPV: MozaVI hid the player (so it shows them again, and only them).
    bool playerHidden = false;
    Ped hiddenPed{};
    int domain = 0;            // [steering] IktDomains: this tick's vehicle domain (Domain), for the menu's status row
    bool playerAvail = true;   // [misc] PlayerCheck: last result (logged on change)
    bool resumeReset = false;  // PlayerCheck: reset the per-car state when the player is back
    // Car files ([gearbox] StartMode in a vehicle file): the mode wanted once the gearbox is live (0 manual, 1 the
    // automatic, -1 none); carModeBase: the mode before a file changed it (-1: no file changed it), for leaving.
    int carModeWant = -1, carModeBase = -1;
    // The handling reader: the vehicle and gearbox it last read (tick).
    uintptr_t hndFor = 0, hndGb = 0;
    // [engine] EngineLocking: this tick's lock amount (0 none; gearboxExtras -> the brake-pass hook) and last tick's.
    float engLock = 0;
    bool engLockPrev = false;
    // When the lock last held (ms): a lock that starts again within 1 s is the same one (no new log line or damage).
    uint64_t engLockLast = 0;
    // [pedals] IktPedalLogic with the brake-pass hook (applyControls -> the hook): ikt's rolling-back burnout, and its
    // full brake ("just brake" / "rev and brake"). burnout is also read by the next tick's extras (ikt InduceBurnout).
    bool burnout = false, fullBrake = false;
    // [engine] DisableAutostart: the vehicle being entered (its object), since when and when last seen entering (ms),
    // the drivetrain counter when it was first seen, and whether its engine was off (then turned off with auto-start
    // disabled). entryKeyOff: the engine was left off on getting in (keyOff), so resetExtras does not start it.
    uintptr_t enterObj = 0;
    uint64_t enterSince = 0, enterLast = 0;
    uint32_t enterSeq = 0;
    bool enterOff = false, entryKeyOff = false;
    // [engine] LeaveEngineRunning: the exit control's press (ms, 0 up), whether it became a long press, the vehicle and
    // whether its engine ran when it was pressed; engRunPrev: the engine ran last tick (ikt wasEngineRunning). After a
    // tap: the vehicle left, until when its engine is kept on, and since when the player is out of it.
    uint64_t exitDownAt = 0;
    bool exitLong = false, exitWasRunning = false, engRunPrev = false;
    Vehicle exitVeh{}, leftVeh{};
    uint64_t leftUntil = 0, leftOutSince = 0;
    // Batch 2 items 6-9. ESP / LSD lamps (as ABS's); launch control's state (0 off, 1 staged, 2 holding the revs,
    // 3 controlling the launch; ikt ELCState) and whether the accelerator is shut this tick (holding, past its rpm).
    uint64_t espLampUntil = 0, lsdLampUntil = 0;
    int lcState = 0;
    bool lcCutAccel = false;
    // ESP's understeer test and the FFB packet: the wheels' places in the body (m; x right, y forward), from the wheel
    // bones, per car.
    uintptr_t espPosFor = 0;
    bool espPosOk = false, espPosLogged = false;
    float espPos[6][2] = {};
    // The FFB packet (batch 3 item 1): the car it last went out for, its sequence number, last tick's body velocity
    // and suspension compressions (for the velocity change and the suspension speeds), the steered wheels' load at rest
    // learnt for this car (N, 0 not yet), and why it goes out (0 off, 1 the ini, 2 the app; logged on change).
    uintptr_t ffbFor = 0;
    uint32_t ffbSeq = 0;
    Vector3 ffbPrevLv{};
    float ffbPrevComp[6] = {}, ffbRestLoad = 0;
    int ffbSource = 0;
    // Adaptive cruise: the nine rays in flight (shape-test handles, 0 none) and their origins; the closest hit of the
    // last finished set (accHit: one found; its point and what it hit); this car's model box (front bumper, sides,
    // roof, floor), read per car; and this tick's verdict for applyControls (accActive: a target from a car ahead,
    // accTarget its speed, accBrake cruise's own brake 0..1).
    int accProbe[9] = {};
    Vector3 accOrg[9] = {};
    bool accInFlight = false, accBatchHit = false;  // a set is out (since accSentAt, ms); the set's closest hit so far
    uint64_t accSentAt = 0;
    float accBatchDist = 0;
    Vector3 accBatchPos{};
    Entity accBatchEnt{};
    bool accHit = false, accActive = false, accLogged = false;
    Vector3 accHitPos{};
    Entity accHitEnt{};
    uintptr_t accDimFor = 0;
    Vector3 accDimMin{}, accDimMax{};
    float accTarget = 0, accBrake = 0;
} g_s;
// [gearbox] SimpleBike: this tick's vehicle has two wheels (ikt's bike class; set by the script tick).
bool g_bike = false;
// [gearbox] IgnoreShiftsUI: the player's phone is out (IS_PED_RUNNING_MOBILE_PHONE_TASK; only read with the option on).
bool g_phoneOpen = false;

// Car files: the shift mode now (0 MozaVI's manual, 1 the automatic: ikt's or the game's), or the one already asked for.
int carModeNow() {
    if (g_s.carModeWant >= 0) return g_s.carModeWant;
    return g_manual.load() && !g_ownAuto.load() ? 0 : 1;
}
// Puts car file idx in use (-1: MozaVI.ini only), as ikt's setVehicleConfig: the file before it is undone (its per-car
// keys back to the base settings), then the new one's listed keys apply over the base. A [gearbox] StartMode in the
// file asks for that mode once the gearbox is live (tick); leaving the file asks for the mode from before it again.
void useCarFile(int idx) {
    if (idx == g_carActive) return;
    if (g_carActive >= 0) {
        copyCarKeys(g_cfg, g_carBase);
        if (g_s.carModeBase >= 0) g_s.carModeWant = g_s.carModeBase, g_s.carModeBase = -1;
        logf("car files: %s no longer in use", g_carFiles[g_carActive].name);
    } else {
        g_carBase = g_cfg;
    }
    g_carActive = idx;
    g_s.hSync = true;  // HPattern may have changed: the slot held now is not a shift
    if (idx < 0) return;
    const CarFile& f = g_carFiles[idx];
    readCarKeys(g_cfg, f.path);
    char t[16] = {};
    GetPrivateProfileStringA("gearbox", "StartMode", "", t, sizeof t, f.path);
    if (t[0]) {
        const int want = _stricmp(t, "manual") == 0 ? 0 : 1;  // auto or game: the automatic (IktAutomatic decides which)
        g_s.carModeBase = carModeNow();
        g_s.carModeWant = want;
    }
    logf("car files: %s in use (model 0x%08X)%s%s", f.name, g_carModel, t[0] ? ", start mode " : "", t);
    char msg[96];
    std::snprintf(msg, sizeof msg, "MozaVI: car file [%s] loaded", f.name);  // ikt: "Configuration [name] loaded."
    notify(NL_INFO, msg);
}
// The car changed (or the player got out: vp 0): its file, if any.
void carFileForVehicle(uintptr_t vp, uint32_t model) {
    if (vp == g_carVehObj) return;
    g_carVehObj = vp, g_carModel = vp ? model : 0;
    useCarFile(vp ? carFileFor(model) : -1);
}
// The menu's Reload (ikt "Reload configurations"): the folder read again, and the car's file applied afresh.
void reloadCarFiles() {
    useCarFile(-1);
    scanCarFiles();
    if (g_carVehObj) useCarFile(carFileFor(g_carModel));
}
// A new file for this car's model: MozaVI-Vehicles\0x<hash>.ini with [ID] only (the folder is made if needed). False
// if it could not be written.
bool makeCarFile(uint32_t model) {
    char dir[MAX_PATH], path[MAX_PATH], hex[16];
    carDir(dir, sizeof dir);
    CreateDirectoryA(dir, nullptr);  // fails harmlessly when it is there
    std::snprintf(hex, sizeof hex, "0x%08X", model);
    std::snprintf(path, sizeof path, "%s\\%s.ini", dir, hex);
    for (int i = 1; i < 100 && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; ++i)  // taken by a file for others
        std::snprintf(path, sizeof path, "%s\\%s_%02d.ini", dir, hex, i);
    const bool ok = WritePrivateProfileStringA("ID", "ModelHash", hex, path) &&
                    WritePrivateProfileStringA("ID", "Description", "Made in MozaVI's menu", path);
    logf("car files: %s %s", ok ? "made" : "could not make", path);
    return ok;
}
// Car files page, "New empty file for this car" (ikt's Create configuration: a file that lists no settings, so the
// car inherits everything; settings changed while in the car are saved to it from then on).
void newCarFile() {
    if (!g_carVehObj || !g_carModel) { notify(NL_INFO, "MozaVI: get in a car first"); return; }
    if (g_carActive >= 0) {
        char msg[96];
        std::snprintf(msg, sizeof msg, "MozaVI: this car already uses [%s]", g_carFiles[g_carActive].name);
        notify(NL_INFO, msg);
        return;
    }
    if (!makeCarFile(g_carModel)) { notify(NL_INFO, "MozaVI: could not make the car file"); return; }
    reloadCarFiles();
}
// Car files page, "Save this car's settings" (ikt's Save entire configuration): every per-car setting as it is now,
// and the shift mode as StartMode, into the car's file (made first if the car has none).
void saveCarFile() {
    if (!g_carVehObj || !g_carModel) { notify(NL_INFO, "MozaVI: get in a car first"); return; }
    if (g_carActive < 0) {
        if (!makeCarFile(g_carModel)) { notify(NL_INFO, "MozaVI: could not make the car file"); return; }
        reloadCarFiles();
        if (g_carActive < 0) { notify(NL_INFO, "MozaVI: could not read the new car file"); return; }
    }
    const CarFile& f = g_carFiles[g_carActive];
    bool ok = true;
    for (const CarKey& k : kCarKeys) {
        char t[32];
        carKeyText(k, g_cfg, t, sizeof t);
        ok = WritePrivateProfileStringA(k.sec, k.key, t, f.path) && ok;
    }
    ok = WritePrivateProfileStringA("gearbox", "StartMode", carModeNow() == 0 ? "manual" : "auto", f.path) && ok;
    logf("car files: settings %ssaved to %s", ok ? "" : "NOT all ", f.path);
    char msg[96];
    std::snprintf(msg, sizeof msg, ok ? "MozaVI: settings saved to [%s]" : "MozaVI: could not save to [%s]", f.name);
    notify(NL_INFO, msg);
}

void logf(const char* fmt, ...);

// The game's material with this ID (nullptr: not in its table).
const Material* findMaterial(uint32_t h) {
    constexpr size_t kN = sizeof kMaterials / sizeof kMaterials[0];
    static const Material* sorted[kN];
    static bool ready = false;
    if (!ready) {
        for (size_t i = 0; i < kN; ++i) sorted[i] = &kMaterials[i];
        std::sort(sorted, sorted + kN, [](const Material* a, const Material* b) { return a->hash < b->hash; });
        ready = true;
    }
    auto it = std::lower_bound(sorted, sorted + kN, h, [](const Material* m, uint32_t v) { return m->hash < v; });
    return it != sorted + kN && (*it)->hash == h ? *it : nullptr;
}
// Its GTAMOZA surface type, or nullptr for asphalt (roads, concrete, ...) and for IDs not in the table.
const char* knownSurface(uint32_t h) {
    const Material* m = findMaterial(h);
    return m ? m->cls : nullptr;
}
// Its name without the "terrain_" prefix, for the overlays (nullptr: not in the table).
const char* materialName(uint32_t h) {
    const Material* m = findMaterial(h);
    if (!m) return nullptr;
    return !std::strncmp(m->name, "terrain_", 8) ? m->name + 8 : m->name;
}

const char* surfaceName(uint32_t h, int hit) {
    if (!hit) return "asphalt";
    if (const char* k = knownSurface(h)) return k;
    if (findMaterial(h)) return "asphalt";
    // Not in the game's table (a different game version?): logged once.
    static uint32_t seen[64];
    static int nSeen = 0;
    bool known = false;
    for (int i = 0; i < nSeen; ++i) known |= seen[i] == h;
    if (!known && nSeen < 64) {
        seen[nSeen++] = h;
        logf("unknown material 0x%08x (counted as asphalt)", h);
    }
    return "asphalt";
}

const char* combineSurface(const char* l, const char* m, const char* r) {
    auto is = [](const char* a, const char* b) { return std::strcmp(a, b) == 0; };
    const int kerbs = is(l, "kerb") + is(m, "kerb") + is(r, "kerb");
    if (kerbs >= 2) return "kerb";
    for (const char* k : {"dirt", "grass", "sand"})
        if (is(l, k) || is(m, k) || is(r, k)) return k;
    return is(m, "kerb") ? "asphalt" : m;
}

// Lane probes: centre and ±0.85 m along the car's right vector, straight down as Bridge.cs does. Each result is read
// a frame later (shape tests are asynchronous). Single odd results are held back ([debug] SurfaceSettle), so the
// surface sent, its bump and the SurfacesKey readout do not flicker.
void updateSurfaces(const Vehicle& veh, const float* right) {
    const Vector3 pos = vh::invoke<Vector3>(N_GET_ENTITY_COORDS, veh, true);
    for (int lane = 0; lane < 3; ++lane) {
        if (g_s.probe[lane] != 0) {
            uint64_t hit = 0, mat = 0;
            alignas(16) Vector3 end{}, normal{};  // the game stores them with vmovaps: 16-byte aligned or it faults
            Entity what{};
            nativeInit(N_GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL);
            nativePush64(static_cast<uint64_t>(g_s.probe[lane]));
            nativePush64(reinterpret_cast<uint64_t>(&hit));
            nativePush64(reinterpret_cast<uint64_t>(&end));
            nativePush64(reinterpret_cast<uint64_t>(&normal));
            nativePush64(reinterpret_cast<uint64_t>(&mat));
            nativePush64(reinterpret_cast<uint64_t>(&what));
            const int status = static_cast<int>(nativeCall()[0]);
            if (status == 2) {
                // A new reading replaces the lane's only after SurfaceSettle results in a row agree on it (a miss
                // and a hit, or two materials, count as different; the material of a miss is not compared).
                const int h = static_cast<int>(hit & 1);
                const uint32_t m = static_cast<uint32_t>(mat);
                auto same = [&](int h2, uint32_t m2) { return h == h2 && (!h || m == m2); };
                if (same(g_s.hit[lane], g_s.mat[lane])) {
                    g_s.mat[lane] = m, g_s.candRuns[lane] = 0;  // as before (a miss's material is still stored)
                } else {
                    g_s.candRuns[lane] = g_s.candRuns[lane] > 0 && same(g_s.candHit[lane], g_s.candMat[lane])
                                             ? g_s.candRuns[lane] + 1 : 1;
                    g_s.candHit[lane] = h, g_s.candMat[lane] = m;
                    if (g_s.candRuns[lane] >= g_surfSettle) g_s.hit[lane] = h, g_s.mat[lane] = m, g_s.candRuns[lane] = 0;
                }
                g_s.probe[lane] = 0;
            } else if (status == 0) {
                g_s.probe[lane] = 0;
            }
        }
        if (g_s.probe[lane] == 0) {
            const float off = (lane - 1) * 0.85f;  // 0 left, 1 centre, 2 right
            Vector3 a = pos, b = pos;
            a.x += right[0] * off, a.y += right[1] * off;
            b.x = a.x, b.y = a.y;
            a.z += 0.6f;
            b.z -= 2.8f;
            g_s.probe[lane] = vh::invoke<int>(N_START_SHAPE_TEST_LOS_PROBE, a, b, 1 | 16, veh, 7);  // map | objects
        }
    }
}

void injectAxis(int pad, Hash control, float value) {
    vh::invoke<bool>(N_SET_CONTROL_VALUE_NEXT_FRAME, pad, control, value);
}

// The shift-mode button's third step (2026-12-17; not in ikt): with a clutch pedal fitted, manual -> manual with the
// automatic clutch (paddles shift, the pedal is not read) -> automatic. Only while in MozaVI's manual.
bool g_seqAutoClutch = false;
bool clutchPedalLive() { return g_cfg.clutchPedal && !g_seqAutoClutch; }
bool autoClutchNow() { return (g_cfg.autoClutch && !g_cfg.clutchPedal) || g_seqAutoClutch; }

// The handbrake: the Handbrake wheel button (ikt's handbrake button), and with ClutchPedal=0 also the app's third
// pedal (with ClutchPedal=1 that pedal is the clutch). Either pulls it, so a learned button works in both setups.
// [hardware] FromApp: also the app's handbrake (its own axis or button) while the app says one is fitted.
float handbrakeIn() {
    const int d = g_cfg.btnHandbrake;
    float button = btnDown(d) ? 1.0f : 0.0f;
    if (g_cfg.hwFromApp && g_in.hwH == 1 && g_in.has && nowMs() - g_in.at < 400) button = std::max(button, g_in.hb);
    return g_cfg.clutchPedal ? button : std::max(g_in.clutch, button);
}

// The driver's clutch, 0 up .. 1 floored: the pedal with ClutchPedal=1, while the app is live (a clutch button or key
// belongs here too, so every user of the clutch follows it). Raw: also in ikt's automatic, where ikt's throttle start
// still reads its clutch input (startStopEngine uses ClutchVal, not IsClutchPressed).
// [buttons] Clutch (plan 3.26): a held wheel button is a floored clutch, with or without the pedal (ikt reads a clutch
// button only when no clutch axis is set; here the larger of the two, so the button works beside a pedal too).
// [keys] Clutch (ikt's clutch key): held is a floored clutch, as the Clutch button, with or without the app (ikt reads
// the key only while the keyboard is its input; here always, as the button).
// [controller] Clutch (batch 3 item 4, ikt's controller clutch, plan 6.6): the bound control's analog value while the
// controller drives (g_pad.clutch, 0 otherwise), as the key.
float driverClutchRaw() {
    const float key = std::max(g_cfg.keysEnable && g_kb.held[KB_CLUTCH] ? 1.0f : 0.0f, g_pad.clutch);
    if (!g_in.has || nowMs() - g_in.at >= 400) return key;
    const int d = g_cfg.btnClutch;
    const float button = btnDown(d) ? 1.0f : key;
    return clutchPedalLive() ? std::max(g_in.clutch, button) : button;
}
// ikt: the automatic treats the clutch as released everywhere (IsClutchPressed, handleRPM, the shift cut / blip and
// functionClutchCatch all ignore it there): the gearbox clutch, the full-clutch cut, creep, engine braking, cut / blip.
// [gearbox] SimpleBike (ikt): on a two-wheeler the driver's clutch is ignored (ikt sets it to 0 outside a shift; the
// shift's own clutch is g_pedal and still works).
// [gearbox] ElectricStock (ikt: electric cars have no clutch): ignored in an electric car too.
float driverClutch() {
    return g_ownAuto.load(std::memory_order_relaxed) || (g_cfg.simpleBike && g_bike) || g_s.electric ? 0.0f
                                                                                                    : driverClutchRaw();
}

void cruiseOff(bool tell) {
    if (g_s.cruiseOn && tell) logf("cruise: off"), notify(NL_INFO, "MozaVI: Cruise off");
    g_s.cruiseOn = false, g_s.cruiseThr = 0;
}

// ---- handling reader (port plan batch 2 item 19; ikt reads the handling for its shift time, plan 9.16, 1.3) ----------
// GTA VI keeps a car's handling as typed components (chassis, wheels, suspension, drivetrain...), reached through the
// first wheel object's component table (wheel +0x1168: +0x18 pointer array, +0x20 group count, +0x28 groups of 0x90
// bytes: 16 control bytes, a set top bit = empty, then 16 slots {u32 key, u32 index}) and told apart by their vtables;
// the gearbox's handling pointer (+0x8) is the drivetrain component. Layout from REDLINE's handling notes (facts only,
// gtavi-moza-re.md), matching MozaVI's own gearbox notes. Stock cars share the model's components; a car with its own
// copy (cloned, as the game does for a car with upgrades: REDLINE) is flagged.
// Read: the drivetrain's clutch rate (+0x2c, ikt's fClutchChangeRateScaleUpShift; GTA VI has one rate and a global
// downshift factor), the game's own shift timer limits (+0x84 up, +0x88 down: its gearbox update times a shift against
// them; unit not confirmed), the "wait for the revs" byte (+0xb4 == 1), and the wheels component's steering lock (+0x8,
// rad; +0xc holds 1 / lock, which checks the read). Shift times stay ikt's 900 ms / rate (shiftLenMs); the reader shows
// them with the rest on [debug] GearingInfo and in the log, and gives ikt steering the car's lock.
// Not read: ikt's transmission upgrade factor (GET_VEHICLE_MOD / GET_VEHICLE_MOD_MODIFIER_VALUE are not in this build's
// native table: port plan "Cannot port yet" 1). If GTA VI writes an upgrade into the car's own drivetrain copy, the rate
// read here already has it; not known.
constexpr uintptr_t RVA_VT_WHEELS_COMP = 0x65594c0, RVA_VT_DRIVETRAIN_COMP = 0x6559520;
constexpr uintptr_t W_COMP_TABLE = 0x1168;
constexpr uintptr_t H_SHIFT_UP_TIME = 0x84, H_SHIFT_DOWN_TIME = 0x88, H_WAIT_REVS = 0xb4;  // drivetrain component
constexpr uintptr_t HW_STEER_LOCK = 0x8, HW_STEER_LOCK_INV = 0xc;                          // wheels component
struct HandlingInfo {
    uintptr_t drv = 0, wheels = 0;   // the components (0: not found)
    bool drvChecked = false;         // the gearbox's handling pointer has the drivetrain component's vtable
    bool drvOwn = false, wheelsOwn = false;  // the car's own copies (not the model's shared ones)
    float clutchRate = 0, downScale = 0, gameUp = 0, gameDown = 0;
    bool waitRevs = false;
    float steerLock = 0;             // rad, 0: unknown
} g_hnd;
// A heap block of the game's: its header holds the low half of its own address (REDLINE's test for a car's own copy).
bool heapOwn(uintptr_t comp) { return rd<uint32_t>(comp - 0x10) == static_cast<uint32_t>(comp - 0x10); }
uintptr_t handlingComponent(uintptr_t wheel0, uintptr_t vtRva) {
    const uintptr_t t = rd<uintptr_t>(wheel0 + W_COMP_TABLE);
    const uintptr_t arr = rd<uintptr_t>(t + 0x18), gp = rd<uintptr_t>(t + 0x28);
    const uint32_t groups = rd<uint32_t>(t + 0x20);
    if (t <= 0x10000 || arr <= 0x10000 || gp <= 0x10000 || groups == 0 || groups > 64) return 0;
    for (uint32_t g = 0; g < groups; ++g) {
        const uintptr_t group = gp + g * 0x90;
        for (uintptr_t i = 0; i < 16; ++i) {
            if (rd<uint8_t>(group + i) & 0x80) continue;
            const uint32_t index = rd<uint32_t>(group + 16 + i * 8 + 4);
            if (index > 4096) continue;
            const uintptr_t comp = rd<uintptr_t>(arr + index * 8ull);
            if (comp > 0x10000 && rd<uintptr_t>(comp) == g_base + vtRva) return comp;
        }
    }
    return 0;
}
void readHandling(uintptr_t gb, uintptr_t wheel0) {
    HandlingInfo h;
    if (gb) {
        const uintptr_t d = rd<uintptr_t>(gb + G_HANDLING);
        if (d > 0x10000) {
            h.drv = d;
            h.drvChecked = rd<uintptr_t>(d) == g_base + RVA_VT_DRIVETRAIN_COMP;
            h.drvOwn = heapOwn(d);
            h.clutchRate = rd<float>(d + H_CLUTCH_RATE);
            h.gameUp = rd<float>(d + H_SHIFT_UP_TIME), h.gameDown = rd<float>(d + H_SHIFT_DOWN_TIME);
            h.waitRevs = rd<uint8_t>(d + H_WAIT_REVS) == 1;
        }
        h.downScale = rd<float>(g_base + RVA_DOWNSHIFT_RATE_SCALE);
    }
    if (wheel0) {
        h.wheels = handlingComponent(wheel0, RVA_VT_WHEELS_COMP);
        if (h.wheels) {
            h.wheelsOwn = heapOwn(h.wheels);
            const float lock = rd<float>(h.wheels + HW_STEER_LOCK), inv = rd<float>(h.wheels + HW_STEER_LOCK_INV);
            if (lock > 0.05f && lock < 1.6f && std::fabs(lock * inv - 1.0f) < 0.01f) h.steerLock = lock;
        }
    }
    g_hnd = h;
}

// [steering] Mode=ikt (ikt WheelInput DoSteering, plan 5.1 / 5.4): the steer input (-1..1) from the rim's position x
// (-1..1 over the rim's whole range): (range / soft lock) x sign(x) |x|^Gamma, clamped. *lockRad: the road-wheel angle
// that input 1 gives: AngleMax, or the car's own lock (ikt: the game's full input is the car's lock), x SteeringMult.
// iktSteerParams: the numbers alone (the direct steering channel in steerHook maps with the same ones).
void iktSteerParams(float* scale, float* gamma, float* lockRad) {
    const float range = g_cfg.wheelRange >= 90.0f ? g_cfg.wheelRange : g_in.wheelAngle >= 90.0f ? g_in.wheelAngle : 900.0f;
    const float soft = g_bike ? g_cfg.softLockBike : g_s.domain == DOM_ROAD ? g_cfg.softLockCar : g_cfg.softLockBoat;
    const float lock = g_cfg.steerAngleMax > 0.0f ? g_cfg.steerAngleMax * 0.017453293f
                       : g_hnd.steerLock > 0.0f   ? g_hnd.steerLock
                                                  : kSteerLockRad;
    *scale = range / std::max(soft, 1.0f), *gamma = g_cfg.steerGamma;
    *lockRad = std::min(lock * g_cfg.steerMult, kSteerMaxRad);
}
float iktSteer(float x, float* lockRad) {
    x = clampf(x, -1.0f, 1.0f);
    float scale, gamma;
    iktSteerParams(&scale, &gamma, lockRad);
    const float g = std::pow(std::fabs(x), gamma);
    return clampf(scale * (x < 0 ? -g : g), -1.0f, 1.0f);
}

bool padSteerActive();                               // [controller] Steering (below, with the controller layer)
float padSteer(const Vehicle& veh, float* wheelAngle);

// Bridge.cs ApplyControls, on GTA VI's control hashes. Steering goes in as the MOVE_LR axis (no direct write yet).
int viewModeNow();  // [camera] (below)
bool nativeOk(uint64_t id, const char* what);
// AutoLookBack holds the look back now (applyControls); [camera] AutoFirstPerson then shows third person, as GTA VI's
// first person turns forward again while the car moves even with the look-back control held (user 2026-12-15).
bool g_lookingBack = false;
// [camera] Reversing: R engaged, or rolling back after it (the game's gearbox leaves R for moments while the car still
// rolls back). Used by CameraMode 2 (third person) and ReverseLook (first person), whatever AutoLookBack is.
bool g_reversing = false;
bool g_fpOn = false;  // [camera] MozaVI holds first person now
void applyControls(const Vehicle& veh, float signedSpeed, float engineRadS) {
    {
        const Config& c = g_cfg;
        const float full = std::max(c.speedSteerFull, c.speedSteerFrom + 1.0f);
        g_steerSpeedMul.store(padSteerActive() ? 1.0f : 1.0f - c.speedSteer * clampf(mapf(std::fabs(signedSpeed), c.speedSteerFrom, full, 0.0f, 1.0f),
                                                            0.0f, 1.0f), std::memory_order_relaxed);
    }
    g_s.burnout = g_s.fullBrake = false;  // set again below while they hold (the hook's commands lapse on their own)
    // [input] AutoDetect with the keyboard or a controller driving: the pedals are that device's (inputOverride), so
    // the app need not be live.
    if (!g_in.has && !g_otherInput) return;
    // The app went quiet, or [input] OtherInputStock: the controller or keyboard drives the stock game: let go.
    if (g_stockInput || (!g_otherInput && nowMs() - g_in.at > 400)) {
        g_steerUntil.store(0, std::memory_order_relaxed);
        cruiseOff(true);  // not re-armed when packets come back (review)
        g_in.throttle = g_in.brake = 0;
        g_s.throttleSm = g_s.brakeSm = 0;
        g_s.reverse = g_s.stopped = g_s.needBrakeRelease = false, g_s.pedalRev = g_s.pedalRevPend = false;
        // The brake pass's commands (engine braking on the wheels, engine lock, burnout, full brake) end now, not when
        // they lapse 150 ms later.
        g_cmdEngBrake.store(0.0f, std::memory_order_relaxed), g_cmdLock.store(0.0f, std::memory_order_relaxed);
        g_cmdBurnout.store(false, std::memory_order_relaxed), g_cmdFullBrake.store(false, std::memory_order_relaxed);
        g_cmdAt.store(0, std::memory_order_relaxed);
        return;
    }
    const float steerDelta = std::fabs(g_in.steer - g_s.steerSm);
    if (steerDelta > 0.035f) g_s.steerSm = g_in.steer;
    else g_s.steerSm += (g_in.steer - g_s.steerSm) * 0.82f;
    if (std::fabs(g_s.steerSm) < 0.002f) g_s.steerSm = 0;
    g_s.throttleSm += (g_in.throttle - g_s.throttleSm) * 0.55f;
    g_s.brakeSm += (g_in.brake - g_s.brakeSm) * 0.5f;

    const float bridgeDrive = softPedal(g_s.throttleSm, 0.82f) * 0.95f;
    // [pedals] Mode=ikt (plan 3.21): ikt's shape on the pedal as it comes (no smoothing): pow(pedal, Gamma), and above
    // 1% its anti-deadzone, ADZ + (1 - ADZ) x that (ikt SetControlADZ). Below 1% nothing, as ikt injects nothing there.
    auto iktShape = [](float x, float gamma, float adz) {
        const float v = std::pow(clampf(x, 0.0f, 1.0f), gamma);
        return v > 0.01f ? adz + (1.0f - adz) * v : 0.0f;
    };
    const bool iktPedals = g_cfg.pedalMode == 1;
    const float drive = iktPedals ? iktShape(g_in.throttle, g_cfg.throttleGamma, g_cfg.throttleAdz) : bridgeDrive;
    const float brakeIn = iktPedals ? iktShape(g_in.brake, g_cfg.brakeGamma, g_cfg.brakeAdz)
                                    : softPedal(g_s.brakeSm, 0.88f) * 0.9f;
    const float absSpeed = std::fabs(signedSpeed);
    const bool brakeDown = g_s.brakeSm > 0.16f, brakeUp = g_s.brakeSm < 0.08f, gasDown = g_s.throttleSm > 0.10f;
    const bool brakeEdge = brakeDown && !g_s.brakePrev;
    g_s.brakePrev = brakeDown;

    const bool manual = g_manual.load() && g_lock.load() >= 0;
    // On water the boat's brake control reverses by itself (no stop-then-press-again for R, no held stop on the
    // handbrake): the pedals go through as they are.
    const bool water = g_s.domain == DOM_WATER;
    // BrakeReverse: ikt's automatic with no stick selector, the wheel driving.
    const uintptr_t gbNow = g_gearbox.load();
    const int revNow = gbNow ? rd<int>(gbNow + G_REVERSE) : -1;
    const bool inRNowSel = gbNow && !g_neutral.load() && g_lock.load() == revNow;
    const bool pedalSel = manual && !water && g_cfg.brakeReverse && g_ownAuto.load() && g_input == DEV_WHEEL &&
                          !(g_cfg.useShifterForAuto && g_cfg.hPattern);
    if (!pedalSel) g_pedalGearReq.store(0), g_s.pedalRevPend = false;
    if (inRNowSel && g_s.pedalRevPend) g_s.pedalRev = true, g_s.pedalRevPend = false;
    if (!pedalSel || !inRNowSel) g_s.pedalRev = false;
    if (pedalSel) {
        if (inRNowSel) {
            g_s.stopped = g_s.needBrakeRelease = false;
            if (gasDown && g_s.pedalRev) {  // the accelerator in R: back to 1st (rolling back, 1st's drive slows it, as a controller)
                g_pedalGearReq.store(2);
                g_s.pedalRev = false;
            }
        } else if (gasDown || absSpeed > 0.45f) {
            g_s.stopped = g_s.needBrakeRelease = g_s.pedalRevPend = false;
        } else {
            if (!g_s.stopped) g_s.stopped = true, g_s.needBrakeRelease = brakeDown;
            if (g_s.needBrakeRelease && brakeUp) g_s.needBrakeRelease = false;
            if (!g_s.needBrakeRelease && brakeEdge) g_pedalGearReq.store(1), g_s.pedalRevPend = true;
        }
        g_s.reverse = false;
    } else if (manual || water) {  // the paddles choose R; holding the brake at a stop just brakes (ikt)
        g_s.reverse = g_s.stopped = g_s.needBrakeRelease = false;
    } else if (gasDown || (absSpeed > 1.2f && signedSpeed > 0.5f)) {
        g_s.reverse = g_s.stopped = g_s.needBrakeRelease = false;
    } else if (absSpeed < 0.45f) {
        if (!g_s.stopped) {
            g_s.stopped = true;
            g_s.needBrakeRelease = brakeDown;
        }
        if (g_s.needBrakeRelease && brakeUp) g_s.needBrakeRelease = false;
        if (!g_s.needBrakeRelease && !g_s.reverse && brakeEdge) g_s.reverse = true;
    }

    float accelOut = drive, brakeOut = brakeIn;
    bool holdPark = false;
    // BrakeReverse's R: the brake pedal drives backwards and the accelerator does nothing (it asks for 1st above);
    // the R swap below moves this to the game's brake / reverse control.
    if (g_s.pedalRev) accelOut = brakeIn, brakeOut = 0;
    if (g_s.reverse) {
        accelOut = 0;
        brakeOut = brakeDown ? (iktPedals ? brakeIn : softPedal(g_s.brakeSm, 1.1f) * 0.80f) : 0;
    } else if (g_s.stopped && g_s.needBrakeRelease && brakeDown) {
        accelOut = brakeOut = 0;
        holdPark = true;
    }

    // Bridge.cs writes the steering angle (shaped * 50 deg) straight to the car every frame and disables MOVE_LR, so
    // the wheel always wins over a controller stick (pedals are injected instead, so triggers still work). Same here:
    // the steering hook sets the steered wheels to -shaped * 50 deg, and the shaped value also goes in as MOVE_LR.
    float shaped = clampf(g_s.steerSm, -1, 1);
    if (steerDelta > 0.03f) shaped = clampf(shaped * 1.22f, -1, 1);
    else if (std::fabs(shaped) > 0.08f && std::fabs(shaped) < 0.55f) shaped = clampf(shaped * 1.12f, -1, 1);
    float wheelAngle = -shaped * kSteerLockRad;  // bridge mode: as always
    // [steering] Mode=ikt: ikt's soft lock on the app's steer as it comes (ikt has no smoothing); the result goes to the
    // control and, times the lock, to the wheels, the same two ways as bridge mode's.
    if (g_cfg.steerMode == 1) {
        float lockRad = kSteerLockRad;
        shaped = iktSteer(g_in.steer, &lockRad);
        wheelAngle = -shaped * lockRad;
    }
    g_s.lastSentLr = shaped;
    // [steering] AntiDeadzone (ikt SetControlADZ, plan 5.3): sign x ADZ + (1 - ADZ) x input, so a small angle is not
    // lost in the game's dead zone on the control. Only the control: the wheel angle below is set directly anyway.
    const float adz = g_cfg.steerAdz;
    const float lr = adz > 0 ? (shaped > 0 ? adz : shaped < 0 ? -adz : 0.0f) + (1.0f - adz) * shaped : shaped;
    if (!g_otherInput) {
        injectAxis(0, IN_MOVE_LR, lr);  // still sent: other game systems read the control
        if (water)
            for (int pad : {0, 2}) injectAxis(pad, IN_BOAT_TURN_LR, lr);  // the boat's rudder (no steered wheels)
        // The game's wheel angle has the opposite sign to MOVE_LR.
        g_steerAngle.store(wheelAngle, std::memory_order_relaxed);
        if (g_cfg.steerMode == 1) {  // the direct steering channel maps with these between ticks (steerHook)
            float scale, gamma, lockRad;
            iktSteerParams(&scale, &gamma, &lockRad);
            g_fs.scale.store(scale, std::memory_order_relaxed), g_fs.gamma.store(gamma, std::memory_order_relaxed);
            g_fs.lock.store(lockRad, std::memory_order_relaxed);
        }
        g_fs.on.store(g_cfg.steerMode == 1, std::memory_order_relaxed);
        g_steerUntil.store(GetTickCount64() + 250, std::memory_order_relaxed);
    } else if (padSteerActive()) {
        // [controller] Steering=ikt (batch 3 item 4): ikt's pad steering, the same two ways as the wheel's.
        float padAngle = 0.0f;
        const float padLr = padSteer(veh, &padAngle);
        g_s.lastSentLr = padLr;
        g_fs.on.store(false, std::memory_order_relaxed);
        injectAxis(0, IN_MOVE_LR, padLr);
        g_steerAngle.store(padAngle, std::memory_order_relaxed);
        g_steerUntil.store(GetTickCount64() + 250, std::memory_order_relaxed);
    } else {
        // [input] AutoDetect, keyboard or controller (ikt: the last-used device steers): the game's own steering.
        g_steerUntil.store(0, std::memory_order_relaxed);
    }

    // ikt's cruise control: an integrator on the forward acceleration toward (set - speed) x 0.4, added to the
    // pedal. Off with the brake, the throttle past 20%, the clutch past 25% (ikt; the clutch pedal or the Clutch
    // button, with ClutchPedal=0 the third pedal is the handbrake and cancels as that), the handbrake, N or R; under
    // 1 m/s too, unless CruiseIkt (ikt has no speed gate).
    if (g_s.cruiseOn) {
        const bool rev = manual && !g_neutral.load() && g_lock.load() == rd<int>(g_gearbox.load() + G_REVERSE);
        if (!g_cfg.cruise || g_in.brake > 0.01f || g_in.throttle > 0.2f || driverClutchRaw() > 0.25f || handbrakeIn() > 0.55f ||
            (manual && g_neutral.load()) || rev || g_s.reverse || (!g_cfg.cruiseIkt && signedSpeed < 1.0f)) {
            g_s.cruiseOn = false;
            logf("cruise: off");
            notify(NL_INFO, "MozaVI: Cruise off");
        } else if (g_cfg.cruiseAdaptive && g_s.accActive && g_s.accBrake > 0.0f) {
            // [cruise] Adaptive (ikt UpdateAdaptive): too close to the car ahead: no throttle, cruise's own brake.
            accelOut = 0.0f, g_s.cruiseThr = 0.0f;
            brakeOut = std::max(brakeOut, g_s.accBrake);
        } else {
            // [cruise] Adaptive: the speed to hold may be the car ahead's (or between it and the set speed).
            const float target = g_cfg.cruiseAdaptive && g_s.accActive ? g_s.accTarget : g_s.cruiseSet;
            const float aT = clampf((target - signedSpeed) * 0.4f, -g_cfg.cruiseMaxAccel, g_cfg.cruiseMaxAccel);
            if (!g_shiftStart.load()) g_s.cruiseThr = clampf(g_s.cruiseThr + (aT - g_s.aFwd) * g_s.tickDt, 0.0f, 1.0f);
            accelOut = clampf(accelOut + g_s.cruiseThr, 0.0f, 1.0f);
        }
    }
    // Creep through ikt's throttle anti-deadzone (CreepADZ + (1 - CreepADZ) x creep), MozaVI's manual only. Worked out
    // before the limiter, so the limiter caps it too (it was added after, and could push the car past the cap).
    float creep = manual && g_s.creep > 0 ? g_cfg.creepAdz + (1.0f - g_cfg.creepAdz) * g_s.creep : 0.0f;
    // ikt's speed limiter (SpeedLimiter::Update): within 5 km/h of the limit, and only while the throttle is above the
    // limiter's own term, that term on (limit - speed) - acceleration caps the throttle; otherwise the term resets.
    // The throttle here is the pedal (after cruise) or the creep, whichever is larger.
    g_s.limiterActive = false;
    const float limIn = std::max(accelOut, creep);
    if (g_cfg.speedLimiter && signedSpeed > g_cfg.speedLimit - 1.389f && limIn > g_s.limTerm) {
        g_s.limTerm = clampf(g_s.limTerm + ((g_cfg.speedLimit - signedSpeed) - g_s.aFwd) * g_s.tickDt, -1.0f, 1.0f);
        const float capped = clampf(limIn + g_s.limTerm, 0.0f, 1.0f);
        if (capped < limIn) {
            g_s.limiterActive = capped < limIn - 0.02f;
            accelOut = std::min(accelOut, capped), creep = std::min(creep, capped);
        }
    } else {
        g_s.limTerm = 0;
    }
    g_s.effThrottle = accelOut;

    bool forceHandbrake = false;  // ikt's pedal rules: rolling forward in R above 2 m/s (IktPedalLogic)
    {  // [buttons] ParkingBrakeSpeed: a tap below the speed sets or lets go of the parking brake
        static bool wasDown = false;
        const bool down = g_cfg.parkingBrakeKmh > 0 && btnDown(g_cfg.btnHandbrake);
        if (down && !wasDown && (g_s.parkBrake || std::fabs(signedSpeed) * 3.6f < g_cfg.parkingBrakeKmh)) {
            g_s.parkBrake = !g_s.parkBrake;
        }
        wasDown = down;
        if (g_cfg.parkingBrakeKmh <= 0) g_s.parkBrake = false;
    }
    // [gearbox] UseShifterForAuto: P is N with the handbrake control at full (ikt subAutoShiftSelect).
    if (manual && g_ownAuto.load() && g_s.autoPark && g_neutral.load()) forceHandbrake = true;
    if (manual) {
        // ikt: limiter cut (bounce, or InGearLimiter above the gear's top speed); creep (capped by the speed limiter
        // above).
        accelOut = g_s.limCut || g_s.gearLimCut ? 0.0f : std::max(accelOut, creep);
        // Stalled or switched off: the accelerator does not drive (GTA VI still pushed the car on the throttle with
        // the engine off, so it crept up to push-start speed and "push started" from a standstill; user 2026-12-10).
        // The pedal is still read for a throttle start (gearboxExtras reads g_in.throttle).
        if (g_s.stalled || g_s.keyOff) accelOut = 0;
        // [assists] LaunchControl holding the revs: past LaunchControlRPM the accelerator is shut this tick (ikt
        // disables the accelerate control while its rpm is above the set point).
        if (g_s.lcCutAccel) accelOut = 0;
        // Engine braking: as brake input, or with [engine] EngineBrakeMode=wheel on the driven wheels in the brake-pass
        // hook (published below; while that hook is not in, as brake input).
        if (!(g_cfg.engineBrakeMode == 1 && g_brakeHooked)) brakeOut = std::max(brakeOut, g_s.engBrake);
        // ikt: in R the pedals swap (accelerator drives backwards through the game's brake/reverse control).
        const bool inR = !g_neutral.load() && g_lock.load() == rd<int>(g_gearbox.load() + G_REVERSE);
        if (!g_cfg.iktPedalLogic) {
            if (inR && g_cfg.reverseSwap) std::swap(accelOut, brakeOut);
        } else {
            // IktPedalLogic (ikt HandlePedalsGround, plan 3.18 / 3.20), by the body's forward speed, 0.5 m/s either way
            // counting as stopped. ikt's SetBrakeP / SetThrottleP / brake-light writes have no GTA VI field or native
            // yet (plan 6.26), so where ikt only writes brake pressure the pedal keeps the control MozaVI gives it.
            const float vy = signedSpeed, brk = brakeOut;
            // ikt's rolling-back tests read the driver's own pedals (WheelInput: wheelThrottleVal / wheelBrakeVal),
            // not the control value: accelOut already holds cruise and creep (creep is on while rolling back slowly
            // with the feet off), which would count as throttle and start the burnout. A stalled or switched-off engine
            // counts as no throttle, as accelOut did (no doubled drive with the engine off).
            const float pThr = g_s.stalled || g_s.keyOff ? 0.0f : drive, pBrk = brakeIn;
            const bool clutchIn = driverClutch() > 1.0f - g_cfg.clutchThreshold;  // ikt IsClutchPressed
            if (inR) {
                if (vy <= 0.5f) {
                    if (g_cfg.reverseSwap) std::swap(accelOut, brakeOut);  // reversing or stopped: as MozaVI's swap
                } else {
                    // Rolling forward in R: the throttle is never injected; up to 2 m/s nothing; above, the handbrake
                    // (unless the clutch is in) and the brake pedal on the brake control, unswapped.
                    accelOut = 0.0f;
                    brakeOut = vy > 2.0f && brk > 0.01f ? brk : 0.0f;
                    forceHandbrake = vy > 2.0f && !clutchIn;
                }
            } else if (vy <= -0.5f) {
                // Rolling back in a forward gear. ikt's full brake pressure (SetBrakeP 1.0) and its burnout's wheel
                // writes go through the brake-pass hook (batch 2 item 12, plan 3.19); without that hook only the
                // control swap of "just brake" with the clutch up is left (as before), as nothing would stop the car.
                // Needs an in-game check.
                const bool hook = g_brakeHooked;
                const bool connected = !clutchIn && !g_neutral.load();
                if (pThr <= 0.01f && pBrk > 0.01f && (connected || hook)) {
                    // ikt "just brake": the brake pedal goes to the accelerator control (the brake control there asks
                    // for reverse), so the engine pulls against the roll, and every wheel gets the full brake.
                    accelOut = brk, brakeOut = 0.0f;
                    g_s.fullBrake = hook;
                } else if (pThr > 0.01f && connected && hook) {
                    // ikt's burnout (InduceBurnout): in gear with the clutch up and the throttle on, the driven wheels'
                    // brake is let off and their drive doubled, the other wheels keep the brake pedal's brake; the
                    // pedals go to the game as they are. ABS, TCS, engine braking and the engine lock stand aside.
                    g_s.burnout = true;
                } else if (pThr > 0.01f && pBrk > 0.01f && !connected && hook) {
                    // ikt "rev and brake" (clutch in or N): the brake pedal on the accelerator (it only revs the free
                    // engine) and the full brake.
                    accelOut = brk, brakeOut = 0.0f;
                    g_s.fullBrake = true;
                }
            }
        }
        // ikt: cut and blip only while the driver's clutch is up (always in its automatic), so a driver clutching
        // through a shift keeps the throttle. ikt tests exactly 0; 2% allows for pedal noise.
        // [pedals] PhysicsThrottle / BlipMode=match: with the throttle hook in, the cut and the blip are made there at
        // every physics step instead (thrPost), so not here as well.
        const bool hookCutBlip = g_cfg.physicsThrottle && g_thrHooked;
        const bool hookMatch = g_cfg.blipMode == 1 && g_thrHooked;
        if (g_shiftStart.load() && driverClutch() < 0.02f) {
            const float pedal = g_pedal.load();
            const bool swapped = g_shiftSwapped.load();
            if (g_shiftUp.load()) {
                // ikt UpshiftCut: throttle falls away as the clutch opens, stays shut until it is back under 40%.
                if (g_cfg.upshiftCut && !hookCutBlip)
                    accelOut = !swapped ? accelOut * clampf(1.0f - pedal / 0.4f, 0.0f, 1.0f)
                                        : (pedal >= 0.4f ? 0.0f : accelOut);
            } else if (g_cfg.downshiftBlip && swapped && g_s.blipOk && !hookCutBlip && !hookMatch) {
                // ikt DownshiftBlip: full throttle while the clutch is out, easing off as it comes back in.
                accelOut = std::max(accelOut, clampf((pedal - 0.9f) / 0.1f, 0.0f, 1.0f));
            }
        }
    }
    // Engine off (the engine button, or stalled) and (nearly) stopped: the game's brake control there is its reverse,
    // which starts the engine even with auto-start disabled (user 2026-12-18: not even for a moment). The brake pedal
    // holds the car on the handbrake control instead, which does not start it; above 1 m/s the brake goes in as usual.
    if ((g_s.keyOff || g_s.stalled) && std::fabs(signedSpeed) < 1.0f && !water) {
        // (In R the pedals were swapped: the brake pedal is in accelOut by now; the accelerator is already 0.)
        if (brakeOut > 0.05f || brakeIn > 0.05f || accelOut > 0.05f) forceHandbrake = true;
        brakeOut = accelOut = 0.0f;
    }
    // The brake-pass hook's wheel commands (engine braking on the wheels, the engine lock, ikt's rolling-back burnout
    // and full brake) and the throttle hook's blip test, for MozaVI's gearbox only; refreshed every tick.
    g_cmdEngBrake.store(manual && g_cfg.engineBrakeMode == 1 ? g_s.engBrake : 0.0f, std::memory_order_relaxed);
    g_cmdLock.store(manual ? g_s.engLock : 0.0f, std::memory_order_relaxed);
    g_cmdBurnout.store(manual && g_s.burnout, std::memory_order_relaxed);
    g_cmdFullBrake.store(manual && g_s.fullBrake, std::memory_order_relaxed);
    {
        const float hbNow = g_s.parkBrake ? 1.0f : handbrakeIn();
        g_cmdHandbrake.store(g_cfg.handbrakeAnalog && g_brakeHooked && !water && hbNow > 0.01f ? hbNow : 0.0f,
                             std::memory_order_relaxed);
    }
    g_cmdAt.store(GetTickCount64(), std::memory_order_relaxed);
    g_blipOk.store(g_s.blipOk, std::memory_order_relaxed);
    g_s.outAccel = accelOut, g_s.outBrake = brakeOut;  // for the drive recorder
    {  // [pedals] FastPedals: what the brake pass may follow between ticks (fastPedals)
        const bool inRNow = manual && !g_neutral.load() && g_lock.load() == rd<int>(g_gearbox.load() + G_REVERSE);
        const bool plain = !water && !inRNow && !g_s.reverse && !holdPark && !forceHandbrake && !g_s.cruiseOn &&
                           g_s.limTerm == 0.0f && !g_s.fullBrake && !g_s.burnout;
        g_fp.thrTick.store(plain && accelOut == drive ? accelOut : -1.0f, std::memory_order_relaxed);
        g_fp.brkTick.store(plain && brakeOut == brakeIn ? brakeOut : -1.0f, std::memory_order_relaxed);
        // Bridge mode's smoothed brake only nears 0 after a release (never exactly 0): under 2% counts as off.
        g_fp.brkOnset.store(plain && brakeOut == brakeIn && brakeIn < 0.02f && signedSpeed > 2.0f,
                            std::memory_order_relaxed);
        g_fp.tickAt.store(GetTickCount64(), std::memory_order_relaxed);
    }
    for (int pad : {0, 2}) {
        injectAxis(pad, IN_ACCEL, accelOut);
        injectAxis(pad, IN_BRAKE, brakeOut);
        injectAxis(pad, IN_CAR_ACCEL, accelOut);   // GTA VI drives from these two
        injectAxis(pad, IN_CAR_BRAKE, brakeOut);
        if (water) {  // a boat drives from its own pair (the brake reverses)
            injectAxis(pad, IN_BOAT_ACCEL, accelOut);
            injectAxis(pad, IN_BOAT_BRAKE, brakeOut);
        }
        // HandbrakeAnalog (plan 3.16): the pedal as it is from 1% (the game's handbrake force likely follows its input;
        // to be confirmed in game), instead of on / off at 55%.
        const float hb = g_s.parkBrake ? 1.0f : handbrakeIn();  // [buttons] ParkingBrakeSpeed: fully on
        if (g_cfg.handbrakeAnalog && g_brakeHooked && !water) {
            // On the wheels (wheelCommands); the game's own handbrake only at the top of the pull.
            if (hb >= g_cfg.handbrakeGameAt || holdPark || forceHandbrake)
                injectAxis(pad, IN_HANDBRAKE, holdPark && !forceHandbrake && hb < g_cfg.handbrakeGameAt ? 0.9f : 1.0f);
        } else if (g_cfg.handbrakeAnalog) {
            if (hb > 0.01f || holdPark || forceHandbrake)
                injectAxis(pad, IN_HANDBRAKE, holdPark || forceHandbrake ? std::max(hb, holdPark ? 0.9f : 1.0f) : hb);
        } else if (hb > 0.55f || holdPark || forceHandbrake) {
            injectAxis(pad, IN_HANDBRAKE, forceHandbrake ? 1.0f : hb > 0.55f ? hb : 0.9f);
        }
    }
    // AutoLookBack (ikt functionAutoLookback, plan 3.23): in R the look-behind control is held, as ikt does every tick.
    // Its value is set for the next frame only, so it ends by itself when R does. On the pads the look-back button
    // (carButtons) uses, which works in GTA VI.
    // The game's gearbox leaves R for moments while the car still rolls back (user 2026-12-15: the view came forward
    // as soon as they reversed; the log showed R 0 at -4.2 m/s), so the look back starts in R and lasts while the car
    // moves backwards.
    g_reversing = g_s.inReverse || (g_reversing && signedSpeed < -0.3f);
    bool& lookingBack = g_lookingBack;
    lookingBack = g_cfg.autoLookBack && (g_s.inReverse || (lookingBack && signedSpeed < -0.3f));
    if (lookingBack)
        for (int pad : {0, 2}) injectAxis(pad, IN_LOOK_BEHIND, 1.0f);
    // Bridge.cs: if (!veh.IsEngineRunning && ...) start it (on its own pedal curve, whatever [pedals] Mode). GTA VI
    // has no engine-running native, so the engine object's speed stands in (~0 rad/s when off).
    // The engine is off for MozaVI (the engine button, or stalled) but the game started it by itself: the brake at a
    // standstill is the game's reverse input, which starts the engine even with auto-start disabled (user 2026-12-18:
    // 1st, brake, the engine came on and the pedals did nothing). Turned off again, so only the engine button (or a
    // push start) starts it. Not while the controller drives with the game's own controls.
    {
        static uint64_t lastOff = 0;
        if ((g_s.keyOff || g_s.stalled) && !g_stockInput && engineRadS > 5.0f && nowMs() - lastOff >= 250) {
            vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, false, true, true);
            if (nowMs() - lastOff > 5000) logf("engine: the game started it by itself; off again (engine button only)");
            lastOff = nowMs();
        }
    }
    if (!g_s.stalled && !g_s.keyOff && engineRadS >= 0 && engineRadS < 5.0f && (bridgeDrive > 0.05f || (g_s.reverse && brakeDown)))
        vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, true, true, false);
}

// Hazards. GTA VI keeps three indicator light states, keyed by hash: 0xe91d4563 and 0xf9c8d7fc (the two sides,
// the only ones SET_VEHICLE_INDICATOR_LIGHTS reaches) and 0x45497c0d (both sides; the game's own vehicle code sets
// all three). This makes the same request the native's worker (0x144a9d340) makes, with the third key.
constexpr uintptr_t RVA_VEH_RESOLVE = 0xd35050;     // (16-byte handle*) -> vehicle object
constexpr uintptr_t RVA_LIGHT_COMPONENT = 0x4e9dbe0; // (dword [vehicle+0x9c]) -> light component
constexpr uintptr_t RVA_LIGHT_REQUEST = 0x6be10;     // (component, const uint32_t* key, 4, on, 0, 0, callback buf)
constexpr uint8_t kResolvePro[] = {0x56, 0x48, 0x83, 0xec, 0x20, 0xe8};
constexpr uint8_t kComponentPro[] = {0x89, 0xc8, 0x25, 0x00, 0x00, 0x3e, 0x00};
constexpr uint8_t kRequestPro[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};

bool hazardCallsOk() {
    static int ok = -1;
    if (ok < 0) {
        uint8_t got[16] = {};
        ok = copyGuarded(got, g_base + RVA_VEH_RESOLVE, sizeof kResolvePro) &&
             !std::memcmp(got, kResolvePro, sizeof kResolvePro) &&
             copyGuarded(got, g_base + RVA_LIGHT_COMPONENT, sizeof kComponentPro) &&
             !std::memcmp(got, kComponentPro, sizeof kComponentPro) &&
             copyGuarded(got, g_base + RVA_LIGHT_REQUEST, sizeof kRequestPro) &&
             !std::memcmp(got, kRequestPro, sizeof kRequestPro);
        if (!ok) logf("hazards: code differs from 1.0.2.1; off");
    }
    return ok == 1;
}

void setHazards(const Vehicle& veh, bool on) {
    if (!hazardCallsOk()) return;
    using ResolveFn = uintptr_t(__fastcall*)(const void*);
    using ComponentFn = uintptr_t(__fastcall*)(uint32_t);
    using RequestFn = void(__fastcall*)(uintptr_t, const uint32_t*, uint8_t, uint8_t, uint32_t, uint32_t, void*);
    static const uint32_t kHazardKey = 0x45497c0d;
    alignas(16) uint8_t cb[0x80] = {};  // the worker passes a zeroed callback block
    const uintptr_t lock = g_base + RVA_NATIVE_LOCK;
    reinterpret_cast<void(__fastcall*)(uintptr_t)>(g_base + RVA_LOCK_ENTER)(lock);
    __try {
        alignas(16) uint8_t handle[16];
        std::memcpy(handle, &veh, sizeof handle < sizeof veh ? sizeof handle : sizeof veh);
        const uintptr_t v = reinterpret_cast<ResolveFn>(g_base + RVA_VEH_RESOLVE)(handle);
        const uintptr_t comp = v ? reinterpret_cast<ComponentFn>(g_base + RVA_LIGHT_COMPONENT)(rd<uint32_t>(v + 0x9c)) : 0;
        if (comp) reinterpret_cast<RequestFn>(g_base + RVA_LIGHT_REQUEST)(comp, &kHazardKey, 4, on ? 1 : 0, 0, 0, cb);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        logf("hazards: request faulted");
    }
    reinterpret_cast<void(__fastcall*)(uintptr_t)>(g_base + RVA_LOCK_LEAVE)(lock);
}

// [buttons] IndicatorSelfCancel (plan 6.14): MozaVI's own indicator state. The app still owns the indicator buttons
// (and its other indicator inputs); each change of its state is one press, worked out from the app's toggle rules
// (left: left on, or off if it was the only one on; right the same; both: hazards on or off), and applied to MozaVI's
// state with the same rules. So after a self-cancel the next press of that side lights it again, though the app still
// thinks it is on. Self-cancel as ikt (checkIndicatorActions): a side switched on, then the wheel past 20% of its range
// from the centre, then back under 10%: off. Hazards never cancel. Off: the app's state as it comes (today).
void indicatorState(bool& L, bool& R) {
    if (!g_cfg.indicatorSelfCancel) {
        L = g_in.indL, R = g_in.indR, g_s.indSeeded = false;
        return;
    }
    if (!g_s.indSeeded) {  // switched on, or the first packet: start from the app's state
        g_s.indSeeded = true, g_s.blinkerTicks = 0;
        g_s.ownIndL = g_s.appIndL = g_in.indL, g_s.ownIndR = g_s.appIndR = g_in.indR;
    }
    if (g_in.indL != g_s.appIndL || g_in.indR != g_s.appIndR) {
        const bool aL = g_s.appIndL, aR = g_s.appIndR, bL = g_in.indL, bR = g_in.indR;
        // 1 left, 2 right, 3 both (hazards): the press that takes the app from a to b.
        const int press = bL && bR ? 3 : bL ? 1 : bR ? 2 : aL && aR ? 3 : aL ? 1 : 2;
        bool& oL = g_s.ownIndL;
        bool& oR = g_s.ownIndR;
        if (press == 3) {
            const bool on = !(oL && oR);
            oL = oR = on;
            g_s.blinkerTicks = 0;
        } else {
            const bool wasOnlyThis = press == 1 ? (oL && !oR) : (oR && !oL);
            oL = !wasOnlyThis && press == 1, oR = !wasOnlyThis && press == 2;
            g_s.blinkerTicks = wasOnlyThis ? 0 : 1;  // ikt: a side going on starts the count
        }
        g_s.appIndL = bL, g_s.appIndR = bR;
    }
    const float dev = std::fabs(g_in.steer);  // the app's steering, -1..1 over the wheel's range, 0 centred
    if (g_s.blinkerTicks == 1 && dev > 0.2f) g_s.blinkerTicks = 2;
    if (g_s.blinkerTicks == 2 && dev < 0.1f) {
        g_s.blinkerTicks = 0;
        if (g_s.ownIndL != g_s.ownIndR) logf("indicators: %s cancelled after the turn", g_s.ownIndL ? "left" : "right");
        if (!(g_s.ownIndL && g_s.ownIndR)) g_s.ownIndL = g_s.ownIndR = false;
    }
    L = g_s.ownIndL, R = g_s.ownIndR;
}

void applyIndicators(const Vehicle& veh) {
    if (!g_in.has || nowMs() - g_in.at > 2500) return;
    bool indL = false, indR = false;
    indicatorState(indL, indR);
    // Bridge.cs probes which index is left with a readback native GTA VI does not have. Index 1 = left, tested in
    // game 2026-12-09 (left paddle lights the left signal).
    const int left = 1;
    // MozaVI port (local change): both on = GTA VI's hazard state; the side native cannot show both at once.
    const bool hazards = indL && indR;
    // While hazards are on, leave the side lights alone: setting them off each frame cancelled the hazard state.
    if (hazards != g_s.prevHazards) {
        if (hazards) {
            vh::invoke<void>(N_SET_VEHICLE_INDICATOR_LIGHTS, veh, left, false);
            vh::invoke<void>(N_SET_VEHICLE_INDICATOR_LIGHTS, veh, 1 - left, false);
        }
        if (!hazards) setHazards(veh, false);
        logf("hazards %s", hazards ? "on" : "off");
    }
    // Sent every frame, as the side lights are: one request lit both sides for a split second only (user, 2026-12-10).
    if (hazards) setHazards(veh, true);
    if (!hazards) {
        vh::invoke<void>(N_SET_VEHICLE_INDICATOR_LIGHTS, veh, left, indL);
        vh::invoke<void>(N_SET_VEHICLE_INDICATOR_LIGHTS, veh, 1 - left, indR);
    }
    g_s.prevHazards = hazards;
    if (indL != g_s.prevIndL || indR != g_s.prevIndR) logf("indicators L=%d R=%d", indL ? 1 : 0, indR ? 1 : 0);
    g_s.prevIndL = indL;
    g_s.prevIndR = indR;
}

// ---- the FFB packet (port plan batch 3 item 1; plan 5.8-5.16, 5.20, 5.21, 5.29, 5.31, 7.10) ------------------------
// ikt computes its force feedback inside the mod every frame (WheelInput PlayFFBGround / PlayFFBWater) and plays it
// through DirectInput. Here the GTAMOZA app plays the wheel, so for ikt's model in the app MozaVI sends what that model
// reads, once per script tick, as one binary UDP packet to 127.0.0.1:[ffb] PacketPort (29758): little-endian, packed,
// an FfbHead and then wheelCount FfbWheel records. "MZFB" and the version tag it; headSize and wheelSize let a reader
// skip fields added later (new fields only ever go at the end of either struct, with a new version). The layout and
// each field's meaning, for the app side, are in FFB-PACKET.md: keep the two in step.
// Only while [ffb] Model=ikt or the app asks for it ("ffbIkt":1 in its controls), so by default nothing new is sent.
#pragma pack(push, 1)
struct FfbHead {
    char magic[4];          // "MZFB"
    uint16_t version;       // kFfbVersion
    uint16_t headSize;      // sizeof(FfbHead): the wheel records start here
    uint16_t wheelSize;     // sizeof(FfbWheel)
    uint8_t wheelCount;     // wheel records after the head (0 in an idle packet; at most 6)
    uint8_t domain;         // FD_*: 0 none (idle), 1 car, 2 bike (two wheels), 3 boat, 4 aircraft, 5 train
    uint32_t seq;           // +1 per packet (wraps)
    uint32_t timeMs;        // MozaVI's clock (nowMs: Unix time in ms, low 32 bits; the JSON's "t" is the full value)
    uint32_t flags;         // FH_*
    float dt;               // s since the last script tick (0.004..0.25)
    float speed;            // m/s, GET_ENTITY_SPEED
    float velX, velY, velZ; // m/s, the body's velocity in its own axes: x right, y forward, z up
    float yawRate, pitchRate, rollRate;  // rad/s about the body's up / right / forward axes (yaw + = turning left)
    float dvX, dvY, dvZ;    // m/s, the body velocity's change since the last packet (0 on the first for a car)
    float accX, accY, accZ; // m/s2, dv / dt: the true acceleration (the JSON telemetry's is doubled for Bridge.cs)
    float collision;        // MozaVI's collision pulse 0..1 (as the JSON "collision"), and its hardness ("colHard")
    float collisionHard;
    float steerIn;          // the rim's position -1..1 over its whole range, as the app sent it (0 when not live)
    float steerOut;         // the steering MozaVI gave the game this tick, -1..1 (+ right), after [steering] Mode
    float roadWheelAngle;   // rad, mean steer angle of the steered wheels (+ left)
    float roadWheelLock;    // rad, the road-wheel angle that full steering gives (bridge 50 deg; ikt mode's lock)
    float carLock;          // rad, the car's own steering lock from its handling (0 not read)
    float rimRange;         // deg lock to lock: [steering] WheelRange, else the app's wheelAngle, else 900
    float softLock;         // deg lock to lock: [steering] SoftLockCar / SoftLockBike / SoftLockBoat for this vehicle
                            // in ikt mode; 0 in bridge mode (no soft lock wall: the steering uses the whole rim)
    float submerged;        // 0..1 GET_ENTITY_SUBMERGED_LEVEL on boats; -1 not read (not a boat)
    float steeredRestLoad;  // N, the steered wheels' mean load at rest, learnt per car (0 not yet)
    float latSlipOpt;       // rad, the tyres' best slip angle: [assists] ESPLateralOpt (GTA VI's handling field unknown)
    uint8_t surface, surfL, surfMid, surfR;  // FS_*: the surface sent (combined) and the three lane probes'
    uint8_t steerMode;      // [steering] Mode: 0 bridge, 1 ikt
    uint8_t wheelsDown;     // wheels touching the ground
    uint8_t reserved[2];
    // Version 2 (batch 3 item 3, boats): ikt's SteeringMult as it applies to this vehicle (ikt PlayFFBWater divides the
    // yaw rate by it): [steering] SteeringMult in ikt mode, 1 in bridge mode (which has none).
    float steerMult;
    // Version 3 (2026-12-16): the game's tyre model, valid with FH_TYRE_KNOWN (else 1, 1). tyreGrip: the steered tyres'
    // mean grip, their active block's peak friction over their road peak (1 on the road block, less off-road);
    // frontAlign: 1 up to their peak slip angle, falling to 0 at 2.5 x the peak (FrontTyreFeel).
    float tyreGrip;
    float frontAlign;
};
struct FfbWheel {
    uint8_t flags;          // FW_*
    uint8_t corner;         // wheelCorner: 0 front left, 1 front right, 2 rear left, 3 rear right
    uint16_t reserved;
    float slipAngle;        // rad, atan2(vLat, |vLong|): + when the wheel moves to the left of where it points
    float vLat;             // m/s, the wheel's velocity across its heading (+ left), from the body's motion
    float vLong;            // m/s, the same along its heading (+ forward)
    float contactVLong;     // m/s, the game's contact longitudinal velocity (wheel +0xb94)
    float tyreSpeed;        // m/s, spin (+0x14) x radius (+0x1290), signed as the game's spin
    float slipRatio;        // the game's slip ratio (+0xb64): (tyre speed - contactVLong) / max(0.3, |contactVLong|)
    float load;             // N, normal load (+0xbbc)
    float steerAngle;       // rad, the wheel's steer angle (+0x11d4, + left)
    float compression;      // m, suspension compression (+0x80; 0 in the air)
    float compSpeed;        // m/s, its change per second since the last packet (+ compressing)
    float posX, posY;       // m, the wheel's place in the body (x right, y forward): from its bone, or nominal
    // Version 3 (2026-12-16): the game's tyre model (GameTyre), 0 without FH_TYRE_KNOWN or when this tyre cannot be read.
    float gameSlip;         // rad, the lateral slip angle the game's tyre force uses (atan of +0xb60; the game's sign)
    float peakSlip;         // rad, the tyre's peak slip angle (atan of +0xb70)
    float peakRatio;        // the tyre's peak slip ratio (+0xb74)
    float grip;             // the tyre's grip (GameTyre::grip)
    float forceLat;         // N, the game's lateral tyre force (same sign as gameSlip)
    float forceLong;        // N, the game's longitudinal tyre force
    float temp;             // deg C, tyre temperature (+0xbd8)
};
#pragma pack(pop)
static_assert(sizeof(FfbHead) == 148 && sizeof(FfbWheel) == 80, "FFB packet layout: update FFB-PACKET.md too");
constexpr uint16_t kFfbVersion = 3;  // 1: the 136-byte head (batch 3 item 1); 2: + steerMult (item 3); 3: tyre model
enum FfbDomain { FD_NONE, FD_CAR, FD_BIKE, FD_BOAT, FD_AIR, FD_RAIL };
enum FfbHeadFlag : uint32_t {
    FH_DRIVING = 1u << 0,         // the player drives this vehicle (an idle packet has none of these bits)
    FH_ENGINE_KNOWN = 1u << 1,    // the drivetrain hook sees the car, so FH_ENGINE_RUNNING means something
    FH_ENGINE_RUNNING = 1u << 2,  // engine turning (ikt doubles its damper with the engine off)
    FH_AIRBORNE = 1u << 3,        // not on all its wheels (IS_VEHICLE_ON_ALL_WHEELS false)
    FH_PLACES_BONES = 1u << 4,    // posX / posY are from the wheel bones (else nominal: +-0.8 m, +-1.3 m)
    FH_BURST_KNOWN = 1u << 5,     // FW_BURST / FW_BURST_FULL were read
    FH_IN_WATER = 1u << 6,        // submerged > 0.1 (ikt's test for its water model)
    FH_APP_INPUT = 1u << 7,       // the app's controls are live (steerIn is the rim)
    FH_SRC_INI = 1u << 8,         // sent because [ffb] Model=ikt
    FH_SRC_APP = 1u << 9,         // sent because the app asked ("ffbIkt":1)
    FH_STALLED = 1u << 10,        // MozaVI's stall
    FH_NEW_CAR = 1u << 11,        // first packet for this vehicle (or since the packet was off): reset filters
    FH_OTHER_INPUT = 1u << 12,    // [input] AutoDetect: the keyboard or a controller drives (ikt plays no wheel FFB);
                                  // with [controller] Enable on, only while [controller] WheelFfbOff is on too
    FH_TYRE_KNOWN = 1u << 13,     // version 3: the game's tyre model was read (latSlipOpt is its peak; tyre fields)
};
enum FfbWheelFlag : uint8_t {
    FW_DOWN = 1u << 0,       // touching the ground (+0xa0)
    FW_STEERED = 1u << 1,    // +0x1198 bit 0x8
    FW_DRIVEN = 1u << 2,     // +0x1198 bit 0x10
    FW_LEFT = 1u << 3,       // +0x1198 bit 0x2
    FW_FRONT = 1u << 4,      // corner 0 or 1
    FW_BURST = 1u << 5,      // IS_VEHICLE_TYRE_BURST (not completely): a burst or flat tyre
    FW_BURST_FULL = 1u << 6, // IS_VEHICLE_TYRE_BURST (completely)
    FW_HANDBRAKE = 1u << 7,  // +0x1198 bit 0x4 (a handbrake wheel)
};
// Surfaces (FS_*): MozaVI's surface names (the app's five; a miss or an unknown material reads asphalt).
uint8_t ffbSurfaceId(const char* s) {
    static const char* const kNames[] = {"asphalt", "kerb", "dirt", "grass", "sand"};
    for (int i = 0; i < 5; ++i)
        if (std::strcmp(s, kNames[i]) == 0) return static_cast<uint8_t>(i + 1);
    return 0;  // "none"
}

// Whether the packet goes out this tick: 1 [ffb] Model=ikt, 2 the app asks ("ffbIkt":1 in controls seen within 1 s),
// 0 neither. Logged on change. Off: the next packet starts fresh (FH_NEW_CAR).
int ffbSource() {
    const int src = g_cfg.ffbModel == 1 ? 1 : g_in.has && g_in.ffbIkt && nowMs() - g_in.at < 1000 ? 2 : 0;
    if (src != g_s.ffbSource) {
        logf("FFB packet: %s", src == 1   ? "on ([ffb] Model=ikt), UDP 127.0.0.1"
                               : src == 2 ? "on (the app plays ikt's model), UDP 127.0.0.1"
                                          : "off");
        if (src) logf("FFB packet: to port %d, %d-byte head + %d bytes a wheel, version %d", g_cfg.ffbPort,
                      static_cast<int>(sizeof(FfbHead)), static_cast<int>(sizeof(FfbWheel)), kFfbVersion);
        g_s.ffbSource = src;
    }
    if (!src) g_s.ffbFor = 0;
    return src;
}

void ffbSend(const void* p, int len) {
    if (g_tx == INVALID_SOCKET) return;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<u_short>(g_cfg.ffbPort));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // this computer only
    sendto(g_tx, static_cast<const char*>(p), len, 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
}

FfbHead ffbHeadInit(int src) {
    FfbHead h{};
    std::memcpy(h.magic, "MZFB", 4);
    h.version = kFfbVersion;
    h.headSize = static_cast<uint16_t>(sizeof(FfbHead));
    h.wheelSize = static_cast<uint16_t>(sizeof(FfbWheel));
    h.seq = ++g_s.ffbSeq;
    h.timeMs = static_cast<uint32_t>(nowMs());
    h.flags = src == 1 ? FH_SRC_INI : FH_SRC_APP;
    h.submerged = -1.0f;
    h.steerMult = 1.0f;
    h.tyreGrip = 1.0f, h.frontAlign = 1.0f;
    return h;
}

// Not driving (on foot, a passenger, IktDomains' aircraft, PlayerCheck's pause): a head with no driving bit and no
// wheels, so the app lets the wheel go (ikt plays no FFB then).
void sendFfbIdle() {
    const int src = ffbSource();
    if (!src) return;
    g_s.ffbFor = 0;
    FfbHead h = ffbHeadInit(src);
    if (g_in.has && nowMs() - g_in.at < 400) h.flags |= FH_APP_INPUT;
    ffbSend(&h, static_cast<int>(sizeof h));
}

void emitIdle() {
    sendFfbIdle();  // batch 3 item 1: only while the FFB packet is on
    g_s.prevSpeed = 0;
    g_s.prevLv = Vector3{};
    g_s.prevSurfMid = "asphalt";
    g_s.prevWheelsDown = 4;
    g_s.prevBody = -1;
    g_s.prevT = 0;
    char json[640];
    const int n = std::snprintf(
        json, sizeof json,
        "{\"v\":2,\"t\":%llu,\"inVehicle\":false,\"speed\":0,\"rpm\":0,\"gear\":0,\"steer\":0,\"throttle\":0,"
        "\"brake\":0,\"lateral\":0,\"yawRate\":0,\"wheelSlip\":0,\"collision\":0,\"colHard\":0.55,\"bump\":0,"
        "\"surface\":\"none\",\"vehicle\":\"\",\"wheelSpeed\":0,\"accelFwd\":0,\"accelLat\":0,\"pitchRate\":0,"
        "\"rollRate\":0,\"airborne\":false,\"wheelsDown\":0,\"tireHeat\":0,\"surfL\":\"none\",\"surfR\":\"none\","
        "\"matId\":0,\"ctrl\":%s,\"pkt\":%u}",
        static_cast<unsigned long long>(nowMs()), g_in.has ? "true" : "false", g_in.packets);
    if (n > 0 && n < static_cast<int>(sizeof json)) sendTelemetry(json, n);
}

// F11 (F9 is larp's performance overlay, F10 its menu): on-screen surface readout (a test aid for sorting materials): each probe's material ID and what MozaVI makes of
// it, and the surface sent. While it is on, every change is logged too.
std::atomic<bool> g_showSurfaces{false};

// Keys for the settings menu, from the game's window thread to the script tick.
std::mutex g_keyLock;
UINT g_keys[16];
int g_nKeys = 0;
std::atomic<bool> g_menuOpen{false};

void onKey(DWORD key, WORD, BYTE, BOOL, BOOL, BOOL wasDown, BOOL isUp) {
    if (isUp) return;
    if (g_surfKey && key == g_surfKey && !wasDown) g_showSurfaces.store(!g_showSurfaces.load());
    // [menu] CheatString (ikt's menu cheat): the last letters and digits typed; when they end in it, the menu opens
    // (only opens, as ikt's; its key closes it).
    bool cheat = false;
    // (virtual keys 'A'..'Z' and '0'..'9' only: the numpad and F keys sit at 0x60..0x87, where ASCII has letters)
    if (g_cheat[0] && !wasDown && ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9'))) {
        static char typed[32];
        static size_t nt = 0;
        if (nt == sizeof typed - 1) std::memmove(typed, typed + 1, --nt);
        typed[nt++] = static_cast<char>(std::tolower(static_cast<int>(key))), typed[nt] = 0;
        const size_t nc = std::strlen(g_cheat);
        if (nt >= nc && std::memcmp(typed + nt - nc, g_cheat, nc) == 0) cheat = !g_menuOpen.load(), nt = 0;
    }
    // The menu: its key (no repeat); while it is open, the arrows / numpad / Enter / BackKey (held keys repeat).
    // BackKey becomes VK_BACK, the menu's own "back"; the real Backspace is ignored unless it is BackKey.
    const bool menuKey = (key == g_menuKey && !wasDown) || cheat;
    if (!menuKey && !g_menuOpen.load()) return;
    UINT k = menuKey ? 0xFFFF : key;
    if (!menuKey) {
        if (key == g_backKey) k = VK_BACK;
        else if (key == VK_BACK) return;
    }
    std::lock_guard<std::mutex> lock(g_keyLock);
    if (g_nKeys < 16) g_keys[g_nKeys++] = k;
}

void showSurfaces(const char* sent) {
    static uint32_t lastMat[3];
    static int lastHit[3] = {-1, -1, -1};
    if (!g_showSurfaces.load()) { lastHit[0] = lastHit[1] = lastHit[2] = -1; return; }
    static const char* const kLane[3] = {"L", "M", "R"};
    char lines[3][64];
    bool changed = false;
    for (int i = 0; i < 3; ++i) {
        const uint32_t m = g_s.mat[i];
        const int hit = g_s.hit[i];
        const char* k = hit ? knownSurface(m) : nullptr;
        const char* nm = hit ? materialName(m) : nullptr;
        if (!hit) std::snprintf(lines[i], sizeof lines[i], "%s  no hit       (asphalt)", kLane[i]);
        else if (nm) std::snprintf(lines[i], sizeof lines[i], "%s  %s  (%s)", kLane[i], nm, k ? k : "asphalt");
        else std::snprintf(lines[i], sizeof lines[i], "%s  0x%08x  (unknown -> asphalt)", kLane[i], m);
        changed |= hit != lastHit[i] || (hit && m != lastMat[i]);
        lastMat[i] = m, lastHit[i] = hit;
    }
    drawText("MozaVI surfaces (F11 hides)", 0.01f, 0.30f, 0.02f, 0xFFFF80FF, 0);
    for (int i = 0; i < 3; ++i) drawText(lines[i], 0.01f, 0.33f + 0.03f * i, 0.02f, 0xFFFFFFFF, 0);
    char sentLine[48];
    std::snprintf(sentLine, sizeof sentLine, "sent: %s", sent);
    drawText(sentLine, 0.01f, 0.42f, 0.02f, 0x80FF80FF, 0);
    if (changed) logf("surface: %s | %s | %s -> %s", lines[0], lines[1], lines[2], sent);
}

// Manual gearbox, per tick: paddle presses move the held gear; both paddles toggle manual / automatic.

// Shift time as ikt: 0.9 / clutch rate (the game raises the clutch from 0.1 to 1 at that rate).
int shiftLenMs(uintptr_t gb, bool up) {
    const uintptr_t h = rd<uintptr_t>(gb + G_HANDLING);
    float rate = h > 0x10000 ? rd<float>(h + H_CLUTCH_RATE) : 0.0f;
    if (!up) rate *= rd<float>(g_base + RVA_DOWNSHIFT_RATE_SCALE);
    if (!(rate > 0.3f && rate < 30.0f)) rate = 3.6f;  // 250 ms
    return static_cast<int>(900.0f / (rate * g_cfg.clutchRateMult));
}

// Road speed at the given engine speed in gear g (ikt: DriveMaxFlatVel / ratio): engine / (ratio x final) x radius.
float gearSpeedAt(uintptr_t gb, float engineRad, int g, float radius) {
    if (!gb || g < 0 || g > 15) return 0;
    if (!(radius > 0.05f && radius < 2.0f)) radius = 0.35f;
    const uintptr_t ratios = rd<uintptr_t>(gb + G_RATIOS);
    const float r = ratios > 0x10000 ? std::fabs(rd<float>(ratios + 4 * g)) * rd<float>(gb + 0x78) : 0.0f;
    return r > 0.01f ? engineRad / r * radius : 0.0f;
}
float gearTopSpeed(uintptr_t gb, float topRad, int g, float radius) { return gearSpeedAt(gb, topRad, g, radius); }

// ATCU (ikt AtcuGearbox parsePowerIntersectionRpm, by Nyconing): the rpm gear g shifts up at, from the gear spacing
// alone (no torque curve): 1.0 in top gear; 0.99 when the next gear is much taller (its ratio under 0.6 x this one);
// otherwise from 0.8 (next ratio close to this one) to 1.0 (next ratio at 0.6 x), linear in between. The speed it
// gives in gear g is that fraction of the gear's top speed (ikt rpmPredictSpeed: DriveMaxFlatVel / ratio x rpm).
float atcuShiftPoint(uintptr_t gb, int g, int topGear) {
    if (g >= topGear) return 1.0f;
    const uintptr_t ratios = rd<uintptr_t>(gb + G_RATIOS);
    const float cur = ratios > 0x10000 ? std::fabs(rd<float>(ratios + 4 * g)) : 0.0f;
    if (cur <= 0.01f) return 1.0f;
    const float next = std::fabs(rd<float>(ratios + 4 * (g + 1)));
    if (next < 0.6f * cur) return 0.99f;
    // (ikt does not clamp; a next gear shorter than this one, which a sane table never has, would go below 0.8)
    return std::max(0.5f, 0.8f + 0.2f * (1.0f - (next - 0.6f * cur) / (0.4f * cur)));
}

// The gear to come back to after a hiccup (the app or the drivetrain hook quiet for a moment).
void holdGear() {
    if (g_lock.load() >= 0) g_s.heldGear = g_shiftStart.load() ? g_next.load() : g_lock.load(), g_s.heldNeutral = g_neutral.load();
}

// ikt's automatic from N to D while rolling ([auto] NeutralToDrive=smart, MozaVI's choice; ikt always takes 1st):
// the lowest gear that keeps the engine under 90% at this road speed.
int autoGearFor(uintptr_t gb, int first, int topGear, float topRad) {
    for (int g = first; g <= topGear; ++g) {
        const float t = gearTopSpeed(gb, topRad, g, g_s.radiusPrev);
        if (t > 0 && g_s.wheelSpeedPrev / t <= 0.9f) return g;
    }
    return topGear;
}

// ikt's extras start over (another car, or back in the seat).
void resetExtras() {
    // [engine] DisableAutostart: an engine left off on getting in stays off (this runs again as the new car is seen).
    if (g_s.entryKeyOff && g_s.keyOff && !g_s.stalled) {
        g_s.entryKeyOff = false;
    } else {
        if (g_s.stalled || g_s.keyOff) g_s.needStart = true;  // off with auto-start disabled: gearboxExtras starts it
        g_s.keyOff = false;
    }
    g_s.engLock = 0, g_s.engLockPrev = false, g_s.burnout = g_s.fullBrake = false;
    g_s.stalled = false, g_s.stallProgress = 0, g_s.limSince = 0, g_s.limCut = false, g_s.throttleHang = 0;
    g_s.lastAutoShift = g_s.lastUpshift = g_s.lastAutoDown = 0, g_s.refusedUntil = 0, g_s.creep = g_s.engBrake = 0, g_s.blipOk = false;
    g_s.gearLimCut = false, g_s.pendingDamage = 0;
}

void startShift(uintptr_t gb, int to, bool up) {
    if (g_shiftStart.load()) g_lock.store(g_next.load());  // a shift in progress: commit it (ikt)
    g_next.store(to);
    g_shiftUp.store(up);
    g_shiftLen.store(shiftLenMs(gb, up));
    g_shiftSwapped.store(false);
    g_shiftStart.store(nowMs());
}

// End a shift in progress in its target gear (ikt: a new shift or a mode change never drops the pending gear).
void commitShift() {
    if (g_shiftStart.load()) g_lock.store(g_next.load());
    g_shiftStart.store(0);
}

// Both-paddle combo (MozaVI's mode switch): the app counts each paddle of it as a press too, and the first paddle
// usually lands a tick (~52 ms) before the second. So the gearbox is noted before each tick's presses, and a combo
// within 250 ms puts it back: the combo only switches the mode.
void notePaddleUndo(uintptr_t gb, bool ups, bool downs) {
    auto& u = g_s.undo;
    u.at = nowMs(), u.gb = gb, u.start = g_shiftStart.load();
    u.lock = g_lock.load(), u.next = g_next.load(), u.len = g_shiftLen.load();
    u.neutral = g_neutral.load(), u.up = g_shiftUp.load(), u.swapped = g_shiftSwapped.load();
    u.ups = ups, u.downs = downs;
}
// comboUp / comboDown: the combo's own tick holds that paddle's press. The app counts the mode in the same sample as
// the second paddle's rising edge, so only the other paddle can have landed earlier; a noted press of a paddle that
// is in the combo tick (both in the same tick, or a real shift just before) is not the combo's and stays.
bool undoPaddlePress(uintptr_t gb, bool comboUp, bool comboDown) {
    auto& u = g_s.undo;
    const bool combosPress = (!comboUp && u.ups) || (!comboDown && u.downs);
    const bool ok = u.at && gb == u.gb && nowMs() - u.at <= 250 && u.lock >= 0 && combosPress;
    u.at = 0;
    if (!ok) return false;
    // ikt's automatic: every paddle change there goes in or out of N; none did, so a shift running is the automatic's
    // own and is left alone.
    if (g_ownAuto.load() && g_neutral.load() == u.neutral) return true;
    // The press's shift has already swapped (at 10%, ~25 ms in) or, with a fast clutch, finished: the car is in the
    // new gear. Pinning the old gear now would close the clutch on it at once (a clutchless change: a surge after a
    // downshift's blip, a jolt after an upshift). So it goes back through the clutch, as a press the other way would.
    // N and R changes are direct anyway (ikt), so those are cancelled below.
    const uint64_t start = g_shiftStart.load();
    const bool pressShift = start && start != u.start;
    const bool moved = !u.neutral && !g_neutral.load() && (pressShift ? g_shiftSwapped.load() : !start);
    if (moved) {
        const int was = u.start ? u.next : u.lock;           // chosen before the press (a shift then: its target)
        const int cur = start ? g_next.load() : g_lock.load();  // next: the hook stores lock just after swapped
        if (was != cur) startShift(gb, was, was > cur);
        return true;
    }
    // Not swapped yet (still in the old gear) or no shift: cancel, back to the state noted.
    g_shiftStart.store(0);
    g_lock.store(u.lock), g_neutral.store(u.neutral);
    if (u.start) {
        g_next.store(u.next), g_shiftUp.store(u.up), g_shiftLen.store(u.len), g_shiftSwapped.store(u.swapped);
        g_shiftStart.store(u.start);
    }
    return true;
}

// Paddle presses made while MozaVI was not reading them (on foot, app quiet): dropped, not shifted later.
void syncPaddles() { g_s.lastUp = g_in.gearUp, g_s.lastDown = g_in.gearDown, g_s.lastMode = g_in.gearMode; }

// [gearbox] HPattern: MozaVI's manual shifts by H-pattern now. With a controller driving ([input] AutoDetect) it is
// sequential instead (ikt BlockHShift, on by default, switches H to sequential for a controller).
// Not in the shift-mode button's "manual, automatic clutch" step (g_seqAutoClutch): that one shifts on the paddles,
// sequentially, with the H-shifter fitted too (it stayed in neutral on the paddles there: user, 2026-12-18).
bool hPatternActive() {
    return g_cfg.hPattern && g_manual.load() && !g_ownAuto.load() && g_input != DEV_PAD && !g_seqAutoClutch;
}
// Batch 2, defined with the wheel buttons below: the H-pattern slots and keys, and the automatic's P / R / N / D.
void hPatternTick(uintptr_t gb, int rev, int first, int topGear, float top);
bool seqStickTick(int rev, int first);
bool autoSelectTick(uintptr_t gb, int rev, int first, int topGear, float top, float speed);

// Paddle presses, as ikt's sequential mode: up R -> N -> 1 -> ... top; down top ... 1 -> N -> R.
// [buttons] DriveByAim / DriveByFire: set and in the automatic (ikt's or the game's gearbox).
bool driveByActive() {
    return (g_cfg.btnDriveByAim > 0 || g_cfg.btnDriveByFire > 0) && (!g_manual.load() || g_ownAuto.load());
}

// Both paddles toggle manual / automatic (automatic = the game's own gearbox).
void updateManual(uintptr_t gb, int engaged, int rev, int first, float top, float speed) {
    // ([input] AutoDetect: the keyboard or a controller drives without the app; there are no paddle counters then.)
    if (!g_gbxHooked || (!g_in.hasGear && !g_otherInput)) return;
    // First packet, or the app restarted (its counters went back toward 0): take the counters as they are, no
    // presses (review: a restart gave 4 up + 4 down shifts and a mode flip).
    if (!g_s.gearSeen || static_cast<int32_t>(g_in.gearUp - g_s.lastUp) < 0 ||
        static_cast<int32_t>(g_in.gearDown - g_s.lastDown) < 0 || static_cast<int32_t>(g_in.gearMode - g_s.lastMode) < 0) {
        g_s.gearSeen = true;
        syncPaddles();
    }
    const int count = rd<int>(gb + G_COUNT);
    const int topGear = count - 1;
    // A car with one gear index or none (or a bad read) is never pinned: the blocks below that set a gear skip it
    // (they ran before this check, so turning MT on or switching mode in such a car locked its gear).
    const bool gearsOk = count > 1 && count <= 16;
    if (g_s.mtOnReq) {  // ikt's MT just turned on: the game's gear, in N if DefaultNeutral (ikt keeps LockGear)
        g_s.mtOnReq = false;
        g_shiftStart.store(0);
        if (gearsOk) {
            g_lock.store(engaged);
            // ikt's toggle re-reads its settings, so N = DefaultNeutral; MozaVI also gives N in R unless
            // NeutralOnEnableInR=0.
            g_neutral.store(g_cfg.defaultNeutral || (g_cfg.neutralOnEnableInR && engaged == rev));
            g_s.lastGearbox = gb, g_s.entered = false, g_s.heldGear = engaged, g_s.heldNeutral = g_neutral.load();
        }
    }
    // both paddles (the app's counter); not while they aim and fire ([buttons] DriveByAim / DriveByFire)
    const bool driveBy = driveByActive();
    const bool combo = g_in.gearMode != g_s.lastMode && !driveBy;
    const bool modeChange = combo || g_s.modeReq > 0;
    g_s.lastMode = g_in.gearMode;
    if (modeChange && (g_mtOff.load() || (g_s.modeReq == 0 && !g_cfg.bothPaddlesMode))) g_s.modeReq = 0;
    // Both paddles that switch the mode are not shifts too: this tick's presses are dropped and the press just before
    // (the first paddle, often a tick earlier) is undone. This tick's presses are counted first: the combo needs to
    // know which paddles it holds.
    uint32_t ups = g_in.gearUp - g_s.lastUp, downs = g_in.gearDown - g_s.lastDown;
    bool dropPresses = false;
    if (combo && !g_mtOff.load() && g_cfg.bothPaddlesMode) {
        dropPresses = true;
        if (g_manual.load() && undoPaddlePress(gb, ups > 0, downs > 0))
            logf("gearbox: both paddles: the press before them undone");
    }
    // The shift-mode button with a clutch pedal fitted: manual (the pedal) -> manual with the automatic clutch, before
    // the automatic (g_seqAutoClutch, above).
    bool clutchStep = false;
    if (modeChange && !g_mtOff.load() && (g_s.modeReq > 0 || g_cfg.bothPaddlesMode) && g_cfg.clutchPedal &&
        g_manual.load() && !g_ownAuto.load() && !g_seqAutoClutch) {
        g_s.modeReq = 0, clutchStep = true;
        g_seqAutoClutch = true;
        logf("gearbox: MANUAL, automatic clutch (the clutch pedal is not read)");
        notify(NL_INFO, "MozaVI: Sequential, auto clutch");
    }
    if (!clutchStep && modeChange && !g_mtOff.load() && (g_s.modeReq > 0 || g_cfg.bothPaddlesMode)) {
        // ikt's shift-mode button, or both paddles: manual <-> automatic (ikt's or the game's, per MozaVI.ini)
        g_s.modeReq = 0;
        g_seqAutoClutch = false;
        // ikt's mode switch leaves a running shift to finish (plan 1.4): between MozaVI's manual and ikt's automatic
        // the hook goes on with it through its clutch. Only to or from the game's gearbox is it ended, in its target
        // gear (the gear pin follows the game's gear below, and a shift left behind would commit later).
        if (!(g_manual.load() && g_cfg.iktAuto)) commitShift();
        if (gearsOk && g_lock.load() < 0 && g_s.heldGear >= 0 && gb == g_s.lastGearbox && !g_s.entered)  // after a hiccup (review)
            g_lock.store(g_s.heldGear), g_neutral.store(g_s.heldNeutral);
        // Between MozaVI's manual and ikt's automatic the gear and N stay (ikt; except that leaving H in a gear above
        // 1st clears N, below); from or to the game's gearbox, carry on in the gear the game is in.
        if (gearsOk && !(g_manual.load() && g_cfg.iktAuto)) g_neutral.store(false), g_lock.store(engaged);
        g_s.lastGearbox = gb;
        g_s.entered = false, g_s.heldGear = g_shiftStart.load() ? g_next.load() : g_lock.load();  // not a new start
        g_s.heldNeutral = g_neutral.load();
        g_s.undo.at = 0;
        g_s.hSync = true, g_s.autoPark = false;  // H: the slot held now is not a shift; P ends with the automatic
        const bool toAuto = g_manual.load() && !g_ownAuto.load();
        g_ownAuto.store(toAuto && g_cfg.iktAuto);
        g_manual.store(!toAuto || g_cfg.iktAuto);
        const bool h = !toAuto && hPatternActive();
        logf("gearbox: %s (gear index %d)",
             !toAuto ? (h ? "MANUAL (H-pattern)" : "MANUAL") : g_cfg.iktAuto ? "automatic (ikt)" : "automatic (game)",
             engaged);
        notify(NL_INFO, !toAuto ? (h ? "MozaVI: H-pattern" : "MozaVI: Sequential") : "MozaVI: Automatic");
    }
    g_s.lastUp = g_in.gearUp, g_s.lastDown = g_in.gearDown;
    if (dropPresses || driveBy) ups = downs = 0;  // drive-by: the paddles aim and fire, no shifts
    // ikt setShiftMode: leaving H in a gear above 1st clears N, so the car drives on in that gear (H keeps the gear
    // under N: the lever in the neutral gate, a miss-shift). Any way out of H counts: the mode switch above, HPattern
    // turned off (menu, MT_SetShiftMode, a car file), a controller taking over. A gear pinned this tick or before.
    {
        const bool hNow = hPatternActive();
        if (g_s.hWas && !hNow && gearsOk && g_neutral.load()) {
            const int cur = g_shiftStart.load() ? g_next.load() : g_lock.load();
            if (cur > first && cur != rev) {
                g_neutral.store(false), g_s.heldNeutral = false;
                logf("gearbox: left H-pattern in gear index %d: out of N (ikt)", cur);
            }
        }
        g_s.hWas = hNow;
    }
    // [gearbox] IgnoreShiftsUI (after ikt's Controller.IgnoreShiftsUI / isUIActive, which covers pad shifts only; here
    // the wheel paddles, MozaVI's extension): paddle presses made while the phone is out or MozaVI's menu is open are
    // dropped, in the manual and in ikt's automatic (R / N / D) alike.
    if (g_cfg.ignoreShiftsUi && (ups || downs) && (g_phoneOpen || g_menuOpen.load())) {
        logf("gearbox: %u up / %u down press(es) ignored: %s open (IgnoreShiftsUI)", ups, downs,
             g_phoneOpen ? "phone" : "menu");
        ups = downs = 0;
    }
    if (!gearsOk) {  // released, never pinned (ikt: no gears to hold)
        g_lock.store(-1), g_shiftStart.store(0);
        g_fromStock = false;  // nothing to carry on in; the next car starts as new
        return;
    }
    if (!g_manual.load()) { g_fromStock = false; return; }  // the game's gearbox: nothing to carry on
    if (g_fromStock) {
        // [input] OtherInputStock: the controller or keyboard drove the stock game; the wheel carries on in the gear the
        // game is in (not N, not the gear held before), in this car or one entered meanwhile.
        g_fromStock = false;
        const bool newCar = gb != g_s.lastGearbox || g_s.entered || g_s.heldGear < 0;
        g_s.lastGearbox = gb, g_s.entered = false;
        g_shiftStart.store(0);
        g_lock.store(engaged);
        g_neutral.store(false);
        g_s.heldGear = engaged, g_s.heldNeutral = false;
        g_s.hSync = true, g_s.autoPark = false;
        if (newCar) resetExtras();
        logf("gearbox: the wheel again, carrying on in the game's gear (index %d)%s", engaged, newCar ? ", new car" : "");
    } else if (gb != g_s.lastGearbox || g_s.entered || g_s.heldGear < 0) {
        // Another car, or back in the driver's seat: neutral (ikt default), and the extras start over.
        g_s.lastGearbox = gb, g_s.entered = false;
        g_shiftStart.store(0);
        g_lock.store(first);
        g_neutral.store(g_cfg.defaultNeutral);
        g_s.hSync = true, g_s.autoPark = false;
        resetExtras();
        logf("gearbox: new car, %s (gears: R %d, 1st %d, top %d; shift %d / %d ms)",
             g_cfg.defaultNeutral ? "neutral" : "1st", rev, first, topGear,
             shiftLenMs(gb, true), shiftLenMs(gb, false));
    } else if (g_lock.load() < 0) {
        // Same car, same seat, after the app or the drivetrain hook went quiet for a moment: carry on in the held
        // gear (ikt never drops to N on a hiccup).
        g_shiftStart.store(0);
        g_lock.store(g_s.heldGear);
        g_neutral.store(g_s.heldNeutral);
        g_s.hSync = true;
        logf("gearbox: resumed in gear index %d%s", g_s.heldGear, g_s.heldNeutral ? " (N)" : "");
    }
    if (ups || downs) notePaddleUndo(gb, ups > 0, downs > 0);  // for a both-paddle combo that may follow (undoPaddlePress)
    // [keys] ShiftUp / ShiftDown (ikt's keyboard shift keys, as the paddles in every mode; not part of the paddle combo
    // above, so never undone by it).
    ups += static_cast<uint32_t>(kbPresses(KB_SHIFTUP)), downs += static_cast<uint32_t>(kbPresses(KB_SHIFTDOWN));
    // [controller] ShiftUp / ShiftDown taps (batch 3 item 4; ikt functionSShift's controller taps), the same way.
    ups += static_cast<uint32_t>(g_pad.shiftUp), downs += static_cast<uint32_t>(g_pad.shiftDown);
    // AutoSelectLatch=0 with P held: nothing else counts this tick (ikt), the paddles, keys and taps above included.
    if (g_ownAuto.load() && g_cfg.useShifterForAuto && autoSelectTick(gb, rev, first, topGear, top, speed)) {
        holdGear();
        return;
    }
    if (g_ownAuto.load()) {  // ikt's automatic: the paddles select R / N / D (subAutoShiftSequential)
        // BrakeReverse (applyControls): stopped and a fresh brake press -> R; the accelerator in R -> 1st.
        if (const int req = g_pedalGearReq.exchange(0)) {
            const bool inRq = !g_neutral.load() && g_lock.load() == rev;
            if (req == 1 && !inRq) {
                g_shiftStart.store(0), g_neutral.store(false), g_lock.store(rev), g_s.autoPark = false;
                logf("gearbox: R (brake at a stop)");
            } else if (req == 2 && inRq) {
                g_shiftStart.store(0), g_neutral.store(false), g_lock.store(first), g_s.autoPark = false;
                logf("gearbox: D (accelerator in R)");
            }
        }
        for (uint32_t i = 0; i < ups && i < 4; ++i) {
            if (!g_neutral.load() && g_lock.load() == rev) g_lock.store(first), g_neutral.store(true);  // R -> N
            else if (g_neutral.load())  // N -> D: NeutralToDrive smart (MozaVI) or first (ikt: always 1st)
                g_neutral.store(false), g_lock.store(g_cfg.neutralToDrive == 1 ? first : autoGearFor(gb, first, topGear, top));
        }
        for (uint32_t i = 0; i < downs && i < 4; ++i) {
            if (g_neutral.load()) {  // N -> R, from N on 1st only (ikt: N holds 1st in its automatic)
                if (g_lock.load() == first || g_lock.load() == rev)
                    g_shiftStart.store(0), g_neutral.store(false), g_lock.store(rev);
            }
            else if (g_lock.load() == first) g_shiftStart.store(0), g_neutral.store(true);  // D -> N, from 1st only (ikt)
        }
        if (!g_neutral.load()) g_s.autoPark = false;  // a paddle took it out of N: P ends
        holdGear();
        return;
    }
    g_s.autoPark = false;
    // [gearbox] HPattern (ikt functionHShiftWheel / functionHShiftKeyboard): the slots and keys pick the gear; no
    // sequential shifting and no AutoGear1 (ikt runs both only in sequential).
    if (hPatternActive()) {
        hPatternTick(gb, rev, first, topGear, top);
        holdGear();
        return;
    }
    g_s.hSync = true;  // back in H later: the slot held then is not a shift
    // 2026-12-18 (user): in "manual, automatic clutch" with the H-shifter fitted, the stick is the selector (any
    // forward gate D, the R gate R, out of gear N) and the paddles shift only 1st..top, in D.
    const bool stickSel = g_seqAutoClutch && g_cfg.hPattern && g_input == DEV_WHEEL;
    if (stickSel && !seqStickTick(rev, first)) ups = downs = 0;
    // ikt ClutchShiftingS ([gearbox] ClutchShiftS, plan 1.9): in the manual a paddle press is ignored unless the clutch
    // is pressed (the pedal or the Clutch button, past ClutchThreshold). ikt exempts CVT cars; none are known here.
    // ikt IsClutchPressed reads the raw clutch input (SimpleBike only zeroes the gearbox's clutch), and this is the
    // manual (ikt's automatic returned above), so driverClutchRaw(), not driverClutch().
    const bool clutchPressed = driverClutchRaw() > 1.0f - g_cfg.clutchThreshold;
    if (g_cfg.clutchShiftS && (ups || downs) && !clutchPressed) {
        logf("gearbox: %u up / %u down press(es) ignored: clutch not pressed (ClutchShiftS)", ups, downs);
        ups = downs = 0;
    }
    // ikt judges a press against the locked gear, so a press inside the first 10% of a shift re-targets the same gear.
    // At ikt's ~60 Hz a second press comes after the swap; here two presses can share one ~52 ms tick, so a press
    // after one that started a shift in this tick steps on from that shift's target (two presses, two gears).
    int pending = -1;  // the target of a shift started by an earlier press in this tick
    auto baseGear = [&] { return pending >= 0 && g_shiftStart.load() ? pending : g_lock.load(); };
    for (uint32_t i = 0; i < ups && i < 4; ++i) {
        const int base = baseGear();  // ikt: from the locked gear (a press mid-shift re-targets the same gear)
        if (base == rev) g_lock.store(first), g_neutral.store(true);  // R -> N
        else if (g_neutral.load()) g_neutral.store(false);           // N -> 1
        else if (base < topGear) startShift(gb, base + 1, true), pending = base + 1;
    }
    for (uint32_t i = 0; i < downs && i < 4; ++i) {
        const int base = baseGear();
        if (g_neutral.load()) {  // N -> R, at once (ikt)
            g_shiftStart.store(0), g_neutral.store(false), g_lock.store(rev);
        } else if (base == rev) {
        } else if (base <= first && stickSel) {  // the stick does N and R
        } else if (base <= first) {
            // 1 -> N; N holds 1st (a shift to 1st started this tick, or one from 1st, does not leave another gear)
            g_shiftStart.store(0), g_lock.store(first), g_neutral.store(true), pending = -1;
        } else {
            // ikt DownshiftProtect: refuse when the road speed is above the lower gear's top speed (the speed at the
            // limiter in that gear). Speed: the larger of driven-wheel and forward speed (last tick's).
            // [gearbox] IktSpeedEstimate: ikt's estimated speed (VehicleData mEstimatedSpeed), as ikt's own test.
            const float est = g_cfg.iktSpeedEstimate ? g_s.estSpeed : std::max(g_s.wheelSpeedPrev, g_s.fwdPrev);
            const float lowerTop = gearTopSpeed(gb, top, base - 1, g_s.radiusPrev);
            if (g_cfg.downshiftProtect && lowerTop > 0 && est > lowerTop) {
                g_s.refusedUntil = nowMs() + 1200;
                logf("gearbox: downshift to index %d refused: %.1f m/s, its top %.1f m/s", base - 1, est, lowerTop);
                break;
            }
            // EngineDamage (plan 3.9): a money shift (the lower gear's top speed under the road speed) hurts the engine
            // by MisshiftDamage, unless the clutch is pressed (ikt: its miss-shift damage needs the clutch up). ikt
            // damages on an H-pattern miss-shift and on an engine lock; without [engine] EngineLocking the money-shift
            // itself stands in for the lock (with it, the lock's own damage counts instead). Applied in gearboxExtras
            // (it needs the vehicle).
            if (g_cfg.engineDamage && !g_cfg.engineLocking && g_cfg.misshiftDamage > 0 && lowerTop > 0 &&
                est > lowerTop && !clutchPressed) {
                g_s.pendingDamage += g_cfg.misshiftDamage;
                logf("gearbox: money shift to index %d (%.1f m/s, its top %.1f m/s): engine damage %.0f", base - 1, est,
                     lowerTop, g_cfg.misshiftDamage);
            }
            startShift(gb, base - 1, false), pending = base - 1;
        }
    }
    // ikt AutoGear1: stopped, off the throttle, in a gear above 1st: straight back to 1st.
    if (g_cfg.autoGear1 && !g_neutral.load() && !g_shiftStart.load() && g_lock.load() > first && speed < 0.1f &&
        g_in.throttle < 0.1f)
        g_lock.store(first);
    holdGear();
}

// ikt's gearbox extras and automatic mode, per script tick (after the wheel speed is known).
float clutchRate(uintptr_t gb) {
    const uintptr_t h = rd<uintptr_t>(gb + G_HANDLING);
    const float rate = h > 0x10000 ? rd<float>(h + H_CLUTCH_RATE) : 0.0f;
    return (rate > 0.3f && rate < 30.0f ? rate : 3.6f) * g_cfg.clutchRateMult;
}

struct WheelSum {        // the player's wheels this tick, for the extras
    float wheelSpeed;    // mean driven-wheel surface speed, m/s (unsigned)
    float vFwd;          // the same, signed by the direction of travel (GTA VI's spin sign is not trusted)
    float fwd;           // body forward speed (local y), m/s
    float minAbsSurf;    // slowest wheel's surface speed
    bool drivenDown;     // every driven wheel touches the ground
    float skidSlip;      // the skid measure, m/s (ikt isSkidding: skidding past 2.4, ATCU 3.5; SkidLockExclude)
    float radius;        // a driven wheel's radius
};

// A native ViceHook can call in this build (nativeCall logs "not in this game build" and returns 0 otherwise). Checked
// once per use, so a missing one turns its feature off with one log line.
bool nativeOk(uint64_t id, const char* what) {
    if (nativeExists(id)) return true;
    logf("%s: native 0x%016llX not in this game build; off", what, static_cast<unsigned long long>(id));
    return false;
}

// EngineDamage: takes points off the engine's health on ikt's GTA V scale (1000 = healthy). The SDK has GTA VI's
// health as 0..1, so a reading up to 1.5 is taken as that scale (points / 1000), a larger one as GTA V's. Never below
// 0 (GTA V's negative health set the engine on fire; GTA VI's is not known). Logged at each 10% step.
void damageEngine(const Vehicle& veh, float points) {
    static const bool ok = nativeOk(N_GET_VEHICLE_ENGINE_HEALTH, "engine damage") &&
                           nativeOk(N_SET_VEHICLE_ENGINE_HEALTH, "engine damage");
    if (!ok || !(points > 0)) return;
    const float h = vh::invoke<float>(N_GET_VEHICLE_ENGINE_HEALTH, veh);
    if (!std::isfinite(h) || h <= 0) return;
    const float full = h > 1.5f ? 1000.0f : 1.0f;
    const float to = std::max(0.0f, h - points * full / 1000.0f);
    vh::invoke<void>(N_SET_VEHICLE_ENGINE_HEALTH, veh, to);
    if (std::floor(h / full * 10.0f) != std::floor(to / full * 10.0f))
        logf("engine damage: health %.0f%% -> %.0f%%", h / full * 100.0f, to / full * 100.0f);
}

// Hill gravity (ikt functionHillGravity, [misc] HillGravity, plan 3.22): stopped (under 2 m/s) on all wheels, off the
// brake and the handbrake, in N (1) or with the clutch in (its value; never in ikt's automatic, where only N counts):
// a push down the slope of pitch / 150 x 1.1 plus pitch / 90 x 0.35 (degrees, nose up positive) x that clutch, along
// the car. ikt applies it every frame (~60 a second); the script tick is slower, so it is scaled by dt x 60.
void hillGravity(const Vehicle& veh, float speed, float pitchDeg, bool onAllWheels, float dt) {
    if (!g_cfg.hillGravity || !g_manual.load() || g_lock.load() < 0) return;
    static const bool ok = nativeOk(N_APPLY_FORCE_TO_ENTITY_CENTER_OF_MASS, "hill gravity");
    if (!ok || !onAllWheels || speed >= 2.0f || g_in.brake >= 0.1f || handbrakeIn() >= 0.1f) return;
    const float clutch = g_neutral.load() ? 1.0f : driverClutch();  // driverClutch: 0 in ikt's automatic
    if (clutch <= 0.0f) return;
    const float push = -pitchDeg * (1.1f / 150.0f + 0.35f / 90.0f) * clutch * dt * 60.0f;
    // ikt: force type 1, relative direction, and its last four flags all on.
    vh::invoke<void>(N_APPLY_FORCE_TO_ENTITY_CENTER_OF_MASS, veh, 1, Vector3{0.0f, push, 0.0f}, true, true, true, true);
}

void writeFloat(uintptr_t at, float v);  // SEH-guarded (below): the engine writes here go through it

void gearboxExtras(const Vehicle& veh, float rpm, float dt, const WheelSum& w) {
    g_s.creep = g_s.engBrake = 0, g_s.limCut = false, g_s.blipOk = false, g_s.autoValid = false, g_s.gearLimCut = false;
    g_s.shiftHint = 0;
    g_s.skidSlip = w.skidSlip;
    const bool lockWas = g_s.engLockPrev;  // [engine] EngineLocking: locked last tick
    g_s.engLock = 0, g_s.engLockPrev = false;
    const uintptr_t gb = g_gearbox.load(), eng = g_engine.load();
    if (g_s.needStart) {  // a stalled engine, left behind by a reset or a mode change
        g_s.needStart = false;
        vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, true, true, false);
    }
    if (!g_manual.load() || g_lock.load() < 0 || !gb || !eng) {
        // A hiccup (g_lock < 0 in manual) keeps the stall (ikt: only the ignition or a push start ends it); leaving
        // manual ends it and starts the engine.
        // Also: the stock game takes the controller, or the car is electric (no stalling; ikt).
        if ((!g_manual.load() || g_stockInput || g_s.electric) && g_s.stalled) {
            g_s.stalled = false;
            vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, true, true, false);
        }
        if (!g_s.stalled) g_s.stallProgress = 0;
        return;
    }
    const int gear = g_lock.load(), rev = rd<int>(gb + G_REVERSE), first = rd<int>(gb + G_FIRST);
    const int topGear = rd<int>(gb + G_COUNT) - 1;
    const bool neutral = g_neutral.load(), shifting = g_shiftStart.load() != 0;
    const float topRad = rd<float>(eng + E_TOP), idleRad = rd<float>(eng + E_IDLE), engineRad = rd<float>(eng + E_SPEED);
    const bool running = engineRad > 5.0f;
    auto speedAt = [&](float rad, int g) { return gearSpeedAt(gb, rad, g, w.radius); };
    // ikt's expected rpm in gear g: the driven-wheel speed over the gear's top speed (raw, not floored at idle, so a
    // downshift near a standstill does not count as a rev-match; review).
    auto expectedRpm = [&](int g) {  // on rpm's own scale (0.2 idle .. 1.0 limiter), unclamped (review)
        const float top = speedAt(topRad, g);
        if (top <= 0) return 0.0f;
        return 0.2f + 0.8f * (w.wheelSpeed / top * topRad - idleRad) / std::max(1.0f, topRad - idleRad);
    };
    // The driver's pedal, or what cruise / the limiter make of it (review: the automatic saw 0 while cruising).
    const float throttleIn = g_s.cruiseOn || g_s.limTerm != 0.0f ? g_s.effThrottle : g_in.throttle, brakeIn = g_in.brake;
    const bool handbrake = handbrakeIn() > 0.55f;
    const float engaged = neutral ? 0.0f : shifting ? 1.0f - g_pedal.load() : 1.0f;  // clutch, 1 = engaged
    const float v = gear == rev ? -w.vFwd : w.vFwd, absV = std::fabs(w.vFwd);
    const uint64_t now = nowMs();

    // Stalling (ikt functionEngStall). Builds while in gear with the engine at idle and the driven wheels below
    // StallingRPM (9%) of the gear's top speed, the faster the slower they turn; otherwise it decays at the same rate.
    // Past 1 the engine goes off. Restarts: throttle in N (the key, until an engine button exists) or a push start
    // (rolling forward in gear above the stall speed). Manual only here (ikt has no stalling in its automatic).
    // ikt ThrottleStart (N stands in for its clutch pedal); always allowed while no engine button is set.
    const bool throttleStartOk = g_cfg.throttleStart || g_cfg.btnEngine == 0;
    // ikt's clutch: the pedal (ClutchPedal=1) and / or the Clutch button, or none (always engaged); released in ikt's
    // automatic (driverClutch). Pressed past 1 - ClutchThreshold.
    const float clutchVal = driverClutch();
    const bool clutchPressed = clutchVal > 1.0f - g_cfg.clutchThreshold;
    // Push start (ikt, in functionEngStall): rolling in gear with the clutch up above the stall speed. PushStartReverse
    // (default on, MozaVI so far): also rolling backwards in R. PushStartNeedsStall: not an engine turned off with the
    // engine button (ikt assumes the ignition is on, so it push-starts both).
    const auto pushStart = [&](float lim, bool afterStall) {
        return !neutral && !clutchPressed && lim > 0 && v > lim && (gear != rev || g_cfg.pushStartReverse) &&
               (afterStall || !g_cfg.pushStartNeedsStall);
    };
    // MozaVI's automatic clutch (AutoClutch, no clutch pedal): open by itself in 1st and R and while braking.
    const bool autoClutch = autoClutchNow();
    // Where a throttle start works (ikt: N or the clutch pressed; the automatic clutch: also 1st / R). The clutch here
    // is the raw input: ikt's throttle start reads it in the automatic too.
    const bool startGear = neutral || driverClutchRaw() > 1.0f - g_cfg.clutchThreshold ||
                           (autoClutch && (gear == first || gear == rev));
    if (g_s.keyOff) {  // turned off with the engine button: the button, a throttle start or a push start (ikt)
        const float lim = g_cfg.stallingRpm * speedAt(topRad, gear);
        if ((throttleStartOk && startGear && throttleIn > 0.9f) || pushStart(lim, false)) {
            g_s.keyOff = false;
            vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, true, true, false);
            logf("gearbox: engine started (%s)", startGear && throttleIn > 0.9f ? "throttle start" : "push start");
        }
    }
    // [gearbox] SimpleBike (ikt): a two-wheeler never stalls and never creeps (ikt skips both on the bike class).
    const bool simpleBike = g_cfg.simpleBike && g_bike;
    // ikt: EngStallH in H mode, EngStallS in sequential ([gearbox] StallH / Stall).
    if ((hPatternActive() ? g_cfg.stallH : g_cfg.stall) && !g_ownAuto.load() && !simpleBike) {
        const float lim = g_cfg.stallingRpm * speedAt(topRad, gear);
        // AutoClutch (no clutch pedal): the clutch opens by itself in 1st and R and while braking, so stopping or
        // pulling away does not stall; lugging a higher gear still does; none for 1.5 s after a restart.
        // Otherwise ikt's own: the clutch pedal's engagement (none = fully engaged), StallingSlip.
        const bool autoClutchOpen =
            autoClutch && (gear == first || gear == rev || brakeIn > 0.1f || now < g_s.stallGraceUntil);
        const float clutchRatio = (1.0f - g_cfg.clutchThreshold - clutchVal) / (1.0f - g_cfg.clutchThreshold);
        const float slipRatio = autoClutch ? 1.0f : (clutchRatio - g_cfg.stallingSlip) / (1.0f - g_cfg.stallingSlip);
        if (!g_s.stalled) {
            if (!neutral && !clutchPressed && running && !autoClutchOpen && rpm <= 0.201f && lim > 0 && absV < lim)
                g_s.stallProgress = std::max(0.0f, g_s.stallProgress + slipRatio * g_cfg.stallingRate * dt *
                                                                         clampf((lim - absV) / lim, 0.0f, 1.0f));
            else
                g_s.stallProgress = std::max(0.0f, g_s.stallProgress - g_cfg.stallingRate * dt);
            if (g_s.stallProgress > 1.0f) {
                g_s.stalled = true, g_s.stallProgress = 0;
                ++g_s.stallSeq;  // ikt plays its stall jolt here; the app does (StallJolt)
                vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, false, true, true);  // ikt: instant, no auto-start
                logf("gearbox: stalled (gear index %d, %.1f m/s)", gear, absV);
            }
        } else if ((throttleStartOk && startGear && throttleIn > 0.9f) || pushStart(lim, true)) {
            g_s.stalled = false, g_s.stallGraceUntil = autoClutch ? now + 1500 : 0;
            vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, true, true, false);
            logf("gearbox: engine restarted (%s)", startGear && throttleIn > 0.9f ? "throttle start" : "push start");
        }
    } else {
        g_s.stalled = false, g_s.stallProgress = 0;
    }

    // Creep (ikt ClutchCreep): in gear with the engine running, handbrake off, off both pedals, all driven wheels on
    // the ground, below CreepIdleRPM of the gear's top speed: idle throttle up to CreepIdleThrottle, tapering off as
    // the car reaches the speed the idle rpm gives.
    if (g_cfg.creep && !simpleBike && !neutral && !clutchPressed && running && !g_s.stalled && !handbrake && throttleIn <= g_cfg.creepIdleThrottle &&
        brakeIn <= g_cfg.creepIdleThrottle &&
        w.drivenDown) {
        const float gearTop = speedAt(topRad, gear), minSpeed = g_cfg.creepIdleRpm * gearTop;
        // ikt functionClutchCatch: the speed the idle rpm gives, scaled by how far the clutch is up (1 with no pedal
        // and in the automatic), so a slipping clutch creeps less.
        const float clutchUp = clampf(1.0f - clutchVal / (1.0f - g_cfg.clutchThreshold), 0.0f, 1.0f);
        const float expected = rpm * gearTop * clutchUp;
        if (absV < minSpeed && expected > 0.01f)
            g_s.creep = clampf(g_cfg.creepIdleThrottle * (1.0f - absV / expected), 0.0f, g_cfg.creepIdleThrottle);
    }

    // Engine braking (ikt functionEngBrake): off the throttle in gear above EngineBrakeThreshold rpm, every wheel
    // turning at least that fraction of the gear's top speed and the driven wheels on the ground: power x
    // (1 - throttle) x (1 - clutch) x how far rpm is above the threshold. Applied as brake input.
    // ikt's gates: the wheel speeds are signed (rolling backwards in a forward gear never passes; GTA VI's spin sign is
    // not trusted, so the direction of travel signs them, as vFwd), and the input factor (1 - throttle) x
    // (1 - clutch) must be at least 0.05. The clutch is the driver's pedal only (driverClutch: 0 without one and in
    // the automatic, as ikt); the shift's own clutch does not count (ikt reads its pedal, not the shift).
    // Not in R (MozaVI): there the pedals swap, so brake input would drive the car.
    // [engine] EngineBrakeMode=wheel: the same amount goes to the driven wheels as brake torque in the brake-pass hook
    // (applyControls publishes it). ikt: not while the engine lock or its rolling-back burnout acts.
    const float engBrakeInput = (1.0f - throttleIn) * (1.0f - clutchVal);
    const float minSignedSurf = w.fwd < 0.0f ? -w.minAbsSurf : w.minAbsSurf;  // >= a positive speed only forwards

    // Engine lock (ikt functionEngLock, [engine] EngineLocking, plan 3.10 / 1.21): manual modes only (not ikt's
    // automatic), not in top gear or N, not in ikt's induced burnout, the driven wheels on the ground, the clutch up
    // (ikt IsClutchPressed). Either a money shift: every wheel turning at least the gear's top speed in the gear's
    // direction (ikt's gate) and the driven wheels past 1.15 x that + 3.334 m/s; or the wrong way: R rolling forward, a
    // forward gear rolling back, body and driven wheels past 2 m/s, engine running (ikt; its all-wheel gate is left out
    // here, as in a forward gear it would block the rolling-back case ikt describes). The amount is how far the clutch
    // is up: ikt's 1 - pedal, here also x the shift's own clutch (a downshift's hold does not lock; its release does).
    // The drag itself is the brake-pass hook's (1.5 x each driven wheel's lock torque x the amount; ikt: wheel power
    // 60 x it against the roll). ikt then pins rpm to 1 (fakeRev) or 0 (wrong way); here the engine speed goes to the
    // top or to idle. EngineDamage: MisshiftDamage x the amount once as the lock starts (ikt every frame of it; a lock
    // that starts again within 1 s is the same one).
    if (g_cfg.engineLocking && !g_ownAuto.load() && !neutral && gear != topGear && !g_s.burnout && w.drivenDown &&
        running) {
        const bool fwdGear = gear != rev;
        const bool inGearDir = fwdGear ? w.fwd >= 0.0f : w.fwd < 0.0f;
        const float gearTop = speedAt(topRad, gear);
        const float dirMin = inGearDir ? w.minAbsSurf : -w.minAbsSurf;  // slowest wheel, in the gear's direction
        const bool overSpeed = inGearDir && gearTop > 0.0f && dirMin >= gearTop && w.wheelSpeed > gearTop * 1.15f + 3.334f;
        // AutoClutch with no clutch pedal: that clutch opens by itself in 1st and R (as for stalling), so rolling the
        // wrong way there does not lock.
        const bool wrongWay = (fwdGear ? w.fwd < -2.0f && w.vFwd < -2.0f : w.fwd > 2.0f && w.vFwd > 2.0f) &&
                              !(autoClutch && (gear == first || gear == rev));
        const float amount = engaged * clampf(1.0f - clutchVal, 0.0f, 1.0f);
        if ((overSpeed || wrongWay) && !clutchPressed && amount > 0.01f) {
            g_s.engLock = amount, g_s.engLockPrev = true;
            writeFloat(eng + E_SPEED, wrongWay ? idleRad : topRad);
            // The drag can end the lock it causes (the wrong-way wheels slow under 2 m/s, then spin up again; the
            // over-speed test flickers around its line), so it can cycle every few ticks: a restart within 1 s of the
            // last tick it held counts as the same lock, logged and charged once.
            const bool fresh = !lockWas && now - g_s.engLockLast > 1000;
            g_s.engLockLast = now;
            if (fresh) {
                logf("gearbox: engine lock (%s; gear index %d, %.1f m/s, its top %.1f m/s, clutch up %.2f)%s",
                     wrongWay ? "wrong way" : "over the gear's speed", gear, w.fwd, gearTop, amount,
                     g_brakeHooked ? "" : "; no brake-pass hook, so no drag");
                if (g_cfg.engineDamage && g_cfg.misshiftDamage > 0) g_s.pendingDamage += g_cfg.misshiftDamage * amount;
            }
        }
    }

    if (g_cfg.engineBrake && !neutral && gear != rev && rpm >= g_cfg.engineBrakeThreshold && w.drivenDown &&
        g_s.engLock <= 0.0f && !g_s.burnout &&
        minSignedSurf >= g_cfg.engineBrakeThreshold * speedAt(topRad, gear) && engBrakeInput >= 0.05f &&
        g_cfg.engineBrakeThreshold < 1.0f) {
        const float over = clampf((rpm - g_cfg.engineBrakeThreshold) / (1.0f - g_cfg.engineBrakeThreshold), 0, 1);
        g_s.engBrake = g_cfg.engineBrakePower * engBrakeInput * over;
    }

    // Limiter bounce (ikt handleRPM): in N, with the clutch fully open (the shift's, or the driver's pedal floored; 1%
    // allows for pedal noise) or, with LimiterBounceHandbrake, the handbrake on: the first time rpm reaches the limiter
    // a timer starts; 25 ms or more later, at the limiter with throttle, rpm drops to 0.975 and the throttle is cut.
    // ikt keeps the timer until a bounce fires (it is not reset when rpm or the condition drop meanwhile); it starts
    // over in resetExtras. The cut: the engine's throttle field (ikt SetThrottle; the game recomputes it each physics
    // step, so this only trims the current one) and MozaVI's injected accelerator for this tick (limCut).
    const bool bounceOpen = neutral || engaged < 0.05f || driverClutch() >= 0.99f ||
                            (g_cfg.limiterBounceHandbrake && handbrake);
    if (g_cfg.limiterBounce && bounceOpen) {
        if (rpm >= 1.0f && !g_s.limSince) g_s.limSince = now;
        if (g_s.limSince && now - g_s.limSince >= 25 && rpm >= 1.0f && throttleIn > 0) {
            writeFloat(eng + E_SPEED, idleRad + (0.975f - 0.2f) / 0.8f * (topRad - idleRad));
            writeFloat(eng + E_THROTTLE, 0.0f);
            g_s.limCut = true, g_s.limSince = 0;
        }
    }

    // In-gear limiter (ikt functionLimiter + handleRPM, [engine] InGearLimiter, plan 3.14): not in top gear unless
    // FinalGearRPMLimit. Engine speed past the limiter is put back on it (ikt: rpm over 1 set to 1); in a forward gear
    // above 2 m/s, at the limiter and faster than the gear's top speed, the throttle is cut (the engine's throttle field
    // and the injected accelerator, gearLimCut) so the car cannot keep pulling. N is left to the limiter bounce.
    if (g_cfg.inGearLimiter && !neutral && (gear != topGear || g_cfg.finalGearRpmLimit) && topRad > idleRad + 1.0f) {
        if (engineRad > topRad) writeFloat(eng + E_SPEED, topRad);
        const float gearTop = speedAt(topRad, gear);
        // [gearbox] IktSpeedEstimate: ikt's own test reads its estimated speed (mEstimatedSpeed), not the body's.
        const float limV = g_cfg.iktSpeedEstimate ? g_s.estSpeed : w.fwd;
        if (gear != rev && gearTop > 0 && limV > gearTop && w.fwd > 2.0f && rpm >= 0.999f) {
            writeFloat(eng + E_THROTTLE, 0.0f);
            g_s.gearLimCut = true;
        }
    }

    // Engine damage (ikt functionEngDamage, [engine] EngineDamage + RPMDamage, plan 3.9 / 1.20): not in ikt's
    // automatic, not in top gear, not with a single forward gear: rpm past 0.98 with the throttle pedal past 0.98
    // costs RPMDamage a second (ikt counts per frame; per second here, as the tick rate differs). ikt does not skip N.
    // The money-shift damage noted by updateManual is applied here too.
    if (g_cfg.engineDamage) {
        if (g_cfg.rpmDamage > 0 && !g_ownAuto.load() && topGear > first && gear != topGear && rpm > 0.98f &&
            g_in.throttle > 0.98f)
            g_s.pendingDamage += g_cfg.rpmDamage * dt;
        if (g_s.pendingDamage > 0) damageEngine(veh, g_s.pendingDamage), g_s.pendingDamage = 0;
    } else {
        g_s.pendingDamage = 0;
    }

    // Shift hint (ikt MT_GetShiftIndicator, telemetry "shiftHint", plan 1.27 / 6.28): 1 up at the limiter (bounce or
    // in-gear cut, or the rpm on it), or when ikt's automatic would shift up (load under UpshiftLoad, and the
    // driven-wheel speed already above NextGearMinRPM of the next gear's top speed); else 2 down above 1st when its
    // load is over DownshiftLoad or the speed is under CurrGearMinRPM of this gear's. ikt's load: the driver's throttle
    // pedal less the rpm (0 at idle .. 1 at the limiter). Only in a forward gear and not mid-shift.
    if (!neutral && gear != rev && !shifting) {
        const float hintLoad = g_in.throttle - (rpm - 0.2f) / 0.8f;
        const bool upLoad = gear < topGear && hintLoad < g_cfg.upshiftLoad &&
                            w.wheelSpeed > g_cfg.nextGearMinRpm * speedAt(topRad, gear + 1);
        const bool downLoad = hintLoad > g_cfg.downshiftLoad || w.wheelSpeed < g_cfg.currGearMinRpm * speedAt(topRad, gear);
        if (g_s.limCut || g_s.gearLimCut || rpm >= 0.999f || upLoad) g_s.shiftHint = 1;
        else if (gear > first && downLoad) g_s.shiftHint = 2;
    }

    // Downshift blip (ikt): after the gear swap, only while the engine is still below 115% of the rpm the new gear
    // wants at this road speed (rev matching).
    if (shifting && !g_shiftUp.load()) g_s.blipOk = rpm < 1.15f * expectedRpm(g_next.load());

    // ikt's automatic (functionAShift), in D. 2026-12-18 (user): the gear is held while the handbrake is pulled past
    // half and the car still moves (locked rear wheels read as a stop: 3rd -> 1st at 104 km/h); nearly stopped, the
    // automatic picks as usual, so it is in 1st when the car stops.
    const bool hbHold = handbrake && std::fabs(w.fwd) > 3.0f;
    if (g_ownAuto.load() && !neutral && gear != rev && !shifting && !g_s.stalled && !hbHold) {
        g_s.throttleHang = std::max(throttleIn, g_s.throttleHang - g_cfg.ecoRate * dt);
        // BrakeClearsHang (MozaVI, not ikt): the brake pedal fades the remembered throttle as well, at BrakeHangRate
        // per second x pedal (full brake: 0.9 -> 0 in under half a second at 2.0). With it near 0 the load rule and
        // ikt's kickdown (which needs load in the lower gear) stay quiet, so braking downshifts on the speed rule
        // (27% of the gear's top speed), one gear at a time, instead of ikt's 5 -> 3 -> 1 on a ~0.9 memory.
        if (g_cfg.brakeClearsHang && brakeIn > 0.05f)
            g_s.throttleHang = std::max(throttleIn, g_s.throttleHang - g_cfg.brakeHangRate * brakeIn * dt);
        auto load = [&](float r) { return g_s.throttleHang - (r - 0.2f) / 0.8f; };  // ikt map(): not clamped
        const uintptr_t ratios = rd<uintptr_t>(gb + G_RATIOS);
        const float rNow = std::fabs(rd<float>(ratios + 4 * gear));
        // ikt: the downshift load is DownshiftLoad x the ratio between the two gears (shift down later when far apart)
        const float dnReq = gear > first && rNow > 0.01f
                                ? g_cfg.downshiftLoad * std::fabs(rd<float>(ratios + 4 * (gear - 1))) / rNow
                                : 0.0f;
        g_s.autoValid = true, g_s.autoAtcu = g_cfg.usingAtcu && topRad > 1.0f;  // (no top speed read: load logic)
        g_s.autoLoad = load(rpm), g_s.autoUpReq = g_cfg.upshiftLoad, g_s.autoDnReq = dnReq;
        g_s.atcuUp = g_s.atcuDn = 0;
        if (g_s.autoAtcu) {
            // ATCU (ikt AtcuLogic::Cycle, [auto] UsingATCU). Each gear's shift point (atcuShiftPoint) x an economy
            // factor from the pedal now, not the remembered throttle (ikt still takes EcoRate x 1.4 for it: at 0.05,
            // 0.93 off the throttle .. 1.0 floored), capped at AtcuRpmCap (MozaVI; see the setting). No load term,
            // no kickdown, no wait times.
            // Both halves of the upshift index on one scale, fractions of the limiter: the engine's speed over its top
            // speed, and the road speed over the speed the target gives in this gear. (ikt's GTA V rpm is that same
            // fraction; MozaVI's rpm, with GTA VI's own idle, is not, so it is not used for the index.)
            // The factor is capped at 0.7 (EcoRate 0.50, the menu's top): the ini allows EcoRate up to 10, and past
            // ~0.71 the factor off the throttle reaches 0 or below, so ATCU would never upshift off the throttle.
            const float eco = std::min(g_cfg.ecoRate * 1.4f, 0.7f), econ = throttleIn * eco + (1.0f - eco);
            auto target = [&](int g) { return std::min(atcuShiftPoint(gb, g, topGear) * econ, g_cfg.atcuRpmCap); };
            g_s.skidLimit = 3.5f;
            const bool skid = w.skidSlip > 3.5f;  // ikt: isSkidding(3.5f) here
            bool up = false;
            if (gear < topGear) {
                const float t = target(gear), at = speedAt(topRad, gear) * t;
                if (at > 0.01f && t > 0.01f) {
                    if (skid) {
                        g_s.atcuUp = w.fwd / at;  // ikt: the body's speed alone while skidding, past 0.9999
                        up = g_s.atcuUp > 0.9999f;
                    } else {
                        // At the limiter (rpm >= 0.99) the rpm half counts as reached (plan 2.16's guard).
                        const float rpmIdx = rpm >= 0.99f ? 1.01f : std::min(engineRad / topRad / t, 1.01f);
                        g_s.atcuUp = (rpmIdx + std::min(w.wheelSpeed / at, 1.01f)) / 2.0f;
                        up = g_s.atcuUp > 1.0f;
                    }
                }
                if (up) {
                    startShift(gb, gear + 1, true);
                    g_s.lastAutoShift = g_s.lastUpshift = now;
                    logf("auto: ATCU up %d->%d (index %.2f target %.2f rpm %.2f %.1f m/s%s)", gear - first + 1,
                         gear - first + 2, g_s.atcuUp, t, rpm, w.fwd, skid ? ", skidding" : "");
                }
            }
            // Down one gear when the road speed falls under the lower gear's line: the speed its target gives less 0.1
            // rpm, and at least 2.5 m/s under that; or when nearly stopped (body under 1 m/s). Skidding: the body's
            // speed. ikt tests this even when it has just shifted up in the same pass; here not (plan 2.17).
            if (gear > first && !up) {
                const float t = target(gear - 1), top1 = speedAt(topRad, gear - 1);
                const float minSpeed = std::min(top1 * (t - 0.1f), top1 * t - 2.5f);
                const float spd = skid ? w.fwd : w.wheelSpeed;
                g_s.atcuDn = spd > 0.01f ? minSpeed / spd : 9.99f;
                if (g_s.atcuDn > 1.0f || w.fwd < 1.0f) {
                    startShift(gb, gear - 1, false);
                    g_s.lastAutoShift = g_s.lastAutoDown = now;
                    logf("auto: ATCU down %d->%d (index %.2f line %.1f m/s, %.1f m/s%s)", gear - first + 1,
                         gear - first, g_s.atcuDn, minSpeed, w.fwd, skid ? ", skidding" : "");
                }
            }
        } else {
            g_s.skidLimit = 2.4f;
            const bool skid = w.skidSlip > 2.4f;  // ikt: isSkidding(2.4f)
            const float baseMs = 1000.0f / clutchRate(gb);  // 1 / (clutch rate x ClutchRateMult) s
            const bool upOk = now - g_s.lastUpshift > static_cast<uint64_t>(baseMs * g_cfg.upshiftTimeoutMult);
            const bool downOk = now - g_s.lastUpshift > static_cast<uint64_t>(baseMs * g_cfg.downshiftTimeoutMult);
            // DownshiftHoldMult (MozaVI): no upshift for this many shift times after a downshift. ikt's waits count
            // from the last upshift only, so it can shift straight back up ~0.27 s after a load downshift (hunting).
            const bool holdOk = g_cfg.downshiftHoldMult <= 0.0f ||
                                now - g_s.lastAutoDown > static_cast<uint64_t>(baseMs * g_cfg.downshiftHoldMult);
            // BrakeClearsHang: no upshift while braking (the faded memory would otherwise read as "no load").
            const bool brakeOk = !(g_cfg.brakeClearsHang && brakeIn > 0.1f);
            // CoastDownshiftRPM (MozaVI): off the throttle the gear steps down below that rpm, and an upshift needs
            // the next gear to sit at least 0.1 above it (else coasting would shift up and down again).
            const bool coasting = g_cfg.coastDownshiftRpm > 0.0f && throttleIn < 0.05f;
            if (gear < topGear && upOk && holdOk && brakeOk && load(rpm) < g_cfg.upshiftLoad && !skid &&
                w.fwd > g_cfg.nextGearMinRpm * speedAt(topRad, gear + 1) && rpm < expectedRpm(gear) + 0.05f &&
                (!coasting || expectedRpm(gear + 1) >= g_cfg.coastDownshiftRpm + 0.1f)) {
                startShift(gb, gear + 1, true);
                g_s.lastAutoShift = g_s.lastUpshift = now;
                logf("auto: up %d->%d (load %.2f rpm %.2f %.1f m/s)", gear - first + 1, gear - first + 2, load(rpm),
                     rpm, w.fwd);
            } else if (gear > first && rNow > 0.01f &&
                       ((downOk && load(rpm) > dnReq) || w.fwd < g_cfg.currGearMinRpm * speedAt(topRad, gear))) {
                // Kickdown: the lowest gear whose rpm stays at or below KickdownMargin (ikt 0.9) and still has load
                // for it; else one down.
                int to = gear - 1;
                for (int g = first; g <= gear - 2; ++g) {
                    const float e = expectedRpm(g);
                    if (e <= g_cfg.kickdownMargin && load(e) >= 0.9f * g_cfg.upshiftLoad) { to = g; break; }
                }
                startShift(gb, to, false);
                g_s.lastAutoShift = g_s.lastAutoDown = now;
                logf("auto: down %d->%d (%s; load %.2f rpm %.2f hang %.2f %.1f m/s)", gear - first + 1, to - first + 1,
                     w.fwd < g_cfg.currGearMinRpm * speedAt(topRad, gear) ? "too slow for the gear" : "load", load(rpm),
                     rpm, g_s.throttleHang, w.fwd);
            } else if (coasting && gear > first && downOk && rpm < g_cfg.coastDownshiftRpm &&
                       expectedRpm(gear - 1) <= g_cfg.kickdownMargin) {
                startShift(gb, gear - 1, false);
                g_s.lastAutoShift = g_s.lastAutoDown = now;
                logf("auto: down %d->%d (coasting; rpm %.2f %.1f m/s)", gear - first + 1, gear - first, rpm, w.fwd);
            }
        }
    }
}


// ikt ThrottleStart outside MozaVI's gearbox (MT off, or the game's automatic): ikt checks it every tick whatever the
// mode (startStopEngine): engine off, throttle past 90% and the clutch pressed. There is no N here, so only the clutch
// counts. In MozaVI's manual and ikt's automatic gearboxExtras does it (N, the clutch, or 1st / R with AutoClutch).
void throttleStartOutside(const Vehicle& veh) {
    if (!g_s.keyOff || g_manual.load() || !(g_cfg.throttleStart || g_cfg.btnEngine == 0)) return;
    if (!g_in.has || nowMs() - g_in.at >= 400) return;
    if (g_in.throttle > 0.9f && driverClutchRaw() > 1.0f - g_cfg.clutchThreshold) {
        g_s.keyOff = false;
        vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, true, true, false);
        logf("engine: started (throttle start, the game's gearbox)");
    }
}

// ---- the settings menu (ikt's Manual Transmission has one): every MozaVI.ini setting in game ----------------------
// Opened with [menu] Key (F11) (or the controller's PadOpen, none by default). Arrows, numpad or d-pad: up/down select,
// left/right change, Enter / A / right opens a page, BackKey (Delete) / B / left on a page row goes back. Each change applies at once and is written to MozaVI.ini straight away,
// so the ini stays the one place settings live (Insert reloads read it again). MozaVI port (local change): the menu
// is drawn by MozaVI's HUD thread (hud.cpp) in its own window, as ikt's is drawn by its own menu library.
// ---- wheel buttons for ikt's functions ([buttons], by MOZA diagram number; set them in the menu) -------------------
struct BtnSeen { uint32_t n = 0; int bound = -1; bool skip = false; };
// Presses (or, with hold, releases after a 500 ms hold) of a button since this reader last looked.
int newPresses(int diagram, BtnSeen& s, bool hold = false) {
    const uint32_t* c = hold ? g_in.hold : g_in.press;
    const bool down = btnDown(diagram);
    if (diagram != s.bound) {  // (re)bound: start from now; a press still held (the one that taught it) never counts
        s.bound = diagram;
        s.n = diagram > 0 ? c[diagram - 1] : 0;
        s.skip = hold && down;
        return 0;
    }
    if (diagram <= 0) return 0;
    int k = static_cast<int>(c[diagram - 1] - s.n);
    s.n = c[diagram - 1];
    if (s.skip && k > 0) --k, s.skip = false;
    if (!down) s.skip = false;
    return k;
}

// ikt's MT on/off (its toggle, saved to MozaVI.ini as ikt saves it). Off: the game's gearbox, MozaVI does not shift.
void setMt(bool on) {
    g_cfg.mtEnable = on;
    WritePrivateProfileStringA("gearbox", "Enable", on ? "1" : "0", g_iniPath);
    if (on) {
        g_lock.store(-1), g_shiftStart.store(0);  // no stale gear forced before updateManual sets it (review)
        g_mtOff.store(false), g_ownAuto.store(false), g_s.mtOnReq = true;
        g_manual.store(true);
    } else {
        g_s.mtOnReq = false;
        g_mtOff.store(true), g_manual.store(false), g_ownAuto.store(false);
        g_shiftStart.store(0), g_neutral.store(false), g_lock.store(-1);
        if (g_s.stalled) g_s.stalled = false, g_s.needStart = true;
    }
    logf("gearbox: MT %s", on ? "enabled" : "disabled (the game's gearbox)");
    notify(NL_INFO, on ? "MozaVI: MT Enabled" : "MozaVI: MT Disabled");
}

// The engine button (ikt's ignition): off -> on, on -> off. Off with auto-start disabled, so only this button, a
// throttle start or a push start starts it again.
bool engineOff(float engineRadS) { return g_s.keyOff || g_s.stalled || (engineRadS >= 0 && engineRadS < 5.0f); }
void engineButton(const Vehicle& veh, float engineRadS) {
    const bool off = engineOff(engineRadS);
    if (off) {
        vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, true, false, true);  // not instant: a crank, if GTA VI has one
        g_s.keyOff = g_s.stalled = false, g_s.stallProgress = 0;
    } else {
        vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, false, true, true);
        g_s.keyOff = true;
    }
    logf("engine: %s (button)", off ? "on" : "off");
}

// ---- [engine] DisableAutostart / LeaveEngineRunning (ikt Misc::UpdateEngineOnOff, port plan batch 2 item 13) ------

// A vehicle object's first wheel (0 if it has none).
uintptr_t vehWheel0(uintptr_t vp) {
    const uintptr_t wc = vp ? wheelComponent(rd<uint32_t>(vp + 0x9c)) : 0;
    if (!wc) return 0;
    const int n = rd<int>(wc + 0x94);
    const uintptr_t arr = rd<uintptr_t>(wc + 0x98);
    return n > 0 && n <= 10 && arr > 0x10000 ? rd<uintptr_t>(arr) : 0;
}

// On foot, getting into a vehicle (ikt: GET_VEHICLE_PED_IS_TRYING_TO_ENTER; here GET_VEHICLE_PED_IS_ENTERING): if its
// engine is off it is kept off with the game's auto-start disabled (ikt: SET_VEHICLE_ENGINE_ON(v, false, false, true)
// while it is not running). GTA VI has no engine-running native here, so the drivetrain hook is pointed at the car
// (its first wheel, returned for g_playerWheel0) and its engine speed read as in the car (running: 5 rad/s and up); a
// car whose drivetrain does not update within 300 ms (asleep) counts as off. Returns the wheel to watch, or 0.
uintptr_t disableAutostartOnFoot(const Ped& ped) {
    if (!g_cfg.disableAutostart || !g_hooked) {
        g_s.enterOff = false, g_s.enterObj = 0;
        return 0;
    }
    static const bool ok = nativeOk(N_GET_VEHICLE_PED_IS_ENTERING, "disable autostart (vehicle being entered)");
    if (!ok || !ped.valid()) return 0;
    const Vehicle v = vh::invoke<Entity>(N_GET_VEHICLE_PED_IS_ENTERING, ped, false);
    const uintptr_t vp = v.valid() ? entityObject(v) : 0;
    const uint64_t now = GetTickCount64();
    if (!vp) return 0;  // not entering (or done: the seat entry in tick() uses what is kept)
    const uintptr_t w0 = vehWheel0(vp);
    if (!w0) return 0;
    if (vp != g_s.enterObj) {
        g_s.enterObj = vp, g_s.enterSince = now, g_s.enterOff = false;
        g_s.enterSeq = g_drvSeq.load(std::memory_order_relaxed);
    }
    g_s.enterLast = now;
    bool off;
    if (g_drvSeq.load(std::memory_order_relaxed) != g_s.enterSeq) {
        // The hook has reported this car's engine (it only counts a car whose wheel set holds w0).
        const uintptr_t eng = g_engine.load(std::memory_order_relaxed);
        off = !eng || rd<float>(eng + E_SPEED) < 5.0f;
    } else {
        off = now - g_s.enterSince > 300;
    }
    // Once judged off it stays so for this entry (the turn-off below would otherwise read as a running engine
    // spinning down).
    if (off || g_s.enterOff) {
        if (!g_s.enterOff) logf("engine: off while getting in, auto-start disabled (DisableAutostart)");
        g_s.enterOff = true;
        vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, v, false, false, true);
    }
    return w0;
}

// Getting into the driver's seat: with DisableAutostart, the engine of the car just entered with its engine off stays
// off (keyOff: the engine button, a throttle start or a push start start it, as after the button).
void disableAutostartOnEntry(uintptr_t vp) {
    const bool keep = g_cfg.disableAutostart && g_s.enterOff && g_s.enterObj == vp && GetTickCount64() - g_s.enterLast < 4000;
    g_s.keyOff = g_s.entryKeyOff = keep;
    g_s.enterOff = false, g_s.enterObj = 0;
}

// The exit control (ikt ControlVehicleExit): a tap (released within 250 ms) leaves the engine as it was when it was
// pressed (ikt: SET_VEHICLE_ENGINE_ON(v, wasRunning, true, DisableAutostart)); a long press turns it off (ikt). The
// "on" is repeated each tick until the player has been out for 1 s (or 6 s pass, or the player drives it again), as
// the game turns it off during the exit. veh / driving: the car the player drives this tick, if any.
void leaveEngineRunning(const Vehicle& veh, bool driving, float engineRadS) {
    if (!g_cfg.leaveEngineRunning) {
        g_s.exitDownAt = 0, g_s.leftUntil = 0, g_s.engRunPrev = false;
        return;
    }
    static const bool ok = nativeOk(N_IS_CONTROL_PRESSED, "leave engine running (exit control)");
    if (!ok) return;
    const uint64_t now = GetTickCount64();
    bool down = false;
    for (const int grp : {0, 2}) down = down || vh::invoke<bool>(N_IS_CONTROL_PRESSED, grp, IN_VEH_EXIT);
    if (down) {
        if (!g_s.exitDownAt) {
            if (driving) {  // only a press made in the driver's seat counts
                g_s.exitDownAt = now, g_s.exitLong = false;
                g_s.exitVeh = veh, g_s.exitWasRunning = g_s.engRunPrev && !g_s.keyOff && !g_s.stalled;
            }
        } else if (!g_s.exitLong && now - g_s.exitDownAt > 250) {
            g_s.exitLong = true;
            g_s.leftUntil = 0;
            if (g_s.exitVeh.valid()) vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, g_s.exitVeh, false, false, g_cfg.disableAutostart);
            logf("engine: off (long press of exit, LeaveEngineRunning)");
        }
    } else if (g_s.exitDownAt) {
        if (!g_s.exitLong && g_s.exitWasRunning && g_s.exitVeh.valid()) {
            g_s.leftVeh = g_s.exitVeh, g_s.leftUntil = now + 6000, g_s.leftOutSince = 0;
            logf("engine: left running (tap of exit, LeaveEngineRunning)");
        }
        g_s.exitDownAt = 0;
    }
    if (g_s.leftUntil) {
        const bool inIt = driving && veh.valid() && entityObject(veh) == entityObject(g_s.leftVeh);
        if (!inIt && !g_s.leftOutSince) g_s.leftOutSince = now;
        const bool back = inIt && g_s.leftOutSince;  // got back in after being out
        if (now > g_s.leftUntil || back || (g_s.leftOutSince && now - g_s.leftOutSince > 1000) ||
            !g_s.leftVeh.valid() || (inIt && g_s.keyOff)) {
            g_s.leftUntil = 0;
        } else {
            vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, g_s.leftVeh, true, true, g_cfg.disableAutostart);
        }
    }
    if (driving) g_s.engRunPrev = engineRadS >= 5.0f;
    else g_s.engRunPrev = false;
}

// ikt's assist buttons ([buttons] ToggleABS / ToggleTCS / ToggleESP / CycleAssists; ToggleLSD is MozaVI's). Each switch
// is saved to MozaVI.ini, as the menu saves (ikt keeps it until its settings are saved).
struct AssistPresses { int abs, tcs, esp, lsd, cycle; };
void assistButtons(const AssistPresses& p) {
    auto set = [](bool& v, bool on, const char* key) {
        v = on;
        writeSetting("assists", key, on ? "1" : "0");  // the car file in use, if any (ikt: the active config)
    };
    auto flip = [&](int presses, bool& v, const char* key, const char* name) {
        if (!(presses & 1)) return;  // an even number of presses in one tick changes nothing
        set(v, !v, key);
        char msg[64];
        std::snprintf(msg, sizeof msg, "MozaVI: %s %s", name, v ? "on" : "off");
        notify(NL_INFO, msg);
        logf("assists: %s %s (button)", name, v ? "on" : "off");
    };
    Config& c = g_cfg;
    flip(p.abs, c.abs, "ABS", "ABS");
    flip(p.tcs, c.tcs, "TCS", "TCS");
    flip(p.esp, c.esp, "ESP", "ESC");  // ikt calls it ESC on screen
    flip(p.lsd, c.lsd, "LSD", "LSD");
    for (int i = 0; i < p.cycle; ++i) {
        // ikt: count the assists on (ABS, ESC, TCS); none -> all three, otherwise one fewer: all -> ABS + TCS -> ABS ->
        // none.
        const int on = c.abs + c.esp + c.tcs;
        const int next = on == 0 ? 3 : on - 1;
        set(c.abs, next >= 1, "ABS"), set(c.tcs, next >= 2, "TCS"), set(c.esp, next >= 3, "ESP");
        static const char* const kNames[] = {"none", "ABS only", "ABS + TCS", "ABS, TCS, ESC"};
        char msg[64];
        std::snprintf(msg, sizeof msg, "MozaVI: Assists: %s", kNames[next]);
        notify(NL_INFO, msg);
        logf("assists: cycle to %s (button)", kNames[next]);
    }
}

// A held button for an action that lasts while it is held (the horn, the look buttons). Just (re)bound while held,
// as the press that taught it in the menu: not until it has been let go once.
struct HeldSeen { int bound = -1; bool wait = false; };
bool heldButton(int diagram, HeldSeen& s) {
    const bool down = btnDown(diagram);
    if (diagram != s.bound) s.bound = diagram, s.wait = down;
    if (!down) s.wait = false;
    return down && !s.wait;
}

// ikt's car buttons (WheelInput CheckButtons: checkVehicleInputButtons, checkCameraButtons, checkRadioButtons), as
// the game's own controls for the next frame. Held: the horn and look back on pads 0 and 2 (as the pedals and
// AutoLookBack); look left / right as the look stick (-1 / +1) on pads 0, 1 (the camera's group) and 2. ikt instead
// snaps the camera to 90 degrees with SET_GAMEPLAY_CAM_RELATIVE_HEADING, which ViceHook's table for this build does not
// have, so here the camera turns while the button is held and the game brings it back. Both held: look back (ikt
// 180 degrees). Presses: lights, camera and radio on pad 0 only (ikt's pad), so one press cannot toggle twice. ikt's
// radio buttons act on release and a 1 s hold turns the radio off; there is no radio-off control or native here
// (plan 6.19), so they act on the press.
struct CarPresses { int lights, camera, radioNext, radioPrev; };
// [buttons] Phone...: the phone reads the pad itself, not the controls SET_CONTROL_VALUE_NEXT_FRAME sets (user
// 2026-12-15: the frontend and script pad controls went in, the phone did not move). So these buttons are held as real
// Xbox buttons: MozaVI hooks xinput1_4!XInputGetState in the game's process (VODKA / larp read the host's pad through
// it) and ORs them into slot 0's reading; a slot 0 with no pad reads as one while a button is held. Dropped 250 ms
// after the last tick that set them. MozaVI's own controller readings use the original (xinGet), so they never see
// these. A larp build that reads pads through SDL3 (LARP_SDL_PATH) does not call XInput: there it does nothing.
constexpr uint16_t PADO_A = XINPUT_GAMEPAD_A, PADO_B = XINPUT_GAMEPAD_B, PADO_UP = XINPUT_GAMEPAD_DPAD_UP;
constexpr uint16_t PADO_DOWN = XINPUT_GAMEPAD_DPAD_DOWN, PADO_LEFT = XINPUT_GAMEPAD_DPAD_LEFT;
constexpr uint16_t PADO_RIGHT = XINPUT_GAMEPAD_DPAD_RIGHT;
using XinGetFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XinGetFn g_xinOrig = nullptr;
std::atomic<uint32_t> g_xinExtra{0};
std::atomic<uint64_t> g_xinExtraAt{0};
std::atomic<int32_t> g_xinStick{0};  // [buttons] DriveByStick: right stick X (low 16 bits) and Y (high), with g_xinExtra
DWORD WINAPI xinHook(DWORD slot, XINPUT_STATE* st) {
    DWORD r = g_xinOrig(slot, st);
    if (!st) return r;
    // MozaVI's menu open: the game reads every controller at rest (a d-pad that moves the menu does not also take the
    // phone out or switch weapons). MozaVI's own menu reads the pad through xinGet, unaffected.
    if (g_menuOpen.load(std::memory_order_relaxed) && r == ERROR_SUCCESS) {
        std::memset(&st->Gamepad, 0, sizeof st->Gamepad);
        st->dwPacketNumber = 0x40000000u;  // one reading for the whole time; the real ones after it differ
        return r;
    }
    if (slot != 0) return r;
    const uint64_t at = g_xinExtraAt.load(std::memory_order_acquire);
    const bool fresh = at && GetTickCount64() - at < 250;
    const uint16_t extra = fresh ? static_cast<uint16_t>(g_xinExtra.load()) : 0;
    const int32_t stick = fresh ? g_xinStick.load() : 0;
    const int16_t rx = static_cast<int16_t>(stick & 0xffff), ry = static_cast<int16_t>((stick >> 16) & 0xffff);
    static std::atomic<uint64_t> last{0};
    static std::atomic<DWORD> bump{0};
    const uint64_t key = extra | (static_cast<uint64_t>(static_cast<uint32_t>(stick)) << 16);
    if (last.exchange(key) != key) bump.fetch_add(1);  // a new reading: XInput readers skip an unchanged packet
    if (r != ERROR_SUCCESS) {
        if (!extra && !stick) return r;
        std::memset(st, 0, sizeof *st);
        r = ERROR_SUCCESS;
    }
    st->Gamepad.wButtons |= extra;
    if (rx) st->Gamepad.sThumbRX = rx;
    if (ry) st->Gamepad.sThumbRY = ry;
    st->dwPacketNumber += bump.load();
    return r;
}
// MozaVI's own controller readings: the pad as it is.
DWORD xinGet(DWORD slot, XINPUT_STATE* st) { return g_xinOrig ? g_xinOrig(slot, st) : XInputGetState(slot, st); }
void installPadHook() {
    void* target = nullptr;
    if (MH_CreateHookApiEx(L"xinput1_4", "XInputGetState", reinterpret_cast<void*>(&xinHook),
                           reinterpret_cast<void**>(&g_xinOrig), &target) != MH_OK ||
        MH_EnableHook(target) != MH_OK) {
        g_xinOrig = nullptr;
        logf("phone: XInput hook failed (the phone buttons do nothing)");
        return;
    }
    logf("phone: XInput hook on (wheel buttons can hold the pad's d-pad, A, B, X and Y)");
}
void padOverlayHold(uint32_t buttons, int16_t rx = 0, int16_t ry = 0) {
    g_xinExtra.store(buttons, std::memory_order_relaxed);
    g_xinStick.store(static_cast<int32_t>(static_cast<uint16_t>(rx) | (static_cast<uint32_t>(static_cast<uint16_t>(ry)) << 16)),
                     std::memory_order_relaxed);
    g_xinExtraAt.store(GetTickCount64(), std::memory_order_release);
}

// Phone takes the phone out as the controller's d-pad up does (held as long as the wheel button is); while the phone
// is out (IS_PED_RUNNING_MOBILE_PHONE_TASK) the phone buttons are the d-pad, A and B. A press shorter than a script
// tick is held for one tick. Returns true while the phone is out, with the buttons it used in mask (bit = diagram
// number), whose other functions then wait until they are let go.
uint64_t phoneButtons(bool& used) {
    static BtnSeen sUp, sDown, sLeft, sRight, sSel, sBack, sPA, sPB, sPX, sPY, sPLB, sPRB, sPSt;
    static bool wasOpen = false;
    const Config& c = g_cfg;
    auto now = [](int d, BtnSeen& s) { return newPresses(d, s) > 0 || (d > 0 && btnDown(d)); };
    // [buttons] PadA..PadY: held as the Xbox buttons at all times (not while MozaVI's menu is open).
    const uint32_t pass = (now(c.btnPadA, sPA) ? PADO_A : 0) | (now(c.btnPadB, sPB) ? PADO_B : 0) |
                          (now(c.btnPadX, sPX) ? XINPUT_GAMEPAD_X : 0) | (now(c.btnPadY, sPY) ? XINPUT_GAMEPAD_Y : 0) |
                          (now(c.btnPadLB, sPLB) ? XINPUT_GAMEPAD_LEFT_SHOULDER : 0) |
                          (now(c.btnPadRB, sPRB) ? XINPUT_GAMEPAD_RIGHT_SHOULDER : 0) |
                          (now(c.btnPadSticks, sPSt) ? XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB : 0) |
                          (driveByActive() && btnDown(c.btnDriveByAim) ? XINPUT_GAMEPAD_LEFT_SHOULDER : 0) |
                          (driveByActive() && btnDown(c.btnDriveByFire) ? XINPUT_GAMEPAD_RIGHT_SHOULDER : 0);
    static BtnSeen sOpen;
    // Taking the phone out: [buttons] PhoneOpen if set, else the Phone button (also "up" inside the phone).
    // A press that closed MozaVI's menu (PhoneOpen = Menu back) does not take the phone out: wait for its release.
    static bool openWait = false;
    const int openBtn = c.btnPhoneOpen > 0 ? c.btnPhoneOpen : c.btnPhone;
    bool open = now(openBtn, sOpen);
    if (g_menuOpen.load()) openWait = true;
    else if (openWait && !btnDown(openBtn)) openWait = false;
    if (openWait) open = false;
    bool up = now(c.btnPhone, sUp);
    const bool dn = now(c.btnPhoneDown, sDown), lt = now(c.btnPhoneLeft, sLeft);
    const bool rt = now(c.btnPhoneRight, sRight), sel = now(c.btnPhoneSelect, sSel), bk = now(c.btnPhoneBack, sBack);
    // [buttons] DpadStick: phone away, the d-pad is a slow right stick (look around; fine aim while aiming).
    int16_t rx = 0, ry = 0;
    static uint64_t xSince = 0, ySince = 0;  // [buttons] DpadStickRampMs: when each axis's direction went down
    if (g_cfg.dpadStick > 0 && !g_phoneOpen) {
        const int dx = (btnDown(c.btnPhoneRight) ? 1 : 0) - (btnDown(c.btnPhoneLeft) ? 1 : 0);
        const int dy = (btnDown(c.btnPhone) ? 1 : 0) - (btnDown(c.btnPhoneDown) ? 1 : 0);
        const uint64_t t = nowMs();
        if (!dx) xSince = 0; else if (!xSince) xSince = t;
        if (!dy) ySince = 0; else if (!ySince) ySince = t;
        const auto mag = [&](uint64_t since) {
            const float top = std::clamp(g_cfg.dpadStick, 0.0f, 1.0f);
            const float start = std::clamp(g_cfg.dpadStickStart, 0.0f, 1.0f);
            const float k = g_cfg.dpadStickRampMs > 0 ? std::min(1.0f, (t - since) / g_cfg.dpadStickRampMs) : 1.0f;
            return static_cast<int16_t>(top * (start + (1.0f - start) * k) * 32767.0f);
        };
        rx = static_cast<int16_t>(dx * mag(xSince));
        ry = static_cast<int16_t>(dy * mag(ySince));
        // The XInput stick alone did not move the view (user 2026-12-17); the look controls, as look left / right
        // did, move it: LOOK_LR + right, LOOK_UD + down.
        if ((rx || ry) && !g_menuOpen.load())
            for (int pad : {0, 1, 2}) {
                if (rx) injectAxis(pad, IN_LOOK_LR, rx / 32767.0f);
                if (ry) injectAxis(pad, IN_LOOK_UD, -ry / 32767.0f);
            }
    }
    // [camera] ReverseLook: first person and reversing: the look stick held over a shoulder, unless the d-pad turns it.
    if (g_cfg.reverseLook > 0 && g_reversing && g_fpOn && !rx && !g_menuOpen.load())
        for (int pad : {0, 1, 2}) injectAxis(pad, IN_LOOK_LR, g_cfg.reverseLook == 2 ? -1.0f : 1.0f);
    used = false;
    if (g_menuOpen.load()) return padOverlayHold(0), wasOpen = false, 0;  // the d-pad drives MozaVI's menu
    if (!g_phoneOpen) {
        if (wasOpen) logf("phone: away");
        wasOpen = false;
        padOverlayHold((open ? PADO_UP : 0) | pass, rx, ry);
        return 0;
    }
    if (!wasOpen) logf("phone: out; wheel buttons drive it");
    wasOpen = true, used = true;
    const uint32_t held = (up ? PADO_UP : 0) | (dn ? PADO_DOWN : 0) | (lt ? PADO_LEFT : 0) | (rt ? PADO_RIGHT : 0) |
                          (sel ? PADO_A : 0) | (bk ? PADO_B : 0);
    static uint32_t heldPrev = 0;
    if (held && held != heldPrev) logf("phone: holding pad buttons 0x%x", held);
    heldPrev = held;
    padOverlayHold(held | pass);
    uint64_t mask = 0;
    for (int d : {c.btnPhone, c.btnPhoneDown, c.btnPhoneLeft, c.btnPhoneRight, c.btnPhoneSelect, c.btnPhoneBack})
        if (d > 0 && d <= 64) mask |= 1ull << (d - 1);
    return mask;
}

void sendKey(UINT vk, bool up);  // [keys] (below)
bool copyGuarded(void* dst, uintptr_t src, size_t n);
// [camera] AutoFirstPerson: the title's view mode, as VODKA reads and holds it (vodka apps/larp hooks.rs
// first_person, larp-game hooks table for 1.0.2.1): the accessor at +0x5073C20 (no arguments; a lookup in a global
// table, no thread state) returns the object whose u32 at +0x98 is the view mode, 2 = first person. -1 if the code
// differs from 1.0.2.1 or there is no object yet.
constexpr uintptr_t RVA_VIEW_STATE = 0x5073c20, VIEW_MODE_AT = 0x98;
constexpr uint8_t kViewStatePrologue[] = {0x48, 0x83, 0xEC, 0x28, 0xE8};
// The view mode's address, or nullptr (no object yet, or the code differs from 1.0.2.1).
volatile uint32_t* viewModePtr() {
    static int ok = -1;  // the accessor's code checked once
    if (ok < 0) {
        uint8_t got[sizeof kViewStatePrologue] = {};
        ok = copyGuarded(got, g_base + RVA_VIEW_STATE, sizeof got) &&
             std::memcmp(got, kViewStatePrologue, sizeof got) == 0;
        logf("camera: view mode %s", ok ? "found" : "not found (code differs from 1.0.2.1; first person is off)");
    }
    if (!ok) return nullptr;
    __try {
        const uintptr_t st = reinterpret_cast<uintptr_t (*)()>(g_base + RVA_VIEW_STATE)();
        return st > 0x10000 ? reinterpret_cast<volatile uint32_t*>(st + VIEW_MODE_AT) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
int viewModeNow() {
    volatile uint32_t* p = viewModePtr();
    if (!p) return -1;
    __try {
        return static_cast<int>(*p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}
// Writes the view mode; false if it could not.
bool setViewMode(uint32_t v) {
    volatile uint32_t* p = viewModePtr();
    if (!p) return false;
    __try {
        *p = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The view now (first person or not): read from the game, or MozaVI's own count of F7 presses where it cannot be
// read. F7 is pressed while the view differs from the one wanted, at most once a second (VODKA switches at its next
// camera selection, behind a short black cut) and three times in a row for one change (then it waits for the next).
uint32_t g_fpSaved = 0;  // the title's own view mode while MozaVI holds first person

// [steering] HandsFullTurn: the driver's hands. The in-car steering animation (+0x73C2A0; r8 the vehicle) reads the
// car's entity property "Steering" (joaat 0x74D5E091, -1..1, set from the real steer by +0x381B8CE) through the
// property getter +0x4EC2DA0 (rcx store, rdx -> {float, int}, r8 key = hash << 32), turns it into a 0..1 blend
// (0.5 - 0.5 x steer), smooths it and sets the anim signal 0x50F90A63. While that function runs for the player's car,
// the getter hands it the rim's angle / HandsFullTurn (clamped to -1..1) instead; physics and every other reader get
// the real value. The sign between the rim and the property is learnt once from the real value.
constexpr uintptr_t RVA_HANDS_ANIM = 0x73c2a0, RVA_PROP_GET = 0x4ec2da0;
constexpr uint8_t kHandsPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
constexpr uint8_t kPropGetPrologue[] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x28};
constexpr uint32_t kSteeringPropHash = 0x74D5E091u;  // joaat("steering")
std::atomic<uintptr_t> g_handsVp{0};
// The rim steers: the wheel drives and the controller's left stick rests (steering with the stick alone does not
// switch MozaVI's input, but the game follows it). Otherwise the in-car wheel and hands keep the game's own turn.
extern bool g_rimSteers;
// The property's sign against g_in.steer: -1 in every recording (2026-12-15). Relearnt only from 30 readings in a row
// that agree, each with a clear turn (the car's steer lags the rim, so near centre they can briefly disagree), then kept.
std::atomic<int> g_handsSign{-1};
thread_local bool t_inHands = false;
thread_local float t_handsPhase = -1.0f;  // the blend position for the value MozaVI gave; -1 none this call
using HandsFn = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
HandsFn g_handsOrig = nullptr;
uint64_t __fastcall handsHook(uintptr_t a1, uintptr_t a2, uintptr_t veh, uintptr_t a4) {
    const uintptr_t vp = g_handsVp.load(std::memory_order_relaxed);
    const bool mine = vp && veh == vp;
    if (mine) t_inHands = true, t_handsPhase = -1.0f;
    const uint64_t r = g_handsOrig(a1, a2, veh, a4);
    if (mine) t_inHands = false;
    return r;
}
using PropGetFn = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uint64_t);
PropGetFn g_propGetOrig = nullptr;
uint64_t __fastcall propGetHook(uintptr_t store, uintptr_t out, uint64_t key) {
    const uint64_t r = g_propGetOrig(store, out, key);
    if (t_inHands && g_rimSteers && static_cast<uint32_t>(key >> 32) == kSteeringPropHash && out > 0x10000) {
        float* v = reinterpret_cast<float*>(out);
        float rim = g_in.steer;
        fastRim(&rim);  // the newest rim position when the direct channel has one
        static int votes = 0, voteSign = 0;
        static bool settled = false;
        if (!settled && std::fabs(*v) > 0.15f && std::fabs(rim) > 0.1f) {
            const int sg = *v * rim > 0 ? 1 : -1;
            votes = sg == voteSign ? votes + 1 : 1, voteSign = sg;
            if (votes >= 30) g_handsSign = sg, settled = true;
        }
        const int sign = g_handsSign.load(std::memory_order_relaxed);
        if (sign && g_cfg.handsFullTurn > 0.0f) {
            const float range = g_cfg.wheelRange >= 90.0f ? g_cfg.wheelRange
                                : g_in.wheelAngle >= 90.0f ? g_in.wheelAngle : 900.0f;
            *v = clampf(sign * rim * 0.5f * range / g_cfg.handsFullTurn, -1.0f, 1.0f);
            t_handsPhase = clampf(0.5f - 0.5f * *v, 0.0f, 1.0f);  // the function's own mapping (+0x73C32A)
        }
    }
    return r;
}
// The function eases the blend toward that position (current + (target - current) x rate x 4 per call) before setting
// the signal through +0x51DB8E0 (rcx, edx signal hash, xmm2 value, r9, stack); the hands then trail a quick rim. For
// the player's car the signal gets the target itself, so the hands move with the rim.
constexpr uintptr_t RVA_ANIM_SIGNAL = 0x51db8e0;
constexpr uint8_t kSignalPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x40};
constexpr uint32_t kHandsSignal = 0x50F90A63u;
using SignalFn = uint64_t(__fastcall*)(uintptr_t, uint32_t, float, uintptr_t, uintptr_t);
SignalFn g_signalOrig = nullptr;
uint64_t __fastcall signalHook(uintptr_t net, uint32_t hash, float v, uintptr_t a4, uintptr_t a5) {
    if (t_inHands && hash == kHandsSignal && t_handsPhase >= 0.0f) v = t_handsPhase;
    return g_signalOrig(net, hash, v, a4, a5);
}
void installHandsHook() {
    hookAt(RVA_ANIM_SIGNAL, kSignalPrologue, sizeof kSignalPrologue, reinterpret_cast<void*>(&signalHook),
           reinterpret_cast<void**>(&g_signalOrig), "driver's hands: blend");
    if (hookAt(RVA_HANDS_ANIM, kHandsPrologue, sizeof kHandsPrologue, reinterpret_cast<void*>(&handsHook),
               reinterpret_cast<void**>(&g_handsOrig), "driver's hands"))
        hookAt(RVA_PROP_GET, kPropGetPrologue, sizeof kPropGetPrologue, reinterpret_cast<void*>(&propGetHook),
               reinterpret_cast<void**>(&g_propGetOrig), "driver's hands: steering read");
}
// [buttons] Wipers / WiperSpeed (2026-12-16): the game has no wiper switch that moves the blades (WindscreenWipersState
// is stored only). Each car's wiper logic +0x900FB0 (rcx = the wiper unit, vehicle at [rcx+8] & ~0xF) reads the rain
// amount (+0xAB46204): under 0.1 the blades park; up to 0.5 one wipe, then a 1.25 s pause; over 0.5 continuous; the
// wipe speed is min(rain + 0.5, 1.25) x 2.5. MozaVI hooks it and, for the player's car only, sets the rain amount it
// sees for the call: Off 0, intermittent 0.3, slow and fast 0.6. Auto: untouched (the game's rain wipes). The game's
// speeds only span 2.5 to 3.1 when continuous, so slow and fast set the speed itself, in the unit's setter +0x9013E0
// (rcx unit, xmm1 target, xmm2 speed) and the blade animation event +0x4556BC0 (rcx vehicle, xmm1, xmm2 speed).
constexpr uintptr_t RVA_WIPER_LOGIC = 0x900fb0, RVA_RAIN_AMOUNT = 0xab46204;
constexpr uint8_t kWiperPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x40};
using WiperFn = uint64_t(__fastcall*)(uintptr_t);
WiperFn g_wiperOrig = nullptr;
int g_wiperPresses = 0, g_wiperSpeedPresses = 0;
std::atomic<int> g_wiperMode{0};  // 0 the game's (WipersAuto), 1 off, 2 on
std::atomic<int> g_wiperSpeed{1};  // 1 intermittent, 2 slow, 3 fast
thread_local float t_wipeSpeed = 0;  // > 0: the speed for the player's wipes in this call
constexpr uintptr_t RVA_WIPER_SET = 0x9013e0, RVA_WIPE_EVENT = 0x4556bc0;
constexpr uint8_t kWiperSetPrologue[] = {0x56, 0x48, 0x83, 0xec, 0x20, 0xc5, 0xfa, 0x10, 0x81, 0xf4, 0x00, 0x00, 0x00};
constexpr uint8_t kWipeEventPrologue[] = {0x56, 0x57, 0x53, 0x48, 0x81, 0xec, 0xa0, 0x00, 0x00, 0x00};
using WiperSpeedFn = uint64_t(__fastcall*)(uintptr_t, float, float);
WiperSpeedFn g_wiperSetOrig = nullptr, g_wipeEventOrig = nullptr;
uint64_t __fastcall wiperSetHook(uintptr_t unit, float target, float speed) {
    return g_wiperSetOrig(unit, target, t_wipeSpeed > 0 && speed > 0 ? t_wipeSpeed : speed);
}
uint64_t __fastcall wipeEventHook(uintptr_t veh, float target, float speed) {
    return g_wipeEventOrig(veh, target, t_wipeSpeed > 0 && speed > 0 ? t_wipeSpeed : speed);
}
uint64_t __fastcall wiperHook(uintptr_t unit) {
    const int mode = g_wiperMode.load();
    const uintptr_t vp = g_handsVp.load();
    uintptr_t veh = 0;
    if (mode && vp) __try { veh = rd<uintptr_t>(unit + 8) & ~uintptr_t{0xf}; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    const int speed = std::clamp(g_wiperSpeed.load(), 1, 3);
    if (!mode || !vp || veh != vp) return g_wiperOrig(unit);
    static const float kRain[4] = {0, 0.3f, 0.6f, 0.6f}, kSpeed[4] = {0, 0, 1.8f, 4.0f};
    float* rain = reinterpret_cast<float*>(g_base + RVA_RAIN_AMOUNT);
    const float was = *rain;
    *rain = mode == 1 ? 0.0f : kRain[speed];
    t_wipeSpeed = mode == 1 ? 0.0f : kSpeed[speed];
    const uint64_t r = g_wiperOrig(unit);
    t_wipeSpeed = 0;
    *rain = was;
    return r;
}
// RE probe (2026-12-16): the car's DriveMode / DriveAssist / SteerAssist and the pedal curves. The player's input
// function +0x14381D730 sets DriveAssist and SteerAssist every frame (+0x14381F390: None unless a camera or task asks
// for Cinematic / Avoidance / ILO), then +0x14381F750 shapes the two pedal values (rdx, r8 -> floats) with curves from
// its object: [+0xB8] (Sport, and when unset) or [+0xC8] (Comfort), and [+0xD8] for the second pedal; each curve is
// (count u32 at +0x14, points at +0x18), evaluated by +0x14519D310. Read-only hook: logs the curves once, then every
// 2 s the property values and one pedal pair before and after.
constexpr uintptr_t RVA_PEDAL_CURVES = 0x381f750;
constexpr uint8_t kPedalCurvePrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x50};
using PedalCurveFn = void(__fastcall*)(uintptr_t, float*, float*);
PedalCurveFn g_pedalCurveOrig = nullptr;
void logCurve(const char* what, uintptr_t c) {
    if (!c) { logf("drive probe: %s curve: none", what); return; }
    const uint32_t n = rd<uint32_t>(c + 0x14);
    const uintptr_t pts = rd<uintptr_t>(c + 0x18);
    char line[512];
    int len = std::snprintf(line, sizeof line, "drive probe: %s curve: %u points:", what, n);
    for (uint32_t i = 0; pts && i < n && i < 24 && len < 480; ++i)
        len += std::snprintf(line + len, sizeof line - len, " %.3f", rd<float>(pts + i * 4ull));
    logf("%s", line);
}
void __fastcall pedalCurveHook(uintptr_t obj, float* a, float* b) {
    const float a0 = *a, b0 = *b;
    g_pedalCurveOrig(obj, a, b);
    static uint64_t at = 0;
    static uintptr_t curvesFor = 0;
    if (nowMs() - at < 2000) return;
    at = nowMs();
    __try {
        if (curvesFor != obj) {
            curvesFor = obj;
            logCurve("Sport (+0xB8)", rd<uintptr_t>(obj + 0xb8));
            logCurve("Comfort (+0xC8)", rd<uintptr_t>(obj + 0xc8));
            logCurve("second pedal (+0xD8)", rd<uintptr_t>(obj + 0xd8));
        }
        struct { uint32_t v; int32_t i; uint64_t pad; } dm{0, 0, 0}, da{0, 0, 0}, sa{0, 0, 0};
        const uintptr_t store = rd<uintptr_t>(obj + 8);
        if (store && g_propGetOrig) {
            g_propGetOrig(store, reinterpret_cast<uintptr_t>(&dm), 0xD0D4167Aull << 32);
            g_propGetOrig(store, reinterpret_cast<uintptr_t>(&da), 0xDCC87F87ull << 32);
            g_propGetOrig(store, reinterpret_cast<uintptr_t>(&sa), 0xA254B4F8ull << 32);
        }
        logf("drive probe: DriveMode %u, DriveAssist %u, SteerAssist %u; pedals %.3f -> %.3f, %.3f -> %.3f", dm.v, da.v,
             sa.v, a0, *a, b0, *b);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        at = nowMs() + 600000;
    }
}
// RE probe (2026-12-16, static): GTA VI's own tyre model. Each wheel has a tyre object at wheel +0xAE0 (set up by
// +0x5F0420 from the tyre table, entries 0xA8 bytes: the PSO CTyreDataSet; [T+0] that entry, [T+8] the active
// performance block (road / off-road): +0 fPeakSlipAngle, +4 fPeakSlipRatio, +8 fAdhesionLimitAngle, +0xC
// fAdhesionLimitRatio, +0x10 fPeakForceCoefficient, +0x14 fSlidingForceCoefficient, +0x18 fLongitudinalFrictionMult,
// +0x1C fLateralFrictionMult). Wheel fields from it: +0xB60 lateral slip (tan of the slip angle, +0x14518EE00),
// +0xB64 slip ratio, +0xB70 / +0xB74 the tyre's peak lateral slip (tan) / peak slip ratio, +0xB80 / +0xB84 the
// adhesion limits, +0xBBC load, +0xBD8 temperature, +0xBE0 a grip multiplier (T+0x100, multiplies the friction),
// +0xBEC wear, +0xBF0 the tyre's name hash. +0x144EA9610 (T, out, xmm2 / xmm3 slips, load, nominal load) is the tyre
// force: out[0] lateral, out[1] longitudinal (N, the friction-circle result), out+0x10 / +0x20 peak and sliding
// friction (lat, long). The wheel-spin solver (+0x24F83F0, from the car's physics step) calls it per wheel. Read-only
// hook: keeps the last force for the player's wheels, for the FFB packet (version 3).
constexpr uintptr_t RVA_TYRE_FORCE = 0x4ea9610;
constexpr uint8_t kTyreForcePrologue[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xec, 0x30, 0x01, 0x00, 0x00};
using TyreForceFn = void(__fastcall*)(uintptr_t, float*, float, float, uintptr_t, float, float);
TyreForceFn g_tyreForceOrig = nullptr;
struct TyreSeen { std::atomic<float> fLat{0}, fLong{0}; std::atomic<uint32_t> n{0}; };
TyreSeen g_tyreSeen[6];
void __fastcall tyreForceHook(uintptr_t t, float* out, float s2, float s3, uintptr_t state, float load, float nominal) {
    g_tyreForceOrig(t, out, s2, s3, state, load, nominal);
    for (int i = 0; i < 6; ++i) {
        const uintptr_t w = g_playerWheels[i].load(std::memory_order_relaxed);
        if (!w || t != w + W_TYRE_DATA) continue;
        TyreSeen& ts = g_tyreSeen[i];
        ts.fLat.store(out[0], std::memory_order_relaxed), ts.fLong.store(out[1], std::memory_order_relaxed);
        ts.n.fetch_add(1, std::memory_order_relaxed);
        break;
    }
}
// One wheel's tyre as the game's own tyre model has it, for the FFB (JSON "frontAlign" / "tyreGrip", packet v3).
// slip / peak: rad, the lateral slip angle (the game's sign) and the tyre's peak; grip: the active performance
// block's peak friction x the grip multiplier, over the tyre's road peak (1 on the road block, less off-road);
// fLat / fLong: N, the tyre force function's last result for this wheel (0 until the hook sees it).
struct GameTyre {
    bool ok;
    float slip, peak, peakRatio, grip, mu, fLat, fLong;
};
GameTyre readGameTyre(uintptr_t wp) {
    GameTyre g{};
    const float tPeak = rd<float>(wp + W_PEAK_LAT), tSlip = rd<float>(wp + W_LAT_SLIP);
    const uintptr_t perf = rd<uintptr_t>(wp + W_TYRE_PERF), data = rd<uintptr_t>(wp + W_TYRE_DATA);
    const float mu = rd<float>(perf + 0x10), roadMu = rd<float>(data + 0x10), mult = rd<float>(wp + W_GRIP_MULT);
    if (!(tPeak > 0.005f && tPeak < 3.0f) || !std::isfinite(tSlip) || !(mu > 0.05f && mu < 5.0f) ||
        !(roadMu > 0.05f && roadMu < 5.0f) || !(mult >= 0.0f && mult < 5.0f))
        return g;
    g.ok = true;
    g.slip = std::atan(tSlip), g.peak = std::atan(tPeak), g.peakRatio = rd<float>(wp + W_PEAK_RATIO);
    g.mu = mu * mult, g.grip = clampf(g.mu / roadMu, 0.0f, 2.0f);
    for (int i = 0; i < 6; ++i)
        if (g_playerWheels[i].load(std::memory_order_relaxed) == wp) {
            g.fLat = g_tyreSeen[i].fLat.load(std::memory_order_relaxed);
            g.fLong = g_tyreSeen[i].fLong.load(std::memory_order_relaxed);
            break;
        }
    return g;
}
// The steered tyres against their grip peak, for the app's steering weight. align: 1 up to the tyres' peak slip
// angle, then down to 0 at 2.5 x the peak (the shape of ikt's SAT); the mean over the steered wheels on the ground,
// and 1 below 3 m/s (the game's slip is clamped at a crawl). grip: their mean grip (above). peak: their mean peak, rad.
// [ffb] FastPacket (2026-12-16): the FFB packet goes out once per script tick (~19 Hz), so ikt's force in the app
// lagged the tyres by 50-100 ms and a stiff SAT oscillated. The body's velocity only changes once per game frame
// anyway, but the wheels' tyre slip, side force, load and suspension change every physics step, so the brake pass
// also sends those (at most every 8 ms) as "MZFW": 16-byte head (magic, u32 seq, u32 microseconds, u8 count, 3 pad)
// + 24 bytes a wheel (u8 corner, u8 flags 1 down 2 tyre known, u16 pad, f32 gameSlip rad, forceLat N, load N,
// compression, slipRatio). The app puts them into the last full packet and runs ikt's model on each.
#pragma pack(push, 1)
struct FfbFastWheel {
    uint8_t corner, flags;
    uint16_t pad;
    float gameSlip, forceLat, load, compression, slipRatio;
};
struct FfbFast {
    char magic[4];
    uint32_t seq, timeUs;
    uint8_t count, pad[3];
    FfbFastWheel w[6];
};
#pragma pack(pop)
static_assert(sizeof(FfbFastWheel) == 24 && sizeof(FfbFast) == 16 + 6 * 24, "MZFW layout");
std::atomic<bool> g_ffbFastOn{false};  // the tick: driving, the FFB packet on, [ffb] FastPacket
std::atomic<int64_t> g_ffbFastAt{0};
std::atomic<uint32_t> g_ffbFastSeq{0}, g_ffbFastSent{0};
void ffbFastSend() {
    if (!g_ffbFastOn.load(std::memory_order_relaxed)) return;
    const int64_t now = qpcNow();
    int64_t prev = g_ffbFastAt.load(std::memory_order_relaxed);
    if (now - prev < qpcFreq() * 8 / 1000 || !g_ffbFastAt.compare_exchange_strong(prev, now)) return;
    FfbFast pk{};
    std::memcpy(pk.magic, "MZFW", 4);
    pk.seq = g_ffbFastSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    pk.timeUs = static_cast<uint32_t>(now * 1000000 / qpcFreq());
    int n = 0;
    for (int i = 0; i < 6; ++i) {
        const uintptr_t wp = g_playerWheels[i].load(std::memory_order_relaxed);
        if (!wp) break;
        FfbFastWheel& w = pk.w[n++];
        w.corner = static_cast<uint8_t>(wheelCorner(wp));
        w.flags = rd<uint32_t>(wp + W_CONTACT) != 0 ? 1 : 0;
        if (const GameTyre g = readGameTyre(wp); g.ok) w.flags |= 2, w.gameSlip = g.slip, w.forceLat = g.fLat;
        w.load = rd<float>(wp + W_LOAD), w.compression = rd<float>(wp + W_COMPRESSION), w.slipRatio = rd<float>(wp + W_SLIP);
    }
    if (!n) return;
    pk.count = static_cast<uint8_t>(n);
    ffbSend(&pk, 16 + 24 * n);
    g_ffbFastSent.fetch_add(1, std::memory_order_relaxed);
}

struct FrontTyreFeel {
    bool ok;
    float align, grip, peak;
};
FrontTyreFeel frontTyreFeel(const uintptr_t* wheels, int nw, float speed) {
    FrontTyreFeel f{false, 1.0f, 1.0f, 0.0f};
    float align = 0, grip = 0, peak = 0;
    int n = 0;
    for (int pass = 0; pass < 2 && n == 0; ++pass)  // the steered wheels; without any (a flag miss), the front pair
        for (int i = 0; i < nw; ++i) {
            const uintptr_t wp = wheels[i];
            if (!wp || (pass == 0 ? !(rd<uint64_t>(wp + W_FLAGS) & 0x8) : wheelCorner(wp) >= 2)) continue;
            const GameTyre g = readGameTyre(wp);
            if (!g.ok) continue;
            const bool down = rd<uint32_t>(wp + W_CONTACT) != 0;
            const float r = std::fabs(g.slip) / g.peak;
            align += !down || speed < 3.0f || r <= 1.0f ? 1.0f : clampf(1.0f - (r - 1.0f) / 1.5f, 0.0f, 1.0f);
            grip += g.grip, peak += g.peak, ++n;
        }
    if (n) f.ok = true, f.align = align / n, f.grip = grip / n, f.peak = peak / n;
    return f;
}
void tyreProbeTick(bool driving, const uintptr_t* wheels, int /*nw*/) {
    // Once per car: the tyre's data (the drive of 2026-12-16 logged it once a second; that is done).
    static uintptr_t loggedFor = 0;
    if (!driving || !wheels[0] || loggedFor == wheels[0]) return;
    loggedFor = wheels[0];
    __try {
        const uintptr_t w = wheels[0], e = rd<uintptr_t>(w + W_TYRE_DATA), perf = rd<uintptr_t>(w + W_TYRE_PERF);
        if (!perf) return;
        logf("tyres: %08X, %s block: peak slip %.2f deg / ratio %.3f, limit %.1f deg / %.3f, peak mu %.3f, sliding mu "
             "%.3f (road peak mu %.3f), long x%.2f, lat x%.2f; load sensitivity %.3f, best temperature %.0f +- %.0f",
             rd<uint32_t>(w + 0xbf0), perf == e ? "road" : perf == e + 0x20 ? "off-road" : "other",
             rd<float>(perf), rd<float>(perf + 4), rd<float>(perf + 8), rd<float>(perf + 0xc), rd<float>(perf + 0x10),
             rd<float>(perf + 0x14), e ? rd<float>(e + 0x10) : -1.0f, rd<float>(perf + 0x18), rd<float>(perf + 0x1c),
             e ? rd<float>(e + 0x7c) : -1.0f, e ? rd<float>(e + 0x70) : -1.0f, e ? rd<float>(e + 0x74) : -1.0f);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
void installWiperHook() {
    if (!hookAt(RVA_WIPER_LOGIC, kWiperPrologue, sizeof kWiperPrologue, reinterpret_cast<void*>(&wiperHook),
                reinterpret_cast<void**>(&g_wiperOrig), "wipers"))
        return;
    hookAt(RVA_WIPER_SET, kWiperSetPrologue, sizeof kWiperSetPrologue, reinterpret_cast<void*>(&wiperSetHook),
           reinterpret_cast<void**>(&g_wiperSetOrig), "wipers: speed (unit)");
    hookAt(RVA_WIPE_EVENT, kWipeEventPrologue, sizeof kWipeEventPrologue, reinterpret_cast<void*>(&wipeEventHook),
           reinterpret_cast<void**>(&g_wipeEventOrig), "wipers: speed (blades)");
    // The drive probe (RVA_PEDAL_CURVES, 2026-12-16) is done: DriveMode Sport takes ~0.02-0.03 off light throttle.
    hookAt(RVA_TYRE_FORCE, kTyreForcePrologue, sizeof kTyreForcePrologue, reinterpret_cast<void*>(&tyreForceHook),
           reinterpret_cast<void**>(&g_tyreForceOrig), "tyre probe");  // RE probe (2026-12-16)
}
void wipersTick(bool driving) {
    static bool wasDriving = false;
    static bool takenOver = false;  // WipersAuto: a wiper button was pressed in this car, so it is by hand now
    if (!driving) {
        if (wasDriving) g_wiperMode = 0;  // a new car starts with the wipers off (by hand) or the game's
        wasDriving = false, takenOver = false;
        g_wiperPresses = g_wiperSpeedPresses = 0;
        return;
    }
    wasDriving = true;
    static const char* kSpeed[4] = {"", "intermittent", "slow", "fast"};
    char msg[64];
    // WipersAuto (2026-12-16): the game runs them by the rain until a wiper button is pressed in this car; from then on
    // they are by hand until the next car, starting from on, so the first on / off press parks them.
    if (g_cfg.wipersAuto && !takenOver) {
        if (g_wiperPresses + g_wiperSpeedPresses == 0) {
            g_wiperMode = 0;
            return;
        }
        takenOver = true;
        g_wiperMode = 2;
    }
    if (g_wiperMode.load() == 0) g_wiperMode = 1;  // by hand: off until switched on
    if (g_wiperSpeedPresses > 0) {
        g_wiperSpeed = (g_wiperSpeed.load() - 1 + g_wiperSpeedPresses) % 3 + 1;
        g_wiperMode = 2;
        std::snprintf(msg, sizeof msg, "Wipers: %s", kSpeed[g_wiperSpeed.load()]);
        notify(NL_INFO, msg);
    } else if (g_wiperPresses > 0) {
        for (int k = 0; k < g_wiperPresses; ++k) g_wiperMode = g_wiperMode.load() == 2 ? 1 : 2;
        std::snprintf(msg, sizeof msg, "Wipers: %s", g_wiperMode.load() == 2 ? kSpeed[g_wiperSpeed.load()] : "off");
        notify(NL_INFO, msg);
    }
    g_wiperPresses = g_wiperSpeedPresses = 0;
}
// [buttons] HighBeam: the car's controls are entity properties, like "Steering" (2026-12-15). +0x4EC2D10 (entity id at
// vehicle +0x9c) -> the property store; +0x4EC2DA0 reads one (store, out {u32 state, int 1}, key = joaat(name) << 32);
// +0x5299A50 writes one (store, key, -> {state, 1}, 1, 0), as the game sets "Steering". HeadlightsState
// (0xD590D033): 20 Off, 21 Low, 22 Full, 23 Auto; writing it switches the lights (tested 2026-12-15).
// Also known, not used: WindscreenWipersState (0x89BAA1C1: 60 Auto, 61 Off, 62 On) writes fine but does not move the
// blades (the game's rain logic +0x900FB0 sends the wipes through +0x4556BC0), DriveMode (0xD0D4167A); see re-probes.cpp.
constexpr uintptr_t RVA_PROP_STORE = 0x4ec2d10, RVA_PROP_SET = 0x5299a50;
constexpr uint32_t kHeadlightsHash = 0xD590D033u;
int g_highBeamReq = 0;  // presses waiting for carControlsTick
void carControlsTick(uintptr_t vp, bool driving) {
    if (!driving || !vp || !g_propGetOrig) { g_highBeamReq = 0; return; }
    if (g_highBeamReq <= 0) return;
    const int n = g_highBeamReq;
    g_highBeamReq = 0;
    __try {
        const uintptr_t store = reinterpret_cast<uintptr_t (*)(uint32_t)>(g_base + RVA_PROP_STORE)(rd<uint32_t>(vp + 0x9c));
        if (!store) return;
        const uint64_t key = static_cast<uint64_t>(kHeadlightsHash) << 32;
        struct { uint32_t v; int32_t i; uint64_t pad; } cur{0, 0, 0}, val{0, 1, 0};
        g_propGetOrig(store, reinterpret_cast<uintptr_t>(&cur), key);
        if (cur.v < 20 || cur.v > 23) return;  // not a car with headlight states
        val.v = cur.v;
        // Each press toggles full and low beam. Never back to Auto: at night Auto picks the beams itself, so full beam
        // looked stuck on (2026-12-15). The write lands later; reading straight back still gives the old state.
        for (int k = 0; k < n; ++k) val.v = val.v == 22 ? 21 : 22;
        if (val.v != cur.v)
            reinterpret_cast<uint64_t(__fastcall*)(uintptr_t, uint64_t, void*, uint32_t, uint64_t)>(g_base + RVA_PROP_SET)(
                store, key, &val, 1, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        logf("high beam: the headlight write failed");
    }
}
// [steering] WheelFollowsRim: the in-car steering wheel turned by the rim. The game's skeleton update (+0x4DA5740)
// takes (holder, pose, dofs, ...): holder the car's skeleton holder (+0x14 part count, +0x18 the parts' skeleton data:
// +0x28 bones, 0x50 each with the rest rotation at +0, +0x6C bone count); pose the frame's animated values; dofs per
// bone 12 bytes, the u16 slots (0x7FFF mask, 4-byte units into pose) of its translation (+0), rotation (+2) and scale
// (+4). For the car being driven, the "steeringwheel" bone's rotation slot is set to its rest rotation turned about
// its own y (the column) by the rim's angle, before the game builds the pose. The holder comes from the vehicle
// object's vtable +0xA8 and the bone from +0x746E0 (holder, name hash, int* out), as the game's
// GET_ENTITY_BONE_INDEX_BY_NAME does (handler +0x3C09B00 -> +0x3C30BA0). Found 2026-12-15.
constexpr uintptr_t RVA_SKEL_UPDATE = 0x4da5740, RVA_BONE_BY_HASH = 0x746e0;
constexpr uint8_t kSkelPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
constexpr uint32_t kSteeringWheelHash = 0x4EFA9C74u;  // joaat("steeringwheel")
using SkelFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
SkelFn g_skelOrig = nullptr;
std::atomic<uintptr_t> g_wheelHolder{0};
std::atomic<int> g_wheelBone{-1};
bool wheelRest(uintptr_t holder, int bone, float out[4]) {  // the bone's rest rotation from the skeleton data
    int first = 0;
    const int parts = *reinterpret_cast<const int32_t*>(holder + 0x14);
    for (int pi = 0; pi < parts && pi < 16; ++pi) {
        const uintptr_t sd = *reinterpret_cast<const uintptr_t*>(holder + 0x18 + pi * 8);
        const int n = sd ? *reinterpret_cast<const uint16_t*>(sd + 0x6C) : 0;
        if (bone < first + n) {
            const uintptr_t bones = *reinterpret_cast<const uintptr_t*>(sd + 0x28);
            if (!bones) return false;
            std::memcpy(out, reinterpret_cast<const void*>(bones + (bone - first) * 0x50), 4 * sizeof(float));
            return true;
        }
        first += n;
    }
    return false;
}
bool wheelSlotShared(uintptr_t holder, uintptr_t dofs, int bone, uint32_t slot) {  // another bone reads the same slot
    int nb = 0;
    const int parts = *reinterpret_cast<const int32_t*>(holder + 0x14);
    for (int pi = 0; pi < parts && pi < 16; ++pi) {
        const uintptr_t sd = *reinterpret_cast<const uintptr_t*>(holder + 0x18 + pi * 8);
        nb += sd ? *reinterpret_cast<const uint16_t*>(sd + 0x6C) : 0;
    }
    for (int i = 0; i < nb && i < 4096; ++i)
        for (int k = 0; k < 3; ++k)
            if (!(i == bone && k == 1) && static_cast<uint32_t>(*reinterpret_cast<const uint16_t*>(dofs + i * 12 + k * 2) & 0x7FFF) == slot)
                return true;
    return false;
}
void __fastcall skelHook(uintptr_t holder, uintptr_t pose, uintptr_t dofs, uintptr_t a4) {
    const int bone = g_wheelBone.load(std::memory_order_relaxed);
    if (holder && holder == g_wheelHolder.load(std::memory_order_relaxed) && bone >= 0 && pose > 0x10000 &&
        dofs > 0x10000) {
        static uintptr_t seenFor = 0;
        static bool usable = false;
        static float rest[4] = {0, 0, 0, 1};
        const uint32_t slot = *reinterpret_cast<const uint16_t*>(dofs + bone * 12 + 2) & 0x7FFF;
        const uintptr_t key = holder ^ (dofs << 1) ^ static_cast<uintptr_t>(bone);
        if (seenFor != key) {  // once per car: its rest rotation, and whether the slot is the wheel's alone
            seenFor = key;
            const bool shared = wheelSlotShared(holder, dofs, bone, slot);
            usable = !shared && wheelRest(holder, bone, rest);
            if (!usable)
                logf("in-car wheel: this car's steering wheel cannot be turned (%s); left to the game",
                     shared ? "its pose slot is shared" : "no rest pose");
        }
        if (usable) {
            const float range = g_cfg.wheelRange >= 90.0f ? g_cfg.wheelRange
                                : g_in.wheelAngle >= 90.0f ? g_in.wheelAngle : 900.0f;
            float rim = g_in.steer;
            fastRim(&rim);  // the newest rim position when the direct channel has one
            const float h = 0.5f * rim * 0.5f * range * 0.01745329f;  // half the rim's angle, radians
            const float sn = std::sin(h), cs = std::cos(h);
            const float* b = rest;  // rest * (0, sn, 0, cs): the turn about the bone's own y, the column
            float* q = reinterpret_cast<float*>(pose + slot * 4);
            q[0] = b[0] * cs - b[2] * sn;
            q[1] = b[1] * cs + b[3] * sn;
            q[2] = b[2] * cs + b[0] * sn;
            q[3] = b[3] * cs - b[1] * sn;
        }
    }
    g_skelOrig(holder, pose, dofs, a4);
}
void installWheelBoneHook() {
    hookAt(RVA_SKEL_UPDATE, kSkelPrologue, sizeof kSkelPrologue, reinterpret_cast<void*>(&skelHook),
           reinterpret_cast<void**>(&g_skelOrig), "in-car steering wheel");
}
void wheelBoneTick(uintptr_t vp, bool driving) {  // each tick: the driven car's skeleton holder and steering wheel bone
    static uintptr_t lastVp = 0;
    static int boneIdx = -1;
    g_handsVp = driving ? vp : 0;  // [steering] HandsFullTurn
    if (!driving || !vp || !g_cfg.wheelFollowsRim || !g_skelOrig || !g_rimSteers) {  // the pad steers: the game's turn
        g_wheelHolder = 0, lastVp = 0;
        return;
    }
    __try {
        const uintptr_t vt = rd<uintptr_t>(vp);
        const uintptr_t getSk = vt > 0x10000 ? rd<uintptr_t>(vt + 0xA8) : 0;
        const uintptr_t sk = getSk > g_base && getSk < g_base + 0x8000000
                                 ? reinterpret_cast<uintptr_t (*)(uintptr_t)>(getSk)(vp) : 0;
        if (vp != lastVp) {
            lastVp = vp, boneIdx = -1;
            int out = -1;
            if (sk && reinterpret_cast<bool (*)(uintptr_t, uint32_t, int*)>(g_base + RVA_BONE_BY_HASH)(
                          sk, kSteeringWheelHash, &out))
                boneIdx = out;
        }
        g_wheelBone = boneIdx, g_wheelHolder = boneIdx >= 0 ? sk : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_wheelHolder = 0;
    }
}

// MozaVI holds the game's view mode itself, as VODKA's first_person option does (larp-hle firstperson.rs): while first
// person is wanted the mode is kept at 2 every tick, and the title's own mode is put back afterwards. No F7 and no
// window focus needed. VODKA's own first_person option should stay off, or VODKA holds 2 too and third person cannot
// come back. (VODKA's frame-warp and first-person FOV options follow only its own option, not this.)
void autoFirstPerson(bool driving, int domain) {
    static bool wasIn = false;
    uint32_t& saved = g_fpSaved;
    const bool inCar = driving && domain != DOM_AIR && domain != DOM_RAIL;  // planes, helicopters and trains: the game's
    if (inCar != wasIn) wasIn = inCar;
    if (!inCar) g_lookingBack = g_reversing = false;
    const int cm = g_cfg.cameraMode;  // [camera] CameraMode
    const bool want = cm == 1 || (inCar && (cm == 3 || (cm == 2 && !g_reversing)));  // 2: reversing in third person
    if (want) {
        const int mode = viewModeNow();
        if (mode < 0 || mode == 2) return;
        if (!g_fpOn) saved = static_cast<uint32_t>(mode);
        if (setViewMode(2) && !g_fpOn) g_fpOn = true, logf("camera: first person on (view mode was %d)", mode);
    } else if (g_fpOn) {
        g_fpOn = false;
        setViewMode(saved);
        logf("camera: first person off (view mode %u back)", saved);
    }
}

int g_highBeamPresses = 0;  // [buttons] HighBeam: this tick's presses
void carButtons(const CarPresses& p) {
    static HeldSeen hHorn, hBack, hLeft, hRight;
    if (!g_in.has || nowMs() - g_in.at >= 400) return;  // the app went quiet: its last buttons may be stale
    const Config& c = g_cfg;
    bool phoneOut = false;
    const uint64_t phoneMask = phoneButtons(phoneOut);
    // While the phone is out its buttons are the phone's: a held A is not the horn too. The held state is reset so the
    // button counts again only once let go (heldButton's wait), after the phone is put away.
    auto phoneOwns = [&](int d, HeldSeen& h) {
        if (phoneOut && d > 0 && d <= 64 && (phoneMask >> (d - 1) & 1)) return h.bound = -1, true;
        return false;
    };
    const bool horn = !phoneOwns(c.btnHorn, hHorn) && heldButton(c.btnHorn, hHorn);
    const bool back = !phoneOwns(c.btnLookBack, hBack) && heldButton(c.btnLookBack, hBack);
    const bool left = heldButton(c.btnLookLeft, hLeft), right = heldButton(c.btnLookRight, hRight);
    for (int pad : {0, 2}) {
        if (horn) injectAxis(pad, IN_HORN, 1.0f);
        if (back || (left && right)) injectAxis(pad, IN_LOOK_BEHIND, 1.0f);
    }
    if (left != right)
        for (int pad : {0, 1, 2}) injectAxis(pad, IN_LOOK_LR, left ? -1.0f : 1.0f);
    if (p.lights > 0) injectAxis(0, IN_HEADLIGHT, 1.0f);
    if (g_highBeamPresses > 0) g_highBeamReq += g_highBeamPresses;  // [buttons] HighBeam (carControlsTick)
    // [camera] CameraMode: the Camera button steps through MozaVI's four camera modes and saves the one chosen.
    // The Camera button may share a menu button (2026-12-17: Camera = Menu select): not while MozaVI's menu is open.
    const int camera = g_menuOpen.load() ? 0 : p.camera;
    if (camera > 0) {
        static const char* const kNames[] = {"third person (game)", "first person everywhere",
                                             "first person driving, third reversing", "first person driving"};
        const int m = g_cfg.cameraMode = (g_cfg.cameraMode + 1) % 4;
        char v[4], msg[96];
        std::snprintf(v, sizeof v, "%d", m);
        writeSetting("camera", "CameraMode", v);
        std::snprintf(msg, sizeof msg, "MozaVI camera: %s", kNames[m]);
        showNotification(msg);
        logf("camera: mode %d (%s)", m, kNames[m]);
    }
    if (p.radioNext > 0) injectAxis(0, IN_NEXT_RADIO, 1.0f);
    if (p.radioPrev > 0) injectAxis(0, IN_PREV_RADIO, 1.0f);
}

// [keys] Button{N} (ikt CheckCustomButtons / updateKeyInputEvents): the key goes down when the wheel button does and
// up when it is let go, by scan code as ikt sends it (SendInput). A press shorter than a script tick is a tap. MozaVI
// only types while the game's window is in front and the app is live (ikt types into whatever is in front); any key
// still down is let go when that ends or the button's key changes.
bool g_keyDown[64] = {};
UINT g_keySent[64] = {};
void sendKey(UINT vk, bool up) {
    const UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = static_cast<WORD>(sc & 0xff);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | ((sc & 0xff00) == 0xe000 ? KEYEVENTF_EXTENDEDKEY : 0) | (up ? KEYEVENTF_KEYUP : 0);
    if (sc) SendInput(1, &in, sizeof in);
}
void releaseWheelKeys() {
    for (int i = 0; i < 64; ++i)
        if (g_keyDown[i]) sendKey(g_keySent[i], true), g_keyDown[i] = false;
}
void wheelKeys() {
    static uint32_t seen[64];
    static bool init = false;
    if (!init) std::memcpy(seen, g_in.press, sizeof seen), init = true;  // presses before load are not replayed
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    const bool live = g_in.hasBtns && nowMs() - g_in.at < 400 && pid == GetCurrentProcessId();
    for (int i = 0; i < 64; ++i) {
        const UINT vk = g_btnKey[i];
        const bool held = live && ((g_in.btns >> i) & 1);
        const uint32_t presses = g_in.press[i] - seen[i];
        seen[i] = g_in.press[i];
        if (g_keyDown[i] && (!held || g_keySent[i] != vk)) sendKey(g_keySent[i], true), g_keyDown[i] = false;
        if (!vk || !live) continue;
        if (held && !g_keyDown[i]) sendKey(vk, false), g_keyDown[i] = true, g_keySent[i] = vk;
        else if (!held && presses > 0) sendKey(vk, false), sendKey(vk, true);
    }
}

// ---- [keys] Enable and [input] AutoDetect: the keyboard and the last-used input (port plan batch 2 items 14, 15) ----
// The keyboard, once per script tick, by GetAsyncKeyState, and only while the game's window is in front and MozaVI's
// menu is shut (its keys drive the menu then). A press is a key down now that was up last tick (ikt IsKeyJustPressed,
// at its ~60 Hz; here ~19 Hz, so a tap under ~52 ms can be missed).
// A key that wheelKeys holds down for a wheel button reads as down here too (SendInput), so it is not the driver's
// keyboard: a button typed as W would switch AutoDetect to the keyboard, or one typed as X fire [keys] Engine (review).
// Compared by scan code, as sent, so VK_SHIFT and VK_LSHIFT count as the same key.
bool heldByWheelKeys(UINT vk) {
    const UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    for (int i = 0; i < 64; ++i)
        if (g_keyDown[i] && (g_keySent[i] == vk || (sc && MapVirtualKeyW(g_keySent[i], MAPVK_VK_TO_VSC_EX) == sc)))
            return true;
    return false;
}
void pollKeyboard() {
    static bool prev[KB_COUNT];
    const bool want = g_cfg.keysEnable || g_cfg.autoDetect;
    DWORD pid = 0;
    if (want) GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    const bool live = want && pid == GetCurrentProcessId() && !g_menuOpen.load();
    for (int i = 0; i < KB_COUNT; ++i) {
        const UINT vk = g_kbKey[i];
        const bool down = live && vk && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0 && !heldByWheelKeys(vk);
        g_kb.press[i] = down && !prev[i] ? 1 : 0;
        g_kb.held[i] = down;
        prev[i] = down;
    }
}

// The controller (XInput, read only), read at most once per script tick: AutoDetect's triggers and the [controller]
// layer share the read (batch 3 item 4).
struct PadRead {
    bool got = false;
    XINPUT_GAMEPAD g{};
    uint32_t frame = ~0u;
} g_padRead;
const PadRead& padRead() {
    if (g_padRead.frame == g_s.frame) return g_padRead;
    static DWORD slot = 0;
    static uint64_t nextScan = 0;
    XINPUT_STATE xs{};
    bool got = slot < XUSER_MAX_COUNT && xinGet(slot, &xs) == ERROR_SUCCESS;
    if (!got && nowMs() >= nextScan) {  // a missing controller is slow to ask for: the other slots now and then
        nextScan = nowMs() + 2000;
        slot = XUSER_MAX_COUNT;
        for (DWORD i = 0; i < XUSER_MAX_COUNT && !got; ++i)
            if (xinGet(i, &xs) == ERROR_SUCCESS) slot = i, got = true;
    }
    g_padRead.got = got;
    g_padRead.g = got ? xs.Gamepad : XINPUT_GAMEPAD{};
    g_padRead.frame = g_s.frame;
    return g_padRead;
}

// A controller's triggers (XInput, read only), for [input] AutoDetect: ikt's controller throttle and brake (RT, LT).
void padTriggers(float& rt, float& lt) {
    const PadRead& r = padRead();
    rt = r.got ? r.g.bRightTrigger / 255.0f : 0.0f;
    lt = r.got ? r.g.bLeftTrigger / 255.0f : 0.0f;
}

// [input] AutoDetect (ikt updateLastInputDevice / GetLastInputDevice), every script tick before anything reads the
// pedals. In the driver's seat (last tick's; ikt: in a vehicle, so W on foot does not count) the device last used for
// throttle or brake becomes the input, tested in ikt's order: the keyboard's Throttle / Brake keys held, a controller
// trigger past half, the wheel's throttle, brake or third pedal past half. A change is told as ikt's "Input:" notice.
// With the keyboard or a controller, the pedal values MozaVI works from (g_in) are that device's: the keys as 0 or 1,
// the triggers as they are; the third pedal reads 0. The app's own values are kept and put back with the wheel.
// [input] WheelWakeSteer / WheelWakeButtons (MozaVI port, local change; not ikt): while the keyboard or a controller
// drives, true when the wheel is plainly being used again: the rim turned WheelWakeSteer degrees from where it rests, or
// a new wheel button / paddle press. The rest point follows the rim for 1.5 s after the switch (the base may spring back
// once its force feedback is let go) and then creeps after slow drift (~2.5 s time constant), so only a deliberate turn
// counts. Called only while the app is live and another input drives.
// - The baselines are taken again whenever a tick passes without a call (on foot, the app quiet or restarted, another
//   input change), so a rim bumped or a button pressed meanwhile never counts.
// - Buttons use the per-packet press counters, so a tap shorter than a tick still counts. The menu's own buttons never
//   wake: nothing while the menu is open (navigating, learning), and never the "Open menu" button.
// - The rim only wakes while the wheel was let go (its force feedback off); with [controller] WheelFfbOff=0 the FFB can
//   swing a hands-off rim (a crash), so then only the pedals and buttons wake.
bool g_wakeArmed = false;  // cleared by updateInput on every input change, so each takeover starts a fresh rest point
bool wheelWake() {
    static uint64_t graceUntil = 0;
    static float rest = 0.0f;
    static uint32_t pressPrev[kWheelButtons] = {};
    static uint32_t upPrev = 0, dnPrev = 0, modePrev = 0;
    static uint32_t lastFrame = ~0u;
    const uint64_t now = nowMs();
    if (lastFrame + 1 != g_s.frame) g_wakeArmed = false;  // a tick (or more) without a call: start again
    lastFrame = g_s.frame;
    auto baseline = [&] {
        std::memcpy(pressPrev, g_in.press, sizeof pressPrev);
        upPrev = g_in.gearUp, dnPrev = g_in.gearDown, modePrev = g_in.gearMode;
    };
    if (!g_wakeArmed) {
        g_wakeArmed = true;
        graceUntil = now + 1500;
        rest = g_in.steer;
        baseline();
        return false;
    }
    bool wake = false;
    if (g_cfg.wakeButtons && !g_menuOpen.load()) {
        for (int i = 0; i < kWheelButtons && !wake; ++i)
            if (g_in.press[i] != pressPrev[i] && i + 1 != g_cfg.btnMenu) wake = true;
        if (g_in.hasGear && (g_in.gearUp != upPrev || g_in.gearDown != dnPrev || g_in.gearMode != modePrev)) wake = true;
    }
    baseline();
    const bool wheelLetGo = !g_cfg.ctrlEnable || g_cfg.ctrlWheelFfbOff;  // the same rule as "otherInput"
    if (g_cfg.wakeSteerDeg > 0.0f && wheelLetGo) {
        const float range = g_cfg.wheelRange >= 90.0f ? g_cfg.wheelRange : g_in.wheelAngle >= 90.0f ? g_in.wheelAngle : 900.0f;
        const float offDeg = std::fabs(g_in.steer - rest) * range / 2.0f;
        if (now < graceUntil) rest = g_in.steer;
        else if (offDeg >= g_cfg.wakeSteerDeg) wake = true;
        else rest += (g_in.steer - rest) * 0.02f;
    }
    return wake;
}

// Steering glitch log (2026-12-16, diagnostic): once a tick while the player drives, at most twice a second.
void steerDiagTick(int stickLX) {
    static uint64_t lastLog = 0, lastTick = 0;
    static bool prevRim = true;
    static uint32_t rimFlips = 0, maxTickGap = 0;
    const uint64_t now = nowMs();
    if (lastTick) maxTickGap = std::max(maxTickGap, static_cast<uint32_t>(std::min<uint64_t>(now - lastTick, 60000)));
    lastTick = now;
    if (g_rimSteers != prevRim) ++rimFlips, prevRim = g_rimSteers;
    if (!g_playerDriving.load(std::memory_order_relaxed)) {
        g_sd.lapsed = 0, g_sd.jumps = 0, g_sd.jump = 0, g_sdInJump = 0, g_sdInGap = 0, rimFlips = 0, maxTickGap = 0;
        return;
    }
    static bool fastLogged = false;
    if (!fastLogged && g_fs.packets.load(std::memory_order_relaxed) > 0) {
        fastLogged = true;
        logf("steering: direct channel live (UDP %u)%s", kSteerPort,
             g_cfg.steerMode == 1 ? "; the road wheels follow the rim at physics rate" : "; bridge mode keeps the tick's angle");
    }
    static bool pedalsLogged = false;
    if (!pedalsLogged && g_brakeHooked && g_fp.have.load() && (g_fp.thrSteps.load() > 0 || g_fp.brkSteps.load() > 0)) {
        pedalsLogged = true;
        logf("pedals: fast path live (the brake pass follows the newest throttle and brake at physics rate)");
    }
    {  // Wet grip check (2026-12-16): the front tyres' grip over the last 30 s, to see whether rain lowers it.
        static float gMin = 9, gMax = 0, gSum = 0, mMin = 9, mMax = 0, pSum = 0;
        static int gN = 0;
        static uint64_t gripLogAt = 0;
        for (int i = 0; i < 6; ++i) {
            const uintptr_t wp = g_playerWheels[i].load(std::memory_order_relaxed);
            if (!wp) break;
            if (!(rd<uint64_t>(wp + W_FLAGS) & 0x8) || !rd<uint32_t>(wp + W_CONTACT)) continue;
            const GameTyre g = readGameTyre(wp);
            if (!g.ok) continue;
            const float mult = rd<float>(wp + W_GRIP_MULT);
            gMin = std::min(gMin, g.grip), gMax = std::max(gMax, g.grip), gSum += g.grip, pSum += g.peak, ++gN;
            mMin = std::min(mMin, mult), mMax = std::max(mMax, mult);
        }
        if (!gripLogAt) gripLogAt = now;
        if (now - gripLogAt >= 30000) {
            gripLogAt = now;
            if (gN)
                logf("tyres: front grip over 30 s mean %.3f (min %.3f, max %.3f), grip multiplier +0xbe0 %.3f..%.3f, "
                     "peak slip angle mean %.2f deg (%d samples)",
                     gSum / gN, gMin, gMax, mMin, mMax, pSum / gN * 57.29578f, gN);
            gMin = 9, gMax = 0, gSum = 0, mMin = 9, mMax = 0, pSum = 0, gN = 0;
        }
    }
    {
        static uint64_t pedalLogAt = 0;
        if (now - pedalLogAt >= 30000 && g_fp.have.load()) {
            pedalLogAt = now;
            logf("pedals: fast path, physics steps in the last 30 s: throttle %u, brake %u, brake from nothing %u; "
                 "ESC let go of a locking wheel %u",
                 g_fp.thrSteps.exchange(0), g_fp.brkSteps.exchange(0), g_fp.onsets.exchange(0), g_espLetGo.exchange(0));
        }
    }
    if (now - lastLog < 500) return;
    const float inJump = g_sdInJump.load(), hookJump = g_sd.jump.load();
    const uint32_t lapsed = g_sd.lapsed.load(), inGap = g_sdInGap.load();
    // Quick steering moves the wheels 10-20 deg between packets: only bigger jumps, long gaps, lapses and hand-overs.
    const bool bad = hookJump > 0.35f || rimFlips || maxTickGap > 250 || inGap > 250 || (lapsed && !g_otherInput);
    if (bad) {
        lastLog = now;
        logf("steer diag: app steer step %.2f (%.2f -> %.2f), app gap %u ms, tick gap %u ms; wheels: %u calls on the "
             "game's angle, %u jumps, biggest %.1f deg (%.1f -> %.1f%s); in-car wheel %s, %u switch(es), stick %d",
             inJump, g_sdInFrom.load(), g_sdInTo.load(), inGap, maxTickGap, lapsed, g_sd.jumps.load(),
             hookJump * 57.29578f, g_sd.from.load() * 57.29578f, g_sd.to.load() * 57.29578f,
             g_sd.jumpGame.load() ? ", the game's own" : "", g_rimSteers ? "on the rim" : "on the game",
             rimFlips, stickLX);
    }
    g_sd.lapsed = 0, g_sd.jumps = 0, g_sd.jump = 0, g_sdInJump = 0, g_sdInGap = 0, rimFlips = 0, maxTickGap = 0;
}

void lockDiagTick() {  // the lock log, at most twice a second
    static uint64_t lastLog = 0;
    const int k = g_ld.corner.load();
    if (k < 0 || nowMs() - lastLog < 500) return;
    lastLog = nowMs();
    static const char* const kCorner[] = {"front left", "front right", "rear left", "rear right"};
    logf("lock diag: %s wheel locked under throttle %.2f (%u steps): road %.1f m/s, tyre %.1f m/s; brake game %.0f, "
         "after MozaVI's commands %.0f (held %X), after assists %.0f (ESC %u ABS %u TCS %u steps); drive %.0f; "
         "handbrake %u, burnout flags %u; engine-brake cmd %.2f lock %.2f full brake %d",
         k >= 0 && k < 4 ? kCorner[k] : "a", g_ld.thr.load(), g_ld.n.load(), g_ld.vLong.load(), g_ld.tyre.load(),
         g_ld.brGame.load(), g_ld.brCmd.load(), g_ld.held.load(), g_ld.brOut.load(), g_ld.esp.load(), g_ld.abs.load(),
         g_ld.tcs.load(), g_ld.drive.load(), g_ld.hb.load(), g_ld.awd.load(), g_cmdEngBrake.load(), g_cmdLock.load(),
         g_cmdFullBrake.load() ? 1 : 0);
    g_ld.n = 0, g_ld.corner = -1;
}

void updateInput() {
    static uint64_t appAt = 0;
    static float appThr = 0, appBrk = 0, appClu = 0;
    static bool overridden = false;
    if (g_in.at != appAt) appAt = g_in.at, appThr = g_in.throttle, appBrk = g_in.brake, appClu = g_in.clutch;
    float rt = 0, lt = 0;
    if (g_cfg.autoDetect || g_cfg.ctrlEnable) {  // [controller] Enable: the controller layer needs the detection too
        padTriggers(rt, lt);
        if (g_s.drivingPrev) {
            int dev = g_input;
            const bool appLive = g_in.has && nowMs() - g_in.at < 400;
            // MozaVI's own (not ikt): the rim turned or a wheel button pressed; read every tick so its baselines stay fresh.
            const bool wake = appLive && g_input != DEV_WHEEL && wheelWake();
            // Wheel priority (MozaVI's own; ikt switches at once), so a controller picked up to aim and shoot from the
            // car leaves the driving to the wheel:
            // - [input] PadNeedsStick (default on): while the wheel drives (app live), the controller's triggers take over
            //   only together with its left stick steering (driving with it), never alone.
            // - [input] WheelPriorityMs: the keyboard's Throttle / Brake keys (and, with PadNeedsStick off, the triggers
            //   alone) do not take over while the wheel was used in the last WheelPriorityMs: a pedal past 5%, a paddle,
            //   any wheel button, or cruise on. The rim does not count (its force feedback moves it).
            // - Back the other way, a wheel pedal past half or a wake beats a held trigger unless the stick steers.
            const uint64_t now = nowMs();
            static uint64_t wheelUsedAt = 0;
            static uint32_t pressSumPrev = 0, upPrev = 0, dnPrev = 0, modePrev = 0, lastFrame = ~0u;
            static bool liveWas = false;
            uint32_t pressSum = 0;
            for (int i = 0; i < kWheelButtons; ++i) pressSum += g_in.press[i];
            // Baselines only: the first tick, after a gap (on foot, detection off), or the app just back (a restart
            // steps its counters back) - nothing pressed meanwhile counts as use.
            const bool fresh = lastFrame + 1 != g_s.frame || !liveWas;
            lastFrame = g_s.frame, liveWas = appLive;
            auto stepped = [](uint32_t n, uint32_t prev) { return static_cast<int32_t>(n - prev) > 0; };
            if (appLive && !fresh &&
                (appThr > 0.05f || appBrk > 0.05f || appClu > 0.05f || g_s.cruiseOn || pressSum != pressSumPrev ||
                 stepped(g_in.gearUp, upPrev) || stepped(g_in.gearDown, dnPrev) || stepped(g_in.gearMode, modePrev)))
                wheelUsedAt = now;
            pressSumPrev = pressSum, upPrev = g_in.gearUp, dnPrev = g_in.gearDown, modePrev = g_in.gearMode;
            const bool wheelDrives = g_input == DEV_WHEEL && appLive;
            const bool wheelPriority = g_cfg.wheelPriorityMs > 0.0f && wheelDrives &&
                                       now - wheelUsedAt < static_cast<uint64_t>(g_cfg.wheelPriorityMs);
            const PadRead& pr = padRead();
            // [input] PadHoldMs: from the wheel, the stick and the triggers count only once held that long.
            static uint64_t stickSince = 0, trigSince = 0;
            const bool stickRaw = pr.got && std::abs(static_cast<int>(pr.g.sThumbLX)) > 12000;  // ~37% of the stick
            const bool trigNow = rt > 0.5f || lt > 0.5f;
            stickSince = stickRaw ? (stickSince ? stickSince : now) : 0;
            trigSince = trigNow ? (trigSince ? trigSince : now) : 0;
            const uint64_t hold = static_cast<uint64_t>(g_cfg.padHoldMs);
            const bool padSteering = stickRaw && (g_input == DEV_PAD || now - stickSince >= hold);
            const bool trigRaw = trigNow && (g_input == DEV_PAD || now - trigSince >= hold);
            const bool keysRaw = g_kb.held[KB_THROTTLE] || g_kb.held[KB_BRAKE];
            // Keys or triggers still held from before the wheel took over do not count until let go (so a held W does
            // not take the car straight back after a rim turn, also with WheelPriorityMs 0).
            static bool latchKeys = false, latchTrig = false;
            if (!keysRaw) latchKeys = false;
            if (!trigRaw) latchTrig = false;
            const bool keys = keysRaw && !latchKeys, trig = trigRaw && !latchTrig;
            const bool padBlocked = !padSteering && ((g_cfg.padNeedsStick && wheelDrives) || wheelPriority);
            const bool wheelClaim = (appLive && (appThr > 0.5f || appBrk > 0.5f || appClu > 0.5f)) || wake;
            if (keys && !wheelPriority && !wheelClaim) dev = DEV_KEYBOARD;
            else if (trig && !padBlocked && !(wheelClaim && !padSteering)) dev = DEV_PAD;
            else if (appLive && (appThr > 0.5f || appBrk > 0.5f || appClu > 0.5f)) dev = DEV_WHEEL;
            else if (wake) dev = DEV_WHEEL;
            if (dev == DEV_WHEEL && g_input == DEV_WHEEL && (keys || (trig && padBlocked))) {
                static uint64_t loggedAt = 0;
                if (now - loggedAt > 5000) {
                    loggedAt = now;
                    logf("input: the wheel keeps driving (%s; wheel used %llu ms ago)",
                         keys ? "W / S keys" : "controller trigger without its stick",
                         static_cast<unsigned long long>(now - wheelUsedAt));
                }
            }
            if (dev == DEV_WHEEL && g_input != DEV_WHEEL) {  // taken back: it counts as use, and held inputs wait
                wheelUsedAt = now;
                latchKeys = keysRaw, latchTrig = trigRaw;
            }
            if (dev != g_input) {
                static const char* const kName[] = {"Steering wheel", "Keyboard", "Controller"};
                char msg[48];
                std::snprintf(msg, sizeof msg, "MozaVI: Input: %s", kName[dev]);
                notify(NL_INFO, msg);
                logf("input: %s (AutoDetect)", kName[dev]);
                // [engine] DisableAutostart (2026-12-17): the controller drove with the game's own start (the engine
                // turned on under it); back on the wheel it counts as on, not as still off from getting in (the
                // pedals did nothing until the engine button).
                if (dev == DEV_WHEEL && g_s.keyOff && !g_s.stalled) {
                    const uintptr_t eng = g_engine.load(std::memory_order_relaxed);
                    if (eng && rd<float>(eng + E_SPEED) >= 5.0f) {
                        g_s.keyOff = g_s.entryKeyOff = false;
                        logf("engine: running after the controller drove; the wheel's pedals drive again");
                    }
                }
                g_input = dev;
                g_wakeArmed = false;
            }
        }
    } else {
        g_input = DEV_WHEEL;
    }
    g_otherInput = g_input != DEV_WHEEL;
    {
        const PadRead& padNow = padRead();
        static uint64_t rimStickSince = 0;  // [input] PadHoldMs: a bumped stick leaves the in-car wheel on the rim
        const bool rimStick = padNow.got && std::abs(static_cast<int>(padNow.g.sThumbLX)) > 8000;
        rimStickSince = rimStick ? (rimStickSince ? rimStickSince : nowMs()) : 0;
        g_rimSteers = !g_otherInput && !(rimStick && nowMs() - rimStickSince >= static_cast<uint64_t>(g_cfg.padHoldMs));
        steerDiagTick(padNow.got ? padNow.g.sThumbLX : 0);
        lockDiagTick();
    }
    g_stockInput = g_otherInput && g_cfg.otherInputStock &&
                   ((g_input == DEV_PAD && !g_cfg.ctrlEnable) || (g_input == DEV_KEYBOARD && !g_cfg.keysEnable));
    if (g_stockInput) g_fromStock = true;
    if (!g_otherInput) {
        if (overridden) g_in.throttle = appThr, g_in.brake = appBrk, g_in.clutch = appClu, overridden = false;
        return;
    }
    overridden = true;
    if (g_input == DEV_KEYBOARD) {
        g_in.throttle = g_kb.held[KB_THROTTLE] ? 1.0f : 0.0f;
        g_in.brake = g_kb.held[KB_BRAKE] ? 1.0f : 0.0f;
    } else {
        g_in.throttle = rt, g_in.brake = lt;
    }
    g_in.clutch = 0.0f;
}

// ---- [controller] Enable: ikt's controller layer (port plan batch 3 item 4; plan 5.18, 5.24, 5.25, 6.5, 6.6) -------
// ikt reads the controller with XInput every frame (XInputController): buttons, the triggers and the sticks, a stick
// direction or trigger bound as a button pressed past TriggerValue. Here the same, once per script tick (~19 Hz), so a
// tap shorter than a tick (~52 ms) can be missed, as with the keyboard.
constexpr WORD kPadMask[PADC_COUNT] = {
    0, XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y, XINPUT_GAMEPAD_DPAD_UP,
    XINPUT_GAMEPAD_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT, XINPUT_GAMEPAD_START,
    XINPUT_GAMEPAD_BACK, XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB, XINPUT_GAMEPAD_LEFT_SHOULDER,
    XINPUT_GAMEPAD_RIGHT_SHOULDER};  // the triggers and stick directions are analog (padAnalog)
// One stick direction, 0..1 past its deadzone (ikt filterDeadzone): XInput's own deadzones, or [controller]
// CustomDeadzone's.
float padStick(SHORT raw, bool negative, bool rightStick) {
    int v = negative ? -static_cast<int>(raw) : static_cast<int>(raw);
    const float custom = rightStick ? g_cfg.ctrlDzRight : g_cfg.ctrlDzLeft;
    const int dz = std::clamp(g_cfg.ctrlCustomDz ? static_cast<int>(custom)
                              : rightStick       ? XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE
                                                 : XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE,
                              0, 32766);
    if (v <= dz) return 0.0f;
    v = std::min(v, 32767);
    return static_cast<float>(v - dz) / static_cast<float>(32767 - dz);
}
// A control's value 0..1 (ikt GetAnalogValue): the triggers and stick directions as they are, a button 0 or 1.
float padAnalog(const XINPUT_GAMEPAD& g, int c) {
    switch (c) {
    case PADC_LT: return g.bLeftTrigger / 255.0f;
    case PADC_RT: return g.bRightTrigger / 255.0f;
    case PADC_LS_LEFT: return padStick(g.sThumbLX, true, false);
    case PADC_LS_RIGHT: return padStick(g.sThumbLX, false, false);
    case PADC_LS_UP: return padStick(g.sThumbLY, false, false);
    case PADC_LS_DOWN: return padStick(g.sThumbLY, true, false);
    case PADC_RS_LEFT: return padStick(g.sThumbRX, true, true);
    case PADC_RS_RIGHT: return padStick(g.sThumbRX, false, true);
    case PADC_RS_UP: return padStick(g.sThumbRY, false, true);
    case PADC_RS_DOWN: return padStick(g.sThumbRY, true, true);
    default: return c > PADC_NONE && c < PADC_LT && (g.wButtons & kPadMask[c]) ? 1.0f : 0.0f;
    }
}
// Pressed (ikt IsButtonPressed): a button down, or an analog control past TriggerValue.
bool padDown(const XINPUT_GAMEPAD& g, int c) {
    if (c <= PADC_NONE || c >= PADC_COUNT) return false;
    if (c >= PADC_LT) return padAnalog(g, c) > g_cfg.ctrlTriggerValue;
    return (g.wButtons & kPadMask[c]) != 0;
}

// Every script tick, after updateInput (it needs the input device): the layer's actions into g_pad, and the stall
// rumble. ikt's timings: ShiftUp / ShiftDown shift on a tap (WasButtonTapped: let go more than 1 ms and at most
// MaxTapTimeMs after the press); the hold actions act when let go after HoldTimeMs or longer (WasButtonHeldForMs /
// ButtonReleasedAfter); the Clutch control is read as an analog value. ikt's shift buttons pass a long press on to
// the game control they hide (ShiftUpBlocks / ShiftDownBlocks); nothing is hidden here (G-096), so the game sees every
// press anyway. Presses are tracked always (so a button held while switching inputs is not a fresh press), and acted
// on only while the controller drives and MozaVI's menu is shut (its A / B / d-pad navigate) from the press to the
// release: a press that starts, or is still held, while the menu is open or another input drives does nothing when it
// ends (B closing the menu must not also flip the shift mode). With [controller] IgnoreShiftsUI (ikt Controller
// IgnoreShiftsUI, on by default) or [gearbox] IgnoreShiftsUI, shifts do nothing while on the phone.
void padLayerTick() {
    static bool prev[PA_COUNT] = {};
    static bool pressLive[PA_COUNT] = {};  // the layer has been live since this press started
    static uint64_t pressAt[PA_COUNT] = {};
    static uint32_t stallSeen = 0;
    static bool stallInit = false;
    g_pad = PadOut{};
    if (!g_cfg.ctrlEnable) {
        for (bool& p : prev) p = false;
        stallInit = false;
        return;
    }
    const PadRead& r = padRead();
    const uint64_t now = nowMs();
    const bool live = r.got && g_input == DEV_PAD && !g_menuOpen.load();
    int* const out[PA_COUNT] = {&g_pad.shiftUp, &g_pad.shiftDown, nullptr, &g_pad.engine, &g_pad.toggle,
                                &g_pad.toggleH, &g_pad.cycle, &g_pad.cc};
    for (int a = 0; a < PA_COUNT; ++a) {
        const bool down = r.got && padDown(r.g, g_padBind[a]);
        if (down && !prev[a]) pressAt[a] = now, pressLive[a] = live;
        else if (down && !live) pressLive[a] = false;
        if (!down && prev[a] && out[a] && live && pressLive[a]) {
            const uint64_t held = now - pressAt[a];
            const bool tapAction = a == PA_SHIFTUP || a == PA_SHIFTDOWN;
            if (tapAction ? held > 1 && held <= static_cast<uint64_t>(g_cfg.ctrlTapMs)
                          : held >= static_cast<uint64_t>(g_cfg.ctrlHoldMs))
                ++*out[a];
        }
        prev[a] = down;
    }
    if ((g_cfg.ctrlIgnoreShiftsUi || g_cfg.ignoreShiftsUi) && g_phoneOpen) g_pad.shiftUp = g_pad.shiftDown = 0;
    g_pad.clutch = live ? clampf(padAnalog(r.g, g_padBind[PA_CLUTCH]), 0.0f, 1.0f) : 0.0f;
    // ikt: a stall while the controller drives shakes it (SET_CONTROL_SHAKE(0, 100, 255)); the wheel gets the app's
    // stall jolt instead ([ffb] StallJolt).
    if (stallInit && g_s.stallSeq != stallSeen && g_cfg.ctrlStallRumble && g_input == DEV_PAD) {
        static const bool ok = nativeOk(N_SET_CONTROL_SHAKE, "controller stall rumble");
        if (ok) vh::invoke<void>(N_SET_CONTROL_SHAKE, 0, 100, 255);
    }
    stallSeen = g_s.stallSeq, stallInit = true;
}

// [controller] Steering=ikt (ikt CustomSteering::Update, calculateReduction, calculateDesiredHeading; plan 5.24,
// 5.25): MozaVI steers a road vehicle from the left stick while the controller drives. Returns the steering for the
// game's control (+ right, -1..1) and sets *wheelAngle (rad, + left) for the steering hook.
// - The stick (ikt SteerVal: left minus right, + left) is shaped by Gamma and eased towards: 1 - Time^seconds of the
//   gap is closed each tick (SteerTime while the stick is out, CenterTime when it is centred), as ikt's lerp.
// - Reduction (ikt calculateReduction): above 3 m/s forwards, 0.15 + 0.9^(speed - 7.2) (to 3 decimals, at most 1),
//   mixed in by SteeringReduction; 1 on two wheels (ikt: bikes; boats and wet amphibious cars are not steered here)
//   and, with NoReductionHandbrake, while the handbrake control is held. Eased as the stick, with CenterTime.
// - Countersteer (ikt calculateDesiredHeading): above 3 m/s either way, the direction of travel in the body (its
//   velocity's angle off straight ahead, folded into +-90 deg and signed for reverse) x CountersteerMult /
//   SteeringMult, clamped to +-CountersteerLimit degrees, is added to the stick's angle; the stick's reduction moves
//   from the reduction towards 1 as that angle grows over 0..CountersteerLimit. ikt compares the angle in radians
//   with the limit in degrees there; kept, as ikt plays.
// - The result is clamped to the car's steering lock (ikt: its max steering angle; here the handling's, else 50 deg)
//   and the wheels turn it x SteeringMult (ikt scales the wheels' steering multipliers), at most 80 deg.
// ikt also disables the game's own steering control (DISABLE_CONTROL_ACTION) and patches out its steering assist; not
// possible here: the steering hook overrides the wheels' angle instead, as for the wheel.
bool padSteerActive() {
    return g_cfg.ctrlEnable && g_cfg.ctrlSteer == 1 && g_input == DEV_PAD && g_s.domain == DOM_ROAD;
}
float padSteer(const Vehicle& veh, float* wheelAngle) {
    static float steerPrev = 0.0f, lastReduction = 1.0f;
    static uint64_t lastAt = 0;
    const uint64_t now = GetTickCount64();
    if (!lastAt || now - lastAt > 500) steerPrev = 0.0f, lastReduction = 1.0f;  // a fresh start (new drive, new car)
    const float secs = lastAt ? clampf(static_cast<float>(now - lastAt) / 1000.0f, 0.0f, 0.5f) : 0.05f;
    lastAt = now;
    const PadRead& r = padRead();
    const float steer = r.got ? padAnalog(r.g, PADC_LS_LEFT) - padAnalog(r.g, PADC_LS_RIGHT) : 0.0f;
    const float sg = std::pow(std::fabs(steer), g_cfg.csGamma);
    const float steerGamma = steer < 0.0f ? -sg : sg;
    const float ease = steer == 0.0f ? g_cfg.csCenterTime : g_cfg.csSteerTime;
    const float steerCurr = steerPrev + (steerGamma - steerPrev) * (1.0f - std::pow(ease, secs));
    steerPrev = steerCurr;

    const Vector3 lv = vh::invoke<Vector3>(N_GET_ENTITY_SPEED_VECTOR, veh, true);  // x right, y forward
    float mult = 1.0f;
    if (lv.y > 3.0f) {
        mult = 0.15f + std::pow(0.9f, std::fabs(lv.y) - 7.2f);
        if (mult != 0.0f) mult = std::floor(mult * 1000.0f) / 1000.0f;
        if (mult > 1.0f) mult = 1.0f;
    }
    float reduction = 1.0f + (mult - 1.0f) * g_cfg.csReduction;
    if (g_bike) reduction = 1.0f;
    if (g_cfg.csNoReductionHb) {
        static const bool ok = nativeOk(N_GET_CONTROL_NORMAL, "controller steering (handbrake control)");
        if ((ok && vh::invoke<float>(N_GET_CONTROL_NORMAL, 0, IN_HANDBRAKE) > 0.5f) ||
            g_handbrakeHeld.load(std::memory_order_relaxed))
            reduction = 1.0f;
    }
    reduction = lastReduction + (reduction - lastReduction) * (1.0f - std::pow(g_cfg.csCenterTime, secs));
    lastReduction = reduction;

    const float lim = g_hnd.steerLock > 0.0f ? g_hnd.steerLock : kSteerLockRad;
    float desired;
    if (std::fabs(lv.y) > 3.0f) {
        constexpr float kPi = 3.14159265f;
        float travel = std::atan2(lv.y, lv.x) - kPi / 2.0f;
        if (travel > kPi / 2.0f) travel -= kPi;
        if (travel < -kPi / 2.0f) travel += kPi;
        travel *= lv.y > 0.0f ? 1.0f : -1.0f;
        travel *= g_cfg.csMult / g_cfg.csSteerMult;
        const float limRad = g_cfg.csLimit * 0.017453293f;
        travel = clampf(travel, -limRad, limRad);
        float finalRed = mapf(std::fabs(travel), 0.0f, g_cfg.csLimit, reduction, 1.0f);
        if (!std::isfinite(finalRed)) finalRed = reduction;  // CountersteerLimit 0 (ikt)
        desired = travel + steerCurr * finalRed * lim;
    } else {
        desired = steerCurr * reduction * lim;
    }
    desired = clampf(desired, -lim, lim);
    *wheelAngle = clampf(desired * g_cfg.csSteerMult, -kSteerMaxRad, kSteerMaxRad);
    return clampf(-desired / lim, -1.0f, 1.0f);
}

// ---- [gearbox] HPattern (ikt functionHShiftTo / functionHShiftWheel / functionHShiftKeyboard, plan 1.16-1.18) -----
// The gear index for slot s (0 R, 1..10 a forward gear), or -1 when the car has no such gear (ikt: slots above the top
// gear do nothing).
int hGearOf(int s, int rev, int first, int topGear) {
    if (s == 0) return rev;
    const int g = first + s - 1;
    return g <= topGear ? g : -1;
}

// To N (ikt FakeNeutral); out of R also back to 1st, as ikt does when R is let go (and MozaVI's sequential R -> N).
void hNeutral(bool fromR, int first) {
    commitShift();
    if (fromR) g_lock.store(first);
    g_neutral.store(true);
}

// One H shift to slot s. ClutchShiftH (ikt): it goes in with the clutch pressed (the pedal, the Clutch button or key,
// or AutoClutch without a pedal, which counts as pressed) or with the engine within RPMTolerance of what the gear needs
// at this road speed. ikt compares GTA V's rpm with the road speed over the gear's top speed, both fractions of the
// limiter; here the engine's speed over its top speed against the driven wheels' speed over the gear's top speed (last
// tick's). The direction counts, as in ikt (its expected rpm is signed and GTA V's reverse ratio negative): a gear
// against the way the car moves (1st rolling back, R rolling forward; past 0.5 m/s of body speed, so the sign of a car
// at rest is not noise) needs a negative rpm, so it misses. A miss leaves the box in N and, with EngineDamage, costs
// MisshiftDamage (ikt). A shift that goes in is instant (ikt), except HPatternClutch's case: AutoClutch, no pedal,
// clutch not in, one forward gear to another, which runs MozaVI's shift clutch as a paddle shift.
void hShiftTo(uintptr_t gb, int s, int rev, int first, int topGear, float top) {
    const int to = hGearOf(s, rev, first, topGear);
    if (to < 0) return;
    const bool autoClutch = autoClutchNow();
    const bool driverIn = driverClutchRaw() > 1.0f - g_cfg.clutchThreshold;
    bool pass = !g_cfg.clutchShiftH || driverIn || autoClutch;
    if (!pass) {
        const uintptr_t eng = g_engine.load();
        const float rpmFrac = eng && top > 1.0f ? rd<float>(eng + E_SPEED) / top : 0.0f;
        const float gearTop = gearTopSpeed(gb, top, to, g_s.radiusPrev);
        const bool against = to == rev ? g_s.fwdPrev > 0.5f : g_s.fwdPrev < -0.5f;
        const float need = gearTop > 0 ? (against ? -g_s.wheelSpeedPrev : g_s.wheelSpeedPrev) / gearTop : 0.0f;
        pass = rpmFrac > need - g_cfg.rpmTolerance && rpmFrac < need + g_cfg.rpmTolerance;  // ikt Math::Near
        if (!pass) {
            commitShift();
            g_neutral.store(true);
            if (g_cfg.engineDamage && g_cfg.misshiftDamage > 0) g_s.pendingDamage += g_cfg.misshiftDamage;
            char slot[8] = "R";
            if (s > 0) std::snprintf(slot, sizeof slot, "%d", s);
            logf("gearbox: H miss-shift to %s: clutch up, engine %.2f of its top, the gear needs %.2f (N%s)", slot,
                 rpmFrac, need, g_cfg.engineDamage && g_cfg.misshiftDamage > 0 ? ", engine damage" : "");
            return;
        }
    }
    const int cur = g_shiftStart.load() ? g_next.load() : g_lock.load();
    const bool wasN = g_neutral.load();
    g_neutral.store(false);
    if (!wasN && to == cur) return;
    if (g_cfg.hPatternClutch && autoClutch && !driverIn && !wasN && to != rev && cur != rev) {
        startShift(gb, to, to > cur);
    } else {
        g_shiftStart.store(0);
        g_lock.store(to);
    }
}

// Per updateManual tick in H mode. The wheel's slots act only while the wheel is the input (ikt), the [keys] H keys
// while the keyboard is, or also with the wheel when HPatternKeyboard. Slots by what is held now, not by press order,
// so at ~19 Hz a quick 2 -> 3 (a release and a press in one tick) is a shift to 3, not N (the plan's warning about
// ikt's order). HPatternLatch: by presses instead; the gear stays after the button is let go, and the engaged gear's
// button again is N.
void hPatternTick(uintptr_t gb, int rev, int first, int topGear, float top) {
    static HeldSeen held[11];
    static BtnSeen seen[11];
    const bool wheel = g_input == DEV_WHEEL;
    int heldSlot = -1, pressed = -1;
    for (int s = 0; s <= 10; ++s) {  // every tick, so a (re)bound button's state stays current
        const int d = s == 0 ? g_cfg.btnHReverse : g_cfg.btnHGear[s - 1];
        const bool h = heldButton(d, held[s]);
        const int p = newPresses(d, seen[s]);
        if (h && (heldSlot < 0 || heldSlot == g_s.hSlot)) heldSlot = s;  // two held: the new one
        if (p > 0) pressed = s;
    }
    static uint32_t lastFrame = 0;  // not called last tick: presses piled up meanwhile are dropped (as syncPaddles)
    if (lastFrame + 1 != g_s.frame) g_s.hSync = true;
    lastFrame = g_s.frame;
    if (g_s.hSync) {  // a new car or a mode change: what is held now is where the lever is, not a shift
        g_s.hSync = false;
        g_s.hSlot = g_cfg.hPatternLatch ? -1 : heldSlot;
    } else if (wheel && !g_cfg.hPatternLatch) {
        if (heldSlot != g_s.hSlot) {
            if (heldSlot >= 0) hShiftTo(gb, heldSlot, rev, first, topGear, top);
            else hNeutral(g_s.hSlot == 0, first);  // let go: N (ikt IsHShifterJustNeutral)
            g_s.hSlot = heldSlot;
        }
    } else if (wheel && pressed >= 0) {
        const int to = hGearOf(pressed, rev, first, topGear);
        const int cur = g_shiftStart.load() ? g_next.load() : g_lock.load();
        if (to >= 0 && !g_neutral.load() && to == cur) hNeutral(pressed == 0, first);
        else hShiftTo(gb, pressed, rev, first, topGear, top);
    }
    // ikt functionHShiftKeyboard: HR, H1..H10 shift, HN toggles N.
    if (g_input == DEV_KEYBOARD || (wheel && g_cfg.hPatternKeyboard)) {
        for (int s = 0; s <= 10; ++s)
            if (kbPresses(KB_HR + s) > 0) hShiftTo(gb, s, rev, first, topGear, top);
        if (kbPresses(KB_HN) > 0) {
            commitShift();
            g_neutral.store(!g_neutral.load());
        }
    }
}

// 2026-12-18 (user): the H-shifter as a P/R/N/D selector: any forward gate is D (not only [buttons] AutoDrive).
bool anyHForwardHeld() {
    static HeldSeen h[7];
    bool any = false;
    for (int i = 0; i < 7; ++i) any = heldButton(g_cfg.btnHGear[i], h[i]) || any;
    return any;
}
// "Manual, automatic clutch" with the H-shifter: the stick picks R / N / D. Returns true while in D (paddles shift).
bool seqStickTick(int rev, int first) {
    static HeldSeen hR;
    static int prev = -2;  // -1 R, 0 N, 1 D
    static uint32_t lastFrame = 0;
    const bool fresh = lastFrame + 1 == g_s.frame;
    lastFrame = g_s.frame;
    const bool inR = heldButton(g_cfg.btnHReverse, hR), inD = anyHForwardHeld();
    const int now = inR ? -1 : inD ? 1 : 0;
    if (!fresh) prev = -2;  // entering the mode: the stick's place now sets it
    if (now != prev) {
        if (now == -1) {
            const float v = std::max(g_s.wheelSpeedPrev, g_s.fwdPrev);
            if (v < 5.0f) g_shiftStart.store(0), g_neutral.store(false), g_lock.store(rev);
            else logf("gearbox: R refused at %.1f m/s (stick)", v);
        } else if (now == 0) {
            g_shiftStart.store(0), g_lock.store(first), g_neutral.store(true);
        } else if (g_neutral.load() || g_lock.load() == rev) {
            g_shiftStart.store(0), g_neutral.store(false), g_lock.store(first);
        }
        if (prev != -2 || now != 1) logf("gearbox: stick %s", now < 0 ? "R" : now > 0 ? "D" : "N");
        prev = now;
    }
    return now == 1 && !g_neutral.load() && g_lock.load() != rev;
}

// ---- [gearbox] UseShifterForAuto: P / R / N / D buttons in ikt's automatic (ikt subAutoShiftSelect, plan 2.5) -------
// Before the paddles, which keep working. To N as ikt: back to 1st and N at once. R only below 5 m/s (ikt: the driven
// wheels' speed; here the larger of that and the body's). D from N goes to the gear NeutralToDrive picks (as the
// paddle), from R to 1st (ikt); a D press in D keeps the gear (ikt drops to 1st, at any speed). AutoSelectLatch=0 is
// ikt's: P only while held, and with no N button set, letting P, R or D go is N (for a gated selector).
// Returns true while that held P owns the tick: updateManual then drops every other shift request (ikt).
bool autoSelectTick(uintptr_t gb, int rev, int first, int topGear, float top, float speed) {
    static BtnSeen sP, sR, sN, sD;
    static HeldSeen hP, hR, hD;
    static bool wasP = false, wasR = false, wasD = false;
    const Config& c = g_cfg;
    const int pP = newPresses(c.btnAutoPark, sP), pR = newPresses(c.btnAutoReverse, sR);
    const int pN = newPresses(c.btnAutoNeutral, sN);
    int pD = newPresses(c.btnAutoDrive, sD);
    const bool inP = heldButton(c.btnAutoPark, hP), inR = heldButton(c.btnAutoReverse, hR);
    bool inD = heldButton(c.btnAutoDrive, hD);
    if (c.hPattern) {  // the H-shifter fitted: any forward gate is D
        static bool wasFwd = false;
        const bool fwd = anyHForwardHeld();
        if (fwd && !wasFwd) pD = std::max(pD, 1);
        wasFwd = fwd, inD = inD || fwd;
    }
    const bool released = (wasP && !inP) || (wasR && !inR) || (wasD && !inD);
    wasP = inP, wasR = inR, wasD = inD;
    // Not called last tick (another mode, on foot, the app quiet): the presses read now piled up meanwhile, so they are
    // dropped (as the paddles' are, syncPaddles), and only the held states are taken.
    static uint32_t lastFrame = 0;
    const bool fresh = lastFrame + 1 == g_s.frame;
    lastFrame = g_s.frame;
    if (!fresh) return false;
    const auto toN = [&] { g_shiftStart.store(0), g_lock.store(first), g_neutral.store(true); };
    if (c.autoSelectLatch ? pP > 0 : inP) {
        toN();
        if (!g_s.autoPark) logf("gearbox: P (button)");
        g_s.autoPark = true;
        if (!c.autoSelectLatch) return true;  // ikt: while P is held nothing else counts
    } else if (!c.autoSelectLatch) {
        g_s.autoPark = false;
    }
    if (pR > 0) {
        const float v = std::max(g_s.wheelSpeedPrev, speed);
        if (v < 5.0f) g_shiftStart.store(0), g_neutral.store(false), g_lock.store(rev), g_s.autoPark = false;
        else logf("gearbox: R refused at %.1f m/s (R button, ikt: under 5 m/s)", v);
    }
    if (pD > 0 && (g_neutral.load() || g_lock.load() == rev)) {
        const int to = g_lock.load() == rev && !g_neutral.load() ? first
                       : c.neutralToDrive == 1         ? first
                                                       : autoGearFor(gb, first, topGear, top);
        g_shiftStart.store(0), g_neutral.store(false), g_lock.store(to), g_s.autoPark = false;
    }
    if (c.btnAutoNeutral > 0) {
        if (pN > 0) toN(), g_s.autoPark = false;
    } else if (!c.autoSelectLatch && released) {
        toN(), g_s.autoPark = false;
    }
    return false;
}

// [input] StopPadShake (ikt: STOP_CONTROL_SHAKE(0) every tick while the wheel is the input): the controller's rumble
// is stopped every script tick while the app is live (and, with [input] AutoDetect, the wheel is the input: ikt).
void stopPadShake() {
    if (!g_cfg.stopPadShake || g_input != DEV_WHEEL || !g_in.has || nowMs() - g_in.at >= 400) return;
    static const bool ok = nativeOk(N_STOP_CONTROL_SHAKE, "stop pad shake");
    if (ok) vh::invoke<void>(N_STOP_CONTROL_SHAKE, 0);
}

namespace menu {

enum Type : unsigned char { BOOL, FLOAT, CHOICE, PAGE, NOTE, LEARN, ACTION };
struct Item {
    Type type;
    const char* label;
    const char* sec;
    const char* key;
    const char* help;
    void* ptr = nullptr;                       // bool* / float* / int*
    float lo = 0, hi = 1, step = 0.05f;
    int fmt = 0;                               // FLOAT: 0 "0.00", 1 percent, 2 "x1.00", 3 "0.000", 4 seconds,
                                               // 5 a speed, 6 degrees (0: "Auto"), 7 "0 ms", 8 "0"
    const char* const* names = nullptr;        // CHOICE: shown
    const char* const* ini = nullptr;          // CHOICE: written
    const int* vals = nullptr;                 // CHOICE: the int values
    int n = 0;
    int page = 0;                              // PAGE: which page
    bool hud = false;                          // a [hud] setting: hand the layout to the HUD thread
    void (*after)() = nullptr;                 // run after a change (and its save); ACTION: run on Enter
};
Item Lrn(const char* label, const char* key, int* v, const char* help) { return Item{LEARN, label, "buttons", key, help, v}; }
Item Note(const char* label, const char* help) { return Item{NOTE, label, nullptr, nullptr, help}; }
Item A(const char* label, void (*run)(), const char* help) {
    Item i{ACTION, label, nullptr, nullptr, help};
    i.after = run;
    return i;
}

Item B(const char* label, const char* sec, const char* key, bool* v, const char* help, bool hud = false) {
    Item i{BOOL, label, sec, key, help, v};
    i.hud = hud;
    return i;
}
Item F(const char* label, const char* sec, const char* key, float* v, float lo, float hi, float step, int fmt,
       const char* help, bool hud = false) {
    Item i{FLOAT, label, sec, key, help, v, lo, hi, step, fmt};
    i.hud = hud;
    return i;
}
Item C(const char* label, const char* sec, const char* key, int* v, const char* const* names, const char* const* ini,
       const int* vals, int n, const char* help, bool hud = false) {
    Item i{CHOICE, label, sec, key, help, v};
    i.names = names, i.ini = ini, i.vals = vals, i.n = n, i.hud = hud;
    return i;
}
Item P(const char* label, int page, const char* help) {
    Item i{PAGE, label, nullptr, nullptr, help};
    i.page = page;
    return i;
}

// ENGINEP and PEDALS (batch 1): the Gearbox page was at 26 of its 28 rows. CRUISE (ikt's cruise control settings
// page) and BUTTONS2 (the cruise and assist buttons, so Wheel buttons keeps room for the batch's other buttons).
// BUTTONS3: ikt's car buttons (horn, lights, look, camera, radio) and the indicator / rumble options (plan 22-25).
// GAMEPLAY (ikt's Gameplay assists page, plan 8.15) and DEVELOPER (ikt's Developer options, plan 8.20 / 7.16-7.21):
// port plan batch 1 item 30, after the existing pages so their order stays.
// HPATTERN, AUTOSEL and INPUTP (batch 2 items 1, 2, 14, 15): the H-pattern, the automatic's P / R / N / D buttons, and
// the keyboard and input detection, after the existing pages so their order stays.
// STEERP and VEHICLES (batch 2 items 3, 4): ikt's steering and the per-vehicle car files.
// ESCP, LSDP and LAUNCHP (batch 2 items 6-8): the settings of ikt's ESP, LSD and launch control (Driving assists had
// 16 of its 28 rows; each gets a switch there and its own page).
// AWDP (batch 3 item 2): ikt's adaptive AWD settings and status (its "Adaptive AWD settings" page).
// CTRLP (batch 3 item 4): ikt's controller layer and pad steering (its Controller and Steering assists pages), from
// Keyboard and input.
enum PageId { MAIN, GEARBOX, AUTO, HUDP, BUTTONS, ASSISTS, ENGINEP, PEDALS, CRUISE, BUTTONS2, BUTTONS3, GAMEPLAY, DEVELOPER,
              HPATTERN, AUTOSEL, INPUTP, STEERP, VEHICLES, ESCP, LSDP, LAUNCHP, AWDP, CTRLP, NPAGES };
const char* const kPageName[NPAGES] = {"Settings", "Gearbox", "Automatic", "HUD", "Wheel buttons", "Driving assists",
                                       "Engine", "Pedals and extras", "Cruise control", "Wheel buttons: assists",
                                       "Wheel buttons: car", "Gameplay assists", "Developer", "H-pattern shifter",
                                       "P / R / N / D buttons", "Keyboard and input", "Steering", "Car files",
                                       "Stability control", "Limited-slip differential", "Launch control",
                                       "Adaptive AWD", "Controller"};
// The Cruise control page's Active row (ikt's): mirrors g_s.cruiseOn each time the rows are built; a change asks the
// script tick to turn cruise on or off (it needs the car's speed), and is not saved.
bool g_cruiseActiveRow = false;
const char* const kPedalNames[] = {"Bridge.cs", "ikt"};
const char* const kPedalIni[] = {"bridge", "ikt"};
const int kPedalVals[] = {0, 1};
const char* const kCamNames[] = {"Third person (game)", "First person everywhere", "First person driving, 3rd reversing",
                                 "First person driving"};
const char* const kCamIni[] = {"0", "1", "2", "3"};
const int kCamVals[] = {0, 1, 2, 3};
const char* const kRevLookNames[] = {"Off", "Over the right shoulder", "Over the left shoulder"};
const char* const kRevLookIni[] = {"0", "1", "2"};
const int kRevLookVals[] = {0, 1, 2};
const char* const kTcsNames[] = {"Brake the wheel", "Cut the power"};
const char* const kTcsIni[] = {"0", "1"};
const int kTcsVals[] = {0, 1};
// Batch 2 items 5, 10: [engine] EngineBrakeMode, [pedals] BlipMode, [assists] TCSCutPath.
const char* const kEngBrakeNames[] = {"Brake input", "Driven wheels (ikt)"};
const char* const kEngBrakeIni[] = {"brake", "wheel"};
const int kEngBrakeVals[] = {0, 1};
const char* const kBlipNames[] = {"Throttle (ikt)", "Rev match"};
const char* const kBlipIni[] = {"throttle", "match"};
const int kBlipVals[] = {0, 1};
const char* const kTcsCutNames[] = {"Wheels' drive", "Engine throttle (ikt)"};
const char* const kTcsCutIni[] = {"input", "hook"};
const int kTcsCutVals[] = {0, 1};

const char* const kFcdNames[] = {"Off", "On (ikt)", "Pedal only"};
const char* const kFcdIni[] = {"0", "1", "2"};
const int kFcdVals[] = {0, 1, 2};
const char* const kStartNames[] = {"Manual", "Automatic", "Game's gearbox"};
const char* const kStartIni[] = {"manual", "auto", "game"};
const int kStartVals[] = {1, 2, 0};
const char* const kStyleNames[] = {"Dash", "ikt text"};
const char* const kStyleIni[] = {"dash", "ikt"};
const int kStyleVals[] = {0, 1};
const char* const kUnitNames[] = {"km/h", "mph", "m/s", "Off"};
const char* const kUnitIni[] = {"kph", "mph", "ms", "off"};
const int kUnitVals[] = {0, 1, 2, 3};
const char* const kTopColNames[] = {"Style's own", "ikt red"};
const char* const kTopColIni[] = {"", "255,63,63"};
const int kTopColVals[] = {-1, 0xFF3F3F};
const char* const kRpmColNames[] = {"MozaVI", "ikt"};
const char* const kRpmColIni[] = {"mozavi", "ikt"};
const int kRpmColVals[] = {0, 1};
const char* const kDsProtNames[] = {"TOO FAST on the HUD", "ikt notice", "Off"};
const char* const kDsProtIni[] = {"text", "flash", "off"};
const int kDsProtVals[] = {0, 1, 2};
const char* const kNotifyNames[] = {"All (debug)", "Info (ikt)", "Errors only", "None"};
const char* const kNotifyIni[] = {"0", "1", "2", "3"};
const int kNotifyVals[] = {0, 1, 2, 3};
// The status rows at the top of the main page (ikt's, plan 8.7): rebuilt each time the rows are, so they stay current
// while the menu is open (publish runs every tick then).
char g_statusMt[48], g_statusInput[48], g_statusCar[48];
void buildStatus() {
    if (g_mtOff.load()) std::snprintf(g_statusMt, sizeof g_statusMt, "MT off: the game's gearbox");
    else std::snprintf(g_statusMt, sizeof g_statusMt, "MT on: %s",
                       !g_manual.load() ? "automatic (the game's)" : g_ownAuto.load() ? "automatic (ikt)"
                       : hPatternActive() ? "H-pattern" : "sequential");
    const bool live = g_in.has && nowMs() - g_in.at < 400;
    if (g_otherInput)  // [input] AutoDetect: the keyboard or a controller drives
        std::snprintf(g_statusInput, sizeof g_statusInput, "Input: %s (detected%s)",
                      g_input == DEV_KEYBOARD ? "keyboard" : "controller", g_stockInput ? ", stock game" : "");
    else
        std::snprintf(g_statusInput, sizeof g_statusInput, "Wheel: %s", live ? "GTAMOZA app live" : "no input from the app");
    static const char* const kDom[] = {"road", "boat", "aircraft", "train"};
    if (!g_playerDriving.load() && !g_s.drivingPrev) std::snprintf(g_statusCar, sizeof g_statusCar, "Vehicle: none");
    else std::snprintf(g_statusCar, sizeof g_statusCar, "Vehicle: %s%s", kDom[std::clamp(g_s.domain, 0, 3)],
                       g_bike ? ", two wheels" : "");
}
// The H-pattern page's shift-mode row ([gearbox] HPattern as a choice): mirrors g_cfg.hPattern each time the rows are
// built; a change sets it (the slot held then is not a shift).
int g_hModeRow = 0;
const char* const kHModeNames[] = {"Sequential", "H-pattern"};
const char* const kHModeIni[] = {"0", "1"};
const int kHModeVals[] = {0, 1};
// The keyboard page's binding rows ([keys], rebuilt with the rows).
char g_kbLine[3][64];
void buildKbStatus() {
    auto nm = [](int a, char* out, size_t n) {
        if (g_kbKey[a]) keyName(g_kbKey[a], out, n);
        else std::snprintf(out, n, "none");
    };
    char a[16], b[16], c2[16], d[16];
    nm(KB_SHIFTUP, a, sizeof a), nm(KB_SHIFTDOWN, b, sizeof b), nm(KB_CLUTCH, c2, sizeof c2);
    std::snprintf(g_kbLine[0], sizeof g_kbLine[0], "Shift up %s, down %s, clutch %s", a, b, c2);
    nm(KB_ENGINE, a, sizeof a), nm(KB_TOGGLE, b, sizeof b), nm(KB_TOGGLEH, c2, sizeof c2);
    std::snprintf(g_kbLine[1], sizeof g_kbLine[1], "Engine %s, MT on/off %s, mode %s", a, b, c2);
    nm(KB_THROTTLE, a, sizeof a), nm(KB_BRAKE, b, sizeof b), nm(KB_HN, c2, sizeof c2), nm(KB_H1, d, sizeof d);
    std::snprintf(g_kbLine[2], sizeof g_kbLine[2], "Throttle %s, brake %s; H: N %s, 1st %s", a, b, c2, d);
}
// The Controller page (batch 3 item 4): [controller] Steering, and the bindings as three lines (rebuilt with the rows).
const char* const kPadSteerNames[] = {"Game", "ikt"};
const char* const kPadSteerIni[] = {"game", "ikt"};
const int kPadSteerVals[] = {0, 1};
char g_padLine[3][96];
void buildPadStatus() {
    auto nm = [](int a) { return kPadCtlName[std::clamp(g_padBind[a], 0, PADC_COUNT - 1)]; };
    std::snprintf(g_padLine[0], sizeof g_padLine[0], "Shift up %s, down %s (tap)", nm(PA_SHIFTUP), nm(PA_SHIFTDOWN));
    std::snprintf(g_padLine[1], sizeof g_padLine[1], "Hold: engine %s, MT %s, mode %s, assists %s, cruise %s",
                  nm(PA_ENGINE), nm(PA_TOGGLE), nm(PA_TOGGLEH), nm(PA_CYCLE), nm(PA_CC));
    std::snprintf(g_padLine[2], sizeof g_padLine[2], "Clutch %s; throttle RT, brake LT", nm(PA_CLUTCH));
}
const char* const kN2DNames[] = {"Smart gear", "1st (ikt)"};
const char* const kN2DIni[] = {"smart", "first"};
const int kN2DVals[] = {0, 1};
const char* const kSteerNames[] = {"Bridge.cs", "ikt"};
const char* const kSteerIni[] = {"bridge", "ikt"};
const int kSteerVals[] = {0, 1};
// [ffb] Model (batch 3 item 1): the same names as [steering] Mode.
const char* const kFfbNames[] = {"Bridge.cs", "ikt"};
const char* const kFfbIni[] = {"bridge", "ikt"};
// The Steering page's live line: the mapping this car gets now (rebuilt with the rows).
char g_steerLine[48];
void buildSteerStatus() {
    if (g_cfg.steerMode != 1) {
        std::snprintf(g_steerLine, sizeof g_steerLine, "Now: Bridge.cs, 50 deg wheel lock");
        return;
    }
    const float range = g_cfg.wheelRange >= 90.0f ? g_cfg.wheelRange : g_in.wheelAngle >= 90.0f ? g_in.wheelAngle : 900.0f;
    const float soft = g_bike ? g_cfg.softLockBike : g_s.domain == DOM_ROAD ? g_cfg.softLockCar : g_cfg.softLockBoat;
    const float lock = g_cfg.steerAngleMax > 0.0f ? g_cfg.steerAngleMax
                       : g_hnd.steerLock > 0.0f   ? g_hnd.steerLock * 57.29578f
                                                  : 50.0f;
    std::snprintf(g_steerLine, sizeof g_steerLine, "Now: rim %.0f, soft lock %.0f, lock %.0f deg", range, soft,
                  std::min(lock * g_cfg.steerMult, kSteerMaxRad * 57.29578f));
}
// The LSD page's live line (ikt's LSD status: each axle's wheel speed difference, and whether it acts) and the
// Launch control page's (its state), rebuilt with the rows.
char g_lsdLine[64], g_lcLine[48];
void buildAssistStatus() {
    const uint64_t now = GetTickCount64();
    const uint64_t seen = g_lsdSeenAt.load(std::memory_order_relaxed), act = g_lsdActiveAt.load(std::memory_order_relaxed);
    if (!g_cfg.lsd) std::snprintf(g_lsdLine, sizeof g_lsdLine, "Now: off");
    else if (!seen || now - seen > 500) std::snprintf(g_lsdLine, sizeof g_lsdLine, "Now: idle (not on four wheels)");
    else
        std::snprintf(g_lsdLine, sizeof g_lsdLine, "Now: front %+.2f, rear %+.2f, %s",
                      g_lsdFdd.load(std::memory_order_relaxed), g_lsdRdd.load(std::memory_order_relaxed),
                      act && now - act < 300 ? "active" : "idle");
    static const char* const kLc[] = {"waiting (stop in 1st, brake)", "staged", "holding the revs", "controlling the launch"};
    std::snprintf(g_lcLine, sizeof g_lcLine, "Now: %s", g_cfg.launchControl ? kLc[std::clamp(g_s.lcState, 0, 3)] : "off");
}
}  // namespace menu

// ikt's AWD status (GetAWDInfo: the layout, the base and live front / rear split, the transfer) for the AWD page, and
// its debug text ([debug] AWDInfo: transfer, front share, source), from what the brake pass last did. false: no line
// 1..3 (off, not a car it takes, or no recent step).
const char* const kAwdSrcName[] = {"N/A", "Traction (RWD)", "Traction (FWD)", "Oversteer", "Understeer"};
bool awdStatus(char (*l)[48]) {
    const uint64_t now = GetTickCount64(), seen = g_awdSeenAt.load(std::memory_order_relaxed);
    const int st = g_awdState.load(std::memory_order_relaxed);
    if (!g_cfg.awd) return std::snprintf(l[0], 48, "Now: off"), false;
    if (!seen || now - seen > 500) return std::snprintf(l[0], 48, "Now: idle (not driving)"), false;
    if (st == AWD_NOT_FOUR) return std::snprintf(l[0], 48, "Now: only cars with four wheels"), false;
    if (st == AWD_NOT_AWD) return std::snprintf(l[0], 48, "Now: not AWD (one axle driven)"), false;
    if (st == AWD_NO_DRIVE) return std::snprintf(l[0], 48, "Now: AWD, no drive to share"), false;
    const float base = g_awdBase.load(std::memory_order_relaxed), live = g_awdLive.load(std::memory_order_relaxed);
    std::snprintf(l[0], 48, "Now: AWD, game's split F%.0f/R%.0f", g_awdGame.load(std::memory_order_relaxed) * 100.0f,
                  (1.0f - g_awdGame.load(std::memory_order_relaxed)) * 100.0f);
    std::snprintf(l[1], 48, "Base: F%.0f/R%.0f%s", base * 100.0f, (1.0f - base) * 100.0f,
                  g_cfg.awdUseCustomBias ? " (custom)" : "");
    std::snprintf(l[2], 48, "Live: F%.0f/R%.0f", live * 100.0f, (1.0f - live) * 100.0f);
    std::snprintf(l[3], 48, "Transfer: %.0f%%, %s", g_awdRatio.load(std::memory_order_relaxed) * 100.0f,
                  kAwdSrcName[std::clamp(g_awdSrc.load(std::memory_order_relaxed), 0, 4)]);
    return true;
}

namespace menu {
char g_awdLines[4][48];
bool g_awdLinesOk = false;
void buildAwdStatus() {
    g_awdLinesOk = awdStatus(g_awdLines);
    if (!g_awdLinesOk)
        for (int i = 1; i < 4; ++i) std::snprintf(g_awdLines[i], sizeof g_awdLines[i], "-");
}
// The Car files page's lines (rebuilt with the rows): the file in use, this car's model, and the files found.
char g_carLine[2][48];
char g_carList[14][48];
void buildCarStatus() {
    if (g_carActive >= 0) std::snprintf(g_carLine[0], sizeof g_carLine[0], "In use: %s", g_carFiles[g_carActive].name);
    else std::snprintf(g_carLine[0], sizeof g_carLine[0], "In use: none (MozaVI.ini)");
    if (g_carVehObj && g_carModel) std::snprintf(g_carLine[1], sizeof g_carLine[1], "This car: model 0x%08X", g_carModel);
    else std::snprintf(g_carLine[1], sizeof g_carLine[1], "This car: none (not in a car)");
    for (int i = 0; i < g_carFileCount && i < 14; ++i)
        std::snprintf(g_carList[i], sizeof g_carList[i], "%s (%d model%s)", g_carFiles[i].name, g_carFiles[i].nModels,
                      g_carFiles[i].nModels == 1 ? "" : "s");
}

int itemsOf(int page, Item* out) {
    int n = 0;
    auto add = [&](const Item& i) { if (n < 28) out[n++] = i; };
    Config& c = g_cfg;
    HudLayout& L = g_hudLayout;
    switch (page) {
    case MAIN:
        buildStatus();
        add(Note(g_statusMt, "MozaVI's state now: MT on or off, and the shift mode (both paddles, or the shift-mode "
                             "button, switch it)."));
        add(Note(g_statusInput, "Whether the GTAMOZA app is sending the wheel's input (steering, pedals, buttons)."));
        add(Note(g_statusCar, "The vehicle you are driving, as ikt's vehicle types (Gameplay assists: ikt vehicle "
                              "types)."));
        {
            Item mt = B("Manual transmission", "gearbox", "Enable", &c.mtEnable,
                        "ikt's MT on/off. Off: the game's own gearbox, MozaVI leaves the car alone. Also on a wheel button "
                        "held half a second (Wheel buttons).");
            mt.after = [] { setMt(g_cfg.mtEnable); };
            add(mt);
            add(B("Electric cars: single speed", "gearbox", "ElectricStock", &c.electricStock,
                  "ikt: electric cars have no gears, so MozaVI's gearbox (manual or automatic) stands aside in them and "
                  "the game's own single-speed drive goes on; no stall, clutch, rev limiter or engine braking. Off: "
                  "MozaVI shifts them like any car. On by default."));
        }
        add(P("Gearbox", GEARBOX, "Manual gearbox feel: stalling, creep, engine braking, shift cut and blip, shift speed."));
        add(P("H-pattern shifter", HPATTERN, "Shift with a wheel button per gear instead of the paddles (ikt's H-pattern). "
              "Off by default."));
        add(P("Automatic", AUTO, "ikt's automatic: when it shifts up and down, ATCU, braking and coasting."));
        add(P("Engine", ENGINEP, "Push starts, engine damage, the in-gear rev limiter and the stall jolt on the wheel."));
        add(P("Pedals and extras", PEDALS, "Pedal shape, analog handbrake, ikt's pedal rules, hill gravity and look back "
              "in reverse."));
        add(P("Steering", STEERP, "Bridge.cs steering (as before) or ikt's soft lock: the rim's rotation for full "
              "steering per vehicle type, gamma, the wheels' lock."));
        add(P("Car files", VEHICLES, "Settings for one car model, kept in MozaVI-Vehicles (ikt's vehicle configs): "
              "save this car's settings, see which file is in use."));
        add(P("Driving assists", ASSISTS, "ikt's ABS, traction control, stability control, AWD, cruise control and speed limiter."));
        add(P("Gameplay assists", GAMEPLAY, "ikt's gameplay options: hill gravity, look back in reverse, hiding the "
              "player in first person, simple bikes, shifts on the phone, the player check and vehicle types."));
        add(P("HUD", HUDP, "The rev counter: style, size, position and speed unit."));
        add(P("Wheel buttons", BUTTONS, "Give wheel buttons ikt's functions: MT on/off, shift mode, engine, this menu, "
              "and the horn, lights, look, camera and radio."));
        add(P("Keyboard and input", INPUTP, "ikt's keyboard keys for shifting, clutch, engine and more, and switching "
              "between the wheel, keyboard and controller by the one you use. Both off by default."));
        add(C("Start in", "gearbox", "StartMode", &c.startMode, kStartNames, kStartIni, kStartVals, 3,
              "The mode MozaVI starts in when the game loads (both paddles switch it while driving). Applies at the next "
              "load or Insert reload."));
        add(B("ikt's automatic", "gearbox", "IktAutomatic", &c.iktAuto,
              "On: automatic is ikt's own shift logic (paddles select R / N / D). Off: automatic hands the car back to "
              "the game's gearbox. Applies at the next switch to automatic."));
        add(P("Developer", DEVELOPER, "ikt's developer options: speed timers, the G meter, gearing and wheel readouts, "
              "the automatic's readout and the drive log."));
        break;
    case GEARBOX:
        add(B("Stalling", "gearbox", "Stall", &c.stall,
              "The engine stalls when the clutch drags it below idle in gear (ikt). See Automatic clutch / Clutch "
              "pedal. Restart: full throttle in N (or with the clutch in), or a push start."));
        add(F("Stall speed", "gearbox", "StallingRPM", &c.stallingRpm, 0.0f, 0.3f, 0.01f, 1,
              "Stalling builds below this fraction of the gear's top speed (ikt 9%)."));
        add(F("Stall rate", "gearbox", "StallingRate", &c.stallingRate, 0.25f, 20.0f, 0.25f, 0,
              "How fast a stall builds and fades, per second (ikt 3.75). Lower is more forgiving."));
        add(B("Automatic clutch", "gearbox", "AutoClutch", &c.autoClutch,
              "No clutch pedal: the clutch opens by itself in 1st, R and when braking, so stops do not stall. Off: "
              "ikt's own (no pedal = always engaged, every stop in gear stalls). Not used with Clutch pedal on."));
        add(B("Hardware from the app", "hardware", "FromApp", &c.hwFromApp,
              "On: the GTAMOZA app's Hardware card (clutch pedal, H-shifter, handbrake; seen in use or set there) sets "
              "Clutch pedal, Automatic clutch, H-pattern and the handbrake whenever it changes. Off: these settings only."));
        add(B("Clutch pedal", "gearbox", "ClutchPedal", &c.clutchPedal,
              "On: the third pedal is a clutch, as ikt (stalling, creep, push and throttle starts follow it). "
              "The handbrake then moves to the Handbrake wheel button. Off: the third pedal is the handbrake."));
        add(F("Stalling slip", "gearbox", "StallingSlip", &c.stallingSlip, 0.0f, 0.9f, 0.05f, 1,
              "Clutch pedal only: below this engagement the clutch slips and a stall does not build (ikt 40%)."));
        // ikt's Finetuning "Clutch bite threshold" (0..1, step 0.05); kept inside the ini's 0.01..0.9 here, as at 1 the
        // clutch-ratio maths divides by zero.
        add(F("Clutch bite point", "gearbox", "ClutchThreshold", &c.clutchThreshold, 0.05f, 0.90f, 0.05f, 1,
              "Clutch pedal only: the last part of the pedal travel counts as clutch fully in; lifting past it, the "
              "clutch starts to bite (ikt 15%). Higher: less pedal needed to take the drive off."));
        add(C("Full clutch disconnects", "gearbox", "FullClutchDisconnect", &c.fullClutchDisconnect, kFcdNames, kFcdIni,
              kFcdVals, 3,
              "The clutch fully in cuts the drive as N does, so the car coasts. On: your clutch pedal or a shift's "
              "own clutch, e.g. while a downshift revs the engine (ikt). Pedal only: your clutch pedal. Off: if a "
              "jolt appears."));
        add(B("Creep", "gearbox", "Creep", &c.creep,
              "In gear off both pedals, the car creeps at idle as with a real clutch. Stops when either pedal is "
              "touched or the handbrake is on."));
        add(F("Creep throttle", "gearbox", "CreepIdleThrottle", &c.creepIdleThrottle, 0.0f, 0.5f, 0.01f, 1,
              "Most idle throttle for creeping (ikt 10%). Also the pedal travel that cancels creep."));
        add(F("Creep speed", "gearbox", "CreepIdleRPM", &c.creepIdleRpm, 0.0f, 0.5f, 0.01f, 1,
              "Creep stops above this fraction of the gear's top speed (ikt 10%)."));
        add(F("Creep anti-deadzone", "gearbox", "CreepADZ", &c.creepAdz, 0.0f, 0.6f, 0.05f, 1,
              "Added under the creep throttle so the game responds to it (ikt 25%). Lower it if the car lurches off "
              "the line."));
        add(B("Engine braking", "gearbox", "EngineBrake", &c.engineBrake,
              "Extra braking off the throttle at high revs in gear (as brake input: GTA VI's drive torque is not "
              "reached yet)."));
        add(F("Engine braking power", "gearbox", "EngineBrakePower", &c.engineBrakePower, 0.0f, 1.0f, 0.05f, 0,
              "How strong (ikt 0, off; 0.3 is gentle)."));
        add(F("Engine braking from", "gearbox", "EngineBrakeThreshold", &c.engineBrakeThreshold, 0.5f, 0.95f, 0.05f, 1,
              "Starts above this rpm (ikt 75%)."));
        add(B("Upshift throttle cut", "gearbox", "UpshiftCut", &c.upshiftCut,
              "Throttle closes while the clutch is out on an upshift, as a driver lifting."));
        add(B("Downshift blip", "gearbox", "DownshiftBlip", &c.downshiftBlip,
              "A throttle blip on downshifts to match the revs, only while it helps."));
        add(F("Shift speed", "gearbox", "ClutchRateMult", &c.clutchRateMult, 0.05f, 20.0f, 0.05f, 2,  // ikt's range
              "Multiplies the car's clutch rate: higher shifts faster (ikt 1)."));
        add(B("Downshift protection", "gearbox", "DownshiftProtect", &c.downshiftProtect,
              "Refuses a downshift that would over-rev the engine (the dash shows TOO FAST)."));
        add(B("Back to 1st when stopped", "gearbox", "AutoGear1", &c.autoGear1,
              "Stopped and off the throttle in a higher gear: straight back to 1st."));
        add(B("Limiter bounce", "gearbox", "LimiterBounce", &c.limiterBounce,
              "At the limiter with the clutch open or in N, the revs bounce off it as ikt's."));
        add(B("Limiter bounce on handbrake", "engine", "LimiterBounceHandbrake", &c.limiterBounceHandbrake,
              "The revs also bounce off the limiter while the handbrake is on, as ikt. Off: only in N or with the "
              "clutch open."));
        add(B("Start in neutral", "gearbox", "DefaultNeutral", &c.defaultNeutral,
              "Getting in a car, or turning MT on, starts in N (ikt). Off: in gear."));
        add(B("N when MT turns on in R", "gearbox", "NeutralOnEnableInR", &c.neutralOnEnableInR,
              "Turning MT on while in reverse gives N, even with Start in neutral off. Off: as ikt, only Start in "
              "neutral decides."));
        add(B("Throttle start", "gearbox", "ThrottleStart", &c.throttleStart,
              "Full throttle starts a stalled or switched-off engine in N, 1st or R, or with the clutch pedal in (also "
              "in the automatic and with MT off), as ikt. Always allowed while no engine button is set."));
        add(B("Both paddles switch mode", "gearbox", "BothPaddlesMode", &c.bothPaddlesMode,
              "Both paddles together switch manual / automatic, as the shift-mode button."));
        add(B("Clutch needed to shift", "gearbox", "ClutchShiftS", &c.clutchShiftS,
              "The paddles only shift with the clutch pressed: the clutch pedal or the Clutch wheel button (ikt). Off: "
              "the paddles always shift. Needs one of the two, or no shift works."));
        break;
    case ENGINEP:
        add(B("Push start in reverse", "engine", "PushStartReverse", &c.pushStartReverse,
              "A stalled engine also push-starts rolling backwards in R. Off: forward gears only."));
        add(B("Push start only after a stall", "engine", "PushStartNeedsStall", &c.pushStartNeedsStall,
              "Only a stalled engine push-starts, not one turned off with the engine button. Off: both (ikt)."));
        add(B("Engine damage", "engine", "EngineDamage", &c.engineDamage,
              "ikt's engine damage: money shifts and time on the limiter hurt the engine (the two rows below). New in "
              "GTA VI: watch the engine's health."));
        add(F("Limiter damage", "engine", "RPMDamage", &c.rpmDamage, 0.0f, 30.0f, 1.0f, 0,
              "Engine health lost per second on the limiter at full throttle, not in top gear (of 1000; ikt about 6). "
              "0: off."));
        add(F("Money-shift damage", "engine", "MisshiftDamage", &c.misshiftDamage, 0.0f, 200.0f, 5.0f, 0,
              "Engine health lost by a downshift into a gear too low for the speed, clutch up (of 1000; ikt 5)."));
        add(B("In-gear rev limiter", "engine", "InGearLimiter", &c.inGearLimiter,
              "At the limiter the throttle is cut once the car is past the gear's top speed, so it cannot keep "
              "pulling (ikt). Off: the game's own limiter only."));
        add(B("Rev limiter in top gear", "engine", "FinalGearRPMLimit", &c.finalGearRpmLimit,
              "The in-gear rev limiter also works in top gear (ikt)."));
        add(C("Engine braking acts on", "engine", "EngineBrakeMode", &c.engineBrakeMode, kEngBrakeNames, kEngBrakeIni,
              kEngBrakeVals, 2,
              "Brake input: every wheel brakes (as before). Driven wheels: only they are held back, as ikt. Needs "
              "Engine braking on (Gearbox page). New in GTA VI: try it gently first."));
        add(B("Engine lock", "engine", "EngineLocking", &c.engineLocking,
              "A big money shift or rolling the wrong way in gear with the clutch up locks the driven wheels and "
              "slams the revs (ikt). With Engine damage it costs the money-shift damage once. Not yet tried in GTA VI."));
        add(B("No engine auto-start", "engine", "DisableAutostart", &c.disableAutostart,
              "Getting into a car with its engine off leaves it off: start it with the engine button, a throttle start "
              "or a push start (ikt)."));
        add(B("Tap exit leaves engine on", "engine", "LeaveEngineRunning", &c.leaveEngineRunning,
              "A short tap of exit leaves a running engine on; holding exit turns it off (ikt)."));
        add(B("Stall jolt", "ffb", "StallJolt", &c.stallJolt,
              "A short shake of the wheel when the engine stalls (ikt). Played by the GTAMOZA app."));
        break;
    case PEDALS:
        add(C("Pedal shape", "pedals", "Mode", &c.pedalMode, kPedalNames, kPedalIni, kPedalVals, 2,
              "Bridge.cs: GTAMOZA's smoothing and curves. ikt: ikt's gamma and anti-deadzone (rows below), no "
              "smoothing."));
        add(F("Throttle gamma", "pedals", "ThrottleGamma", &c.throttleGamma, 0.1f, 5.0f, 0.05f, 0,
              "ikt shape only: above 1 the first part of the pedal does less (ikt 1.0)."));
        add(F("Throttle anti-deadzone", "pedals", "ThrottleADZ", &c.throttleAdz, 0.0f, 0.9f, 0.05f, 1,
              "ikt shape only: the least throttle the game gets once the pedal moves (ikt 25%)."));
        add(F("Brake gamma", "pedals", "BrakeGamma", &c.brakeGamma, 0.1f, 5.0f, 0.05f, 0,
              "ikt shape only: above 1 the first part of the pedal does less (ikt 1.0)."));
        add(F("Brake anti-deadzone", "pedals", "BrakeADZ", &c.brakeAdz, 0.0f, 0.9f, 0.05f, 1,
              "ikt shape only: the least brake the game gets once the pedal moves (ikt 25%)."));
        add(B("ikt pedal rules", "pedals", "IktPedalLogic", &c.iktPedalLogic,
              "ikt's rules by direction: rolling back in gear the brake still brakes; rolling forward in R the throttle "
              "does nothing and the brake brakes. Off: the pedals simply swap in R."));
        add(B("Fast pedals", "pedals", "FastPedals", &c.fastPedals,
              "The throttle and brake reach the wheels at every physics step from the app's direct channel, instead "
              "of ~19 times a second (with the brake pass on). Cruise, the limiter, shift cuts and the reverse rules "
              "still go by the tick. On by default."));
        add(B("Shift cut and blip in physics", "pedals", "PhysicsThrottle", &c.physicsThrottle,
              "The upshift cut and downshift blip go into the engine's own throttle at every physics step, in time "
              "with the shift's clutch, as ikt. Off: on the pedal, ~19 times a second. Not yet tried in GTA VI."));
        add(C("Downshift blip", "pedals", "BlipMode", &c.blipMode, kBlipNames, kBlipIni, kBlipVals, 2,
              "Throttle: a burst of throttle while the clutch is out (ikt). Rev match: the revs are set to what the new "
              "gear needs. Needs Downshift blip on. Not yet tried in GTA VI."));
        add(B("Analog handbrake", "pedals", "HandbrakeAnalog", &c.handbrakeAnalog,
              "The handbrake pedal goes to the game as it is, so half a press is half a handbrake (ikt). Off: on / off at "
              "55%."));
        add(B("Hill gravity", "misc", "HillGravity", &c.hillGravity,
              "Stopped on a slope in N or with the clutch in, the car rolls down it (ikt)."));
        add(B("Look back in reverse", "misc", "AutoLookBack", &c.autoLookBack,
              "The camera looks behind while the car is in R (ikt)."));
        add(F("Steering anti-deadzone", "steering", "AntiDeadzone", &c.steerAdz, 0.0f, 0.9f, 0.05f, 1,
              "The least steering the game's control gets once the wheel moves (ikt 25%). The wheel angle MozaVI sets "
              "itself is not changed. 0%: as before."));
        add(B("Steer with the engine off", "steering", "EngineOffSteer", &c.engineOffSteer,
              "If the game stops turning the wheels (engine off), MozaVI sets their angle itself, as ikt. Not yet tried "
              "in GTA VI."));
        add(P("Gameplay assists", GAMEPLAY, "Hill gravity and look back are there too, with ikt's other gameplay "
              "options."));
        break;
    case GAMEPLAY:
        add(B("Hill gravity", "misc", "HillGravity", &c.hillGravity,
              "Stopped on a slope in N or with the clutch in, the car rolls down it (ikt)."));
        add(B("Look back in reverse", "misc", "AutoLookBack", &c.autoLookBack,
              "The camera looks behind while the car is in R (ikt)."));
        add(B("Hide player in first person", "misc", "HidePlayerInFPV", &c.hidePlayerInFpv,
              "Hides your character in the in-car first person camera, so it does not block the view (ikt). Not yet "
              "tried in GTA VI."));
        add(B("Simple bikes", "gearbox", "SimpleBike", &c.simpleBike,
              "On two-wheelers: no stalling, no creep, and the clutch pedal is ignored (ikt)."));
        add(B("Ignore shifts on the phone", "gearbox", "IgnoreShiftsUI", &c.ignoreShiftsUi,
              "Paddle presses do nothing while the phone or this menu is open. ikt does this for controller shifts "
              "only; MozaVI extends it to the wheel paddles."));
        add(B("Pause when not playing", "misc", "PlayerCheck", &c.playerCheck,
              "While you are dead, being arrested or not in control, MozaVI pauses and the HUD hides; the gear stays "
              "(ikt). Not yet tried in GTA VI."));
        add(B("ikt vehicle types", "steering", "IktDomains", &c.iktDomains,
              "Aircraft and trains are left to the game (no MozaVI controls, gearbox, HUD or force feedback); boats get "
              "the wheel and pedals only (ikt). Off: every vehicle as a car."));
        add(B("Wheel on bikes", "steering", "WheelOnBikes", &c.wheelOnBikes,
              "Off: two-wheelers are left to the game (third person, the controller's or keyboard's own controls, no "
              "MozaVI controls, HUD or force feedback). On: the wheel rides them."));
        break;
    case DEVELOPER:
        add(B("Speed timers", "timers", "Enable", &c.timers,
              "A notice with the time from one speed to another, e.g. 0 - 100 km/h (ikt). Set them in MozaVI.ini [timers] "
              "Timer0Unit / Timer0LimA / Timer0LimB / Timer0Tolerance; none set: 0 - 100 km/h and 0 - 60 mph."));
        add(B("G meter", "debug", "GForce", &c.gforce, "ikt's G meter: lateral, longitudinal and vertical g, with a "
              "dot and its trail (+-2 g across the box)."));
        add(F("G meter across", "debug", "GForcePosX", &c.gforceX, 0.0f, 1.0f, 0.005f, 3, "The box's centre, from the "
              "left edge (ikt 0.075)."));
        add(F("G meter down", "debug", "GForcePosY", &c.gforceY, 0.0f, 1.0f, 0.005f, 3, "The box's centre, from the "
              "top (ikt 0.125)."));
        add(F("G meter size", "debug", "GForceSize", &c.gforceSize, 0.05f, 0.8f, 0.01f, 0, "The box's height, as a "
              "fraction of the window (ikt 0.2)."));
        add(B("Gearing info", "debug", "GearingInfo", &c.gearingInfo,
              "On screen: the car's gear ratios, each gear's top speed, the final drive and the shift times (ikt), and "
              "from its handling: the clutch rate, the game's own shift timers and the steering lock."));
        add(B("Wheel info", "debug", "WheelInfo", &c.wheelInfo,
              "On screen: each wheel's speed, slip, load, compression and ground contact, and ikt's speed estimates."));
        add(B("Other cars' info", "debug", "NpcInfo", &c.npcInfo,
              "Above the nearest other vehicles (up to 8): model, speed, gear and rpm (ikt), and ELECTRIC on electric "
              "cars. Gear and rpm show only while the game moves the car. Its car list may leak a little memory while "
              "on, so leave it off when not needed."));
        add(B("Surface labels", "debug", "SurfaceLabels", &c.surfaceLabels,
              "On the ground around you, in or out of a car: each spot's material. Known ones by name (asphalt grey, "
              "kerb white, dirt brown, grass green, sand yellow); unknown ones in red with their ID, which is also "
              "logged, so a new material can be named by looking at what it is."));
        add(F("Other cars' range", "debug", "NpcInfoRange", &c.npcInfoRange, 5.0f, 200.0f, 5.0f, 8,
              "How far away, in metres, a vehicle gets the info above it (ikt 50)."));
        add(B("Show automatic readout", "debug", "HudAuto", &g_hudAuto,
              "On screen: the automatic's load and thresholds, or ATCU's indexes, and the skid test. A test aid."));
        add(B("Drive log", "debug", "DriveLog", &g_driveLog,
              "Records the drive to MozaVI-drive.csv beside the plugin, for finding problems. Off closes the file; on "
              "again starts a new one (the last kept as MozaVI-drive.prev.csv)."));
        add(B("SimHub telemetry", "telemetry", "Codemasters", &c.cmTelemetry,
              "Sends ikt's Codemasters packet to SimHub on this computer while you drive (pick a Codemasters game, "
              "e.g. DiRT Rally, in SimHub). Port: MozaVI.ini [telemetry] Port, 20777 by default."));
        add(C("Notifications", "hud", "NotifyLevel", &c.notifyLevel, kNotifyNames, kNotifyIni, kNotifyVals, 4,
              "Which game notices MozaVI shows (ikt's levels). Info: mode, MT, cruise, assists, timers. MozaVI has no "
              "error notices, so Errors only shows none for now."));
        break;
    case AUTO:
        // ATCU first (the user's braking / coasting complaint), then MozaVI's options for ikt's load logic.
        add(B("ATCU shift logic", "auto", "UsingATCU", &c.usingAtcu,
              "ikt's ATCU automatic: shifts by gear spacing and speed, not engine load. Braking or coasting steps down "
              "one gear at a time (5-4-3-2-1); holds higher revs when cruising. Off: ikt's load logic (rows below)."));
        add(F("ATCU top shift rpm", "auto", "AtcuRpmCap", &c.atcuRpmCap, 0.85f, 1.00f, 0.01f, 1,
              "ATCU only: the highest rpm it waits for before shifting up (ikt up to 100%). Lower it if ATCU sits on "
              "the limiter without shifting up."));
        add(B("Braking clears throttle", "auto", "BrakeClearsHang", &c.brakeClearsHang,
              "Load logic: braking fades the remembered throttle and blocks upshifts, so braking steps down one gear "
              "at a time instead of jumping 5-3-1. Off: ikt (braking does not touch it)."));
        add(F("Braking clear rate", "auto", "BrakeHangRate", &c.brakeHangRate, 0.5f, 10.0f, 0.5f, 0,
              "How fast full braking fades the remembered throttle, per second (less with a lighter pedal)."));
        add(F("Coast downshift rpm", "auto", "CoastDownshiftRPM", &c.coastDownshiftRpm, 0.0f, 0.70f, 0.05f, 1,
              "Load logic: off the throttle, shift down one gear below this rpm (try 40%; idle is 20%, so it starts at "
              "25%). 0%: off, as ikt (coasting holds the gear until nearly stopped)."));
        add(F("Downshift hold", "auto", "DownshiftHoldMult", &c.downshiftHoldMult, 0.0f, 5.0f, 0.25f, 2,
              "Load logic: after a downshift, no upshift for this many shift times (try x2). Stops quick up-down "
              "hunting. x0: off, as ikt."));
        add(B("ikt speed estimate", "gearbox", "IktSpeedEstimate", &c.iktSpeedEstimate,
              "Downshift protection and the in-gear rev limiter use ikt's speed: the wheels that are not locked, or "
              "under hard braking the body's speed. Off: as before."));
        add(F("Kickdown max rpm", "auto", "KickdownMargin", &c.kickdownMargin, 0.50f, 1.00f, 0.05f, 1,
              "Load logic: a kickdown may skip to the lowest gear that stays under this rpm (ikt 90%). Lower skips "
              "fewer gears."));
        // ikt's menu ranges and steps (ScriptMenu): with them the up and down rules cannot both be true in one tick
        // (ikt tests both; MozaVI shifts on the first). The ini keeps its wider limits (EcoRate at least 0.01).
        add(F("Upshift load", "auto", "UpshiftLoad", &c.upshiftLoad, 0.01f, 0.20f, 0.01f, 0,
              "Shifts up when the engine load falls under this (ikt 0.12). Higher shifts up sooner."));
        add(F("Downshift load", "auto", "DownshiftLoad", &c.downshiftLoad, 0.30f, 1.00f, 0.01f, 0,
              "Shifts down when the load climbs over this (ikt 0.50). Lower kicks down sooner."));
        add(F("Next gear min rpm", "auto", "NextGearMinRPM", &c.nextGearMinRpm, 0.20f, 0.50f, 0.01f, 1,
              "No upshift until the next gear would still be above this fraction of its top speed (ikt 33%)."));
        add(F("Current gear min rpm", "auto", "CurrGearMinRPM", &c.currGearMinRpm, 0.20f, 0.50f, 0.01f, 1,
              "Shifts down below this fraction of the gear's top speed (ikt 27%)."));
        add(F("Eco rate", "auto", "EcoRate", &c.ecoRate, 0.01f, 0.50f, 0.01f, 0,
              "How fast the remembered throttle fades after lifting (ikt 0.05). Lower holds gears longer."));
        add(F("Upshift wait", "auto", "UpshiftTimeoutMult", &c.upshiftTimeoutMult, 0.0f, 10.0f, 0.05f, 2,
              "Wait before the next upshift, times the clutch time (ikt 1)."));
        add(F("Downshift wait", "auto", "DownshiftTimeoutMult", &c.downshiftTimeoutMult, 0.05f, 10.0f, 0.05f, 2,
              "Wait after an upshift before a downshift, times the clutch time (ikt 1)."));
        add(C("N to D while rolling", "auto", "NeutralToDrive", &c.neutralToDrive, kN2DNames, kN2DIni, kN2DVals, 2,
              "Paddle from N to D while rolling: the lowest gear under 90% rpm, or always 1st and then up one gear at "
              "a time (ikt)."));
        add(B("Skid test as ikt", "auto", "SkidLockExclude", &c.skidLockExclude,
              "The skid test that blocks upshifts. On (default), as ikt: wheels locked by braking do not count, and "
              "driven wheels are judged on their own grip. Off: MozaVI's older test."));
        add(P("P / R / N / D buttons", AUTOSEL, "Wheel buttons that select P, R, N and D in ikt's automatic, beside the "
              "paddles (ikt). Off by default."));
        add(B("Show automatic readout", "debug", "HudAuto", &g_hudAuto,
              "On screen: the automatic's load and thresholds, or ATCU's indexes, and the skid test. A test aid."));
        break;
    case HUDP:
        add(B("Show HUD", "hud", "Enable", &L.enable, "The rev counter on the game window.", true));
        add(B("HUD in every vehicle", "hud", "Always", &c.hudAlways,
              "On: the HUD shows in any vehicle you drive. Off: only in vehicles with wheels, as ikt (not in "
              "helicopters, planes or boats)."));
        add(C("Style", "hud", "Style", &L.style, kStyleNames, kStyleIni, kStyleVals, 2,
              "Dash: a car's rev counter. ikt text: ikt's gear, mode and speed with an rpm bar.", true));
        add(C("Speed unit", "hud", "Speedo", &L.speedUnit, kUnitNames, kUnitIni, kUnitVals, 4,
              "Off: no speed on the HUD (ikt); notices then use km/h.", true));
        add(B("Speed from the wheels", "hud", "SpeedoUseDrivetrain", &c.speedoDrivetrain,
              "On: the driven wheels' speed (ikt's default; reads high in a burnout, 0 with locked wheels). Off: the "
              "car's own speed, as before."));
        add(B("Show unit", "hud", "ShowUnit", &L.showUnit, "km/h, mph or m/s under the speed.", true));
        add(F("Size", "hud", "Size", &L.size, 0.10f, 0.45f, 0.01f, 0, "Dash size, as a fraction of the window height.", true));
        add(F("Across", "hud", "X", &L.x, 0.0f, 1.0f, 0.005f, 3, "Dash centre, from the left edge (0) to the right (1).", true));
        add(F("Down", "hud", "Y", &L.y, 0.0f, 1.0f, 0.005f, 3, "Dash centre, from the top (0) to the bottom (1).", true));
        add(F("ikt text size", "hud", "TextSize", &L.textSize, 0.01f, 0.06f, 0.001f, 3, "", true));
        add(B("BRK lamp", "hud", "BrkLamp", &L.brkLamp, "A red BRK lamp while the handbrake is on (ikt).", true));
        add(C("Top gear colour", "hud", "TopGearColor", &L.topGearColor, kTopColNames, kTopColIni, kTopColVals, 2,
              "The gear's colour in top gear: the style's own (dash amber, ikt text orange) or ikt's red. Any R,G,B in "
              "MozaVI.ini.", true));
        add(C("RPM bar colours", "hud", "RpmColors", &L.rpmColors, kRpmColNames, kRpmColIni, kRpmColVals, 2,
              "ikt text style: the bar's redline, limiter and stall colours, MozaVI's or ikt's.", true));
        add(C("Downshift refused", "hud", "DsProtStyle", &c.dsProtStyle, kDsProtNames, kDsProtIni, kDsProtVals, 3,
              "How a downshift refused by downshift protection shows: TOO FAST on the HUD, ikt's DOWNSHIFT PROTECTION "
              "notice in the middle of the screen, or nothing."));
        add(B("Lamp row as ikt", "hud", "LampList", &L.lampList,
              "ikt's dash lights: ABS and TCS always shown while switched on, dark until they act; BRK always, red "
              "with the handbrake. Off: lamps only while they act.", true));
        // Batch 2 items 17, 18 and plan 1.27's arrow.
        add(B("Shift hint arrow", "hud", "ShiftHint", &L.shiftHint,
              "An arrow beside the gear when ikt's shift indicator says shift up (green) or down (amber).", true));
        add(B("Icons from PNG files", "hud", "Icons", &L.icons,
              "Use ikt's icon pictures (texture_abs.png, texture_wheel.png, ...) from the MozaVI-Icons folder beside the "
              "plugin for the lamps, TOO FAST and the wheel. Missing files: drawn as before.", true));
        add(B("Wheel and pedals", "hud", "WheelPedalDisplay", &L.wheelPedal,
              "ikt's wheel and pedal display: the rim turning with your wheel, and clutch, brake and throttle bars.", true));
        add(B("Wheel and pedals always", "hud", "AlwaysSteeringWheelInfo", &L.wheelAlways,
              "Also show it while the keyboard or a controller drives (Keyboard and input: input detection).", true));
        add(F("Wheel across", "hud", "SteeringWheelTextureX", &L.wheelX, 0.0f, 1.0f, 0.005f, 3,
              "The wheel's centre, from the left edge (ikt 0.22).", true));
        add(F("Wheel down", "hud", "SteeringWheelTextureY", &L.wheelY, 0.0f, 1.0f, 0.005f, 3,
              "The wheel's centre, from the top (ikt 0.80).", true));
        add(F("Wheel size", "hud", "SteeringWheelTextureSz", &L.wheelSize, 0.01f, 0.5f, 0.005f, 3,
              "The wheel's size, as a fraction of the window's width (ikt 0.05).", true));
        add(F("Pedals across", "hud", "PedalInfoX", &L.pedalX, 0.0f, 1.0f, 0.005f, 3,
              "The pedal bars' centre, from the left edge (ikt 0.22).", true));
        add(F("Pedals down", "hud", "PedalInfoY", &L.pedalY, 0.0f, 1.0f, 0.005f, 3,
              "The pedal bars' centre, from the top (ikt 0.90).", true));
        add(F("Menu across", "menu", "X", &g_menuX, 0.0f, 0.95f, 0.005f, 3,
              "This menu's left edge, from the window's left (0) to its right (1)."));
        add(F("Menu down", "menu", "Y", &g_menuY, 0.0f, 0.95f, 0.005f, 3,
              "This menu's top edge, from the window's top (0) to its bottom (1)."));
        break;
    case ASSISTS:
        add(B("ABS", "assists", "ABS", &c.abs,
              "ikt's ABS: a locking wheel has its brake let off, per wheel, many times a second. Dash lamp: ABS. "
              "New in GTA VI: try it gently first."));
        add(B("ABS only without the car's own", "assists", "ABSFilter", &c.absFilter,
              "Leave cars that have the game's own ABS to it (ikt's ABS filter)."));
        add(B("ABS on nearly locked wheels", "assists", "ABSNearLock", &c.absNearLock,
              "A wheel turning at under 5% of the road speed counts as locked too. Off: only a stopped wheel, as ikt "
              "(ABS may act later)."));
        add(B("Traction control", "assists", "TCS", &c.tcs,
              "ikt's TCS: a spinning driven wheel is braked or its power cut. Dash lamp: TCS. New in GTA VI: try it gently "
              "first."));
        add(C("TCS works by", "assists", "TCSMode", &c.tcsMode, kTcsNames, kTcsIni, kTcsVals, 2,
              "Brake the spinning wheel, or cut the power to it (ikt default)."));
        add(C("TCS power cut on", "assists", "TCSCutPath", &c.tcsCutPath, kTcsCutNames, kTcsCutIni, kTcsCutVals, 2,
              "Cut the power mode: the spinning wheels' drive (as before), or the engine's throttle so the revs drop "
              "too (ikt). Not yet tried in GTA VI."));
        add(F("TCS slip from", "assists", "TCSSlipMin", &c.tcsSlipMin, 1.05f, 2.0f, 0.05f, 0,
              "Starts when the wheel turns this much faster than the road (ikt 1.20)."));
        add(F("TCS slip full", "assists", "TCSSlipMax", &c.tcsSlipMax, 1.10f, 3.0f, 0.05f, 0,
              "Full braking or full cut at this slip (ikt 1.40)."));
        add(F("TCS brake strength", "assists", "TCSBrakeMult", &c.tcsBrakeMult, 0.1f, 3.0f, 0.1f, 2,
              "How hard the brake mode brakes (ikt 1)."));
        add(F("TCS low-speed allowance", "assists", "TCSLowSpeed", &c.tcsLowSpeed, 0.0f, 15.0f, 0.5f, 5,
              "Below this road speed TCS allows a set amount of wheelspin, so a car can pull away on grass, gravel or "
              "a slippery hill (5 m/s: about 1 m/s of spin before it acts). 0: ikt's ratio, strict near a stop."));
        add(B("TCS brakes every wheel", "assists", "TCSBrakeAllWheels", &c.tcsBrakeAllWheels,
              "Brake mode: once a driven wheel spins, any wheel spinning past the slip is braked, as ikt. Off: driven "
              "wheels only."));
        add(B("Stability control (ESC)", "assists", "ESP", &c.esp,
              "ikt's ESP: brakes single wheels when the car slides wide or its tail steps out. Four wheels only. Dash "
              "lamp: ESC. On by default."));
        add(P("ESC settings", ESCP, "When ESC steps in and how hard it brakes."));
        add(B("Limited-slip differential", "assists", "LSD", &c.lsd,
              "ikt's LSD: a driven wheel spinning faster than the other on its axle gives drive to the slower one. "
              "Four wheels only. Dash lamp: LSD. Not yet tried in GTA VI."));
        add(P("LSD settings", LSDP, "How strongly the LSD locks, and what it does now."));
        add(B("Adaptive AWD", "assists", "AWD", &c.awd,
              "ikt's adaptive AWD: moves drive between the front and rear axles of a car with all four wheels driven. "
              "On by default with its three triggers (page below)."));
        add(P("Adaptive AWD settings", AWDP, "The split, when drive moves to the other axle, and what it does now."));
        add(B("Launch control", "assists", "LaunchControl", &c.launchControl,
              "ikt's launch control, in 1st (manual or ikt's automatic): stop, hold the brake, add throttle (the revs are held), "
              "let the brake go. Not yet tried in GTA VI."));
        add(P("Launch control settings", LAUNCHP, "The revs it holds and the wheel slip it allows."));
        add(B("Cruise control", "assists", "CruiseControl", &c.cruise,
              "Needs a wheel button (Wheel buttons: assists). Off with the brake, the throttle, the clutch pedal, the "
              "handbrake or N. Settings on the page below."));
        add(P("Cruise control settings", CRUISE, "Turn cruise on or off here, its set speed and how fast it gets there."));
        add(B("Speed limiter", "assists", "SpeedLimiter", &c.speedLimiter, "Holds the car under the limit below."));
        add(F("Speed limit", "assists", "SpeedLimit", &c.speedLimit, 5.0f, 100.0f, 1.3889f, 5, "ikt 120 km/h."));
        add(P("Assist buttons", BUTTONS2, "Wheel buttons for cruise control and for switching the assists."));
        break;
    case CRUISE: {
        g_cruiseActiveRow = g_s.cruiseOn;
        Item act = B("Active", nullptr, nullptr, &g_cruiseActiveRow,
                     "Turns cruise on or off now, as the Cruise on/off button (Cruise control must be on, and you must be "
                     "driving). Off with the brake, the throttle, the clutch pedal or the handbrake.");
        act.after = [] { g_s.cruiseReq = g_cruiseActiveRow ? 1 : -1; };
        add(act);
        add(B("Start at the current speed", "cruise", "CruiseFromCurrent", &c.cruiseFromCurrent,
              "On: cruise holds the speed you are doing. Off: the set speed below, as ikt (Cruise + / - change it)."));
        add(F("Set speed", "cruise", "CruiseSpeed", &c.cruiseSpeed, 5.0f, 139.0f, 1.3889f, 5,
              "The speed cruise holds when it does not start at the current speed (ikt 130 km/h)."));
        add(B("Resume the last speed", "cruise", "CruiseResume", &c.cruiseResume,
              "Cruise on again goes back to the speed it held last on this drive, as a car's resume."));
        add(B("Start as ikt", "cruise", "CruiseIkt", &c.cruiseIkt,
              "ikt's start: the cruise throttle starts from nothing, and cruise works at any speed. Off: it starts "
              "from your pedal (no dip as you lift), on above 18 km/h, off under 4 km/h."));
        add(F("Max acceleration", "cruise", "MaxAccel", &c.cruiseMaxAccel, 0.5f, 40.0f, 0.5f, 0,
              "How hard cruise speeds up or slows down to the set speed, m/s2 (ikt 4)."));
        add(B("Adaptive", "cruise", "Adaptive", &c.cruiseAdaptive,
              "ikt's adaptive cruise: slows to the car ahead and brakes if it gets too close. Not yet tried in GTA VI."));
        add(B("Adaptive: look ahead", "cruise", "CruiseAdaptiveFixRay", &c.cruiseFixRay,
              "On: its rays reach ahead of the car. Off: ikt's rays, which only reach sideways from the bumper."));
        add(F("Min follow distance", "cruise", "MinFollowDistance", &c.ccMinFollow, 1.0f, 50.0f, 1.0f, 0,
              "Metres of gap kept in front of the bumper, at least (ikt 5)."));
        add(F("Max follow distance", "cruise", "MaxFollowDistance", &c.ccMaxFollow, 50.0f, 200.0f, 5.0f, 0,
              "Metres from the car's centre within which it starts to slow (ikt 100)."));
        add(F("Min distance per speed", "cruise", "MinDistanceSpeedMult", &c.ccMinDistMult, 0.1f, 10.0f, 0.1f, 0,
              "The closest gap, in seconds at your speed: it matches the other car's speed here (ikt 1)."));
        add(F("Max distance per speed", "cruise", "MaxDistanceSpeedMult", &c.ccMaxDistMult, 0.1f, 10.0f, 0.1f, 0,
              "Added seconds at your speed: where it starts to slow (ikt 2)."));
        add(F("Brake from (closing)", "cruise", "MinDeltaBrakeMult", &c.ccMinDeltaBrake, 0.1f, 10.0f, 0.1f, 0,
              "Starts braking this many seconds of closing speed before the min gap (ikt 2.4)."));
        add(F("Full brake at (closing)", "cruise", "MaxDeltaBrakeMult", &c.ccMaxDeltaBrake, 0.1f, 10.0f, 0.1f, 0,
              "Brakes fully this many seconds of closing speed before the min gap (ikt 1.2)."));
        break;
    }
    case ESCP:
        add(F("Oversteer from (deg)", "assists", "ESPOverMin", &c.espOverMin, 0.0f, 90.0f, 0.5f, 0,
              "The slide angle (heading against travel) where ESC starts to brake a front wheel (ikt 5)."));
        add(F("Oversteer full (deg)", "assists", "ESPOverMax", &c.espOverMax, 0.0f, 90.0f, 0.5f, 0,
              "The slide angle for the strongest front brake; past it the rear on that side too (ikt 15)."));
        add(F("Oversteer brake at start", "assists", "ESPOverMinComp", &c.espOverMinComp, 0.0f, 10.0f, 0.1f, 0,
              "Brake at the start angle, as a share of the wheel's full brake (ikt 0)."));
        add(F("Oversteer brake at full", "assists", "ESPOverMaxComp", &c.espOverMaxComp, 0.0f, 10.0f, 0.1f, 0,
              "Brake at the full angle, as a share of the wheel's full brake (ikt 1)."));
        add(F("Understeer from (deg)", "assists", "ESPUnderMin", &c.espUnderMin, 0.0f, 90.0f, 0.5f, 0,
              "How far the front tyres slide past their grip before ESC brakes the inside rear (ikt 5)."));
        add(F("Understeer full (deg)", "assists", "ESPUnderMax", &c.espUnderMax, 0.0f, 90.0f, 0.5f, 0,
              "The slide for the strongest rear brake (ikt 10)."));
        add(F("Understeer brake at start", "assists", "ESPUnderMinComp", &c.espUnderMinComp, 0.0f, 10.0f, 0.1f, 0,
              "Brake at the start, as a share of the wheel's full brake (ikt 0)."));
        add(F("Understeer brake at full", "assists", "ESPUnderMaxComp", &c.espUnderMaxComp, 0.0f, 10.0f, 0.1f, 0,
              "Brake at full, as a share of the wheel's full brake (ikt 1)."));
        add(B("Grip angle from the game", "assists", "ESPLateralGame", &c.espLatGame,
              "On: each front tyre's own peak slip angle from the game's tyre model (ikt reads the car's handling; "
              "about 7-8 deg on the cars seen so far). Off: the angle below for every car."));
        add(F("Tyre grip angle (deg)", "assists", "ESPLateralOpt", &c.espLatOpt, 1.0f, 60.0f, 0.5f, 0,
              "The slip angle where the front tyres grip best, when the game's is off or cannot be read (22.5)."));
        break;
    case LSDP:
        buildAssistStatus();
        add(Note(g_lsdLine, "Each driven axle's wheel speed difference (left minus right, as a share), and whether "
                            "the LSD moves drive now (ikt's LSD status)."));
        add(F("Viscosity", "assists", "LSDViscosity", &c.lsdViscosity, 0.0f, 100.0f, 1.0f, 0,
              "How strongly the LSD locks the wheels together (ikt 10)."));
        add(F("Strength", "assists", "LSDScale", &c.lsdScale, 0.0f, 5.0f, 0.1f, 2,
              "MozaVI's scale on the drive it moves (1: as the brake TCS uses)."));
        break;
    case AWDP:
        buildAwdStatus();
        add(Note(g_awdLines[0], "Whether this car is AWD, and the front / rear drive split the game gives it now "
                                "(ikt's AWD status)."));
        add(Note(g_awdLines[1], "The split AWD starts from: the game's, or the custom one below."));
        add(Note(g_awdLines[2], "The split AWD gives the wheels now."));
        add(Note(g_awdLines[3], "How far the split has moved towards the one at max transfer, and why."));
        add(B("Use custom split", "assists", "AWDUseCustomBaseBias", &c.awdUseCustomBias,
              "Replace the car's own front / rear drive split with the one below (ikt's custom drive bias)."));
        add(F("Custom front share", "assists", "AWDCustomBaseBias", &c.awdCustomBias, 0.01f, 0.99f, 0.01f, 1,
              "The front axle's share of the drive: 1% is nearly all rear, 99% nearly all front (ikt 1%)."));
        add(F("Front share at max transfer", "assists", "AWDBiasAtMaxTransfer", &c.awdBiasAtMax, 0.01f, 0.99f, 0.01f, 1,
              "The split a full transfer moves to. E.g. a 10% front car with 90% here sends 90% to the front when the "
              "rears spin (ikt 50%)."));
        add(B("On traction loss", "assists", "AWDUseTraction", &c.awdTraction,
              "Move drive to the other axle when the strong axle's wheels spin faster than it (ikt)."));
        add(F("Traction: from", "assists", "AWDTractionLossMin", &c.awdTlMin, 1.0f, 2.0f, 0.05f, 2,
              "Starts when a wheel turns this much faster than the other axle: x1.05 is 5% faster (ikt)."));
        add(F("Traction: full", "assists", "AWDTractionLossMax", &c.awdTlMax, 1.0f, 2.0f, 0.05f, 2,
              "Full transfer at this speed difference (ikt x1.50)."));
        add(B("On oversteer", "assists", "AWDUseOversteer", &c.awdOversteer,
              "Move drive when the tail slides out. Mostly for rear-biased cars (ikt)."));
        add(F("Oversteer from (deg)", "assists", "AWDOversteerMin", &c.awdOsMin, 0.0f, 90.0f, 1.0f, 0,
              "The slide angle (heading against travel) where the transfer starts (ikt 5)."));
        add(F("Oversteer full (deg)", "assists", "AWDOversteerMax", &c.awdOsMax, 0.0f, 90.0f, 1.0f, 0,
              "The slide angle for full transfer (ikt 15)."));
        add(B("On understeer", "assists", "AWDUseUndersteer", &c.awdUndersteer,
              "Move drive when the front tyres slide wide. Mostly for front-biased cars. Needs ESC's understeer test "
              "to pass (ESC settings), as ikt."));
        add(F("Understeer from (deg)", "assists", "AWDUndersteerMin", &c.awdUsMin, 0.0f, 90.0f, 1.0f, 0,
              "How far the front tyres slide past their grip before the transfer starts (ikt 5)."));
        add(F("Understeer full (deg)", "assists", "AWDUndersteerMax", &c.awdUsMax, 0.0f, 90.0f, 1.0f, 0,
              "The slide for full transfer (ikt 15)."));
        add(B("Show AWD on screen", "debug", "AWDInfo", &c.awdInfo,
              "ikt's AWD debug text at the top of the screen: the transfer, the live front share and its cause."));
        break;
    case LAUNCHP:
        buildAssistStatus();
        add(Note(g_lcLine, "Launch control's state now."));
        add(Note("1. Stop and select 1st", "Manual gearbox, engine running."));
        add(Note("2. Hold the brake", "Launch control is staged."));
        add(Note("3. Add throttle", "The drive is cut and the revs are held at the rpm below."));
        add(Note("4. Let the brake go", "The car launches; past 9 km/h its slip limit cuts the power until you lift."));
        add(F("Launch rpm", "assists", "LaunchControlRPM", &c.lcRpm, 0.3f, 0.9f, 0.025f, 1,
              "The revs held while staged, from idle (20%) to the limiter (ikt 62.5%)."));
        add(F("Slip from", "assists", "LaunchControlSlipMin", &c.lcSlipMin, 0.0f, 20.0f, 0.05f, 0,
              "The driven wheels' slip (tyre speed / road speed) where the power cut starts (ikt 1.0)."));
        add(F("Slip full cut", "assists", "LaunchControlSlipMax", &c.lcSlipMax, 0.0f, 20.0f, 0.05f, 0,
              "The slip for no power at all (ikt 2.0)."));
        add(B("ikt's slip sum", "assists", "LaunchControlIktSum", &c.lcIktSum,
              "As ikt: the slips are added up, not averaged, until one passes TCS's slip. Off: always averaged."));
        break;
    case BUTTONS2:
        add(Lrn("Cruise on/off", "Cruise", &c.btnCruise, "Cruise control on, or off (Driving assists must have it on). "
                "Enter, then press the wheel button. Left clears it."));
        add(Lrn("Cruise +", "CruiseUp", &c.btnCruiseUp, "Set speed up 5 km/h (5 mph). Enter, then press the wheel button."));
        add(Lrn("Cruise -", "CruiseDown", &c.btnCruiseDown, "Set speed down 5 km/h (5 mph). Enter, then press the wheel button."));
        add(Lrn("ABS on/off", "ToggleABS", &c.btnToggleAbs, "Switches ABS (ikt). Enter, then press the wheel button. "
                "Left clears it."));
        add(Lrn("TCS on/off", "ToggleTCS", &c.btnToggleTcs, "Switches traction control (ikt). Enter, then press the "
                "wheel button. Left clears it."));
        add(Lrn("ESC on/off", "ToggleESP", &c.btnToggleEsp, "Switches stability control (ikt). Enter, then press the "
                "wheel button. Left clears it."));
        add(Lrn("LSD on/off", "ToggleLSD", &c.btnToggleLsd, "Switches the limited-slip differential. Enter, then press "
                "the wheel button. Left clears it."));
        add(Lrn("Cycle assists", "CycleAssists", &c.btnCycleAssists, "As ikt: ABS + TCS + ESC, ABS + TCS, ABS only, "
                "none, then all again. Enter, then press the wheel button. Left clears it."));
        break;
    case BUTTONS: {
        const char* h = "Enter, then press the wheel button (10 s). Left clears it. The shift paddles (13, 14) stay the app's.";
        add(Lrn("MT on/off (hold)", "Toggle", &c.btnToggle, "Hold half a second to turn MT on or off (ikt). Enter, then press "
                "the wheel button. Left clears it."));
        add(Lrn("Shift mode", "ShiftMode", &c.btnShiftMode, "Switches manual / automatic (ikt). Enter, then press the "
                "wheel button. Left clears it."));
        add(Lrn("Engine on/off", "Engine", &c.btnEngine, "ikt's ignition: turns the engine off and on, and starts it after "
                "a stall. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Handbrake (hold)", "Handbrake", &c.btnHandbrake, "Hold for the handbrake. Works beside the third "
                "pedal, and is the only handbrake with Clutch pedal on. Enter, then press the wheel button. Left clears it."));
        add(F("Parking brake below (km/h)", "buttons", "ParkingBrakeSpeed", &c.parkingBrakeKmh, 0.0f, 60.0f, 1.0f, 0,
              "Below this speed a tap of the Handbrake button sets the parking brake, and the next tap lets it go. "
              "Above it the button is held as before. 0: off."));
        add(Lrn("Clutch (hold)", "Clutch", &c.btnClutch, "Hold for the clutch fully in (ikt's clutch button), with or "
                "without a clutch pedal. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Open menu", "Menu", &c.btnMenu, h));
        add(Lrn("Menu up", "MenuUp", &c.btnUp, h));
        add(Lrn("Menu down", "MenuDown", &c.btnDown, h));
        add(Lrn("Menu left", "MenuLeft", &c.btnLeft, h));
        add(Lrn("Menu right", "MenuRight", &c.btnRight, h));
        add(Lrn("Menu select", "MenuSelect", &c.btnSelect, h));
        add(Lrn("Menu back", "MenuBack", &c.btnBack, h));
        add(P("Cruise and assist buttons", BUTTONS2, "Cruise on/off, + and -, and buttons that switch ABS, TCS, ESC "
              "and LSD or cycle them (ikt)."));
        add(P("Car buttons", BUTTONS3, "Horn, lights, look and camera buttons, the radio, indicators that cancel after a "
              "turn, and the controller's rumble (ikt)."));
        add(P("H-pattern buttons", HPATTERN, "A wheel button for each gear and reverse, for H-pattern shifting."));
        add(P("P / R / N / D buttons", AUTOSEL, "Wheel buttons for P, R, N and D in ikt's automatic."));
        add(Note("Indicators: 21 / 34 (the app's)", "The app gives the indicator buttons (21, 34) and the paddles (13, "
                 "14) their own jobs; a button set here does its job too."));
        break;
    }
    case BUTTONS3:
        add(Lrn("Horn (hold)", "Horn", &c.btnHorn, "Hold for the horn. Enter, then press the wheel button. Left "
                "clears it."));
        add(Lrn("Lights", "Lights", &c.btnLights, "Switches the headlights, as the game's lights button. Enter, then "
                "press the wheel button. Left clears it."));
        add(Lrn("High beam", "HighBeam", &c.btnHighBeam, "Toggles full and low beam (from off or auto, the first press "
                "gives full beam). Enter, then press the wheel button. Left clears it."));
        add(B("Wipers follow the rain", "buttons", "WipersAuto", &c.wipersAuto, "On: the game runs the wipers when it "
              "rains, as without MozaVI, until you press a wiper button: then they are by hand in that car. Off: by "
              "hand, with the two buttons below; they start off in each car. On by default."));
        add(Lrn("Wipers on / off", "Wipers", &c.btnWipers, "Switches the wipers on and off (with the rain setting on, the first press takes them over in that car) "
                "(off keeps them parked in rain). Enter, then press the wheel button. Left clears it."));
        add(Lrn("Wiper speed", "WiperSpeed", &c.btnWiperSpeed, "Steps intermittent, slow, "
                "fast, and switches them on. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Look back (hold)", "LookBack", &c.btnLookBack, "Hold to look behind. Enter, then press the wheel "
                "button. Left clears it."));
        add(Lrn("Look left (hold)", "LookLeft", &c.btnLookLeft, "Hold to turn the camera left; with Look right too, "
                "look behind. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Look right (hold)", "LookRight", &c.btnLookRight, "Hold to turn the camera right; with Look left too, "
                "look behind. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Camera", "Camera", &c.btnCamera, "The next camera view. Enter, then press the wheel button. Left "
                "clears it."));
        add(Lrn("Radio next", "RadioNext", &c.btnRadioNext, "The next radio station. Enter, then press the wheel "
                "button. Left clears it."));
        add(Lrn("Radio previous", "RadioPrev", &c.btnRadioPrev, "The previous radio station. Enter, then press the "
                "wheel button. Left clears it."));
        add(Lrn("Phone / phone up", "Phone", &c.btnPhone, "Takes the phone out (the controller's d-pad up); while it is "
                "out, moves up in it. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Phone down", "PhoneDown", &c.btnPhoneDown, "Down in the phone (only while it is out). Enter, then "
                "press the wheel button. Left clears it."));
        add(Lrn("Phone left", "PhoneLeft", &c.btnPhoneLeft, "Left in the phone (only while it is out). Enter, then "
                "press the wheel button. Left clears it."));
        add(Lrn("Phone right", "PhoneRight", &c.btnPhoneRight, "Right in the phone (only while it is out). Enter, then "
                "press the wheel button. Left clears it."));
        add(Lrn("Phone select", "PhoneSelect", &c.btnPhoneSelect, "Select in the phone (only while it is out; the "
                "button's other function waits). Enter, then press the wheel button. Left clears it."));
        add(Lrn("Phone back", "PhoneBack", &c.btnPhoneBack, "Back in the phone, or puts it away (only while it is "
                "out). Enter, then press the wheel button. Left clears it."));
        add(Lrn("Xbox A (hold)", "PadA", &c.btnPadA, "Held as the controller's A too, always, beside the button's "
                "other function. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Xbox B (hold)", "PadB", &c.btnPadB, "Held as the controller's B too, always. Enter, then press the "
                "wheel button. Left clears it."));
        add(Lrn("Xbox X (hold)", "PadX", &c.btnPadX, "Held as the controller's X too, always (mash it to fight back "
                "while being pulled out). Enter, then press the wheel button. Left clears it."));
        add(Lrn("Drive-by aim (automatic)", "DriveByAim", &c.btnDriveByAim, "In the automatic: held as the "
                "controller's LB (aim) instead of a shift. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Drive-by fire (automatic)", "DriveByFire", &c.btnDriveByFire, "In the automatic: held as the "
                "controller's RB (fire) instead of a shift. Enter, then press the wheel button. Left clears it."));
        add(Lrn("Xbox LB (hold)", "PadLB", &c.btnPadLB, "Held as the controller's LB too, always (tap: gun out; "
                "hold: weapon wheel). Enter, then press the wheel button. Left clears it."));
        add(Lrn("Xbox RB (hold)", "PadRB", &c.btnPadRB, "Held as the controller's RB too, always. Enter, then press "
                "the wheel button. Left clears it."));
        add(Lrn("Xbox L3 + R3 (hold)", "PadSticks", &c.btnPadSticks, "Held as both of the controller's thumbsticks "
                "clicked, always (the game's slow motion). Enter, then press the wheel button. Left clears it."));
        add(Lrn("Xbox Y (hold)", "PadY", &c.btnPadY, "Held as the controller's Y too, always (the game's enter / exit). "
                "Enter, then press the wheel button. Left clears it."));
        add(C("Camera", "camera", "CameraMode", &c.cameraMode, kCamNames, kCamIni, kCamVals, 4,
              "Third person: the game's own view. First person everywhere: on foot and in every vehicle. First person "
              "driving: at the wheel of a car, bike or boat, third person while reversing (or not, with the last one). "
              "Switched by MozaVI itself (no F7); the Camera button steps through these. Keep VODKA's own first "
              "person option off."));
        add(C("Look back reversing (first person)", "camera", "ReverseLook", &c.reverseLook, kRevLookNames,
              kRevLookIni, kRevLookVals, 3,
              "In first person, reversing turns your head over a shoulder (the look stick held); the d-pad still "
              "turns the view. Right suits a left-hand-drive car."));
        add(B("Indicators cancel after a turn", "buttons", "IndicatorSelfCancel", &c.indicatorSelfCancel,
              "An indicator turns itself off once the wheel has turned and come back to the centre (ikt). The "
              "indicator buttons work as before. Off: it stays on until pressed again."));
        add(B("Stop controller rumble", "input", "StopPadShake", &c.stopPadShake,
              "Stops a connected controller rumbling while you drive with the wheel (ikt)."));
        add(Note("Keyboard keys: [keys] in MozaVI.ini", "A wheel button can type a keyboard key while held, e.g. "
                 "Button5=M in a [keys] section of MozaVI.ini (number as on the MOZA diagram). Insert reloads it."));
        break;
    case HPATTERN: {
        g_hModeRow = c.hPattern ? 1 : 0;
        Item mode = C("Manual shifting", "gearbox", "HPattern", &g_hModeRow, kHModeNames, kHModeIni, kHModeVals, 2,
                      "Sequential: the paddles. H-pattern: a wheel button per gear (rows below), as ikt's H-pattern; the "
                      "paddles then do not shift. Both paddles still switch to the automatic.");
        mode.after = [] { g_cfg.hPattern = g_hModeRow == 1, g_s.hSync = true; };
        add(mode);
        const char* h = "Enter, then press the wheel button (10 s). Left clears it.";
        add(B("Gear stays after letting go", "gearbox", "HPatternLatch", &c.hPatternLatch,
              "For push buttons that spring back: the gear stays, and its button again gives N. Off: as a real H "
              "shifter (ikt), letting a slot go is N."));
        add(B("Clutch needed to engage", "gearbox", "ClutchShiftH", &c.clutchShiftH,
              "A gear only goes in with the clutch in or the revs matched; otherwise it stays in N (ikt). With no clutch "
              "pedal (Automatic clutch) every shift goes in."));
        add(F("Rev match tolerance", "gearbox", "RPMTolerance", &c.rpmTolerance, 0.0f, 1.0f, 0.05f, 1,
              "How close the revs must be to what the gear needs, to go in without the clutch (ikt 20%)."));
        add(B("Stalling in H-pattern", "gearbox", "StallH", &c.stallH,
              "The engine can stall in H-pattern mode (ikt: on). Stalling on the Gearbox page is for sequential."));
        add(B("Shift clutch without a pedal", "gearbox", "HPatternClutch", &c.hPatternClutch,
              "No clutch pedal: a change between two gears runs the shift's own clutch, as a paddle shift. Off: "
              "instant, as ikt."));
        add(B("H keys with the wheel", "gearbox", "HPatternKeyboard", &c.hPatternKeyboard,
              "The keyboard's H keys also shift while you drive with the wheel (ikt). Needs Keyboard keys on."));
        add(Lrn("Reverse", "HReverse", &c.btnHReverse, h));
        static const char* const kLabel[10] = {"Gear 1", "Gear 2", "Gear 3", "Gear 4", "Gear 5",
                                               "Gear 6", "Gear 7", "Gear 8", "Gear 9", "Gear 10"};
        static const char* const kKey[10] = {"HGear1", "HGear2", "HGear3", "HGear4", "HGear5",
                                             "HGear6", "HGear7", "HGear8", "HGear9", "HGear10"};
        for (int i = 0; i < 10; ++i) add(Lrn(kLabel[i], kKey[i], &c.btnHGear[i], h));
        break;
    }
    case AUTOSEL:
        add(B("Use P / R / N / D buttons", "gearbox", "UseShifterForAuto", &c.useShifterForAuto,
              "In ikt's automatic the buttons below select the gear; the paddles keep working. P is N with the "
              "handbrake, R only under 18 km/h, D drives (ikt)."));
        add(B("Brake at a stop for R", "gearbox", "BrakeReverse", &c.brakeReverse,
              "With no stick selecting the gear: stopped, let the brake up and press it again for R (the brake then "
              "drives backwards); the accelerator goes back to 1st. As a controller."));
        add(B("P stays on", "gearbox", "AutoSelectLatch", &c.autoSelectLatch,
              "For push buttons: P stays until R, N, D or a paddle. Off: as ikt's selector, P only while held, and "
              "with no N button, letting P, R or D go gives N."));
        add(Lrn("P (park)", "AutoPark", &c.btnAutoPark, "Enter, then press the wheel button. Left clears it."));
        add(Lrn("R (reverse)", "AutoReverse", &c.btnAutoReverse, "Enter, then press the wheel button. Left clears it."));
        add(Lrn("N (neutral)", "AutoNeutral", &c.btnAutoNeutral, "Enter, then press the wheel button. Left clears it."));
        add(Lrn("D (drive)", "AutoDrive", &c.btnAutoDrive, "Enter, then press the wheel button. Left clears it."));
        add(Note("Needs ikt's automatic", "The buttons work in ikt's automatic only (Settings: ikt's automatic), not "
                 "in the game's gearbox."));
        break;
    case INPUTP:
        buildKbStatus();
        add(B("Keyboard keys", "keys", "Enable", &c.keysEnable,
              "ikt's keyboard keys: shift up / down, clutch, engine, MT on/off, shift mode, H-pattern, assists and "
              "cruise. Keys only work with the game window in front."));
        add(B("Detect the input", "input", "AutoDetect", &c.autoDetect,
              "ikt's input detection: the keyboard, a controller or the wheel drives, whichever throttle or brake you "
              "used last. With the keyboard or a controller the game steers and the wheel's force feedback stops. "
              "Off: the wheel always."));
        add(F("Wheel back on a turn", "input", "WheelWakeSteer", &c.wakeSteerDeg, 0.0f, 90.0f, 5.0f, 9,
              "With Detect the input: turning the rim this far takes the wheel back, as well as a pedal past half. "
              "Not ikt (pedals only): Off for ikt."));
        add(B("Wheel back on a button", "input", "WheelWakeButtons", &c.wakeButtons,
              "With Detect the input: any wheel button or paddle press takes the wheel back (a paddle also shifts). "
              "Not ikt: Off for ikt."));
        add(F("Wheel keeps priority", "input", "WheelPriorityMs", &c.wheelPriorityMs, 0.0f, 10000.0f, 500.0f, 7,
              "With Detect the input: after a wheel pedal, paddle or button (or with cruise on), the W / S keys don't "
              "take over for this long (nor the pad's triggers, with Pad needs its stick off). 0: ikt."));
        add(F("Controller hold to take over", "input", "PadHoldMs", &c.padHoldMs, 0.0f, 3000.0f, 100.0f, 7,
              "With Detect the input: while the wheel drives, the controller's stick or a trigger must be held this long "
              "before it counts, so a bumped controller leaves the car to the wheel. 0: at once (ikt)."));
        add(B("Pad needs its stick", "input", "PadNeedsStick", &c.padNeedsStick,
              "With Detect the input: while the wheel drives, a controller takes over only when its left stick steers "
              "too, so you can aim and shoot with it from the car. Off: a trigger alone, after Wheel keeps priority."));
        add(B("Stock game for pad / keys", "input", "OtherInputStock", &c.otherInputStock,
              "With Detect the input: the pad or keys drive the stock game (its gearbox and pedals); the wheel carries "
              "on in the game's gear. Not for the pad with Controller on, nor keys with Keyboard keys on. Off: ikt."));
        add(B("H keys with the wheel", "gearbox", "HPatternKeyboard", &c.hPatternKeyboard,
              "The keyboard's H keys also shift while you drive with the wheel (ikt). Needs Keyboard keys on."));
        add(Note(g_kbLine[0], "Set keys in MozaVI.ini [keys]: ShiftUp, ShiftDown, Clutch, Engine, Toggle, ToggleH, "
                 "Throttle, Brake, HR, H1..H10, HN, ToggleABS, ToggleESC, ToggleTCS, CycleAssists, ToggleCC, CCInc, "
                 "CCDec. 0 unbinds. Insert reloads."));
        add(Note(g_kbLine[1], "Key names: a letter or digit, F1..F24, LShift, LCtrl, Space, Backslash, RBracket... "
                 "Unset keys are ikt's defaults."));
        add(Note(g_kbLine[2], "Throttle and brake keys only switch the input to the keyboard (Detect the input) and "
                 "drive then."));
        add(P("Controller", CTRLP, "ikt's controller layer: shifting, clutch and engine on the pad, and ikt's pad "
              "steering with countersteer help. Off by default."));
        break;
    case CTRLP:
        buildPadStatus();
        add(B("Controller layer", "controller", "Enable", &c.ctrlEnable,
              "While a controller drives (detected as Detect the input does; this turns detection on): shifts, clutch, "
              "engine and more on its buttons, ikt's steering, a rumble on a stall, no wheel force feedback. The game "
              "also sees every button you press."));
        add(Note(g_padLine[0], "Set buttons in MozaVI.ini [controller]: ShiftUp, ShiftDown, Clutch, Engine, Toggle, "
                 "ToggleShift, CycleAssists, ToggleCC. Names: A, B, X, Y, DpadUp, LeftShoulder, LeftTrigger, "
                 "LeftThumbUp... none unbinds. Insert reloads."));
        add(Note(g_padLine[1], "Shifts act on a tap; MT on/off, shift mode, engine, assists and cruise when you let go "
                 "after a hold."));
        add(Note(g_padLine[2], "The clutch follows how far its stick or trigger is pushed."));
        add(F("Hold time", "controller", "HoldTimeMs", &c.ctrlHoldMs, 100.0f, 5000.0f, 50.0f, 7,
              "How long to hold a button for its hold action (ikt 250 ms)."));
        add(F("Tap time", "controller", "MaxTapTimeMs", &c.ctrlTapMs, 50.0f, 1000.0f, 10.0f, 7,
              "A shift button let go within this is a tap (ikt 200 ms). MozaVI reads the pad about 19 times a second."));
        add(F("Stick or trigger as a button", "controller", "TriggerValue", &c.ctrlTriggerValue, 0.25f, 1.0f, 0.05f, 1,
              "A trigger or stick direction bound as a button counts as pressed past this (ikt 75%)."));
        add(B("Engine button stops it too", "controller", "ToggleEngine", &c.ctrlToggleEngine,
              "Off (ikt): holding the engine button only starts the engine. On: it also stops it."));
        add(B("Stall rumble", "controller", "StallRumble", &c.ctrlStallRumble,
              "Shake the controller when the engine stalls (ikt)."));
        add(B("No wheel force feedback", "controller", "WheelFfbOff", &c.ctrlWheelFfbOff,
              "Let the wheel go while the controller or keyboard drives (ikt). Off: the wheel keeps its force feedback."));
        add(B("Ignore shifts on the phone", "controller", "IgnoreShiftsUI", &c.ctrlIgnoreShiftsUi,
              "The controller's shift buttons do nothing while the phone is out (ikt). The wheel paddles have their "
              "own setting on the Gameplay assists page."));
        add(B("Own stick deadzones", "controller", "CustomDeadzone", &c.ctrlCustomDz,
              "Use the deadzones below instead of XInput's own (ikt)."));
        add(F("Left stick deadzone", "controller", "DeadzoneLeftThumb", &c.ctrlDzLeft, 0.0f, 32767.0f, 250.0f, 8,
              "Own stick deadzones: of 32767 (XInput's is 7849)."));
        add(F("Right stick deadzone", "controller", "DeadzoneRightThumb", &c.ctrlDzRight, 0.0f, 32767.0f, 250.0f, 8,
              "Own stick deadzones: of 32767 (XInput's is 8689)."));
        add(C("Pad steering", "controller", "Steering", &c.ctrlSteer, kPadSteerNames, kPadSteerIni, kPadSteerVals, 2,
              "ikt: MozaVI steers from the left stick, smoothed, with less lock at speed and countersteer help (road "
              "vehicles). Game: the game steers as before."));
        add(F("Countersteer help", "controller", "CountersteerMult", &c.csMult, 0.0f, 2.0f, 0.05f, 2,
              "How much the wheels turn towards where the car is going, above 3 m/s (ikt x1.00; 0 off)."));
        add(F("Countersteer limit", "controller", "CountersteerLimit", &c.csLimit, 0.0f, 360.0f, 1.0f, 8,
              "The most countersteer it adds, in degrees (ikt 15)."));
        add(F("Steering reduction", "controller", "SteeringReduction", &c.csReduction, 0.0f, 2.0f, 0.01f, 1,
              "How much less the wheels turn at speed (ikt 90%; 0 none). Per car file."));
        add(B("No reduction on handbrake", "controller", "NoReductionHandbrake", &c.csNoReductionHb,
              "Full lock while the handbrake is held (ikt off)."));
        add(F("Steering multiplier", "controller", "SteeringMult", &c.csSteerMult, 0.01f, 2.0f, 0.01f, 2,
              "Scales the wheels' angle (ikt x1.00). Per car file."));
        add(F("Steering gamma", "controller", "Gamma", &c.csGamma, 0.01f, 5.0f, 0.05f, 0,
              "Above 1 the stick steers less near the centre, below 1 more (ikt 1.0)."));
        add(F("Steer time", "controller", "SteerTime", &c.csSteerTime, 0.000001f, 0.9f, 0.005f, 3,
              "How slowly the wheels follow the stick: the share still to go after a second (ikt 0.010)."));
        add(F("Centre time", "controller", "CenterTime", &c.csCenterTime, 0.000001f, 0.99f, 0.005f, 3,
              "The same for going back to centre when you let the stick go (ikt 0.010)."));
        add(Note("Hiding pad presses from the game: not yet", "A bound button also does what the game gives it "
                 "(ikt hides shift presses with DISABLE_CONTROL_ACTION; GTA VI needs larp's button claim first)."));
        break;
    case STEERP:
        buildSteerStatus();
        add(Note(g_steerLine, "The steering this car gets now: the rim's rotation, the soft lock for this vehicle type "
                              "and the wheels' angle at full steering."));
        add(C("Steering", "steering", "Mode", &c.steerMode, kSteerNames, kSteerIni, kSteerVals, 2,
              "Bridge.cs: GTAMOZA's steering, as before (50 deg wheel lock). ikt: ikt's soft lock: turning the rim by "
              "the soft lock below gives the car's full steering; no smoothing."));
        add(F("Soft lock: cars", "steering", "SoftLockCar", &c.softLockCar, 90.0f, 2880.0f, 30.0f, 6,
              "ikt mode: how far the rim turns, lock to lock, for a car's full steering (ikt 720)."));
        add(F("Soft lock: bikes", "steering", "SoftLockBike", &c.softLockBike, 90.0f, 2880.0f, 30.0f, 6,
              "ikt mode: the same on two wheels (ikt 180; 540 here: 180 is twitchy on a wide rim)."));
        add(F("Soft lock: boats", "steering", "SoftLockBoat", &c.softLockBoat, 90.0f, 2880.0f, 30.0f, 6,
              "ikt mode: the same for boats and anything else not on the road (ikt 360)."));
        add(F("Steering gamma", "steering", "Gamma", &c.steerGamma, 0.1f, 5.0f, 0.05f, 0,
              "ikt mode: above 1 the wheels turn less near the centre, below 1 more (ikt 1.0)."));
        add(F("Wheel lock", "steering", "AngleMax", &c.steerAngleMax, 0.0f, 80.0f, 1.0f, 6,
              "ikt mode: the wheels' angle at full steering. Auto: the car's own lock, as ikt (50 deg if it cannot be "
              "read)."));
        add(F("Steering multiplier", "steering", "SteeringMult", &c.steerMult, 0.1f, 2.0f, 0.01f, 2,
              "ikt mode: scales the wheels' angle (ikt 1.0). The wheels turn 80 deg at most."));
        add(F("Wheel rotation", "steering", "WheelRange", &c.wheelRange, 0.0f, 2700.0f, 30.0f, 6,
              "The rim's rotation, lock to lock. Auto: the MOZA setting the GTAMOZA app sends (900 without it, as "
              "ikt)."));
        add(F("Slower steering at speed", "steering", "SpeedSteer", &c.speedSteer, 0.0f, 0.7f, 0.05f, 2,
              "How much less the road wheels turn per degree of rim at highway speed (0.30: 30% less from 70 mph, "
              "easing in from 30 mph), as a real car's steering. 0: the same at every speed."));
        add(B("In-car wheel follows the rim", "steering", "WheelFollowsRim", &c.wheelFollowsRim,
              "The steering wheel inside the car turns with your rim, one to one (Wheel rotation lock to lock). Off: the "
              "game's own small turn."));
        add(F("Hands full turn at", "steering", "HandsFullTurn", &c.handsFullTurn, 0.0f, 1350.0f, 15.0f, 0,
              "The driver's hands follow your rim and reach their full lock at this many degrees each way; 135 matches the in-car wheel (the game's own full lock). 0: the "
              "game's own (they barely move)."));
        add(F("Steering anti-deadzone", "steering", "AntiDeadzone", &c.steerAdz, 0.0f, 0.9f, 0.05f, 1,
              "The least steering the game's control gets once the wheel moves (ikt 25%). The wheel angle MozaVI sets "
              "itself is not changed. 0%: as before."));
        add(B("Steer with the engine off", "steering", "EngineOffSteer", &c.engineOffSteer,
              "If the game stops turning the wheels (engine off), MozaVI sets their angle itself, as ikt. Not yet tried "
              "in GTA VI."));
        add(C("FFB model", "ffb", "Model", &c.ffbModel, kFfbNames, kFfbIni, kSteerVals, 2,
              "Bridge.cs: the GTAMOZA app's force feedback, as before. ikt: MozaVI also sends the tyre data ikt's force "
              "feedback uses, for an app that has ikt's model. The app can ask for it itself, so leave Bridge.cs if "
              "it does."));
        add(B("FFB tyre data at physics rate", "ffb", "FastPacket", &c.ffbFast,
              "With ikt's model: the wheels' tyre slip, side force, load and suspension also go to the app from every "
              "physics step (up to 125 a second), not only ~19 times a second, so the steering force follows the "
              "tyres without the lag that made it oscillate. On by default."));
        break;
    case VEHICLES:
        buildCarStatus();
        add(Note(g_carLine[0], "The car file in use. While one is, a per-car setting you change (here, assist buttons, "
                               "cruise + / -) is saved to it; all others to MozaVI.ini."));
        add(Note(g_carLine[1], "The model hash of the car you are in. A car file names it in [ID] ModelHash=0x..."));
        add(A("Save this car's settings", saveCarFile,
              "Writes every per-car setting as it is now, and the shift mode, to this car's file (made if the car has "
              "none: MozaVI-Vehicles, file 0x<model>.ini)."));
        add(A("New empty file for this car", newCarFile,
              "ikt's Create configuration: a file that lists nothing, so the car keeps MozaVI.ini's settings until you "
              "change one while in it."));
        add(A("Reload car files", reloadCarFiles, "Reads the MozaVI-Vehicles folder again, after editing or deleting "
              "files there."));
        add(Note("Folder: MozaVI-Vehicles", "Beside MozaVI.ini. A file lists only the settings it changes, under "
                 "MozaVI.ini's own sections and keys; the rest come from MozaVI.ini. Delete a file to stop using it."));
        for (int i = 0; i < g_carFileCount && i < 14; ++i)
            add(Note(g_carList[i], "A car file found. The first file, by name, that names a car's model is used."));
        break;
    }
    return n;
}

struct State {
    bool open = false;
    int page = MAIN, sel = 0;
    int stackPage[4] = {}, stackSel[4] = {}, depth = 0;
    int* learning = nullptr;      // a LEARN item waiting for a wheel button
    const char* learnKey = nullptr;
    uint64_t learnUntil = 0;
    uint32_t learnBase[kWheelButtons] = {};
} st;

void valueText(const Item& it, char* out, size_t n) {
    out[0] = 0;
    switch (it.type) {
    case BOOL: std::snprintf(out, n, "%s", *static_cast<bool*>(it.ptr) ? "On" : "Off"); break;
    case FLOAT: {
        const float v = *static_cast<float*>(it.ptr);
        if (it.fmt == 1) std::snprintf(out, n, "%.0f%%", v * 100);
        else if (it.fmt == 2) std::snprintf(out, n, "x%.2f", v);
        else if (it.fmt == 3) std::snprintf(out, n, "%.3f", v);
        else if (it.fmt == 7) std::snprintf(out, n, "%.0f ms", v);
        else if (it.fmt == 8) std::snprintf(out, n, "%.0f", v);
        else if (it.fmt == 6) {
            if (v <= 0.0f) std::snprintf(out, n, "Auto");
            else std::snprintf(out, n, "%.0f deg", v);
        }
        else if (it.fmt == 9) {  // degrees, 0 = Off
            if (v <= 0.0f) std::snprintf(out, n, "Off");
            else std::snprintf(out, n, "%.0f deg", v);
        }
        else if (it.fmt == 5) {
            const int u = g_hudLayout.speedUnit;
            std::snprintf(out, n, "%.0f %s", u == 2 ? v : u == 1 ? v / 0.44704f : v * 3.6f,
                          u == 2 ? "m/s" : u == 1 ? "mph" : "km/h");
        }
        else std::snprintf(out, n, "%.2f", v);
        break;
    }
    case CHOICE: {
        const int v = *static_cast<int*>(it.ptr);
        for (int k = 0; k < it.n; ++k)
            if (it.vals[k] == v) std::snprintf(out, n, "%s", it.names[k]);
        break;
    }
    case ACTION: std::snprintf(out, n, "Enter"); break;
    case LEARN: {
        const int v = *static_cast<int*>(it.ptr);
        if (st.learning == it.ptr) std::snprintf(out, n, "Press a button...");
        else if (v > 0) std::snprintf(out, n, "Button %d", v);
        else std::snprintf(out, n, "None");
        break;
    }
    default: break;
    }
}

void save(const Item& it) {
    char t[32] = {};
    switch (it.type) {
    case BOOL: std::snprintf(t, sizeof t, "%d", *static_cast<bool*>(it.ptr) ? 1 : 0); break;
    case FLOAT: std::snprintf(t, sizeof t, "%.4g", *static_cast<float*>(it.ptr)); break;
    case LEARN: std::snprintf(t, sizeof t, "%d", *static_cast<int*>(it.ptr)); break;
    case CHOICE: {
        const int v = *static_cast<int*>(it.ptr);
        for (int k = 0; k < it.n; ++k)
            if (it.vals[k] == v) std::snprintf(t, sizeof t, "%s", it.ini[k]);
        break;
    }
    default: return;
    }
    if (it.sec) {  // no section: a live row with nothing to save (the cruise Active row)
        // A per-car setting goes to the car file in use, if any (ikt: changes go to the active config).
        if (!writeSetting(it.sec, it.key, t)) logf("menu: could not save %s to %s", it.key, settingFileName(it.sec, it.key));
        else logf("menu: %s = %s (%s)", it.key, t, settingFileName(it.sec, it.key));
    }
    if (it.hud) hudSetLayout(g_hudLayout);
    if (it.after) it.after();
}

void change(const Item& it, int dir) {
    switch (it.type) {
    case BOOL: *static_cast<bool*>(it.ptr) = !*static_cast<bool*>(it.ptr); break;
    case FLOAT: {
        float& v = *static_cast<float*>(it.ptr);
        v = clampf(std::round((v + dir * it.step) / it.step) * it.step, it.lo, it.hi);
        // CoastDownshiftRPM is on the 0.2 (idle) .. 1.0 scale, so a value between off (0) and just above idle would
        // look on but never act: step straight between 0 and 25%.
        if (it.ptr == &g_cfg.coastDownshiftRpm && v > 0.0f && v < 0.25f) v = dir > 0 ? 0.25f : 0.0f;
        // WheelRange: 0 is Auto (the app's), and under 90 deg is not a rim: step straight between the two.
        if (it.ptr == &g_cfg.wheelRange && v > 0.0f && v < 90.0f) v = dir > 0 ? 90.0f : 0.0f;
        break;
    }
    case CHOICE: {
        int& v = *static_cast<int*>(it.ptr);
        int k = 0;
        while (k < it.n && it.vals[k] != v) ++k;
        v = it.vals[((k < it.n ? k : 0) + dir + it.n) % it.n];
        break;
    }
    case LEARN:
        if (dir < 0) { *static_cast<int*>(it.ptr) = 0; break; }  // left clears
        st.learning = static_cast<int*>(it.ptr), st.learnKey = it.key, st.learnUntil = nowMs() + 10000;
        std::memcpy(st.learnBase, g_in.press, sizeof st.learnBase);
        return;  // saved once a button is pressed
    default: return;
    }
    save(it);
}

void publish() {
    MenuView m;
    m.open = st.open;
    m.x = g_menuX, m.y = g_menuY;
    if (st.open) {
        Item items[28];
        const int n = itemsOf(st.page, items);
        std::snprintf(m.title, sizeof m.title, "MozaVI");
        // A car file in use (ikt's "CFG: [name]" subtitle): per-car settings changed now are saved to it.
        if (g_carActive >= 0)
            std::snprintf(m.page, sizeof m.page, "%s  \xC2\xB7  car file %s", st.page == MAIN ? "Settings" : kPageName[st.page],
                          g_carFiles[g_carActive].name);
        else
            std::snprintf(m.page, sizeof m.page, "%s", st.page == MAIN ? "Settings  \xC2\xB7  saved to MozaVI.ini" : kPageName[st.page]);
        m.count = n, m.sel = st.sel;
        for (int i = 0; i < n; ++i) {
            std::snprintf(m.rows[i].label, sizeof m.rows[i].label, "%s", items[i].label);
            valueText(items[i], m.rows[i].value, sizeof m.rows[i].value);
            m.rows[i].kind = items[i].type == PAGE ? 1 : items[i].type == NOTE ? 3 : items[i].type == LEARN || items[i].type == ACTION ? 2 : 0;
        }
        if (st.sel < n) std::snprintf(m.help, sizeof m.help, "%s", items[st.sel].help);
        char open[16], back[16], pad[24];
        ::keyName(g_menuKey, open, sizeof open), ::keyName(g_backKey, back, sizeof back);
        padName(g_padOpen, pad, sizeof pad);
        if (g_padEnable && g_padOpen)
            std::snprintf(m.keys, sizeof m.keys,
                          "\xE2\x86\x91\xE2\x86\x93 select  \xE2\x86\x90\xE2\x86\x92 change  Enter/A open  %s/B back  %s/%s close",
                          back, open, pad);
        else if (g_padEnable)
            std::snprintf(m.keys, sizeof m.keys,
                          "\xE2\x86\x91\xE2\x86\x93 select  \xE2\x86\x90\xE2\x86\x92 change  Enter/A open  %s/B back  %s close",
                          back, open);
        else
            std::snprintf(m.keys, sizeof m.keys,
                          "\xE2\x86\x91\xE2\x86\x93 select   \xE2\x86\x90\xE2\x86\x92 change   Enter open   %s back   %s close", back,
                          open);
    }
    hudSetMenu(m);
}

void handleKey(UINT key) {
    if (key == 0xFFFF) {  // the menu key
        st.open = !st.open;
        if (st.open) st.page = MAIN, st.sel = 3, st.depth = 0;  // 3: the first row after the status rows
        st.learning = nullptr;
        g_menuOpen.store(st.open);
        return;
    }
    if (!st.open) return;
    if (st.learning) {  // waiting for a wheel button: back (BackKey, B, Numpad0) cancels
        if (key == VK_BACK || key == VK_NUMPAD0) st.learning = nullptr;
        return;
    }
    Item items[28];
    const int n = itemsOf(st.page, items);
    if (n == 0) return;
    st.sel = std::clamp(st.sel, 0, n - 1);
    const Item& it = items[st.sel];
    const bool up = key == VK_UP || key == VK_NUMPAD8, down = key == VK_DOWN || key == VK_NUMPAD2;
    const bool left = key == VK_LEFT || key == VK_NUMPAD4, right = key == VK_RIGHT || key == VK_NUMPAD6;
    const bool enter = key == VK_RETURN || key == VK_NUMPAD5, back = key == VK_BACK || key == VK_NUMPAD0;
    if (up) st.sel = (st.sel + n - 1) % n;
    else if (down) st.sel = (st.sel + 1) % n;
    else if (it.type == PAGE && (enter || right)) {
        if (st.depth < 4) st.stackPage[st.depth] = st.page, st.stackSel[st.depth] = st.sel, ++st.depth;
        st.page = it.page, st.sel = 0;
    } else if (back || (left && it.type == PAGE)) {
        if (st.depth > 0) --st.depth, st.page = st.stackPage[st.depth], st.sel = st.stackSel[st.depth];
        else st.open = false, g_menuOpen.store(false);
    } else if (it.type == LEARN && (enter || left)) {
        change(it, left ? -1 : 1);
        if (left) save(it);
    } else if (it.type == ACTION) {
        if ((enter || right) && it.after) it.after();
    } else if (it.type != LEARN && it.type != NOTE && (left || right || (enter && it.type != FLOAT))) {
        change(it, left ? -1 : 1);
    }
}

// larp's trainer page (LARP_TRAINER=1, larp's gameinput.rs menu_share, from Z-ROX): larp publishes the host pads'
// buttons there (SDL / PlayStation pads too), and while a mod menu says it is open (with a heartbeat that moves at
// least once a second) larp holds the D-pad, A, B, LB and RB back from the game. Without the switch: no page.
namespace larpPage {
struct Page {
    volatile LONG magic, version, buttons, menuOpen, heartbeat;
};
constexpr uintptr_t kAddress = 0x5A524F580000ull;
constexpr LONG kMagic = 0x5A524F58;  // "ZROX"
bool g_said = false;  // we set menuOpen = 1

Page* page() {
    static Page* p = nullptr;
    static uint64_t nextLook = 0;
    if (p) return p;
    const uint64_t now = nowMs();
    if (now < nextLook) return nullptr;
    nextLook = now + 2000;
    MEMORY_BASIC_INFORMATION mi{};
    if (VirtualQuery(reinterpret_cast<void*>(kAddress), &mi, sizeof mi) != sizeof mi || mi.State != MEM_COMMIT ||
        mi.Protect != PAGE_READWRITE)
        return nullptr;
    Page* q = reinterpret_cast<Page*>(kAddress);
    if (q->magic != kMagic) return nullptr;
    logf("larp trainer page found: the controller's menu buttons are held from the game while the menu is open");
    return p = q;
}

// larp's button bits -> XInput's.
WORD buttons() {
    Page* p = page();
    if (!p) return 0;
    const unsigned v = static_cast<unsigned>(p->buttons);
    static constexpr struct { unsigned larp; WORD xi; } kMap[] = {
        {0x1, XINPUT_GAMEPAD_START}, {0x2, XINPUT_GAMEPAD_BACK}, {0x4, XINPUT_GAMEPAD_A}, {0x8, XINPUT_GAMEPAD_B},
        {0x10, XINPUT_GAMEPAD_X}, {0x20, XINPUT_GAMEPAD_Y}, {0x40, XINPUT_GAMEPAD_DPAD_UP},
        {0x80, XINPUT_GAMEPAD_DPAD_DOWN}, {0x100, XINPUT_GAMEPAD_DPAD_LEFT}, {0x200, XINPUT_GAMEPAD_DPAD_RIGHT},
        {0x400, XINPUT_GAMEPAD_LEFT_SHOULDER}, {0x800, XINPUT_GAMEPAD_RIGHT_SHOULDER}};
    WORD m = 0;
    for (const auto& k : kMap)
        if (v & k.larp) m |= k.xi;
    return m;
}

// Every script tick: open -> menuOpen 1 and a new heartbeat; closed -> 0 (only if we set it).
void menuOpen(bool open) {
    Page* p = page();
    if (!p) return;
    if (open) {
        InterlockedIncrement(&p->heartbeat);
        if (!g_said) InterlockedExchange(&p->menuOpen, 1), g_said = true;
    } else if (g_said) {
        InterlockedExchange(&p->menuOpen, 0), g_said = false;
    }
}
}  // namespace larpPage

// The controller (XInput, read only: the game still sees it). PadOpen held 0.3 s opens or closes the menu; while
// it is open the d-pad moves and changes (held: repeats), A opens / selects, B goes back.
void padKeys(UINT* keys, int& nk) {
    if (!g_padEnable) return;
    static DWORD slot = 0;
    static uint64_t nextScan = 0;
    static WORD prev = 0;
    static uint64_t comboSince = 0, heldSince = 0, lastRepeat = 0;
    static bool comboDone = false;
    const uint64_t now = nowMs();
    XINPUT_STATE xs{};
    bool got = slot < XUSER_MAX_COUNT && xinGet(slot, &xs) == ERROR_SUCCESS;
    if (!got && now >= nextScan) {  // look for a controller in the other slots now and then (a missing one is slow)
        nextScan = now + 2000;
        slot = XUSER_MAX_COUNT;
        for (DWORD i = 0; i < XUSER_MAX_COUNT && !got; ++i)
            if (xinGet(i, &xs) == ERROR_SUCCESS) slot = i, got = true;
    }
    const WORD b = static_cast<WORD>((got ? xs.Gamepad.wButtons : 0) | larpPage::buttons());
    const auto push = [&](UINT k) { if (nk < 32) keys[nk++] = k; };
    if (g_padOpen && (b & g_padOpen) == g_padOpen) {
        if (!comboSince) comboSince = now;
        if (!comboDone && now - comboSince >= 300) push(0xFFFF), comboDone = true;
        prev = b;
        return;  // no navigation while the open buttons are held
    }
    comboSince = 0, comboDone = false;
    if (st.open || st.learning) {
        const WORD pressed = b & ~prev;
        constexpr WORD dpad = XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT |
                              XINPUT_GAMEPAD_DPAD_RIGHT;
        WORD fire = pressed;
        if (b & dpad) {  // held d-pad: repeat after 0.4 s, every 0.12 s
            if (pressed & dpad) heldSince = now, lastRepeat = now;
            else if (now - heldSince >= 400 && now - lastRepeat >= 120) fire |= b & dpad, lastRepeat = now;
        }
        if (fire & XINPUT_GAMEPAD_DPAD_UP) push(VK_UP);
        if (fire & XINPUT_GAMEPAD_DPAD_DOWN) push(VK_DOWN);
        if (fire & XINPUT_GAMEPAD_DPAD_LEFT) push(VK_LEFT);
        if (fire & XINPUT_GAMEPAD_DPAD_RIGHT) push(VK_RIGHT);
        if (pressed & XINPUT_GAMEPAD_A) push(VK_RETURN);
        if (pressed & XINPUT_GAMEPAD_B) push(VK_BACK);
    }
    prev = b;
}

// While the menu is open, the game's in-car actions that the d-pad / A / B / keys could also trigger (radio,
// weapons, lights, horn, camera, phone, map, exit...) are disabled. Throttle, brake and steering are not. Only on
// script ticks (about 18 a second), so a press can still slip through to the game now and then.
void blockGameControls() {
    static constexpr uint32_t kBlock[] = {
        0x22E0F7E7, 0x9785CE13, 0xF7FA2DDC, 0x0A94C4FF,  // VEH_NEXT/PREV_RADIO, _TRACK
        0x889A626F, 0x0C97BAC7, 0xF1301666, 0xDE54E22B,  // VEH_SELECT_NEXT/PREV_WEAPON, VEH_HEADLIGHT(_NEXT)
        0x63A0D258, 0x9959A6F0, 0xFEFAB9B4, 0x7F8D09B8,  // VEH_HORN, LOOK_BEHIND, VEH_EXIT, NEXT_CAMERA
        0x4CF871D0, 0xE31C6A41, 0x972F8D1E, 0x5B3690F2,  // PHONE, MAP, CHARACTER_WHEEL, VEH_DUCK
        0xB73BCA77, 0xF4330038, 0xD7CAFCEF, 0x5572F386,  // CONTEXT, VEH_ATTACK, VEH_AIM, VEH_CAR_ATTACK
        0x6777B840, 0x3E7CF9A4, 0xC7083798, 0x7B247722,  // VEH_CAR_AIM, VEH_ROOF, VEH_SHUFFLE, VEH_SMASH_WINDOW
        0xE3B41DAE, 0x09ADD391, 0xCF0B11DE, 0x0F39B3D4,  // VEH_RELOAD, VEH_TOGGLE_HOLSTER, EXPAND/SELECT_RADAR
        0xE2B557A3, 0x9E9C0EE4, 0x55B98C7D, 0xCEE12B50,  // OPEN_EMOTE_WHEEL, OPEN_PHOTO_MODE, QUICK_SWAP, SPECIAL
        0x580C4473, 0x31CBD5FD, 0xAA56B926};             // HUD_SPECIAL, VEH_CAR_BOOST, VEH_JUMP
    for (const uint32_t a : kBlock) vh::invoke<void>(N_DISABLE_CONTROL_ACTION, 0, a, false);
}

// The keys gathered since the last tick, the controller, and the wheel's menu buttons.
void tick() {
    UINT keys[32];
    int nk;
    {
        std::lock_guard<std::mutex> lock(g_keyLock);
        nk = g_nKeys, g_nKeys = 0;
        std::memcpy(keys, g_keys, sizeof g_keys);
    }
    // Wheel buttons (read every tick, so presses do not pile up while the menu is shut).
    static BtnSeen bMenu, bUp, bDown, bLeft, bRight, bSelect, bBack;
    const Config& c = g_cfg;
    const struct { int diagram; BtnSeen* seen; UINT key; } wheel[] = {
        {c.btnMenu, &bMenu, 0xFFFF}, {c.btnUp, &bUp, VK_UP}, {c.btnDown, &bDown, VK_DOWN}, {c.btnLeft, &bLeft, VK_LEFT},
        {c.btnRight, &bRight, VK_RIGHT}, {c.btnSelect, &bSelect, VK_RETURN}, {c.btnBack, &bBack, VK_BACK}};
    for (const auto& w : wheel) {
        const int k = newPresses(w.diagram, *w.seen);
        if (st.learning || (!st.open && w.key != 0xFFFF)) continue;
        for (int i = 0; i < k && nk < 32; ++i) keys[nk++] = w.key;
    }
    padKeys(keys, nk);
    bool changed = nk > 0;
    for (int k = 0; k < nk; ++k) handleKey(keys[k]);
    // (blockGameControls: ViceHook says DISABLE_CONTROL_ACTION is "not in this game build"; larp's page holds the pad.)
    if (st.learning) {  // the first wheel button pressed since Enter (not the shift paddles)
        for (int i = 0; i < kWheelButtons; ++i) {
            if (g_in.press[i] == st.learnBase[i] || i == 12 || i == 13) continue;
            *st.learning = i + 1;
            char t[8];
            std::snprintf(t, sizeof t, "%d", i + 1);
            WritePrivateProfileStringA("buttons", st.learnKey, t, g_iniPath);
            logf("menu: button %d -> %s", i + 1, st.learnKey);
            st.learning = nullptr, changed = true;
            break;
        }
        if (st.learning && nowMs() > st.learnUntil) st.learning = nullptr, changed = true;
    }
    if (changed || st.open) publish();  // while open, every tick: values can change outside the menu (review)
    larpPage::menuOpen(st.open && g_padEnable);
}

}  // namespace menu

// ---- the drive recorder ([debug] DriveLog=1): MozaVI-drive.csv beside the plugin, ~10 rows a second while driving.
// Pedals as the app sent them, what MozaVI injected, the gear and the automatic's pedal memory. A new file at load.
// g_driveLog: [debug] DriveLog (declared with the menu settings)
FILE* g_driveFile = nullptr;
long g_driveRows = 0;
// Switched off (the Developer page's Drive log row): the file is closed at once, so it can be read whole and opened,
// and switching on again starts a new recording (the old one kept as -drive.prev.csv). tick() calls this every tick.
void driveLogStop() {
    if (g_driveLog || !g_driveFile) return;
    std::fclose(g_driveFile), g_driveFile = nullptr, g_driveRows = 0;
    logf("drive log: off, file closed");
}
void driveLog(float speed, float rpm) {
    FILE*& f = g_driveFile;
    static uint64_t last = 0, start = 0;
    long& rows = g_driveRows;
    if (!g_driveLog || rows > 200000) return;  // about 5.5 h at 10 Hz, ~15 MB
    const uint64_t now = nowMs();
    if (now - last < 95) return;
    last = now;
    if (!f) {
        char path[MAX_PATH];
        std::snprintf(path, sizeof path, "%s", g_iniPath);
        if (char* dot = std::strrchr(path, '.')) strcpy_s(dot, path + sizeof path - dot, "-drive.csv");
        // The last recording is kept as -drive.prev.csv (a reload would otherwise overwrite it); shared for reading.
        char prev[MAX_PATH];
        std::snprintf(prev, sizeof prev, "%s", path);
        if (char* dot = std::strrchr(prev, '.')) strcpy_s(dot, prev + sizeof prev - dot, ".prev.csv");
        MoveFileExA(path, prev, MOVEFILE_REPLACE_EXISTING);
        f = _fsopen(path, "w", _SH_DENYWR);
        if (!f) { g_driveLog = false; return; }
        start = now;
        // engine_load, up_req, dn_req (plan 2.23): ikt's automatic in D, load against its upshift (load under it)
        // and downshift (load over it) thresholds; atcu_up / atcu_dn: ATCU's indexes (a shift past 1); skid_slip and
        // skid_limit: the skid measure against its threshold. Empty when the automatic did not run that tick.
        std::fputs("t_s,speed_kmh,gear,neutral,mode,rpm,throttle_pedal,brake_pedal,handbrake,accel_out,brake_out,"
                   "throttle_hang,shifting,stalled,engine_load,up_req,dn_req,atcu_up,atcu_dn,skid_slip,skid_limit\n", f);
    }
    char autoCols[96] = ",,,,,,,";  // the seven columns above, empty
    if (g_s.autoValid) {
        char up[16] = "", dn[16] = "";
        if (g_s.autoAtcu) std::snprintf(up, sizeof up, "%.3f", g_s.atcuUp), std::snprintf(dn, sizeof dn, "%.3f", g_s.atcuDn);
        std::snprintf(autoCols, sizeof autoCols, ",%.3f,%.3f,%.3f,%s,%s,%.2f,%.1f", g_s.autoLoad, g_s.autoUpReq,
                      g_s.autoDnReq, up, dn, g_s.skidSlip, g_s.skidLimit);
    }
    const int lock = g_lock.load();
    const uintptr_t gb = g_gearbox.load();
    const int first = gb ? rd<int>(gb + G_FIRST) : 1, rev = gb ? rd<int>(gb + G_REVERSE) : 0;
    const char* mode = !g_manual.load() ? "game" : g_ownAuto.load() ? "auto" : "manual";
    char gear[8];
    if (lock < 0) std::snprintf(gear, sizeof gear, "-");
    else if (lock == rev) std::snprintf(gear, sizeof gear, "R");
    else std::snprintf(gear, sizeof gear, "%d", lock - first + 1);
    std::fprintf(f, "%.2f,%.1f,%s,%d,%s,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d%s\n", (now - start) / 1000.0, speed * 3.6f,
                 gear, g_neutral.load() ? 1 : 0, mode, rpm, g_in.throttle, g_in.brake, handbrakeIn(), g_s.outAccel,
                 g_s.outBrake, g_s.throttleHang, g_shiftStart.load() ? 1 : 0, g_s.stalled ? 1 : 0, autoCols);
    if (++rows % 20 == 0) std::fflush(f);
}

// [debug] HudAuto: ikt's automatic debug readout (ikt shows load against the up / down thresholds, or ATCU's indexes,
// on its debug HUD), drawn below the surface readout while the automatic runs in D.
void showAutoReadout() {
    if (!g_hudAuto || !g_s.autoValid) return;
    char l[3][80];
    if (g_s.autoAtcu) {
        std::snprintf(l[0], sizeof l[0], "up index    %.2f  (shifts over 1.00)", g_s.atcuUp);
        std::snprintf(l[1], sizeof l[1], "down index  %.2f  (shifts over 1.00)", g_s.atcuDn);
    } else {
        std::snprintf(l[0], sizeof l[0], "load %.2f   up under %.2f   down over %.2f", g_s.autoLoad, g_s.autoUpReq,
                      g_s.autoDnReq);
        std::snprintf(l[1], sizeof l[1], "throttle memory %.2f", g_s.throttleHang);
    }
    std::snprintf(l[2], sizeof l[2], "skid %.1f / %.1f m/s%s", g_s.skidSlip, g_s.skidLimit,
                  g_s.skidSlip > g_s.skidLimit ? "  SKIDDING" : "");
    drawText(g_s.autoAtcu ? "MozaVI automatic: ATCU" : "MozaVI automatic: ikt load", 0.01f, 0.48f, 0.02f, 0xFFFF80FF, 0);
    for (int i = 0; i < 3; ++i) drawText(l[i], 0.01f, 0.51f + 0.03f * i, 0.02f, 0xFFFFFFFF, 0);
}

// ---- port plan batch 1 items 29, 32, 33, 35, 37, 38 ----------------------------------------------------------------

// [steering] IktDomains (ikt's vehicle domains, plan 5.32 / 8.33): the model's vehicle type, model info (entity
// +0x20) +0x1dc, read as the game's own IS_THIS_MODEL_A_BOAT / _A_TRAIN read it (gta6-modding-sdk build_consts:
// boats 9..11, trains 12 / 13; 1 plane and 5 helicopter from the flight controls the game gives them). Anything else
// counts as a road vehicle: cars, bikes, quads, and types 6 / 7, which the SDK calls a blimp (the game's own flying
// group) and the plan amphibious; with the generic accelerator control, as a road vehicle is the safe reading.
// Electric cars (2026-12-16, plan 1.24 / 8.35 / 9.22): the game's own test, the one the HUD uses for its isElectric
// field (hash 0xacface29, set at .text 0x1403894b4): bool fn(u32 model index) at 0x14542a040, called with the model
// info's (entity +0x20) dword +0x5c. It looks the model up in its archetype store, finds the model's vehicle metadata
// entry and reports whether that entry's tag list (count +0x54, array +0x58) holds tag 0xfa032743. Read-only; called
// once per car under SEH, after checking its first bytes. Not yet seen on an electric car in a drive.
constexpr uintptr_t RVA_IS_ELECTRIC = 0x542a040;
constexpr uint8_t kIsElectricPrologue[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0xE8};
bool callIsElectric(uintptr_t fn, uint32_t idx, bool* out) {
    __try {
        *out = reinterpret_cast<bool(__fastcall*)(uint32_t)>(fn)(idx);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// -1 unknown (not a vehicle model, the function differs, or the call faulted), else 0 / 1.
int modelIsElectric(uintptr_t vp) {
    int cached = -1;
    static const bool fnOk = [] {
        uint8_t got[sizeof kIsElectricPrologue] = {};
        const bool ok = copyGuarded(got, g_base + RVA_IS_ELECTRIC, sizeof got) &&
                        std::memcmp(got, kIsElectricPrologue, sizeof got) == 0;
        if (!ok) logf("electric test: the game's function differs from 1.0.2.1; electric cars not detected");
        return ok;
    }();
    const uintptr_t mi = vp ? rd<uintptr_t>(vp + 0x20) : 0;
    if (!fnOk || mi <= 0x10000 || (rd<uint8_t>(mi + 0x99) & 7) != 5) return cached;
    const uint32_t idx = rd<uint32_t>(mi + 0x5c);
    if ((idx & 0x3fffff) == 0x3fffff) return cached;
    bool e = false;
    if (!callIsElectric(g_base + RVA_IS_ELECTRIC, idx, &e)) {
        logf("electric test: faulted for model index %u; this car counts as not electric", idx);
        return cached;
    }
    cached = e ? 1 : 0;
    return cached;
}
// The player's car: cached per vehicle.
int vehIsElectric(uintptr_t vp) {
    static uintptr_t cachedFor = 0;
    static int cached = -1;
    if (vp != cachedFor) cachedFor = vp, cached = modelIsElectric(vp);
    return cached;
}
// Other cars ([debug] NpcInfo shows "ELECTRIC"): cached per model; the first electric one of each model is logged.
int npcIsElectric(uintptr_t vp, uint32_t model) {
    static uint32_t models[128] = {};
    static int8_t vals[128] = {};
    static int used = 0;
    for (int i = 0; i < used; ++i)
        if (models[i] == model) return vals[i];
    const int e = modelIsElectric(vp);
    if (e == 1) logf("electric test: model %08x is electric", model);
    if (used < 128 && e >= 0) models[used] = model, vals[used] = static_cast<int8_t>(e), ++used;
    return e;
}

const char* const kDomainName[] = {"road", "water", "air", "rail"};
int vehDomain(uintptr_t vp, uint32_t* typeOut) {
    const uintptr_t mi = rd<uintptr_t>(vp + 0x20);
    *typeOut = 0xffffffffu;
    if (mi <= 0x10000 || (rd<uint8_t>(mi + 0x99) & 7) != 5) return DOM_ROAD;  // not a vehicle model: as before
    const uint32_t t = rd<uint32_t>(mi + 0x1dc);
    *typeOut = t;
    if (t == 1 || t == 5) return DOM_AIR;
    if (t - 9u < 3u) return DOM_WATER;
    if ((t & ~1u) == 12u) return DOM_RAIL;
    return DOM_ROAD;
}

// [misc] PlayerCheck (ikt Util::PlayerAvailable): dead or dying, being arrested, or not playing. ikt also checks
// IS_PLAYER_CONTROL_ON and IS_CUTSCENE_PLAYING, which this build does not have; IS_PLAYER_PLAYING is the stand-in
// (false in a character switch or a scripted scene, as far as GTA V goes). A native missing here skips its test.
bool playerAvailable(const Ped& ped) {
    static const bool okDead = nativeOk(N_IS_PED_DEAD_OR_DYING, "player check (dead)");
    static const bool okArrest = nativeOk(N_IS_PLAYER_BEING_ARRESTED, "player check (arrest)");
    static const bool okPlaying =
        nativeOk(N_GET_PLAYER_INDEX, "player check (index)") && nativeOk(N_IS_PLAYER_PLAYING, "player check (playing)");
    if (okDead && vh::invoke<bool>(N_IS_PED_DEAD_OR_DYING, ped, true)) return false;
    if (okArrest && vh::invoke<bool>(N_IS_PLAYER_BEING_ARRESTED, ped, true)) return false;  // ikt: atArresting TRUE
    if (okPlaying && !vh::invoke<bool>(N_IS_PLAYER_PLAYING, vh::invoke<int>(N_GET_PLAYER_INDEX))) return false;
    return true;
}

// [misc] HidePlayerInFPV (ikt, plan 10.1): hidden while driving in the in-car first person camera; shown again as soon
// as that ends (another camera, out of the car, the option off). Only the ped MozaVI hid is shown again, and only once.
// A plugin reload (Insert) cannot show the ped from DllMain, so while MozaVI has the player hidden a process-wide mark
// (an environment variable, which outlives the DLL) says so; the next instance takes the hidden player over on its
// first tick with a ped and shows it again on the normal path (at once if the option is now off or the camera changed).
constexpr wchar_t kPlayerHiddenMark[] = L"MOZAVI_PLAYER_HIDDEN";
void hidePlayerFpv(const Ped& ped, bool driving) {
    static bool handoff = true;
    if (handoff && ped.valid()) {
        handoff = false;
        if (GetEnvironmentVariableW(kPlayerHiddenMark, nullptr, 0) > 0) {
            if (!g_s.playerHidden && nativeOk(N_SET_ENTITY_VISIBLE, "hide player (visible)")) {
                g_s.playerHidden = true, g_s.hiddenPed = ped;
                logf("player hidden by the MozaVI loaded before: taken over");
            } else {
                SetEnvironmentVariableW(kPlayerHiddenMark, nullptr);
            }
        }
    }
    bool want = false;
    if (g_cfg.hidePlayerInFpv && driving && ped.valid()) {
        static const bool ok = nativeOk(N_IS_CINEMATIC_FP_VEHICLE_CAM, "hide player (camera)") &&
                               nativeOk(N_SET_ENTITY_VISIBLE, "hide player (visible)") &&
                               nativeOk(N_IS_ENTITY_VISIBLE, "hide player (is visible)");
        want = ok && vh::invoke<bool>(N_IS_CINEMATIC_FP_VEHICLE_CAM);
    }
    if (want) {
        // ikt: only when visible, so a ped the game hid for its own reasons is not fought over.
        if (vh::invoke<bool>(N_IS_ENTITY_VISIBLE, ped)) vh::invoke<void>(N_SET_ENTITY_VISIBLE, ped, false);
        if (!g_s.playerHidden) {
            logf("player hidden (first person in the car)");
            SetEnvironmentVariableW(kPlayerHiddenMark, L"1");
        }
        g_s.playerHidden = true, g_s.hiddenPed = ped;
    } else if (g_s.playerHidden) {
        if (g_s.hiddenPed.valid()) vh::invoke<void>(N_SET_ENTITY_VISIBLE, g_s.hiddenPed, true);
        g_s.playerHidden = false, g_s.hiddenPed = Ped{};
        SetEnvironmentVariableW(kPlayerHiddenMark, nullptr);
        logf("player shown again");
    }
}

float speedInUnit(float ms, int unit) { return unit == 1 ? ms / 0.44704f : unit == 2 ? ms : ms * 3.6f; }
const char* unitName(int unit) { return unit == 1 ? "mph" : unit == 2 ? "m/s" : "km/h"; }

// [timers] (ikt ValueTimer): near LimA (within Tolerance) the timer starts over; the first time the speed then reaches
// LimB (rising: at or above it; LimB under LimA: at or below) it fires once, as a notice and a log line. Game time
// (GET_GAME_TIMER, stops in the pause menu, as ikt's GameTimer). Unlike ikt, a timer that never sat at LimA does not
// fire (ikt's counts from when it was made).
void speedTimers(float speedMs) {
    if (!g_cfg.timers) return;
    static const bool gameTimer = nativeOk(N_GET_GAME_TIMER, "timers (game timer)");
    const uint64_t now = gameTimer ? static_cast<uint32_t>(vh::invoke<int>(N_GET_GAME_TIMER)) : nowMs();
    for (int i = 0; i < g_timerCount; ++i) {
        const TimerParams& t = g_timers[i];
        const float v = speedInUnit(speedMs, t.unit);
        if (std::fabs(v - t.limA) <= t.tol) g_s.timerStart[i] = now ? now : 1, g_s.timerFired[i] = false;
        const bool reached = t.limA < t.limB ? v >= t.limB : v <= t.limB;
        if (reached && !g_s.timerFired[i] && g_s.timerStart[i]) {
            g_s.timerFired[i] = true;
            const uint64_t ms = now >= g_s.timerStart[i] ? now - g_s.timerStart[i] : 0;
            char msg[96];
            std::snprintf(msg, sizeof msg, "MozaVI timer: %g - %g %s: %llu.%03llu s", t.limA, t.limB, unitName(t.unit),
                          static_cast<unsigned long long>(ms / 1000), static_cast<unsigned long long>(ms % 1000));
            notify(NL_INFO, msg);
            logf("%s", msg + 8);
        }
    }
}

// [debug] GForce (ikt drawGForces): the acceleration with its centripetal part, from the change of the world velocity
// over the tick, put on the car's axes (ikt: lateral = -(right . dv), longitudinal forward . dv, vertical up . dv), in
// g (9.8). A box of GForceSize (its width shrunk by the window's aspect, as ikt) with 1 g grid lines; the dot moves a
// quarter of the box per g (the whole box is +-2 g, ikt), with ikt's 15-point trail and their mean in red.
void drawGForce(const float basis[3][4], const Vector3& wv, float dt) {
    if (!g_cfg.gforce) { g_s.gHavePrev = false, g_s.gTrailN = 0; return; }
    if (!g_s.gHavePrev || dt <= 0) { g_s.gPrevWv = wv, g_s.gHavePrev = true; return; }
    const Vector3 dv{wv.x - g_s.gPrevWv.x, wv.y - g_s.gPrevWv.y, wv.z - g_s.gPrevWv.z};
    g_s.gPrevWv = wv;
    const float gx = -dot3(basis[0], dv) / dt / 9.8f, gy = dot3(basis[1], dv) / dt / 9.8f;
    const float gz = dot3(basis[2], dv) / dt / 9.8f;
    const float cx = g_cfg.gforceX, cy = g_cfg.gforceY, szY = g_cfg.gforceSize;
    const float aspect = hudGameAspect();
    const float szX = szY / (aspect > 0.5f && aspect < 5.0f ? aspect : 16.0f / 9.0f);
    char line[32];
    std::snprintf(line, sizeof line, "LAT: %.2f g", gx);
    drawText(line, cx + 0.100f, cy - 0.075f, 0.025f, 0xFFFFFFFF, 0);
    std::snprintf(line, sizeof line, "LON: %.2f g", gy);
    drawText(line, cx + 0.100f, cy - 0.025f, 0.025f, 0xFFFFFFFF, 0);
    std::snprintf(line, sizeof line, "VERT: %.2f g", gz);
    drawText(line, cx + 0.100f, cy + 0.025f, 0.025f, 0xFFFFFFFF, 0);
    const float x0 = cx - szX / 2, y0 = cy - szY / 2;
    drawRect(x0, y0, szX, szY, 0x0000007F);
    drawRect(cx - 0.0005f, y0, 0.001f, szY, 0xFFFFFF7F);
    drawRect(x0, cy - 0.0005f, szX, 0.001f, 0xFFFFFF7F);
    for (const float k : {-0.25f, 0.25f}) {
        drawRect(cx + k * szX - 0.0005f, y0, 0.001f, szY, 0x7F7F7F7F);
        drawRect(x0, cy + k * szY - 0.0005f, szX, 0.001f, 0x7F7F7F7F);
    }
    const float ox = clampf(szX * 0.5f * gx * 0.5f, -szX / 2, szX / 2), oy = clampf(szY * 0.5f * gy * 0.5f, -szY / 2, szY / 2);
    g_s.gTrail[g_s.gTrailAt][0] = ox, g_s.gTrail[g_s.gTrailAt][1] = oy;
    g_s.gTrailAt = (g_s.gTrailAt + 1) % 15;
    if (g_s.gTrailN < 15) ++g_s.gTrailN;
    float sx = 0, sy = 0;
    for (int k = 0; k < g_s.gTrailN; ++k) {  // oldest first, fading in; the newest bigger
        const int at = (g_s.gTrailAt - g_s.gTrailN + k + 15) % 15;
        const float px = cx + g_s.gTrail[at][0], py = cy + g_s.gTrail[at][1];
        sx += px, sy += py;
        const bool last = k == g_s.gTrailN - 1;
        const float d = (last ? 0.025f : 0.015f);
        const uint32_t alpha = last ? 255u : static_cast<uint32_t>(64 + 160 * k / 15);
        drawRect(px - szX * d / 2, py - szY * d / 2, szX * d, szY * d, 0xFFFFFF00u | alpha);
    }
    const float mx = sx / g_s.gTrailN, my = sy / g_s.gTrailN;
    drawRect(mx - szX * 0.01f, my - szY * 0.01f, szX * 0.02f, szY * 0.02f, 0xFF0000FF);
}

// [debug] GearingInfo (ikt DisplayGearingInfo): each gear index's ratio and its top speed (at the limiter), the final
// drive, and the shift times (ikt shows the clutch rates and the shift durations). Same columns as ikt.
void drawGearing(uintptr_t gb, uintptr_t eng, float radius) {
    if (!g_cfg.gearingInfo || !gb || !eng) return;
    const int count = std::clamp(rd<int>(gb + G_COUNT), 0, 16);
    const int rev = rd<int>(gb + G_REVERSE), first = rd<int>(gb + G_FIRST);
    const uintptr_t ratios = rd<uintptr_t>(gb + G_RATIOS);
    const float topRad = rd<float>(eng + E_TOP);
    const int unit = g_hudLayout.speedUnit;
    char line[64];
    drawText("Ratios", 0.30f, 0.05f, 0.022f, 0xFFFF80FF, 0);
    std::snprintf(line, sizeof line, "Top speed (%s)", unitName(unit));
    drawText(line, 0.45f, 0.05f, 0.022f, 0xFFFF80FF, 0);
    for (int g = 0; g < count; ++g) {
        char name[8];
        if (g == rev) std::snprintf(name, sizeof name, "R");
        else if (g >= first) std::snprintf(name, sizeof name, "%d", g - first + 1);
        else std::snprintf(name, sizeof name, "i%d", g);
        std::snprintf(line, sizeof line, "%s: %.3f", name, ratios > 0x10000 ? rd<float>(ratios + 4 * g) : 0.0f);
        drawText(line, 0.30f, 0.08f + 0.025f * g, 0.02f, 0xFFFFFFFF, 0);
        std::snprintf(line, sizeof line, "%s: %.0f", name, speedInUnit(gearSpeedAt(gb, topRad, g, radius), unit));
        drawText(line, 0.45f, 0.08f + 0.025f * g, 0.02f, 0xFFFFFFFF, 0);
    }
    std::snprintf(line, sizeof line, "Final drive: %.3f", rd<float>(gb + 0x78));
    drawText(line, 0.60f, 0.050f, 0.02f, 0xFFFFFFFF, 0);
    std::snprintf(line, sizeof line, "Shift up: %d ms", shiftLenMs(gb, true));
    drawText(line, 0.60f, 0.075f, 0.02f, 0xFFFFFFFF, 0);
    std::snprintf(line, sizeof line, "Shift down: %d ms", shiftLenMs(gb, false));
    drawText(line, 0.60f, 0.100f, 0.02f, 0xFFFFFFFF, 0);
    // The handling reader (plan 9.16): what the times come from, the game's own shift timers, the steering lock.
    char more[96];
    std::snprintf(more, sizeof more, "Clutch rate %.2f, down x%.2f%s", g_hnd.clutchRate, g_hnd.downScale,
                  g_hnd.drvOwn ? " (car's own copy)" : "");
    drawText(more, 0.60f, 0.125f, 0.02f, 0xFFFFFFFF, 0);
    std::snprintf(more, sizeof more, "Game timers %.3f / %.3f%s, lock %.1f deg", g_hnd.gameUp, g_hnd.gameDown,
                  g_hnd.waitRevs ? ", waits for revs" : "", g_hnd.steerLock * 57.29578f);
    drawText(more, 0.60f, 0.150f, 0.02f, 0xFFFFFFFF, 0);
}

// [debug] AWDInfo (ikt AWD::Update's DisplayInfo text, plan 7.30): at the top centre as ikt (x 0.5, y 0): the
// transfer and the live front share, then the source; or why AWD does nothing on this car.
void drawAwdInfo() {
    if (!g_cfg.awdInfo) return;
    char l[4][48];
    if (!awdStatus(l)) {
        drawText(l[0], 0.5f, 0.0f, 0.02f, 0xFFFFFFFF, 0);
        return;
    }
    char line[64];
    std::snprintf(line, sizeof line, "AWD  T: %.2f  F: %.2f", g_awdRatio.load(std::memory_order_relaxed),
                  g_awdLive.load(std::memory_order_relaxed));
    drawText(line, 0.5f, 0.0f, 0.02f, 0xFFFFFFFF, 0);
    std::snprintf(line, sizeof line, "Src: %s",
                  kAwdSrcName[std::clamp(g_awdSrc.load(std::memory_order_relaxed), 0, 4)]);
    drawText(line, 0.5f, 0.022f, 0.02f, 0xFFFFFFFF, 0);
}

// [debug] WheelInfo (ikt DisplayWheelInfo, here as a table rather than over each wheel): driven / steered, surface
// speed, slip, load, compression and ground per wheel, and ikt's speed estimates (plan 9.13). No brake pressure:
// GTA VI's per-wheel brake is only known inside the brake pass.
void drawWheelInfo(const uintptr_t* wheels, int nw, const float* surf) {
    if (!g_cfg.wheelInfo || nw <= 0) return;
    char line[128];
    const int unit = g_hudLayout.speedUnit;
    std::snprintf(line, sizeof line, "non-locked %.1f %s   estimated %.1f %s%s", speedInUnit(g_s.nonLockSpeed, unit),
                  unitName(unit), speedInUnit(g_s.estSpeed, unit), unitName(unit), g_s.estUsed ? " (from the body)" : "");
    drawText(line, 0.60f, 0.175f, 0.02f, 0xFFFF80FF, 0);
    for (int i = 0; i < nw; ++i) {
        const uint64_t fl = rd<uint64_t>(wheels[i] + W_FLAGS);
        std::snprintf(line, sizeof line, "[%d] %s %s  %5.1f m/s  slip %5.2f  load %5.0f N  comp %.3f  %s", i,
                      (fl & 0x10) ? "drive" : "-----", (fl & 8) ? "steer" : "-----", surf[i],
                      rd<float>(wheels[i] + W_SLIP), rd<float>(wheels[i] + W_LOAD), rd<float>(wheels[i] + W_COMPRESSION),
                      rd<uint32_t>(wheels[i] + W_CONTACT) ? "ground" : "air");
        drawText(line, 0.60f, 0.20f + 0.025f * i, 0.02f, 0xFFFFFFFF, 0);
    }
}

// [debug] NpcInfo (ikt showNPCsInfo / showNPCInfo, plan 7.25): text over the nearest other vehicles within
// NpcInfoRange, up to kNpcInfoMax: the model (its car file's name when one lists it, and the model hash), the speed in
// the HUD's unit, and the gear as ikt ([gear/top gear], R, N) with ikt's rpm (0.2 idle .. 1.0 limiter, white to orange
// as ikt) and the engine speed in rpm. Gear and rpm only while the drivetrain hook sees the car (parked cars the
// physics does not step show none). Differences from ikt: ikt also shows its own NPC gearbox's throttle, brake, steer
// and load (MozaVI has no NPC gearbox, 7.22, and no NPC pedal reads), and it picks cars in a 15 deg cone ahead of the
// player's car (behind with look-back); here a car counts when its roof is on screen, so it works on foot and in any
// camera. As ikt, the player's own car is skipped while the player drives it, and the text fades with distance (here
// over the last quarter of the range).
// Kept cheap: the vehicle list (GET_PED_NEARBY_VEHICLES) is asked for once a second; each frame reads only the listed
// cars' positions; the hook notes engines only while this is on.
// Open question (not yet tried in GTA VI): the native allocates a new script array on every call and writes its
// address into a C++ local here, which no script owns; how (or whether) the game frees such an array is not known
// (its allocator's release path has not been found). If it is never freed, every refresh leaks one small array (16
// bytes a nearby car) while the overlay is on: hence one refresh a second, and the arrays' addresses are logged
// (first call, then after about 1, 10 and 60 minutes on) so a growing heap shows in the log on the first test.
constexpr int kNpcInfoMax = 8, kNpcListMax = 32;
constexpr uint64_t kNpcListRefreshMs = 1000;
struct NpcList {
    Vehicle v[kNpcListMax];
    int n = 0;
    uint64_t at = 0;  // GetTickCount64 ms of the last refresh
    uint32_t calls = 0;  // refreshes so far (for the address log)
    bool warned = false;
} g_npcList;

void npcListRefresh(const Ped& ped) {
    g_npcList.n = 0;
    uint64_t cell = 0;  // the native writes the new array's address here
    vh::invoke<void>(N_GET_PED_NEARBY_VEHICLES, ped, &cell);
    const uint32_t call = ++g_npcList.calls;
    if (call == 1 || call == 60 || call == 600 || call == 3600)
        logf("npc info: nearby vehicles array #%u at 0x%llX (each call allocates one; see if they keep climbing)", call,
             static_cast<unsigned long long>(cell));
    if (cell <= 0x10000) return;
    const uint32_t count = rd<uint32_t>(cell + 0x8), size = rd<uint32_t>(cell + 0x10);
    const uint8_t flags = rd<uint8_t>(cell + 0x14);
    if (size != sizeof(Entity) || (flags & 1) || count > 4096) {  // not the layout read from the exe: off
        if (!g_npcList.warned)
            logf("npc info: nearby vehicles array not as expected (count %u, element size %u, flags 0x%02X); no list",
                 count, size, flags);
        g_npcList.warned = true;
        return;
    }
    const int n = count < static_cast<uint32_t>(kNpcListMax) ? static_cast<int>(count) : kNpcListMax;
    for (int i = 0; i < n; ++i) {
        Entity e;
        if (copyGuarded(&e, cell + 0x28 + static_cast<uintptr_t>(i) * sizeof(Entity), sizeof e) && e.valid())
            g_npcList.v[g_npcList.n++] = e;
    }
}

// ownVp: the vehicle the player is in (0 on foot).
// The game's material table ([0x14a9b33c0]: +0x18 count, +0x1c stride, +0x20 entries): each entry +0x18 points at the
// material's name, and its ID is the game's hash of that name (0x4fc21d0: lower case, quotes skipped, as joaat). Found
// 2026-12-16 reading the probe native; the names come from the game's data at run time (none are in the exe).
// Checked once a session against materials.h: when they differ (a game update) the game's table is written to
// MozaVI-materials.csv beside the plugin (index, ID, name, MozaVI's type), for tools/materials_h.py to remake it from.
int checkMaterials() {
    static int done = 0;
    if (done) return done;
    const uintptr_t tbl = rd<uintptr_t>(g_base + 0xa9b33c0);
    const uint32_t count = tbl ? rd<uint32_t>(tbl + 0x18) : 0, stride = tbl ? rd<uint32_t>(tbl + 0x1c) : 0;
    const uintptr_t ents = tbl ? rd<uintptr_t>(tbl + 0x20) : 0;
    if (!ents || count == 0 || count > 4096 || stride < 0x20 || stride > 0x1000) return 0;  // not loaded yet
    struct Row {
        uint32_t h;
        char name[96];
    };
    std::vector<Row> rows(count);
    int differ = count != sizeof kMaterials / sizeof kMaterials[0];
    for (uint32_t i = 0; i < count; ++i) {
        const uintptr_t np = rd<uintptr_t>(ents + static_cast<uintptr_t>(i) * stride + 0x18);
        char name[96] = {};
        if (np) copyGuarded(name, np, sizeof name - 1);
        name[sizeof name - 1] = 0;
        uint32_t h = 0;
        for (const char* c = name; *c; ++c) {
            if (*c == '"') continue;
            h += static_cast<uint8_t>(std::tolower(static_cast<unsigned char>(*c)));
            h += h << 10;
            h ^= h >> 6;
        }
        h += h << 3;
        h ^= h >> 11;
        h += h << 15;
        rows[i].h = h;
        std::memcpy(rows[i].name, name, sizeof name);
        const Material* m = findMaterial(h);
        differ += !m || std::strcmp(m->name, name) != 0;
    }
    done = 1;
    if (!differ) return logf("material table: the game's %u materials match materials.h", count), done;
    char path[MAX_PATH];
    std::snprintf(path, sizeof path, "%s", g_iniPath);
    if (char* dot = std::strrchr(path, '.')) strcpy_s(dot, path + sizeof path - dot, "-materials.csv");
    FILE* f = _fsopen(path, "w", _SH_DENYWR);
    logf("material table: the game's %u materials differ from materials.h (%d differences): %s %s", count, differ,
         f ? "written to" : "could not write", path);
    if (!f) return done;
    std::fprintf(f, "index,id,name,class\n");
    for (uint32_t i = 0; i < count; ++i) {
        const char* k = knownSurface(rows[i].h);
        std::fprintf(f, "%u,%08x,%s,%s\n", i, rows[i].h, rows[i].name, k ? k : "");
    }
    std::fclose(f);
    return done;
}


// [debug] SurfaceLabels: a grid of 3 m cells around the player, each probed straight down (map and objects, as the
// lane probes), re-probed every 3 s, at most 10 new probes a frame and 30 waiting; the cells sit in a ring buffer by
// world cell, so they keep their result as the player moves. Each hit is labelled where it hit.
void drawSurfaceLabels(const Ped& ped, const Vehicle& veh) {
    constexpr int kR = 4, kN = 2 * kR + 1;
    constexpr float kCell = 3.0f, kRange = 14.0f;
    struct Cell {
        int cx = 0x7fffffff, cy = 0;
        int probe = 0, hit = 0;
        bool done = false;
        uint32_t mat = 0;
        Vector3 at{};
        uint64_t when = 0;
    };
    static Cell cells[kN * kN];
    static bool used = false;  // probes may be out: read them even once switched off, so none are left behind
    const bool on = g_cfg.surfaceLabels && ped.valid();
    if (!on && !used) return;
    used = true;
    static const bool ok = nativeOk(N_START_SHAPE_TEST_LOS_PROBE, "surface labels") &&
                           nativeOk(N_GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL, "surface labels") &&
                           nativeOk(N_GET_SCREEN_COORD_FROM_WORLD_COORD, "surface labels (world to screen)");
    if (!ok) return;
    const uint64_t now = GetTickCount64();
    const Vector3 me = on ? vh::invoke<Vector3>(N_GET_ENTITY_COORDS, ped, true) : Vector3{};
    const Entity ignore = veh.valid() ? static_cast<Entity>(veh) : static_cast<Entity>(ped);
    const int pcx = static_cast<int>(std::floor(me.x / kCell)), pcy = static_cast<int>(std::floor(me.y / kCell));
    // Results of last frame's probes.
    int waiting = 0;
    for (Cell& c : cells) {
        if (!c.probe) continue;
        uint64_t hit = 0, mat = 0;
        alignas(16) Vector3 end{}, normal{};  // the game stores them with vmovaps: 16-byte aligned or it faults
        Entity what{};
        nativeInit(N_GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL);
        nativePush64(static_cast<uint64_t>(c.probe));
        nativePush64(reinterpret_cast<uint64_t>(&hit));
        nativePush64(reinterpret_cast<uint64_t>(&end));
        nativePush64(reinterpret_cast<uint64_t>(&normal));
        nativePush64(reinterpret_cast<uint64_t>(&mat));
        nativePush64(reinterpret_cast<uint64_t>(&what));
        const int status = static_cast<int>(nativeCall()[0]);
        if (status == 2) {
            c.hit = static_cast<int>(hit & 1), c.mat = static_cast<uint32_t>(mat), c.at = end, c.done = true;
            c.when = now, c.probe = 0;
        } else if (status == 0) {
            c.probe = 0;
        } else {
            ++waiting;
        }
    }
    if (!on) {
        if (!waiting) used = false;
        for (Cell& c : cells) c.done = false;
        return;
    }
    // New probes, nearest cells first (rings outwards).
    int started = 0;
    for (int ring = 0; ring <= kR; ++ring)
        for (int dx = -ring; dx <= ring; ++dx)
            for (int dy = -ring; dy <= ring; ++dy) {
                if (std::max(std::abs(dx), std::abs(dy)) != ring) continue;
                const int cx = pcx + dx, cy = pcy + dy;
                Cell& c = cells[((cx % kN + kN) % kN) * kN + (cy % kN + kN) % kN];
                if (c.cx != cx || c.cy != cy) {
                    if (c.probe) continue;  // the old cell's probe still out: next frame
                    c.cx = cx, c.cy = cy, c.done = false, c.hit = 0;
                }
                if (c.probe || (c.done && now - c.when < 3000) || started >= 10 || waiting + started >= 30) continue;
                const Vector3 a{(cx + 0.5f) * kCell, (cy + 0.5f) * kCell, me.z + 6.0f};
                const Vector3 b{a.x, a.y, me.z - 12.0f};
                c.probe = vh::invoke<int>(N_START_SHAPE_TEST_LOS_PROBE, a, b, 1 | 16, ignore, 7);
                if (c.probe) ++started;
            }
    // Labels.
    if (!g_cfg.surfaceLabels) return;
    for (const Cell& c : cells) {
        if (!c.done || !c.hit || std::abs(c.cx - pcx) > kR || std::abs(c.cy - pcy) > kR) continue;
        const float dx = c.at.x - me.x, dy = c.at.y - me.y, d = std::sqrt(dx * dx + dy * dy);
        if (d > kRange) continue;
        Vector3 at = c.at;
        at.z += 0.15f;
        float sx = -1, sy = -1;
        if (!vh::invoke<bool>(N_GET_SCREEN_COORD_FROM_WORLD_COORD, at, &sx, &sy) || sx < 0 || sy < 0) continue;
        const char* k = knownSurface(c.mat);
        const char* nm = materialName(c.mat);
        char t[48];
        uint32_t rgb = 0xFF4040u;
        if (nm) {
            std::snprintf(t, sizeof t, "%s", nm);  // its real name, coloured by the GTAMOZA type it is sent as
            rgb = !k ? 0xA8A8A8u : !std::strcmp(k, "grass") ? 0x50E050u : !std::strcmp(k, "dirt") ? 0xC08850u
                  : !std::strcmp(k, "sand") ? 0xF0E070u : 0xFFFFFFu;
        } else {
            std::snprintf(t, sizeof t, "?%08x", c.mat);
            surfaceName(c.mat, 1);  // logs it once ("unknown material 0x...")
        }
        const float fade = d < 0.7f * kRange ? 1.0f : clampf((kRange - d) / (0.3f * kRange), 0.2f, 1.0f);
        drawText(t, sx, sy, 0.016f, (rgb << 8) | static_cast<uint32_t>(255.0f * fade), 1);
    }
}

void drawNpcInfo(const Ped& ped, uintptr_t ownVp) {
    g_npcDrvOn.store(g_cfg.npcInfo && g_hooked, std::memory_order_relaxed);
    if (!g_cfg.npcInfo || !ped.valid()) { g_npcList.n = 0, g_npcList.at = 0; return; }
    static const bool ok = nativeOk(N_GET_PED_NEARBY_VEHICLES, "npc info (nearby vehicles)") &&
                           nativeOk(N_GET_SCREEN_COORD_FROM_WORLD_COORD, "npc info (world to screen)");
    if (!ok) return;
    const uint64_t now = GetTickCount64();
    if (!g_npcList.at || now - g_npcList.at >= kNpcListRefreshMs) g_npcList.at = now, npcListRefresh(ped);
    if (g_npcList.n == 0) return;

    const Vector3 me = vh::invoke<Vector3>(N_GET_ENTITY_COORDS, ped, true);
    const float range = g_cfg.npcInfoRange;
    struct Near {
        int i;
        float d;
        uintptr_t vp;
        Vector3 pos;
    } cand[kNpcListMax];
    int nn = 0;
    const uintptr_t pedObj = entityObject(ped);
    for (int i = 0; i < g_npcList.n; ++i) {
        const Vehicle& v = g_npcList.v[i];
        const uintptr_t vp = entityObject(v);  // 0: gone since the list was made
        if (!vp) continue;
        if (vp == ownVp) {  // ikt: not the car the player drives (a passenger still sees the driver's car)
            const Entity drv = vh::invoke<Entity>(N_GET_PED_IN_VEHICLE_SEAT, v, -1);
            if (drv.valid() && entityObject(drv) == pedObj) continue;
        }
        const Vector3 p = vh::invoke<Vector3>(N_GET_ENTITY_COORDS, v, true);
        const float dx = p.x - me.x, dy = p.y - me.y, dz = p.z - me.z;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d > range) continue;
        cand[nn++] = Near{i, d, vp, p};
    }
    std::sort(cand, cand + nn, [](const Near& a, const Near& b) { return a.d < b.d; });
    if (nn > kNpcInfoMax) nn = kNpcInfoMax;

    const int unit = g_hudLayout.speedUnit;
    for (int k = 0; k < nn; ++k) {
        const Near& c = cand[k];
        const Vehicle& v = g_npcList.v[c.i];
        Vector3 at = c.pos;
        at.z += 1.2f;  // above the roof of a car (ikt: at the car's centre)
        float sx = -1, sy = -1;
        if (!vh::invoke<bool>(N_GET_SCREEN_COORD_FROM_WORLD_COORD, at, &sx, &sy) || sx < 0 || sy < 0) continue;
        const float fade = c.d < 0.75f * range ? 1.0f : clampf((range - c.d) / (0.25f * range), 0.15f, 1.0f);
        const uint32_t a = static_cast<uint32_t>(255.0f * fade);

        char l1[96], l2[48], l3[64];
        const Hash model = vh::invoke<Hash>(N_GET_ENTITY_MODEL, v);
        const int file = carFileFor(model);
        const char* const ev = npcIsElectric(c.vp, model) == 1 ? "  ELECTRIC" : "";
        if (file >= 0) std::snprintf(l1, sizeof l1, "%s (0x%08X)%s", g_carFiles[file].name, model, ev);
        else std::snprintf(l1, sizeof l1, "0x%08X%s", model, ev);
        std::snprintf(l2, sizeof l2, "%.0f %s", speedInUnit(vh::invoke<float>(N_GET_ENTITY_SPEED, v), unit),
                      unitName(unit));

        // Gear and rpm: the car's first wheel object is the drivetrain hook's key.
        uint32_t rpmRgb = 0xFFFFFF00u;
        std::snprintf(l3, sizeof l3, "[-]");
        uint64_t w0 = 0;
        if (const uintptr_t wc = wheelComponent(rd<uint32_t>(c.vp + 0x9c))) {
            const int n = rd<int>(wc + 0x94);
            const uintptr_t arr = rd<uintptr_t>(wc + 0x98);
            if (n > 0 && n <= 10 && arr > 0x10000) w0 = rd<uint64_t>(arr);
        }
        uintptr_t eng = 0, gb = 0;
        if (npcDrvFind(w0, &eng, &gb)) {
            const float rad = rd<float>(eng + E_SPEED), top = rd<float>(eng + E_TOP), idle = rd<float>(eng + E_IDLE);
            const int count = rd<int>(gb + G_COUNT), engaged = rd<int>(gb + G_ENGAGED);
            const int rev = rd<int>(gb + G_REVERSE), first = rd<int>(gb + G_FIRST);
            if (top > idle + 1.0f && idle > 0 && count > 1 && count <= 16 && first >= 0 && first < count) {
                const float rpm = rad < 1.0f ? 0.0f : clampf(0.2f + 0.8f * (rad - idle) / (top - idle), 0.0f, 1.0f);
                char g[8];
                if (engaged == rev) std::snprintf(g, sizeof g, "R");
                else if (rd<float>(gb + G_EFF_RATIO) == 0.0f) std::snprintf(g, sizeof g, "N");
                else std::snprintf(g, sizeof g, "%d", engaged - first + 1);
                std::snprintf(l3, sizeof l3, "[%s/%d]: %.2f  %.0f rpm", g, count - first, rpm, rad * 9.549296f);
                // ikt's rpm colour: green 255 -> 165 and blue 255 -> 0 as the rpm goes 0 -> 1 (white to orange).
                const uint32_t gr = static_cast<uint32_t>(255.0f - 90.0f * rpm), bl = static_cast<uint32_t>(255.0f * (1 - rpm));
                rpmRgb = 0xFF000000u | (gr << 16) | (bl << 8);
            }
        }
        const float h = 0.021f, y0 = sy - 3 * h;
        drawText(l1, sx, y0, 0.018f, 0xFFFF8000u | a, 1);
        drawText(l2, sx, y0 + h, 0.018f, 0xFFFFFF00u | a, 1);
        drawText(l3, sx, y0 + 2 * h, 0.018f, rpmRgb | a, 1);
    }
}

// ikt's speed estimates (VehicleData getAverageNonLockedWheelTyreSpeeds / getEstimatedForwardSpeed, plan 9.13). The
// non-locked speed: the mean surface speed of the wheels that are neither locked (ikt: the car moving, the wheel not
// turning, its suspension loaded and its brake on; the brake here is the driver's brake or handbrake, as GTA VI's
// per-wheel brake pressure is not read) nor slower than half the fastest wheel; all wheels if none is left. Signed by
// the direction of travel (GTA VI's spin sign is not trusted). The estimate: while the wheels slow down more than 4x
// faster than the body does (a lock-up), the speed is carried on from the last good one by the body's own change in
// forward speed, and stays so until the wheels agree with it again.
void updateSpeedEstimates(const uintptr_t* wheels, int nw, const float* surf, float vFwd, float prevVFwd, float dt,
                          bool fresh) {
    const float lastNonLock = g_s.nonLockSpeed;
    float fastest = 0, sum = 0, all = 0;
    int n = 0;
    const bool braking = (g_in.has && g_in.brake > 0.0f) || handbrakeIn() > 0.0f;
    for (int i = 0; i < nw; ++i) fastest = std::max(fastest, std::fabs(surf[i]));
    for (int i = 0; i < nw; ++i) {
        const float s = std::fabs(surf[i]);
        all += s;
        const bool locked = std::fabs(vFwd) > 0.01f && std::fabs(rd<float>(wheels[i] + W_SPIN)) < 1e-3f &&
                            rd<float>(wheels[i] + W_COMPRESSION) > 0.0f && braking;
        if (!locked && s >= fastest / 2.0f) sum += s, ++n;
    }
    const float sign = vFwd < 0 ? -1.0f : 1.0f;
    g_s.nonLockSpeed = nw > 0 ? sign * (n ? sum / n : all / nw) : vFwd;
    if (!fresh || dt <= 0) {  // a new car or the first tick: nothing to compare with
        g_s.estSpeed = g_s.nonLockSpeed, g_s.estUsed = false;
        return;
    }
    const float accel = (vFwd - prevVFwd) / dt, accelNonLock = (g_s.nonLockSpeed - lastNonLock) / dt;
    const float dv = prevVFwd - vFwd;  // ikt (mPrevVelocity - mVelocity).y
    if (accel < 0.0f && accelNonLock < accel && std::fabs(accelNonLock) > std::fabs(accel) * 4.0f) {
        g_s.estSpeed = (g_s.estUsed ? g_s.estSpeed : lastNonLock) - dv;
        g_s.estUsed = true;
    } else if (accel < 0.0f && g_s.estUsed && std::fabs(g_s.nonLockSpeed - (g_s.estSpeed - dv)) > std::fabs(dv)) {
        g_s.estSpeed -= dv;  // still not near what the body's deceleration gives: keep estimating
    } else {
        g_s.estUsed = false, g_s.estSpeed = g_s.nonLockSpeed;
    }
}

// [steering] EngineOffSteer: one guarded float write (the wheel object can go away between ticks).
void writeFloat(uintptr_t at, float v) {
    __try {
        *reinterpret_cast<float*>(at) = v;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
void steerWheelsDirect(const uintptr_t* wheels, int nw, float angle) {
    for (int i = 0; i < nw; ++i) {
        if (!(rd<uint64_t>(wheels[i] + W_FLAGS) & 8)) continue;
        float f = rd<float>(wheels[i] + 0x1300);  // the wheel's own factor (the inner wheel turns more)
        if (!(f > 0.2f && f < 3.0f)) f = 1.0f;
        writeFloat(wheels[i] + 0x12bc, angle * f);
    }
}

// Item 38 (ikt update_vehicle, plan 5.7 / 8.32): a different car in the driver's seat starts from rest: steering and
// pedal smoothing, the steering lock learnt, the last tick's velocities (so the first tick does not read a jump from
// the old car's speed as a crash), the collision and bump state, the speed estimates, the G meter and the timers.
void resetPerCar(const Vector3& lv, const Vector3& wv, float speed) {
    g_s.steerSm = g_s.throttleSm = g_s.brakeSm = 0, g_s.lastSentLr = 0;
    g_steerAngle.store(0, std::memory_order_relaxed);
    g_steerUntil.store(0, std::memory_order_relaxed);
    g_s.steerSeenMax = 0.30f;
    g_s.reverse = g_s.stopped = g_s.needBrakeRelease = false;
    g_s.prevLv = lv, g_s.prevSpeed = speed, g_s.prevVert = wv.z, g_s.prevT = 0;
    g_s.prevBody = -1, g_s.prevWheelsDown = 4, g_s.collisionPulse = 0, g_s.collisionHard = 0.55f;
    g_s.wheelSpeedPrev = g_s.fwdPrev = 0, g_s.nonLockSpeed = g_s.estSpeed = 0, g_s.estUsed = false;
    g_s.gHavePrev = false, g_s.gTrailN = 0;
    for (int i = 0; i < 8; ++i) g_s.timerStart[i] = 0, g_s.timerFired[i] = false;
    // Batch 2 items 6-9: nothing carried over from the old car (launch control's state, the car ahead).
    g_s.lcState = 0, g_s.lcCutAccel = false;
    g_lcHoldAt.store(0, std::memory_order_relaxed), g_lcControlAt.store(0, std::memory_order_relaxed);
    g_espAt.store(0, std::memory_order_relaxed);
    g_s.accHit = g_s.accActive = false, g_s.accBrake = 0;
}

// ---- ESP, launch control and adaptive cruise, per script tick (port plan batch 2 items 6, 8, 9) --------------------
int sgnf(float v) { return v > 0.0f ? 1 : v < 0.0f ? -1 : 0; }

// ESP's understeer test (and the FFB packet's slip angles) needs each wheel's place in the body. ikt reads the wheels'
// offsets from GTA V's memory; GTA VI's are not known, so they come from the wheel bones' world positions (the wheel's
// bone +0x11a0 taken as the bone index; not yet seen to work), turned into the body's axes. Kept only if they make
// sense (fronts ahead of the rears, lefts left of the rights, within a car's size); else the understeer test is off for
// that car (logged once) and the FFB packet uses nominal places.
void espWheelPlaces(const Vehicle& veh, uintptr_t vp, const uintptr_t* wheels, const float (*basis)[4]) {
    if (g_s.espPosFor == vp) return;
    g_s.espPosFor = vp, g_s.espPosOk = false;
    static const bool ok = nativeOk(N_GET_WORLD_POSITION_OF_ENTITY_BONE, "ESC understeer");
    if (!ok) return;
    const Vector3 pos = vh::invoke<Vector3>(N_GET_ENTITY_COORDS, veh, true);
    int seen = 0;
    for (int i = 0; i < 4; ++i) {
        const int k = wheelCorner(wheels[i]);
        const Vector3 p = vh::invoke<Vector3>(N_GET_WORLD_POSITION_OF_ENTITY_BONE, veh, static_cast<int>(rd<int16_t>(wheels[i] + W_BONE)));
        const Vector3 d{p.x - pos.x, p.y - pos.y, p.z - pos.z};
        const float x = dot3(basis[0], d), y = dot3(basis[1], d);
        g_s.espPos[i][0] = x, g_s.espPos[i][1] = y;
        const bool sane = std::isfinite(x) && std::isfinite(y) && std::fabs(x) < 4.0f && std::fabs(y) < 8.0f &&
                          (k < 2 ? y > 0.2f : y < -0.2f) && (k & 1 ? x > 0.2f : x < -0.2f);
        if (sane) seen |= 1 << k;
    }
    g_s.espPosOk = seen == 0xF;
    if (!g_s.espPosOk && !g_s.espPosLogged) {
        g_s.espPosLogged = true;
        logf("ESC: the wheel places from the bones look wrong on this car (%.2f,%.2f %.2f,%.2f %.2f,%.2f %.2f,%.2f); "
             "understeer braking off for it (the FFB packet uses nominal places)", g_s.espPos[0][0], g_s.espPos[0][1], g_s.espPos[1][0], g_s.espPos[1][1],
             g_s.espPos[2][0], g_s.espPos[2][1], g_s.espPos[3][0], g_s.espPos[3][1]);
    }
}

// ikt GetESP / GetESPBrakes ([assists] ESP): over- and understeer from the body's motion, turned into extra brake on
// single wheels, as a share of a wheel's full brake (ikt: of the handling's brake force), applied by the brake pass.
// Oversteer (ikt): the angle between the car's heading and its travel, acos(forward speed / speed), past ESPOverMin
// above 10 m/s forwards. The wheel to brake: ikt compares the sideways speed's sign with the steering's (opposite
// lock) and brakes the front on one side (ESPOverMin..ESPOverMax -> ESPOverMinComp..ESPOverMaxComp, unclamped) and,
// past ESPOverMax, the rear on that side too (ESPOverMax..2 x ESPOverMax, clamped to 0..ESPOverMaxComp).
// Understeer (ikt): the steered wheels' slip angles past the tyres' best slip angle (ikt: fTractionCurveLateral;
// GTA VI: each tyre's peak slip angle from the game's tyre model with [assists] ESPLateralGame, else ESPLateralOpt,
// degrees), averaged over the steered wheels, past
// ESPUnderMin above 5 m/s: the inside rear is braked (ESPUnderMin..ESPUnderMax -> ESPUnderMinComp..ESPUnderMaxComp).
// ikt: four wheels and one on the ground. Each wheel's slip angle: its velocity (the body's plus the yaw rate x its
// place) against its heading (the body's, turned by its steering angle).
// AWD (batch 3 item 2) takes the same two angles (ikt: AWD calls GetESP, whether ESP is on or not): the slide angle,
// and the understeer angle once ESC's own understeer test (ESPUnderMin, above 5 m/s) passes; so they are worked out
// when either is on.
void updateEsp(const Vehicle& veh, uintptr_t vp, const uintptr_t* wheels, int nw, int wheelsDown,
               const float (*basis)[4], const Vector3& lv, float speed, float yawRate) {
    const Config& c = g_cfg;
    const bool awdAngles = c.awd && (c.awdOversteer || c.awdUndersteer);
    if (!(c.esp || awdAngles) || nw != 4 || wheelsDown == 0 || !(speed > 0.1f)) {
        g_espAt.store(0, std::memory_order_relaxed), g_awdAngAt.store(0, std::memory_order_relaxed);
        return;
    }
    espWheelPlaces(veh, vp, wheels, basis);
    constexpr float kDeg = 57.29578f;
    float avgAngle = 0.0f;
    int nSteer = 0;
    for (int i = 0; i < 4; ++i)
        if (rd<uint64_t>(wheels[i] + W_FLAGS) & 0x8) avgAngle += rd<float>(wheels[i] + W_STEER), ++nSteer;
    if (nSteer) avgAngle /= static_cast<float>(nSteer);
    // Understeer.
    bool under = false;
    float underDeg = 0.0f;
    if (g_s.espPosOk && nSteer) {
        const float iniOpt = c.espLatOpt / kDeg;
        float sum = 0.0f;
        for (int i = 0; i < 4; ++i) {
            if (!(rd<uint64_t>(wheels[i] + W_FLAGS) & 0x8)) continue;
            float opt = iniOpt;  // [assists] ESPLateralGame: this tyre's own peak from the game's tyre model
            if (c.espLatGame)
                if (const GameTyre g = readGameTyre(wheels[i]); g.ok) opt = g.peak;
            const float vx = lv.x - yawRate * g_s.espPos[i][1], vy = lv.y + yawRate * g_s.espPos[i][0];
            float a = std::atan2(-vx, vy) - rd<float>(wheels[i] + W_STEER);  // + left, as the steering angle
            while (a > 3.14159265f) a -= 6.2831853f;
            while (a < -3.14159265f) a += 6.2831853f;
            if (std::isfinite(a) && std::fabs(a) > opt) sum += a - static_cast<float>(sgnf(a)) * opt;
        }
        underDeg = std::fabs(sum / static_cast<float>(nSteer)) * kDeg;
        under = lv.y > 5.0f && underDeg > c.espUnderMin;
    }
    // Oversteer.
    float overDeg = std::acos(clampf(lv.y / speed, -1.0f, 1.0f)) * kDeg;
    if (!std::isfinite(overDeg)) overDeg = 0.0f;
    if (awdAngles) {
        g_awdOverDeg.store(overDeg, std::memory_order_relaxed);
        g_awdUnderDeg.store(under ? underDeg : 0.0f, std::memory_order_relaxed);
        g_awdAngAt.store(GetTickCount64(), std::memory_order_relaxed);
    } else {
        g_awdAngAt.store(0, std::memory_order_relaxed);
    }
    if (!c.esp) {
        g_espAt.store(0, std::memory_order_relaxed);
        return;
    }
    const bool over = overDeg > c.espOverMin && lv.y > 10.0f;
    const bool oppositeLock = sgnf(lv.x) == sgnf(avgAngle);
    const float sideAngle = oppositeLock ? avgAngle : -avgAngle;  // ikt avgAngle_
    const float overMax = std::max(c.espOverMax, c.espOverMin + 0.1f), underMax = std::max(c.espUnderMax, c.espUnderMin + 0.1f);
    // 2026-12-17: clamped to ESPOverMaxComp (ikt leaves it unclamped, so a big slide asked for a brake past the
    // setting's maximum and locked the wheel).
    g_espFrontAdd.store(clampf(mapf(overDeg, c.espOverMin, overMax, c.espOverMinComp, c.espOverMaxComp), 0.0f,
                               c.espOverMaxComp), std::memory_order_relaxed);
    g_espRearAdd.store(clampf(mapf(overDeg, overMax, 2.0f * overMax, c.espOverMinComp, c.espOverMaxComp), 0.0f,
                              c.espOverMaxComp), std::memory_order_relaxed);
    g_espUnderAdd.store(std::max(0.0f, mapf(underDeg, c.espUnderMin, underMax, c.espUnderMinComp, c.espUnderMaxComp)),
                        std::memory_order_relaxed);
    // ikt: the left wheel when its angle is below 0, the right above (oversteer); the left rear when steering left
    // (above 0), the right rear when steering right (understeer).
    g_espFrontSide.store(over ? (sideAngle < 0.0f ? -1 : sideAngle > 0.0f ? 1 : 0) : 0, std::memory_order_relaxed);
    g_espUnderSide.store(under ? (avgAngle > 0.0f ? -1 : avgAngle < 0.0f ? 1 : 0) : 0, std::memory_order_relaxed);
    g_espAt.store(GetTickCount64(), std::memory_order_relaxed);
}

// The FFB packet while driving (batch 3 item 1; layout above emitIdle and in FFB-PACKET.md). What ikt's model reads
// (ikt WheelInput) and where it comes from here:
// - Self-aligning torque (ikt calculateSat / CalculateSlipInfo): each steered tyre's slip angle, load, ground speed
//   (ikt VelocityAmplitude) and tyre speed (ikt's long-slip factor), the body's speed (its 0.5..2 m/s fade), the
//   steered wheels' load against their design load (weight transfer), burst tyres. ikt takes the slip angle from the
//   wheel bone's velocity against the tyre's traction vector; neither is known in GTA VI, so here it is the wheel's
//   velocity from the body's (its velocity plus the yaw rate x the wheel's place, as ESP's understeer test) against
//   the wheel's heading (the body's turned by its steer angle). ikt's design load (handling mass x centre-of-mass
//   share) needs handling fields not found in GTA VI: the steered wheels' load at rest is learnt instead.
// - Damper (ikt calculateDamper): forward speed, steered wheels in the air, burst tyres, engine running.
// - Detail (ikt calculateDetail): the front left and right suspension speeds (compression change per second).
// - Soft lock (ikt calculateSoftLock): the rim's range and the soft lock for this vehicle type ([steering]).
// - Collision (ikt PlayFFBGround): the body's acceleration (ikt: past 5 g forwards).
// - Boats (ikt PlayFFBWater, batch 3 item 3): the submerged level (ikt's "in water" test), the yaw rate against the
//   sideways speed (its SAT), the forward speed (its damper), the engine and SteeringMult. A boat has no wheel records
//   (no detail, no burst tyres). The engine bits stay clear while the drivetrain hook does not see the boat (the app
//   then plays it as running, without ikt's doubled damper). ikt also plays its water model for amphibious cars in the
//   water and hovering vehicles; neither can be told apart in GTA VI yet (port plan: amphibious and hover detection),
//   so cars always get the ground model.
// Tyre grip and wet grip (ikt multiplies by both) are not known in GTA VI; the surface is sent instead.
void sendFfbPacket(const Vehicle& veh, uintptr_t vp, const uintptr_t* wheels, int nw, int wheelsDown,
                   const float (*basis)[4], const Vector3& lv, float speed, float yawRate, float pitchRate,
                   float rollRate, float dt, bool airborne, const char* const* surf4, int domain, float engineRadS) {
    const int src = ffbSource();
    if (!src) return;
    const bool newCar = g_s.ffbFor != vp;
    if (newCar) {
        g_s.ffbFor = vp, g_s.ffbPrevLv = lv, g_s.ffbRestLoad = 0;
        for (float& c : g_s.ffbPrevComp) c = 0;
    }
    struct {
        FfbHead h;
        FfbWheel w[6];
    } pkt{};
    FfbHead& h = pkt.h;
    h = ffbHeadInit(src);
    const int n = std::min(nw, 6);
    h.wheelCount = static_cast<uint8_t>(n);
    h.domain = static_cast<uint8_t>(domain == DOM_WATER ? FD_BOAT : domain == DOM_AIR ? FD_AIR
                                    : domain == DOM_RAIL ? FD_RAIL : g_bike ? FD_BIKE : FD_CAR);
    const bool appLive = g_in.has && nowMs() - g_in.at < 400;
    // Another input drives (AutoDetect): ikt lets the wheel go. With the controller layer on, [controller] WheelFfbOff
    // decides, as for the JSON's "otherInput" (so WheelFfbOff=0 keeps the wheel's FFB in both app models).
    const bool otherOff = g_otherInput && (!g_cfg.ctrlEnable || g_cfg.ctrlWheelFfbOff);
    h.flags |= FH_DRIVING | (appLive ? FH_APP_INPUT : 0u) | (airborne ? FH_AIRBORNE : 0u) |
               (g_s.stalled ? FH_STALLED : 0u) | (newCar ? FH_NEW_CAR : 0u) | (otherOff ? FH_OTHER_INPUT : 0u);
    if (engineRadS >= 0.0f) h.flags |= FH_ENGINE_KNOWN | (engineRadS > 5.0f ? FH_ENGINE_RUNNING : 0u);
    h.dt = dt, h.speed = speed;
    h.velX = lv.x, h.velY = lv.y, h.velZ = lv.z;
    h.yawRate = yawRate, h.pitchRate = pitchRate, h.rollRate = rollRate;
    if (!newCar) {
        h.dvX = lv.x - g_s.ffbPrevLv.x, h.dvY = lv.y - g_s.ffbPrevLv.y, h.dvZ = lv.z - g_s.ffbPrevLv.z;
        h.accX = h.dvX / dt, h.accY = h.dvY / dt, h.accZ = h.dvZ / dt;  // ikt getAcceleration (per frame there)
    }
    g_s.ffbPrevLv = lv;
    h.collision = g_s.collisionPulse, h.collisionHard = g_s.collisionHard;
    h.steerIn = appLive ? g_in.steer : 0.0f;
    h.steerOut = g_s.lastSentLr;
    float lockRad = kSteerLockRad;
    if (g_cfg.steerMode == 1) iktSteer(0.0f, &lockRad);  // only for the lock ikt mode gives
    h.roadWheelLock = lockRad;
    h.carLock = g_hnd.steerLock;
    h.rimRange = g_cfg.wheelRange >= 90.0f ? g_cfg.wheelRange : g_in.wheelAngle >= 90.0f ? g_in.wheelAngle : 900.0f;
    // ikt plays its soft lock wall where its own steering stops (DoSteering and calculateSoftLock share the soft lock),
    // which here is [steering] Mode=ikt only. Bridge mode steers over the rim's whole range, so a wall at the soft
    // lock would fight the driver while the wheels still turn: 0 there (the app then plays no wall).
    h.softLock = g_cfg.steerMode != 1 ? 0.0f
                 : g_bike             ? g_cfg.softLockBike
                 : domain == DOM_ROAD ? g_cfg.softLockCar
                                      : g_cfg.softLockBoat;
    if (domain == DOM_WATER) {
        static const bool ok = nativeOk(N_GET_ENTITY_SUBMERGED_LEVEL, "FFB packet (submerged level)");
        if (ok) {
            h.submerged = vh::invoke<float>(N_GET_ENTITY_SUBMERGED_LEVEL, veh);
            if (h.submerged > 0.1f) h.flags |= FH_IN_WATER;  // ikt PlayFFBWater
        }
    }
    h.latSlipOpt = g_cfg.espLatOpt * 0.017453293f;
    h.tyreGrip = 1.0f, h.frontAlign = 1.0f;
    if (const FrontTyreFeel ft = frontTyreFeel(wheels, n, speed); ft.ok) {
        h.flags |= FH_TYRE_KNOWN;
        h.latSlipOpt = ft.peak;  // the game's own (ikt reads fTractionCurveLateral); the ini value is the fallback
        h.tyreGrip = ft.grip, h.frontAlign = ft.align;
    }
    h.surface = ffbSurfaceId(surf4[0]), h.surfL = ffbSurfaceId(surf4[1]);
    h.surfMid = ffbSurfaceId(surf4[2]), h.surfR = ffbSurfaceId(surf4[3]);
    h.steerMode = static_cast<uint8_t>(g_cfg.steerMode);
    h.steerMult = g_cfg.steerMode == 1 ? g_cfg.steerMult : 1.0f;
    h.wheelsDown = static_cast<uint8_t>(std::clamp(wheelsDown, 0, 255));

    // The wheels' places: from the bones on a four-wheeler (ESP's, read once per car), else nominal.
    if (n == 4) espWheelPlaces(veh, vp, wheels, basis);
    const bool bones = n == 4 && g_s.espPosOk;
    if (bones) h.flags |= FH_PLACES_BONES;
    // Burst tyres (ikt reads both states per steered wheel): GTA V's tyre indices by corner (bikes: 0 front, 4 rear).
    static const bool burstOk = nativeOk(N_IS_VEHICLE_TYRE_BURST, "FFB packet (burst tyres)");
    const bool burstRead = burstOk && n > 0 && n <= 4;
    if (burstRead) h.flags |= FH_BURST_KNOWN;
    float steerSum = 0, restSum = 0;
    int nSteer = 0;
    for (int i = 0; i < n; ++i) {
        FfbWheel& w = pkt.w[i];
        const uintptr_t wp = wheels[i];
        const uint64_t f = rd<uint64_t>(wp + W_FLAGS);
        const int corner = wheelCorner(wp);
        const bool down = rd<uint32_t>(wp + W_CONTACT) != 0, steered = (f & 0x8) != 0;
        w.corner = static_cast<uint8_t>(corner);
        w.flags = static_cast<uint8_t>((down ? FW_DOWN : 0) | (steered ? FW_STEERED : 0) |
                                       ((f & 0x10) ? FW_DRIVEN : 0) | ((f & 0x2) ? FW_LEFT : 0) |
                                       (corner < 2 ? FW_FRONT : 0) | ((f & 0x4) ? FW_HANDBRAKE : 0));
        if (burstRead) {
            static constexpr int kTyre[4] = {0, 1, 4, 5};
            const int tyre = n == 2 ? (corner < 2 ? 0 : 4) : kTyre[corner & 3];
            if (vh::invoke<bool>(N_IS_VEHICLE_TYRE_BURST, veh, tyre, false)) w.flags |= FW_BURST;
            if (vh::invoke<bool>(N_IS_VEHICLE_TYRE_BURST, veh, tyre, true)) w.flags |= FW_BURST_FULL;
        }
        if (bones) {
            w.posX = g_s.espPos[i][0], w.posY = g_s.espPos[i][1];
        } else if (n == 2) {
            w.posX = 0.0f, w.posY = corner < 2 ? 0.7f : -0.7f;
        } else {
            w.posX = (corner & 1) ? 0.8f : -0.8f, w.posY = corner < 2 ? 1.3f : -1.3f;
        }
        const float delta = rd<float>(wp + W_STEER);
        const float vx = lv.x - yawRate * w.posY, vy = lv.y + yawRate * w.posX;  // body + yaw rate x place
        const float sn = std::sin(delta), cs = std::cos(delta);
        w.vLong = -vx * sn + vy * cs;   // along the heading (-sin, cos)
        w.vLat = -vx * cs - vy * sn;    // across it, + left (-cos, -sin)
        w.slipAngle = std::hypot(vx, vy) > 0.05f ? std::atan2(w.vLat, std::fabs(w.vLong)) : 0.0f;
        if (!std::isfinite(w.slipAngle)) w.slipAngle = 0.0f;
        const float r = rd<float>(wp + W_RADIUS);
        w.contactVLong = rd<float>(wp + W_VLONG);
        w.tyreSpeed = rd<float>(wp + W_SPIN) * (r > 0.05f && r < 2.0f ? r : 0.35f);
        w.slipRatio = rd<float>(wp + W_SLIP);
        w.load = rd<float>(wp + W_LOAD);
        w.steerAngle = delta;
        w.compression = rd<float>(wp + W_COMPRESSION);
        w.compSpeed = newCar ? 0.0f : (w.compression - g_s.ffbPrevComp[i]) / dt;  // ikt getSuspensionTravelSpeeds
        g_s.ffbPrevComp[i] = w.compression;
        if (const GameTyre g = readGameTyre(wp); g.ok) {
            w.gameSlip = g.slip, w.peakSlip = g.peak, w.peakRatio = g.peakRatio, w.grip = g.grip;
            w.forceLat = g.fLat, w.forceLong = g.fLong;
        }
        w.temp = rd<float>(wp + W_TEMP);
        if (!std::isfinite(w.temp)) w.temp = 0.0f;
        if (steered) steerSum += delta, restSum += w.load, ++nSteer;
    }
    if (nSteer) h.roadWheelAngle = steerSum / static_cast<float>(nSteer);
    // The steered wheels' load at rest (for ikt's weight-transfer factor): stopped, every wheel down, steady.
    const bool still = speed < 0.3f && n > 0 && wheelsDown >= n && !airborne &&
                       std::hypot(h.accX, h.accY) < 1.0f && std::fabs(pitchRate) < 0.05f && std::fabs(rollRate) < 0.05f;
    if (still && nSteer && !newCar) {
        const float now = restSum / static_cast<float>(nSteer);
        float& rest = g_s.ffbRestLoad;
        if (std::isfinite(now) && now > 0.0f) rest = rest > 0.0f ? rest + (now - rest) * 0.2f : now;
    }
    h.steeredRestLoad = g_s.ffbRestLoad;
    ffbSend(&pkt, static_cast<int>(sizeof(FfbHead) + static_cast<size_t>(n) * sizeof(FfbWheel)));
}

// ikt's launch control ([assists] LaunchControl; ikt LaunchControl::Update), in first gear of the manual gearbox
// with the engine running: stopped with the brake down it is staged; brake and throttle both down, it holds the
// revs (the drive cut as in N, ikt's clutch -5; the accelerator shut past LaunchControlRPM); let the brake go and
// the car pulls away; past 2.5 m/s it controls the launch (its own slip cut in the brake pass) until both pedals are
// up. Off: any other gear, the engine off. MozaVI: the brake stays the driver's while holding (ikt disables the brake
// control; the drive is cut here, so the brake only keeps the car still), and the game's burnout is not switched off
// by native (MozaVI's burnout comes from IktPedalLogic, which needs the brake and throttle in a way launch control
// takes over: its hold cuts the drive first).
void updateLaunchControl(float speed, float rpm, float engineRadS) {
    const Config& c = g_cfg;
    g_s.lcCutAccel = false;
    const int lock = g_lock.load();
    const bool first = g_manual.load() && lock >= 0 && !g_neutral.load() && lock == g_s.gbFirst;
    const bool running = !g_s.stalled && !g_s.keyOff && engineRadS > 5.0f;
    const bool live = (g_otherInput && !g_stockInput) || (g_in.has && nowMs() - g_in.at < 400);
    const float thr = live ? g_in.throttle : 0.0f, brk = live ? g_in.brake : 0.0f;
    const bool bothUp = thr < 0.01f && brk < 0.01f;  // ikt: exactly 0; a pedal's noise floor here
    int& st = g_s.lcState;
    const int before = st;
    if (!c.launchControl || !first || !running) {
        st = 0;
    } else if (st == 0) {
        if (speed < 0.1f && brk > 0.1f) st = 1;
    } else if (st == 1) {
        if (bothUp || speed >= 0.1f) st = 0;
        else if (brk > 0.1f && thr > 0.1f) st = 2;
    } else if (st == 2) {
        if (bothUp) st = 0;
        else if (speed >= 2.5f) st = 3;
    } else if (st == 3) {
        if (bothUp) st = 0;
    }
    // ikt: the hold acts on the tick it is entered too (its next frame); here from this tick.
    const bool hold = st == 2 && brk > 0.1f && thr > 0.1f;
    const uint64_t now = GetTickCount64();
    g_lcHoldAt.store(hold ? now : 0, std::memory_order_relaxed);
    g_lcRpmCap.store(c.lcRpm, std::memory_order_relaxed);
    g_s.lcCutAccel = hold && rpm > c.lcRpm;
    g_lcControlAt.store(st == 3 ? now : 0, std::memory_order_relaxed);
    if (st != before) {
        static const char* const kName[] = {"off", "staged", "holding the revs", "controlling the launch"};
        logf("launch control: %s", kName[st]);
    }
}

// ikt's adaptive cruise ([cruise] Adaptive; ikt UpdateAdaptive / MultiCast): nine rays from the front bumper
// (centre, half and full width, half and full height above and below), the closest hit car or person kept. ikt casts
// them synchronously each frame; the asynchronous probe here answers a tick later, so the verdict is a tick old.
// ikt's ray ends at the start point moved sideways only (its forward reach is never added: a short sideways ray);
// CruiseAdaptiveFixRay=1 adds the forward part too, so it looks ahead (about 60 m + half the speed).
// With a car ahead: closer than its far distance (the larger of the bumper + MinFollowDistance and the speed x
// MinDistanceSpeedMult; plus the speed x MaxDistanceSpeedMult, up to MaxFollowDistance), the speed held falls from
// the set speed to the other's; closer than the bumper + MinFollowDistance + the closing speed x MinDeltaBrakeMult,
// cruise brakes (to full at ... x MaxDeltaBrakeMult). Distances are from the car's centre (ikt).
void updateAdaptiveCruise(const Vehicle& veh, uintptr_t vp, const float (*basis)[4], const Vector3& lv, float yawRate) {
    const Config& c = g_cfg;
    static const bool ok = nativeOk(N_START_SHAPE_TEST_LOS_PROBE, "adaptive cruise") &&
                           nativeOk(N_GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL, "adaptive cruise") &&
                           nativeOk(N_GET_MODEL_DIMENSIONS, "adaptive cruise");
    const bool want = ok && c.cruise && c.cruiseAdaptive && g_s.cruiseOn;
    const uint64_t now = nowMs();
    // Results of the set in flight (read even when no longer wanted, so no probe is left behind).
    if (g_s.accInFlight) {
        bool pending = false;
        for (int i = 0; i < 9; ++i) {
            if (!g_s.accProbe[i]) continue;
            uint64_t hit = 0, mat = 0;
            alignas(16) Vector3 end{}, normal{};  // the game stores them with vmovaps: 16-byte aligned or it faults
            Entity what{};
            nativeInit(N_GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL);
            nativePush64(static_cast<uint64_t>(g_s.accProbe[i]));
            nativePush64(reinterpret_cast<uint64_t>(&hit));
            nativePush64(reinterpret_cast<uint64_t>(&end));
            nativePush64(reinterpret_cast<uint64_t>(&normal));
            nativePush64(reinterpret_cast<uint64_t>(&mat));
            nativePush64(reinterpret_cast<uint64_t>(&what));
            const int status = static_cast<int>(nativeCall()[0]);
            if (status == 1 && now - g_s.accSentAt < 1000) {
                pending = true;
                continue;
            }
            g_s.accProbe[i] = 0;
            if (status != 2 || !(hit & 1) || !what.valid()) continue;
            const Vector3& o = g_s.accOrg[i];
            const float d = std::sqrt((end.x - o.x) * (end.x - o.x) + (end.y - o.y) * (end.y - o.y) + (end.z - o.z) * (end.z - o.z));
            if (!g_s.accBatchHit || d < g_s.accBatchDist)
                g_s.accBatchHit = true, g_s.accBatchDist = d, g_s.accBatchPos = end, g_s.accBatchEnt = what;
        }
        if (!pending) {
            g_s.accInFlight = false;
            g_s.accHit = g_s.accBatchHit, g_s.accHitPos = g_s.accBatchPos, g_s.accHitEnt = g_s.accBatchEnt;
        }
    }
    if (!want) {
        g_s.accActive = false, g_s.accBrake = 0, g_s.accHit = false;
        return;
    }
    // This car's model box, once per car (ikt reads it each frame).
    if (g_s.accDimFor != vp) {
        g_s.accDimFor = vp;
        alignas(16) Vector3 mn{}, mx{};
        nativeInit(N_GET_MODEL_DIMENSIONS);
        nativePush64(static_cast<uint64_t>(vh::invoke<Hash>(N_GET_ENTITY_MODEL, veh)));
        nativePush64(reinterpret_cast<uint64_t>(&mn));
        nativePush64(reinterpret_cast<uint64_t>(&mx));
        nativeCall();
        const bool sane = std::isfinite(mn.x) && std::isfinite(mx.x) && mx.y > 0.5f && mx.y < 15.0f && mn.y < -0.5f &&
                          mn.x < -0.3f && mx.x > 0.3f && mx.x < 5.0f && mn.x > -5.0f && mx.z > 0.2f && mn.z < 0.0f && mn.z > -3.0f;
        if (sane) {
            g_s.accDimMin = mn, g_s.accDimMax = mx;
        } else {
            // A mid-size car's box, so the rays still start near the front bumper.
            g_s.accDimMin = Vector3{-0.95f, -2.4f, -0.6f}, g_s.accDimMax = Vector3{0.95f, 2.4f, 0.9f};
            if (!g_s.accLogged)
                g_s.accLogged = true,
                logf("adaptive cruise: model box (%.2f %.2f %.2f .. %.2f %.2f %.2f) looks wrong; a mid-size box used", mn.x,
                     mn.y, mn.z, mx.x, mx.y, mx.z);
        }
    }
    const Vector3 mn = g_s.accDimMin, mx = g_s.accDimMax;
    // A new set of rays once the last one is in (ikt: every frame).
    if (!g_s.accInFlight) {
        const Vector3 pos = vh::invoke<Vector3>(N_GET_ENTITY_COORDS, veh, true);
        // ikt vecNextRot: half of the local velocity plus 120 along the yaw rate taken as an angle.
        const float nx = (lv.x + 120.0f * -std::sin(yawRate)) * 0.5f, ny = (lv.y + 120.0f * std::cos(yawRate)) * 0.5f;
        const float off[9][2] = {{0, 0},           {0, mx.z / 2},     {0, mx.z},          {0, mn.z / 2}, {0, mn.z},
                                 {mn.x / 2, 0},    {mn.x, 0},         {mx.x / 2, 0},      {mx.x, 0}};  // (x, z)
        auto world = [&](float x, float y, float z) {
            return Vector3{pos.x + basis[0][0] * x + basis[1][0] * y + basis[2][0] * z,
                           pos.y + basis[0][1] * x + basis[1][1] * y + basis[2][1] * z,
                           pos.z + basis[0][2] * x + basis[1][2] * y + basis[2][2] * z};
        };
        g_s.accBatchHit = false;
        for (int i = 0; i < 9; ++i) {
            const Vector3 a = world(off[i][0], mx.y, off[i][1]);
            const Vector3 b = world(off[i][0] + nx, mx.y + (c.cruiseFixRay ? ny : 0.0f), off[i][1]);
            g_s.accOrg[i] = a;
            g_s.accProbe[i] = vh::invoke<int>(N_START_SHAPE_TEST_LOS_PROBE, a, b, 2 | 8, veh, 7);  // vehicles | peds
        }
        g_s.accInFlight = true, g_s.accSentAt = now;
    }
    // The verdict (ikt UpdateAdaptive), from the last finished set.
    g_s.accActive = g_s.accHit, g_s.accBrake = 0;
    if (!g_s.accHit) return;
    float target = g_s.cruiseSet;
    const float distMin = std::max(mx.y + c.ccMinFollow, lv.y * c.ccMinDistMult);
    const float distMax = clampf(distMin + lv.y * c.ccMaxDistMult, distMin, std::max(distMin, c.ccMaxFollow));
    const Vector3 pos = vh::invoke<Vector3>(N_GET_ENTITY_COORDS, veh, true);
    const Vector3& h = g_s.accHitPos;
    const float dist = std::sqrt((h.x - pos.x) * (h.x - pos.x) + (h.y - pos.y) * (h.y - pos.y) + (h.z - pos.z) * (h.z - pos.z));
    const float other = vh::invoke<Vector3>(N_GET_ENTITY_SPEED_VECTOR, g_s.accHitEnt, true).y;
    const float delta = lv.y - other;
    if (dist < distMax) {
        target = clampf(distMax - distMin > 0.01f ? mapf(dist, distMin, distMax, other, g_s.cruiseSet) : other, 0.0f,
                        g_s.cruiseSet);
        const float bMin = mx.y + c.ccMinFollow + delta * c.ccMinDeltaBrake;
        const float bMax = mx.y + c.ccMinFollow + delta * c.ccMaxDeltaBrake;
        if (dist < bMin)
            g_s.accBrake = std::fabs(bMax - bMin) > 0.01f ? clampf(mapf(dist, bMin, bMax, 0.0f, 1.0f), 0.0f, 1.0f) : 0.0f;
    } else if (std::fabs(distMin - distMax) < 0.1f) {
        target = other;  // ikt: the near and far distances meet (nearly stopped, or MaxFollowDistance below the near one)
    }
    g_s.accTarget = target;
}

// ---- the script --------------------------------------------------------------------------------------------------

// ---- MT API for other mods (port plan batch 2 item 20, plan 1.27; ikt's ManualTransmission.h) -------------------
// MozaVI.asi exports ikt's MT_ functions under ikt's names and meanings (below DllMain's namespace; see MozaVI-API.h),
// so a mod can ask whether MozaVI shifts, read N, the shift mode and ikt's shift indicator, and switch MT or the mode.
// Other mods call from their own script threads: the exports only read the atomics below, which the script tick fills
// each tick (apiPublish), and a call that changes something only leaves a request that the next tick carries out
// (apiRequests), so nothing of the tick's own state is touched from another thread. Not ported: ikt's AI ignore list
// (MozaVI does not shift other drivers' cars) and its steering animation toggle (MozaVI has none, plan 5.27); and
// ikt's MT_GetManagedVehicle returns a GTA V int handle, which a GTA VI vehicle (a 16-byte reference) does not fit, so
// MozaVI exports MT_GetManagedVehicleRef instead.
std::atomic<bool> g_apiActive{false}, g_apiNeutral{false};
std::atomic<int> g_apiMode{1}, g_apiHint{0}, g_apiLook{0};  // look: 1 left, 2 right, 4 back
std::atomic<float> g_apiEco{0.05f};
std::mutex g_apiVehLock;  // a vehicle reference is 16 bytes: copied under a lock
Vehicle g_apiVeh{};
std::atomic<int> g_apiReqActive{-1}, g_apiReqMode{0};  // -1 / 0: nothing asked
std::atomic<float> g_apiReqEco{-1.0f};

// The requests left by MT_SetActive, MT_SetShiftMode and MT_SetAutoEcoRate since the last tick.
void apiRequests() {
    const int act = g_apiReqActive.exchange(-1);
    if (act >= 0 && (act != 0) == g_mtOff.load()) setMt(act != 0);  // ikt toggleManual (saved, as ikt saves it)
    const float eco = g_apiReqEco.exchange(-1.0f);
    if (eco >= 0.0f && clampf(eco, 0.01f, 10.0f) != g_cfg.ecoRate)  // logged only on a change (called per frame too)
        g_cfg.ecoRate = clampf(eco, 0.01f, 10.0f), logf("api: eco rate %.3f", g_cfg.ecoRate);
    const int mode = g_apiReqMode.exchange(0);
    if (mode < 1 || mode > 3) return;
    // ikt setShiftMode: 1 sequential, 2 H-pattern, 3 automatic; not saved (ikt saves it with its other settings later,
    // MozaVI's menu does). Sequential and H are MozaVI's manual with [gearbox] HPattern off or on. With MT off only the
    // manual kind is kept (MT comes back on in the manual).
    // Logged and shown only when something changed: a mod may call this every frame to hold a mode (review).
    bool changed = false;
    if (mode != 3 && g_cfg.hPattern != (mode == 2)) g_cfg.hPattern = mode == 2, g_s.hSync = true, changed = true;
    const bool nowAuto = !g_manual.load() || g_ownAuto.load();
    if (!g_mtOff.load() && nowAuto != (mode == 3)) {
        if (g_s.drivingPrev) {
            // In the driver's seat: the shift-mode button's own switch (updateManual); already asked: nothing new.
            if (g_s.modeReq == 1) return;
            g_s.modeReq = 1;
            logf("api: shift mode %d", mode);
            return;
        }
        // Not driving: the switch updateManual makes, with no gear held (there is none out of the driver's seat).
        g_ownAuto.store(mode == 3 && g_cfg.iktAuto);
        g_manual.store(mode != 3 || g_cfg.iktAuto);
        g_s.autoPark = false, g_s.hSync = true;
        changed = true;
    }
    if (!changed) return;
    logf("api: shift mode %d", mode);
    notify(NL_INFO, mode == 3 ? "MozaVI: Automatic" : mode == 2 ? "MozaVI: H-pattern" : "MozaVI: Sequential");
}

// What the exports return until the next tick. veh: the vehicle the player is in (any seat; none on foot), as ikt's
// managed vehicle; driving: in its driver's seat.
void apiPublish(bool driving, const Vehicle& veh) {
    const bool own = driving && g_manual.load() && g_lock.load() >= 0;  // MozaVI holds this car's gearbox now
    g_apiActive.store(own);  // ikt: its gearbox patches are on (MT on, in a car)
    // ([input] OtherInputStock: the stock game drives, so no FakeNeutral and the game's automatic.)
    g_apiNeutral.store(!g_mtOff.load() && g_manual.load() && !g_stockInput && g_neutral.load());  // ikt FakeNeutral && MT on
    g_apiMode.store(g_mtOff.load() ? (g_cfg.hPattern ? 2 : 1)
                    : !g_manual.load() || g_ownAuto.load() || g_stockInput ? 3
                    : hPatternActive()                    ? 2
                                                          : 1);
    g_apiHint.store(own ? g_s.shiftHint : 0);
    g_apiEco.store(g_cfg.ecoRate);
    // ikt MT_Looking*: the look buttons held on the wheel (both left and right: back too).
    const bool live = g_in.has && nowMs() - g_in.at < 400;
    auto held = [&](int d) { return live && btnDown(d); };
    const bool l = held(g_cfg.btnLookLeft), r = held(g_cfg.btnLookRight), b = held(g_cfg.btnLookBack) || (l && r);
    g_apiLook.store((l ? 1 : 0) | (r ? 2 : 0) | (b ? 4 : 0));
    std::lock_guard<std::mutex> lock(g_apiVehLock);
    g_apiVeh = veh;
}

// [hardware] FromApp: take the app's Hardware card into the gearbox settings when its answer changes (and after a
// config load), so the ini and the menu still rule in between.
void applyAppHardware() {
    static int lastC = -1, lastS = -1, lastH = -1;
    static uint32_t epoch = ~0u;
    static bool savedUse = false, haveSaved = false;
    if (!g_cfg.hwFromApp) {
        lastC = lastS = lastH = -1;
        return;
    }
    if (epoch != g_hwEpoch) epoch = g_hwEpoch, lastC = lastS = lastH = -1, haveSaved = false;
    if (g_in.hwC >= 0 && g_in.hwC != lastC) {
        lastC = g_in.hwC;
        const bool on = lastC == 1;
        g_cfg.clutchPedal = on, g_cfg.autoClutch = !on, g_cfg.hPatternClutch = !on;
        logf("hardware (app): clutch pedal %s -> ClutchPedal=%d AutoClutch=%d HPatternClutch=%d", on ? "fitted" : "none",
             on ? 1 : 0, on ? 0 : 1, on ? 0 : 1);
    }
    if (g_in.hwS >= 0 && g_in.hwS != lastS) {
        lastS = g_in.hwS;
        const bool on = lastS == 1;
        if (!on) {
            if (!haveSaved) savedUse = g_cfg.useShifterForAuto, haveSaved = true;
            g_cfg.useShifterForAuto = false;
        } else if (haveSaved) {
            g_cfg.useShifterForAuto = savedUse, haveSaved = false;
        }
        g_cfg.hPattern = on;
        g_s.hSync = true;  // the slot held now is not a shift
        logf("hardware (app): H-shifter %s -> HPattern=%d UseShifterForAuto=%d", on ? "fitted" : "none", on ? 1 : 0,
             g_cfg.useShifterForAuto ? 1 : 0);
    }
    if (g_in.hwH >= 0 && g_in.hwH != lastH) {
        lastH = g_in.hwH;
        // 2026-12-18 (user): a fitted handbrake is analog ([pedals] HandbrakeAnalog on: the pull as it is, not on / off
        // at 55%); none: off (a button or the clutch pedal stands in).
        g_cfg.handbrakeAnalog = lastH == 1;
        logf("hardware (app): handbrake %s -> HandbrakeAnalog=%d",
             lastH == 1 ? "fitted (the app's handbrake pulls it)" : "none", lastH == 1 ? 1 : 0);
    }
}

void tick() {
    ++g_s.frame;
    pollControls();
    applyAppHardware();  // [hardware] FromApp
    pollKeyboard();  // [keys] Enable / [input] AutoDetect (menu::tick may open the menu: keys read before it)
    updateInput();   // [input] AutoDetect: the device that drives, and its pedals
    padLayerTick();  // [controller] Enable: the controller's taps, holds and clutch (needs the device above)
    menu::tick();
    driveLogStop();  // [debug] DriveLog switched off from the menu: close the file now, in or out of a car
    cmSocket(g_cfg.cmTelemetry);  // [telemetry] Codemasters: a socket only while on (the menu may switch it)
    apiRequests();                // MT_SetActive / MT_SetShiftMode / MT_SetAutoEcoRate from other mods
    // ikt's MT toggle (hold) and shift-mode button. The mode change itself is made in updateManual.
    // The toggle is read every tick (so a hold made on foot is used up, not saved for the next car) but acts only
    // from the driver's seat, below (ikt: update_manual_transmission returns before its toggle check unless the
    // player is available and the vehicle's driver). The menu row still works anywhere, as ikt's menu does.
    // [keys] Enable: ikt's keyboard keys add their presses to the buttons' (ikt's Toggle key acts on the press, not a
    // hold; ToggleH is the shift-mode button, ToggleCC / CCInc / CCDec the cruise buttons).
    static BtnSeen bToggle, bMode, bEngine;
    // [controller] Enable: the controller's holds add to them too (Toggle, ToggleShift, ToggleCC, CycleAssists; its
    // Engine hold below, as it only starts the engine unless ToggleEngine).
    const int togglePresses = newPresses(g_cfg.btnToggle, bToggle, true) + kbPresses(KB_TOGGLE) + g_pad.toggle;
    const int modePresses = newPresses(g_cfg.btnShiftMode, bMode) + kbPresses(KB_TOGGLEH) + g_pad.toggleH;  // applied below, only while driving (review)
    const int enginePresses = newPresses(g_cfg.btnEngine, bEngine) + kbPresses(KB_ENGINE);
    static BtnSeen bCruise, bCruiseUp, bCruiseDown;
    const int cruisePresses = newPresses(g_cfg.btnCruise, bCruise) + kbPresses(KB_CC) + g_pad.cc;
    const int cruiseSteps = newPresses(g_cfg.btnCruiseUp, bCruiseUp) - newPresses(g_cfg.btnCruiseDown, bCruiseDown) +
                            kbPresses(KB_CCINC) - kbPresses(KB_CCDEC);
    const int cruiseReq = g_s.cruiseReq;  // the menu's Active row (used up here, acted on only while driving)
    g_s.cruiseReq = 0;
    // The assist buttons: read every tick (a press on foot is used up), acted on from the driver's seat (ikt).
    static BtnSeen bAbs, bTcs, bEsp, bLsd, bCycle;
    const AssistPresses assistPresses{newPresses(g_cfg.btnToggleAbs, bAbs) + kbPresses(KB_ABS),
                                      newPresses(g_cfg.btnToggleTcs, bTcs) + kbPresses(KB_TCS),
                                      newPresses(g_cfg.btnToggleEsp, bEsp) + kbPresses(KB_ESC),
                                      newPresses(g_cfg.btnToggleLsd, bLsd),
                                      newPresses(g_cfg.btnCycleAssists, bCycle) + kbPresses(KB_CYCLE) + g_pad.cycle};
    // The car buttons' presses (lights, camera, radio): the same, acted on from the driver's seat.
    static BtnSeen bLights, bCamera, bRadioNext, bRadioPrev;
    static BtnSeen bHighBeam;
    g_highBeamPresses = newPresses(g_cfg.btnHighBeam, bHighBeam);
    static BtnSeen bWipers, bWiperSpeed;
    g_wiperPresses += newPresses(g_cfg.btnWipers, bWipers);
    g_wiperSpeedPresses += newPresses(g_cfg.btnWiperSpeed, bWiperSpeed);
    const CarPresses carPresses{newPresses(g_cfg.btnLights, bLights), newPresses(g_cfg.btnCamera, bCamera),
                                newPresses(g_cfg.btnRadioNext, bRadioNext), newPresses(g_cfg.btnRadioPrev, bRadioPrev)};
    wheelKeys();     // [keys]: wheel buttons as keyboard keys, in or out of a car (ikt)
    stopPadShake();  // [input] StopPadShake
    ensureBrakeHook();
    ensureThrottleHook();  // [pedals] PhysicsThrottle / BlipMode=match, [assists] TCSCutPath=hook
    const bool inFresh = g_in.has && nowMs() - g_in.at < 400;
    g_handbrakeHeld.store(inFresh && handbrakeIn() > (g_cfg.handbrakeAnalog ? 0.05f : 0.55f), std::memory_order_relaxed);
    g_clutchIn.store(driverClutch(), std::memory_order_relaxed);  // 0 in ikt's automatic (ikt ignores the clutch there)
    if (g_absHits.exchange(0)) g_s.absLampUntil = nowMs() + 300;
    if (g_tcsHits.exchange(0)) g_s.tcsLampUntil = nowMs() + 300;
    if (g_espHits.exchange(0)) g_s.espLampUntil = nowMs() + 300;  // ikt: ESP's lamp lights 300 ms, as ABS's
    if (g_lsdHits.exchange(0)) g_s.lsdLampUntil = nowMs() + 300;

    const Ped ped = vh::invoke<Entity>(N_PLAYER_PED_ID);
    const bool seated = ped.valid() && vh::invoke<bool>(N_IS_PED_SITTING_IN_ANY_VEHICLE, ped);
    const Vehicle veh = seated ? vh::invoke<Entity>(N_GET_VEHICLE_PED_IS_USING, ped, false) : Vehicle{};
    const uintptr_t vp = veh.valid() ? entityObject(veh) : 0;
    drawNpcInfo(ped, vp);  // [debug] NpcInfo: in or out of a car (before the on-foot return)
    if (ped.valid()) checkMaterials();  // once: is materials.h this game version's table?
    drawSurfaceLabels(ped, veh);  // [debug] SurfaceLabels: likewise
    if (!vp) {
        hidePlayerFpv(ped, false);  // [misc] HidePlayerInFPV: shown again
        carFileForVehicle(0, 0);    // on foot: MozaVI.ini's settings (ikt: no vehicle, no vehicle config)
        g_s.hndFor = g_s.hndGb = 0, g_hnd = HandlingInfo{};
        g_s.lastVehObj = 0;  // item 38: getting back in counts as a new car
        // [engine] DisableAutostart: the car being entered, for the drivetrain hook (else 0, as before).
        g_playerWheel0.store(disableAutostartOnFoot(ped), std::memory_order_relaxed);
        g_playerDriving.store(false, std::memory_order_relaxed);
        leaveEngineRunning(Vehicle{}, false, -1.0f);  // [engine] LeaveEngineRunning: the tap's "on" after getting out
        g_steerUntil.store(0, std::memory_order_relaxed);
        g_lock.store(-1), g_shiftStart.store(0);
        g_s.drivingPrev = false;
        syncPaddles(), g_s.modeReq = 0;
        cruiseOff(false), g_s.cruiseLast = 0;  // CruiseResume: a new drive
        g_s.parkBrake = false;                 // [buttons] ParkingBrakeSpeed: a new car
        for (auto& w : g_playerWheels) w.store(0, std::memory_order_relaxed);
        hudSet(HudData{});  // out of the car: the HUD goes at once
        g_evPowerOn.store(false, std::memory_order_relaxed);
        apiPublish(false, Vehicle{});
        autoFirstPerson(false, DOM_ROAD);  // [camera] AutoFirstPerson: out of the car, F7 back
        emitIdle();
        return;
    }
    // Per-vehicle settings (port plan 8.22): the car file for this model, chosen when the vehicle changes (ikt
    // setVehicleConfig on a vehicle change, in any seat).
    if (vp != g_carVehObj) carFileForVehicle(vp, vh::invoke<Hash>(N_GET_ENTITY_MODEL, veh));
    const Entity driver = vh::invoke<Entity>(N_GET_PED_IN_VEHICLE_SEAT, veh, -1);
    const bool driving = driver.valid() && entityObject(driver) == entityObject(ped);
    if (togglePresses > 0 && driving) setMt(g_mtOff.load());  // ikt: only in a vehicle, in the driver's seat
    if (modePresses && driving && !g_mtOff.load()) g_s.modeReq = (g_s.modeReq + modePresses) & 1;
    if (driving && !g_s.drivingPrev) {  // got into the driver's seat: a new start (N), whatever the mode (review)
        g_s.entered = true;
        // [input] OtherInputStock: the wheel gets in as a new start; a car entered while the pad drives stock keeps the
        // carry-on (g_stockInput is still last tick's device here).
        if (!g_stockInput) g_fromStock = false;
        g_s.keyOff = g_s.stalled = false, g_s.stallProgress = 0;
        disableAutostartOnEntry(vp);  // [engine] DisableAutostart: an engine off on getting in stays off (keyOff)
    }
    if (!driving) cruiseOff(false), g_s.cruiseLast = 0;
    g_s.drivingPrev = driving;
    g_playerDriving.store(driving, std::memory_order_relaxed);  // ikt: assists only for the driver

    // [steering] IktDomains (ikt, plan 5.32 / 8.33): aircraft and trains are left to the game (no MozaVI controls,
    // steering, gearbox, HUD or force feedback telemetry), as out of a car; boats keep the wheel and pedals.
    uint32_t vtype = 0;
    const int domain = vehDomain(vp, &vtype);
    if (driving && vp != g_s.lastVehObj)
        logf("vehicle: model type %d (%s)%s", static_cast<int>(vtype), kDomainName[domain],
             g_cfg.iktDomains && domain != DOM_ROAD ? (domain == DOM_WATER ? ", controls only (IktDomains)"
                                                                            : ", left to the game (IktDomains)")
                                                    : "");
    g_s.domain = domain;
    // [steering] WheelOnBikes off: a two-wheeler (by its wheel count, as SimpleBike: no bike-model native in this
    // build) is left to the game like an aircraft, in third person.
    bool bikeToGame = false;
    if (!g_cfg.wheelOnBikes && driving && domain == DOM_ROAD) {
        const uintptr_t bwc = wheelComponent(rd<uint32_t>(vp + 0x9c));
        bikeToGame = bwc && rd<int>(bwc + 0x94) == 2;
        if (bikeToGame && vp != g_s.lastVehObj) logf("vehicle: a two-wheeler, left to the game (WheelOnBikes=0)");
    }
    if (bikeToGame) autoFirstPerson(false, domain);  // [camera] AutoFirstPerson: back to third person
    if (bikeToGame || (g_cfg.iktDomains && driving && (domain == DOM_AIR || domain == DOM_RAIL))) {
        // Logged once; a later car, or this one with the option turned off, starts fresh (resumeReset: the last-tick
        // velocities and body damage are not updated here, so they still belong to the car before).
        g_s.lastVehObj = vp;
        g_s.resumeReset = true;
        hidePlayerFpv(ped, false);
        g_playerWheel0.store(0, std::memory_order_relaxed);
        g_playerDriving.store(false, std::memory_order_relaxed);
        g_steerUntil.store(0, std::memory_order_relaxed);
        g_lock.store(-1), g_shiftStart.store(0);
        syncPaddles(), g_s.modeReq = 0;
        cruiseOff(false);
        for (auto& w : g_playerWheels) w.store(0, std::memory_order_relaxed);
        hudSet(HudData{});
        apiPublish(false, veh);
        emitIdle();
        return;
    }
    // [misc] PlayerCheck (ikt PlayerAvailable, plan 8.30 / 7.28): while the player is dead, being arrested or not
    // playing, MozaVI pauses: no controls, no shifts (presses meanwhile are dropped), no HUD, idle telemetry. The gear
    // pin stays as it is (ikt does not release the gear either), so the car carries on in it afterwards.
    if (g_cfg.playerCheck && driving) {
        const bool avail = playerAvailable(ped);
        if (avail != g_s.playerAvail) logf("player %s (PlayerCheck)", avail ? "available again" : "not available: paused");
        g_s.playerAvail = avail;
        if (!avail) {
            // The vehicle line above is logged once per pause; afterwards the car starts fresh (resetPerCar), so the
            // idle telemetry's zeroed velocities do not read as a crash.
            g_s.lastVehObj = vp;
            g_s.resumeReset = true;
            hidePlayerFpv(ped, false);
            g_playerDriving.store(false, std::memory_order_relaxed);
            g_steerUntil.store(0, std::memory_order_relaxed);
            syncPaddles(), g_s.modeReq = 0;
            hudSet(HudData{});
            apiPublish(false, veh);
            emitIdle();
            return;
        }
    } else {
        g_s.playerAvail = true;
    }
    // [gearbox] IgnoreShiftsUI, and [controller] IgnoreShiftsUI while the controller layer is on: the phone (ikt
    // isUIActive); read only with one of them on.
    g_phoneOpen = false;
    if ((g_cfg.ignoreShiftsUi || (g_cfg.ctrlEnable && g_cfg.ctrlIgnoreShiftsUi) || g_cfg.btnPhone > 0) && driving) {
        static const bool ok = nativeOk(N_IS_PED_RUNNING_MOBILE_PHONE_TASK, "ignore shifts (phone)");
        g_phoneOpen = ok && vh::invoke<bool>(N_IS_PED_RUNNING_MOBILE_PHONE_TASK, ped, false);
    }
    hidePlayerFpv(ped, driving);
    autoFirstPerson(driving, domain);  // [camera] AutoFirstPerson
    wheelBoneTick(vp, driving);  // [steering] WheelFollowsRim
    carControlsTick(vp, driving);  // [buttons] HighBeam
    wipersTick(driving);  // [buttons] Wipers / WiperSpeed
    // A boat with IktDomains: the wheel and pedals only (ikt wheelControlWater), no gearbox and no HUD.
    const bool roadCar = !(g_cfg.iktDomains && domain == DOM_WATER);

    // Body: basis rows (right, forward, up) and velocities.
    float basis[3][4];
    copyGuarded(basis, vp + 0x40, sizeof basis);
    const Vector3 lv = vh::invoke<Vector3>(N_GET_ENTITY_SPEED_VECTOR, veh, true);  // x right, y forward, z up
    const Vector3 wv = vh::invoke<Vector3>(N_GET_ENTITY_SPEED_VECTOR, veh, false);
    const Vector3 rv = vh::invoke<Vector3>(N_GET_ENTITY_ROTATION_VELOCITY, veh);  // world space
    const float speed = vh::invoke<float>(N_GET_ENTITY_SPEED, veh);
    const float yawRate = dot3(basis[2], rv), pitchRate = dot3(basis[0], rv), rollRate = dot3(basis[1], rv);
    if (driving && (vp != g_s.lastVehObj || g_s.resumeReset)) {  // item 38: another car (ikt update_vehicle)
        if (g_s.lastVehObj && !g_s.resumeReset) logf("vehicle changed: steering and per-car state reset");
        // Straight from another car's seat (no on-foot tick between): that car's gear is not taken over; the gear is
        // taken afresh from this car's gearbox once the drivetrain hook has stepped it (g_drvWheel0 below).
        if (vp != g_s.lastVehObj && g_s.lastVehObj) {
            g_lock.store(-1), g_shiftStart.store(0);
            g_s.entered = true, g_s.limSince = 0;
        }
        g_s.lastVehObj = vp, g_s.resumeReset = false;
        resetPerCar(lv, wv, speed);
    }

    // Wheels.
    const uintptr_t wc = wheelComponent(rd<uint32_t>(vp + 0x9c));
    uintptr_t wheels[kMaxWheels] = {};
    int nw = 0, wheelsDown = 0;
    if (wc) {
        const int n = rd<int>(wc + 0x94);
        const uintptr_t arr = rd<uintptr_t>(wc + 0x98);
        if (n > 0 && n <= 10 && arr > 0x10000) {
            nw = n < kMaxWheels ? n : kMaxWheels;
            for (int i = 0; i < nw; ++i) {
                wheels[i] = rd<uintptr_t>(arr + i * 8);
                if (rd<uint32_t>(wheels[i] + W_CONTACT) != 0) ++wheelsDown;
            }
        }
    }
    g_playerWheel0.store(wheels[0], std::memory_order_relaxed);
    for (int i = 0; i < 6; ++i) g_playerWheels[i].store(i < nw ? wheels[i] : 0, std::memory_order_relaxed);
    tyreProbeTick(driving, wheels, nw);  // logs the tyre data once per car
    g_bike = nw == 2;  // [gearbox] SimpleBike: ikt's bike class, by its two wheels (no bike-model native in this build)

    // Engine and gearbox, while the drivetrain hook keeps seeing this car.
    const uint32_t seq = g_drvSeq.load(std::memory_order_relaxed);
    g_s.drvStale = seq != g_s.lastDrvSeq ? 0 : g_s.drvStale + 1;
    g_s.lastDrvSeq = seq;
    // ikt resets on a pause (plan 8.36). The stale count alone notices it only after 30 ticks (~1.6 s), so the pause
    // key (either of its two controls, player or frontend group) lets go at once, until the drivetrain moves again: a
    // paused game runs no physics, and that is the moment it is back. A press that pauses nothing costs one tick (the
    // drivetrain moves on at once; updateManual resumes in the held gear).
    if (g_s.paused && seq != g_s.pauseSeq) g_s.paused = false;
    if (driving && !g_s.paused) {
        bool p = false;
        for (const int grp : {0, 2})
            for (const Hash a : {IN_PAUSE, IN_PAUSE_ALT}) p = p || vh::invoke<bool>(N_IS_CONTROL_JUST_PRESSED, grp, a);
        if (p) {
            g_s.paused = true, g_s.pauseSeq = seq;
            logf("gearbox: pause key, gear pin released until the drivetrain moves");
        }
    }
    // ...and only while what the hook last published is this car's (g_drvWheel0).
    const bool drvMine = wheels[0] && g_drvWheel0.load(std::memory_order_acquire) == wheels[0];
    const bool drvLive = g_hooked && g_s.drvStale < 30 && !g_s.paused && drvMine;
    if (driving && drvLive != g_s.drvLivePrev) {  // the drivetrain hook stopped (or started) seeing this car
        logf("drivetrain %s (gearbox %llx)",
             drvLive         ? "seen again"
             : g_s.paused    ? "paused"
             : !drvMine      ? "not yet seen for this car"
                             : "quiet for 30 frames",
             static_cast<unsigned long long>(g_gearbox.load()));
        g_s.drvLivePrev = drvLive;
    }
    float rpm = 0, engineRadS = -1;
    int gear = 0;
    g_s.inReverse = false;
    if (drvLive) {
        const uintptr_t eng = g_engine.load(std::memory_order_relaxed);
        const uintptr_t gb = g_gearbox.load(std::memory_order_relaxed);
        engineRadS = rd<float>(eng + E_SPEED);
        const float top = rd<float>(eng + E_TOP), idle = rd<float>(eng + E_IDLE);
        if (top > idle + 1.0f && idle > 0) {
            // GTA V's CurrentRPM: 0.2 at idle, 1.0 at the limiter.
            rpm = engineRadS < 1.0f ? 0.0f : clampf(0.2f + 0.8f * (engineRadS - idle) / (top - idle), 0.0f, 1.0f);
        }
        const int engaged = rd<int>(gb + G_ENGAGED), rev = rd<int>(gb + G_REVERSE), first = rd<int>(gb + G_FIRST);
        gear = engaged == rev ? 0 : engaged - first + 1;  // GTA V: 0 = reverse
        g_s.inReverse = nw > 0 && engaged == rev;  // AutoLookBack (ikt: a vehicle with gears, in R; any mode)
        // Hold a gear only while the player drives and the app is live; otherwise the game shifts as stock.
        // Not on vehicles without wheels (helicopters, planes, boats): those stay the game's (ikt: road domain only).
        // [input] AutoDetect: with the keyboard or a controller driving, the app need not be live.
        // [input] OtherInputStock: the controller or keyboard drives the stock game, so the gear pin is let go below.
        // [gearbox] ElectricStock: an electric car has no gears to hold (ikt: no clutch, stall, creep, limiter,
        // damage or H check); the game's own single-speed drive goes on, the pedals and assists as for the stock box.
        {
            const int el = vehIsElectric(vp);
            g_evPowerOn.store(el == 1 && driving, std::memory_order_relaxed);  // the dash's power meter
            const bool wasElectric = g_s.electric;
            g_s.electric = g_cfg.electricStock && el == 1;
            static uintptr_t loggedFor = 0;
            if (driving && loggedFor != vp) {
                loggedFor = vp;
                const uint32_t idx = rd<uint32_t>(rd<uintptr_t>(vp + 0x20) + 0x5c);
                logf("vehicle: %s (model index %u, model %08x)%s",
                     el == 1 ? "electric" : el == 0 ? "not electric" : "electric unknown", idx,
                     vh::invoke<uint32_t>(N_GET_ENTITY_MODEL, veh),
                     g_s.electric ? "; MozaVI's gearbox stands aside (the game's single-speed drive)" : "");
            }
            if (g_s.electric && !wasElectric && g_manual.load()) notify(NL_INFO, "MozaVI: Electric, single speed");
        }
        if (driving && nw > 0 && roadCar && !g_stockInput && !g_s.electric &&
            (g_otherInput || (g_in.has && nowMs() - g_in.at < 400))) {
            // A car file's StartMode (or the mode from before one, on leaving it): asked for as the shift-mode
            // button would, once MT is on and the gearbox is MozaVI's to switch.
            if (g_s.carModeWant >= 0 && !g_mtOff.load()) {
                if (g_s.carModeWant != (g_manual.load() && !g_ownAuto.load() ? 0 : 1)) g_s.modeReq = 1;
                g_s.carModeWant = -1;
            }
            updateManual(gb, engaged, rev, first, top, speed);
        } else {
            g_lock.store(-1), g_shiftStart.store(0), syncPaddles(), g_s.modeReq = 0;
        }
        g_s.gbRev = rev, g_s.gbFirst = first;
        if (gear < 0 || gear > 12) gear = 0;
    } else {
        // The drivetrain went stale (a loading screen, the car gone) or the game paused: let go of the gear pin, as ikt
        // resets on a pause, so a stale gearbox pointer (perhaps reused by another car by now) is never written. The
        // gear is kept in heldGear, so the same car carries on in it when the drivetrain is seen again (updateManual:
        // "resumed").
        if (g_lock.load() >= 0) {
            if (g_manual.load()) {
                holdGear();
                logf("gearbox: drivetrain stale, gear pin released (held: index %d%s)", g_s.heldGear,
                     g_s.heldNeutral ? ", N" : "");
            }
            g_lock.store(-1), g_shiftStart.store(0);
        }
        syncPaddles(), g_s.modeReq = 0;  // presses made meanwhile are dropped, as on foot
    }

    // The handling reader (plan 9.16): this car's handling, read when the car or its gearbox pointer changes (the
    // drivetrain hook finds a new car's a tick or more after it is entered); the steering lock again while unread.
    {
        const uintptr_t gbNow = drvLive ? g_gearbox.load(std::memory_order_relaxed) : 0;
        const bool fresh = vp != g_s.hndFor || gbNow != g_s.hndGb;
        if (fresh || (!g_hnd.steerLock && g_s.frame % 20 == 0)) {
            readHandling(gbNow, wheels[0]);
            g_s.hndFor = vp, g_s.hndGb = gbNow;
            if (fresh && gbNow && driving)
                logf("handling: clutch rate %.2f (down x%.2f; shifts %d / %d ms), game shift timers %.3f / %.3f, waits "
                     "for revs %d, steering lock %.1f deg, own copy: drivetrain %d wheels %d%s",
                     g_hnd.clutchRate, g_hnd.downScale, shiftLenMs(gbNow, true), shiftLenMs(gbNow, false), g_hnd.gameUp,
                     g_hnd.gameDown, g_hnd.waitRevs, g_hnd.steerLock * 57.29578f, g_hnd.drvOwn, g_hnd.wheelsOwn,
                     g_hnd.drvChecked ? "" : " (drivetrain vtable not as expected)");
        }
    }

    if (enginePresses > 0 && driving) engineButton(veh, engineRadS);
    // [controller] Engine (ikt startStopEngine): the hold starts a stopped engine; it stops a running one only with
    // ToggleEngine.
    else if (g_pad.engine > 0 && driving && (g_cfg.ctrlToggleEngine || engineOff(engineRadS))) engineButton(veh, engineRadS);
    leaveEngineRunning(veh, driving, drvLive ? engineRadS : -1.0f);  // [engine] LeaveEngineRunning (any seat)

    // MozaVI's own HUD window (hud.cpp): gear, mode, speed, RPM bar, as ikt's HUD.
    float engineRpmReal = 0, redlineRpm = 0;  // also for the telemetry ("engineRpm", "redline")
    // For the Codemasters packet ([telemetry] Codemasters): the gear as a number (0 N, -1 R), the top gear's number and
    // the idle speed in rpm (0 unknown).
    int gearNum = 0, topGearNum = 0;
    float idleRpm = 0;
    HudData h;  // handed to the HUD thread below, once the wheel speed is known ([hud] SpeedoUseDrivetrain)
    {
        // ikt: only in a road vehicle (wheels, as updateManual's nw > 0); [hud] Always=1 keeps every vehicle.
        h.show = driving && roadCar && (g_cfg.hudAlways || nw > 0);
        // [input] OtherInputStock: while the controller or keyboard drives the stock game, show the game's gearbox.
        const bool mtShown = g_manual.load() && !g_stockInput && !g_s.electric;
        h.gameGearbox = !mtShown;
        h.mode = mtShown && !g_ownAuto.load() ? (hPatternActive() ? 'H' : 'S') : 'A';
        const int rev = g_s.gbRev, first = g_s.gbFirst;
        const uintptr_t gb = g_gearbox.load(std::memory_order_relaxed);
        const int count = drvLive && gb ? rd<int>(gb + G_COUNT) : 0;
        int idx = -1;
        if (g_manual.load() && g_lock.load() >= 0) idx = g_shiftStart.load() ? g_next.load() : g_lock.load();
        else if (drvLive && gb) idx = rd<int>(gb + G_ENGAGED);
        // handbrake (ikt: P first), or P selected with the P / R / N / D buttons ([gearbox] UseShifterForAuto)
        const bool park = mtShown && g_ownAuto.load() && g_s.autoPark && g_neutral.load();
        const bool fakeN = mtShown && g_neutral.load();  // MozaVI's N (not while the stock game drives)
        if ((g_in.has && nowMs() - g_in.at < 400 && handbrakeIn() > 0.55f && !g_stockInput) || park || g_s.parkBrake) h.gear = 'P';
        else if (idx < 0) h.gear = 'N';
        else if (fakeN) h.gear = 'N';
        else if (idx == rev) h.gear = 'R';
        else h.gear = static_cast<char>('0' + std::clamp(idx - first + 1, 0, 9));
        h.topGear = h.gear >= '1' && h.gear <= '9' && count > 1 && idx == count - 1;
        gearNum = idx < 0 || fakeN ? 0 : idx == rev ? -1 : std::max(0, idx - first + 1);
        topGearNum = count > first ? count - first : 0;
        h.rpm = rpm;
        if (drvLive) {  // real rpm for the rev counter: engine rad/s * 60 / 2 pi
            const uintptr_t eng = g_engine.load(std::memory_order_relaxed);
            h.engineRpm = std::max(0.0f, engineRadS) * 9.5492966f;
            h.maxRpm = rd<float>(eng + E_TOP) * 9.5492966f;
            if (!(h.maxRpm > 500.0f && h.maxRpm < 30000.0f)) h.maxRpm = 0;
            idleRpm = h.maxRpm > 0 ? std::max(0.0f, rd<float>(eng + E_IDLE)) * 9.5492966f : 0.0f;
        }
        // An electric car (the game keeps its engine at idle): the dash's power meter. The power as a share of the
        // most this car has drawn since it was entered; regen (the brakes' share of that, x 0.25) down to -0.25.
        if (g_evPowerOn.load(std::memory_order_relaxed)) {
            static uintptr_t peakFor = 0;
            static float peak = 0;
            if (peakFor != vp) peakFor = vp, peak = 0;
            const float dp = g_evDrivePow.load(std::memory_order_relaxed), bp = g_evBrakePow.load(std::memory_order_relaxed);
            peak = std::max(peak, dp);
            h.electric = true;
            h.power = peak > 0 ? clampf(dp / peak - 0.25f * std::min(1.0f, bp / peak), -0.25f, 1.0f) : 0.0f;
            h.rpm = std::max(0.0f, h.power);  // the ikt style's bar
            if (h.gear >= '1' && h.gear <= '9') h.gear = 'D', h.topGear = false;  // one speed: D, as an EV's dash
        }
        engineRpmReal = h.engineRpm, redlineRpm = h.maxRpm;
        h.limiter = g_s.limCut || rpm >= 0.995f;
        h.stall = g_s.stallProgress;
        h.stalled = g_s.stalled;
        // [hud] DsProtStyle: "TOO FAST" on the HUD only in the text style (flash: drawn by ViceHook below; off: none).
        h.refused = g_cfg.dsProtStyle == 0 && nowMs() < g_s.refusedUntil;
        h.speedMs = speed;
        h.unit = g_hudLayout.speedUnit;
        h.absLamp = nowMs() < g_s.absLampUntil;
        h.tcsLamp = nowMs() < g_s.tcsLampUntil;
        h.limiterLamp = g_s.limiterActive;
        h.cruiseSet = g_s.cruiseOn ? g_s.cruiseSet : 0.0f;
        // BRK lamp and ikt's lamp row ([hud] BrkLamp, LampList). ikt: BRK on the game's handbrake or an analog one
        // over 1%; here MozaVI's handbrake as injected (55%, or 1% with HandbrakeAnalog). ikt shows ABS's lamp for
        // its ABS or the car's own, and ESC for its ESP. LSD: MozaVI's dash lamp (ikt shows the LSD in its menu only).
        h.handbrake = g_in.has && nowMs() - g_in.at < 400 && handbrakeIn() > (g_cfg.handbrakeAnalog ? 0.01f : 0.55f);
        bool nativeAbs = false;
        for (int i = 0; i < nw; ++i) nativeAbs |= (rd<uint64_t>(wheels[i] + W_FLAGS) & WF_NATIVE_ABS) != 0;
        h.absOn = g_cfg.abs || nativeAbs;
        h.tcsOn = g_cfg.tcs;
        h.espOn = g_cfg.esp;
        h.espLamp = nowMs() < g_s.espLampUntil;
        h.lsdOn = g_cfg.lsd;
        h.lsdLamp = nowMs() < g_s.lsdLampUntil;
        h.lcState = g_cfg.launchControl ? g_s.lcState : 0;
        // ikt: while launch control controls the launch with TCS off, the TCS lamp lights (and is in the list).
        if (g_s.lcState == 3 && !g_cfg.tcs) h.tcsOn = h.tcsLamp = true;
        // [hud] ShiftHint: last tick's indicator (gearboxExtras runs later in the tick), only while MozaVI shifts (and
        // only with the option on, so the HUD does not repaint for it otherwise).
        h.shiftHint = g_hudLayout.shiftHint && g_manual.load() && g_lock.load() >= 0 ? g_s.shiftHint : 0;
    }

    // Wheel speed (Bridge.cs: SHVDN WheelSpeed, the dashboard's drive-wheel speed: a mean of the driven wheels; no
    // native or field for it found in GTA VI). Here the same: the mean surface speed of the driven wheels, flagged by
    // bit 0x10 of wheel +0x1198 (GTA V's layout, per ikt's Manual Transmission: 0x2 left, 0x4 handbrake, 0x8 steered,
    // 0x10 driven; confirmed 2026-12-09 in a burnout recording, where only the spinning rear pair had it). If no wheel
    // is flagged, the mean of all wheels.
    // Tried and dropped 2026-12-09: drivetrain sim state +0x10a8 matched the driven wheels in one recording, but the
    // drivetrain hook's ctx +0x10 is not one fixed object (it changes between calls), and on another car (0xff884488)
    // it read 0 while driving at 8-10 m/s, so slip sat at 1 and the wheel rumbled at low speed.
    float drivenRadius = 0;
    float wheelSpeed = speed, steerAngle = 0, heatSum = 0, surf[kMaxWheels] = {};
    const float signedSpeed = lv.y;
    const uint64_t t = nowMs();
    const float dt = g_s.prevT ? clampf((t - g_s.prevT) / 1000.0f, 0.004f, 0.25f) : 1.0f / 60.0f;
    for (int i = 0; i < nw; ++i) {
        const float r = rd<float>(wheels[i] + W_RADIUS);
        const float surfaceSpeed = rd<float>(wheels[i] + W_SPIN) * (r > 0.05f && r < 2.0f ? r : 0.35f);
        surf[i] = surfaceSpeed;
        // Bridge.cs SampleTireHeat: mean of clamp((temp - 20) / 40, 0, 1) over the wheels. Same formula; GTA VI's
        // scale differs (rest ~11, burnout ~179 vs GTA V ~20 / ~59), so a burnout still reads 1 and rest 0.
        const float temp = rd<float>(wheels[i] + W_TEMP);
        if (std::isfinite(temp)) heatSum += clampf((temp - 20.0f) / 40.0f, 0.0f, 1.0f);
        const int16_t bone = rd<int16_t>(wheels[i] + W_BONE);
        if (bone == 0x1e) steerAngle = rd<float>(wheels[i] + W_STEER);
    }
    if (nw > 0) {
        float drivenSum = 0, allSum = 0;
        int nDriven = 0;
        for (int i = 0; i < nw; ++i) {
            allSum += surf[i];
            if (rd<uint32_t>(wheels[i] + W_FLAGS) & 0x10) {
                drivenSum += surf[i], ++nDriven;
                drivenRadius = rd<float>(wheels[i] + W_RADIUS);
            }
        }
        wheelSpeed = std::fabs(nDriven ? drivenSum / nDriven : allSum / nw);
    }
    // [hud] SpeedoUseDrivetrain=1 (ikt UseDrivetrain on a car with no dash speedo): the driven wheels' mean speed.
    if (g_cfg.speedoDrivetrain && nw > 0) h.speedMs = wheelSpeed;
    // [hud] WheelPedalDisplay (ikt drawInputWheelInfo): shown in the driver's seat of a road vehicle or boat (ikt's
    // domains; any vehicle with [hud] Always) while the wheel is the input, or always with AlwaysSteeringWheelInfo.
    // The rim as ikt: the wheel's position x half its rotation (ikt AngleMax x (SteerVal - 0.5), SteerVal 0..1) while
    // the app's input is live; otherwise 90 degrees x the game's own steering (ikt: 90 x the steering input).
    // The pedals as MozaVI reads them: throttle and brake (the keyboard's or controller's with [input] AutoDetect) and
    // the driver's clutch (pedal, button or key; with ClutchPedal=0 the third pedal is the handbrake, not shown).
    {
        const bool appLive = g_in.has && nowMs() - g_in.at < 400;
        h.wheelShow = driving && (domain == DOM_ROAD || domain == DOM_WATER || g_cfg.hudAlways) &&
                      (!g_otherInput || g_hudLayout.wheelAlways);
        if (h.wheelShow) {
            const float range = g_cfg.wheelRange >= 90.0f ? g_cfg.wheelRange : g_in.wheelAngle >= 90.0f ? g_in.wheelAngle : 900.0f;
            const float gameSteer = clampf(-steerAngle / g_s.steerSeenMax, -1.0f, 1.0f);
            h.rimDeg = appLive && !g_otherInput ? g_in.steer * range / 2.0f : 90.0f * gameSteer;
            h.throttle = g_otherInput || appLive ? g_in.throttle : 0.0f;
            h.brake = g_otherInput || appLive ? g_in.brake : 0.0f;
            h.clutch = driverClutchRaw();
        }
    }
    hudSet(h);
    // ikt's speed estimates (plan 9.13), before the last tick's velocity is replaced below.
    updateSpeedEstimates(wheels, nw, surf, lv.y, g_s.prevLv.y, dt, g_s.prevT != 0);
    // For the gearbox extras (ikt's stall / creep / engine brake / automatic).
    // Skid (ikt isSkidding), as the largest slip in m/s; the automatic compares it with ikt's threshold (2.4, ATCU 3.5).
    // SkidLockExclude=0 (MozaVI's older test): the driven-wheel mean, and each driven wheel, against the body's
    // forward speed (along), with the body's sideways speed across. A wheel locked under braking counts as a skid.
    // SkidLockExclude=1 (ikt, default): (a) the mean speed of the wheels that are not locked (ikt: no spin, loaded,
    // braked) nor slower than half the fastest wheel, against the body's forward speed; or (b) a driven wheel's own
    // slip vector (ikt GetWheelTractionVectorLength): along, its surface speed against its contact's longitudinal
    // velocity (W_VLONG, the game's own slip uses the same pair); across, the body's sideways speed (no per-wheel one
    // known). As in ikt, (b) still counts a locked driven wheel (its slip vector is long); only (a) leaves locks out.
    auto slipOf = [&](float along) { return std::hypot(along, lv.x); };
    WheelSum ws{wheelSpeed, lv.y < 0 ? -wheelSpeed : wheelSpeed, lv.y, nw ? 1e9f : 0.0f, true,
                g_cfg.skidLockExclude ? 0.0f : slipOf(wheelSpeed - std::fabs(lv.y)), drivenRadius};
    float fastest = 0, nonLockSum = 0, allAbsSum = 0;
    int nonLockN = 0;
    const bool brakingNow = (g_in.has && g_in.brake > 0.05f) || handbrakeIn() > 0.05f;
    for (int i = 0; i < nw; ++i) fastest = std::max(fastest, std::fabs(surf[i]));
    for (int i = 0; i < nw; ++i) {
        ws.minAbsSurf = std::min(ws.minAbsSurf, std::fabs(surf[i]));
        const bool down = rd<uint32_t>(wheels[i] + W_CONTACT) != 0;
        if (g_cfg.skidLockExclude) {
            allAbsSum += std::fabs(surf[i]);
            const bool locked = brakingNow && down && std::fabs(lv.y) > 0.01f &&
                                std::fabs(rd<float>(wheels[i] + W_SPIN)) < 1e-3f;
            if (!locked && std::fabs(surf[i]) >= fastest / 2.0f) nonLockSum += std::fabs(surf[i]), ++nonLockN;
        }
        if (rd<uint32_t>(wheels[i] + W_FLAGS) & 0x10) {
            if (!down) ws.drivenDown = false;
            if (!g_cfg.skidLockExclude) ws.skidSlip = std::max(ws.skidSlip, slipOf(std::fabs(surf[i]) - std::fabs(lv.y)));
            else if (down) ws.skidSlip = std::max(ws.skidSlip, slipOf(surf[i] - rd<float>(wheels[i] + W_VLONG)));
        }
    }
    if (g_cfg.skidLockExclude && nw > 0) {
        const float nonLock = nonLockN ? nonLockSum / nonLockN : allAbsSum / nw;  // ikt: all wheels if none is left
        ws.skidSlip = std::max(ws.skidSlip, std::fabs(nonLock - std::fabs(lv.y)));
    }
    g_s.wheelSpeedPrev = wheelSpeed, g_s.fwdPrev = lv.y, g_s.radiusPrev = drivenRadius;
    if (std::fabs(steerAngle) > g_s.steerSeenMax && std::fabs(steerAngle) < 1.2f) g_s.steerSeenMax = std::fabs(steerAngle);

    // Accelerations from the local velocity. Bridge.cs sends a velocity change across 2 frames x 60, which at 60 fps
    // is 2x the true acceleration; the app's effects and the collision thresholds below are tuned to that, so the
    // true value (real dt) is doubled to match. User asked for the doubling after weak hits (2026-12-09).
    // Once per frame (~20/s under ViceHook) is as fine as this gets: the physics component's velocity (0x1450bb780
    // (entity +0x9c) +0x80, what GET_ENTITY_SPEED_VECTOR reads) was sampled on every physics step (~100/s) and
    // changed only ~20 times/s, so the game updates it once per frame too (tested 2026-12-09).
    constexpr float kBridgeAccelScale = 2.0f;
    float accelFwd = (lv.y - g_s.prevLv.y) / dt;
    float accelLat = (lv.x - g_s.prevLv.x) / dt;
    float accel = (speed - g_s.prevSpeed) / dt;
    float vertDelta = (wv.z - g_s.prevVert) / dt;
    accelFwd *= kBridgeAccelScale;
    accelLat *= kBridgeAccelScale;
    accel *= kBridgeAccelScale;
    vertDelta *= kBridgeAccelScale;
    g_s.prevLv = lv;
    g_s.prevSpeed = speed;
    g_s.prevVert = wv.z;
    g_s.prevT = t;

    const float steerOut = g_in.has ? g_in.steer : clampf(-steerAngle / g_s.steerSeenMax, -1, 1);
    const float throttle = g_in.has ? g_in.throttle : 0.0f;
    const float brake = g_in.has ? g_in.brake : 0.0f;

    // Slip as Bridge.cs EstimateSlip, with the real drive-wheel speed.
    float wheelSlip = 0;
    if (speed > 1.2f || wheelSpeed > 1.2f)
        wheelSlip = clampf(std::fabs(wheelSpeed - speed) / std::fmax(2.5f, std::fmax(speed, wheelSpeed)), 0, 1);
    if (std::fabs(yawRate) > 0.65f && speed > 4) wheelSlip = std::fmax(wheelSlip, std::fmin(0.75f, (std::fabs(yawRate) - 0.65f) / 2));
    if (brake > 0.75f && speed > 3 && wheelSpeed < speed * 0.55f) wheelSlip = std::fmax(wheelSlip, clampf((brake - 0.75f) * 0.85f, 0, 0.7f));

    const bool airborne = !vh::invoke<bool>(N_IS_VEHICLE_ON_ALL_WHEELS, veh);
    if (nw == 0) wheelsDown = airborne ? 2 : 4;

    // Surface.
    updateSurfaces(veh, basis[0]);
    const char* surfL = surfaceName(g_s.mat[0], g_s.hit[0]);
    const char* surfMid = surfaceName(g_s.mat[1], g_s.hit[1]);
    const char* surfR = surfaceName(g_s.mat[2], g_s.hit[2]);
    const char* surface = combineSurface(surfL, surfMid, surfR);
    showSurfaces(surface);

    // Bump: body heave, as Bridge.cs.
    float bump = clampf(std::fabs(vertDelta) / 10.0f, 0, 1);
    if (bump < 0.055f) bump = 0;
    if (brake > 0.32f && std::fabs(steerOut) < 0.14f) bump *= std::fmax(0.12f, 1 - (brake - 0.32f) * 0.95f);
    if (g_s.prevWheelsDown < 3 && wheelsDown >= 3 && speed > 2) bump = std::fmax(bump, clampf(speed / 22, 0.2f, 0.75f));
    if (std::strcmp(surfMid, g_s.prevSurfMid) != 0 && speed > 3) bump = std::fmax(bump, 0.22f);
    g_s.prevSurfMid = surfMid;
    g_s.prevWheelsDown = wheelsDown;

    // Collisions, as Bridge.cs EstimateCollision. GTA VI's body health is 0..1 (GTA V's is 0..1000).
    float hit = 0, hardness = 0.55f;
    {
        const float body = vh::invoke<float>(N_GET_VEHICLE_BODY_HEALTH, veh) * 1000.0f;
        float dmg = 0;
        if (body >= 0) {
            if (g_s.prevBody < 0) g_s.prevBody = body;
            dmg = std::fmax(0.0f, g_s.prevBody - body);
            g_s.prevBody = body;
        }
        const bool collided = vh::invoke<bool>(N_HAS_ENTITY_COLLIDED_WITH_ANYTHING, veh);
        const float latJolt = std::fabs(accelLat), fwdDecel = accelFwd < 0 ? -accelFwd : 0;
        const bool parked = speed < 1.4f && dmg < 1.2f && fwdDecel < 14 && latJolt < 14;
        const bool quiet = !collided && dmg < 0.35f && accel > -4.5f && fwdDecel < 9 && latJolt < 10;
        if (!parked && !quiet) {
            if (vh::invoke<bool>(N_DAMAGED_BY_ANY_VEHICLE, veh)) hardness = 0.82f;
            else if (vh::invoke<bool>(N_DAMAGED_BY_ANY_PED, veh)) hardness = 0.32f;
            else if (vh::invoke<bool>(N_DAMAGED_BY_ANY_OBJECT, veh)) hardness = 0.58f;
            // Bridge.cs: HasCollidedWithBuildingOrAnimatedBuilding -> 1.0. GTA VI has no such native; a collision that
            // no vehicle, ped or object caused is the world (wall, building, pole, terrain), so it gets the same 1.0.
            // Plain driving does not set the collided flag (log, 2026-12-09), so road bumps do not reach here as hits.
            else if (collided) hardness = 1.0f;
            float dmgHit = clampf(dmg / 28, 0, 1);
            float decelHit = accel < -4.5f ? clampf((-accel - 4.5f) / 18, 0, 1) : 0;
            float fwdHit = fwdDecel > 8 ? clampf((fwdDecel - 8) / 22, 0, 1) : 0;
            float sideHit = latJolt > 9 ? clampf((latJolt - 9) / 20, 0, 1) : 0;
            if (brake > 0.2f && std::fabs(steerOut) < 0.38f) {
                if (!collided && dmg < 0.55f) fwdHit *= 0.05f, decelHit *= 0.05f;
                sideHit *= 0.06f;
            }
            float scrape = 0;
            if (collided && speed > 3 && dmgHit < 0.08f && decelHit < 0.12f && fwdHit < 0.12f && sideHit < 0.12f)
                scrape = clampf(speed / 40, 0.05f, 0.22f) * (0.5f + 0.5f * hardness);
            hit = std::fmax(dmgHit, std::fmax(decelHit, std::fmax(fwdHit, std::fmax(sideHit, scrape))));
            hit = clampf(hit + sideHit * 0.15f, 0, 1) * (0.42f + 0.58f * hardness);
        }
        if (collided || dmg > 0) vh::invoke<void>(N_CLEAR_ENTITY_LAST_DAMAGE_ENTITY, veh);
    }
    g_s.collisionPulse = std::fmax(g_s.collisionPulse * 0.82f, hit);
    if (hit > 0.06f) g_s.collisionHard = hardness;

    if (!driving) g_steerUntil.store(0, std::memory_order_relaxed), g_s.lcState = 0, g_s.lcCutAccel = false;
    if (driving) {
        if (drvLive && nw > 0 && roadCar) gearboxExtras(veh, rpm, dt, ws);
        else g_s.creep = g_s.engBrake = 0, g_s.limCut = g_s.blipOk = g_s.autoValid = g_s.gearLimCut = false, g_s.shiftHint = 0,
             g_s.engLock = 0, g_s.engLockPrev = false;  // nothing stale (review)
        // Hill gravity needs the pitch: GTA V's GET_ENTITY_PITCH (degrees, nose up) from the body's forward row.
        hillGravity(veh, speed, std::asin(clampf(basis[1][2], -1.0f, 1.0f)) * 57.29578f, !airborne, dt);
        showAutoReadout();
        throttleStartOutside(veh);
        // Batch 2 items 6, 8, 9: ESP's verdict for the brake pass, launch control's state (before applyControls,
        // which shuts the accelerator while it holds the revs), and adaptive cruise's car ahead.
        if (roadCar) updateEsp(veh, vp, wheels, nw, wheelsDown, basis, lv, speed, yawRate);
        else g_espAt.store(0, std::memory_order_relaxed), g_awdAngAt.store(0, std::memory_order_relaxed);
        updateLaunchControl(speed, drvLive ? rpm : 0.0f, drvLive ? engineRadS : -1.0f);
        updateAdaptiveCruise(veh, vp, basis, lv, yawRate);
        g_s.tickDt = dt, g_s.aFwd = accelFwd / kBridgeAccelScale;  // the true acceleration (Bridge.cs doubles it)
        // Cruise on / off: the button toggles (ikt), the menu's Active row asks for on or off.
        int cruiseWant = cruiseReq;
        if (cruisePresses > 0) cruiseWant = g_s.cruiseOn ? -1 : 1;
        if (g_stockInput && cruiseWant > 0) cruiseWant = 0;  // [input] OtherInputStock: the stock game has no cruise
        if (cruiseWant && g_cfg.cruise && (cruiseWant > 0) != g_s.cruiseOn) {
            // The set speed: the last one of this drive (CruiseResume), else the current speed (MozaVI) or ikt's
            // stored CruiseSpeed. The cruise throttle starts from the pedal (MozaVI), or from 0 (ikt SetActive).
            g_s.cruiseOn = cruiseWant > 0 && (g_cfg.cruiseIkt || signedSpeed > 5.0f);
            g_s.cruiseSet = g_cfg.cruiseResume && g_s.cruiseLast > 0 ? g_s.cruiseLast
                            : g_cfg.cruiseFromCurrent                ? signedSpeed
                                                                     : g_cfg.cruiseSpeed;
            g_s.cruiseThr = g_cfg.cruiseIkt ? 0.0f : g_s.throttleSm;
            if (g_s.cruiseOn) g_s.cruiseLast = g_s.cruiseSet;
            char msg[48];
            const int u = g_hudLayout.speedUnit;
            const float v = g_s.cruiseSet;
            std::snprintf(msg, sizeof msg, g_s.cruiseOn ? "MozaVI: Cruise %.0f %s" : "MozaVI: Cruise off",
                          u == 2 ? v : u == 1 ? v / 0.44704f : v * 3.6f, u == 2 ? "m/s" : u == 1 ? "mph" : "km/h");
            notify(NL_INFO, msg);
            logf("cruise: %s", msg + 8);
        }
        if (cruiseSteps) {  // +/- 5 km/h (5 mph)
            const float step = g_hudLayout.speedUnit == 1 ? 2.2352f : 1.3889f;
            if (!g_cfg.cruiseFromCurrent) {
                // ikt: + / - change the stored speed, on or off, and say it; saved, as ikt saves its settings.
                g_cfg.cruiseSpeed = clampf(g_cfg.cruiseSpeed + step * cruiseSteps, 5.0f, 139.0f);
                if (g_s.cruiseOn) g_s.cruiseSet = g_cfg.cruiseSpeed;
                char num[16], msg[48];
                std::snprintf(num, sizeof num, "%.4g", g_cfg.cruiseSpeed);
                writeSetting("cruise", "CruiseSpeed", num);
                const int u = g_hudLayout.speedUnit;
                const float v = g_cfg.cruiseSpeed;
                std::snprintf(msg, sizeof msg, "MozaVI: Cruise %.0f %s", u == 2 ? v : u == 1 ? v / 0.44704f : v * 3.6f,
                              u == 2 ? "m/s" : u == 1 ? "mph" : "km/h");
                notify(NL_INFO, msg);
            } else if (g_s.cruiseOn) {
                g_s.cruiseSet = std::max(5.0f, g_s.cruiseSet + step * cruiseSteps);
            }
            if (g_s.cruiseOn) g_s.cruiseLast = g_s.cruiseSet;
        }
        assistButtons(assistPresses);
        applyControls(veh, signedSpeed, engineRadS);
        // [steering] EngineOffSteer: the game has not steered the player's wheels for 150 ms (engine off) while
        // MozaVI steers: the angle is written to them directly, as ikt does with the engine off.
        if (g_cfg.engineOffSteer && engineRadS < 5.0f && GetTickCount64() < g_steerUntil.load(std::memory_order_relaxed) &&
            GetTickCount64() - g_steerHookAt.load(std::memory_order_relaxed) > 150)
            steerWheelsDirect(wheels, nw, g_steerAngle.load(std::memory_order_relaxed));
        // [hud] DsProtStyle=flash: ikt's centred notice (its text style, amber 245,166,21, at 0.5 / 0.3) while the
        // refusal shows.
        if (g_cfg.dsProtStyle == 1 && nowMs() < g_s.refusedUntil) {
            drawText("DOWNSHIFT", 0.5f, 0.30f, 0.035f, 0xF5A615FF, 1);
            drawText("PROTECTION", 0.5f, 0.34f, 0.035f, 0xF5A615FF, 1);
        }
        speedTimers(speed);                  // [timers]
        drawGForce(basis, wv, dt);           // [debug] GForce
        if (drvLive) drawGearing(g_gearbox.load(), g_engine.load(), drivenRadius);  // [debug] GearingInfo
        drawWheelInfo(wheels, nw, surf);     // [debug] WheelInfo
        drawAwdInfo();                       // [debug] AWDInfo
        carButtons(carPresses);
        applyIndicators(veh);
        driveLog(signedSpeed, rpm);
    }

    // Every script tick: ViceHook's script ticks run at about 18 Hz under larp (Bridge.cs sent every second frame
    // of a 60 fps game, ~30 Hz), so halving them would leave the app with ~9 packets a second.
    // Plan 6.28 / 1.27 / 1.6 (MozaVI port additions for the app; Bridge.cs's fields are unchanged, and "rpm" stays its
    // 0.2 idle .. 1.0 limiter scale): "engineRpm" the engine's real rpm and "redline" its limiter (rpm, 0 unknown), for
    // RPM lights; "neutral" MozaVI's N (the gear field still reads 1st there, as before); "mode" "manual", "auto" (ikt's
    // automatic) or "game" (the game's gearbox); "shiftHint" ikt's shift indicator (1 up, 2 down, 0 none).
    // Batch 3 item 4 ([controller] WheelFfbOff, plan 5.18): "otherInput":true while the controller or keyboard drives
    // (ikt plays no wheel FFB then), unless the controller layer is on with WheelFfbOff=0; otherwise the key is left out.
    {
        const Hash model = vh::invoke<Hash>(N_GET_ENTITY_MODEL, veh);
        const bool ownGearbox = g_manual.load() && g_lock.load() >= 0;
        const char* mode = !g_manual.load() ? "game" : g_ownAuto.load() ? "auto" : "manual";
        // The game's tyre model (2026-12-16): the steered tyres against their peak slip angle and their grip, for the
        // app's steering weight. Left out when it cannot be read.
        char tyreJson[96] = "";
        if (const FrontTyreFeel ft = frontTyreFeel(wheels, nw, speed); ft.ok)
            std::snprintf(tyreJson, sizeof tyreJson, ",\"frontAlign\":%.3f,\"tyreGrip\":%.3f,\"tyrePeak\":%.2f", ft.align,
                          ft.grip, ft.peak * 57.29578f);
        char json[1500];
        const int n = std::snprintf(
            json, sizeof json,
            "{\"v\":2,\"t\":%llu,\"inVehicle\":true,\"speed\":%.3f,\"rpm\":%.3f,\"gear\":%d,\"steer\":%.3f,"
            "\"throttle\":%.3f,\"brake\":%.3f,\"lateral\":%.3f,\"yawRate\":%.3f,\"wheelSlip\":%.3f,"
            "\"collision\":%.3f,\"colHard\":%.3f,\"bump\":%.3f,\"surface\":\"%s\",\"vehicle\":\"0x%08x\","
            "\"wheelSpeed\":%.3f,\"accelFwd\":%.3f,\"accelLat\":%.3f,\"pitchRate\":%.3f,\"rollRate\":%.3f,"
            "\"airborne\":%s,\"wheelsDown\":%d,\"tireHeat\":%.3f,\"surfL\":\"%s\",\"surfR\":\"%s\",\"matId\":%d,"
            "\"ctrl\":%s,\"pkt\":%u,\"stalled\":%s,\"stallSeq\":%u,\"stallJolt\":%d,"
            "\"engineRpm\":%.0f,\"redline\":%.0f,\"neutral\":%s,\"mode\":\"%s\",\"shiftHint\":%d%s%s}",
            static_cast<unsigned long long>(t), speed, rpm, gear, steerOut, throttle, brake, accelLat, yawRate,
            wheelSlip, g_s.collisionPulse, g_s.collisionHard, bump, surface, model, wheelSpeed, accelFwd, accelLat,
            pitchRate, rollRate, airborne ? "true" : "false", wheelsDown, nw > 0 ? heatSum / nw : 0.0f, surfL, surfR,
            static_cast<int>(g_s.mat[1]), g_in.has ? "true" : "false", g_in.packets, g_s.stalled ? "true" : "false",
            g_s.stallSeq, g_cfg.stallJolt ? 1 : 0, engineRpmReal, redlineRpm,
            ownGearbox && g_neutral.load() ? "true" : "false", mode, driving && ownGearbox ? g_s.shiftHint : 0,
            // The same rule as the FFB packet's FH_OTHER_INPUT: another input drives (AutoDetect) lets the wheel go, as
            // ikt does; within the controller layer [controller] WheelFfbOff decides. (It used to need the layer on.)
            g_otherInput && (!g_cfg.ctrlEnable || g_cfg.ctrlWheelFfbOff) ? ",\"otherInput\":true" : "", tyreJson);
        if (n > 0 && n < static_cast<int>(sizeof json)) sendTelemetry(json, n);
    }
    // Batch 3 item 1: the FFB packet for ikt's model in the app, beside the JSON (only while [ffb] Model=ikt or the app
    // asks for it). In a seat other than the driver's: the idle packet (ikt plays FFB for the driver only).
    {
        const char* const surf4[4] = {surface, surfL, surfMid, surfR};
        if (driving)
            sendFfbPacket(veh, vp, wheels, nw, wheelsDown, basis, lv, speed, yawRate, pitchRate, rollRate, dt, airborne,
                          surf4, domain, engineRadS);
        else
            sendFfbIdle();
        const bool fastOn = driving && g_s.ffbSource != 0 && g_cfg.ffbFast && g_brakeHooked;
        if (fastOn != g_ffbFastOn.load()) logf("FFB packet: physics-rate tyre data (MZFW) %s", fastOn ? "on" : "off");
        g_ffbFastOn.store(fastOn, std::memory_order_relaxed);
    }

    // [telemetry] Codemasters (port plan batch 2 item 16, plan 7.13; ikt UDPTelemetry::UpdatePacket): while driving, as
    // ikt (its VehicleAvailable: the player is the driver). Values as ikt fills them: the game time in seconds, the
    // world position and velocity, the rotation in degrees (pitch, roll, yaw: GET_ENTITY_ROTATION's x, y, z; here from
    // the body's axes), the driven wheels' speed, per corner (four-wheelers only) the suspension compression, its speed
    // and the tyre's surface speed, the driver's pedals and steering, the gear (0 N, 10 R), the acceleration in m/s2,
    // and the engine's rpm, limiter and idle (ikt without its torque-map mod: 8000 x the 0.2..1.0 rpm). MozaVI's
    // own telemetry doubles the accelerations for the app (Bridge.cs), so they are halved back here. The steering is
    // -1..1 (Codemasters'; ikt sends its 0..1 input). MozaVI additions: the TCS and ABS fields say whether MozaVI's
    // assist is on, and the fuel reads full (no fuel level is known in GTA VI; ikt sends the car's, out of 65).
    if (g_cfg.cmTelemetry && driving && g_cmTx != INVALID_SOCKET) {
        static const bool gameTimer = nativeOk(N_GET_GAME_TIMER, "Codemasters telemetry (game timer)");
        static uintptr_t suspFor = 0;
        static float suspPrev[4] = {};
        static uint64_t suspAt = 0;
        float pkt[CM_COUNT] = {};
        pkt[CM_TIME] = gameTimer ? static_cast<float>(static_cast<uint32_t>(vh::invoke<int>(N_GET_GAME_TIMER))) / 1000.0f
                                 : static_cast<float>(GetTickCount64() % 100000000ull) / 1000.0f;
        const Vector3 pos = vh::invoke<Vector3>(N_GET_ENTITY_COORDS, veh, true);
        pkt[CM_X] = pos.x, pkt[CM_Y] = pos.y, pkt[CM_Z] = pos.z;
        pkt[CM_SPEED] = lv.y < 0 ? -wheelSpeed : wheelSpeed;  // ikt mDiffSpeed, signed
        pkt[CM_WVX] = wv.x, pkt[CM_WVY] = wv.y, pkt[CM_WVZ] = wv.z;
        pkt[CM_PITCH] = std::asin(clampf(basis[1][2], -1.0f, 1.0f)) * 57.29578f;
        pkt[CM_ROLL] = std::atan2(-basis[0][2], basis[2][2]) * 57.29578f;
        pkt[CM_YAW] = std::atan2(-basis[1][0], basis[1][1]) * 57.29578f;
        if (nw == 4) {
            // Codemasters' order: rear left, rear right, front left, front right (wheelCorner: LF, RF, LR, RR).
            static constexpr int kCmCorner[4] = {2, 3, 0, 1};
            const float sdt = suspFor == vp && suspAt ? clampf((t - suspAt) / 1000.0f, 0.004f, 0.25f) : 0.0f;
            for (int i = 0; i < 4; ++i) {
                const int corner = wheelCorner(wheels[i]), k = kCmCorner[corner & 3];
                const float comp = rd<float>(wheels[i] + W_COMPRESSION);
                pkt[CM_SUSP_POS + k] = comp;
                pkt[CM_SUSP_VEL + k] = sdt > 0 ? (comp - suspPrev[corner & 3]) / sdt : 0.0f;
                pkt[CM_WHEEL_SPEED + k] = surf[i];
                suspPrev[corner & 3] = comp;
            }
            suspFor = vp, suspAt = t;
        } else {
            suspFor = 0;
        }
        pkt[CM_THROTTLE] = throttle, pkt[CM_STEER] = steerOut, pkt[CM_BRAKE] = brake, pkt[CM_CLUTCH] = driverClutchRaw();
        pkt[CM_GEAR] = gearNum < 0 ? 10.0f : static_cast<float>(gearNum);
        pkt[CM_ACC_LAT] = accelLat / kBridgeAccelScale, pkt[CM_ACC_LONG] = accelFwd / kBridgeAccelScale;
        constexpr float kRpmScale = 8000.0f;  // ikt DefaultRPMScale
        const bool rpmKnown = redlineRpm > 0.0f;
        pkt[CM_ENGINE_RPM] = rpmKnown ? engineRpmReal : rpm * kRpmScale;
        pkt[CM_MAX_RPM] = rpmKnown ? redlineRpm : kRpmScale;
        pkt[CM_IDLE_RPM] = rpmKnown ? idleRpm : 0.2f * kRpmScale;
        pkt[CM_MAX_GEARS] = static_cast<float>(topGearNum);
        pkt[CM_TC] = g_cfg.tcs ? 1.0f : 0.0f, pkt[CM_ABS] = g_cfg.abs ? 1.0f : 0.0f;
        pkt[CM_FUEL_CAP] = 65.0f, pkt[CM_FUEL] = 65.0f;
        sendCodemasters(pkt);
    }
    apiPublish(driving, veh);  // the MT_ exports' view of this tick (port plan batch 2 item 20)
}

void scriptMain() {
    if (getGameVersion() != kBuild) {
        logf("not build 1.0.2.1; idle");
        for (;;) WAIT(1000);
    }
    g_base = reinterpret_cast<uintptr_t>(getGameBase());
    installHook();
    openSockets();
    logf("settings: start mode %s", g_cfg.startMode == 1 ? "manual" : g_cfg.startMode == 2 ? "automatic" : "game");
    logf("settings: stall %d creep %d engine brake %d (%.2f) limiter bounce %d downshift protect %d ikt automatic %d",
         g_cfg.stall, g_cfg.creep, g_cfg.engineBrake, g_cfg.engineBrakePower, g_cfg.limiterBounce,
         g_cfg.downshiftProtect, g_cfg.iktAuto);
    logf("settings: automatic ATCU %d (cap %.2f) brake clears %d (%.1f) coast rpm %.2f hold x%.2f kickdown %.2f "
         "N->D %s skid as ikt %d",
         g_cfg.usingAtcu, g_cfg.atcuRpmCap, g_cfg.brakeClearsHang, g_cfg.brakeHangRate, g_cfg.coastDownshiftRpm,
         g_cfg.downshiftHoldMult, g_cfg.kickdownMargin, g_cfg.neutralToDrive == 1 ? "first" : "smart",
         g_cfg.skidLockExclude);
    logf("settings: clutch to shift %d clutch button %d push start R %d / needs stall %d engine damage %d (%.1f/s, "
         "%.0f) in-gear limiter %d (top %d) hill gravity %d look back %d stall jolt %d handbrake analog %d pedals %s "
         "ikt pedal rules %d",
         g_cfg.clutchShiftS, g_cfg.btnClutch, g_cfg.pushStartReverse, g_cfg.pushStartNeedsStall, g_cfg.engineDamage,
         g_cfg.rpmDamage, g_cfg.misshiftDamage, g_cfg.inGearLimiter, g_cfg.finalGearRpmLimit, g_cfg.hillGravity,
         g_cfg.autoLookBack, g_cfg.stallJolt, g_cfg.handbrakeAnalog, g_cfg.pedalMode == 1 ? "ikt" : "bridge",
         g_cfg.iktPedalLogic);
    logf("settings: ABS %d (near lock %d) TCS %d (all wheels %d) ESP %d LSD %d (stored) cruise %d (ikt %d, from current %d, "
         "speed %.1f, resume %d, accel %.1f) lamps BRK %d list %d",
         g_cfg.abs, g_cfg.absNearLock, g_cfg.tcs, g_cfg.tcsBrakeAllWheels, g_cfg.esp, g_cfg.lsd, g_cfg.cruise,
         g_cfg.cruiseIkt, g_cfg.cruiseFromCurrent, g_cfg.cruiseSpeed, g_cfg.cruiseResume, g_cfg.cruiseMaxAccel,
         g_hudLayout.brkLamp, g_hudLayout.lampList);
    logf("settings: AWD %d (custom %d at %.2f, max transfer %.2f; traction %d %.2f..%.2f, oversteer %d %.0f..%.0f, "
         "understeer %d %.0f..%.0f; info %d)",
         g_cfg.awd, g_cfg.awdUseCustomBias, g_cfg.awdCustomBias, g_cfg.awdBiasAtMax, g_cfg.awdTraction, g_cfg.awdTlMin,
         g_cfg.awdTlMax, g_cfg.awdOversteer, g_cfg.awdOsMin, g_cfg.awdOsMax, g_cfg.awdUndersteer, g_cfg.awdUsMin,
         g_cfg.awdUsMax, g_cfg.awdInfo);
    logf("settings: buttons horn %d lights %d look back %d left %d right %d camera %d radio %d/%d; indicator "
         "self-cancel %d; stop pad shake %d; menu cheat \"%s\" at %.3f,%.3f",
         g_cfg.btnHorn, g_cfg.btnLights, g_cfg.btnLookBack, g_cfg.btnLookLeft, g_cfg.btnLookRight, g_cfg.btnCamera,
         g_cfg.btnRadioNext, g_cfg.btnRadioPrev, g_cfg.indicatorSelfCancel, g_cfg.stopPadShake, g_cheat, g_menuX,
         g_menuY);
    logf("settings: Xbox pass-through A %d B %d X %d Y %d LB %d RB %d L3+R3 %d; drive-by in the automatic: aim (LB) %d fire (RB) "
         "%d; d-pad stick %.2f (from %.2f over %.0f ms); phone open %d", g_cfg.btnPadA, g_cfg.btnPadB, g_cfg.btnPadX, g_cfg.btnPadY, g_cfg.btnPadLB,
         g_cfg.btnPadRB, g_cfg.btnPadSticks, g_cfg.btnDriveByAim, g_cfg.btnDriveByFire, g_cfg.dpadStick, g_cfg.dpadStickStart,
         g_cfg.dpadStickRampMs, g_cfg.btnPhoneOpen);
    for (int i = 0; i < 64; ++i)
        if (g_btnKey[i]) {
            char k[16];
            keyName(g_btnKey[i], k, sizeof k);
            logf("settings: [keys] button %d types %s", i + 1, k);
        }
    logf("settings: hud top gear colour %06X rpm colours %s speed from wheels %d dsprot %s notify level %d; timers %d "
         "(%d set) g meter %d gearing %d wheels %d",
         g_hudLayout.topGearColor < 0 ? 0 : g_hudLayout.topGearColor, g_hudLayout.rpmColors ? "ikt" : "mozavi",
         g_cfg.speedoDrivetrain, g_cfg.dsProtStyle == 0 ? "text" : g_cfg.dsProtStyle == 1 ? "flash" : "off",
         g_cfg.notifyLevel, g_cfg.timers, g_timerCount, g_cfg.gforce, g_cfg.gearingInfo, g_cfg.wheelInfo);
    for (int i = 0; i < 8; ++i)
        if (g_timerSkipped & (1u << i)) logf("settings: [timers] Timer%d skipped (unit kph, mph or m/s; two different limits)", i);
    logf("settings: ignore shifts UI %d player check %d ikt domains %d simple bike %d hide player FPV %d steer ADZ %.2f "
         "engine-off steer %d ikt speed estimate %d",
         g_cfg.ignoreShiftsUi, g_cfg.playerCheck, g_cfg.iktDomains, g_cfg.simpleBike, g_cfg.hidePlayerInFpv,
         g_cfg.steerAdz, g_cfg.engineOffSteer, g_cfg.iktSpeedEstimate);
    logf("settings: H-pattern %d (latch %d, clutch to engage %d, tolerance %.2f, stall %d, shift clutch %d, keys with "
         "wheel %d; R button %d) P/R/N/D buttons %d (latch %d; P %d R %d N %d D %d) keys %d input detect %d",
         g_cfg.hPattern, g_cfg.hPatternLatch, g_cfg.clutchShiftH, g_cfg.rpmTolerance, g_cfg.stallH, g_cfg.hPatternClutch,
         g_cfg.hPatternKeyboard, g_cfg.btnHReverse, g_cfg.useShifterForAuto, g_cfg.autoSelectLatch, g_cfg.btnAutoPark,
         g_cfg.btnAutoReverse, g_cfg.btnAutoNeutral, g_cfg.btnAutoDrive, g_cfg.keysEnable, g_cfg.autoDetect);
    logf("settings: steering %s (soft lock car %.0f bike %.0f boat %.0f, gamma %.2f, lock %.0f deg (0: the car's), "
         "multiplier %.2f, rim %.0f deg (0: the app's))",
         g_cfg.steerMode == 1 ? "ikt" : "bridge", g_cfg.softLockCar, g_cfg.softLockBike, g_cfg.softLockBoat,
         g_cfg.steerGamma, g_cfg.steerAngleMax, g_cfg.steerMult, g_cfg.wheelRange);
    logf("settings: engine brake on %s, engine lock %d, no auto-start %d, leave running %d; physics throttle %d, blip %s, "
         "TCS cut on %s",
         g_cfg.engineBrakeMode == 1 ? "driven wheels" : "brake input", g_cfg.engineLocking, g_cfg.disableAutostart,
         g_cfg.leaveEngineRunning, g_cfg.physicsThrottle, g_cfg.blipMode == 1 ? "rev match" : "throttle",
         g_cfg.tcsCutPath == 1 ? "engine throttle" : "wheels' drive");
    logf("settings: Codemasters telemetry %d (port %d); hud wheel and pedals %d (always %d) icons %d shift hint %d",
         g_cfg.cmTelemetry, g_cfg.cmPort, g_hudLayout.wheelPedal, g_hudLayout.wheelAlways, g_hudLayout.icons,
         g_hudLayout.shiftHint);
    logf("settings: FFB model %s (FFB packet to UDP %d while ikt, or while the app asks for it)",
         g_cfg.ffbModel == 1 ? "ikt" : "bridge", g_cfg.ffbPort);
    logf("settings: controller layer %d (up %s down %s clutch %s engine %s toggle %s mode %s cycle %s cruise %s; hold "
         "%.0f tap %.0f ms) pad steering %s (countersteer x%.2f up to %.0f deg, reduction %.2f, mult %.2f) rumble %d "
         "wheel FFB off %d phone ignores shifts %d",
         g_cfg.ctrlEnable, kPadCtlName[g_padBind[PA_SHIFTUP]], kPadCtlName[g_padBind[PA_SHIFTDOWN]],
         kPadCtlName[g_padBind[PA_CLUTCH]], kPadCtlName[g_padBind[PA_ENGINE]], kPadCtlName[g_padBind[PA_TOGGLE]],
         kPadCtlName[g_padBind[PA_TOGGLEH]], kPadCtlName[g_padBind[PA_CYCLE]], kPadCtlName[g_padBind[PA_CC]],
         g_cfg.ctrlHoldMs, g_cfg.ctrlTapMs, g_cfg.ctrlSteer == 1 ? "ikt" : "game", g_cfg.csMult, g_cfg.csLimit,
         g_cfg.csReduction, g_cfg.csSteerMult, g_cfg.ctrlStallRumble, g_cfg.ctrlWheelFfbOff, g_cfg.ctrlIgnoreShiftsUi);
    scanCarFiles();  // MozaVI-Vehicles (batch 2 item 3); none: MozaVI.ini only, as before
    logf("on: telemetry UDP %u, controls UDP %u%s", kTelemetryPort, kControlPort,
         g_rx == INVALID_SOCKET ? " (bind failed)" : "");
    notify(NL_INFO, "MozaVI on");
    for (;;) {
        WAIT(0);
        tick();
    }
}

}  // namespace

// ---- MT API exports (port plan batch 2 item 20): ikt's ManualTransmission.h functions, by name and meaning --------
// Declared for other mods in MozaVI-API.h. They read what the last script tick published, or leave a request for the
// next one (see apiRequests / apiPublish).
#define MOZAVI_API extern "C" __declspec(dllexport)

MOZAVI_API const char* MT_GetVersion() { return "MozaVI (GTA VI 1.0.2.1)"; }
MOZAVI_API bool MT_IsActive() { return g_apiActive.load(); }
MOZAVI_API void MT_SetActive(bool active) { g_apiReqActive.store(active ? 1 : 0); }
MOZAVI_API bool MT_NeutralGear() { return g_apiNeutral.load(); }
MOZAVI_API int MT_GetShiftMode() { return g_apiMode.load(); }
MOZAVI_API void MT_SetShiftMode(int mode) {
    if (mode >= 1 && mode <= 3) g_apiReqMode.store(mode);
}
MOZAVI_API int MT_GetShiftIndicator() { return g_apiHint.load(); }
MOZAVI_API float MT_GetAutoEcoRate() { return g_apiEco.load(); }
MOZAVI_API void MT_SetAutoEcoRate(float rate) {
    if (!std::isfinite(rate)) return;
    rate = clampf(rate, 0.01f, 10.0f);
    g_apiEco.store(rate);  // read back at once, as ikt's
    g_apiReqEco.store(rate);
}
// ikt's MT_GetManagedVehicle for GTA VI: writes the player's vehicle (a 16-byte script reference, ViceHook's Entity)
// to out and returns true; on foot writes zeros and returns false.
MOZAVI_API bool MT_GetManagedVehicleRef(void* out) {
    Vehicle v;
    {
        std::lock_guard<std::mutex> lock(g_apiVehLock);
        v = g_apiVeh;
    }
    if (out) std::memcpy(out, &v, sizeof v);
    return v.valid();
}
MOZAVI_API bool MT_LookingLeft() { return (g_apiLook.load() & 1) != 0; }
MOZAVI_API bool MT_LookingRight() { return (g_apiLook.load() & 2) != 0; }
MOZAVI_API bool MT_LookingBack() { return (g_apiLook.load() & 4) != 0; }

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        loadConfig(module);
        // Start in the configured mode, so the paddles are not needed to get into one. A new car starts in N (ikt).
        g_mtOff.store(!g_cfg.mtEnable);
        g_manual.store(g_cfg.mtEnable && g_cfg.startMode != 0 && (g_cfg.startMode == 1 || g_cfg.iktAuto));
        g_ownAuto.store(g_cfg.mtEnable && g_cfg.startMode == 2 && g_cfg.iktAuto);
        hudStart(g_hudLayout, [](const char* s) { logf("%s", s); });
        scriptRegister(module, scriptMain);
        keyboardHandlerRegister(onKey);
    } else if (reason == DLL_PROCESS_DETACH) {
        keyboardHandlerUnregister(onKey);
        scriptUnregister(module);
        if (g_driveFile) std::fclose(g_driveFile), g_driveFile = nullptr;
        if (menu::larpPage::g_said) menu::larpPage::menuOpen(false);  // reload with the menu open: buttons back
        g_playerWheel0.store(0);
        g_steerUntil.store(0);
        removeHook();
        closeSockets();
        if (!reserved && g_fpOn) setViewMode(g_fpSaved), g_fpOn = false;  // a reload: the title's view back
        if (!reserved) releaseWheelKeys();  // a plugin reload with a [keys] key down: let it go
        if (!reserved) hudStop();  // a plugin reload (FreeLibrary); at process exit the thread is already gone
    }
    return TRUE;
}
