// MozaVI HUD drawing (see hud_paint.h).
//
// dash: a round rev counter as in a car's instrument cluster. A 240-degree dial from bottom left over the top to
// bottom right, numbered in thousands of rpm, with the redline zone in red from 90% of the engine's limiter; an
// outer-ring needle (no hub, so the middle stays free); a lit arc inside the ticks that follows the needle (white,
// amber near the redline, red past it); in the middle the gear (N green, top gear amber, flashing red at the limiter
// as a shift light), above it the gearbox mode, below it the speed; warnings (STALLED, STALLING, TOO FAST) at the
// bottom of the dial.
// ikt: ikt's Manual Transmission HUD (ScriptHUD.cpp), as MozaVI had it first: gear, mode letter, speed and an RPM
// bar, outlined text at ikt's default positions.
#include "hud_paint.h"

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

// [hud] Icons: the PNGs are read with WIC (Windows' own image codecs; no other library).
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kStart = 150.0f, kSweep = 240.0f;  // dial angles, degrees clockwise from +x (screen y down)

D2D1_COLOR_F rgba(int r, int g, int b, int a = 255) { return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f, a / 255.f); }
D2D1_POINT_2F at(float cx, float cy, float r, float deg) {
    const float a = deg * kPi / 180.0f;
    return D2D1::Point2F(cx + r * std::cos(a), cy + r * std::sin(a));
}
template <class T> void drop(T*& p) { if (p) p->Release(), p = nullptr; }
// [hud] TopGearColor (0xRRGGBB), or the style's own top gear colour when not set (-1).
D2D1_COLOR_F topColor(int c, D2D1_COLOR_F def) { return c < 0 ? def : rgba((c >> 16) & 255, (c >> 8) & 255, c & 255); }

enum Kind { NUMERAL, GEAR, SPEED, LABEL, CHIP, IKT, MENU_L, MENU_R, MENU_TITLE, MENU_WRAP };

// A filled triangle centred at (cx, cy), s across, pointing up or down: the shift hint ([hud] ShiftHint).
void triangle(ID2D1Factory* d2d, ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, float cx, float cy, float s, bool up,
              D2D1_COLOR_F c) {
    ID2D1PathGeometry* g = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&g))) return;
    ID2D1GeometrySink* k = nullptr;
    if (SUCCEEDED(g->Open(&k))) {
        const float h = s * 0.8f, dir = up ? -1.0f : 1.0f;
        k->BeginFigure(D2D1::Point2F(cx, cy + dir * h / 2), D2D1_FIGURE_BEGIN_FILLED);
        const D2D1_POINT_2F pts[] = {D2D1::Point2F(cx + s / 2, cy - dir * h / 2), D2D1::Point2F(cx - s / 2, cy - dir * h / 2)};
        k->AddLines(pts, 2);
        k->EndFigure(D2D1_FIGURE_END_CLOSED);
        k->Close();
        k->Release();
        br->SetColor(c);
        rt->FillGeometry(g, br);
    }
    g->Release();
}

// ikt's texture file names (Textures.cpp), so ikt's own icons can be copied in as they are.
const wchar_t* const kIconFile[HudPainter::IC_COUNT] = {L"texture_wheel.png", L"texture_abs.png", L"texture_tcs.png",
                                                       L"texture_esp.png", L"texture_handbrake.png",
                                                       L"texture_downshift_protection.png"};
constexpr unsigned kIconMax = 256;  // larger pictures are scaled down once on loading (they are drawn small)

}  // namespace

void HudPainter::loadIcons(const wchar_t* dir, void (*log)(const char*)) {
    if (iconsTried_) return;
    iconsTried_ = true;
    // COM on this thread for WIC (the HUD thread never had it). Left initialised: the thread ends with ExitThread.
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        if (log) log("MozaVI HUD: icons: no WIC imaging factory; drawn icons only");
        if (SUCCEEDED(co)) CoUninitialize();
        return;
    }
    int found = 0;
    for (int i = 0; i < IC_COUNT; ++i) {
        wchar_t path[MAX_PATH];
        if (swprintf_s(path, L"%s%s", dir, kIconFile[i]) < 0) continue;
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) continue;  // not given: the drawn one, quietly
        IWICBitmapDecoder* dec = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICBitmapScaler* scaler = nullptr;
        IWICFormatConverter* conv = nullptr;
        UINT w = 0, h = 0;
        bool ok = SUCCEEDED(wic->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
                  SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0;
        IWICBitmapSource* src = frame;
        if (ok && (w > kIconMax || h > kIconMax)) {
            const float k = static_cast<float>(kIconMax) / static_cast<float>(std::max(w, h));
            const UINT sw = std::max(1u, static_cast<UINT>(w * k)), sh = std::max(1u, static_cast<UINT>(h * k));
            ok = SUCCEEDED(wic->CreateBitmapScaler(&scaler)) &&
                 SUCCEEDED(scaler->Initialize(frame, sw, sh, WICBitmapInterpolationModeFant));
            src = scaler, w = sw, h = sh;
        }
        // Premultiplied BGRA: the HUD's render targets' own format, so the pixels go straight into a bitmap.
        ok = ok && SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
             SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                        WICBitmapPaletteTypeCustom));
        unsigned char* px = ok ? static_cast<unsigned char*>(std::malloc(static_cast<size_t>(w) * h * 4)) : nullptr;
        if (px && FAILED(conv->CopyPixels(nullptr, w * 4, w * h * 4, px))) std::free(px), px = nullptr;
        if (conv) conv->Release();
        if (scaler) scaler->Release();
        if (frame) frame->Release();
        if (dec) dec->Release();
        char line[MAX_PATH + 64];
        std::snprintf(line, sizeof line, "MozaVI HUD: icon %ls %s (%ux%u)", kIconFile[i], px ? "loaded" : "not readable", w, h);
        if (log) log(line);
        if (!px) continue;
        icons_[i].w = w, icons_[i].h = h, icons_[i].px = px;
        ++found;
    }
    wic->Release();
    if (log && !found) log("MozaVI HUD: icons: none found in MozaVI-Icons; drawn icons only");
}

void HudPainter::dropBitmaps() {
    for (auto& ic : icons_) drop(ic.bmp);
    iconRt_ = nullptr;
}

ID2D1Bitmap* HudPainter::icon(ID2D1RenderTarget* rt, const HudLayout& L, int which) {
    if (!L.icons || which < 0 || which >= IC_COUNT || !icons_[which].px) return nullptr;
    if (iconRt_ != rt) dropBitmaps(), iconRt_ = rt;
    IconPx& ic = icons_[which];
    if (!ic.bmp) {
        const auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(rt->CreateBitmap(D2D1::SizeU(ic.w, ic.h), ic.px, ic.w * 4, props, &ic.bmp))) ic.bmp = nullptr;
    }
    return ic.bmp;
}

void HudPainter::drawIcon(ID2D1RenderTarget* rt, ID2D1Bitmap* bmp, ID2D1SolidColorBrush* br, D2D1_RECT_F box, bool lit,
                          D2D1_COLOR_F dark, float opacity) {
    // Fitted into the box, its shape kept, centred.
    const D2D1_SIZE_F s = bmp->GetSize();
    if (s.width <= 0 || s.height <= 0) return;
    const float bw = box.right - box.left, bh = box.bottom - box.top;
    const float k = std::min(bw / s.width, bh / s.height);
    const float w = s.width * k, h = s.height * k, x = box.left + (bw - w) / 2, y = box.top + (bh - h) / 2;
    const D2D1_RECT_F dst = D2D1::RectF(x, y, x + w, y + h);
    if (lit) {
        rt->DrawBitmap(bmp, dst, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }
    // ikt draws an off lamp's texture tinted black; here the icon's shape filled with the style's dark colour. Direct2D
    // needs aliased drawing for an opacity mask.
    const D2D1_ANTIALIAS_MODE aa = rt->GetAntialiasMode();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    br->SetColor(D2D1::ColorF(dark.r, dark.g, dark.b, dark.a * opacity));
    const D2D1_RECT_F srcRect = D2D1::RectF(0, 0, s.width, s.height);
    rt->FillOpacityMask(bmp, br, D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &dst, &srcRect);
    rt->SetAntialiasMode(aa);
}

float hudDialMax(float maxRpm) {
    if (maxRpm <= 0) return 8000.0f;
    return std::max(4000.0f, std::ceil(maxRpm * 1.1f / 1000.0f) * 1000.0f);
}

bool HudPainter::init() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d))) return false;
    return SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                         reinterpret_cast<IUnknown**>(&dw)));
}

void HudPainter::release() {
    dropBitmaps();
    for (auto& ic : icons_) std::free(ic.px), ic = IconPx{};
    iconsTried_ = false;
    for (int i = 0; i < nfmts_; ++i) drop(fmts_[i].f);
    nfmts_ = 0;
    drop(dw);
    drop(d2d);
}

IDWriteTextFormat* HudPainter::format(float px, int kind) {
    const int want = std::max(4, static_cast<int>(px + 0.5f));
    for (int i = 0; i < nfmts_; ++i)
        if (fmts_[i].px == want && fmts_[i].kind == kind) return fmts_[i].f;
    if (nfmts_ == static_cast<int>(std::size(fmts_))) return nullptr;  // full: beginFrame empties it between frames
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_SEMI_BOLD;
    DWRITE_FONT_STRETCH stretch = DWRITE_FONT_STRETCH_NORMAL;
    if (kind == GEAR) weight = DWRITE_FONT_WEIGHT_BOLD;
    if (kind == SPEED) weight = DWRITE_FONT_WEIGHT_BOLD, stretch = DWRITE_FONT_STRETCH_SEMI_CONDENSED;
    if (kind == LABEL || kind == MENU_WRAP) weight = DWRITE_FONT_WEIGHT_NORMAL;
    if (kind == MENU_L || kind == MENU_R) weight = DWRITE_FONT_WEIGHT_MEDIUM;
    if (kind == MENU_TITLE) weight = DWRITE_FONT_WEIGHT_BOLD;
    IDWriteTextFormat* f = nullptr;
    dw->CreateTextFormat(L"Bahnschrift", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, stretch,
                         static_cast<float>(want), L"", &f);
    if (!f) return nullptr;
    f->SetWordWrapping(kind == MENU_WRAP ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (kind == MENU_L || kind == MENU_R || kind == MENU_TITLE) {
        f->SetTextAlignment(kind == MENU_R ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else if (kind != IKT && kind != MENU_WRAP) {
        f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    fmts_[nfmts_++] = {want, kind, f};
    return f;
}

// shadow: 0 none, 1 a soft drop shadow (dash), 2 an outline (ikt).
void HudPainter::text(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, const wchar_t* s, IDWriteTextFormat* f,
                      D2D1_RECT_F box, D2D1_COLOR_F c, int shadow) {
    if (!f) return;
    const UINT32 n = static_cast<UINT32>(wcslen(s));
    const float o = std::max(1.0f, f->GetFontSize() / 24.0f);
    auto moved = [&](float dx, float dy) { return D2D1::RectF(box.left + dx, box.top + dy, box.right + dx, box.bottom + dy); };
    if (shadow == 1) {
        br->SetColor(D2D1::ColorF(0, 0, 0, 0.55f * c.a));
        rt->DrawText(s, n, f, moved(0, o), br);
    } else if (shadow == 2) {
        br->SetColor(D2D1::ColorF(0, 0, 0, 0.8f));
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                if (dx || dy) rt->DrawText(s, n, f, moved(dx * o, dy * o), br);
    }
    br->SetColor(c);
    rt->DrawText(s, n, f, box, br);
}

ID2D1PathGeometry* HudPainter::arc(float cx, float cy, float r, float a0, float a1) {
    ID2D1PathGeometry* g = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&g))) return nullptr;
    ID2D1GeometrySink* k = nullptr;
    if (FAILED(g->Open(&k))) { g->Release(); return nullptr; }
    k->BeginFigure(at(cx, cy, r, a0), D2D1_FIGURE_BEGIN_HOLLOW);
    k->AddArc(D2D1::ArcSegment(at(cx, cy, r, a1), D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                               a1 - a0 > 180.0f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
    k->EndFigure(D2D1_FIGURE_END_OPEN);
    k->Close();
    k->Release();
    return g;
}

void HudPainter::beginFrame() {
    if (nfmts_ > static_cast<int>(std::size(fmts_)) - 10) {  // a frame needs at most ~8 formats
        for (int i = 0; i < nfmts_; ++i) drop(fmts_[i].f);
        nfmts_ = 0;
    }
}

void HudPainter::paint(ID2D1RenderTarget* rt, const HudData& d, const HudLayout& L, float w, float h, float needleRpm,
                       unsigned long long now) {
    beginFrame();
    if (L.style == 1) paintIkt(rt, d, L, w, h);
    else paintDash(rt, d, L, std::min(w, h), needleRpm, now);
}

void HudPainter::paintDash(ID2D1RenderTarget* rt, const HudData& d, const HudLayout& L, float s, float needleRpm,
                           unsigned long long now) {
    ID2D1SolidColorBrush* br = nullptr;
    if (FAILED(rt->CreateSolidColorBrush(rgba(255, 255, 255), &br))) return;
    const float c = s / 2, R = s * 0.47f;
    // An electric car: a power meter, -25% (regen) .. 100% on a 0..125 scale (0% at 25); no redline.
    const bool ev = d.electric;
    const float dialMax = ev ? 125.0f : hudDialMax(d.maxRpm);
    const float redline = ev ? 1e9f : d.maxRpm > 0 ? std::round(d.maxRpm * 0.9f / 250.0f) * 250.0f : dialMax - 1000.0f;
    auto angle = [&](float rpm) { return kStart + kSweep * std::clamp(rpm / dialMax, 0.0f, 1.0f); };
    const bool flash = (now / 70) % 2 == 0;  // ~7 Hz

    // Face: a soft shadow, a dark disc that lightens toward the middle, a metal-look bezel.
    br->SetColor(D2D1::ColorF(0, 0, 0, 0.30f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(c, c + R * 0.02f), R * 1.03f, R * 1.03f), br);
    {
        D2D1_GRADIENT_STOP stops[] = {{0.0f, rgba(30, 35, 45, 235)}, {0.75f, rgba(14, 16, 22, 235)}, {1.0f, rgba(6, 7, 10, 240)}};
        ID2D1GradientStopCollection* sc = nullptr;
        ID2D1RadialGradientBrush* face = nullptr;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, &sc)) &&
            SUCCEEDED(rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(c, c - R * 0.15f),
                                                                                       D2D1::Point2F(0, 0), R * 1.1f, R * 1.1f),
                                                    sc, &face)))
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(c, c), R, R), face);
        drop(face);
        drop(sc);
    }
    {
        D2D1_GRADIENT_STOP stops[] = {{0.0f, rgba(170, 176, 188)}, {0.5f, rgba(70, 74, 82)}, {1.0f, rgba(30, 32, 36)}};
        ID2D1GradientStopCollection* sc = nullptr;
        ID2D1LinearGradientBrush* rim = nullptr;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, &sc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(c, c - R), D2D1::Point2F(c, c + R)),
                                                    sc, &rim)))
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(c, c), R - R * 0.018f, R - R * 0.018f), rim, R * 0.036f);
        drop(rim);
        drop(sc);
    }

    // Redline zone (electric: the regen zone, green).
    if (ID2D1PathGeometry* g = ev ? arc(c, c, R * 0.865f, angle(0.0f), angle(25.0f))
                                  : arc(c, c, R * 0.865f, angle(redline), angle(dialMax))) {
        br->SetColor(ev ? rgba(40, 190, 90, 230) : rgba(215, 30, 30, 230));
        rt->DrawGeometry(g, br, R * 0.075f);
        g->Release();
    }

    // Ticks: majors every 1000 rpm (numbered), minors every 250 (500 on a long dial). Electric: majors every 25%,
    // numbered 0..100 (the regen end unnumbered), minors every 5%.
    const float unit = ev ? 25.0f : 1000.0f;
    const float minor = ev ? 5.0f : dialMax > 9000 ? 500.0f : 250.0f;
    for (float r = 0; r <= dialMax + (ev ? 0.01f : 1.0f); r += minor) {
        const bool major = std::fmod(r + 0.01f, unit) < 0.1f,
                   half = !major && (ev ? std::fmod(r + 0.01f, 12.5f) < 0.1f : std::fmod(r, 500.0f) < 1.0f);
        const float a = angle(r);
        const float r0 = R * (major ? 0.79f : half ? 0.83f : 0.86f), r1 = R * 0.925f;
        br->SetColor(r >= redline - 1 ? rgba(255, 235, 235) : major ? rgba(240, 242, 246) : rgba(150, 156, 166));
        rt->DrawLine(at(c, c, r0, a), at(c, c, r1, a), br, R * (major ? 0.024f : half ? 0.016f : 0.010f));
        if (major && !(ev && r < 1.0f)) {
            wchar_t num[8];
            swprintf_s(num, L"%d", ev ? static_cast<int>(r - 25.0f + 0.5f) : static_cast<int>(r / 1000.0f + 0.5f));
            const D2D1_POINT_2F p = at(c, c, R * 0.615f, a);
            const float bx = R * 0.16f;
            text(rt, br, num, format(R * 0.15f, NUMERAL), D2D1::RectF(p.x - bx, p.y - bx, p.x + bx, p.y + bx),
                 r >= redline - 1 ? rgba(255, 90, 80) : rgba(235, 238, 244), 1);
        }
    }

    // Lit arc following the needle.
    const float needle = std::clamp(needleRpm, 0.0f, dialMax);
    const float frac = ev ? 0.0f : d.maxRpm > 0 ? needle / d.maxRpm : needle / dialMax;
    D2D1_COLOR_F lit = ev && needle < 25.0f ? rgba(70, 220, 120)
                       : frac >= 0.9f       ? rgba(255, 50, 40)
                       : frac >= 0.75f      ? rgba(255, 170, 40)
                                            : rgba(120, 205, 255);
    // Electric: lit from 0% (25 on the scale) to the needle, either way.
    const float litFrom = ev ? std::min(needle, 25.0f) : 0.0f, litTo = ev ? std::max(needle, 25.0f) : needle;
    if (ev ? litTo - litFrom > 0.5f : needle > 30) {
        if (ID2D1PathGeometry* g = arc(c, c, R * 0.75f, angle(litFrom), angle(litTo))) {
            br->SetColor(D2D1::ColorF(lit.r, lit.g, lit.b, 0.22f));
            rt->DrawGeometry(g, br, R * 0.06f);  // glow
            br->SetColor(lit);
            rt->DrawGeometry(g, br, R * 0.022f);
            g->Release();
        }
    }

    // Needle: an outer-ring pointer, tapered, with a glow and a shadow.
    {
        const float a = angle(needle), r0 = R * 0.70f, r1 = R * 0.965f;
        const float rad = a * kPi / 180.0f;
        const D2D1_POINT_2F n = D2D1::Point2F(-std::sin(rad), std::cos(rad));  // across the needle
        auto quad = [&](float w0, float w1, float dx, float dy) {
            ID2D1PathGeometry* g = nullptr;
            if (FAILED(d2d->CreatePathGeometry(&g))) return g;
            ID2D1GeometrySink* k = nullptr;
            if (FAILED(g->Open(&k))) { g->Release(); return static_cast<ID2D1PathGeometry*>(nullptr); }
            const D2D1_POINT_2F p0 = at(c + dx, c + dy, r0, a), p1 = at(c + dx, c + dy, r1, a);
            k->BeginFigure(D2D1::Point2F(p0.x + n.x * w0, p0.y + n.y * w0), D2D1_FIGURE_BEGIN_FILLED);
            const D2D1_POINT_2F pts[] = {D2D1::Point2F(p1.x + n.x * w1, p1.y + n.y * w1), D2D1::Point2F(p1.x - n.x * w1, p1.y - n.y * w1),
                                         D2D1::Point2F(p0.x - n.x * w0, p0.y - n.y * w0)};
            k->AddLines(pts, 3);
            k->EndFigure(D2D1_FIGURE_END_CLOSED);
            k->Close();
            k->Release();
            return g;
        };
        if (ID2D1PathGeometry* g = quad(R * 0.028f, R * 0.010f, R * 0.012f, R * 0.02f)) {  // shadow
            br->SetColor(D2D1::ColorF(0, 0, 0, 0.5f));
            rt->FillGeometry(g, br);
            g->Release();
        }
        if (ID2D1PathGeometry* g = quad(R * 0.045f, R * 0.020f, 0, 0)) {  // glow
            br->SetColor(rgba(255, 90, 30, 70));
            rt->FillGeometry(g, br);
            g->Release();
        }
        if (ID2D1PathGeometry* g = quad(R * 0.026f, R * 0.008f, 0, 0)) {
            br->SetColor(rgba(255, 92, 28));
            rt->FillGeometry(g, br);
            g->Release();
        }
    }

    // Middle: mode above, gear, speed below.
    {
        // 'H' ([gearbox] HPattern) is a manual too: "H-PATTERN" in the manual's colour.
        const bool manualMode = d.mode == 'S' || d.mode == 'H';
        const wchar_t* mode = ev ? L"ELECTRIC" : d.gameGearbox ? L"AUTO" : d.mode == 'H' ? L"H-PATTERN" : manualMode ? L"MANUAL" : L"AUTO";
        const D2D1_COLOR_F mc = ev ? rgba(70, 220, 120) : d.gameGearbox ? rgba(60, 150, 255) : manualMode ? rgba(235, 238, 244) : rgba(110, 220, 130);
        IDWriteTextFormat* f = format(R * 0.085f, CHIP);
        const float cw = R * 0.27f, ch = R * 0.065f, cy = c - R * 0.36f;
        br->SetColor(D2D1::ColorF(mc.r, mc.g, mc.b, 0.16f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(c - cw, cy - ch, c + cw, cy + ch), ch * 0.5f, ch * 0.5f), br);
        br->SetColor(D2D1::ColorF(mc.r, mc.g, mc.b, 0.55f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(c - cw, cy - ch, c + cw, cy + ch), ch * 0.5f, ch * 0.5f), br, R * 0.008f);
        text(rt, br, mode, f, D2D1::RectF(c - cw, cy - ch, c + cw, cy + ch), mc, 0);
    }
    {
        wchar_t g[2] = {static_cast<wchar_t>(d.gear), 0};
        D2D1_COLOR_F gc = d.gear == 'N' ? rgba(90, 230, 120) : d.topGear ? topColor(L.topGearColor, rgba(255, 180, 60))
                                                                         : rgba(250, 251, 253);
        if (d.limiter) gc = flash ? rgba(255, 45, 35) : rgba(250, 251, 253);  // shift light
        text(rt, br, g, format(R * 0.60f, GEAR), D2D1::RectF(c - R * 0.4f, c - R * 0.32f, c + R * 0.4f, c + R * 0.30f), gc, 1);
        // [hud] ShiftHint: ikt's shift indicator as an arrow right of the gear (up green, down amber).
        if (L.shiftHint && (d.shiftHint == 1 || d.shiftHint == 2))
            triangle(d2d, rt, br, c + R * 0.34f, c - R * 0.01f, R * 0.11f, d.shiftHint == 1,
                     d.shiftHint == 1 ? rgba(90, 230, 120) : rgba(255, 170, 40));
    }
    if (d.unit != 3) {  // [hud] Speedo=off: no speed (ikt)
        const float v = std::fabs(d.unit == 0 ? d.speedMs * 3.6f : d.unit == 1 ? d.speedMs / 0.44704f : d.speedMs);
        wchar_t sp[16];
        swprintf_s(sp, L"%.0f", v);
        text(rt, br, sp, format(R * 0.23f, SPEED), D2D1::RectF(c - R * 0.5f, c + R * 0.27f, c + R * 0.5f, c + R * 0.55f),
             rgba(250, 251, 253), 1);
        static const wchar_t* kUnit[] = {L"km/h", L"mph", L"m/s"};
        if (L.showUnit)
            text(rt, br, kUnit[std::clamp(d.unit, 0, 2)], format(R * 0.075f, LABEL),
             D2D1::RectF(c - R * 0.4f, c + R * 0.54f, c + R * 0.4f, c + R * 0.64f), rgba(150, 156, 166), 0);
    }
    text(rt, br, ev ? L"POWER %" : L"x1000 r/min", format(R * 0.055f, LABEL), D2D1::RectF(c - R * 0.4f, c + R * 0.83f, c + R * 0.4f, c + R * 0.91f),
         rgba(120, 126, 138), 0);
    // Warnings, in the open bottom of the dial.
    const wchar_t* warn = d.stalled ? L"STALLED" : d.refused ? L"TOO FAST" : d.stall > 0.05f ? L"STALLING" : nullptr;
    if (warn) {
        const D2D1_COLOR_F wc = d.stalled || d.refused ? rgba(255, 70, 55) : rgba(255, 170, 40);
        const D2D1_RECT_F wbox = D2D1::RectF(c - R * 0.45f, c + R * 0.665f, c + R * 0.45f, c + R * 0.805f);
        // [hud] Icons: ikt's downshift protection texture in place of TOO FAST, flashing as the text does.
        ID2D1Bitmap* ds = !d.stalled && d.refused ? icon(rt, L, IC_DSPROT) : nullptr;
        if (ds) drawIcon(rt, ds, br, wbox, true, wc, flash ? 1.0f : 0.6f);
        else text(rt, br, warn, format(R * 0.085f, CHIP), wbox, (d.stalled || flash) ? wc : D2D1::ColorF(wc.r, wc.g, wc.b, 0.6f), 1);
    } else {
        // Assist lamps (ikt): ABS / TCS amber while they act, cruise green with its set speed, the limiter amber.
        // BrkLamp: BRK red while the handbrake is on. LampList (ikt's dash lights): ABS / TCS / ESC stay in place while
        // switched on, dark until they act, and BRK is always there. LSD (MozaVI's; ikt has no lamp for it) as the
        // assists. LC: ikt's launch control, in ikt's RPM bar colours (staged yellow, holding / launching orange).
        // icon: ikt's texture for the lamp ([hud] Icons; -1 none), lit: drawn in its own colours (else a dark shape).
        struct Lamp { wchar_t t[16]; D2D1_COLOR_F c; int icon; bool lit; } lamps[9];
        int n = 0;
        const D2D1_COLOR_F amber = rgba(255, 170, 40), red = rgba(255, 60, 45), dark = rgba(105, 110, 122);
        auto assist = [&](bool on, bool lit, const wchar_t* t, int ic) {
            if (lit || (L.lampList && on)) lamps[n] = {L"", lit ? amber : dark, ic, lit}, wcscpy_s(lamps[n++].t, t);
        };
        assist(d.absOn, d.absLamp, L"ABS", IC_ABS);
        assist(d.tcsOn, d.tcsLamp, L"TCS", IC_TCS);
        assist(d.espOn, d.espLamp, L"ESC", IC_ESP);
        assist(d.lsdOn, d.lsdLamp, L"LSD", -1);
        if (d.lcState > 0) lamps[n++] = {L"LC", d.lcState == 1 ? rgba(255, 255, 0) : rgba(255, 127, 0), -1, true};
        if (L.lampList || (L.brkLamp && d.handbrake)) lamps[n++] = {L"BRK", d.handbrake ? red : dark, IC_BRK, d.handbrake};
        if (d.cruiseSet > 0) {
            const float v = d.unit == 1 ? d.cruiseSet / 0.44704f : d.unit == 2 ? d.cruiseSet : d.cruiseSet * 3.6f;
            lamps[n] = {L"", rgba(110, 220, 130), -1, true};
            swprintf_s(lamps[n++].t, L"CC %.0f", v);
        }
        if (d.limiterLamp) lamps[n++] = {L"LIMIT", amber, -1, true};
        // Up to four at full size (as before); more share the same width, smaller.
        const float gap = R * 0.04f, lw = n <= 4 ? R * 0.30f : (R * 1.32f - (n - 1) * gap) / n;
        const float y0 = c + R * 0.68f, y1 = c + R * 0.79f;
        float x = c - (n * lw + (n - 1) * gap) / 2;
        for (int i = 0; i < n; ++i, x += lw + gap) {
            const D2D1_COLOR_F lc = lamps[i].c;
            br->SetColor(D2D1::ColorF(lc.r, lc.g, lc.b, 0.18f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y0, x + lw, y1), R * 0.02f, R * 0.02f), br);
            if (ID2D1Bitmap* b = icon(rt, L, lamps[i].icon)) {
                const float m = (y1 - y0) * 0.08f;
                drawIcon(rt, b, br, D2D1::RectF(x + m, y0 + m, x + lw - m, y1 - m), lamps[i].lit, dark);
                continue;
            }
            text(rt, br, lamps[i].t, format(R * 0.068f * std::min(1.0f, lw / (R * 0.30f) * 1.15f), CHIP),
                 D2D1::RectF(x, y0, x + lw, y1), lc, 0);
        }
    }
    br->Release();
}

void HudPainter::paintIkt(ID2D1RenderTarget* rt, const HudData& d, const HudLayout& L, float W, float H) {
    ID2D1SolidColorBrush* br = nullptr;
    if (FAILED(rt->CreateSolidColorBrush(rgba(255, 255, 255), &br))) return;
    IDWriteTextFormat* f = format(L.textSize * H, IKT);
    IDWriteTextFormat* fs = format(L.textSize * H * 0.5f, IKT);
    auto box = [](float x, float y) { return D2D1::RectF(x, y, x + 4000, y + 4000); };
    // Gear: white, top gear orange.
    wchar_t g[2] = {static_cast<wchar_t>(d.gear), 0};
    text(rt, br, g, f, box(L.gearX * W, L.gearY * H), d.topGear ? topColor(L.topGearColor, rgba(255, 140, 0)) : rgba(255, 255, 255), 2);
    // [hud] ShiftHint: an arrow just right of the gear (ikt's shift indicator; ikt itself only gives it to other mods).
    if (L.shiftHint && (d.shiftHint == 1 || d.shiftHint == 2)) {
        const float th = L.textSize * H;
        triangle(d2d, rt, br, L.gearX * W + th * 0.85f, L.gearY * H + th * 0.62f, th * 0.40f, d.shiftHint == 1,
                 d.shiftHint == 1 ? rgba(90, 230, 120) : rgba(255, 170, 40));
    }
    // Shift mode: S / A; A blue while the game's own gearbox shifts (ikt: MT off).
    wchar_t m[2] = {static_cast<wchar_t>(d.mode), 0};
    text(rt, br, m, f, box(L.modeX * W, L.modeY * H), d.gameGearbox ? rgba(0, 126, 232) : rgba(255, 255, 255), 2);
    // Speed ([hud] Speedo=off: none, as ikt).
    if (d.unit != 3) {
        const float v = d.unit == 0 ? d.speedMs * 3.6f : d.unit == 1 ? d.speedMs / 0.44704f : d.speedMs;
        static const wchar_t* kUnit[] = {L"km/h", L"mph", L"m/s"};
        wchar_t sp[32];
        if (L.showUnit) swprintf_s(sp, L"%03.0f %s", std::fabs(v), kUnit[std::clamp(d.unit, 0, 2)]);
        else swprintf_s(sp, L"%03.0f", std::fabs(v));
        text(rt, br, sp, f, box(L.speedX * W, L.speedY * H), rgba(255, 255, 255), 2);
    }
    if (fs && d.refused) {
        // [hud] Icons: ikt's downshift protection texture above the gear in place of the text.
        if (ID2D1Bitmap* ds = icon(rt, L, IC_DSPROT)) {
            const float s = fs->GetFontSize() * 2.2f, x = L.gearX * W, y = L.gearY * H - s * 1.05f;
            drawIcon(rt, ds, br, D2D1::RectF(x, y, x + s, y + s), true, rgba(255, 80, 60));
        } else {
            text(rt, br, L"TOO FAST", fs, box(L.gearX * W, L.gearY * H - fs->GetFontSize() * 1.2f), rgba(255, 80, 60), 2);
        }
    }
    if (fs && d.stalled) text(rt, br, L"STALLED", fs, box(L.speedX * W, L.speedY * H - fs->GetFontSize() * 1.2f), rgba(255, 80, 60), 2);

    // RPM bar: centred at (rpmX, rpmY); background is 1% of the window taller (ikt).
    const float cx = L.rpmX * W, cy = L.rpmY * H, bw = L.rpmW * W, bh = L.rpmH * H, pad = 0.01f * H;
    br->SetColor(rgba(0, 0, 0, 128));
    rt->FillRectangle(D2D1::RectF(cx - bw / 2, cy - (bh + pad) / 2, cx + bw / 2, cy + (bh + pad) / 2), br);
    float rpm = std::clamp(d.rpm, 0.0f, 1.0f);
    D2D1_COLOR_F col = rgba(255, 255, 255);
    const bool iktCol = L.rpmColors == 1;  // [hud] RpmColors=1: ikt's RPMIndicatorRedline / Revlimit defaults
    if (rpm > L.redline) col = iktCol ? rgba(255, 92, 0) : rgba(255, 140, 0);
    if (d.limiter) col = iktCol ? rgba(255, 0, 0) : rgba(255, 40, 40);
    if (d.stall > 0.0f && std::fabs(d.rpm - 0.2f) <= 0.01f) {  // stall build-up: bar shrinks, orange to red
        const float st = std::clamp(d.stall, 0.0f, 1.0f);
        rpm = 0.2f * (1.0f - st);
        if (!iktCol) {
            col = D2D1::ColorF(1.0f, 0.55f * (1.0f - st), 0.0f, 1.0f);
        } else {
            // ikt: the bar's own colour (white: no saturation) in HSV; hue from 30 degrees at 0.2 down to 0 at 0,
            // saturation and value from the bar's own at 0.2 to full at 0.1. So white, then orange, then red.
            const float hue = rpm / 0.2f * 30.0f;
            const float k = std::clamp((0.2f - rpm) / 0.1f, 0.0f, 1.0f);  // 0 at 0.2, 1 at 0.1 and below
            const float s = k;                                            // white's saturation is 0, its value 1
            const float h6 = hue / 60.0f;
            const float x = 1.0f - std::fabs(std::fmod(h6, 2.0f) - 1.0f);
            const float c = s;  // value 1: chroma = saturation
            const float lo = 1.0f - c;
            col = h6 < 1.0f ? D2D1::ColorF(c + lo, x * c + lo, lo, 1.0f) : D2D1::ColorF(x * c + lo, c + lo, lo, 1.0f);
        }
    }
    // ikt's launch control colours win over the rest (ikt LaunchControlStaged 255,255,0; LaunchControlActive 255,127,0).
    if (d.lcState == 1) col = rgba(255, 255, 0);
    else if (d.lcState >= 2) col = rgba(255, 127, 0);
    br->SetColor(col);
    rt->FillRectangle(D2D1::RectF(cx - bw / 2, cy - bh / 2, cx - bw / 2 + bw * rpm, cy + bh / 2), br);

    // ikt's dash lights in its text form (DashIndicators, Lite), at ikt's place: ABS TCS ESC BRK across the top centre
    // on a half-black box (0.125 x 0.05 of the window). An assist's slot is empty while it is off; a lit one is amber,
    // BRK red; while stalled the assists light up (ikt's bulb check). [hud] LampList, or BrkLamp for BRK alone.
    if (L.lampList || (L.brkLamp && d.handbrake)) {
        const float x0 = 0.5f * W, y0 = 0.035f * H;
        br->SetColor(rgba(0, 0, 0, 127));
        rt->FillRectangle(D2D1::RectF(x0 - 0.0625f * W, y0 - 0.025f * H, x0 + 0.0625f * W, y0 + 0.025f * H), br);
        IDWriteTextFormat* fl = format(0.018f * H, CHIP);
        const D2D1_COLOR_F amber = rgba(245, 166, 21), dim = rgba(70, 72, 78);
        const struct { bool show, lit; const wchar_t* t; float dx; D2D1_COLOR_F on; int icon; } k[] = {
            {L.lampList && d.absOn, d.absLamp || d.stalled, L"ABS", -0.045f, amber, IC_ABS},
            {L.lampList && d.tcsOn, d.tcsLamp || d.stalled, L"TCS", -0.015f, amber, IC_TCS},
            {L.lampList && d.espOn, d.espLamp || d.stalled, L"ESC", 0.015f, amber, IC_ESP},
            {true, d.handbrake, L"BRK", 0.045f, rgba(255, 0, 0), IC_BRK}};
        for (const auto& e : k) {
            if (!e.show) continue;
            // [hud] Icons: ikt's full (not Lite) dash lights: its texture, 0.025 of the window's width square.
            if (ID2D1Bitmap* b = icon(rt, L, e.icon)) {
                const float s = 0.025f * W / 2, lx = x0 + e.dx * W;
                drawIcon(rt, b, br, D2D1::RectF(lx - s, y0 - s, lx + s, y0 + s), e.lit, dim);
            } else if (fl) {
                text(rt, br, e.t, fl, D2D1::RectF(x0 + (e.dx - 0.015f) * W, y0 - 0.025f * H, x0 + (e.dx + 0.015f) * W, y0 + 0.025f * H),
                     e.lit ? e.on : dim, 0);
            }
        }
    }
    br->Release();
}

// ikt's wheel and pedal display (ScriptHUD drawInputWheelInfo, [hud] WheelPedalDisplay): the pedal bars on a dark box
// centred at (PedalInfoX, PedalInfoY), clutch left, brake middle, throttle right, each a third of the box wide and
// rising from its bottom; the wheel centred at (SteeringWheelTextureX, Y), SteeringWheelTextureSz of the window's width
// square, turned by the rim's angle. ikt draws its texture_wheel.png; with no icon here a plain three-spoke wheel is
// drawn, its top marked in the needle's orange so the turn shows.
void HudPainter::paintWheel(ID2D1RenderTarget* rt, const HudData& d, const HudLayout& L, float gw, float gh, float ox,
                            float oy) {
    ID2D1SolidColorBrush* br = nullptr;
    if (FAILED(rt->CreateSolidColorBrush(rgba(255, 255, 255), &br))) return;
    // Pedals.
    const float pcx = L.pedalX * gw - ox, pcy = L.pedalY * gh - oy, pw = L.pedalW * gw, ph = L.pedalH * gh, bw = pw / 3;
    const float boxW = pw + L.pedalPadX * gw, boxH = ph + L.pedalPadY * gh;
    br->SetColor(rgba(0, 0, 0, std::clamp(L.pedalBgA, 0, 255)));
    rt->FillRectangle(D2D1::RectF(pcx - boxW / 2, pcy - boxH / 2, pcx + boxW / 2, pcy + boxH / 2), br);
    const float base = pcy + ph / 2;
    auto bar = [&](float cx, float v, D2D1_COLOR_F c) {
        v = std::clamp(v, 0.0f, 1.0f);
        if (v <= 0.0f) return;
        br->SetColor(c);
        rt->FillRectangle(D2D1::RectF(cx - bw / 2, base - v * ph, cx + bw / 2, base), br);
    };
    bar(pcx - bw, d.clutch, rgba(0, 0, 255));  // ikt PedalInfoClutch 0,0,255
    bar(pcx, d.brake, rgba(255, 0, 0));        // ikt PedalInfoBrake 255,0,0
    bar(pcx + bw, d.throttle, rgba(0, 255, 0));  // ikt PedalInfoThrottle 0,255,0

    // Wheel.
    const float wcx = L.wheelX * gw - ox, wcy = L.wheelY * gh - oy, side = L.wheelSize * gw, r = side / 2;
    D2D1_MATRIX_3X2_F was;
    rt->GetTransform(&was);
    rt->SetTransform(D2D1::Matrix3x2F::Rotation(d.rimDeg, D2D1::Point2F(wcx, wcy)) * was);
    if (ID2D1Bitmap* b = icon(rt, L, IC_WHEEL)) {
        drawIcon(rt, b, br, D2D1::RectF(wcx - r, wcy - r, wcx + r, wcy + r), true, rgba(0, 0, 0));
    } else if (r >= 2.0f) {
        const D2D1_POINT_2F c = D2D1::Point2F(wcx, wcy);
        auto at2 = [&](float dx, float dy) { return D2D1::Point2F(wcx + dx * r, wcy + dy * r); };
        // Spokes (left, right, down) and hub, under the rim.
        br->SetColor(rgba(0, 0, 0, 150));
        rt->DrawLine(at2(-0.80f, 0.06f), at2(0.80f, 0.06f), br, r * 0.24f);
        rt->DrawLine(c, at2(0.0f, 0.82f), br, r * 0.24f);
        br->SetColor(rgba(200, 204, 212));
        rt->DrawLine(at2(-0.80f, 0.04f), at2(0.80f, 0.04f), br, r * 0.14f);
        rt->DrawLine(c, at2(0.0f, 0.80f), br, r * 0.14f);
        br->SetColor(rgba(30, 33, 40, 235));
        rt->FillEllipse(D2D1::Ellipse(c, r * 0.24f, r * 0.24f), br);
        // Rim: a dark edge, then the grip.
        br->SetColor(rgba(0, 0, 0, 150));
        rt->DrawEllipse(D2D1::Ellipse(c, r * 0.82f, r * 0.82f), br, r * 0.26f);
        br->SetColor(rgba(225, 228, 235));
        rt->DrawEllipse(D2D1::Ellipse(c, r * 0.82f, r * 0.82f), br, r * 0.16f);
        // Top marker.
        br->SetColor(rgba(255, 92, 28));
        rt->DrawLine(at2(0.0f, -0.92f), at2(0.0f, -0.72f), br, r * 0.14f);
    }
    rt->SetTransform(was);
    br->Release();
}

// The settings menu: a dark rounded panel in the dash's style. Title bar, the page name, the rows (label left, value
// right, a "›" on rows that open a page), the selected row lit in the needle's orange, the selected setting's help
// below, and the controls along the bottom. Laid out in units of the panel width / 400.
void HudPainter::paintMenu(ID2D1RenderTarget* rt, const MenuView& m, float w, float h) {
    beginFrame();
    if (!m.open) return;
    ID2D1SolidColorBrush* br = nullptr;
    if (FAILED(rt->CreateSolidColorBrush(rgba(255, 255, 255), &br))) return;
    const float u = w / 400.0f;
    const float pad = 14 * u, rowH = 30 * u, headH = 58 * u;
    const int visible = std::min(m.count, std::max(1, static_cast<int>((h - headH - 150 * u) / rowH)));
    int first = 0;  // keep the selection in view
    if (m.sel >= visible) first = std::min(m.sel - visible / 2, m.count - visible);
    first = std::max(0, first);
    const float listTop = headH + 6 * u, listBottom = listTop + visible * rowH;

    // Help text height, measured.
    float helpH = 0;
    IDWriteTextFormat* fh = format(13.5f * u, MENU_WRAP);
    IDWriteTextLayout* helpLayout = nullptr;
    if (fh && m.help[0]) {
        wchar_t wh[256];
        MultiByteToWideChar(CP_UTF8, 0, m.help, -1, wh, 256);
        if (SUCCEEDED(dw->CreateTextLayout(wh, static_cast<UINT32>(wcslen(wh)), fh, w - 2 * pad, 400 * u, &helpLayout))) {
            DWRITE_TEXT_METRICS tm{};
            helpLayout->GetMetrics(&tm);
            helpH = tm.height + 12 * u;
        }
    }
    const float keysH = 26 * u;
    const float panelH = std::min(h, listBottom + 8 * u + helpH + keysH + 6 * u);

    // Panel.
    br->SetColor(D2D1::ColorF(0, 0, 0, 0.35f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(3 * u, 4 * u, w - 1 * u, panelH + 2 * u), 12 * u, 12 * u), br);
    br->SetColor(rgba(14, 16, 22, 238));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, w - 4 * u, panelH - 2 * u), 12 * u, 12 * u), br);
    br->SetColor(rgba(90, 96, 108, 160));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, w - 4.5f * u, panelH - 2.5f * u), 12 * u, 12 * u), br, 1.2f * u);
    // Title bar: an orange rule like the needle.
    br->SetColor(rgba(255, 92, 28));
    rt->FillRectangle(D2D1::RectF(pad, headH - 3 * u, w - 4 * u - pad, headH - 1 * u), br);
    auto wide = [](const char* s, wchar_t* out, int n) { MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n); };
    wchar_t t[64];
    wide(m.title, t, 64);
    text(rt, br, t, format(22 * u, MENU_TITLE), D2D1::RectF(pad, 6 * u, w - pad, 32 * u), rgba(250, 251, 253), 0);
    wide(m.page, t, 64);
    text(rt, br, t, format(13 * u, MENU_L), D2D1::RectF(pad, 32 * u, w - pad, 52 * u), rgba(150, 156, 166), 0);

    // Rows.
    IDWriteTextFormat* fl = format(15 * u, MENU_L);
    IDWriteTextFormat* fr = format(15 * u, MENU_R);
    for (int i = 0; i < visible; ++i) {
        const int k = first + i;
        if (k >= m.count) break;
        const MenuRow& r = m.rows[k];
        const float y0 = listTop + i * rowH, y1 = y0 + rowH;
        const bool sel = k == m.sel;
        if (sel) {
            br->SetColor(rgba(255, 92, 28, 38));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pad - 6 * u, y0 + 1 * u, w - 4 * u - pad + 6 * u, y1 - 1 * u), 6 * u, 6 * u), br);
            br->SetColor(rgba(255, 92, 28));
            rt->FillRectangle(D2D1::RectF(pad - 6 * u, y0 + 5 * u, pad - 3 * u, y1 - 5 * u), br);
        }
        wchar_t lab[64], val[40];
        wide(r.label, lab, 64);
        wide(r.value, val, 40);
        const D2D1_COLOR_F lc = r.kind == 3 ? rgba(130, 136, 148) : sel ? rgba(255, 255, 255) : rgba(214, 218, 226);
        text(rt, br, lab, fl, D2D1::RectF(pad + 4 * u, y0, w - pad - 120 * u, y1), lc, 0);
        if (r.kind == 1) {
            text(rt, br, L"\x203A", fr, D2D1::RectF(w - pad - 120 * u, y0, w - 4 * u - pad, y1), sel ? rgba(255, 140, 80) : rgba(150, 156, 166), 0);
        } else if (val[0]) {
            const bool on = std::wcscmp(val, L"On") == 0, off = std::wcscmp(val, L"Off") == 0;
            const D2D1_COLOR_F vc = on ? rgba(110, 220, 130) : off ? rgba(150, 156, 166) : sel ? rgba(255, 190, 120) : rgba(235, 238, 244);
            wchar_t shown[48];
            swprintf_s(shown, sel && r.kind == 0 && !on && !off ? L"\x2039 %s \x203A" : L"%s", val);
            text(rt, br, shown, fr, D2D1::RectF(w - pad - 170 * u, y0, w - 4 * u - pad, y1), vc, 0);
        }
    }
    // Scroll marks.
    if (first > 0 || first + visible < m.count) {
        br->SetColor(rgba(150, 156, 166, 160));
        const float track = listBottom - listTop, thumb = track * visible / m.count, top = listTop + track * first / m.count;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(w - 9 * u, top, w - 6.5f * u, top + thumb), 1.5f * u, 1.5f * u), br);
    }
    // Help.
    float y = listBottom + 8 * u;
    if (helpLayout) {
        br->SetColor(rgba(255, 255, 255, 14));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pad - 6 * u, y, w - 4 * u - pad + 6 * u, y + helpH - 4 * u), 6 * u, 6 * u), br);
        br->SetColor(rgba(176, 182, 194));
        rt->DrawTextLayout(D2D1::Point2F(pad, y + 4 * u), helpLayout, br);
        helpLayout->Release();
        y += helpH;
    }
    // Controls.
    wchar_t keys[128];
    wide(m.keys, keys, 128);
    text(rt, br, keys, format(12 * u, MENU_L), D2D1::RectF(pad, y, w - pad, y + keysH), rgba(120, 126, 138), 0);
    br->Release();
}
