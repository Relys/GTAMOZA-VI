// Drawing of MozaVI's HUD, shared by the HUD window (hud.cpp) and the PNG preview tool (hud_preview.cpp).
// Two styles (MozaVI.ini [hud] Style): dash, a car-style gauge cluster drawn in a square; ikt, ikt's Manual
// Transmission text HUD drawn over the whole game window.
#pragma once
#include <d2d1.h>
#include <dwrite.h>

#include "hud.h"

struct HudPainter {
    ID2D1Factory* d2d = nullptr;
    IDWriteFactory* dw = nullptr;
    bool init();     // factories
    void release();  // everything
    // Draws the HUD into a w x h target at (0, 0): the dash style fills a square of side min(w, h), the ikt style
    // the whole target. needleRpm is the smoothed needle position; now is a millisecond clock for flashing.
    void paint(ID2D1RenderTarget* rt, const HudData& d, const HudLayout& L, float w, float h, float needleRpm,
               unsigned long long now);
    // The settings menu, a panel at the top left of a w x h target.
    void paintMenu(ID2D1RenderTarget* rt, const MenuView& m, float w, float h);
    // ikt's wheel and pedal display ([hud] WheelPedalDisplay) for a game window of gw x gh pixels, into a target whose
    // top left is at (ox, oy) of the game window.
    void paintWheel(ID2D1RenderTarget* rt, const HudData& d, const HudLayout& L, float gw, float gh, float ox, float oy);

    // [hud] Icons: ikt's texture PNGs, read once from dir (ending in a backslash) with WIC and kept as pixels; each
    // render target gets its own bitmaps from them when first drawn. log (may be null) says what was found.
    enum Icon { IC_WHEEL, IC_ABS, IC_TCS, IC_ESP, IC_BRK, IC_DSPROT, IC_COUNT };
    void loadIcons(const wchar_t* dir, void (*log)(const char*));
    bool iconsLoaded() const { return iconsTried_; }
    // The bitmaps belong to the render target they were made on: call before a target is released.
    void dropBitmaps();

private:
    struct IconPx { unsigned w = 0, h = 0; unsigned char* px = nullptr; ID2D1Bitmap* bmp = nullptr; };
    IconPx icons_[IC_COUNT] = {};
    bool iconsTried_ = false;
    ID2D1RenderTarget* iconRt_ = nullptr;  // the target icons_[].bmp were made on
    ID2D1Bitmap* icon(ID2D1RenderTarget* rt, const HudLayout& L, int which);  // null: draw it the usual way
    // An icon in box: its own colours when lit, else a silhouette in dark (ikt: black) at its alpha.
    void drawIcon(ID2D1RenderTarget* rt, ID2D1Bitmap* bmp, ID2D1SolidColorBrush* br, D2D1_RECT_F box, bool lit,
                  D2D1_COLOR_F dark, float opacity = 1.0f);
    struct Fmt { int px; int kind; IDWriteTextFormat* f; };
    Fmt fmts_[32] = {};
    void beginFrame();  // empties the text format cache between frames when it is nearly full (never during one)
    int nfmts_ = 0;
    IDWriteTextFormat* format(float px, int kind);
    void text(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, const wchar_t* s, IDWriteTextFormat* f,
              D2D1_RECT_F box, D2D1_COLOR_F c, int shadow);
    ID2D1PathGeometry* arc(float cx, float cy, float r, float a0, float a1);
    void paintDash(ID2D1RenderTarget* rt, const HudData& d, const HudLayout& L, float s, float needleRpm,
                   unsigned long long now);
    void paintIkt(ID2D1RenderTarget* rt, const HudData& d, const HudLayout& L, float w, float h);
};

float hudDialMax(float maxRpm);  // the rev counter's dial runs 0 .. this
