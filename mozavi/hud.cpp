// MozaVI's own HUD windows (see hud.h); the drawing is in hud_paint.cpp. Rendered with Direct2D into layered windows,
// as ViceHook's overlay does. Three windows, all owned by the game window: the HUD (the dash's square, or the whole
// game window for the ikt style), the settings menu (a panel at the left) and ikt's wheel and pedal display ([hud]
// WheelPedalDisplay: just the box around the wheel and the pedal bars).
#include "hud.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>

#include "hud_paint.h"

namespace {

std::mutex g_lock;  // guards everything the script thread hands over
HudLayout g_layout;
HudData g_data;
MenuView g_menu;
ULONGLONG g_dataAt = 0;
void (*g_log)(const char*) = nullptr;
HANDLE g_thread = nullptr, g_stopEvent = nullptr;
std::atomic<bool> g_exiting{false};  // the thread's last word before ExitThread (no call between, so nothing returns)
std::atomic<float> g_aspect{16.0f / 9.0f};  // the game window's client width / height (hudGameAspect: the G meter)
unsigned g_layoutGen = 0;            // bumped by hudSetLayout: a layout change repaints
HINSTANCE g_inst = nullptr;
const wchar_t kClass[] = L"MozaVIHud";
constexpr UINT kNoZ = SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE;
int placeLogs = 0;

void hudLog(const char* what, HWND owner, const RECT& rc) {  // where a window went, into ViceHook's log
    if (!g_log) return;
    char line[256];
    RECT orc{};
    GetWindowRect(owner, &orc);
    std::snprintf(line, sizeof line, "MozaVI HUD: %s shown at %ld,%ld %ldx%ld over game window %p (%ld,%ld %ldx%ld)", what,
                  rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, static_cast<void*>(owner), orc.left, orc.top,
                  orc.right - orc.left, orc.bottom - orc.top);
    g_log(line);
}

struct Found { HWND best; LONG area; };

BOOL CALLBACK findGame(HWND h, LPARAM lp) {
    auto* f = reinterpret_cast<Found*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h)) return TRUE;
    if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    if (!wcscmp(cls, L"ConsoleWindowClass") || !wcscmp(cls, L"ViceHookOverlay") || !wcscmp(cls, kClass)) return TRUE;
    RECT r{};
    GetClientRect(h, &r);
    const LONG area = r.right * r.bottom;
    if (r.right >= 320 && r.bottom >= 180 && area > f->area) f->best = h, f->area = area;
    return TRUE;
}

HWND gameWindow() {
    Found f{nullptr, 0};
    EnumWindows(findGame, reinterpret_cast<LPARAM>(&f));
    return f.best;
}

struct Surface {  // a DIB the render target draws into, handed to UpdateLayeredWindow
    HDC mem = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ original = nullptr;  // the DC's own bitmap, put back before a DIB is deleted (a selected one cannot be)
    int w = 0, h = 0;
    bool size(int nw, int nh) {
        if (!mem) mem = CreateCompatibleDC(nullptr);
        if (!mem) return false;
        if (nw == w && nh == h && dib) return true;
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), nw, -nh, 1, 32, BI_RGB};
        void* bits = nullptr;
        HBITMAP fresh = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!fresh) return false;
        HGDIOBJ prev = SelectObject(mem, fresh);
        if (!original) original = prev;
        if (dib) DeleteObject(dib);  // no longer selected
        dib = fresh, w = nw, h = nh;
        return true;
    }
    void release() {
        if (mem && original) SelectObject(mem, original);
        if (dib) DeleteObject(dib);
        if (mem) DeleteDC(mem);
        *this = Surface{};
    }
};

// One layered window: created on demand, shown above the game window only, never activated, clicks pass through.
struct Layer {
    const char* name;
    HWND win = nullptr;
    Surface surf;
    bool shown = false;
    RECT lastRect{};
    void destroy() {
        if (win) DestroyWindow(win);
        win = nullptr, shown = false;
    }
    void hide() {
        if (win && IsWindowVisible(win)) SetWindowPos(win, nullptr, 0, 0, 0, 0, kNoZ | SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW);
        shown = false;
    }
    bool ensure(HWND owner) {
        if (win && IsWindow(win)) return true;
        win = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClass,
                              L"MozaVI HUD", WS_POPUP, 0, 0, 1, 1, owner, nullptr, g_inst, nullptr);
        if (!win) return false;
        // Straight above the game window, below whatever is above it (a new window would otherwise go on top of other
        // programs too).
        HWND above = GetWindow(owner, GW_HWNDPREV);
        if (above && above != win) SetWindowPos(win, above, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        shown = false;
        return true;
    }
    // After painting into surf: move (without touching the z-order: raising an owned window raises its owner, the
    // game, over other programs; user: the game window kept popping up) and show.
    bool present(HWND owner, const RECT& rc) {
        if (!EqualRect(&rc, &lastRect) || !shown) SetWindowPos(win, nullptr, rc.left, rc.top, surf.w, surf.h, kNoZ);
        POINT src{0, 0};
        SIZE sz{surf.w, surf.h};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        if (!UpdateLayeredWindow(win, nullptr, nullptr, &sz, surf.mem, &src, 0, &blend, ULW_ALPHA)) {
            destroy();
            return false;
        }
        lastRect = rc;
        if (!shown) {
            SetWindowPos(win, nullptr, 0, 0, 0, 0, kNoZ | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW), shown = true;
            if (placeLogs++ < 10) hudLog(name, owner, rc);
        }
        return true;
    }
};

ID2D1DCRenderTarget* makeTarget(ID2D1Factory* d2d) {
    // Software: the picture ends up in a DIB anyway (as ViceHook's overlay).
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                              96.f, 96.f);
    ID2D1DCRenderTarget* rt = nullptr;
    if (FAILED(d2d->CreateDCRenderTarget(&props, &rt))) return nullptr;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    return rt;
}

// [hud] Icons: MozaVI-Icons beside the plugin (and MozaVI.ini), with a trailing backslash.
void iconDir(wchar_t* out, size_t n) {
    out[0] = 0;
    if (!GetModuleFileNameW(g_inst, out, static_cast<DWORD>(n))) return;
    if (wchar_t* slash = wcsrchr(out, L'\\')) *(slash + 1) = 0;
    wcscat_s(out, n, L"MozaVI-Icons\\");
}

// The wheel and pedal display as drawn: the rim to half a degree, the pedals to 1/255 (repaint only on a change).
struct WheelSeen {
    long rim = 0, thr = 0, brk = 0, clu = 0;
    bool operator==(const WheelSeen& o) const { return rim == o.rim && thr == o.thr && brk == o.brk && clu == o.clu; }
};
WheelSeen wheelSeen(const HudData& d) {
    return {std::lround(d.rimDeg * 2.0f), std::lround(d.throttle * 255.0f), std::lround(d.brake * 255.0f),
            std::lround(d.clutch * 255.0f)};
}

[[noreturn]] void endThread() {
    // A plain store, then ExitThread: once hudStop sees the flag, a thread outside this module can only be inside
    // ExitThread, which never returns (a SetEvent here could be caught mid-call and return into unmapped code).
    g_exiting.store(true, std::memory_order_release);
    ExitThread(0);
}

DWORD WINAPI hudThread(void*) {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);  // client sizes in real pixels
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = g_inst;
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);

    HudPainter painter;
    ID2D1DCRenderTarget* rt = painter.init() ? makeTarget(painter.d2d) : nullptr;
    Layer hud{"dash"}, menu{"menu"}, wheel{"wheel and pedals"};
    HWND owner = nullptr;
    HudData last;
    MenuView lastMenu;
    WheelSeen lastWheel;
    unsigned lastWheelGen = ~0u;
    float needle = 0, lastNeedle = -1;
    unsigned lastGen = ~0u;
    unsigned long long lastFlash = ~0ull;
    ULONGLONG lastFind = 0, lastStep = GetTickCount64();
    while (rt) {
        if (MsgWaitForMultipleObjects(1, &g_stopEvent, FALSE, 16, QS_ALLINPUT) == WAIT_OBJECT_0) break;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);

        HudData d;
        MenuView m;
        HudLayout L;
        ULONGLONG at;
        unsigned gen;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            d = g_data, m = g_menu, L = g_layout, at = g_dataAt, gen = g_layoutGen;
        }
        const ULONGLONG now = GetTickCount64();
        const float dt = std::min(0.1f, (now - lastStep) / 1000.0f);
        lastStep = now;
        if (!owner || !IsWindow(owner) || now - lastFind > 1000) {
            HWND g = gameWindow();
            lastFind = now;
            if (g != owner) hud.destroy(), menu.destroy(), wheel.destroy(), owner = g;
        }
        // Windows shows owned windows again on its own when the owner comes back from minimised: trust what is on
        // screen, not the flag, so such a window is repainted or hidden again.
        if (hud.win && (IsWindowVisible(hud.win) != FALSE) != hud.shown) hud.shown = false, hud.hide();
        if (menu.win && (IsWindowVisible(menu.win) != FALSE) != menu.shown) menu.shown = false, menu.hide();
        if (wheel.win && (IsWindowVisible(wheel.win) != FALSE) != wheel.shown) wheel.shown = false, wheel.hide();
        // [hud] Icons: the PNGs are read the first time the option is on (once; a later change needs a reload).
        if (L.icons && !painter.iconsLoaded()) {
            wchar_t dir[MAX_PATH];
            iconDir(dir, MAX_PATH);
            painter.loadIcons(dir, g_log);
        }

        // Shown while the script says so, on a visible game window. The script stops while the game window is
        // dragged (the game's thread is in the move loop), so the last picture stays for up to 3 s without news (user:
        // it vanished and came back while dragging the window). Leaving the car hides it at once (show = false).
        const bool ownerOk = owner && IsWindowVisible(owner) && !IsIconic(owner);
        const bool fresh = now - at < 3000;
        RECT cr{};
        POINT org{0, 0};
        if (ownerOk && (!GetClientRect(owner, &cr) || cr.right <= 0 || cr.bottom <= 0)) continue;
        if (ownerOk) ClientToScreen(owner, &org);
        if (ownerOk) g_aspect.store(static_cast<float>(cr.right) / static_cast<float>(cr.bottom), std::memory_order_relaxed);

        // The HUD.
        if (!(L.enable && d.show && fresh && ownerOk)) {
            hud.hide();
            needle = 0;
        } else {
            // An electric car's dial: power in percent, from -25 (full regen) at 0 to 100 at 125.
            const float target = d.electric ? 25.0f + 100.0f * d.power : d.engineRpm;
            needle += (target - needle) * (1.0f - std::exp(-dt / 0.06f));  // a real needle's lag (ticks ~18 Hz)
            RECT rc;  // where the window goes, in screen pixels
            if (L.style == 1) {
                rc = {org.x, org.y, org.x + std::min<LONG>(cr.right, 16384), org.y + std::min<LONG>(cr.bottom, 16384)};
            } else {
                const LONG s = std::clamp<LONG>(static_cast<LONG>(L.size * cr.bottom), 64, std::min(cr.right, cr.bottom));
                LONG x = static_cast<LONG>(L.x * cr.right) - s / 2, y = static_cast<LONG>(L.y * cr.bottom) - s / 2;
                x = std::clamp<LONG>(x, 0, cr.right - s), y = std::clamp<LONG>(y, 0, cr.bottom - s);
                rc = {org.x + x, org.y + y, org.x + x + s, org.y + y + s};
            }
            const unsigned long long flash = (d.limiter || d.refused || (d.stall > 0.05f && !d.stalled)) ? now / 70 : 0;
            const float step = (d.electric ? 125.0f : hudDialMax(d.maxRpm)) / 1500.0f;  // under a pixel of needle travel: no repaint
            const bool needleSame = L.style == 1 || std::fabs(needle - lastNeedle) < step;  // the ikt style has none
            const bool same = hud.shown && EqualRect(&rc, &hud.lastRect) && d == last && needleSame && flash == lastFlash &&
                              gen == lastGen;
            if (!same && hud.ensure(owner) && hud.surf.size(rc.right - rc.left, rc.bottom - rc.top)) {
                RECT all{0, 0, hud.surf.w, hud.surf.h};
                rt->BindDC(hud.surf.mem, &all);
                rt->BeginDraw();
                rt->Clear(D2D1::ColorF(0, 0, 0, 0));
                painter.paint(rt, d, L, static_cast<float>(hud.surf.w), static_cast<float>(hud.surf.h), needle, now);
                if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
                    painter.dropBitmaps();  // the icons' bitmaps belong to the old target
                    rt->Release();
                    rt = makeTarget(painter.d2d);
                    continue;
                }
                if (hud.present(owner, rc)) last = d, lastNeedle = needle, lastFlash = flash, lastGen = gen;
            }
        }

        // ikt's wheel and pedal display ([hud] WheelPedalDisplay): a window just around the wheel (room for a square
        // texture at any angle) and the pedal box, kept inside the game window. Repainted when the rim moves half a
        // degree or a pedal 1/255.
        if (!(L.enable && L.wheelPedal && d.wheelShow && fresh && ownerOk)) {
            wheel.hide();
        } else {
            const float W = static_cast<float>(cr.right), H = static_cast<float>(cr.bottom);
            const float half = L.wheelSize * W * 0.7072f + 2.0f;
            const float pbw = (L.pedalW + L.pedalPadX) * W / 2 + 1.0f, pbh = (L.pedalH + L.pedalPadY) * H / 2 + 1.0f;
            const RECT a{static_cast<LONG>(L.wheelX * W - half), static_cast<LONG>(L.wheelY * H - half),
                         static_cast<LONG>(std::ceil(L.wheelX * W + half)), static_cast<LONG>(std::ceil(L.wheelY * H + half))};
            const RECT b{static_cast<LONG>(L.pedalX * W - pbw), static_cast<LONG>(L.pedalY * H - pbh),
                         static_cast<LONG>(std::ceil(L.pedalX * W + pbw)), static_cast<LONG>(std::ceil(L.pedalY * H + pbh))};
            const RECT client{0, 0, cr.right, cr.bottom};
            RECT u{}, in{};
            UnionRect(&u, &a, &b);
            if (!IntersectRect(&in, &u, &client) || in.right - in.left > 16384 || in.bottom - in.top > 16384) {
                wheel.hide();
            } else {
                const RECT rc{org.x + in.left, org.y + in.top, org.x + in.right, org.y + in.bottom};
                const WheelSeen seen = wheelSeen(d);
                const bool same = wheel.shown && EqualRect(&rc, &wheel.lastRect) && seen == lastWheel && gen == lastWheelGen;
                if (!same && wheel.ensure(owner) && wheel.surf.size(rc.right - rc.left, rc.bottom - rc.top)) {
                    RECT all{0, 0, wheel.surf.w, wheel.surf.h};
                    rt->BindDC(wheel.surf.mem, &all);
                    rt->BeginDraw();
                    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
                    painter.paintWheel(rt, d, L, W, H, static_cast<float>(in.left), static_cast<float>(in.top));
                    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
                        painter.dropBitmaps();
                        rt->Release();
                        rt = makeTarget(painter.d2d);
                        continue;
                    }
                    if (wheel.present(owner, rc)) lastWheel = seen, lastWheelGen = gen;
                }
            }
        }

        // The menu: a panel 42% of the game window's height wide and 84% high, its top left at [menu] X, Y (by default
        // 2.5% from the left, 8% from the top). Kept inside the window.
        if (!(m.open && ownerOk)) {
            menu.hide();
        } else {
            const LONG mw = std::max<LONG>(240, static_cast<LONG>(0.42f * cr.bottom));
            const LONG mh = std::max<LONG>(200, static_cast<LONG>(0.84f * cr.bottom));
            const LONG mx = std::clamp<LONG>(static_cast<LONG>(m.x * cr.right), 0, std::max<LONG>(0, cr.right - mw));
            const LONG my = std::clamp<LONG>(static_cast<LONG>(m.y * cr.bottom), 0, std::max<LONG>(0, cr.bottom - mh));
            const RECT rc{org.x + mx, org.y + my, org.x + mx + std::min(mw, cr.right), org.y + my + std::min(mh, cr.bottom)};
            const bool same = menu.shown && EqualRect(&rc, &menu.lastRect) && m == lastMenu;
            if (!same && menu.ensure(owner) && menu.surf.size(rc.right - rc.left, rc.bottom - rc.top)) {
                RECT all{0, 0, menu.surf.w, menu.surf.h};
                rt->BindDC(menu.surf.mem, &all);
                rt->BeginDraw();
                rt->Clear(D2D1::ColorF(0, 0, 0, 0));
                painter.paintMenu(rt, m, static_cast<float>(menu.surf.w), static_cast<float>(menu.surf.h));
                if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
                    painter.dropBitmaps();  // the icons' bitmaps belong to the old target
                    rt->Release();
                    rt = makeTarget(painter.d2d);
                    continue;
                }
                if (menu.present(owner, rc)) lastMenu = m;
            }
        }
    }
    // Stopping (from DllMain, under the loader lock): only what is plainly safe there. The Direct2D / DirectWrite
    // objects are left (a small one-off leak per plugin reload) rather than released under the loader lock.
    hud.destroy(), menu.destroy(), wheel.destroy();
    hud.surf.release(), menu.surf.release(), wheel.surf.release();
    UnregisterClassW(kClass, g_inst);
    endThread();
}

// The module's address range, to see whether a thread is still inside it.
bool inModule(DWORD64 ip) {
    const auto base = reinterpret_cast<const unsigned char*>(g_inst);
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const DWORD64 lo = reinterpret_cast<DWORD64>(base), hi = lo + nt->OptionalHeader.SizeOfImage;
    return ip >= lo && ip < hi;
}

}  // namespace

bool HudData::operator==(const HudData& o) const {
    // Compared as drawn (the needle is compared on its own): whole speed units, stall in percent.
    return show == o.show && gear == o.gear && topGear == o.topGear && mode == o.mode && gameGearbox == o.gameGearbox &&
           limiter == o.limiter && stalled == o.stalled && refused == o.refused && maxRpm == o.maxRpm &&
           electric == o.electric &&
           std::lround(rpm * 1000) == std::lround(o.rpm * 1000) && std::lround(stall * 100) == std::lround(o.stall * 100) &&
           std::lround(speedMs * 3.6f) == std::lround(o.speedMs * 3.6f) &&
           std::lround(speedMs / 0.44704f) == std::lround(o.speedMs / 0.44704f) && unit == o.unit &&
           absLamp == o.absLamp && tcsLamp == o.tcsLamp && limiterLamp == o.limiterLamp && handbrake == o.handbrake &&
           absOn == o.absOn && tcsOn == o.tcsOn && espOn == o.espOn && espLamp == o.espLamp &&
           lsdOn == o.lsdOn && lsdLamp == o.lsdLamp && lcState == o.lcState && shiftHint == o.shiftHint &&
           std::lround(cruiseSet * 10) == std::lround(o.cruiseSet * 10);
}

bool MenuView::operator==(const MenuView& o) const {
    if (open != o.open || count != o.count || sel != o.sel || std::strcmp(title, o.title) || std::strcmp(page, o.page) ||
        std::strcmp(help, o.help) || std::strcmp(keys, o.keys))
        return false;
    for (int i = 0; i < count && i < static_cast<int>(sizeof rows / sizeof rows[0]); ++i)
        if (rows[i].kind != o.rows[i].kind || std::strcmp(rows[i].label, o.rows[i].label) ||
            std::strcmp(rows[i].value, o.rows[i].value))
            return false;
    return true;
}

void hudStart(const HudLayout& layout, void (*log)(const char*)) {
    if (g_thread) return;
    g_layout = layout;
    g_log = log;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&hudStart), &g_inst);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_exiting.store(false);
    g_thread = CreateThread(nullptr, 0, hudThread, nullptr, 0, nullptr);
}

void hudStop() {
    if (!g_thread) return;
    SetEvent(g_stopEvent);
    // In DllMain, under the loader lock: the thread cannot finish exiting (ExitThread waits for the loader lock), so
    // wait for its last word, then until it is provably out of this module's code (parked in ExitThread), so the
    // module is never unmapped under it. If it never says it is done, end it: running freed code would be worse.
    bool out = false, said = false;
    const ULONGLONG end = GetTickCount64() + 3000;  // a deadline, not a count (Sleep(1) can be ~16 ms)
    while ((said = g_exiting.load(std::memory_order_acquire)) == false && GetTickCount64() < end) Sleep(1);
    if (said) {
        const ULONGLONG end2 = GetTickCount64() + 1000;
        while (!out && GetTickCount64() < end2) {
            if (SuspendThread(g_thread) == static_cast<DWORD>(-1)) { out = true; break; }  // already gone
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            const bool got = GetThreadContext(g_thread, &c) != FALSE;
            ResumeThread(g_thread);
            if (got && !inModule(c.Rip)) out = true;
            else Sleep(1);
        }
    }
    if (!out) TerminateThread(g_thread, 0);
    CloseHandle(g_thread);
    CloseHandle(g_stopEvent);
    g_thread = g_stopEvent = nullptr;
}

void hudSet(const HudData& d) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_data = d;
    g_dataAt = GetTickCount64();
}

float hudGameAspect() { return g_aspect.load(std::memory_order_relaxed); }

void hudSetMenu(const MenuView& m) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_menu = m;
}

void hudSetLayout(const HudLayout& layout) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_layout = layout;
    ++g_layoutGen;
}
