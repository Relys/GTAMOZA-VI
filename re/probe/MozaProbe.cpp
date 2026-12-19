// MozaProbe.asi: a read-only telemetry probe for GTA VI (Xbox Series 1.0.2.1, PE timestamp 1794606036) under
// larp + ViceHook. It logs what a force-feedback port of GTAMOZA needs, so the unknown car fields can be found by
// correlation (see ../gtavi-moza-re.md and analyze.py):
//
//   - natives, every frame: speed, local and world velocity, world rotation velocity, on-all-wheels, in-air,
//     collided, body health, the vehicle controls' normals, and a downward probe's material hash
//     (_0xCB8BC0376085ADD5 = GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL, found statically);
//   - memory, 20 times a second: the vehicle's basis rows, each wheel object (0x1300 bytes), the engine object
//     (0x80 bytes at sim state +0x2a0, copied inside the drivetrain update) and the player's gearbox (0x100 bytes, copied
//     inside the gearbox update, with the update's throttle / idle / top / engine-speed arguments).
//
// It never writes game memory. The two hooks (drivetrain update 0x145198890, gearbox update 0x145199c60) only
// read and pass through; they are removed when the plugin unloads (hot reload included).
//
// Output: %LOCALAPPDATA%\MozaProbe\probe-<time>.csv (every frame) and .bin (20 Hz blobs; layout in analyze.py).
// Page Up drops a numbered marker into both logs; End pauses/resumes logging; Page Down starts a new pair of log
// files. (F5/F6/F8/F10 belong to larp and F7 switches the camera; ViceHook's Insert reloads the plugin.)

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <share.h>

#include "MinHook.h"
#include "main.h"
#include "nativecaller.h"
#include "types.h"

namespace {

constexpr uint32_t kBuild = 1794606036;

// RVAs (build 1.0.2.1), see gtavi-moza-re.md for how each was found.
constexpr uintptr_t RVA_NATIVE_LOCK = 0xaad44e0;      // the lock every native handler takes
constexpr uintptr_t RVA_LOCK_ENTER = 0x4b40;
constexpr uintptr_t RVA_LOCK_LEAVE = 0x4d9dab0;
constexpr uintptr_t RVA_RESOLVE_ENTITY = 0x7ba630;    // (Entity* ref) -> entity object (GET_ENTITY_SPEED_VECTOR core)
constexpr uintptr_t RVA_WHEEL_COMP = 0x515d910;       // (entity id) -> wheel component (+0x94 count, +0x98 wheels)
constexpr uintptr_t RVA_DRIVETRAIN = 0x5198890;       // (ctx: +0x8 wheel set (+0x2e8 wheel ptrs), +0x10 sim state)
                                                      // called from both vehicle paths (0x26fbeb driving, 0x5190e2b)
constexpr uintptr_t RVA_GEARBOX_UPDATE = 0x5199c60;   // (gearbox, throttle, idle rad/s, top rad/s, engine rad/s)
constexpr uint8_t kDrvPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
constexpr uint8_t kGearPrologue[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};

// Natives by id.
constexpr uint64_t N_PLAYER_PED_ID = 0x6471F11FF69D8A77ull;
constexpr uint64_t N_IS_PED_SITTING_IN_ANY_VEHICLE = 0x124601077D955A79ull;
constexpr uint64_t N_GET_VEHICLE_PED_IS_USING = 0xE5D157829F6B52FEull;
constexpr uint64_t N_GET_ENTITY_SPEED = 0x5ACC207E04945AEFull;
constexpr uint64_t N_GET_ENTITY_SPEED_VECTOR = 0x95BE623A0D24F67Eull;
constexpr uint64_t N_GET_ENTITY_ROTATION_VELOCITY = 0x9749C5EA51F1FB46ull;
constexpr uint64_t N_GET_ENTITY_COORDS = 0x6C660BB25792A0F9ull;
constexpr uint64_t N_GET_ENTITY_MODEL = 0x6DEF2C9A2589560Cull;
constexpr uint64_t N_IS_VEHICLE_ON_ALL_WHEELS = 0xD69AB11FF2A2EE6Aull;
constexpr uint64_t N_IS_ENTITY_IN_AIR = 0xB68DFF497791C813ull;
constexpr uint64_t N_HAS_ENTITY_COLLIDED_WITH_ANYTHING = 0x38B06F0020E78AE1ull;
constexpr uint64_t N_GET_VEHICLE_BODY_HEALTH = 0x81CC3E91BDEEC47Aull;
constexpr uint64_t N_GET_CONTROL_NORMAL = 0xACD84A9C13C36472ull;
constexpr uint64_t N_GET_GAME_TIMER = 0x582C0998B0981713ull;
constexpr uint64_t N_START_SHAPE_TEST_LOS_PROBE = 0xC22B06F181160A27ull;
constexpr uint64_t N_GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL = 0xCB8BC0376085ADD5ull;  // unnamed in the DB

// Control actions: joaat("INPUT_...") (GTA VI takes hashes, not GTA V's indices).
constexpr Hash IN_ACCEL = 0x5B9FD4E2, IN_BRAKE = 0x6E1F639B, IN_HANDBRAKE = 0x65D24C98, IN_MOVE_LR = 0xF1E2852C;

constexpr size_t kWheelBytes = 0x1300, kInputBytes = 0x80, kGearBytes = 0x100, kMaxWheels = 6;

uintptr_t g_base = 0;
HMODULE g_self = nullptr;
DWORD g_tls = TLS_OUT_OF_INDEXES;
bool g_hooked = false;
std::atomic<int> g_inHook{0};
std::atomic<uint64_t> g_playerVeh{0};
std::atomic<uint64_t> g_playerWheel0{0};  // the player car's first wheel object: how the drivetrain hook spots it

// What the hooks copy out for the player's car (torn reads are acceptable for a probe).
struct Captured {
    std::atomic<uint32_t> physSeq{0}, gearSeq{0};
    uint64_t inputsPtr = 0, gearbox = 0;
    uint8_t inputs[kInputBytes] = {};
    uint8_t gear[kGearBytes] = {};
    float throttle = 0, idle = 0, top = 0, engine = 0;
} g_cap;

using DrvFn = void(__fastcall*)(uint64_t, float, float, float, float);
using GearFn = uint64_t(__fastcall*)(uint64_t, float, float, float, float, uint64_t, uint64_t, uint64_t);
DrvFn g_drvOrig = nullptr;
GearFn g_gearOrig = nullptr;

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

// The drivetrain update: the player's car is the one whose wheel set holds the player's first wheel object. Its
// engine object (sim state +0x2a0) is copied into the 0x80-byte block; the gearbox update it calls is flagged by TLS.
void __fastcall drvHook(uint64_t ctx, float a, float b, float c, float d) {
    g_inHook.fetch_add(1);
    const uint64_t w0 = g_playerWheel0.load(std::memory_order_relaxed);
    const uint64_t wset = w0 ? rd<uint64_t>(ctx + 0x8) : 0;
    const bool mine = wset != 0 && rd<uint64_t>(wset + 0x2e8) == w0;
    if (mine) {
        const uint64_t eng = rd<uint64_t>(rd<uint64_t>(ctx + 0x10) + 0x2a0);
        g_cap.inputsPtr = eng;
        if (eng > 0x10000) copyGuarded(g_cap.inputs, eng, kInputBytes);
        g_cap.physSeq.fetch_add(1);
        TlsSetValue(g_tls, reinterpret_cast<void*>(1));
    }
    g_drvOrig(ctx, a, b, c, d);
    if (mine) TlsSetValue(g_tls, nullptr);
    g_inHook.fetch_sub(1);
}

// The extra integer parameters forward the caller's stack slots unchanged; the reads happen before the call, and
// the result is returned as is (the compiler emits a tail jump; checked in the build notes).
uint64_t __fastcall gearHook(uint64_t gb, float throttle, float idle, float top, float engine, uint64_t a6,
                             uint64_t a7, uint64_t a8) {
    g_inHook.fetch_add(1);
    if (TlsGetValue(g_tls) != nullptr) {
        g_cap.gearbox = gb;
        g_cap.throttle = throttle;
        g_cap.idle = idle;
        g_cap.top = top;
        g_cap.engine = engine;
        copyGuarded(g_cap.gear, gb, kGearBytes);
        g_cap.gearSeq.fetch_add(1);
    }
    g_inHook.fetch_sub(1);
    return g_gearOrig(gb, throttle, idle, top, engine, a6, a7, a8);
}

bool prologueIs(uintptr_t rva, const uint8_t* want, size_t n) {
    uint8_t got[16] = {};
    return copyGuarded(got, g_base + rva, n) && std::memcmp(got, want, n) == 0;
}

void installHooks() {
    if (!prologueIs(RVA_DRIVETRAIN, kDrvPrologue, sizeof kDrvPrologue) ||
        !prologueIs(RVA_GEARBOX_UPDATE, kGearPrologue, sizeof kGearPrologue)) {
        logLine("MozaProbe: prologues differ from 1.0.2.1; hooks not installed (natives and wheels still logged)");
        return;
    }
    g_tls = TlsAlloc();
    if (g_tls == TLS_OUT_OF_INDEXES || MH_Initialize() != MH_OK) return;
    void* drv = reinterpret_cast<void*>(g_base + RVA_DRIVETRAIN);
    void* gear = reinterpret_cast<void*>(g_base + RVA_GEARBOX_UPDATE);
    if (MH_CreateHook(drv, reinterpret_cast<void*>(&drvHook), reinterpret_cast<void**>(&g_drvOrig)) != MH_OK ||
        MH_CreateHook(gear, reinterpret_cast<void*>(&gearHook), reinterpret_cast<void**>(&g_gearOrig)) != MH_OK ||
        MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        MH_Uninitialize();
        logLine("MozaProbe: hooks failed");
        return;
    }
    g_hooked = true;
    logLine("MozaProbe: drivetrain and gearbox hooks on");
}

void removeHooks() {
    if (!g_hooked) return;
    MH_DisableHook(MH_ALL_HOOKS);
    for (int i = 0; i < 200 && g_inHook.load() != 0; ++i) Sleep(5);  // let a running update leave our code
    MH_Uninitialize();
    g_hooked = false;
}

// The entity object of a script reference, as the native handlers resolve it (under their lock).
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
        uintptr_t w = reinterpret_cast<Fn>(g_base + RVA_WHEEL_COMP)(id);
        return w > 0x10000 ? w : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

float dot(const float* a, const Vector3& b) { return a[0] * b.x + a[1] * b.y + a[2] * b.z; }

// ---- logging ----------------------------------------------------------------------------------------------

FILE* g_csv = nullptr;
FILE* g_bin = nullptr;
bool g_paused = false;
std::atomic<int> g_markerAsk{0};
std::atomic<bool> g_newFileAsk{false};
int g_marker = 0;

void closeLogs() {
    if (g_csv) std::fclose(g_csv);
    if (g_bin) std::fclose(g_bin);
    g_csv = g_bin = nullptr;
}

void openLogs() {
    wchar_t dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 40) return;
    wcscat_s(dir, L"\\MozaProbe");
    CreateDirectoryW(dir, nullptr);
    wchar_t stamp[32];
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    wcsftime(stamp, 32, L"%Y%m%d-%H%M%S", &tm);
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%s\\probe-%s.csv", dir, stamp);
    g_csv = _wfsopen(path, L"w", _SH_DENYNO);  // readable while the game runs
    swprintf_s(path, L"%s\\probe-%s.bin", dir, stamp);
    g_bin = _wfsopen(path, L"wb", _SH_DENYNO);
    if (g_csv) {
        std::fputs("t,marker,seated,model,speed,lvx,lvy,lvz,wvx,wvy,wvz,yaw,pitch,roll,allwheels,inair,collided,"
                   "body,accel,brake,handbrake,movelr,probe_hit,material,nwheels,contacts,gear_engaged,gear_wanted,"
                   "gear_first,gear_rev,throttle_arg,idle,top,engine,rpm01,phys_seq,gear_seq\n",
                   g_csv);
    }
    if (g_bin) {
        const uint32_t head[4] = {0x31505a4d /*MZP1*/, 1, static_cast<uint32_t>(kWheelBytes), kMaxWheels};
        std::fwrite(head, sizeof head, 1, g_bin);
    }
}

// One 20 Hz record: see analyze.py (RECORD layout).
#pragma pack(push, 1)
struct BinHead {
    uint32_t magic;  // 'REC1'
    int32_t t, marker;
    float speed, lv[3], yaw, pitch, roll, accel, brake, movelr, handbrake;
    float basis[4][4];  // right, forward, up, position rows (entity +0x40..+0x7f)
    uint32_t nwheels;
    float engine, idle, top, throttleArg;
    uint64_t wheelPtr[kMaxWheels];
    uint64_t inputsPtr, gearbox;
};
#pragma pack(pop)

void writeBin(const BinHead& h, uintptr_t const* wheels, uint32_t nw) {
    if (!g_bin) return;
    std::fwrite(&h, sizeof h, 1, g_bin);
    static uint8_t buf[kWheelBytes];
    for (uint32_t i = 0; i < kMaxWheels; ++i) {
        if (i < nw) copyGuarded(buf, wheels[i], kWheelBytes);
        else std::memset(buf, 0, kWheelBytes);
        std::fwrite(buf, kWheelBytes, 1, g_bin);
    }
    std::fwrite(g_cap.inputs, kInputBytes, 1, g_bin);
    std::fwrite(g_cap.gear, kGearBytes, 1, g_bin);
}

void onKey(DWORD key, WORD, BYTE, BOOL, BOOL, BOOL wasDown, BOOL isUp) {
    if (isUp || wasDown) return;
    if (key == VK_PRIOR) g_markerAsk.fetch_add(1);
    if (key == VK_END) g_paused = !g_paused;
    if (key == VK_NEXT) g_newFileAsk = true;
}

void scriptMain() {
    if (getGameVersion() != kBuild) {
        logLine("MozaProbe: not build 1.0.2.1; idle");
        for (;;) WAIT(1000);
    }
    g_base = reinterpret_cast<uintptr_t>(getGameBase());
    installHooks();
    openLogs();

    int probe = 0;  // pending shape test handle
    int lastBin = 0;
    uint32_t lastMat = 0;
    int lastHit = 0;
    for (;;) {
        WAIT(0);
        const int t = vh::invoke<int>(N_GET_GAME_TIMER);
        if (int m = g_markerAsk.exchange(0); m) {
            g_marker += m;
            showNotification("MozaProbe: marker");
        }
        if (g_newFileAsk.exchange(false)) {
            closeLogs();
            openLogs();
            g_marker = 0;
            showNotification("MozaProbe: new log file");
        }
        static int lastFlush = 0;
        if (t - lastFlush >= 1000) {  // so the logs can be read while the game runs
            lastFlush = t;
            if (g_csv) std::fflush(g_csv);
            if (g_bin) std::fflush(g_bin);
        }
        const Ped ped = vh::invoke<Entity>(N_PLAYER_PED_ID);
        const bool seated = ped.valid() && vh::invoke<bool>(N_IS_PED_SITTING_IN_ANY_VEHICLE, ped);
        const Vehicle veh = seated ? vh::invoke<Entity>(N_GET_VEHICLE_PED_IS_USING, ped, false) : Vehicle{};
        const uintptr_t vp = veh.valid() ? entityObject(veh) : 0;
        g_playerVeh.store(vp, std::memory_order_relaxed);
        if (!vp) {
            g_playerWheel0.store(0, std::memory_order_relaxed);
            drawText(g_paused ? "MozaProbe (paused)" : "MozaProbe: not in a vehicle", 0.01f, 0.30f, 0.018f,
                     0xFFFFFFC0, 0);
            probe = 0;
            continue;
        }

        const float speed = vh::invoke<float>(N_GET_ENTITY_SPEED, veh);
        const Vector3 lv = vh::invoke<Vector3>(N_GET_ENTITY_SPEED_VECTOR, veh, true);
        const Vector3 wv = vh::invoke<Vector3>(N_GET_ENTITY_SPEED_VECTOR, veh, false);
        const Vector3 rv = vh::invoke<Vector3>(N_GET_ENTITY_ROTATION_VELOCITY, veh);
        const Hash model = vh::invoke<Hash>(N_GET_ENTITY_MODEL, veh);
        const bool all = vh::invoke<bool>(N_IS_VEHICLE_ON_ALL_WHEELS, veh);
        const bool air = vh::invoke<bool>(N_IS_ENTITY_IN_AIR, veh);
        const bool col = vh::invoke<bool>(N_HAS_ENTITY_COLLIDED_WITH_ANYTHING, veh);
        const float body = vh::invoke<float>(N_GET_VEHICLE_BODY_HEALTH, veh);
        const float accel = vh::invoke<float>(N_GET_CONTROL_NORMAL, 0, IN_ACCEL);
        const float brake = vh::invoke<float>(N_GET_CONTROL_NORMAL, 0, IN_BRAKE);
        const float hand = vh::invoke<float>(N_GET_CONTROL_NORMAL, 0, IN_HANDBRAKE);
        const float lr = vh::invoke<float>(N_GET_CONTROL_NORMAL, 0, IN_MOVE_LR);

        float basis[4][4];
        copyGuarded(basis, vp + 0x40, sizeof basis);
        const float yaw = dot(basis[2], rv), pitch = dot(basis[0], rv), roll = dot(basis[1], rv);

        // Surface under the car: the result of last frame's probe, then a new probe (world down, as GTAMOZA does).
        if (probe != 0) {
            uint64_t hit = 0, mat = 0;
            Vector3 end{}, normal{};
            Entity what{};
            nativeInit(N_GET_SHAPE_TEST_RESULT_INCLUDING_MATERIAL);
            nativePush64(static_cast<uint64_t>(probe));
            nativePush64(reinterpret_cast<uint64_t>(&hit));
            nativePush64(reinterpret_cast<uint64_t>(&end));
            nativePush64(reinterpret_cast<uint64_t>(&normal));
            nativePush64(reinterpret_cast<uint64_t>(&mat));
            nativePush64(reinterpret_cast<uint64_t>(&what));
            const int status = static_cast<int>(nativeCall()[0]);
            if (status == 2) {
                lastHit = static_cast<int>(hit & 1);
                lastMat = static_cast<uint32_t>(mat);
                probe = 0;
            } else if (status == 0) {
                probe = 0;
            }
        }
        if (probe == 0) {
            const Vector3 pos = vh::invoke<Vector3>(N_GET_ENTITY_COORDS, veh, true);
            Vector3 a = pos, b = pos;
            a.z += 0.6f;
            b.z -= 2.8f;
            probe = vh::invoke<int>(N_START_SHAPE_TEST_LOS_PROBE, a, b, -1, veh, 7);
        }

        // Wheels.
        const uint32_t id = rd<uint32_t>(vp + 0x9c);
        const uintptr_t wc = wheelComponent(id);
        uint32_t nw = 0;
        uintptr_t wheels[kMaxWheels] = {};
        int contacts = 0;
        if (wc) {
            const int n = rd<int>(wc + 0x94);
            const uintptr_t arr = rd<uintptr_t>(wc + 0x98);
            if (n > 0 && n <= 10 && arr > 0x10000) {
                nw = static_cast<uint32_t>(n < static_cast<int>(kMaxWheels) ? n : kMaxWheels);
                for (uint32_t i = 0; i < nw; ++i) {
                    wheels[i] = rd<uintptr_t>(arr + i * 8);
                    if (rd<uint32_t>(wheels[i] + 0xa0) != 0) ++contacts;
                }
            }
        }
        g_playerWheel0.store(wheels[0], std::memory_order_relaxed);

        const int engaged = rd<int>(reinterpret_cast<uintptr_t>(g_cap.gear) + 0xc4);
        const int wanted = rd<int>(reinterpret_cast<uintptr_t>(g_cap.gear) + 0xcc);
        const int first = rd<int>(reinterpret_cast<uintptr_t>(g_cap.gear) + 0xe8);
        const int rev = rd<int>(reinterpret_cast<uintptr_t>(g_cap.gear) + 0xe4);
        const float rpm01 = g_cap.top > 1.0f ? g_cap.engine / g_cap.top : 0.0f;

        if (!g_paused && g_csv) {
            std::fprintf(g_csv,
                         "%d,%d,1,0x%08x,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%d,%d,%d,%.2f,%.3f,%.3f,"
                         "%.3f,%.3f,%d,0x%08x,%u,%d,%d,%d,%d,%d,%.3f,%.2f,%.2f,%.2f,%.4f,%u,%u\n",
                         t, g_marker, model, speed, lv.x, lv.y, lv.z, wv.x, wv.y, wv.z, yaw, pitch, roll, all, air,
                         col, body, accel, brake, hand, lr, lastHit, lastMat, nw, contacts, engaged, wanted, first,
                         rev, g_cap.throttle, g_cap.idle, g_cap.top, g_cap.engine, rpm01, g_cap.physSeq.load(),
                         g_cap.gearSeq.load());
        }
        if (!g_paused && t - lastBin >= 50) {
            lastBin = t;
            BinHead h{};
            h.magic = 0x31434552;  // 'REC1'
            h.t = t;
            h.marker = g_marker;
            h.speed = speed;
            h.lv[0] = lv.x, h.lv[1] = lv.y, h.lv[2] = lv.z;
            h.yaw = yaw, h.pitch = pitch, h.roll = roll;
            h.accel = accel, h.brake = brake, h.movelr = lr, h.handbrake = hand;
            std::memcpy(h.basis, basis, sizeof basis);
            h.nwheels = nw;
            h.engine = g_cap.engine, h.idle = g_cap.idle, h.top = g_cap.top, h.throttleArg = g_cap.throttle;
            for (uint32_t i = 0; i < kMaxWheels; ++i) h.wheelPtr[i] = wheels[i];
            h.inputsPtr = g_cap.inputsPtr;
            h.gearbox = g_cap.gearbox;
            writeBin(h, wheels, nw);
        }

        char line[256];
        std::snprintf(line, sizeof line,
                      "MozaProbe%s  %.1f m/s  fwd %.1f  yaw %.2f  wheels %d/%u  gear %d  rpm %.2f  mat %08x  mk %d  drv %u",
                      g_paused ? " (paused)" : "", speed, lv.y, yaw, contacts, nw, engaged - first + 1, rpm01, lastMat,
                      g_marker, g_cap.physSeq.load());
        drawText(line, 0.01f, 0.30f, 0.018f, 0xFFFFFFE0, 0);
    }
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = module;
        DisableThreadLibraryCalls(module);
        scriptRegister(module, scriptMain);
        keyboardHandlerRegister(onKey);
    } else if (reason == DLL_PROCESS_DETACH) {
        keyboardHandlerUnregister(onKey);
        scriptUnregister(module);
        g_playerVeh.store(0);
        removeHooks();
        closeLogs();
    }
    return TRUE;
}
