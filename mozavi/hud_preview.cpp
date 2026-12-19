// Development tool, not part of the plugin: renders MozaVI's HUD (hud_paint.cpp, the same code the plugin draws
// with) in several states onto one PNG, over a dark, game-like background, to check the look without the game.
// Usage: hud_preview <out.png> [cluster side in px, default 360]
#include <windows.h>
#include <wincodec.h>

#include <cstdio>
#include <cwchar>
#include <cstdlib>

#include "hud_paint.h"

namespace {

HudData state(char gear, char mode, bool game, float rpm, float speedKmh, bool limiter = false, float stall = 0,
              bool stalled = false, bool top = false) {
    HudData d;
    d.show = true;
    d.gear = gear, d.mode = mode, d.gameGearbox = game, d.topGear = top;
    d.maxRpm = 5000.0f;  // a car with a 523.6 rad/s limiter (the write-up's drive 2)
    d.engineRpm = rpm;
    d.rpm = rpm <= 0 ? 0 : 0.2f + 0.8f * (rpm - 650.0f) / (5000.0f - 650.0f);
    d.limiter = limiter, d.stall = stall, d.stalled = stalled;
    d.speedMs = speedKmh / 3.6f;
    d.unit = gear == '4' ? 1 : 0;  // one panel in mph
    return d;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { fwprintf(stderr, L"usage: hud_preview <out.png> [side]\n"); return 2; }
    const int side = argc > 2 ? _wtoi(argv[2]) : 360;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HudPainter p;
    if (!p.init()) return 1;
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return 1;

    if (argc > 3 && !wcscmp(argv[3], L"menu")) {  // the settings menu: the main page and the gearbox page
        const UINT mw = side, mh = side * 2, W = mw * 2 + 60, H = mh + 40;
        IWICBitmap* bmp = nullptr;
        wic->CreateBitmap(W, H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
        ID2D1RenderTarget* rt = nullptr;
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                  D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
        if (!bmp || FAILED(p.d2d->CreateWicBitmapRenderTarget(bmp, &props, &rt))) return 1;
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0.38f, 0.46f, 0.52f));
        auto row = [](MenuView& m, const char* l, const char* v, unsigned char k) {
            MenuRow& r = m.rows[m.count++];
            strcpy_s(r.label, l), strcpy_s(r.value, v), r.kind = k;
        };
        MenuView a{};
        a.open = true;
        strcpy_s(a.title, "MozaVI");
        strcpy_s(a.page, "Settings  \xC2\xB7  saved to MozaVI.ini");
        row(a, "Gearbox", "", 1), row(a, "Automatic", "", 1), row(a, "HUD", "", 1), row(a, "Start in", "Manual", 0),
            row(a, "ikt's automatic", "On", 0);
        a.sel = 0;
        strcpy_s(a.help, "Manual gearbox feel: stalling, creep, engine braking, shift cut and blip, shift speed.");
        strcpy_s(a.keys, "\xE2\x86\x91\xE2\x86\x93 select  \xE2\x86\x90\xE2\x86\x92 change  Enter/A open  Del/B back  F11 close");
        MenuView g = a;
        g.count = 0;
        strcpy_s(g.page, "Gearbox");
        const char* rows[][2] = {{"Stalling", "On"}, {"Stall speed", "9%"}, {"Stall rate", "3.75"}, {"Creep", "On"},
                                 {"Creep throttle", "10%"}, {"Creep speed", "10%"}, {"Creep anti-deadzone", "25%"},
                                 {"Engine braking", "On"}, {"Engine braking power", "0.30"}, {"Engine braking from", "75%"},
                                 {"Upshift throttle cut", "On"}, {"Downshift blip", "On"}, {"Shift speed", "x1.00"},
                                 {"Downshift protection", "Off"}, {"Back to 1st when stopped", "Off"}, {"Limiter bounce", "On"}};
        for (auto& r : rows) row(g, r[0], r[1], 0);
        g.sel = 8;
        strcpy_s(g.help, "How strong (ikt 0, off; 0.3 is gentle).");
        rt->SetTransform(D2D1::Matrix3x2F::Translation(20, 20));
        p.paintMenu(rt, a, (float)mw, (float)mh);
        rt->SetTransform(D2D1::Matrix3x2F::Translation((float)mw + 40, 20));
        p.paintMenu(rt, g, (float)mw, (float)mh);
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        if (FAILED(rt->EndDraw())) return 1;
        IWICStream* st = nullptr;
        IWICBitmapEncoder* enc = nullptr;
        IWICBitmapFrameEncode* fr = nullptr;
        wic->CreateStream(&st);
        st->InitializeFromFilename(argv[1], GENERIC_WRITE);
        wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
        enc->Initialize(st, WICBitmapEncoderNoCache);
        enc->CreateNewFrame(&fr, nullptr);
        fr->Initialize(nullptr);
        fr->SetSize(W, H);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
        fr->SetPixelFormat(&fmt);
        fr->WriteSource(bmp, nullptr);
        fr->Commit();
        enc->Commit();
        return 0;
    }

    HudData states[] = {
        state('N', 'S', false, 650, 0),                          // idle in N, manual
        state('3', 'S', false, 3200, 74),                        // mid revs
        state('5', 'S', false, 4990, 168, true, 0, false, true),  // at the limiter in top gear (flash on)
        state('1', 'S', false, 650, 2, false, 0.6f),             // stalling
        state('1', 'S', false, 0, 0, false, 1, true),            // stalled
        state('4', 'A', true, 2400, 96),                         // the game's own gearbox
        state('2', 'A', false, 4300, 61),                        // ikt automatic, near the redline
        state('1', 'A', true, 650, 88),                          // electric, 60% power
        state('1', 'A', true, 650, 42),                          // electric, regen
    };
    states[7].electric = true, states[7].power = 0.6f, states[8].electric = true, states[8].power = -0.18f;
    states[1].absLamp = true, states[1].cruiseSet = 27.78f;  // lamps: ABS and cruise 100
    states[6].tcsLamp = true, states[6].limiterLamp = true;
    const int n = sizeof states / sizeof states[0], cols = 4, rows = (n + cols - 1) / cols + 1;  // + a row for ikt style
    const UINT W = side * cols, H = side * rows;
    IWICBitmap* bmp = nullptr;
    wic->CreateBitmap(W, H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    ID2D1RenderTarget* rt = nullptr;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    if (!bmp || FAILED(p.d2d->CreateWicBitmapRenderTarget(bmp, &props, &rt))) return 1;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    rt->BeginDraw();
    // Background: a dusky sky over a road, so the translucent parts read as they would in game.
    ID2D1GradientStopCollection* sc = nullptr;
    D2D1_GRADIENT_STOP stops[] = {{0.0f, D2D1::ColorF(0.42f, 0.55f, 0.70f)}, {0.55f, D2D1::ColorF(0.85f, 0.62f, 0.45f)},
                                  {0.56f, D2D1::ColorF(0.25f, 0.26f, 0.28f)}, {1.0f, D2D1::ColorF(0.12f, 0.12f, 0.13f)}};
    rt->CreateGradientStopCollection(stops, 4, &sc);
    ID2D1LinearGradientBrush* bg = nullptr;
    rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, (float)side)), sc, &bg);
    for (int r = 0; r < rows; ++r) {
        rt->SetTransform(D2D1::Matrix3x2F::Translation(0, (float)(r * side)));
        rt->FillRectangle(D2D1::RectF(0, 0, (float)W, (float)side), bg);
    }
    HudLayout L;
    for (int i = 0; i < n; ++i) {
        rt->SetTransform(D2D1::Matrix3x2F::Translation((float)((i % cols) * side), (float)((i / cols) * side)));
        p.paint(rt, states[i], L, (float)side, (float)side,
                states[i].electric ? 25.0f + 100.0f * states[i].power : states[i].engineRpm, 0);
    }
    // ikt style, over a 16:9 area of the last row (its positions are fractions of the game window).
    L.style = 1;
    const float iw = (float)W, ih = iw * 9.0f / 16.0f;
    rt->SetTransform(D2D1::Matrix3x2F::Translation(0, (float)((rows - 1) * side) - (ih - side)));
    rt->PushAxisAlignedClip(D2D1::RectF(0, ih - side, iw, ih), D2D1_ANTIALIAS_MODE_ALIASED);
    p.paint(rt, states[1], L, iw, ih, 0, 0);
    rt->PopAxisAlignedClip();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    HRESULT hr = rt->EndDraw();
    if (FAILED(hr)) { fwprintf(stderr, L"draw failed %08lx\n", hr); return 1; }

    IWICStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    wic->CreateStream(&st);
    if (FAILED(st->InitializeFromFilename(argv[1], GENERIC_WRITE))) return 1;
    wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    enc->Initialize(st, WICBitmapEncoderNoCache);
    enc->CreateNewFrame(&fr, nullptr);
    fr->Initialize(nullptr);
    fr->SetSize(W, H);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
    fr->SetPixelFormat(&fmt);
    fr->WriteSource(bmp, nullptr);
    fr->Commit();
    enc->Commit();
    wprintf(L"wrote %ls (%ux%u)\n", argv[1], W, H);
    return 0;
}
