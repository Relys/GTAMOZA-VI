// MozaVI's own HUD window: a car-style gauge cluster (rev counter with needle, gear, speed, shift mode).
// Its own window (not ViceHook's overlay), owned by the game window: it stays just above the game and below any
// other program, so it is still shown on the game while another program is in front (alt-tab) where the game is
// not covered. Click-through, never activated. Only the cluster's square is a window, not the whole screen.
#pragma once
#include <cstdint>

struct HudLayout {
    bool enable = true;
    int style = 0;                // 0 dash (gauge cluster), 1 ikt (ikt's text HUD: gear, mode, speed, RPM bar)
    int speedUnit = 0;            // 0 km/h, 1 mph, 2 m/s, 3 off (ikt Speedo: no speed shown; notices use km/h)
    bool showUnit = true;
    // [hud] TopGearColor=R,G,B: the gear's colour in top gear (ikt GearTopColor, 255,63,63). -1 (empty, default): as
    // before (dash amber, ikt text orange).
    int topGearColor = -1;
    // [hud] RpmColors: the ikt text style's RPM bar. 0 (default): as before (orange past the redline, red at the
    // limiter, orange to red while stalling). 1 ikt: redline 255,92,0, limiter 255,0,0, stall fading from the bar's
    // white through orange to red (ikt drawRPMIndicator).
    int rpmColors = 0;
    // dash: the window is only the cluster's square
    float x = 0.92f, y = 0.84f;   // centre of the cluster, as fractions of the game window's width and height
    float size = 0.22f;           // the cluster's width and height, as a fraction of the game window's height
    // ikt: the window covers the game; positions are fractions of it (ikt's defaults)
    float gearX = 0.9525f, gearY = 0.885f, modeX = 0.935f, modeY = 0.885f, speedX = 0.860f, speedY = 0.885f;
    float textSize = 0.026f;      // text height as a fraction of the window height
    float rpmX = 0.120f, rpmY = 0.765f, rpmW = 0.140f, rpmH = 0.005f, redline = 0.85f;
    // [hud] BrkLamp: a red BRK lamp while the handbrake is on (ikt's dash lights). 0 (default): none, as before.
    bool brkLamp = false;
    // [hud] LampList: ikt's fixed row of dash lights: ABS, TCS and ESC for each assist that is on (and LSD, MozaVI's), dark
    // until it acts, then lit; BRK always (red while the handbrake is on). The dash keeps CC and LIMIT after them; the
    // ikt text style draws the row at ikt's DashIndicators place (top centre). 0 (default): lamps only while they act.
    bool lampList = false;
    // [hud] WheelPedalDisplay (port plan batch 2 item 17, plan 7.9; ikt SteeringWheelInfo): ikt's wheel and pedal
    // display, in a window of its own: the rim turning as the wheel does and three bars (clutch, brake, throttle; ikt's
    // blue, red, green) on a dark box. Positions are fractions of the game window, sizes ikt's: the wheel's side is
    // SteeringWheelTextureSz of the window's width (ikt draws its texture square). 0 (default): none, as before.
    // AlwaysSteeringWheelInfo (ikt): also while the keyboard or a controller drives ([input] AutoDetect); 0: only with
    // the wheel, as ikt.
    bool wheelPedal = false, wheelAlways = false;
    float wheelX = 0.22f, wheelY = 0.80f, wheelSize = 0.05f;     // ikt SteeringWheelTextureX / Y / Sz
    float pedalX = 0.22f, pedalY = 0.90f, pedalW = 0.04f, pedalH = 0.10f;  // ikt PedalInfoX / Y / W / H
    float pedalPadX = 0.0f, pedalPadY = 0.0f;                    // ikt PedalInfoPadX / PadY: the box past the bars
    int pedalBgA = 92;                                           // ikt PedalBackgroundA: the box's alpha, 0..255
    // [hud] Icons (item 18, plan 7.31; ikt's texture_*.png): PNGs in MozaVI-Icons beside the plugin, under ikt's file
    // names (texture_wheel, texture_abs, texture_tcs, texture_esp, texture_handbrake, texture_downshift_protection),
    // replace the drawn wheel, the ABS / TCS / ESC / BRK lamps' text and the TOO FAST text. Read once, the first time
    // the option is on; a file that is missing or unreadable keeps the drawn one. 0 (default): drawn only, as before.
    bool icons = false;
    // [hud] ShiftHint (plan 1.27): an arrow beside the gear while ikt's shift indicator says shift up (green) or down
    // (amber), as MT_GetShiftIndicator. 0 (default): none.
    bool shiftHint = false;
};

struct HudData {
    bool show = false;
    char gear = 'N';          // '1'..'9', 'N', 'R'
    bool topGear = false;
    char mode = 'A';          // 'S' sequential (manual), 'H' H-pattern (manual), 'A' automatic
    bool gameGearbox = true;  // the game's own gearbox (MozaVI not shifting): mode shown blue, as ikt with MT off
    float rpm = 0;            // GTA V scale: 0.2 idle, 1.0 limiter
    float engineRpm = 0;      // real revolutions per minute (engine rad/s * 60 / 2 pi)
    float maxRpm = 0;         // the engine's limiter, rpm (0: unknown)
    // An electric car (2026-12-16): the game leaves its engine at idle, so the dash shows a power meter instead of the
    // rev counter: power -0.25 (full regen) .. 0 .. 1 (the car's peak power so far).
    bool electric = false;
    float power = 0;
    bool limiter = false;     // at the limiter (or bouncing on it)
    float stall = 0;          // stall progress 0..1
    bool stalled = false;
    bool refused = false;     // a downshift refused (DownshiftProtect)
    float speedMs = 0;
    int unit = 0;             // speed unit: 0 km/h, 1 mph, 2 m/s, 3 none shown (MozaVI.ini [hud] Speedo)
    bool absLamp = false;     // ikt's ABS / TCS lamps: the assist acted just now
    bool tcsLamp = false;
    bool limiterLamp = false; // the speed limiter is holding the speed
    float cruiseSet = 0;      // cruise control set speed, m/s (0: off)
    bool handbrake = false;   // the handbrake is on (the BRK lamp)
    bool absOn = false;       // the assist is switched on (or the car has the game's ABS): its lamp is in the list
    bool tcsOn = false;
    bool espOn = false;       // ESC (ikt's ESP, [assists] ESP) is switched on: its lamp is in the list
    bool espLamp = false;     // ESC acted just now
    // MozaVI's LSD ([assists] LSD; ikt has no lamp for it): switched on, and moving drive just now. Dash style only.
    bool lsdOn = false;
    bool lsdLamp = false;
    // ikt's launch control ([assists] LaunchControl): 0 off, 1 staged, 2 holding the revs, 3 controlling the launch.
    // ikt colours its RPM bar for it (staged yellow, active orange); the dash shows an LC lamp in those colours.
    int lcState = 0;
    int shiftHint = 0;        // ikt's shift indicator: 1 up, 2 down, 0 none ([hud] ShiftHint)
    // The wheel and pedal display ([hud] WheelPedalDisplay), in its own window, so not in operator== (it repaints on
    // its own changes): shown (driving, and the wheel is the input or AlwaysSteeringWheelInfo), the rim's angle in
    // degrees (clockwise positive), and the pedals 0..1 as MozaVI reads them.
    bool wheelShow = false;
    float rimDeg = 0, throttle = 0, brake = 0, clutch = 0;
    bool operator==(const HudData& o) const;
};

// The settings menu (MozaVI.ini in game): MozaVI builds the rows each tick; the HUD thread draws them in a window of
// its own at the left of the game window.
struct MenuRow {
    char label[48];
    char value[24];
    unsigned char kind;  // 0 a setting, 1 opens a page, 2 an action, 3 a note (not selectable)
};
struct MenuView {
    bool open = false;
    char title[32] = {};
    char page[48] = {};
    int count = 0, sel = 0;
    MenuRow rows[28] = {};
    char help[240] = {};
    char keys[96] = {};  // the controls line at the bottom
    float x = 0.025f, y = 0.08f;  // [menu] X, Y: the panel's top left, as fractions of the game window
    bool operator==(const MenuView& o) const;
};

void hudSetMenu(const MenuView& m);        // from the script tick
void hudSetLayout(const HudLayout& layout);  // live layout changes (the menu)
void hudStart(const HudLayout& layout, void (*log)(const char*) = nullptr);  // from DllMain (attach)
void hudStop();                          // from DllMain (detach); ends the window thread
void hudSet(const HudData& d);           // from the script tick
float hudGameAspect();                   // the game window's width / height as the HUD thread last saw it (16:9 until then)
