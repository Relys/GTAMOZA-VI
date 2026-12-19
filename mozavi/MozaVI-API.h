// MozaVI's API for other GTA VI mods (port plan batch 2 item 20, plan 1.27).
//
// MozaVI.asi exports the functions of ikt's Manual Transmission API under the same names, with the same meanings, so a
// mod can work with MozaVI's gearbox. Load them at run time, as MozaVI may not be installed:
//
//     HMODULE m = GetModuleHandleA("MozaVI.asi");
//     auto isActive = m ? reinterpret_cast<bool (*)()>(GetProcAddress(m, "MT_IsActive")) : nullptr;
//     if (isActive && isActive()) ...
//
// Do not keep these pointers: look the module and the function up again each time (at least once per frame) and skip
// the call when the module is gone. MozaVI can be unloaded and loaded again at any time (larp's Insert reload), and a
// pointer kept from before then points into freed memory and crashes the game. The same goes for a pointer one of
// these functions returns (MT_GetVersion's text): it lives inside MozaVI.asi, so copy what you need at once.
//
// Every function may be called from any thread. What they return is as of MozaVI's last script tick (about 18 a
// second under larp); a call that changes something takes effect at MozaVI's next tick. A call from another thread
// that is under way while MozaVI unloads is not protected: call from your script thread, between larp's reloads.
//
// Differences from ikt's API: MT_GetManagedVehicle is MT_GetManagedVehicleRef here (a GTA VI vehicle is a 16-byte
// script reference, not an int handle); the AI ignore list (MT_AddIgnoreVehicle ...) and MT_ToggleSteeringAnimation are
// not exported (MozaVI does not shift other drivers' cars and has no steering animation).
#pragma once

#ifndef __cplusplus
#include <stdbool.h>  // the functions below use C's bool (C99), the same 1-byte type as C++'s
#endif

#ifdef __cplusplus
#define MOZAVI_IMPORT extern "C" __declspec(dllimport)
#else
#define MOZAVI_IMPORT __declspec(dllimport)
#endif

// "MozaVI (GTA VI 1.0.2.1)". The text is inside MozaVI.asi and is gone when MozaVI unloads: copy it if you need it
// later, and do not keep the pointer.
MOZAVI_IMPORT const char* MT_GetVersion();

// True while MozaVI holds the gearbox of the car the player drives (MT on, any of its modes). False on foot, with MT
// off, or while MozaVI hands the car to the game's own automatic.
MOZAVI_IMPORT bool MT_IsActive();

// Turns MT on or off, as MozaVI's MT toggle (saved to MozaVI.ini).
MOZAVI_IMPORT void MT_SetActive(bool active);

// True when MozaVI's gearbox is in N. The game has no N of its own, so this cannot be read from the car.
MOZAVI_IMPORT bool MT_NeutralGear();

// The shift mode: 1 sequential (paddles), 2 H-pattern (a button per gear), 3 automatic (ikt's or the game's).
// With MT off: the manual mode MT comes back in (1 or 2).
MOZAVI_IMPORT int MT_GetShiftMode();

// Sets the shift mode (1, 2 or 3, as above; other values are ignored). Not saved to MozaVI.ini.
MOZAVI_IMPORT void MT_SetShiftMode(int mode);

// ikt's shift indicator: 1 shift up, 2 shift down, 0 neither. 0 while MozaVI does not hold the gearbox.
MOZAVI_IMPORT int MT_GetShiftIndicator();

// The automatic's eco rate (how fast the remembered throttle fades; ikt 0.05).
MOZAVI_IMPORT float MT_GetAutoEcoRate();

// Sets the eco rate (kept within 0.01 .. 10). Not saved to MozaVI.ini.
MOZAVI_IMPORT void MT_SetAutoEcoRate(float rate);

// Writes the vehicle the player is in (any seat) to out, 16 bytes (ViceHook's Entity), and returns true. On foot it
// writes zeros and returns false.
MOZAVI_IMPORT bool MT_GetManagedVehicleRef(void* out);

// The wheel's look buttons as set in MozaVI ([buttons] LookLeft, LookRight, LookBack) held now. Back is also true
// while left and right are both held.
MOZAVI_IMPORT bool MT_LookingLeft();
MOZAVI_IMPORT bool MT_LookingRight();
MOZAVI_IMPORT bool MT_LookingBack();
