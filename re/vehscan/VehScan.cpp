// VehScan.asi: a one-shot experiment for the MozaVI port (GTA VI 1.0.2.1 under larp + ViceHook). Never writes game
// memory. Press Home while sitting in a parked car: it steps through scripted control states using natives (steer
// left/right/centre, handbrake, indicators, engine off/on), and at the end of each step snapshots the vehicle object
// (0x3000 bytes) plus 0x400 bytes behind every heap pointer in it. Output: %LOCALAPPDATA%\MozaProbe\vehscan-*.bin.
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <vector>
#include <psapi.h>
#include "main.h"
#pragma warning(push)
#pragma warning(disable : 4189)
#include "nativecaller.h"
#pragma warning(pop)
#include "types.h"

namespace {
constexpr uint32_t kBuild = 1794606036;
constexpr uintptr_t RVA_NATIVE_LOCK = 0xaad44e0, RVA_LOCK_ENTER = 0x4b40, RVA_LOCK_LEAVE = 0x4d9dab0, RVA_RESOLVE_ENTITY = 0x7ba630;
constexpr uint64_t N_PLAYER_PED_ID = 0x6471F11FF69D8A77ull, N_IS_PED_SITTING_IN_ANY_VEHICLE = 0x124601077D955A79ull,
                   N_GET_VEHICLE_PED_IS_USING = 0xE5D157829F6B52FEull, N_GET_GAME_TIMER = 0x582C0998B0981713ull,
                   N_SET_CONTROL_VALUE_NEXT_FRAME = 0x045C4FA1175DA798ull, N_SET_VEHICLE_ENGINE_ON = 0x3465D18749B305EBull,
                   N_SET_VEHICLE_INDICATOR_LIGHTS = 0x1561A233A564614Aull, N_GET_ENTITY_MODEL = 0x6DEF2C9A2589560Cull;
constexpr Hash IN_MOVE_LR = 0xF1E2852C, IN_HANDBRAKE = 0x65D24C98;
constexpr size_t kVeh = 0x3000, kSub = 0x400, kSim = 0x1800, kWheel = 0x1300;
constexpr uintptr_t RVA_WHEEL_COMP = 0x515d910;

uintptr_t g_base = 0;
volatile bool g_go = false, g_rec = false;

bool copyGuarded(void* dst, uintptr_t src, size_t n) {
    __try { std::memcpy(dst, reinterpret_cast<const void*>(src), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { std::memset(dst, 0, n); return false; }
}
void copyChunks(uint8_t* dst, uintptr_t src, size_t n) {
    for (size_t o = 0; o < n; o += 0x100) copyGuarded(dst + o, src + o, 0x100);
}
uintptr_t entityObject(const Entity& e) {
    using LockFn = void(__fastcall*)(uintptr_t);
    using ResolveFn = uintptr_t(__fastcall*)(const Entity*);
    const uintptr_t lock = g_base + RVA_NATIVE_LOCK;
    reinterpret_cast<LockFn>(g_base + RVA_LOCK_ENTER)(lock);
    uintptr_t p = 0;
    __try { p = reinterpret_cast<ResolveFn>(g_base + RVA_RESOLVE_ENTITY)(&e); } __except (EXCEPTION_EXECUTE_HANDLER) { p = 0; }
    reinterpret_cast<LockFn>(g_base + RVA_LOCK_LEAVE)(lock);
    return p > 0x10000 ? p : 0;
}

struct Step { const char* name; int ms; float lr; float hand; int ind; int engine; };
// ind: -1 leave, 0 both off, 1 index1 on, 2 index0 on. engine: -1 leave, 0 off, 1 on.
const Step kSteps[] = {
    {"base", 1500, 0, 0, 0, -1},   {"lr-1", 1500, -1, 0, -1, -1}, {"lr+1", 1500, 1, 0, -1, -1},
    {"lr0", 1500, 0, 0, -1, -1},   {"lr-0.5", 1500, -0.5f, 0, -1, -1}, {"lr0b", 1500, 0, 0, -1, -1},
    {"hand1", 1500, 0, 1, -1, -1}, {"hand0", 1500, 0, 0, -1, -1},
    {"ind1", 1200, 0, 0, 1, -1},   {"indoff", 1200, 0, 0, 0, -1}, {"ind0", 1200, 0, 0, 2, -1}, {"indoff2", 1200, 0, 0, 0, -1},
    {"engoff", 3000, 0, 0, -1, 0}, {"engon", 3000, 0, 0, -1, 1},
};

uintptr_t wheelComponent(uint32_t id) {
    using Fn = uintptr_t(__fastcall*)(uint32_t);
    __try { const uintptr_t w = reinterpret_cast<Fn>(g_base + RVA_WHEEL_COMP)(id); return w > 0x10000 ? w : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
template <typename T> T rd(uintptr_t at) { T v{}; if (at > 0x10000) copyGuarded(&v, at, sizeof(T)); return v; }

// Extra regions: kind 1 = sim state (from MozaVI), 2 = wheel i, 3 = 0x400 behind a pointer in the sim state.
void writeRegion(FILE* f, uint32_t kind, uint32_t idx, uintptr_t p, size_t n) {
    static uint8_t buf[0x1800];
    copyChunks(buf, p, n);
    const uint32_t h[3] = {kind, idx, static_cast<uint32_t>(n)};
    std::fwrite(h, sizeof h, 1, f); std::fwrite(&p, 8, 1, f); std::fwrite(buf, n, 1, f);
}

void extras(FILE* f, uintptr_t vp) {
    using SimFn = uint64_t (*)();
    // ViceHook may load plugins under another file name, so look for the export in every module.
    static SimFn fn = nullptr;
    if (!fn) {
        HMODULE mods[1024]; DWORD need = 0;
        if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need))
            for (DWORD i = 0; i < need / sizeof(HMODULE) && !fn; ++i)
                fn = reinterpret_cast<SimFn>(GetProcAddress(mods[i], "MozaVI_SimState"));
    }
    const uintptr_t sim = fn ? fn() : 0;
    static bool said = false;
    if (!said) { said = true; char l[96]; std::snprintf(l, sizeof l, "VehScan: MozaVI export %s, sim %llx", fn ? "found" : "missing", static_cast<unsigned long long>(sim)); logLine(l); }
    if (sim > 0x10000) {
        writeRegion(f, 1, 0, sim, kSim);
        static uint8_t simb[kSim];
        copyChunks(simb, sim, kSim);
        for (size_t o = 0; o + 8 <= kSim; o += 8) {
            uintptr_t p; std::memcpy(&p, simb + o, 8);
            if (p > 0x10000000ull && p < 0x7FFF00000000ull && (p & 7) == 0) writeRegion(f, 3, static_cast<uint32_t>(o), p, kSub);
        }
    }
    const uintptr_t wc = wheelComponent(rd<uint32_t>(vp + 0x9c));
    if (wc) {
        const int n = rd<int>(wc + 0x94);
        const uintptr_t arr = rd<uintptr_t>(wc + 0x98);
        for (int i = 0; i < n && i < 6 && arr > 0x10000; ++i) writeRegion(f, 2, static_cast<uint32_t>(i), rd<uintptr_t>(arr + i * 8), kWheel);
    }
    const uint32_t end[3] = {0xFFFFFFFFu, 0, 0};
    std::fwrite(end, sizeof end, 1, f);
    const uintptr_t z = 0; std::fwrite(&z, 8, 1, f);
}

void snapshot(FILE* f, int stepIdx, uintptr_t vp, uint32_t model) {
    static uint8_t veh[kVeh];
    copyChunks(veh, vp, kVeh);
    std::vector<std::pair<uint32_t, uintptr_t>> ptrs;
    for (size_t o = 0; o + 8 <= kVeh; o += 8) {
        uintptr_t p; std::memcpy(&p, veh + o, 8);
        if (p > 0x10000000ull && p < 0x7FFF00000000ull && (p & 7) == 0) ptrs.push_back({static_cast<uint32_t>(o), p});
    }
    const uint32_t head[6] = {0x324e5356u /*VSN2*/, static_cast<uint32_t>(stepIdx), model, static_cast<uint32_t>(kVeh),
                              static_cast<uint32_t>(ptrs.size()), static_cast<uint32_t>(kSub)};
    std::fwrite(head, sizeof head, 1, f);
    std::fwrite(&vp, 8, 1, f);
    std::fwrite(veh, kVeh, 1, f);
    static uint8_t sub[kSub];
    for (auto& [o, p] : ptrs) {
        copyChunks(sub, p, kSub);
        std::fwrite(&o, 4, 1, f); std::fwrite(&p, 8, 1, f); std::fwrite(sub, kSub, 1, f);
    }
    extras(f, vp);
}

void onKey(DWORD key, WORD, BYTE, BOOL, BOOL, BOOL wasDown, BOOL isUp) {
    if (!isUp && !wasDown && key == VK_HOME) g_go = true;
    if (!isUp && !wasDown && key == VK_END) g_rec = true;
}

// One region of a VSR2 record: {kind, idx, size} + address + bytes. Kinds: 0 vehicle, 1 drivetrain sim state,
// 2 wheel idx, 3 0x400 behind the sim-state pointer at offset idx, 4 0x400 behind the vehicle pointer at offset idx.
void region(FILE* f, uint32_t kind, uint32_t idx, uintptr_t p, size_t n) {
    static uint8_t buf[kVeh];
    copyChunks(buf, p, n);
    const uint32_t h[3] = {kind, idx, static_cast<uint32_t>(n)};
    std::fwrite(h, sizeof h, 1, f); std::fwrite(&p, 8, 1, f); std::fwrite(buf, n, 1, f);
}
void regionsBehind(FILE* f, uint32_t kind, uintptr_t base, size_t n) {
    static uint8_t b[kVeh];
    copyChunks(b, base, n);
    for (size_t o = 0; o + 8 <= n; o += 8) {
        uintptr_t p; std::memcpy(&p, b + o, 8);
        if (p > 0x10000000ull && p < 0x7FFF00000000ull && (p & 7) == 0) region(f, kind, static_cast<uint32_t>(o), p, kSub);
    }
}
uintptr_t simState() {
    using SimFn = uint64_t (*)();
    static SimFn fn = nullptr;
    if (!fn) {
        HMODULE mods[1024]; DWORD need = 0;
        if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need))
            for (DWORD i = 0; i < need / sizeof(HMODULE) && !fn; ++i)
                fn = reinterpret_cast<SimFn>(GetProcAddress(mods[i], "MozaVI_SimState"));
    }
    return fn ? static_cast<uintptr_t>(fn()) : 0;
}

// End: record the car 4x a second for 60 s while the user drives through prompted phases (idle, burnout, cool down,
// drive and brake hard), to find a dashboard / drive-wheel speed: the vehicle, its wheels, the drivetrain sim state
// (from MozaVI's temporary export) and 0x400 bytes behind every pointer in the vehicle and the sim state.
// File: VSR2 records {magic, ms, nRegions} + regions.
struct Phase { int until; const char* text; };
constexpr Phase kPhases[] = {{5000, "1/4 sit still"}, {20000, "2/4 BURNOUT: hold brake + full throttle"},
                             {35000, "3/4 let go of everything, sit still"}, {60000, "4/4 drive, then brake hard to a stop"}};

void record(const Vehicle& veh, const wchar_t* dir) {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t file[MAX_PATH];
    swprintf_s(file, L"%s\\MozaProbe\\vehrec2-%02d%02d%02d.bin", dir, st.wHour, st.wMinute, st.wSecond);
    FILE* f = _wfsopen(file, L"wb", _SH_DENYNO);
    if (!f) { showNotification("VehScan: cannot open file"); return; }
    { char l[64]; std::snprintf(l, sizeof l, "VehScan: record start, sim %llx", static_cast<unsigned long long>(simState())); logLine(l); }
    const int t0 = vh::invoke<int>(N_GET_GAME_TIMER);
    int next = 0;
    for (;;) {
        const int t = vh::invoke<int>(N_GET_GAME_TIMER) - t0;
        if (t >= kPhases[3].until) break;
        const char* text = kPhases[0].text;
        for (const Phase& p : kPhases) if (t < p.until) { text = p.text; break; }
        char line[128];
        std::snprintf(line, sizeof line, "VehScan %s  (%d s)", text, t / 1000);
        drawText(line, 0.01f, 0.35f, 0.02f, 0xFFFF80FF, 0);
        if (t >= next) {
            next += 250;
            const uintptr_t vp = entityObject(veh);
            if (vp) {
                const uint32_t h[3] = {0x32525356u /*VSR2*/, static_cast<uint32_t>(t), 0};
                std::fwrite(h, sizeof h, 1, f);
                region(f, 0, 0, vp, kVeh);
                regionsBehind(f, 4, vp, kVeh);
                if (const uintptr_t wc = wheelComponent(rd<uint32_t>(vp + 0x9c))) {
                    const int n = rd<int>(wc + 0x94);
                    const uintptr_t arr = rd<uintptr_t>(wc + 0x98);
                    for (int i = 0; i < n && i < 6 && arr > 0x10000; ++i) region(f, 2, static_cast<uint32_t>(i), rd<uintptr_t>(arr + i * 8), kWheel);
                }
                if (const uintptr_t sim = simState(); sim > 0x10000) {
                    region(f, 1, 0, sim, kSim);
                    regionsBehind(f, 3, sim, kSim);
                }
                const uint32_t end[3] = {0xFFFFFFFFu, 0, 0};
                std::fwrite(end, sizeof end, 1, f);
            }
        }
        WAIT(0);
    }
    std::fclose(f);
    logLine("VehScan: record done");
    showNotification("VehScan: recording done");
}

void scriptMain() {
    if (getGameVersion() != kBuild) { for (;;) WAIT(1000); }
    g_base = reinterpret_cast<uintptr_t>(getGameBase());
    for (;;) {
        WAIT(0);
        if (!g_go && !g_rec) continue;
        const bool rec = g_rec;
        g_go = g_rec = false;
        const Ped ped = vh::invoke<Entity>(N_PLAYER_PED_ID);
        if (!ped.valid() || !vh::invoke<bool>(N_IS_PED_SITTING_IN_ANY_VEHICLE, ped)) { showNotification("VehScan: get in a car"); continue; }
        const Vehicle veh = vh::invoke<Entity>(N_GET_VEHICLE_PED_IS_USING, ped, false);
        wchar_t path[MAX_PATH];
        GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
        if (rec) { record(veh, path); continue; }
        SYSTEMTIME st; GetLocalTime(&st);
        wchar_t file[MAX_PATH];
        swprintf_s(file, L"%s\\MozaProbe\\vehscan-%02d%02d%02d.bin", path, st.wHour, st.wMinute, st.wSecond);
        FILE* f = _wfsopen(file, L"wb", _SH_DENYNO);
        if (!f) { showNotification("VehScan: cannot open file"); continue; }
        showNotification("VehScan: running ~25 s, hands off");
        logLine("VehScan: start");
        for (int s = 0; s < static_cast<int>(sizeof kSteps / sizeof kSteps[0]); ++s) {
            const Step& st2 = kSteps[s];
            if (st2.ind >= 0) {
                vh::invoke<void>(N_SET_VEHICLE_INDICATOR_LIGHTS, veh, 1, st2.ind == 1);
                vh::invoke<void>(N_SET_VEHICLE_INDICATOR_LIGHTS, veh, 0, st2.ind == 2);
            }
            if (st2.engine >= 0) vh::invoke<void>(N_SET_VEHICLE_ENGINE_ON, veh, st2.engine == 1, true, false);
            const int t0 = vh::invoke<int>(N_GET_GAME_TIMER);
            for (;;) {
                vh::invoke<bool>(N_SET_CONTROL_VALUE_NEXT_FRAME, 0, IN_MOVE_LR, st2.lr);
                if (st2.hand > 0) vh::invoke<bool>(N_SET_CONTROL_VALUE_NEXT_FRAME, 0, IN_HANDBRAKE, st2.hand);
                char line[96];
                std::snprintf(line, sizeof line, "VehScan step %d/%d: %s", s + 1, static_cast<int>(sizeof kSteps / sizeof kSteps[0]), st2.name);
                drawText(line, 0.01f, 0.35f, 0.02f, 0xFFFF80FF, 0);
                WAIT(0);
                if (vh::invoke<int>(N_GET_GAME_TIMER) - t0 >= st2.ms) break;
            }
            const uintptr_t vp = entityObject(veh);
            if (vp) snapshot(f, s, vp, vh::invoke<Hash>(N_GET_ENTITY_MODEL, veh));
        }
        std::fclose(f);
        logLine("VehScan: done");
        showNotification("VehScan: done");
    }
}
}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        scriptRegister(module, scriptMain);
        keyboardHandlerRegister(onKey);
    } else if (reason == DLL_PROCESS_DETACH) {
        keyboardHandlerUnregister(onKey);
        scriptUnregister(module);
    }
    return TRUE;
}
