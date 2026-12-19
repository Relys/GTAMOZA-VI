// re-probes.cpp: reverse-engineering probes kept from MozaVI (2026-12-15). NOT compiled: paste a piece into
// MozaVI.cpp (it uses MozaVI's rd<>, logf, nowMs, g_base, g_in, g_cfg and needs <tlhelp32.h>) when hunting the next
// offset or hook, and take it out again before a release.
//
// What is here:
//  1. Hardware write breakpoints on every game thread (hwHandler / hwSetAll / hwSelf / hwUnload).
//     - DR1 watches one 8-byte address (g_hwHolder); a hit records the writing instruction (the address AFTER it,
//       as the CPU reports a data breakpoint) with a hit count, and can re-aim that thread's DR0 at a second address.
//     - This thread's own registers are set through an int3 the handler takes (SetThreadContext cannot set them).
//     - Lessons: keep the vectored handler installed while armed AND after (a late trap with no handler crashed the
//       game: 0x80000004 unhandled); remove it only at unload, after hwSetAll(false) and a short Sleep; call hwUnload()
//       first thing in the unload path, before MH_DisableHook. Arm for ~2 s only; ask the player to save first.
//  2. probeWheel: how to reach a vehicle's skeleton and look bones up by name hash:
//     vehicle object -> vtable +0xA8 (no args) = skeleton holder; +0x746E0 (holder, joaat name, int* out) = bone index;
//     holder +0x14 part count, +0x18 skeleton data per part (+0x28 bones 0x50 each, rest rotation at +0, +0x6C count).
//     It also logs the holder's first 16 qwords and, every 2 s, the floats at each of them + index * 0x40.
//     The commented-out table scan froze the game ~20 s: keep it off.
//  3. Static analysis that worked: dumpbin /disasm:nobytes /range:<va>,<va> on cache-vodka\images\larp-image-*.dll
//     (base 0x140000000); the skeleton update +0x4DA5740 (holder, pose, dofs, ...) and its per-bone helper +0x4DA5A80
//     told where a bone's animated rotation lives (see MozaVI's [steering] WheelFollowsRim).
//
// Driver's hands hunt (2026-12-15), not found yet. What is known:
//  - Wheel +0x11d4 / +0x12bc (steer angle) are read only by physics (+0x5134a8b, +0x51363ab, ...) and by the road
//    wheels' drawing (+0x24f1c6c.., +0x4e2b1d0, +0x4ee1c8, +0x66c847, +0x3d6e9f6; angle x model factor +0x218).
//  - The car's real -1..1 steer is +0x1B8 of a stack copy handed to +0x5135770 (rcx ctx, [ctx] the vehicle; rdx the
//    copy; +0x1B8 x handling lock (+0x8 of the handling block) = wheel angle). Callers +0x5133b62, +0x51908c4,
//    +0x5eb4157 build that copy. Readable with a read-only hook on +0x5135770 (prologue = kDrvPrologue).
//  - No exact or proportional copy of it in the vehicle object (0x6000), its wheel component (0x800) or the driver's
//    ped object (0x6000): the hands' value lives elsewhere (anim/move network, task objects).
//  - joaat("steering") 0x74D5E091 is used 61 times in .text; +0xA61B64 sets an anim float "Steering" from +0xA61BE0
//    (a 0..1 phase from a timer, probably not steering); +0x5415720 sets an entity property "Steering" through
//    +0x5299A50 (property bag: obj, hash, value, type). Candidates still to triage: the other 59 uses.

// RE probe v3 (2026-12-15), hardware breakpoints, to find the code that turns the in-car steering wheel. DR1 watches
// the car's pose-buffer pointer (holder +0), in every thread including this one (armed through an int3 the handler
// takes). When a thread writes a new buffer there, the handler points that thread's DR0 at the steering wheel's
// rotation inside the new buffer (bone index * 0x40 + 0x20), so the writes to it in that frame are caught. Hits are
// counted per instruction (the address after it) in order of first hit. The handler stays while MozaVI is loaded
// (v2 removed it at once and a late trap crashed the game); it is removed at unload, after everything is disarmed.
struct HwHit { uintptr_t rip; uint32_t dr; std::atomic<uint32_t> n; };
HwHit g_hwHits[48];
std::atomic<int> g_hwCount{0};
PVOID g_hwVeh = nullptr;
std::atomic<bool> g_hwArmed{false};
std::atomic<uintptr_t> g_hwHolder{0};
std::atomic<int> g_hwBone{-1};
std::atomic<uint32_t> g_hwBuffers{0};
std::atomic<int> g_hwSelfReq{0};  // 1: arm this thread, 2: disarm it (the int3 in hwSelf)
constexpr DWORD64 kDr7Dr1 = 4ull | (1ull << 20) | (3ull << 22);  // L1, write, 8 bytes
constexpr DWORD64 kDr7Dr0 = 1ull | (1ull << 16) | (3ull << 18);  // L0, write, 8 bytes
void hwRecord(uintptr_t rip, uint32_t dr) {
    const int n = std::min(g_hwCount.load(std::memory_order_relaxed), 48);
    for (int i = 0; i < n; ++i)
        if (g_hwHits[i].rip == rip && g_hwHits[i].dr == dr) { g_hwHits[i].n.fetch_add(1); return; }
    const int i = g_hwCount.fetch_add(1);
    if (i < 48) g_hwHits[i].rip = rip, g_hwHits[i].dr = dr, g_hwHits[i].n.store(1);
}
LONG CALLBACK hwHandler(EXCEPTION_POINTERS* e) {
    CONTEXT* c = e->ContextRecord;
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_BREAKPOINT) {
        const int req = g_hwSelfReq.exchange(0);
        if (!req) return EXCEPTION_CONTINUE_SEARCH;
        c->Dr1 = req == 1 ? g_hwHolder.load() : 0, c->Dr0 = 0, c->Dr6 = 0, c->Dr7 = req == 1 ? kDr7Dr1 : 0;
        c->Rip += 1;  // past the int3
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD64 dr6 = c->Dr6;
    if (!(dr6 & 3)) return EXCEPTION_CONTINUE_SEARCH;
    c->Dr6 = 0;
    if (!g_hwArmed.load()) {  // a late trap after the disarm: this thread's registers off, carry on
        c->Dr0 = c->Dr1 = 0, c->Dr7 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const uintptr_t rip = reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress);
    if (dr6 & 2) {  // a new pose buffer: watch the steering wheel's rotation in it, on this thread
        hwRecord(rip, 1);
        g_hwBuffers.fetch_add(1);
        const uintptr_t buf = *reinterpret_cast<volatile uintptr_t*>(g_hwHolder.load());
        const int bone = g_hwBone.load();
        if (buf > 0x10000000 && bone >= 0) c->Dr0 = buf + bone * 0x40 + 0x20, c->Dr7 |= kDr7Dr0;
    }
    if (dr6 & 1) hwRecord(rip, 0);
    return EXCEPTION_CONTINUE_EXECUTION;
}
void hwSelf(int req) {  // this thread's own registers: SetThreadContext cannot change them, the handler can
    g_hwSelfReq = req;
    __debugbreak();
}
void hwSetAll(bool on) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{sizeof te};
    const DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    int done = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != static_cast<DWORD>(-1)) {
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                c.Dr0 = 0, c.Dr1 = on ? g_hwHolder.load() : 0, c.Dr6 = 0, c.Dr7 = on ? kDr7Dr1 : 0;
                if (SetThreadContext(t, &c)) ++done;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    hwSelf(on ? 1 : 2);
    logf("probe wheel: hardware breakpoints %s on %d threads and this one", on ? "set" : "cleared", done);
}
void hwUnload() {  // at unload: disarm everywhere, give late traps a moment, then remove the handler
    if (!g_hwVeh) return;
    g_hwArmed = false;
    hwSetAll(false);
    Sleep(200);
    RemoveVectoredExceptionHandler(g_hwVeh), g_hwVeh = nullptr;
}

// RE probe (2026-12-15): see the comment inside. In its own function: __try cannot share a frame with C++ unwinding.
void probeWheel(uintptr_t vp, bool driving) {
    // RE probe (2026-12-15, steering wheel bone), from the game's GET_ENTITY_BONE_INDEX_BY_NAME (handler +0x3C09B00 ->
    // +0x3C30BA0, which takes a name hash): the entity's object, its vtable +0xA8 (no arguments) gives the skeleton
    // holder (+0x14 count, +0x18 first skeleton data); +0x746E0 (holder, hash, int* out) finds the bone; the skeleton
    // data has +0x6C the bone count. Logged: the bone's index, then every 2 s while driving, for each pointer in the
    // holder's first 16 qwords, the 12 floats at that pointer + index * 0x40 when they changed (the turning wheel).
    if (!driving || !vp) g_wheelHolder = 0;  // the steering wheel test: only the car being driven
    if (driving && vp) {
        static uint64_t lastAt = 0;
        static int boneIdx = -2;
        static uintptr_t lastVp = 0;
        static float prevM[16][12];
        if (vp != lastVp) lastVp = vp, boneIdx = -2, std::memset(prevM, 0, sizeof prevM);
        {  // every tick (the steering wheel test needs the rim's angle now); the matrix log every 2 s
            const bool logNow = nowMs() - lastAt > 2000;
            if (logNow) lastAt = nowMs();
            __try {
                const uintptr_t vt = rd<uintptr_t>(vp);
                const uintptr_t getSk = vt > 0x10000 ? rd<uintptr_t>(vt + 0xA8) : 0;
                const uintptr_t sk = getSk > g_base && getSk < g_base + 0x8000000
                                         ? reinterpret_cast<uintptr_t (*)(uintptr_t)>(getSk)(vp) : 0;
                if (boneIdx == -2) {
                    int out = -1;
                    const bool found = sk && reinterpret_cast<bool (*)(uintptr_t, uint32_t, int*)>(g_base + 0x746E0)(
                                                 sk, 0x4EFA9C74u, &out);
                    boneIdx = found ? out : -1;
                    const uintptr_t sd = sk ? rd<uintptr_t>(sk + 0x18) : 0;
                    logf("probe wheel: vp %llx getSk +%llx holder %llx parts %d bones %u steeringwheel index %d",
                         static_cast<unsigned long long>(vp), static_cast<unsigned long long>(getSk - g_base),
                         static_cast<unsigned long long>(sk), sk ? rd<int32_t>(sk + 0x14) : -1,
                         sd ? static_cast<unsigned>(rd<uint16_t>(sd + 0x6C)) : 0u, boneIdx);
                    // The model info's table of vehicle bone id -> skeleton index: other bones looked up the same way,
                    // then the offsets where all of them sit at id * 4 (or * 2) from one base.
                    const uintptr_t mi = rd<uintptr_t>(vp + 0x20);
                    const uint32_t hs[] = {0x74D5E091u, 0x659DA09Bu, 0xB55E9119u, 0x1324C9DAu, 0x8F403980u, 0x80116E55u};
                    const int ids[] = {0x7f, 0x65, 0x66, 0x78, 0x83, 0x68};
                    int ix[6];
                    for (int t = 0; t < 6; ++t) {
                        ix[t] = -1;
                        if (sk && !reinterpret_cast<bool (*)(uintptr_t, uint32_t, int*)>(g_base + 0x746E0)(sk, hs[t], &ix[t]))
                            ix[t] = -1;
                    }
                    logf("probe wheel: steering %d bonnet %d boot %d engine %d headlight_l %d exhaust %d (mi %llx)",
                         ix[0], ix[1], ix[2], ix[3], ix[4], ix[5], static_cast<unsigned long long>(mi));
                    // Where: the model info, the vehicle object, and every block the model info's first 0x800 bytes
                    // point to (0x2000 each), as int32 / int16 tables indexed by vehicle bone id.
                    const auto scan = [&](uintptr_t blk, uint32_t len, const char* what, uint32_t via) {
                        for (int width : {4, 2})
                            for (uint32_t base = 0; base + 0x84 * width < len; base += width) {
                                const auto at = [&](int id) {
                                    return width == 4 ? rd<int32_t>(blk + base + id * 4) : rd<int16_t>(blk + base + id * 2);
                                };
                                if (at(0x80) != boneIdx) continue;
                                int good = 0, known = 0;
                                for (int t = 0; t < 6; ++t)
                                    if (ix[t] >= 0) ++known, good += at(ids[t]) == ix[t];
                                if (good >= 2)
                                    logf("probe wheel: %s (via +%#x) +%#x (%d-byte): id 0x80 = %d, %d of %d others match",
                                         what, via, base + 0x80 * width, width, boneIdx, good, known);
                            }
                    };
                    (void)scan;  // the table scan (2026-12-15): found nothing, froze the game ~20 s; off
                    if (sk) {
                        char line[600];
                        int k = 0;
                        for (int q = 0; q < 16; ++q)
                            k += std::snprintf(line + k, sizeof line - k, " %llx",
                                               static_cast<unsigned long long>(rd<uint64_t>(sk + q * 8)));
                        logf("probe wheel: holder qwords%s", line);
                    }
                }
                static uint64_t inSince = 0, hwAt = 0;
                static bool hwDone = true;  // v3 ran 2026-12-15 (no pointer writes); off
                if (!inSince) inSince = nowMs();
                if (sk && boneIdx >= 0 && !hwDone && !hwAt && nowMs() - inSince > 5000) {
                    if (!g_hwVeh) g_hwVeh = AddVectoredExceptionHandler(1, hwHandler);
                    g_hwHolder = sk, g_hwBone = boneIdx, g_hwArmed = true;
                    hwSetAll(true);
                    hwAt = nowMs();
                    logf("probe wheel: watching the pose-buffer pointer at %llx for 2 s", static_cast<unsigned long long>(sk));
                }
                if (hwAt && !hwDone && nowMs() - hwAt > 2000) {
                    g_hwArmed = false;
                    hwSetAll(false);
                    hwDone = true;
                    const int n = std::min(g_hwCount.load(), 48);
                    logf("probe wheel: %u new pose buffers seen", g_hwBuffers.load());
                    for (int i = 0; i < n; ++i)
                        logf("probe wheel: %s written by code before +%llx (%u times)",
                             g_hwHits[i].dr ? "buffer pointer" : "wheel rotation",
                             static_cast<unsigned long long>(g_hwHits[i].rip - g_base), g_hwHits[i].n.load());
                    if (!n) logf("probe wheel: no writes seen");
                }
                g_wheelHolder = boneIdx >= 0 ? sk : 0, g_wheelBone = boneIdx;
                if (logNow)
                    logf("wheel test: skeleton updates %u, for this car %u, turns written %u (holder %llx, last %llx, axis %d, steer %.2f)",
                         g_skelCalls.exchange(0), g_skelMine.exchange(0), g_skelWrites.exchange(0),
                         static_cast<unsigned long long>(sk), static_cast<unsigned long long>(g_skelLastRcx.load()),
                         g_wheelAxis.load(), g_in.steer);
                g_wheelAxis = static_cast<int>(g_cfg.wheelBoneAxis + 0.5f);
                g_wheelTurnRad = g_in.steer * 0.5f * g_cfg.softLockCar * g_cfg.wheelBoneMult * 0.01745329f;
                if (sk && boneIdx >= 0 && logNow && g_cfg.npcInfo) {  // matrix log: only with [debug] NpcInfo
                    for (int q = 0; q < 16; ++q) {
                        const uintptr_t ptr = rd<uintptr_t>(sk + q * 8);
                        if (ptr < 0x10000000 || (ptr & 0xF)) continue;
                        float m[12];
                        if (!copyGuarded(m, ptr + boneIdx * 0x40, sizeof m)) continue;
                        if (std::memcmp(m, prevM[q], sizeof m) == 0) continue;
                        std::memcpy(prevM[q], m, sizeof m);
                        logf("probe wheel: holder+%#x -> %llx: %.3f %.3f %.3f | %.3f %.3f %.3f | %.3f %.3f %.3f | "
                             "%.3f %.3f %.3f", q * 8, static_cast<unsigned long long>(ptr), m[0], m[1], m[2], m[4],
                             m[5], m[6], m[8], m[9], m[10], m[3], m[7], m[11]);
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                logf("probe wheel: fault");
                boneIdx = -1;
            }
        }
    }
}

// ---- Driver's hands probes, rounds 1-6 (2026-12-15), as they last ran in MozaVI (rounds 1-5 code replaced in
// place; round 6 below found the reader). Needs hpUnload() in the unload path when the breakpoint part is used.
// RE probe (2026-12-15, driver's hands; from re-probes.cpp): who READS the car's steering? Once the player steers
// (front wheel +0x11d4 past 0.05 rad), the vehicle object's first 0x4000 bytes are searched for floats equal to that
// angle or the wheel's +0x12bc (+/-), logged as candidates for a car-level steer value. Then for 2 s, on every thread,
// read/write breakpoints: DR0 wheel +0x11d4, DR1 wheel +0x12bc, DR2/DR3 the first two candidates. Each instruction
// (the address after it) is counted per register. The handler stays until unload (hpUnload).
#include <tlhelp32.h>
struct HpHit { uintptr_t rip; uint32_t dr; std::atomic<uint32_t> n; };
HpHit g_hpHits[96];
std::atomic<int> g_hpCount{0};
PVOID g_hpVeh = nullptr;
std::atomic<bool> g_hpArmed{false};
std::atomic<int> g_hpSelfReq{0};
uintptr_t g_hpAddr[4] = {};
DWORD64 g_hpDr7 = 0;
void hpRecord(uintptr_t rip, uint32_t dr) {
    const int n = std::min(g_hpCount.load(std::memory_order_relaxed), 96);
    for (int i = 0; i < n; ++i)
        if (g_hpHits[i].rip == rip && g_hpHits[i].dr == dr) { g_hpHits[i].n.fetch_add(1); return; }
    const int i = g_hpCount.fetch_add(1);
    if (i < 96) g_hpHits[i].rip = rip, g_hpHits[i].dr = dr, g_hpHits[i].n.store(1);
}
void hpLoad(CONTEXT* c, bool on) {
    c->Dr0 = on ? g_hpAddr[0] : 0, c->Dr1 = on ? g_hpAddr[1] : 0, c->Dr2 = on ? g_hpAddr[2] : 0;
    c->Dr3 = on ? g_hpAddr[3] : 0, c->Dr6 = 0, c->Dr7 = on ? g_hpDr7 : 0;
}
LONG CALLBACK hpHandler(EXCEPTION_POINTERS* e) {
    CONTEXT* c = e->ContextRecord;
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_BREAKPOINT) {
        const int req = g_hpSelfReq.exchange(0);
        if (!req) return EXCEPTION_CONTINUE_SEARCH;
        hpLoad(c, req == 1);
        c->Rip += 1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD64 dr6 = c->Dr6;
    if (!(dr6 & 0xF)) return EXCEPTION_CONTINUE_SEARCH;
    c->Dr6 = 0;
    if (!g_hpArmed.load()) { hpLoad(c, false); return EXCEPTION_CONTINUE_EXECUTION; }
    const uintptr_t rip = reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress);
    for (uint32_t d = 0; d < 4; ++d)
        if (dr6 & (1ull << d)) hpRecord(rip, d);
    return EXCEPTION_CONTINUE_EXECUTION;
}
void hpSetAll(bool on) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{sizeof te};
    const DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    int done = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != static_cast<DWORD>(-1)) {
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                hpLoad(&c, on);
                if (SetThreadContext(t, &c)) ++done;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    g_hpSelfReq = on ? 1 : 2;
    __debugbreak();  // this thread's own registers, through the handler
    logf("probe hands: breakpoints %s on %d threads and this one", on ? "set" : "cleared", done);
}
void hpUnload() {
    if (!g_hpVeh) return;
    g_hpArmed = false;
    hpSetAll(false);
    Sleep(200);
    RemoveVectoredExceptionHandler(g_hpVeh), g_hpVeh = nullptr;
}
// Round 4: the car's real steer (-1..1) is the +0x1B8 of the input copy the physics step hands +0x5135770 (rcx: ctx,
// [ctx] the vehicle; rdx: the copy, +0x1B8 times the handling lock is the wheel angle). Hooked read-only to get that
// value; then the car and the driver are searched for exact copies of it, and up to four (driver first) get the
// read/write breakpoints for 2 s.
constexpr uintptr_t RVA_STEER_STEP = 0x5135770;
using StepFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
StepFn g_stepOrig = nullptr;
std::atomic<uintptr_t> g_hpVp{0};
std::atomic<float> g_hpSteer{0.0f};
std::atomic<uint32_t> g_hpCalls{0}, g_hpMine{0};
std::atomic<uintptr_t> g_hpLastCtx0{0};
void __fastcall stepHook(uintptr_t ctx, uintptr_t in, uintptr_t a3, uintptr_t a4) {
    const uintptr_t vp = g_hpVp.load(std::memory_order_relaxed);
    g_hpCalls.fetch_add(1, std::memory_order_relaxed);
    if (ctx) g_hpLastCtx0.store(*reinterpret_cast<const uintptr_t*>(ctx), std::memory_order_relaxed);
    if (vp && ctx && in && *reinterpret_cast<const uintptr_t*>(ctx) == vp)
        g_hpMine.fetch_add(1, std::memory_order_relaxed),
        g_hpSteer.store(*reinterpret_cast<const float*>(in + 0x1B8), std::memory_order_relaxed);
    g_stepOrig(ctx, in, a3, a4);
}
// Round 5: every animation float (+0x4E4DF00: rcx param set, edx name hash, xmm2 value; ~950 call sites, many
// through the thunk +0x42FA70) and every entity property (+0x5299A50: rcx obj, rdx key (hash << 32), r8 -> value)
// set while driving is recorded by (caller, hash). Two steady holds on opposite sides (the car's real steer from
// the +0x5135770 hook) then show which of them follow the steering: value / steer the same at both holds.
constexpr uintptr_t RVA_ANIM_SETF = 0x4e4df00, RVA_PROP_SET = 0x5299a50;
constexpr uint8_t kAnimSetfPrologue[] = {0x48, 0x83, 0xec, 0x28, 0x4c, 0x8d, 0x44, 0x24, 0x20};
constexpr uint8_t kPropSetPrologue[] = {0x48, 0x83, 0xec, 0x38, 0x8b, 0x44, 0x24, 0x60};
struct ApEntry { std::atomic<uintptr_t> key; uintptr_t ret; uint32_t hash; uint8_t kind; float last, a; std::atomic<uint32_t> n; };
ApEntry g_ap[2048];
std::atomic<int> g_apFull{0};
void apRecord(uintptr_t ret, uint32_t hash, uint8_t kind, float v) {
    if (!g_hpVp.load(std::memory_order_relaxed) || !std::isfinite(v)) return;
    const uintptr_t key = (ret << 1) ^ (static_cast<uintptr_t>(hash) << 40) ^ kind;
    uint32_t h = static_cast<uint32_t>((key * 0x9E3779B97F4A7C15ull) >> 53) & 2047;
    for (int probe = 0; probe < 32; ++probe, h = (h + 1) & 2047) {
        uintptr_t k = g_ap[h].key.load(std::memory_order_relaxed);
        if (k == 0) {
            uintptr_t z = 0;
            if (g_ap[h].key.compare_exchange_strong(z, key)) {
                g_ap[h].ret = ret, g_ap[h].hash = hash, g_ap[h].kind = kind, g_ap[h].last = v, g_ap[h].n.store(1);
                return;
            }
            k = g_ap[h].key.load();
        }
        if (k == key) { g_ap[h].last = v, g_ap[h].n.fetch_add(1, std::memory_order_relaxed); return; }
    }
    g_apFull.fetch_add(1, std::memory_order_relaxed);
}
using AnimSetfFn = uint64_t(__fastcall*)(uintptr_t, uint32_t, float);
AnimSetfFn g_animSetfOrig = nullptr;
uint64_t __fastcall animSetfHook(uintptr_t set, uint32_t hash, float v) {
    apRecord(reinterpret_cast<uintptr_t>(_ReturnAddress()), hash, 0, v);
    return g_animSetfOrig(set, hash, v);
}
using PropSetFn = uint64_t(__fastcall*)(uintptr_t, uint64_t, uintptr_t, uint32_t, uint64_t, uint64_t);
PropSetFn g_propSetOrig = nullptr;
uint64_t __fastcall propSetHook(uintptr_t obj, uint64_t key, uintptr_t val, uint32_t type, uint64_t a5, uint64_t a6) {
    if (val > 0x10000) apRecord(reinterpret_cast<uintptr_t>(_ReturnAddress()), static_cast<uint32_t>(key >> 32), 1,
                                *reinterpret_cast<const float*>(val));
    return g_propSetOrig(obj, key, val, type, a5, a6);
}
// Round 6: round 5 found the car's steer kept as the entity property "Steering" (joaat 0x74D5E091), set = the real
// steer by code before +0x381B8CE. Readers: the property getter +0x4EC2DA0 (rcx store, rdx -> {float, int} out,
// r8 key = hash << 32) and the wrapper +0x4FE3410 (rcx component; returns Steering x the car's lock). Both hooked
// read-only; for 2 s while steering, each caller of either is counted with the last value it got.
constexpr uintptr_t RVA_PROP_GET = 0x4ec2da0, RVA_GET_STEER = 0x4fe3410;
constexpr uint8_t kPropGetPrologue[] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x28};
constexpr uint8_t kGetSteerPrologue[] = {0x56, 0x48, 0x83, 0xec, 0x40, 0xc5, 0xf8, 0x29, 0x74, 0x24, 0x30};
std::atomic<bool> g_rdOn{false};
struct RdHit { std::atomic<uintptr_t> ret; uint32_t kind; float last; std::atomic<uint32_t> n; };
RdHit g_rd[128];
void rdRecord(uintptr_t ret, uint32_t kind, float v) {
    for (int i = 0; i < 128; ++i) {
        uintptr_t r = g_rd[i].ret.load(std::memory_order_relaxed);
        if (r == 0) {
            uintptr_t z = 0;
            if (g_rd[i].ret.compare_exchange_strong(z, ret)) { g_rd[i].kind = kind, g_rd[i].last = v, g_rd[i].n = 1; return; }
            r = g_rd[i].ret.load();
        }
        if (r == ret && g_rd[i].kind == kind) { g_rd[i].last = v, g_rd[i].n.fetch_add(1, std::memory_order_relaxed); return; }
    }
}
using PropGetFn = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uint64_t);
PropGetFn g_propGetOrig = nullptr;
uint64_t __fastcall propGetHook(uintptr_t store, uintptr_t out, uint64_t key) {
    const uint64_t r = g_propGetOrig(store, out, key);
    if (static_cast<uint32_t>(key >> 32) == 0x74D5E091u && g_rdOn.load(std::memory_order_relaxed) && out > 0x10000)
        rdRecord(reinterpret_cast<uintptr_t>(_ReturnAddress()), 0, *reinterpret_cast<const float*>(out));
    return r;
}
using GetSteerFn = float(__fastcall*)(uintptr_t);
GetSteerFn g_getSteerOrig = nullptr;
float __fastcall getSteerHook(uintptr_t comp) {
    const float v = g_getSteerOrig(comp);
    if (g_rdOn.load(std::memory_order_relaxed)) rdRecord(reinterpret_cast<uintptr_t>(_ReturnAddress()), 1, v);
    return v;
}
void probeHands(uintptr_t vp, bool driving, uintptr_t pedObj) {
    (void)pedObj;
    static bool done = false, hooked = false;
    static uint64_t inSince = 0, onAt = 0;
    if (done) return;
    if (!driving || !vp) { inSince = 0; g_hpVp = 0; return; }
    if (!hooked) {
        hooked = true;
        hookAt(RVA_STEER_STEP, kDrvPrologue, sizeof kDrvPrologue, reinterpret_cast<void*>(&stepHook),
               reinterpret_cast<void**>(&g_stepOrig), "probe hands: steer step");
        hookAt(RVA_PROP_GET, kPropGetPrologue, sizeof kPropGetPrologue, reinterpret_cast<void*>(&propGetHook),
               reinterpret_cast<void**>(&g_propGetOrig), "probe hands: property get");
        hookAt(RVA_GET_STEER, kGetSteerPrologue, sizeof kGetSteerPrologue, reinterpret_cast<void*>(&getSteerHook),
               reinterpret_cast<void**>(&g_getSteerOrig), "probe hands: get steering");
    }
    g_hpVp = vp;
    if (!inSince) inSince = nowMs();
    if (nowMs() - inSince < 3000) return;
    if (!onAt) {
        if (std::fabs(g_hpSteer.load()) < 0.08f) return;  // wait for the player to steer
        g_rdOn = true, onAt = nowMs();
        logf("probe hands: watching who reads Steering for 2 s (steer %.3f)", g_hpSteer.load());
        return;
    }
    if (nowMs() - onAt < 2000) return;
    g_rdOn = false, done = true;
    int n = 0;
    for (auto& h : g_rd) {
        const uintptr_t r = h.ret.load();
        if (!r) break;
        ++n;
        const bool game = r > g_base && r < g_base + 0x8000000;
        logf("probe hands: %s read by code before %s%llx: %u times, last %.4f", h.kind ? "Steering x lock" : "Steering",
             game ? "+" : "other module ", static_cast<unsigned long long>(game ? r - g_base : r), h.n.load(), h.last);
    }
    logf("probe hands: %d readers; steer now %.3f", n, g_hpSteer.load());
}

// ===================================================================================================================
// Car controls (2026-12-15)
// ===================================================================================================================
// Vehicle controls are entity properties in the same store as "Steering":
//   store = ((uintptr_t(*)(uint32_t))(base + 0x4EC2D10))(*(uint32_t*)(vehicle + 0x9c));
//   get:  +0x4EC2DA0 (store, out {u32 state, int 1}, key = joaat(name) << 32)
//   set:  +0x5299A50 (store, key, -> {state, 1, pad}, 1, 0)
// HeadlightsState 0xD590D033: 20 Off, 21 Low, 22 Full, 23 Auto. Writing it switches the lights (used by [buttons] HighBeam).
// DriveMode 0xD0D4167A: read 0 / 1 on the test car; not written yet.
// WindscreenWipersState 0x89BAA1C1: 60 Auto, 61 Off, 62 On. Writes stick but the blades do not move:
//   the rain logic +0x900FB0 (per car, component 0x67845F4C) reads the rain amount float at +0xAB46204 (wipes from
//   0.1) and about every 1.25 s calls the wipe event +0x4556BC0 (vehicle, xmm1 1.0 full wipe, xmm2 speed =
//   min(rain + 0.5, 1.25) * 2.5). Calling +0x4556BC0 ourselves (1.0, 2.5) did nothing visible; setting the rain
//   amount to 0.6 every tick did nothing either (rain read 0.0 before). MH_CreateHook on +0x4556BC0
//   (prologue 56 57 53 48 81 EC A0 00 00 00) failed for an unknown reason. "Wipers" 0x744B961F is the component /
//   anim name used inside the wipe event (+0x4556D40 builds an anim with signal 0xF997622B = speed).
//   Next ideas: hook +0x900FB0 to see if it runs for the player's car; find who writes +0xAB46204.
// ViceMenu's weather menu logs its changes but the weather does not change in game (cause unknown).

// Wipers solved (2026-12-16): [buttons] WipersAuto / Wipers / WiperSpeed in MozaVI.cpp hook the wiper logic +0x900FB0
// and set the rain amount it sees for the player's car, plus the speed in +0x9013E0 / +0x4556BC0. One wiper unit per
// car seen so far (two test cars). MinHook 1.3.3 refused +0x9013E0 and +0x4556BC0 with MH_ERROR_UNSUPPORTED_FUNCTION:
// HDE64 decodes the instruction after the 5 copied bytes, and it cannot decode VEX (AVX) instructions. Patched in
// minhook-1.3.3/src/trampoline.c (F_ERROR only fails while fewer than 5 bytes are copied).

// Rear wiper hunt (2026-12-16), stopped. The probe code (bone watch, hardware-breakpoint hw2*) is in the session
// scratchpad copy MozaVI.with-wiper-probes.cpp; the hardware-breakpoint tool above is the same, with DR0 only.
//  - Wiper bones are found by joaat tag with +0x746E0: rear arm 0x87D29D26 (a hatchback: bone 23, chained under the
//    tailgate, about y -2.3), front arms 0xFBDBA1A6 / 0x8BB5D91E (bones 327, 333) with blades 0xEAEECB7B / 0x0552EA55.
//    Bone data (0x50): +0 rest rotation, +0x10 rest translation, +0x1C name tag, +0x46 parent index.
//  - The wiper animation reaches the bones through the pose: the skeleton update +0x4DA5740 reads each bone's slots
//    via +0x4DA5A80, where an all-ones slot means "use the rest pose". Writing all-ones into the rear arm's rotation
//    slot before the update parks the rear blade (worked). *holder is the local table (quat, translation, scale, 0x30
//    per bone); the update also writes a second table (rcx) in the same pass, so writing *holder afterwards is too late.
//    Probe pitfall: unanimated slots hold the all-ones (NaN) marker, so "max(diff)" ignores them; compare bits.
//  - The wet-glass wipe effect stays: the wiper logic sets the sweep on the car's render object (vehicle [+0x28]
//    component type 0x15 via +0x4F56F90; floats +0x438, +0x444, +0x448, +0x44C, flag byte +0x8B0 bit 4; setters
//    +0x901370, +0x901680, +0x14374F0D0 / F100, dirty-mark +0x450B6BD0). Only the wiper logic and a bulk copy outside
//    the game image (the renderer's copy) read +0x438, so the front / rear split is in the glass shader or model data.
//    "windshieldwipermask" is registered with "entitymask", "shadowmask", "blurmask" (+0xCC6F37, +0x374FA6F), so it is
//    likely a render-target mask channel, not a material texture.

// ---- Drive mode, assists and the tyre model (2026-12-16, static) ------------------------------------------------
// Car control properties (see the 2026-12-15 section): DriveMode 0xD0D4167A, DriveAssist 0xDCC87F87, SteerAssist
// 0xA254B4F8 sit in the control table next to Steering / Throttle / Brake.
//  - +0x381D730 (player vehicle input) calls +0x381F390 every frame, which SETS DriveAssist and SteerAssist itself:
//    None (0x50 / 0x5A) unless a camera or task asks (0x53 / 0x5D, 0x5E, 0x5F ...: Cinematic, ILO, Full). They are
//    game state, not player settings. +0x381C5F0 (steer helper) reads SteerAssist and runs 300 / 500 ms timers.
//  - +0x381F750 (rcx = input object, rdx / r8 -> the two pedal floats) reads DriveMode: 0x46 Sport -> curve [+0xB8],
//    0x47 Comfort -> curve [+0xC8] (unset: [+0xB8]); the second pedal always [+0xD8]. Curves: count u32 +0x14, points
//    +0x18, evaluated by +0x519D310. MozaVI's steering (wheel-steer hook) bypasses all of this; the pedals may not.
//  - PSO VehicleSteeringPlayerInputParams (136 bytes): the pad steering helper (InputCurveExponent, smoothing,
//    UseSlipBasedOnYawRateAdjustment, SteerRangeMultiplierLowSpeed / AtSpeed, MaxTimeToAutoSteerAfterBeingInAir,
//    HoldSteerInputWhileParked ...).
// Tyre model (PSO names from gta6-modding-sdk/data/generated/pso/psoschema.1.0.2.1.schema.json):
//  - CTyreDataSet: map name hash -> 0xA8-byte entry (0xe2d1c022): roadPerformance +0x0 / offRoadPerformance +0x20
//    (each: fPeakSlipAngle, fPeakSlipRatio, fAdhesionLimitAngle, fAdhesionLimitRatio, fPeakForceCoefficient,
//    fSlidingForceCoefficient, fLongitudinalFrictionMult, fLateralFrictionMult), roadPenalties +0x40 /
//    offRoadPenalties +0x58 (fMaterialTractionLoss, ...RollingDragGain, ...SinkDragGain, ...SurfaceDragGain,
//    fWetTractionLoss, fWetDragGain), +0x70 fOptimumTyreTemp, +0x74 fOptimumTyreTempRange, +0x78
//    fGripDropOffWithTemp, +0x7C fLoadSensitivity, +0x80 fLoadStability, +0x84 fLoadShapeVarianceScale, +0x88
//    fDamageShapeVarianceScale, +0x8C fDamageCoefficientScale, +0x90 fPuncturedTyreGripReduction, +0x94
//    fBurstTyreGripReduction, +0x98 fTractionStiffnessSpeedMult, +0x9C fTractionStiffnessSpeedCap, +0xA0, +0xA4.
//    Loaded by +0x1975F00 into a sorted global: [0x14A4B9980] entries of 0xAC (u32 hash + entry), count u16
//    [0x14A4B9988]. Lookup +0xFAF700(hash) -> entry (default tyre 0xE4DF46D5).
//  - TyreProfileList (per surface: staticGripMult, slidingGripMult, maxRollingResistance, ..., min/maxWetGripLoss,
//    bumpiness) and MaterialDataList (MaterialData: name, rumbleProfile, tyreProfile, friction, ...): the material
//    names live in common:/data/materials (RPF9, not extracted). RumbleProfileList: the game's own rumble per surface.
//  - Per wheel: +0x5F0420(wheel, hash) fits the tyre: wheel +0x1178 fitment record (0x34 bytes), tyre object
//    T = wheel +0xAE0 set up by +0x6132E0 (T+0 entry, T+8 active performance block, T+0xD0/+0xD4 = tan of the peak /
//    limit slip angles, min'd). Wheel offsets = T + 0xAE0:
//      +0xB60 lateral slip (tan alpha, clamped), +0xB64 slip ratio (both from +0x518EE00: (r*spin - vLong) /
//      max(0.3, |v|); lateral x (1 + min(cap, mult * speed)) when fTractionStiffnessSpeedMult > 0)
//      +0xB70 / +0xB74 peak lateral slip (tan) / peak slip ratio; +0xB80 / +0xB84 adhesion limits (+0x518EBA0)
//      +0xB90 contact velocity vector (+0xB94 long), +0xBB0 / +0xBB4 tan(peak / limit angle), +0xBB8 (T+0xD8, set by
//      +0x5191270), +0xBBC load, +0xBD8 temperature, +0xBE0 grip multiplier (T+0x100), +0xBEC wear, +0xBF0 tyre hash.
//  - +0x4EA9E50 friction coefficients: peak / sliding mu x load sensitivity x damage (punctured / burst) x T+0x100,
//    x the long / lat multipliers. +0x4EA9610 (T, out, xmm2 lat slip, xmm3 slip ratio, state, load, nominal load):
//    out[0] lateral force, out[1] longitudinal (N, friction circle), out+0x10 peak mu, +0x20 sliding mu. Called by
//    the wheel-spin solver +0x24F83F0 (twice per car physics step, from +0x26F7A0) via +0x4EA95D0, and by the
//    performance estimator +0xD976E0. The drivetrain asks +0x5199430 (-> +0x4EA9E50) for the traction limit.
//  - MozaVI "tyre probe" (read-only hook on +0x4EA9610) logs these once a second while driving; not yet run.
