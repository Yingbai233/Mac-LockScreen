#include "host/host_window.h"
#include "host/video_bg.h"
#include "host/scene_bg.h"
#include "common/i18n.h"
#include "common/util.h"
#include <cmath>
#include <vector>
#include <cstring>
#include <d2d1helper.h>
#include <dwrite.h>
#include <initguid.h>
#include <d2d1effects.h>
#include <cstdio>
#include <atomic>
#include <thread>
// Pure CPU glass kernels share the same persistent row scheduler as the settings renderer.
// Only arithmetic on the caller's private float buffers runs on collaborators; all WIC/D2D
// objects remain on this UI thread.  The optical formulas and their evaluation order stay intact.
#include "../configui/glass_scheduler.inc"

extern bool g_bootStatic;            // boot / first logon: show the native HD still, never start video or Scene
extern ULONGLONG g_loginReadyTick;   // set once the real desktop is ready; the progress bar may finish only then


// ---- clock field prefetch: the upcoming minute's glyph mask + static fields (EDT, local
// half-width, supersampled rim ...) are prepared on a worker thread so that the minute rollover
// only has to run the cheap per-frame composite - no 100 ms hitch, no dropped frame. ----
static thread_local bool tGlPrefetch = false;
static std::wstring gPrepMaskKey;
static std::vector<float> gPrepMask;
static int gPrepMaskX0 = 0, gPrepMaskY0 = 0, gPrepMaskRw = 0, gPrepMaskRh = 0;
static std::wstring gPrepFieldKey;
static std::vector<float> gPrepBm, gPrepGdist, gPrepWloc, gPrepRimField, gPrepRimSS, gPrepRimField1x;
static int gPrepRsw = 0, gPrepRsh = 0;
static std::atomic<bool> gPrepFieldValid{false};
static std::atomic<bool> gClockPrefetchBusy{false};

static inline float ClampF(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float Clamp01(float v) { return ClampF(v, 0.0f, 1.0f); }
// Highlight-only shoulder used by the light glass: `lift` multiplies the refracted wallpaper, and on
// a bright background that clips everything above ~0.83 to flat white, which swallows the lensing.
// Compressing only the top of the range keeps the refracted picture visible inside the glass.
static inline float SoftShoulder(float v) {
    if (v <= 0.72f) return v < 0.0f ? 0.0f : v;
    const float k = 0.28f;
    return 0.72f + k * (1.0f - expf(-(v - 0.72f) / k));
}
static inline bool InRect(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}
// ---- ink theme ---------------------------------------------------------------------------
// Text and icons are white ink on a dark wallpaper and near-black ink on a bright wallpaper.
// `dark` = true means "bright backdrop -> dark ink".
static inline D2D1_COLOR_F Ink(bool dark, float a) {
    a = Clamp01(a);
    return dark ? D2D1::ColorF(0.06f, 0.065f, 0.08f, a) : D2D1::ColorF(1.0f, 1.0f, 1.0f, a);
}

// ---- adaptive ink (auto invert): WCAG 2.x contrast against the wallpaper behind each element ------
// Verified recipe: linearise the sRGB channels, relative luminance L = 0.2126R + 0.7152G + 0.0722B,
// contrast ratio (Lhi + 0.05) / (Llo + 0.05); pure black / white break even at L ~ 0.179.
// We do not use the mean: dark ink fails where the backdrop is darkest, light ink fails where it is
// brightest, so the 15th / 85th luminance percentile of the area is compared (worst-case contrast).
static inline float SrgbToLinear(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
static inline float RelLuminance(float r, float g, float b) {
    return 0.2126f * SrgbToLinear(Clamp01(r)) + 0.7152f * SrgbToLinear(Clamp01(g)) + 0.0722f * SrgbToLinear(Clamp01(b));
}
static inline float ContrastRatio(float l1, float l2) {
    float hi = l1 > l2 ? l1 : l2, lo = l1 > l2 ? l2 : l1;
    return (hi + 0.05f) / (lo + 0.05f);
}
// sRGB -> linear lookup table (256 entries): the per-pixel powf() calls were the single most
// expensive part of the auto-invert analysis (~16 ms per paint over the sampled area).
static float sSrgbLut[256];
static bool sSrgbLutReady = false;
static void EnsureSrgbLut() {
    if (sSrgbLutReady) return;
    for (int i = 0; i < 256; ++i) sSrgbLut[i] = SrgbToLinear((float)i / 255.0f);
    sSrgbLutReady = true;
}
// Relative luminance of the two inks used by Ink(): warm near-black #0F1114 and white.
static const float kInkDarkLuma = 0.0057f;
static const float kInkLightLuma = 1.0f;
static const float kNoPref = -1e30f;

struct LumaRange { bool ok = false; float p15 = 0.30f, p85 = 0.60f; };

// 15th / 85th percentile of the WCAG relative luminance of a BGRA buffer (subsampled by `step`).
static LumaRange RangeFromBgra(const BYTE* p, size_t n, int step) {
    LumaRange r;
    if (!p || n == 0) return r;
    EnsureSrgbLut();
    int hist[64] = {0};
    int tot = 0;
    for (size_t i = 0; i < n; i += (size_t)step) {
        float L = 0.2126f * sSrgbLut[p[i * 4 + 2]] + 0.7152f * sSrgbLut[p[i * 4 + 1]] + 0.0722f * sSrgbLut[p[i * 4]];
        int b = (int)(L * 63.0f + 0.5f);
        if (b < 0) b = 0; else if (b > 63) b = 63;
        ++hist[b]; ++tot;
    }
    if (tot < 8) return r;
    auto pct = [&](float q) {
        int need = (int)(q * (float)tot); if (need < 1) need = 1;
        int acc = 0;
        for (int b = 0; b < 64; ++b) { acc += hist[b]; if (acc >= need) return (b + 0.5f) / 64.0f; }
        return 1.0f;
    };
    r.p15 = pct(0.15f); r.p85 = pct(0.85f); r.ok = true;
    return r;
}

// WCAG relative luminance range of a WIC source region (the source is already w x h).
static LumaRange WicAreaRange(IWICBitmapSource* src, int x, int y, int rw, int rh) {
    LumaRange r;
    if (!src || rw < 1 || rh < 1) return r;
    std::vector<BYTE> buf((size_t)rw * rh * 4);
    WICRect rc = {x, y, rw, rh};
    if (FAILED(src->CopyPixels(&rc, (UINT)rw * 4, (UINT)buf.size(), buf.data()))) return r;
    return RangeFromBgra(buf.data(), (size_t)rw * rh, 2);
}

// Same for a dynamic wallpaper frame region (window pixels); ok=false when nothing is decoded yet.
static LumaRange DynamicAreaRange(LockWindow* lw, int rx, int ry, int rw, int rh) {
    LumaRange r;
    if (rw < 2 || rh < 2) return r;
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rx + rw > lw->w) rw = lw->w - rx;
    if (ry + rh > lw->h) rh = lw->h - ry;
    if (rw < 1 || rh < 1) return r;
    std::vector<BYTE> reg;
    bool got = false;
    if (lw->video) got = lw->video->CopyFrameRegion(rx, ry, rw, rh, lw->w, lw->h, reg);
    else if (lw->scene) got = lw->scene->CopyFrameRegion(rx, ry, rw, rh, lw->w, lw->h, reg);
    if (!got || reg.size() < (size_t)rw * rh * 4) return r;
    return RangeFromBgra(reg.data(), (size_t)rw * rh, 2);
}

// Top-right corner behind the power / tuner icons.
static void IconRegion(LockWindow* lw, int& rx, int& ry, int& rw, int& rh) {
    rw = (int)(320.0f * lw->s);
    rh = (int)(72.0f * lw->s);
    if (rw < 4) rw = 4;
    if (rh < 4) rh = 4;
    rx = lw->w - rw;
    ry = 0;
    if (rx < 0) { rw += rx; rx = 0; }
    if (rw > lw->w) rw = lw->w;
    if (rh > lw->h) rh = lw->h;
}

// Preference of dark ink over light ink for a luminance range: positive = dark ink wins.
static float PrefFromRange(const LumaRange& r, float gain) {
    if (!r.ok) return kNoPref;
    float p15 = Clamp01(r.p15 * gain), p85 = Clamp01(r.p85 * gain);
    float darkWorst = ContrastRatio(kInkDarkLuma, p15);    // worst where the backdrop is darkest
    float lightWorst = ContrastRatio(kInkLightLuma, p85);  // worst where it is brightest
    return darkWorst - lightWorst;
}

// Relative luminance gain of the dim slider + the bottom darkening gradient drawn by DrawBackground.
static float DimGain() {
    float k = 1.0f - ClampF((float)g_cfg.dim, 0.0f, 85.0f) / 100.0f;
    return powf(k, 2.2f);
}

// Polarity preference behind the login block (avatar + field + hint).
static float EffectiveLoginPref(LockWindow* lw) {
    float gain = DimGain() * 0.72f;
    if (lw->video || lw->scene) {
        LumaRange r = DynamicAreaRange(lw, (int)(lw->w * 0.30f), (int)(lw->h * 0.70f), (int)(lw->w * 0.40f), (int)(lw->h * 0.30f));
        return PrefFromRange(r, gain);
    }
    LumaRange r; r.ok = true; r.p15 = lw->loginP15; r.p85 = lw->loginP85;
    return PrefFromRange(r, gain);
}

// Polarity preference behind the top-right icons (no bottom gradient there).
static float EffectiveIconPref(LockWindow* lw) {
    float gain = DimGain();
    if (lw->video || lw->scene) {
        int rx, ry, rw, rh;
        IconRegion(lw, rx, ry, rw, rh);
        return PrefFromRange(DynamicAreaRange(lw, rx, ry, rw, rh), gain);
    }
    LumaRange r; r.ok = true; r.p15 = lw->iconP15; r.p85 = lw->iconP85;
    return PrefFromRange(r, gain);
}

// Decide the glass polarity for the Liquid Glass clock / date: build both candidate glyph colours
// from the mean backdrop colour under the glyph mask and keep the one with the higher WCAG contrast
// against that backdrop (the same formulas as the composite in BakeGlassSurface / BuildDateGlass).
static bool AutoGlassDark(float cr, float cg, float cb, int lift, int bias, int tint0, int tintDark, int dark) {
    float lum = 0.30f * cr + 0.59f * cg + 0.11f * cb;
    float liftK = (float)lift / 100.0f, liftB = (float)bias / 100.0f;
    float tint = (float)tint0 / 100.0f + (float)tintDark / 100.0f * Clamp01((0.30f - lum) * 2.2f);
    float bgL = RelLuminance(cr, cg, cb);
    float lr = cr * liftK + liftB, lg = cg * liftK + liftB, lb = cb * liftK + liftB;
    lr = lr * (1.0f - tint) + 1.000f * tint; lg = lg * (1.0f - tint) + 0.995f * tint; lb = lb * (1.0f - tint) + 0.985f * tint;
    float lightC = ContrastRatio(RelLuminance(lr, lg, lb), bgL);
    float k = liftK > 0.05f ? powf(1.0f / liftK, 1.5f) : 0.0f;
    float dk = Clamp01((float)dark / 100.0f);
    k = 1.0f - dk * (1.0f - k);
    float liftBd = liftB * dk;
    float ink = Clamp01(tint) * dk;
    float dr = (cr * k - liftBd) * (1.0f - ink) + 0.050f * ink;
    float dg = (cg * k - liftBd) * (1.0f - ink) + 0.055f * ink;
    float db = (cb * k - liftBd) * (1.0f - ink) + 0.070f * ink;
    float darkC = ContrastRatio(RelLuminance(dr, dg, db), bgL);
    return darkC >= lightC;
}

// Ink polarity: explicit colour-mode settings, or automatic WCAG-contrast based inversion.
static void UpdateInkTheme(LockWindow* lw) {
    if (!g_cfg.auto_invert) {
        lw->darkInk = (g_cfg.theme_text == 1);
        lw->iconDark = (g_cfg.theme_icon == 1);
        return;
    }
    // Sampling the wallpaper behind the UI (bilinear resample + histogram) still costs a few ms per
    // call, so refresh the analysis at ~8 Hz for dynamic wallpapers instead of on every frame. The
    // preference is smoothed anyway; a fresh state (after a background reload) is sampled at once.
    {
        static ULONGLONG sLastInkSample = 0;
        const ULONGLONG tNow = GetTickCount64();
        const bool fresh = lw->uiLuma < -1e29f && lw->iconLuma < -1e29f;
        if (!fresh && tNow - sLastInkSample < 120) return;
        sLastInkSample = tNow;
    }
    // The preference is smoothed and compared against a hysteresis band so video frames do not flicker.
    float p = EffectiveLoginPref(lw);
    if (p > -1e29f) {
        if (lw->uiLuma < -1e29f) lw->uiLuma = p;
        else lw->uiLuma += (p - lw->uiLuma) * 0.25f;
        if (!lw->darkInk && lw->uiLuma > 0.45f) lw->darkInk = true;
        else if (lw->darkInk && lw->uiLuma < -0.10f) lw->darkInk = false;
    }
    float q = EffectiveIconPref(lw);
    if (q > -1e29f) {
        if (lw->iconLuma < -1e29f) lw->iconLuma = q;
        else lw->iconLuma += (q - lw->iconLuma) * 0.25f;
        if (!lw->iconDark && lw->iconLuma > 0.45f) lw->iconDark = true;
        else if (lw->iconDark && lw->iconLuma < -0.10f) lw->iconDark = false;
    }
}

// ---- slight frosted blur for the "Enter your password to unlock" hint -----------------------
// The hint follows the same ink polarity as the field contents (white ink on dark glass, dark ink
// on light glass) and is rendered with a *small* gaussian blur so it reads like softly frosted
// glass while still clearly being white ink rather than a blurry smear. The blurred bitmap is
// cached while the text / scale / ink polarity / text font stay unchanged.
static bool BuildHintBlur(LockWindow* lw, ID2D1DeviceContext* dc, const std::wstring& text, float cx, float cy, bool inkDark) {
    if (!dc || !lw || text.empty() || !lw->fmtHint) return false;
    wchar_t kb[96];
    swprintf_s(kb, L"|%.3f|%d|%.2f|", lw->s, inkDark ? 1 : 0, lw->h);
    std::wstring key = text + kb + g_fontText;
    if (lw->hintBlurBmp && key == lw->hintBlurKey) return true;
    lw->hintBlurBmp.Reset();
    lw->hintBlurFx.Reset();
    lw->hintBlurKey.clear();

    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_gfx.dwrite->CreateTextLayout(text.c_str(), (UINT32)text.size(), lw->fmtHint.Get(), 4096.0f, 4096.0f, &lay)) || !lay)
        return false;
    DWRITE_TEXT_METRICS m{};
    lay->GetMetrics(&m);
    if (m.width <= 0.0f || m.height <= 0.0f) return false;

    const float sd = 1.15f * lw->s;              // "only a little": soft edge, glyphs stay readable
    const float pad = ceilf(sd * 2.5f) + 2.0f;
    const int bw = (int)ceilf(m.width + pad * 2.0f);
    const int bh = (int)ceilf(m.height + pad * 2.0f);
    if (bw < 8 || bh < 8 || bw > 2048 || bh > 256) return false;

    Microsoft::WRL::ComPtr<IWICBitmap> wic;
    if (FAILED(g_wic.f->CreateBitmap((UINT)bw, (UINT)bh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wic)) || !wic)
        return false;
    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(g_gfx.factory->CreateWicBitmapRenderTarget(wic.Get(), rtp, &rt)) || !rt) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> tb;
    D2D1_COLOR_F ink = Ink(inkDark, 0.68f);
    if (FAILED(rt->CreateSolidColorBrush(ink, &tb)) || !tb) return false;
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    rt->DrawTextLayout(D2D1::Point2F(pad - m.left, pad - m.top), lay.Get(), tb.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    if (FAILED(rt->EndDraw())) return false;

    Microsoft::WRL::ComPtr<ID2D1Bitmap> srcBmp;
    if (FAILED(dc->CreateBitmapFromWicBitmap(wic.Get(), nullptr, &srcBmp)) || !srcBmp) return false;
    Microsoft::WRL::ComPtr<ID2D1Effect> fx;
    if (FAILED(dc->CreateEffect(CLSID_D2D1GaussianBlur, &fx)) || !fx) return false;
    fx->SetInput(0, srcBmp.Get());
    fx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sd);
    fx->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, (UINT32)D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
    fx->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, (UINT32)D2D1_BORDER_MODE_HARD);
    Microsoft::WRL::ComPtr<ID2D1Image> outImg;
    fx->GetOutput(&outImg);
    Microsoft::WRL::ComPtr<ID2D1Bitmap> outBmp;
    if (!outImg || FAILED(outImg.As(&outBmp)) || !outBmp) return false;

    lw->hintBlurFx = fx;
    lw->hintBlurBmp = outBmp;
    lw->hintBlurKey = key;
    lw->hintBlurLeft = cx - m.width * 0.5f - pad;
    lw->hintBlurTop = cy - m.height * 0.5f - pad;
    lw->hintBlurW = (float)bw;
    lw->hintBlurH = (float)bh;
    return true;
}

// Draws text centered at (cx, cy). outW / outH receive the measured text size. brush may be null to only measure.
static void DrawTextAt(ID2D1DeviceContext* dc, IDWriteTextFormat* fmt, const std::wstring& text, float cx, float cy,
                       ID2D1Brush* brush, float* outW = nullptr, float* outH = nullptr) {
    if (outW) *outW = 0;
    if (outH) *outH = 0;
    if (text.empty() || !fmt) return;
    float layoutW = dc->GetSize().width;
    if (layoutW < 64.0f) layoutW = 4096.0f;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = g_gfx.dwrite->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, layoutW, 4000.0f, &layout);
    if (FAILED(hr)) return;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    if (outW) *outW = m.width;
    if (outH) *outH = m.height;
    if (brush) {
        float x = cx - m.width / 2.0f - m.left;
        float y = cy - m.height / 2.0f - m.top;
        dc->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }
}

// Like DrawTextAt but with the text's left edge pinned at leftX (still vertically centred on cy).
static void DrawTextLeftAt(ID2D1DeviceContext* dc, IDWriteTextFormat* fmt, const std::wstring& text, float leftX,
                           float cy, ID2D1Brush* brush) {
    if (text.empty() || !fmt) return;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = g_gfx.dwrite->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, 4096.0f, 4000.0f, &layout);
    if (FAILED(hr)) return;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    if (!brush) return;
    float x = leftX - m.left;
    float y = cy - m.height / 2.0f - m.top;
    dc->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

static D2D1_RECT_F PaddedRect(float cx, float cy, float w, float h, float padX, float padY) {
    return D2D1::RectF(cx - w / 2 - padX, cy - h / 2 - padY, cx + w / 2 + padX, cy + h / 2 + padY);
}

void LockWindow::RebuildFonts() {
    auto mk = [&](Microsoft::WRL::ComPtr<IDWriteTextFormat>& f, const std::wstring& fam, float size,
                  DWRITE_FONT_WEIGHT wt) {
        f.Reset();
        g_gfx.dwrite->CreateTextFormat(fam.c_str(), nullptr, wt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                       size, L"zh-CN", &f);
        if (f) {
            f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    };
    float cs = s * (float)g_cfg.clock_scale;
    if (cs < 0.2f) cs = 0.2f;
    mk(fmtDate, g_fontText, 27.0f * cs, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    mk(fmtClock, g_fontDisplay, 140.0f * cs, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    mk(fmtUser, g_fontText, 16.0f * s, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    mk(fmtPlaceholder, g_fontText, 12.5f * s, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fmtHint, g_fontText, 12.0f * s, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fmtPower, g_fontText, 15.0f * s, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fmtInitial, g_fontDisplay, 38.0f * s, DWRITE_FONT_WEIGHT_SEMI_BOLD);
}

bool LockWindow::Init(HWND hw, int index, int width, int height, bool isPrimary) {
    hwnd = hw;
    monIndex = index;
    w = width;
    h = height;
    primary = isPrimary;
    s = fminf(w / 1920.0f, h / 1080.0f);
    if (h > w) s = fminf(w / 1080.0f, h / 1920.0f);
    if (s < 0.4f) s = 0.4f;

    if (!gv.Init(&g_gfx, hw, w, h)) return false;
    auto* dc = gv.dc.Get();
    dc->CreateSolidColorBrush(ColWhite(1.0f), &white);
    dc->CreateSolidColorBrush(ColBlack(1.0f), &black);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.55f, 0.55f, 1.0f), &accent);

    RebuildFonts();

    // chevron (submit arrow) in unit coordinates
    if (SUCCEEDED(g_gfx.factory->CreatePathGeometry(&chevron))) {
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(chevron->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(-0.30f, -0.50f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(0.26f, 0.0f));
            sink->AddLine(D2D1::Point2F(-0.30f, 0.50f));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
        }
    }
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                                D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    g_gfx.factory->CreateStrokeStyle(sp, nullptr, 0, &roundStroke);

    LoadResources();
    return true;
}

void LockWindow::LoadAvatar() {
    avatarBitmap.Reset();
    if (primary && g_cfg.show_avatar && !g_avatarPath.empty()) {
        int d = (int)(60.0f * s + 0.5f);
        if (d < 16) d = 16;
        auto src = g_wic.LoadCover(g_avatarPath, d, d);
        if (src) {
            avatarBitmap = CreateD2DBitmapFromWic(gv.dc.Get(), src.Get());
            LogLine(L"avatar loaded: %s (%d px) -> %s", g_avatarPath.c_str(), d, avatarBitmap ? L"ok" : L"failed");
        } else {
            LogLine(L"avatar load failed: %s", g_avatarPath.c_str());
        }
    }
}

void LockWindow::LoadResources() {
    LoadAvatar();
    ReloadBackground();
}

// ---- dynamic-wallpaper high-resolution still fallback --------------------------------
// Wallpaper Engine's preview.jpg is only a small catalogue thumbnail. While a video / Scene
// wallpaper is still starting (WebView2 cold start, GPU reset, watchdog restart ...) showing that
// thumbnail stretched to the screen looks very blurry. Instead the first real live frame is
// composed exactly like the lock background (cover / 1:1, at the monitor's native pixel size) and
// saved as a lossless PNG. Later starts load that still immediately and switch to the live frame
// as soon as it arrives; the thumbnail is never used for a dynamic wallpaper.
static unsigned long long Fnv1a64(const std::wstring& s) {
    unsigned long long h = 1469598103934665603ull;
    for (wchar_t ch : s) {
        h ^= (unsigned long long)(unsigned short)ch;
        h *= 1099511628211ull;
    }
    return h;
}

static void HashFileStamp(std::wstring& key, const std::wstring& file) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fad)) return;
    wchar_t b[96];
    swprintf_s(b, L"|%08lX%08lX|%08lX%08lX", fad.ftLastWriteTime.dwHighDateTime,
               fad.ftLastWriteTime.dwLowDateTime, fad.nFileSizeHigh, fad.nFileSizeLow);
    key += b;
}

static std::wstring DynamicSnapshotPathFor(const std::wstring& identity, int screenW, int screenH) {
    // One still per wallpaper source + content revision + monitor pixel size + fill mode.
    std::wstring key = ToLower(identity);
    key += L"|" + std::to_wstring(screenW) + L"x" + std::to_wstring(screenH);
    key += L"|fill=" + std::to_wstring(g_cfg.wp_fill);
    if (DirExists(identity)) {
        HashFileStamp(key, PathJoin(identity, L"scene.pkg"));
        HashFileStamp(key, PathJoin(identity, L"project.json"));
    } else {
        HashFileStamp(key, identity);
    }
    wchar_t hx[32];
    swprintf_s(hx, L"%016llX", Fnv1a64(key));
    wchar_t pd[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    std::wstring dir = std::wstring(n && n < MAX_PATH ? pd : L"C:\\ProgramData") +
                       L"\\MacLockScreen\\cache\\dynamic";
    CreateDirRecursive(dir);
    return PathJoin(dir, std::wstring(L"snap_") + hx + L".png");
}

static bool SaveBgraPng(const std::wstring& path, const std::vector<BYTE>& bgra, int w, int h) {
    if (!g_wic.f || w <= 0 || h <= 0 || bgra.size() < (size_t)w * h * 4) return false;
    Microsoft::WRL::ComPtr<IWICBitmap> bmp;
    HRESULT hr = g_wic.f->CreateBitmapFromMemory((UINT)w, (UINT)h, GUID_WICPixelFormat32bppPBGRA, (UINT)w * 4,
                                                 (UINT)bgra.size(), const_cast<BYTE*>(bgra.data()), &bmp);
    if (FAILED(hr)) return false;
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    hr = g_wic.f->CreateFormatConverter(&conv);
    if (FAILED(hr)) return false;
    hr = conv->Initialize(bmp.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                          WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return false;
    wchar_t tmpSuffix[64];
    swprintf_s(tmpSuffix, L".%lu.%lu.tmp", (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
    std::wstring tmp = path + tmpSuffix;
    hr = E_FAIL;
    {
        Microsoft::WRL::ComPtr<IWICStream> stream;
        if (SUCCEEDED(g_wic.f->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromFilename(tmp.c_str(), GENERIC_WRITE))) {
            Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
            Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> fr;
            if (SUCCEEDED(g_wic.f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
                SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
                SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
                SUCCEEDED(fr->SetSize((UINT)w, (UINT)h))) {
                WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                if (SUCCEEDED(fr->SetPixelFormat(&fmt)) && SUCCEEDED(fr->WriteSource(conv.Get(), nullptr)) &&
                    SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit()))
                    hr = S_OK;
            }
        }
    }
    if (FAILED(hr)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool LockWindow::CaptureDynamicSnapshotIfReady() {
    if (!bgSnapshotPending || bgSnapshotPath.empty() || (!video && !scene)) return false;
    unsigned long long seq = video ? video->FrameSeq() : scene->FrameSeq();
    if (!seq) return false;
    std::vector<BYTE> bgra;
    bool ok = false;
    if (g_cfg.wp_fill == 1) {
        // 1:1 mode: the real frame is centred on an opaque black canvas, exactly as DrawBackground shows it.
        std::vector<BYTE> raw;
        int fw = 0, fh = 0;
        bool got = video ? video->CopyFrame(raw, fw, fh) : scene->CopyFrame(raw, fw, fh);
        if (got && fw > 0 && fh > 0 && raw.size() >= (size_t)fw * fh * 4) {
            bgra.assign((size_t)w * h * 4, 0);
            for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
            int ox = (w - fw) / 2, oy = (h - fh) / 2;
            int x0 = ox < 0 ? 0 : ox, y0 = oy < 0 ? 0 : oy;
            int x1 = ox + fw > w ? w : ox + fw, y1 = oy + fh > h ? h : oy + fh;
            for (int y = y0; y < y1; ++y) {
                const BYTE* s = raw.data() + ((size_t)(y - oy) * fw + (x0 - ox)) * 4;
                BYTE* d = bgra.data() + ((size_t)y * w + x0) * 4;
                memcpy(d, s, (size_t)(x1 - x0) * 4);
                for (int x = x0; x < x1; ++x) d[(size_t)(x - x0) * 4 + 3] = 255;
            }
            ok = true;
        }
    } else if (video) {
        ok = video->CopyFrameRegion(0, 0, w, h, w, h, bgra);   // removes MF letterbox bars and cover-crops
    } else {
        ok = scene->CopyFrameRegion(0, 0, w, h, w, h, bgra);   // screen-size composition of the WebGL frame
    }
    if (!ok) return false;
    bgSnapshotPending = false;   // one attempt per background load; never spin on an unwritable cache
    bool saved = SaveBgraPng(bgSnapshotPath, bgra, w, h);
    LogLine(L"bg[%d]: dynamic snapshot %dx%d seq=%llu -> %s (%s)", monIndex, w, h, seq,
            saved ? L"saved" : L"save failed", bgSnapshotPath.c_str());
    return saved;
}

void LockWindow::ReloadBackground() {
    bgStillSource.Reset();
    bgBlur.Reset();
    fieldBlur.Reset();
    bgBitmap.Reset();
    clockGlass.Reset();
    clockRim.Reset();
    clockGlassKey.clear();
    dateGlass.Reset();
    dateGlassKey.clear();
    fieldGlass.Reset();
    fieldRim.Reset();
    fieldGlassKey.clear();
    fieldGlassDark = false;
    fieldArrowGlass.Reset();
    fieldArrowRim.Reset();
    fieldArrowGlassKey.clear();
    fieldArrowGlassDark = false;
    lastFieldArrowBake = 0;
    bgPath.clear();
    bgSnapshotPath.clear();
    bgSnapshotPending = false;
    if (video) {
        video->Stop();
        delete video;
        video = nullptr;
    }
    if (scene) {
        scene->Stop();
        delete scene;
        scene = nullptr;
    }
    uiLuma = kNoPref;
    dynLuma = kNoPref;
    iconLuma = kNoPref;
    dynIconLuma = kNoPref;
    if (g_cfg.bg_mode == L"color") {
        float cr = 0.12f, cg = 0.15f, cb = 0.19f;
        ParseHexColor(g_cfg.color, cr, cg, cb);
        float Lc = RelLuminance(cr, cg, cb);
        loginP15 = loginP85 = iconP15 = iconP85 = Lc;
        UpdateInkTheme(this);
        return;
    }
    // Dynamic wallpapers (video / WE Scene): the render resolution setting lowers the size the
    // frames are actually rendered at (wp_res = target render height, 0 = screen native).
    int rw = w, rh = h;
    if (g_cfg.wp_res > 0 && g_cfg.wp_res < h) {
        rh = g_cfg.wp_res;
        rw = (int)((long long)w * rh / h);
        if (rw < 16) rw = 16;
    }
    rw &= ~1;
    rh &= ~1;
    if (rw < 16) rw = 16;
    if (rh < 16) rh = 16;
    // Dynamic wallpapers never fall back to WE's tiny preview.jpg: they use the cached native-
    // resolution still captured from the live wallpaper itself (see CaptureDynamicSnapshotIfReady).
    std::wstring dynamicIdentity;
    {
        std::wstring vpath = ResolveBackgroundVideo(monIndex);
        if (!vpath.empty()) {
            dynamicIdentity = vpath;
            if (g_bootStatic) {
                LogLine(L"bg[%d]: boot static mode -> skip video decoder for %s", monIndex, vpath.c_str());
            } else {
                video = new VideoBg();
                if (video->Start(vpath, rw, rh, g_cfg.wp_fps)) {
                    bgPath = vpath;
                    LogLine(L"bg[%d]: video wallpaper %s (render %dx%d, window %dx%d, fps=%d, fill=%d)", monIndex,
                            vpath.c_str(), rw, rh, w, h, g_cfg.wp_fps, g_cfg.wp_fill);
                } else {
                    delete video;
                    video = nullptr;
                    LogLine(L"bg[%d]: video wallpaper failed to start: %s", monIndex, vpath.c_str());
                }
            }
        }
    }
    // Wallpaper Engine "Scene" wallpapers: rendered live by WebWallGL (the same WebGL2 engine the
    // DSH plugin dsh-plugin-wallpaper-engine uses) inside a WebView2 page. The page posts JPEG
    // frames which are decoded into window-sized BGRA frames, just like the video frames.
    {
        std::wstring sdir = dynamicIdentity.empty() ? ResolveBackgroundSceneDir(monIndex) : L"";
        if (!sdir.empty()) {
            dynamicIdentity = sdir;
            if (g_bootStatic) {
                LogLine(L"bg[%d]: boot static mode -> skip WebGL Scene engine for %s", monIndex, sdir.c_str());
            } else {
                scene = new SceneBg();
                if (scene->Start(sdir, rw, rh, g_cfg.wp_fps)) {
                    bgPath = sdir;
                    LogLine(L"bg[%d]: scene wallpaper %s (render %dx%d, window %dx%d, fps=%d, fill=%d)", monIndex, sdir.c_str(), rw,
                            rh, w, h, g_cfg.wp_fps, g_cfg.wp_fill);
                } else {
                    delete scene;
                    scene = nullptr;
                    LogLine(L"bg[%d]: scene wallpaper failed to start: %s", monIndex, sdir.c_str());
                }
            }
        }
    }
    std::wstring path;
    if (!dynamicIdentity.empty()) {
        bgPath = dynamicIdentity;   // identity for the 1 Hz wallpaper-change poll, never the cache file
        bgSnapshotPath = DynamicSnapshotPathFor(dynamicIdentity, w, h);
        bgSnapshotPending = (video != nullptr || scene != nullptr);
        if (FileExists(bgSnapshotPath)) path = bgSnapshotPath;
        if (path.empty() && g_bootStatic) {
            // A new or cleared cache must not leave the first logon blank. Decode one still image only;
            // the video decoder / Scene engine stay off for the whole boot phase.
            path = ResolveBackgroundImage(monIndex, w, h);
            LogLine(L"bg[%d]: boot static mode has no native snapshot -> still fallback %s", monIndex, path.c_str());
        } else if (path.empty()) {
            LogLine(L"bg[%d]: dynamic wallpaper loading at %dx%d; no thumbnail fallback, waiting for first frame",
                    monIndex, w, h);
            return;
        } else if (g_bootStatic) {
            LogLine(L"bg[%d]: boot static mode -> native HD still only: %s", monIndex, path.c_str());
        }
        if (!g_bootStatic)
            LogLine(L"bg[%d]: dynamic fallback uses %dx%d snapshot: %s", monIndex, w, h, path.c_str());
    } else {
        path = ResolveBackgroundImage(monIndex, w, h);
    }
    if (path.empty()) {
        LogLine(L"bg[%d]: no background image resolved (mode=%s)", monIndex, g_cfg.bg_mode.c_str());
        return;
    }
    if (dynamicIdentity.empty()) bgPath = path;
    ULONGLONG t0 = GetTickCount64();
    // Wallpapers fill the lock window like a normal desktop wallpaper (aspect-fill, centred crop).
    // (An earlier "contain + blurred side bars" fit for square Wallpaper Engine previews made the
    // picture look oddly placed, so every source is cover-fitted again.)
    bgFit = false;
    auto src = bgFit ? g_wic.LoadFit(path, w, h) : g_wic.LoadCover(path, w, h);
    if (!src) {
        LogLine(L"bg[%d]: WIC decode failed: %s", monIndex, path.c_str());
        return;
    }
    bgBitmap = CreateD2DBitmapFromWic(gv.dc.Get(), src.Get());
    if (!bgBitmap) return;
    bgStillSource = src;
    // ink theme: luminance of the still wallpaper behind the login block and behind the corner icons
    {
        int rx = (int)(w * 0.30f), ry = (int)(h * 0.70f);
        int rw2 = (int)(w * 0.40f), rh2 = (int)(h * 0.30f);
        LumaRange lr = WicAreaRange(src.Get(), rx, ry, rw2, rh2);
        if (lr.ok) { loginP15 = lr.p15; loginP85 = lr.p85; }
        {
            int ix, iy, iw, ih;
            IconRegion(this, ix, iy, iw, ih);
            LumaRange ir = WicAreaRange(src.Get(), ix, iy, iw, ih);
            if (ir.ok) { iconP15 = ir.p15; iconP85 = ir.p85; }
        }
        UpdateInkTheme(this);
    }
    float blur = (float)g_cfg.blur * s;
    if (blur > 0.05f) {
        Microsoft::WRL::ComPtr<ID2D1Effect> fx;
        HRESULT hr = gv.dc->CreateEffect(CLSID_D2D1GaussianBlur, &fx);
        if (SUCCEEDED(hr)) {
            fx->SetInput(0, bgBitmap.Get());
            fx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, blur);
            fx->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, (UINT32)D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
            fx->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, (UINT32)D2D1_BORDER_MODE_HARD);
            bgBlur = fx;
        }
    }
    // Frosted-glass password field: a strongly blurred copy of the same image, clipped to the field
    // shape when drawn. Created regardless of the global wallpaper blur setting.
    {
        Microsoft::WRL::ComPtr<ID2D1Effect> ffx;
        if (SUCCEEDED(gv.dc->CreateEffect(CLSID_D2D1GaussianBlur, &ffx))) {
            ffx->SetInput(0, bgBitmap.Get());
            ffx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 26.0f * s);
            ffx->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, (UINT32)D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
            ffx->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, (UINT32)D2D1_BORDER_MODE_HARD);
            fieldBlur = ffx;
        }
    }
    LogLine(L"bg[%d]: %s (%dx%d) blur=%.1f decode=%llums", monIndex, path.c_str(), w, h, blur,
            (unsigned long long)(GetTickCount64() - t0));
}

bool LockWindow::IsAnimating(ULONGLONG now) const {
    if (!primary) return false;
    // Dynamic wallpaper: repaint only when a NEW frame has arrived (the timer runs at ~60 Hz,
    // painting on every tick made the glass re-bake twice per frame on 30 fps content).
    {
        unsigned long long seq = video ? video->FrameSeq() : (scene ? scene->FrameSeq() : 0);
        if (seq != lastDynSeq) {
            lastDynSeq = seq;
            return true;
        }
        // The live source is still starting and the screen is showing the cached still.
        // Keep painting that fallback so the clock / date / password glass stay live.
        if ((video || scene) && seq == 0) return true;
    }
    if (g_state.shownTick && now - g_state.shownTick < LockState::kIntroMs) return true;
    if (g_state.submitting || g_state.accepted) return true;
    if (g_state.error && now - g_state.errorTick < 720) return true;
    return false;
}

std::wstring LockWindow::Signature(ULONGLONG now) const {
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::wstring sig;
    if (g_cfg.show_date) sig += FormatDateAuto(g_cfg.date_format, st, g_lang);
    sig += L'|';
    if (g_cfg.show_time) {
        sig += FormatTimePattern(st.wHour, st.wMinute, g_cfg.show_seconds ? (int)st.wSecond : -1, g_cfg.time_24h, g_lang);
    }
    if (primary) {
        const LockState& S = g_state;
        int caret = 0;
        if (!S.submitting && !S.accepted && !S.lockedOut) caret = (int)((now / 530) & 1);
        unsigned errPhase = (S.error && now - S.errorTick < 720) ? (unsigned)(now - S.errorTick) : 0;
        unsigned accPhase = (S.accepted && now - S.acceptedTick < 300) ? (unsigned)(now - S.acceptedTick) : 0;
        unsigned inPhase = (S.shownTick && now - S.shownTick < LockState::kIntroMs) ? (unsigned)(now - S.shownTick) : 0;
        wchar_t b2[256];
        swprintf_s(b2, L"|p%zu|e%d|s%d|a%d|pow%d|%d|%u|%u|%u", S.password.size(), S.error ? 1 : 0, S.submitting ? 1 : 0,
                   S.accepted ? 1 : 0, S.powerMode, caret, errPhase, accPhase, inPhase);
        sig += b2;
    }
    return sig;
}

bool LockWindow::HitTestClickable(float x, float y) const {
    if (!primary) return false;
    if (hasSubmitHit && InRect(hitSubmit, x, y)) return true;
    if (hasTunerHit && InRect(hitTuner, x, y)) return true;
    if (g_state.menuOpen) return true;
    if (hasPowerIcon && InRect(hitPower, x, y)) return true;
    if (hasPowerNormal && (InRect(hitShutdown, x, y) || InRect(hitRestart, x, y))) return true;
    if (hasPowerArmed && (InRect(hitConfirm, x, y) || InRect(hitCancel, x, y))) return true;
    return false;
}

// ------------------------------------------------------------------------------------------------ painting

static void DrawBackground(LockWindow* lw, ID2D1DeviceContext* dc) {
    int w = lw->w, h = lw->h;
    D2D1_RECT_F full = D2D1::RectF(0, 0, (float)w, (float)h);
    bool solid = false;
    ID2D1Bitmap1* vframe = lw->video ? lw->video->GetBitmap(dc)
                                     : (lw->scene ? lw->scene->GetBitmap(dc) : nullptr);
    if (vframe) {
        // wp_fill == 0: cover all four screen edges (cover-fill). Media Foundation keeps the source
        // aspect inside the decoded frame (letterbox/pillarbox bars, e.g. a 21:9 video inside a
        // 16:9 frame): crop to the real picture rectangle, then scale the picture so it covers the
        // whole window (the excess on the long axis is cropped symmetrically, like Wallpaper
        // Engine's "cover" scaling) instead of stretching the black bars across the screen.
        // wp_fill == 1: keep the frame's own pixel size, centred on screen (black around it).
        D2D1_RECT_F dst = full;
        D2D1_RECT_F src = D2D1::RectF(0.0f, 0.0f, vframe->GetSize().width, vframe->GetSize().height);
        if (g_cfg.wp_fill == 1) {
            D2D1_SIZE_F sz = vframe->GetSize();
            float x = ((float)w - sz.width) * 0.5f, y = ((float)h - sz.height) * 0.5f;
            dst = D2D1::RectF(x, y, x + sz.width, y + sz.height);
        } else if (lw->video) {
            D2D1_SIZE_F fsz = vframe->GetSize();
            float a0 = 0.0f, b0 = 0.0f, a1 = 1.0f, b1 = 1.0f;
            lw->video->ContentRect(a0, b0, a1, b1);
            float sw = (a1 - a0) * fsz.width, sh = (b1 - b0) * fsz.height;
            float sx = a0 * fsz.width, sy = b0 * fsz.height;
            if (sw > 1.0f && sh > 1.0f) {
                // the source rectangle below is drawn stretched onto `dst` = the full window, so
                // this covers all edges whatever the frame's own pixel size (wp_res) is.
                float winAr = (float)w / (float)h, contentAr = sw / sh;
                if (contentAr > winAr + 0.001f) {
                    float visW = sh * winAr;
                    sx += (sw - visW) * 0.5f;
                    sw = visW;
                } else if (contentAr < winAr - 0.001f) {
                    float visH = sw / winAr;
                    sy += (sh - visH) * 0.5f;
                    sh = visH;
                }
            }
            src = D2D1::RectF(sx, sy, sx + sw, sy + sh);
        }
        dc->DrawBitmap(vframe, dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
    } else if (lw->bgBlur) {
        // A Gaussian blur with hard borders returns a cropped image (the kernel radius is cut
        // off every side), so drawing it 1:1 at the origin made the wallpaper appear smaller
        // and shift to the top-left. Measure the effect output and scale it to cover the window.
        D2D1_RECT_F b = {};
        Microsoft::WRL::ComPtr<ID2D1Image> img;
        lw->bgBlur->GetOutput(img.ReleaseAndGetAddressOf());
        if (img && SUCCEEDED(dc->GetImageLocalBounds(img.Get(), &b)) && b.right > b.left && b.bottom > b.top) {
            float kx = (float)w / (b.right - b.left);
            float ky = (float)h / (b.bottom - b.top);
            dc->SetTransform(D2D1::Matrix3x2F::Scale(kx, ky) * D2D1::Matrix3x2F::Translation(-b.left * kx, -b.top * ky));
            dc->DrawImage(lw->bgBlur.Get(), D2D1::Point2F(0, 0));
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
        } else {
            dc->DrawImage(lw->bgBlur.Get(), D2D1::Point2F(0, 0));
        }
    } else if (lw->bgBitmap) {
        dc->DrawBitmap(lw->bgBitmap.Get(), full, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        // no picture: configured flat colour, or a calm opaque slate while the first dynamic frame
        // (and its native-resolution snapshot) is still on its way. Never the blurry thumbnail.
        float r = 0.12f, g = 0.15f, b = 0.19f;
        if (g_cfg.bg_mode == L"color") ParseHexColor(g_cfg.color, r, g, b);
        else { r = 0.075f; g = 0.090f; b = 0.115f; }
        lw->white->SetColor(D2D1::ColorF(r, g, b, 1.0f));
        dc->FillRectangle(full, lw->white.Get());
        solid = true;
    }
    if (!solid) {
        float dim = g_cfg.dim / 100.0f;
        if (dim > 0.001f) {
            lw->black->SetColor(ColBlack(dim));
            dc->FillRectangle(full, lw->black.Get());
        }
        // subtle darkening towards the bottom so that the hint text stays readable
        float top = h * 0.55f;
        D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, ColBlack(0.0f)},
            {1.0f, ColBlack(0.30f)},
        };
        Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
        dc->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &sc);
        Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> br;
        dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, top), D2D1::Point2F(0, (float)h)),
                                      sc.Get(), &br);
        if (br) dc->FillRectangle(D2D1::RectF(0, top, (float)w, (float)h), br.Get());
    }
}

// ------------------------------------------------------------------------------------------------
// Liquid-Glass clock (macOS 26 style): the clock numerals are a sheet of clear glass laid over the
// wallpaper — the background is visibly refracted (with a touch of chromatic dispersion) through
// the glyphs, with a bright rim light along their edges. Because the digits only change once a
// minute this is baked once on the CPU and cached:
//   1. render the clock text into a WIC bitmap -> glyph alpha mask
//   2. blur the mask -> smooth height field; its gradient is the surface normal of the glass
//   3. sample the (slightly frosted) wallpaper at a small offset along that gradient; R/G/B use
//      different scales -> dispersion fringes
//   4. composite: refracted background + milky white body + specular rim -> premultiplied BGRA
namespace {

// The field pill is only 204x31 logical pixels. Waking the persistent multi-core
// pool for every tiny horizontal/vertical pass costs more than the arithmetic
// itself, and competes with the live wallpaper decoder. Small surfaces stay on
// the paint thread; larger clock/date surfaces keep using the shared pool.
static thread_local bool tHostGlassSerial = false;
template <class Fn>
static inline void HostGlassItems(int total, int minTotal, Fn&& fn) {
    if (tHostGlassSerial || total < minTotal) { fn(0, total); return; }
    GlassParallelItems(total, minTotal, std::forward<Fn>(fn));
}

// Sliding-window box blur passes used by BlurField for the wide glass fields (O(1) per pixel).
static void BoxBlurH(const float* src, float* dst, int w, int h, int r) {
    const float inv = 1.0f / (float)(2 * r + 1);
    HostGlassItems(h, 8, [&](int yBegin, int yEnd) {
    for (int y = yBegin; y < yEnd; ++y) {
        const float* s = src + (size_t)y * w;
        float* d = dst + (size_t)y * w;
        float sum = 0.0f;
        for (int i = -r; i <= r; ++i) sum += s[i < 0 ? 0 : (i >= w ? w - 1 : i)];
        d[0] = sum * inv;
        for (int x = 1; x < w; ++x) {
            int add = x + r;
            if (add >= w) add = w - 1;
            int sub = x - r - 1;
            if (sub < 0) sub = 0;
            sum += s[add] - s[sub];
            d[x] = sum * inv;
        }
    }
    });
}
static void BoxBlurV(const float* src, float* dst, int w, int h, int r) {
    const float inv = 1.0f / (float)(2 * r + 1);
    // Columns are independent, but neighbouring columns share cache lines.  Work in small
    // bands instead of handing single strided columns to different cores (false sharing
    // otherwise erases most of the speed-up); each column still executes in its original order.
    const int bandCols = 16;
    const int bands = (w + bandCols - 1) / bandCols;
    HostGlassItems(bands, 2, [&](int bandBegin, int bandEnd) {
    for (int band = bandBegin; band < bandEnd; ++band) {
        const int xEnd = (std::min)(w, (band + 1) * bandCols);
        for (int x = band * bandCols; x < xEnd; ++x) {
        float sum = 0.0f;
        for (int i = -r; i <= r; ++i) sum += src[(size_t)(i < 0 ? 0 : (i >= h ? h - 1 : i)) * w + x];
        dst[x] = sum * inv;
        for (int y = 1; y < h; ++y) {
            int add = y + r;
            if (add >= h) add = h - 1;
            int sub = y - r - 1;
            if (sub < 0) sub = 0;
            sum += src[(size_t)add * w + x] - src[(size_t)sub * w + x];
            dst[(size_t)y * w + x] = sum * inv;
        }
        }
    }
    });
}

void BlurField(std::vector<float>& v, int rw, int rh, float sigma) {
    if (sigma < 0.3f || rw <= 0 || rh <= 0) return;
    // Wide fields (frosted wallpaper, bevel height field): three box passes per axis whose widths
    // are variance-matched to the requested Gaussian. Sliding sums are O(1) per pixel - the exact
    // kernel below cost 2*radius+1 multiplies per pixel and was ~9 ms for the clock's three planes.
    if (sigma >= 1.0f) {
        const int n = 3;
        float wIdeal = sqrtf((12.0f * sigma * sigma) / n + 1.0f);
        int wl = (int)wIdeal;
        if ((wl & 1) == 0) wl--;
        if (wl < 1) wl = 1;
        int wu = wl + 2;
        float mIdeal = (12.0f * sigma * sigma - (float)n * wl * wl - 4.0f * n * wl - 3.0f * n) / (-4.0f * wl - 4.0f);
        int m = (int)(mIdeal + 0.5f);
        std::vector<float> tmp((size_t)rw * rh);
        for (int i = 0; i < n; ++i) {
            int r = ((i < m ? wl : wu) - 1) / 2;
            if (r < 1) r = 1;
            BoxBlurH(v.data(), tmp.data(), rw, rh, r);
            BoxBlurV(tmp.data(), v.data(), rw, rh, r);
        }
        return;
    }
    int radius = (int)ceilf(sigma * 3.0f);
    if (radius < 1) radius = 1;
    std::vector<float> k((size_t)(2 * radius + 1));
    float sum = 0.0f;
    for (int i = -radius; i <= radius; ++i) {
        float w = expf(-(float)(i * i) / (2.0f * sigma * sigma));
        k[(size_t)(i + radius)] = w;
        sum += w;
    }
    for (auto& w : k) w /= sum;
    std::vector<float> tmp((size_t)rw * rh);
    HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
    for (int y = yBegin; y < yEnd; ++y) {
        for (int x = 0; x < rw; ++x) {
            float acc = 0.0f;
            int xlo = x - radius < 0 ? 0 : x - radius, xhi = x + radius >= rw ? rw - 1 : x + radius;
            for (int xx = xlo; xx <= xhi; ++xx) acc += v[(size_t)y * rw + xx] * k[(size_t)(xx - x + radius)];
            tmp[(size_t)y * rw + x] = acc;
        }
    }
    });
    HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
    for (int y = yBegin; y < yEnd; ++y) {
        for (int x = 0; x < rw; ++x) {
            float acc = 0.0f;
            int ylo = y - radius < 0 ? 0 : y - radius, yhi = y + radius >= rh ? rh - 1 : y + radius;
            for (int yy = ylo; yy <= yhi; ++yy) acc += tmp[(size_t)yy * rw + x] * k[(size_t)(yy - y + radius)];
            v[(size_t)y * rw + x] = acc;
        }
    }
    });
}

void ReadWicBgra(IWICBitmap* bmp, int rw, int rh, std::vector<BYTE>& out, UINT* strideOut) {
    out.clear();
    *strideOut = 0;
    if (!bmp) return;
    Microsoft::WRL::ComPtr<IWICBitmapLock> lk;
    WICRect rc = {0, 0, rw, rh};
    if (FAILED(bmp->Lock(&rc, WICBitmapLockRead, &lk)) || !lk) return;
    UINT stride = 0, cb = 0;
    BYTE* p = nullptr;
    lk->GetStride(&stride);
    lk->GetDataPointer(&cb, &p);
    if (!p) return;
    out.assign(p, p + (size_t)stride * rh);
    *strideOut = stride;
}

} // namespace

bool LockWindow::BuildClockGlass(const std::wstring& tm) {
    if (!g_wic.f || !fmtClock || !gv.dc || tm.empty()) return false;
    wchar_t kb[320];
    swprintf_s(kb, L"|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d",
               (int)(g_cfg.clock_scale * 100.0 + 0.5), w, h,
               g_cfg.glass_blur, g_cfg.glass_refract, g_cfg.glass_bend, g_cfg.glass_dispersion, g_cfg.glass_height, g_cfg.glass_edge,
               g_cfg.glass_rim, g_cfg.glass_tint, g_cfg.glass_tint_dark, g_cfg.glass_lift, g_cfg.glass_bias, g_cfg.glass_dark,
               g_cfg.glass_rim_light, g_cfg.glass_rim_base, g_cfg.glass_rim_spec, g_cfg.glass_rim_dark,
               g_cfg.glass_glare, g_cfg.glass_top, g_cfg.auto_invert ? 3 : g_cfg.theme_clock);
    std::wstring key = tm + kb;
    // With a video wallpaper the glass must follow the moving picture: rebuild the refracted
    // bitmap on every paint instead of caching it until the clock text changes.
    if (!tGlPrefetch) {
    const bool sameKey = clockGlass && key == clockGlassKey;
    if (!video && !scene && sameKey) return true;
    if ((video || scene) && clockGlass) {
        // Live wallpaper: keep every completed glass bitmap on screen during active input.
        // Once typing pauses, refresh at most one surface per timer tick (see lastGlassBakeAny),
        // and give each surface its own cadence so the first one cannot starve the others.
        const ULONGLONG tNow = GetTickCount64();
        if (tNow - lastInputTick < 260) return true;
        if (lastGlassBakeAny && tNow - lastGlassBakeAny < 12) return true;
        const ULONGLONG cadence = (std::max)((ULONGLONG)g_cfg.glass_refresh_ms, (ULONGLONG)50);
        if (sameKey && tNow - lastClockBake < cadence) return true;
    }
    }

    float fontSize = 140.0f * s * (float)g_cfg.clock_scale;
    if (fontSize < 1.0f) { clockGlass.Reset(); clockGlassKey.clear(); return false; }
    // ---- mask cache: the glyph alpha raster (text layout + WIC render target + readback) only
    // depends on the text and the font geometry; it is identical every frame until the clock text
    // changes (seconds hidden -> once a minute). Cache mask + rect instead of re-rasterising.
    int x0 = 0, y0 = 0, rw = 0, rh = 0;
    std::vector<float> mask;
    {
    wchar_t mk[160];
    swprintf_s(mk, L"|%.3f|%d|%d|%.3f", fontSize, w, h, s);
    std::wstring mkey = tm + mk + g_fontDisplay;
    if (!tGlPrefetch && mkey == clockMaskKey && !clockMask.empty()) {
        x0 = clockMaskX0; y0 = clockMaskY0; rw = clockMaskRw; rh = clockMaskRh;
        mask = clockMask;
    } else if (mkey == gPrepMaskKey && !gPrepMask.empty()) {
        // prefetched for the upcoming minute: takes over without re-rasterising the glyph mask
        x0 = gPrepMaskX0; y0 = gPrepMaskY0; rw = gPrepMaskRw; rh = gPrepMaskRh;
        mask = gPrepMask;
        if (!tGlPrefetch) {
            clockMaskKey = mkey; clockMask = mask;
            clockMaskX0 = x0; clockMaskY0 = y0; clockMaskRw = rw; clockMaskRh = rh;
        }
    } else {
    Microsoft::WRL::ComPtr<IDWriteTextLayout> probe;
    if (FAILED(g_gfx.dwrite->CreateTextLayout(tm.c_str(), (UINT32)tm.size(), fmtClock.Get(), 4096.0f, 4096.0f, &probe)) || !probe)
        return false;
    DWRITE_TEXT_METRICS mm{};
    probe->GetMetrics(&mm);
    int halfW = (int)ceilf(mm.width * 0.5f + fontSize * 0.28f + 24.0f * s);
    int halfH = (int)ceilf(fontSize * 0.62f);
    x0 = (int)floorf(w * 0.5f) - halfW; y0 = (int)floorf(h * 0.190f) - halfH;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    rw = halfW * 2; rh = halfH * 2;
    if (x0 + rw > w) rw = w - x0;
    if (y0 + rh > h) rh = h - y0;
    if (rw < 8 || rh < 8) return false;

    Microsoft::WRL::ComPtr<IWICBitmap> wic;
    if (FAILED(g_wic.f->CreateBitmap((UINT)rw, (UINT)rh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wic)) || !wic)
        return false;

    // ---- 1) glyph alpha mask ------------------------------------------------------------------
    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(g_gfx.factory->CreateWicBitmapRenderTarget(wic.Get(), rtp, &rt)) || !rt) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_gfx.dwrite->CreateTextLayout(tm.c_str(), (UINT32)tm.size(), fmtClock.Get(), (float)rw, (float)rh, &lay)) || !lay)
        return false;
    lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> wb;
    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &wb);
    rt->DrawTextLayout(D2D1::Point2F(0, 0), lay.Get(), wb.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
    rt->EndDraw();

    std::vector<BYTE> px;
    UINT stride = 0;
    ReadWicBgra(wic.Get(), rw, rh, px, &stride);
    if (px.empty()) return false;
    mask.assign((size_t)rw * rh, 0.0f);
    for (int y = 0; y < rh; ++y)
        for (int x = 0; x < rw; ++x)
            mask[(size_t)y * rw + x] = px[(size_t)y * stride + x * 4 + 3] / 255.0f;

    if (tGlPrefetch) {
        gPrepMaskKey = mkey; gPrepMask = mask;
        gPrepMaskX0 = x0; gPrepMaskY0 = y0; gPrepMaskRw = rw; gPrepMaskRh = rh;
    } else {
        clockMaskKey = mkey; clockMask = mask;
        clockMaskX0 = x0; clockMaskY0 = y0; clockMaskRw = rw; clockMaskRh = rh;
    }
    }   // end of mask raster (cache miss)
    }   // end of mask cache scope

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> glassOut, rimOut;
    // colour mode for the clock: auto (-2) compares both glass candidates; else fixed by theme_clock
    float clockMode = g_cfg.auto_invert ? -2.0f : (g_cfg.theme_clock == 1 ? -1.0f : 999.0f);
    if (!BakeGlassSurface(mask, x0, y0, rw, rh, (float)g_cfg.clock_scale, fontSize, &tm, fontSize, glassOut, rimOut,
                          clockMode, nullptr)) return false;
    clockGlass = glassOut;
    clockRim = rimOut;
    clockGlassKey = key;
    clockGlassRect = D2D1::RectF((float)x0, (float)y0, (float)(x0 + rw), (float)(y0 + rh));
    lastClockBake = GetTickCount64();
    lastGlassBakeAny = lastClockBake;
    // Do not build the next minute's glass fields on a detached worker: the prefetch path uses
    // g_gfx.factory, which is a D2D1_FACTORY_TYPE_SINGLE_THREADED factory shared with the UI
    // thread's rendering. On early starts (cold graphics driver / cold glyph caches) the worker
    // raced the first paints and crashed inside d2d1.dll. The next minute is now baked lazily on
    // the UI thread through the normal path above; the glass formulas and parameters are unchanged.
    return true;
}


// The optical pipeline shared by every Liquid-Glass surface (clock glyphs, the password pill ...):
// takes a soft alpha mask (rw x rh, region at x0,y0 in the window), samples the wallpaper behind it
// (the live video / scene frame or the still image), frosts it, refracts it through the Snell height
// field of the mask, tints / lifts / darkens it and returns the premultiplied BGRA bitmap plus the
// rim-light layer. `scaleK` scales bevel thickness and blur (clock_scale for the clock, 1 for the
// field); `glareScale` is the pixel scale of the diagonal glare band; `rimText` enables the 4x4
// supersampled sub-pixel rim path for glyph masks (nullptr = plain 1x ring).
bool LockWindow::BakeGlassSurface(const std::vector<float>& mask, int x0, int y0, int rw, int rh, float scaleK,
                                  float glareScale, const std::wstring* rimText, float rimFontSize,
                                  Microsoft::WRL::ComPtr<ID2D1Bitmap1>& outGlass,
                                  Microsoft::WRL::ComPtr<ID2D1Bitmap1>& outRim, float darkThresh, bool* outDarkGlass, bool field, const std::vector<float>* cutMask) {
    if (!g_wic.f || !gv.dc || rw < 8 || rh < 8 || mask.size() < (size_t)rw * rh) return false;
    struct GlassJobScope {
        bool previous;
        explicit GlassJobScope(bool serial) : previous(tHostGlassSerial) { tHostGlassSerial = serial; }
        ~GlassJobScope() { tHostGlassSerial = previous; }
    } glassJobScope((long long)rw * rh < 16384);
    // The password pill carries its own material (fg_*); the clock / date glass use the glass_* set.
    const int f_blur = field ? g_cfg.fg_blur : g_cfg.glass_blur;
    const int f_refract = field ? g_cfg.fg_refract : g_cfg.glass_refract;
    const int f_bend = field ? g_cfg.fg_bend : g_cfg.glass_bend;
    const int f_dispersion = field ? g_cfg.fg_dispersion : g_cfg.glass_dispersion;
    const int f_height = field ? g_cfg.fg_height : g_cfg.glass_height;
    const int f_rim = field ? g_cfg.fg_rim : g_cfg.glass_rim;
    const int f_tint = field ? g_cfg.fg_tint : g_cfg.glass_tint;
    const int f_tint_dark = field ? g_cfg.fg_tint_dark : g_cfg.glass_tint_dark;
    const int f_lift = field ? g_cfg.fg_lift : g_cfg.glass_lift;
    const int f_bias = field ? g_cfg.fg_bias : g_cfg.glass_bias;
    const int f_dark = field ? g_cfg.fg_dark : g_cfg.glass_dark;
    const int f_rim_light = field ? g_cfg.fg_rim_light : g_cfg.glass_rim_light;
    const int f_rim_base = field ? g_cfg.fg_rim_base : g_cfg.glass_rim_base;
    const int f_rim_spec = field ? g_cfg.fg_rim_spec : g_cfg.glass_rim_spec;
    const int f_rim_dark = field ? g_cfg.fg_rim_dark : g_cfg.glass_rim_dark;
    const int f_glare = field ? g_cfg.fg_glare : g_cfg.glass_glare;
    const int f_top = field ? g_cfg.fg_top : g_cfg.glass_top;
    const int f_edge = field ? 0 : g_cfg.glass_edge;   // glyph edge-refraction ring width in px (0 = classic height-field model)
    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    // ---- 2) the wallpaper behind the clock -----------------------------------------------------
    // NOTE: bgBitmap lives on the GPU device context and cannot be drawn into a WIC (software)
    // render target - D2D silently produced black there, so the glass ended up with NO wallpaper
    // colours at all. Read the already cover-fitted pixels straight from WIC instead.
    std::vector<float> bg((size_t)rw * rh * 3, 0.0f);
    if (g_cfg.bg_mode == L"color") {
        float r = 0.12f, g = 0.15f, b = 0.19f;
        ParseHexColor(g_cfg.color, r, g, b);
        for (size_t i = 0; i < (size_t)rw * rh; ++i) { bg[i * 3] = r; bg[i * 3 + 1] = g; bg[i * 3 + 2] = b; }
    } else {
        auto sampleSrc = [&](IWICBitmapSource* src) -> bool {
            if (!src) return false;
            WICRect wrt = {x0, y0, rw, rh};
            UINT bs = (UINT)rw * 4;
            std::vector<BYTE> bp((size_t)rw * rh * 4, 0);
            if (FAILED(src->CopyPixels(&wrt, bs, (UINT)bp.size(), bp.data()))) return false;
            float dimK = 1.0f - g_cfg.dim / 100.0f;
            if (dimK < 0) dimK = 0;
            HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
            for (int y = yBegin; y < yEnd; ++y)
                for (int x = 0; x < rw; ++x) {
                    const BYTE* q = &bp[((size_t)y * rw + x) * 4];
                    size_t o = ((size_t)y * rw + x) * 3;
                    bg[o + 0] = q[2] / 255.0f * dimK;
                    bg[o + 1] = q[1] / 255.0f * dimK;
                    bg[o + 2] = q[0] / 255.0f * dimK;
                }
            });
            return true;
        };
        bool filled = false;
        if (video || scene) {
            // Dynamic wallpaper: read ONLY the glass rectangle from the newest frame (bilinear on
            // the window grid; render resolution and letterbox bars already mapped away) instead of
            // copying the whole 8 MB frame and pushing it through WIC + a Fant scaler every rebuild.
            std::vector<BYTE> reg;
            bool got = video ? video->CopyFrameRegion(x0, y0, rw, rh, w, h, reg)
                             : scene->CopyFrameRegion(x0, y0, rw, rh, w, h, reg);
            if (got && reg.size() >= (size_t)rw * rh * 4) {
                float dimK = 1.0f - g_cfg.dim / 100.0f;
                if (dimK < 0) dimK = 0;
                HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
                    for (size_t i = (size_t)yBegin * rw; i < (size_t)yEnd * rw; ++i) {
                        const BYTE* q = &reg[i * 4];
                        bg[i * 3 + 0] = q[2] / 255.0f * dimK;
                        bg[i * 3 + 1] = q[1] / 255.0f * dimK;
                        bg[i * 3 + 2] = q[0] / 255.0f * dimK;
                    }
                });
                filled = true;
            }
        }
        if (!filled) {
            // Always prefer the still that DrawBackground is actually displaying. In particular,
            // during the first-boot static phase a dynamic wallpaper is displayed from its cached
            // native-resolution snapshot with video == scene == nullptr. Re-resolving the wallpaper
            // there picked Wallpaper Engine's square catalogue preview.jpg instead, so the glass
            // refracted / measured contrast against a different picture than the one on screen.
            if (bgStillSource) {
                sampleSrc(bgStillSource.Get());
            } else if (video || scene) {
                for (size_t i = 0; i < (size_t)rw * rh; ++i) {
                    bg[i * 3 + 0] = 0.075f;
                    bg[i * 3 + 1] = 0.090f;
                    bg[i * 3 + 2] = 0.115f;
                }
            } else {
                std::wstring bgPath = ResolveBackgroundImage(monIndex, w, h);
                if (!bgPath.empty()) {
                    auto src = (bgFit && !video && !scene) ? g_wic.LoadFit(bgPath, w, h) : g_wic.LoadCover(bgPath, w, h);
                    sampleSrc(src.Get());
                }
            }
        }
    }
    // Edge-ring model: keep a sharper copy of the wallpaper for the refraction band (the ring
    // resolves a clearer picture; the glyph interior is the frosted copy below).
    std::vector<float> bgSharp;
    if (f_edge > 0 || field) {
        bgSharp = bg;
        for (int ch = 0; ch < 3; ++ch) {
            std::vector<float> plane((size_t)rw * rh);
            for (size_t i = 0; i < plane.size(); ++i) plane[i] = bgSharp[i * 3 + ch];
            float shSigma = (float)f_blur * s * scaleK * 0.30f;
            if (shSigma < 0.60f) shSigma = 0.60f;
            BlurField(plane, rw, rh, shSigma);
            for (size_t i = 0; i < plane.size(); ++i) bgSharp[i * 3 + ch] = plane[i];
        }
    }
    // frosted: glass scatters light strongly, so the wallpaper seen through it is a soft blur
    for (int ch = 0; ch < 3; ++ch) {
        std::vector<float> plane((size_t)rw * rh);
        for (size_t i = 0; i < plane.size(); ++i) plane[i] = bg[i * 3 + ch];
        BlurField(plane, rw, rh, (float)f_blur * s * scaleK);
        for (size_t i = 0; i < plane.size(); ++i) bg[i * 3 + ch] = plane[i];
    }
    // Ink polarity of the glass itself: on a bright backdrop the glyphs become dark glass
    // (the refracted backdrop is darkened instead of lifted) so the time stays readable.
    // darkThresh < -1.5: auto (auto_invert) - both glass candidates are compared by WCAG contrast;
    // darkThresh < 0: forced dark glass; > 1.5: forced light glass.
    bool darkGlass = false;
    float fieldDarkMul = 1.0f;   // auto prefer-dark pill: extra MULTIPLICATIVE darkening (keeps the backdrop hue)
    if (darkThresh < -1.5f) {
        double sr = 0, sg = 0, sb = 0; long cnt = 0;
        for (size_t i = 0; i < mask.size(); ++i) if (mask[i] > 0.5f) { sr += bg[i * 3]; sg += bg[i * 3 + 1]; sb += bg[i * 3 + 2]; ++cnt; }
        float mr = cnt ? (float)(sr / cnt) : 0.5f, mg = cnt ? (float)(sg / cnt) : 0.5f, mb = cnt ? (float)(sb / cnt) : 0.5f;
        if (darkThresh < -2.5f) {
            // ---- password pill, auto: PREFER dark glass ("尽量暗色"), and only fall back to the
            // light glass when the placeholder would be unreadable on it ("除非完全看不清").
            // With the user's fg_dark (15%) / fg_tint (0%) the plain dark candidate is just a
            // slightly darker backdrop - white ink on a bright wallpaper would vanish. So the auto
            // mode deepens the dark glass (blends toward the dark ink colour) only as much as
            // needed to give the placeholder ink a 3:1 WCAG contrast.
            const float lumM = 0.30f * mr + 0.59f * mg + 0.11f * mb;
            const float tintM = Clamp01((float)f_tint / 100.0f + (float)f_tint_dark / 100.0f * Clamp01((0.30f - lumM) * 2.2f));
            const float lk = (float)f_lift / 100.0f, lb2 = (float)f_bias / 100.0f;
            const float k0 = lk > 0.05f ? powf(1.0f / lk, 1.5f) : 0.0f;
            const float dk0 = Clamp01((float)f_dark / 100.0f);
            const float kk = 1.0f - dk0 * (1.0f - k0);
            const float liftBd2 = lb2 * dk0, inkM = tintM * dk0;
            const float dr0 = (mr * kk - liftBd2) * (1.0f - inkM) + 0.050f * inkM;
            const float dg0 = (mg * kk - liftBd2) * (1.0f - inkM) + 0.055f * inkM;
            const float db0 = (mb * kk - liftBd2) * (1.0f - inkM) + 0.070f * inkM;
            auto fieldDarkC = [&](float mul) {
                // multiplicative darkening: keeps the wallpaper's hue/saturation -> a smoked, see-through
                // tinted glass (orange stays orange-brown), never a flat grey/black block
                const float rr = dr0 * mul, gg = dg0 * mul, bb = db0 * mul;
                const float gl = RelLuminance(rr, gg, bb);
                const float tr = 0.62f + 0.38f * rr, tg = 0.62f + 0.38f * gg, tb = 0.62f + 0.38f * bb;   // white placeholder ink, 62% alpha
                return ContrastRatio(RelLuminance(tr, tg, tb), gl);
            };
            // 深色输入框玻璃的压暗程度独立可调（fgd_dim 0..100 -> 乘子 1..0）；乘法压暗保色相 → 通透烟熏玻璃。
            const float kFloorC = 1.5f;   // readability floor: below this white placeholder ink is "完全看不清"
            const float mulSet = 1.0f - Clamp01((float)g_cfg.fgd_dim / 100.0f);
            if (fieldDarkC(mulSet) >= kFloorC) { darkGlass = true; fieldDarkMul = mulSet; }
            else {
                float lo2 = 0.0f, hi2 = 1.0f;   // too light to read -> deepen just enough (largest mul meeting the floor)
                for (int it = 0; it < 16; ++it) { const float mid = (lo2 + hi2) * 0.5f; if (fieldDarkC(mid) >= kFloorC) lo2 = mid; else hi2 = mid; }
                darkGlass = true; fieldDarkMul = lo2;
            }
        } else {
            darkGlass = AutoGlassDark(mr, mg, mb, f_lift, f_bias, f_tint, f_tint_dark, f_dark);
        }
    } else if (darkThresh < 0.0f) darkGlass = true;
    else if (darkThresh > 1.5f) darkGlass = false;
    if (outDarkGlass) *outDarkGlass = darkGlass;

    // ---- 3) height field from the blurred mask -------------------------------------------------
    float sigma = (float)f_height * s * scaleK;
    if (sigma < 0.8f) sigma = 0.8f;
    // (The password pill no longer uses the blurred-mask height field for its lensing: its
    // displacement comes from the analytic rounded-rect SDF below, like the reference lens model.)
    // ---- static-field cache (perf): the glyph mask blur, its distance field and the rim ring
    // depend only on the TEXT + material knobs, never on the wallpaper. Re-rendering them every
    // frame (the 4x4 supersampled rim alone cost ~76 ms per bake, twice per paint) starved the
    // UI thread. Reuse the computed fields until the text / a knob changes; the very same code
    // fills the cache, so the result is bit-identical to recomputing (no visual change).
    const bool gcUsable = !field && rimText != nullptr && rimFontSize > 0.0f;
    std::wstring gcKey;
    if (gcUsable) {
        wchar_t kb[256];
        swprintf_s(kb, L"|%d|%d|%.3f|%.3f|%d|%d|%d|%.3f|", rw, rh, s, scaleK, f_height, f_edge, f_rim, rimFontSize);
        gcKey = *rimText; gcKey += kb; gcKey += g_fontDisplay;
    }
    const bool gcHit = gcUsable && gcKey == glassFieldKey && (int)gcfBm.size() == rw * rh;
    const bool gcPrep = !gcHit && gcUsable && gPrepFieldValid.load() && gcKey == gPrepFieldKey && (int)gPrepBm.size() == rw * rh;
    std::vector<float> bm, gdist, wloc, rimField, rimSS, rimField1x;
    float sigmaRim = (float)f_rim / 10.0f * s * scaleK;
    const bool rimOn = f_rim > 0 && f_rim_light > 0;
    const int kRimSS = 4;
    Microsoft::WRL::ComPtr<IWICBitmap> wicRimSS;
    int rsw = 0, rsh = 0;
    if (gcHit) {
        // O(1) pointer swaps instead of copying the cached fields (~5 MB incl. the 4x rim mask)
        // on every frame; they are handed back to the cache right before the function returns.
        bm.swap(gcfBm); gdist.swap(gcfGdist); wloc.swap(gcfWloc);
        rimField.swap(gcfRimField); rimSS.swap(gcfRimSS); rimField1x.swap(gcfRimField1x);
        rsw = gcfRsw; rsh = gcfRsh;
    } else if (gcPrep) {
        // the upcoming minute text was prepared by the background worker: swap its fields in
        bm.swap(gPrepBm); gdist.swap(gPrepGdist); wloc.swap(gPrepWloc);
        rimField.swap(gPrepRimField); rimSS.swap(gPrepRimSS); rimField1x.swap(gPrepRimField1x);
        rsw = gPrepRsw; rsh = gPrepRsh;
        gPrepFieldValid.store(false);
        glassFieldKey = gcKey;
    } else {
    bm = mask;
    BlurField(bm, rw, rh, sigma);
    // ---- 3b) glyph edge distance field (positive inside), for the edge-ring liquid-glass model ----
    // Chamfer distance transform of the glyph mask -> d(px) from the outline; t = clamp(1 - d/E).
    if (f_edge > 0) {
        const int n = rw * rh;
        gdist.assign((size_t)n, 0.0f);
        // Exact Euclidean distance transform (Felzenszwalb & Huttenlocher 2012, lower envelope of
        // parabolas, separably). The old 3-4 chamfer measured distance with an octagon metric:
        // errors up to ~8% with straight-octagonal iso-contours, which showed up as angular
        // ("棱角") bevel rings; its integer steps also read as colour banding on the gradient.
        {
            const double kInf = 1e12;
            std::vector<double> g2((size_t)n, 0.0);
            for (int i = 0; i < n; ++i) g2[i] = mask[i] > 0.5f ? kInf : 0.0;
            auto dt1d = [&](const double* src, int len, double* dst, std::vector<int>& vv, std::vector<double>& z) {
                int k = 0;
                vv[0] = 0; z[0] = -kInf; z[1] = kInf;
                for (int q = 1; q < len; ++q) {
                    double s = 0.0;
                    for (;;) {
                        const int pp = vv[k];
                        s = ((src[q] + (double)q * q) - (src[pp] + (double)pp * pp)) / (2.0 * q - 2.0 * pp);
                        if (s <= z[k] && k > 0) --k; else break;
                    }
                    if (s <= z[k]) { vv[0] = q; z[0] = -kInf; z[1] = kInf; k = 0; }
                    else { ++k; vv[k] = q; z[k] = s; z[k + 1] = kInf; }
                }
                k = 0;
                for (int q = 0; q < len; ++q) {
                    while (z[k + 1] < (double)q) ++k;
                    const double e = (double)q - vv[k];
                    dst[q] = e * e + src[vv[k]];
                }
            };
            // Separable EDT: columns are independent, then rows.  Scratch is task-local and
            // column work is banded for the same cache-line reason as BoxBlurV.
            const int bandCols = 16;
            const int bands = (rw + bandCols - 1) / bandCols;
            HostGlassItems(bands, 2, [&](int bandBegin, int bandEnd) {
                std::vector<double> f((size_t)rh), dd((size_t)rh), z((size_t)rh + 1);
                std::vector<int> vv((size_t)rh);
                for (int band = bandBegin; band < bandEnd; ++band) {
                    const int xEnd = (std::min)(rw, (band + 1) * bandCols);
                    for (int x = band * bandCols; x < xEnd; ++x) {
                        for (int y = 0; y < rh; ++y) f[(size_t)y] = g2[(size_t)y * rw + x];
                        dt1d(f.data(), rh, dd.data(), vv, z);
                        for (int y = 0; y < rh; ++y) g2[(size_t)y * rw + x] = dd[(size_t)y];
                    }
                }
            });
            HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
                std::vector<double> dd((size_t)rw), z((size_t)rw + 1);
                std::vector<int> vv((size_t)rw);
                for (int y = yBegin; y < yEnd; ++y) {
                    double* row = &g2[(size_t)y * rw];
                    dt1d(row, rw, dd.data(), vv, z);
                    for (int x = 0; x < rw; ++x) gdist[(size_t)y * rw + x] = (float)sqrt((double)dd[(size_t)x]);
                }
            });
        }
        HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
            for (int y = yBegin; y < yEnd; ++y)
                for (int x = 0; x < rw; ++x) {
                    size_t i = (size_t)y * rw + x;
                    gdist[i] = (mask[i] > 0.5f ? gdist[i] : 0.0f) - 0.5f;
                }
        });
        // light [1 2 1] smoothing so the profile has no 1px banding
        std::vector<float> tmp((size_t)n);
        for (int pass = 0; pass < 2; ++pass) {
            HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
            for (int y = yBegin; y < yEnd; ++y)
                for (int x = 0; x < rw; ++x) {
                    float a = gdist[(size_t)y * rw + (x > 0 ? x - 1 : 0)];
                    float b = gdist[(size_t)y * rw + x];
                    float c = gdist[(size_t)y * rw + (x < rw - 1 ? x + 1 : rw - 1)];
                    tmp[(size_t)y * rw + x] = 0.25f * a + 0.5f * b + 0.25f * c;
                }
            });
            HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
            for (int y = yBegin; y < yEnd; ++y)
                for (int x = 0; x < rw; ++x) {
                    float a = tmp[(size_t)(y > 0 ? y - 1 : 0) * rw + x];
                    float b = tmp[(size_t)y * rw + x];
                    float c = tmp[(size_t)(y < rh - 1 ? y + 1 : rh - 1) * rw + x];
                    gdist[(size_t)y * rw + x] = 0.25f * a + 0.5f * b + 0.25f * c;
                }
            });
        }
    // Local stroke half-width: maximum of the distance field in a window (separable max filter).
        // Used below to fade the glass ring out before it reaches the stroke centre line, so the
        // bevels coming from both sides of a stroke never collide in the middle (that crease read
        // as a seam / double outline down the middle of every digit).
        {
            const int R = (int)ceilf((float)f_edge * s * scaleK * 1.2f) + 2;
            std::vector<float> hmax((size_t)n, 0.0f);
            HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
            for (int y = yBegin; y < yEnd; ++y)
                for (int x = 0; x < rw; ++x) {
                    int xa = x - R < 0 ? 0 : x - R, xb = x + R > rw - 1 ? rw - 1 : x + R;
                    float mx = 0.0f;
                    for (int k = xa; k <= xb; ++k) { float vv = gdist[(size_t)y * rw + k]; if (vv > mx) mx = vv; }
                    hmax[(size_t)y * rw + x] = mx;
                }
            });
            wloc.assign((size_t)n, 0.0f);
            HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
            for (int y = yBegin; y < yEnd; ++y)
                for (int x = 0; x < rw; ++x) {
                    int ya = y - R < 0 ? 0 : y - R, yb = y + R > rh - 1 ? rh - 1 : y + R;
                    float mx = 0.0f;
                    for (int k = ya; k <= yb; ++k) { float vv = hmax[(size_t)k * rw + x]; if (vv > mx) mx = vv; }
                    wloc[(size_t)y * rw + x] = mx;
                }
            });
            // heavy Gaussian smoothing of the local half-width: the raw max-filter is plateau-like
            // (piecewise constant) and its creases were what made the ring look faceted.
            for (int pass = 0; pass < 2; ++pass) {
                HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
                for (int y = yBegin; y < yEnd; ++y)
                    for (int x = 0; x < rw; ++x) {
                        float a = wloc[(size_t)y * rw + (x > 0 ? x - 1 : 0)];
                        float b = wloc[(size_t)y * rw + x];
                        float c = wloc[(size_t)y * rw + (x < rw - 1 ? x + 1 : rw - 1)];
                        tmp[(size_t)y * rw + x] = 0.25f * a + 0.5f * b + 0.25f * c;
                    }
                });
                HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
                for (int y = yBegin; y < yEnd; ++y)
                    for (int x = 0; x < rw; ++x) {
                        float a = tmp[(size_t)(y > 0 ? y - 1 : 0) * rw + x];
                        float b = tmp[(size_t)y * rw + x];
                        float c = tmp[(size_t)(y < rh - 1 ? y + 1 : rh - 1) * rw + x];
                        wloc[(size_t)y * rw + x] = 0.25f * a + 0.5f * b + 0.25f * c;
                    }
                });
            }
            BlurField(wloc, rw, rh, 2.2f);
        }
    }
    // a much tighter blur -> a thin ring hugging the outline, used for the crisp glass rim light.
    // The width knob is in 1/10 px (glass_rim) and is honoured EXACTLY: 0 = rim completely off,
    // sub-pixel widths (0.1-0.9 px) are not clamped - they get a 4x4 supersampled ring instead so
    // that a 0.x px rim is a faint, thin, continuous (anti-aliased) white line, not a jagged one.
    // ring mask rimField: 1 on the outline, 0 elsewhere
    // Rim layer is rasterised at SS x SS supersampling and composited by the GPU/scene as its own
    // bitmap over the body (sampled down to the same device-pixel rect). A sub-pixel wide white
    // rim therefore gets a proper anti-aliased edge instead of stair-steps / dotted pixels.
    if (rimOn) {
        if (sigmaRim >= 1.0f) {
            rimField.assign((size_t)rw * rh, 0.0f);
            std::vector<float> bmt = mask;
            BlurField(bmt, rw, rh, sigmaRim);
            for (size_t i = 0; i < rimField.size(); ++i) {
                float e0 = 4.0f * bmt[i] * (1.0f - bmt[i]);
                rimField[i] = Clamp01(e0) * Clamp01(e0);
            }
        } else if (rimText && rimFontSize > 0.0f) {
            // Sub-pixel ring: render the glyph mask at SS x SS, blur/ring there at sigma*SS.
            const int SS = kRimSS;
            int sw = rw * SS, sh = rh * SS;
            if (SUCCEEDED(g_wic.f->CreateBitmap((UINT)sw, (UINT)sh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wicRimSS)) && wicRimSS) {
                Microsoft::WRL::ComPtr<ID2D1RenderTarget> rtSS;
                if (SUCCEEDED(g_gfx.factory->CreateWicBitmapRenderTarget(wicRimSS.Get(), rtp, &rtSS)) && rtSS) {
                    rtSS->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSS;
                    if (SUCCEEDED(g_gfx.dwrite->CreateTextFormat(g_fontDisplay.c_str(), nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                                  rimFontSize * SS, L"zh-CN", &fmtSS)) && fmtSS) {
                        Microsoft::WRL::ComPtr<IDWriteTextLayout> laySS;
                        if (SUCCEEDED(g_gfx.dwrite->CreateTextLayout(rimText->c_str(), (UINT32)rimText->size(), fmtSS.Get(), (float)sw, (float)sh, &laySS)) && laySS) {
                            laySS->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                            laySS->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> wbSS;
                            rtSS->BeginDraw();
                            rtSS->Clear(D2D1::ColorF(0, 0, 0, 0));
                            if (SUCCEEDED(rtSS->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &wbSS)) && wbSS)
                                rtSS->DrawTextLayout(D2D1::Point2F(0, 0), laySS.Get(), wbSS.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
                            rtSS->EndDraw();
                            std::vector<BYTE> pxSS;
                            UINT strideSS = 0;
                            ReadWicBgra(wicRimSS.Get(), sw, sh, pxSS, &strideSS);
                            if (!pxSS.empty()) {
                                rimSS.assign((size_t)sw * sh, 0.0f);
                                std::vector<float> mSS((size_t)sw * sh);
                                for (int y = 0; y < sh; ++y)
                                    for (int x = 0; x < sw; ++x)
                                        mSS[(size_t)y * sw + x] = pxSS[(size_t)y * strideSS + x * 4 + 3] / 255.0f;
                                BlurField(mSS, sw, sh, sigmaRim * SS);
                                // peak-normalise: a narrow rim covers fewer samples, so without this a
                                // 0.3px rim would be much dimmer than a 1px one (width knob should
                                // change width, not brightness)
                                for (size_t i = 0; i < rimSS.size(); ++i) {
                                    float e0 = 4.0f * mSS[i] * (1.0f - mSS[i]);
                                    rimSS[i] = Clamp01(e0) * Clamp01(e0);
                                }
                                float rmax = 0.0f;
                                for (float v : rimSS) if (v > rmax) rmax = v;
                                if (rmax > 0.001f) { float k = 1.0f / rmax; for (float& v : rimSS) v *= k; }
                                rsw = sw; rsh = sh;
                            }
                        }
                    }
                }
            }
            if (rimSS.empty()) {   // fallback: plain 1x ring (still exactly the requested width)
                rimField.assign((size_t)rw * rh, 0.0f);
                std::vector<float> bmt = mask;
                BlurField(bmt, rw, rh, sigmaRim);
                for (size_t i = 0; i < rimField.size(); ++i) {
                    float e0 = 4.0f * bmt[i] * (1.0f - bmt[i]);
                    rimField[i] = Clamp01(e0) * Clamp01(e0);
                }
                wicRimSS.Reset();
            }
        } else {
            // Generic (non-text) mask: plain 1x ring from the blurred mask.
            rimField.assign((size_t)rw * rh, 0.0f);
            std::vector<float> bmt = mask;
            BlurField(bmt, rw, rh, sigmaRim);
            for (size_t i = 0; i < rimField.size(); ++i) {
                float e0 = 4.0f * bmt[i] * (1.0f - bmt[i]);
                rimField[i] = Clamp01(e0) * Clamp01(e0);
            }
        }
    }

    if (gcUsable && !gcHit && !tGlPrefetch) {
        glassFieldKey = gcKey;
        gcfBm = bm; gcfGdist = gdist; gcfWloc = wloc;
        gcfRimField = rimField; gcfRimSS = rimSS;
        gcfRsw = rsw; gcfRsh = rsh;
    }
    }  // end of cache-miss / cache-hit branch
    // Refraction, ported 1:1 from the optics of @sasivisvan/glass-morphism (attachText / alphaMaps):
    // the height field is the blurred glyph mask bm (its blur sigma IS the bevel width), its
    // gradient direction is the surface normal and the gradient magnitude is the surface slope.
    // A light ray entering the glass at slope s is refracted by Snell's law (air n=1 -> glass
    // n=1.5) and travels `thickness * bm` through the glass, shifting laterally by
    //     t1 = atan(slope);  t2 = asin(sin(t1)/ior);  shift = tan(t1 - t2) * thickness * bm[i]
    // Because bm and its gradient are smooth functions, the shift rises smoothly at the outline,
    // peaks a little inside the bevel and falls to zero gradually (~3 sigma in) - there is no
    // hard band edge; the stroke interior is just the unobstructed (blurred) wallpaper.
    // Knobs: glass_refract / fg_refract = strength of the compact droplet rim,
    //        glass_height / fg_height   = fallback bevel when no explicit ring width is set,
    //        glass_bend / fg_bend       = safety cap of the displacement in px,
    //        glass_dispersion / fg_dispersion = R/G/B displacement ±%.
    // Match the menu/search droplet optics: the strength ceiling is 3.5 (at refract=112),
    // and the max-bend control reserves three pixels of travel per bend unit.
    const float kDropBendK = 3.0f;
    const float refractK = ClampF((float)f_refract / 32.0f, 0.1f, 3.5f);
    float maxOff = (float)f_bend * kDropBendK * s;             // max displacement in px (cap)
    float thickness = (float)f_refract * s * scaleK;   // glass thickness, px
    const float kIor = 1.5f;                                // glass index of refraction
    float disp = (float)f_dispersion / 100.0f;    // ± chromatic dispersion
    auto sampleBg = [&](float fx, float fy, int ch) -> float {
        if (fx < 0) fx = 0;
        if (fy < 0) fy = 0;
        if (fx > rw - 1.001f) fx = rw - 1.001f;
        if (fy > rh - 1.001f) fy = rh - 1.001f;
        int ix = (int)fx, iy = (int)fy;
        float tx = fx - ix, ty = fy - iy;
        float a = bg[((size_t)iy * rw + ix) * 3 + ch], b = bg[((size_t)iy * rw + ix + 1) * 3 + ch];
        float c = bg[((size_t)(iy + 1) * rw + ix) * 3 + ch], d = bg[((size_t)(iy + 1) * rw + ix + 1) * 3 + ch];
        return (a + (b - a) * tx) * (1.0f - ty) + (c + (d - c) * tx) * ty;
    };

    // All three channels from one bilinear tap (dispersion 0 -> one tap instead of three).
    auto sampleBg3 = [&](float fx, float fy, float& o0, float& o1, float& o2) {
        if (fx < 0) fx = 0;
        if (fy < 0) fy = 0;
        if (fx > rw - 1.001f) fx = rw - 1.001f;
        if (fy > rh - 1.001f) fy = rh - 1.001f;
        int ix = (int)fx, iy = (int)fy;
        float tx = fx - ix, ty = fy - iy;
        const float* p0 = &bg[((size_t)iy * rw + ix) * 3];
        const float* p1 = p0 + (size_t)rw * 3;
        float w0 = 1.0f - ty;
        o0 = (p0[0] + (p0[3] - p0[0]) * tx) * w0 + (p1[0] + (p1[3] - p1[0]) * tx) * ty;
        o1 = (p0[1] + (p0[4] - p0[1]) * tx) * w0 + (p1[1] + (p1[4] - p1[1]) * tx) * ty;
        o2 = (p0[2] + (p0[5] - p0[2]) * tx) * w0 + (p1[2] + (p1[5] - p1[2]) * tx) * ty;
    };

    // Same bilinear taps as sampleBg / sampleBg3 but reading the sharper (edge-ring) wallpaper.
    auto sampleSharp = [&](float fx, float fy, int ch) -> float {
        if (fx < 0) fx = 0;
        if (fy < 0) fy = 0;
        if (fx > rw - 1.001f) fx = rw - 1.001f;
        if (fy > rh - 1.001f) fy = rh - 1.001f;
        int ix = (int)fx, iy = (int)fy;
        float tx = fx - ix, ty = fy - iy;
        float a = bgSharp[((size_t)iy * rw + ix) * 3 + ch], b = bgSharp[((size_t)iy * rw + ix + 1) * 3 + ch];
        float c = bgSharp[((size_t)(iy + 1) * rw + ix) * 3 + ch], d = bgSharp[((size_t)(iy + 1) * rw + ix + 1) * 3 + ch];
        return (a + (b - a) * tx) * (1.0f - ty) + (c + (d - c) * tx) * ty;
    };
    auto sampleSharp3 = [&](float fx, float fy, float& o0, float& o1, float& o2) {
        if (fx < 0) fx = 0;
        if (fy < 0) fy = 0;
        if (fx > rw - 1.001f) fx = rw - 1.001f;
        if (fy > rh - 1.001f) fy = rh - 1.001f;
        int ix = (int)fx, iy = (int)fy;
        float tx = fx - ix, ty = fy - iy;
        const float* p0 = &bgSharp[((size_t)iy * rw + ix) * 3];
        const float* p1 = p0 + (size_t)rw * 3;
        float w0 = 1.0f - ty;
        o0 = (p0[0] + (p0[3] - p0[0]) * tx) * w0 + (p1[0] + (p1[3] - p1[0]) * tx) * ty;
        o1 = (p0[1] + (p0[4] - p0[1]) * tx) * w0 + (p1[1] + (p1[4] - p1[1]) * tx) * ty;
        o2 = (p0[2] + (p0[5] - p0[2]) * tx) * w0 + (p1[2] + (p1[5] - p1[2]) * tx) * ty;
    };

    // 1x ring for the negative (shadow-side) rim term, which stays baked into the body (it is
    // dark, so it cannot produce a white fringe). The bright highlight side is composited as a
    // separate supersampled layer below.
    if (rimOn) {
        if (gcHit) {
            // rimField1x was already swapped in from the cache
        } else if (!rimSS.empty()) {
            rimField1x.assign((size_t)rw * rh, 0.0f);
            for (int y = 0; y < rh; ++y)
                for (int x = 0; x < rw; ++x) {
                    float acc = 0.0f;
                    for (int yy = 0; yy < kRimSS; ++yy)
                        for (int xx = 0; xx < kRimSS; ++xx)
                            acc += rimSS[(size_t)(y * kRimSS + yy) * rsw + (x * kRimSS + xx)];
                    rimField1x[(size_t)y * rw + x] = acc / (float)(kRimSS * kRimSS);
                }
        } else {
            rimField1x = rimField;
        }
        if (gcUsable && !gcHit && !tGlPrefetch) gcfRimField1x = rimField1x;
    }

    if (tGlPrefetch) {
        if (!gcHit && gcUsable) {
            gPrepFieldKey = gcKey;
            gPrepBm.swap(bm); gPrepGdist.swap(gdist); gPrepWloc.swap(wloc);
            gPrepRimField.swap(rimField); gPrepRimSS.swap(rimSS); gPrepRimField1x.swap(rimField1x);
            gPrepRsw = rsw; gPrepRsh = rsh;
            gPrepFieldValid.store(true);
        }
        return false;
    }

    // ---- 4) composite -------------------------------------------------------------------------
    // Lens knobs for the password pill (SDF model), using the same compact droplet rim as the
    // popup menus and search field: the optical skin is the outer 60% of the bevel, bends along
    // the SDF normal with a t^2.2 profile and leaves the interior optically flat.
    float bevelField = g_cfg.fg_edge > 0 ? (float)g_cfg.fg_edge * s : (float)f_height * s * 2.5f;
    if (bevelField < 2.0f) bevelField = 2.0f;
    const float pillMinDim = (float)(rw < rh ? rw : rh);
    if (bevelField > pillMinDim * 0.45f) bevelField = pillMinDim * 0.45f;
    float ringField = bevelField * 0.6f;
    if (ringField < 2.0f) ringField = 2.0f;
    if (ringField > pillMinDim * 0.24f) ringField = pillMinDim * 0.24f;
    float ampField = ringField * 0.45f * refractK;
    if (ampField > maxOff) ampField = maxOff;
    std::vector<BYTE> out((size_t)rw * rh * 4, 0);
    // Loop-invariant parts of the glass model (powf / divisions used to sit inside the per-pixel loop).
    const float liftK = (float)f_lift / 100.0f, liftB = (float)f_bias / 100.0f;
    const float tint0 = (float)f_tint / 100.0f, tintD = (float)f_tint_dark / 100.0f;
    const float glareK = (float)f_glare / 100.0f, topK = (float)f_top / 100.0f;
    const float rimK2 = (float)f_rim_light / 100.0f * ((float)f_rim_dark / 100.0f);
    const bool edgeModel = f_edge > 0 && !bgSharp.empty();
    const float edgeW = edgeModel ? (float)f_edge * s * scaleK : 1.0f;                         // bevel width px
    float ringW = edgeW * 0.6f;                                                                // optical skin: outer 60% of bevel
    if (ringW < 2.0f) ringW = 2.0f;
    const float glyphMinDim = (float)(rw < rh ? rw : rh);
    if (ringW > glyphMinDim * 0.24f) ringW = glyphMinDim * 0.24f;
    float edgeAmp = ringW * 0.45f * refractK;                                                   // peak inward shift at the outline
    if (edgeAmp > maxOff) edgeAmp = maxOff;
    float darkK = 0.0f, darkDk = 0.0f, darkLiftB = 0.0f;
    if (darkGlass) {
        darkK = liftK > 0.05f ? powf(1.0f / liftK, 1.5f) : 0.0f;
        darkDk = Clamp01((float)f_dark / 100.0f);   // dark-glass opacity: 100 = full darkening, lower = more see-through
        darkK = 1.0f - darkDk * (1.0f - darkK);
        darkLiftB = liftB * darkDk;
    }
    // Every output row owns a disjoint slice of `out`; the blurred wallpaper and glyph fields are
    // read-only here.  Keep the complete optical calculation per pixel in this same worker body.
    HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
    for (int y = yBegin; y < yEnd; ++y) {
        const float topRow = Clamp01(0.28f - (((float)y / (float)rh) - 0.5f) * 1.15f) * topK;
        const float v = ((float)y - rh * 0.5f) / glareScale;
        for (int x = 0; x < rw; ++x) {
            size_t i = (size_t)y * rw + x;
            float m = mask[i];
            if (m <= 0.002f) continue;
            int xl = x > 0 ? x - 1 : 0, xr = x < rw - 1 ? x + 1 : rw - 1;
            int yu = y > 0 ? y - 1 : 0, yd = y < rh - 1 ? y + 1 : rh - 1;
            float gx = (bm[(size_t)y * rw + xr] - bm[(size_t)y * rw + xl]) * 0.5f;
            float gy = (bm[(size_t)yd * rw + x] - bm[(size_t)yu * rw + x]) * 0.5f;
            float glen = sqrtf(gx * gx + gy * gy);
            float dirW = 0.0f, ex = 0.0f, ey = 0.0f;   // edge-ring normal + its confidence
            float ox = 0.0f, oy = 0.0f;
            float edgeProf = 0.0f;      // 0 = interior (flat / frosted), 1 = outermost edge (refracting ring)
            float dpx0 = -1.0f;         // distance (px) to the outline, for the rim highlight band
            if (edgeModel) {
                // Compact water-drop rim, matching the popup menu/search lens: only the outer skin
                // of the bevel bends, sharply along the inward normal with a t^2.2 falloff. The
                // centre of each stroke stays optically flat (no whole-surface pull or magnification).
                // The normal comes from the smooth Gaussian-blurred glyph field; its confidence
                // fades the rim at the stroke centre line so the two sides never meet in a seam.
                if (glen > 1e-6f) { ex = gx / glen; ey = gy / glen; }
                float tt = Clamp01(1.0f - gdist[i] / ringW);
                dpx0 = gdist[i];
                edgeProf = tt > 0.0f ? powf(tt, 2.2f) : 0.0f;
                // Ring fades out where the blurred mask approaches full coverage (deep inside a
                // stroke): smooth function of bm, so no seam / crease at the stroke centre line.
                // Ring weight follows the gradient magnitude of the Gaussian-blurred mask: it is
                // ~1 at a glyph outline (max slope of a blurred edge) and falls smoothly to 0 at
                // the crest of the blurred mask - i.e. on the centre line of EVERY stroke, whatever
                // its width, and with a C-infinity field. The two sides of a stroke therefore never
                // overlap in the middle (no seam), and no plateau/crease is involved anywhere.
                float gRef = 0.4f / (sigma > 0.8f ? sigma : 0.8f);
                float fade = Clamp01(glen / gRef);
                dirW = fade;
                edgeProf *= fade;
                ox = ex * edgeProf * edgeAmp;
                oy = ey * edgeProf * edgeAmp;
            } else if (field) {
                // Compact water-drop lens on the capsule SDF, identical to the popup menu optics:
                // refraction is confined to the outer 60% of the bevel, bends along the rounded
                // SDF normal with a t^2.2 profile, and falls to exactly zero toward the interior.
                // There is no whole-surface pull: the centre stays optically flat.
                const float rw2 = rw * 0.5f, rh2 = rh * 0.5f, rad = rh2;
                auto sdPill = [&](float sx, float sy) -> float {
                    float qx = fabsf(sx - rw2) - (rw2 - rad);
                    float qy = fabsf(sy - rh2) - (rh2 - rad);
                    float ax = qx > 0.0f ? qx : 0.0f, ay = qy > 0.0f ? qy : 0.0f;
                    float outside = sqrtf(ax * ax + ay * ay);
                    float ins = qx > qy ? qx : qy;
                    if (ins > 0.0f) ins = 0.0f;
                    return -(outside + ins - rad);      // positive inside the pill
                };
                float d0 = sdPill(x + 0.5f, y + 0.5f);
                float ddx = sdPill(x + 1.5f, y + 0.5f) - sdPill(x - 0.5f, y + 0.5f);
                float ddy = sdPill(x + 0.5f, y + 1.5f) - sdPill(x + 0.5f, y - 0.5f);
                float dl = sqrtf(ddx * ddx + ddy * ddy);
                if (dl > 1e-6f) { ddx /= dl; ddy /= dl; }
                float tt = Clamp01(1.0f - d0 / ringField);
                float prof = tt > 0.0f ? powf(tt, 2.2f) : 0.0f;
                ox = ddx * prof * ampField;
                oy = ddy * prof * ampField;
                // same edge-ring contract as the clock glyphs: (ddx,ddy) is the inward SDF normal,
                // prof the t^2.2 rim weight, d0 the distance to the pill outline. A convex pill's
                // SDF gradient is well defined everywhere, so no fade term is needed.
                dpx0 = d0;
                ex = ddx; ey = ddy;
                dirW = 1.0f;
                edgeProf = prof;
            } else if (glen > 1e-7f) {
                // Clock / date glyph glass: Snell's law over the smooth height field, written
                // algebraically: t1=atan(slope); t2=asin(sin(t1)/ior);
                // shift=tan(t1-t2)*thickness*bm[i].
                float slope = glen * thickness;
                float inv = 1.0f / sqrtf(1.0f + slope * slope);
                float sn = slope * inv / kIor;
                float cs = sqrtf(1.0f - sn * sn);
                float tan2 = sn / cs;
                float shift = (slope - tan2) / (1.0f + slope * tan2) * thickness * bm[i];
                if (shift > maxOff) shift = maxOff;
                float k = shift / glen;
                ox = gx * k;
                oy = gy * k;
            }
            float cr, cg, cb;
            if (disp == 0.0f) {
                sampleBg3(x + ox, y + oy, cr, cg, cb);
            } else {
                cr = sampleBg(x + ox * (1.0f + disp), y + oy * (1.0f + disp), 0);
                cg = sampleBg(x + ox, y + oy, 1);
                cb = sampleBg(x + ox * (1.0f - disp), y + oy * (1.0f - disp), 2);
            }
            if ((edgeModel || field) && edgeProf > 0.0f) {
                // the ring resolves the sharper (refracted) wallpaper; blending by the same t^2.4
                // profile hands over softly to the frosted interior
                float sr, sg, sb;
                if (disp == 0.0f) {
                    sampleSharp3(x + ox, y + oy, sr, sg, sb);
                } else {
                    sr = sampleSharp(x + ox * (1.0f + disp), y + oy * (1.0f + disp), 0);
                    sg = sampleSharp(x + ox, y + oy, 1);
                    sb = sampleSharp(x + ox * (1.0f - disp), y + oy * (1.0f - disp), 2);
                }
                cr += (sr - cr) * edgeProf; cg += (sg - cg) * edgeProf; cb += (sb - cb) * edgeProf;
            }
            float lum = 0.30f * cr + 0.59f * cg + 0.11f * cb;
            float tint = tint0 + tintD * Clamp01((0.30f - lum) * 2.2f);
            float r, g, b;
            if (darkGlass) {
                float lr = cr * darkK - darkLiftB, lg = cg * darkK - darkLiftB, lb = cb * darkK - darkLiftB;
                float ink = Clamp01(tint) * darkDk;
                r = lr * (1.0f - ink) + 0.050f * ink;
                g = lg * (1.0f - ink) + 0.055f * ink;
                b = lb * (1.0f - ink) + 0.070f * ink;
                if (fieldDarkMul < 1.0f) {   // auto prefer-dark pill: deepen just enough for readable light ink (multiplicative = keeps hue)
                    r *= fieldDarkMul; g *= fieldDarkMul; b *= fieldDarkMul;
                }
            } else {
                float lr = cr * liftK + liftB, lg = cg * liftK + liftB, lb = cb * liftK + liftB;
                r = lr * (1.0f - tint) + 1.000f * tint;
                g = lg * (1.0f - tint) + 0.995f * tint;
                b = lb * (1.0f - tint) + 0.985f * tint;
            }
            // shadow side of the rim (negative light term); the bright side is a separate layer
            float lit = glen > 1e-6f ? (gx * 0.55f + gy * 0.83f) / glen : 0.0f;
            if (rimOn && lit < 0.0f) {
                float rimAdd = rimField1x[i] * rimK2 * lit;
                r += rimAdd; g += rimAdd * 0.99f; b += rimAdd * 0.97f;
            }
            // a soft diagonal glare band, like a reflection sliding across the glass
            if (glareK > 0.0f) {
                float u = ((float)x - rw * 0.5f) / glareScale;
                float bd = (u * 0.62f + v * 0.78f + 0.05f) / 0.085f;
                float glare = expf(-bd * bd) * m * glareK;
                r += glare; g += glare; b += glare;
            }
            // glass is thicker/tinted toward its top; a soft light gradient gives it volume without a bevel
            float topLight = topRow * m;
            r += topLight; g += topLight; b += topLight;
            if (!darkGlass && field) {
                // pill: shoulder the lifted body FIRST so the thin rim highlight stays crisp on top
                r = SoftShoulder(r); g = SoftShoulder(g); b = SoftShoulder(b);
            }
            if (edgeModel || field) {
                // Liquid-glass rim: a directional specular highlight on the lit side (screen-blended,
                // so it glints on darker/mid backdrops and never paints a flat white outline) plus a
                // faint darkening on the back-lit side. Both fade to zero toward the stroke centre.
                if (dpx0 < 0.0f) dpx0 = 0.0f;
                // Keep it clean: a thin specular line that hugs the outline (no broad glow,
                // no grey smear across the bevel - the refraction itself carries the body).
                // The 31 px tall pill gets a slightly wider band + stronger gain than the clock so the
                // rim reads as a highlight on a lifted body (clock keeps 1.1 px / 1.0x).
                float facing = (ex * 0.6f + ey * 0.8f) * dirW;
                if (field) {
                    // Pill: a thin bright hairline all the way round the outline (top lit side
                    // brightest, sides/bottom softer). LIGHT glass: white specular line. DARK glass:
                    // the edge is lit by the backdrop's own colour (screen-blended, hue preserved) -
                    // warm rim over warm wallpaper, cool rim over cool wallpaper, never a white
                    // stroke on a dark / coloured background.
                    float litF = facing > 0.0f ? facing : 0.0f;
                    if (darkGlass) {
                        // DARK field glass: soft bright edge tinted by the backdrop itself (背景色柔色亮边),
                        // never a white stroke. Glow colour = backdrop chroma pushed out around its own
                        // luminance (fgd_rim_sat), so warm wallpaper glows warm, a blue one glows blue;
                        // fgd_rim = strength, fgd_rim_soft = width (soft, wide falloff instead of a hairline).
                        const float softW = (float)g_cfg.fgd_rim_soft / 100.0f * 1.6f * s;
                        float band = expf(-dpx0 / softW);
                        float hi = band * ((float)g_cfg.fgd_rim / 100.0f) * 0.9f * (0.55f + 0.45f * litF * litF);
                        const float grey = 0.30f * cr + 0.59f * cg + 0.11f * cb;
                        const float sat = (float)g_cfg.fgd_rim_sat / 100.0f;
                        float gr2 = Clamp01(grey + (cr - grey) * sat), gg2 = Clamp01(grey + (cg - grey) * sat), gb2 = Clamp01(grey + (cb - grey) * sat);
                        const float lumG = 0.30f * gr2 + 0.59f * gg2 + 0.11f * gb2;
                        const float gainG = lumG > 0.05f ? ((lumG + (1.0f - lumG) * 0.55f) / lumG) : 1.0f;
                        gr2 = Clamp01(gr2 * gainG); gg2 = Clamp01(gg2 * gainG); gb2 = Clamp01(gb2 * gainG);
                        r += (1.0f - r) * hi * gr2; g += (1.0f - g) * hi * gg2; b += (1.0f - b) * hi * gb2;
                    } else {
                        float band = expf(-dpx0 / (1.6f * s));
                        float hi = band * ((float)f_rim_light / 100.0f) * 0.9f * 1.7f * (0.30f + 0.70f * powf(litF, 2.0f));
                        r += (1.0f - r) * hi; g += (1.0f - g) * hi; b += (1.0f - b) * hi;
                    }
                } else if (facing > 0.0f) {
                    float band = expf(-dpx0 / (1.1f * s));
                    float hi = powf(facing, 2.5f) * band * ((float)f_rim_light / 100.0f) * 0.9f;
                    r += (1.0f - r) * hi; g += (1.0f - g) * hi; b += (1.0f - b) * hi;
                } else {
                    float band = expf(-dpx0 / (1.1f * s));
                    float lo = powf(-facing, 2.5f) * band * ((float)f_rim_dark / 100.0f) * 0.6f;
                    r *= 1.0f - lo; g *= 1.0f - lo; b *= 1.0f - lo;
                }
            }
            if (!darkGlass && !field) {
                // Lifted light glass: soft-clip the highlights instead of hard clipping to white, so
                // the refracted wallpaper stays visible on bright backdrops.
                r = SoftShoulder(r); g = SoftShoulder(g); b = SoftShoulder(b);
            }
            r = Clamp01(r); g = Clamp01(g); b = Clamp01(b);
            // 8-bit output dither (interleaved gradient noise, Jimenez 2014, +-0.5 LSB): the bevel
            // gradient is very gentle (a few dozen levels over a wide ring) and without dither the
            // rounding turned it into visible contour steps ("色阶").
            float dn = 0.0f;
            if (edgeModel || field) {
                float n0 = 0.06711056f * (float)x + 0.00583715f * (float)y;
                n0 = n0 - floorf(n0);
                float n1 = 52.9829189f * n0;
                n1 = n1 - floorf(n1);
                dn = n1 - 0.5f;
            }
            BYTE* q = &out[i * 4];
            q[0] = (BYTE)ClampF(b * m * 255.0f + 0.5f + dn, 0.0f, 255.0f);
            q[1] = (BYTE)ClampF(g * m * 255.0f + 0.5f + dn, 0.0f, 255.0f);
            q[2] = (BYTE)ClampF(r * m * 255.0f + 0.5f + dn, 0.0f, 255.0f);
            q[3] = (BYTE)(m * 255.0f + 0.5f);
        }
    }
    });

    // Punch the cut-outs (submit ring + arrow) straight out of the baked glass: those pixels become
    // fully transparent, so whatever is drawn underneath (the real wallpaper) shows through.
    if (cutMask && cutMask->size() >= (size_t)rw * rh) {
        HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
        for (int y = yBegin; y < yEnd; ++y)
        for (int x = 0; x < rw; ++x) {
            size_t i = (size_t)y * rw + x;
            float k = 1.0f - Clamp01((*cutMask)[i]);
            if (k >= 0.999f) continue;
            BYTE* q = &out[i * 4];
            q[0] = (BYTE)(q[0] * k + 0.5f);
            q[1] = (BYTE)(q[1] * k + 0.5f);
            q[2] = (BYTE)(q[2] * k + 0.5f);
            q[3] = (BYTE)(q[3] * k + 0.5f);
        }
        });
    }

    // Upload straight from the BGRA buffer: going through a WIC bitmap + CreateBitmapFromWicBitmap
    // cost ~9 ms per rebuild (measured), a direct device-context CreateBitmap does not.
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> baked;
    {
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        HRESULT hr = gv.dc->CreateBitmap(D2D1::SizeU((UINT32)rw, (UINT32)rh), out.data(), (UINT32)rw * 4, &bp, &baked);
        if (FAILED(hr) || !baked) return false;
    }
    outGlass = baked;

    // ---- 5) rim highlight layer (bright side only) ---------------------------------------------
    // Drawn over the body as its own bitmap. For sub-pixel rim widths it is rasterised at SS x SS
    // and sampled down to the same device rect, which is what makes a 0.x px white rim smooth
    // instead of jagged.
    outRim.Reset();
    if (rimOn) {
        float rimK = (float)f_rim_light / 100.0f;
        float baseK = (float)f_rim_base / 100.0f, specK = (float)f_rim_spec / 100.0f;
        // The layer is at device-pixel resolution; the ring coverage comes from the SS mask above
        // (box-averaged to 1x = analytic-style coverage AA for a sub-pixel line).
        int ow = rw, oh = rh;
        std::vector<float> alphaL((size_t)ow * oh, 0.0f);
        HostGlassItems(oh, 8, [&](int yBegin, int yEnd) {
        for (int y = yBegin; y < yEnd; ++y) {
            for (int x = 0; x < ow; ++x) {
                size_t i = (size_t)y * rw + x;
                int xl = x > 0 ? x - 1 : 0, xr = x < rw - 1 ? x + 1 : rw - 1;
                int yu = y > 0 ? y - 1 : 0, yd = y < rh - 1 ? y + 1 : rh - 1;
                float gx = (bm[(size_t)y * rw + xr] - bm[(size_t)y * rw + xl]) * 0.5f;
                float gy = (bm[(size_t)yd * rw + x] - bm[(size_t)yu * rw + x]) * 0.5f;
                float glen = sqrtf(gx * gx + gy * gy);
                float nx = glen > 1e-6f ? gx / glen : 0.0f, ny = glen > 1e-6f ? gy / glen : 0.0f;
                float lit = nx * 0.55f + ny * 0.83f;
                if (lit <= 0.0f) continue;
                float m = rimSS.empty() ? rimField[i] : rimField1x[i];
                // sub-pixel rims: keep the peak below saturation so the per-pixel coverage (the
                // anti-aliasing) survives as a brightness gradient instead of clipping to a hard
                // white stair-step line
                float soft = rimSS.empty() ? 1.0f : 0.55f;
                float a = m * soft * rimK * (baseK + specK * lit);
                if (cutMask && cutMask->size() > i) a *= 1.0f - Clamp01((*cutMask)[i]);
                alphaL[i] = Clamp01(a);
            }
        }
        });
        Microsoft::WRL::ComPtr<IWICBitmap> wrim;
        if (SUCCEEDED(g_wic.f->CreateBitmap((UINT)ow, (UINT)oh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wrim)) && wrim) {
            Microsoft::WRL::ComPtr<IWICBitmapLock> lk2;
            WICRect rc2 = {0, 0, ow, oh};
            if (SUCCEEDED(wrim->Lock(&rc2, WICBitmapLockWrite, &lk2)) && lk2) {
                UINT st2 = 0, cb2 = 0;
                BYTE* p2 = nullptr;
                lk2->GetStride(&st2);
                lk2->GetDataPointer(&cb2, &p2);
                if (p2) {
                    HostGlassItems(oh, 8, [&](int yyBegin, int yyEnd) {
                    for (int yy = yyBegin; yy < yyEnd; ++yy) {
                        BYTE* row = p2 + (size_t)yy * st2;
                        for (int xx = 0; xx < ow; ++xx) {
                            float a = alphaL[(size_t)yy * ow + xx];
                            BYTE* q = row + (size_t)xx * 4;
                            q[0] = (BYTE)(a * 0.97f * 255.0f + 0.5f);
                            q[1] = (BYTE)(a * 0.99f * 255.0f + 0.5f);
                            q[2] = (BYTE)(a * 255.0f + 0.5f);
                            q[3] = (BYTE)(a * 255.0f + 0.5f);
                        }
                    }
                    });
                }
            }
            lk2.Reset();   // must release the WIC lock first, CreateBitmapFromWicBitmap fails on a locked bitmap
            }
    }
    if (gcHit) {   // hand the cached buffers back (O(1) swaps again)
        bm.swap(gcfBm); gdist.swap(gcfGdist); wloc.swap(gcfWloc);
        rimField.swap(gcfRimField); rimSS.swap(gcfRimSS); rimField1x.swap(gcfRimField1x);
    }
    return true;
}

// Liquid-Glass password field: the same optics as the clock glass, but the alpha mask is the rounded
// pill of the input field instead of glyphs. Re-baked every paint for dynamic wallpapers, cached for
// still ones (key covers size / glass knobs / theme / dim).
bool LockWindow::BuildFieldGlass(bool showArrow, float shakeDx) {
    if (!g_wic.f || !gv.dc) return false;
    // Polarity: auto_invert on -> AUTO (prefer dark glass, light only when dark would be unreadable);
    // otherwise the explicit theme_field (1 = dark, 0 = light). Part of the cache key.
    const int fieldPol = g_cfg.auto_invert ? 0 : (g_cfg.theme_field == 1 ? 1 : 2);
    wchar_t kb[320];
    swprintf_s(kb, L"|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d",
               w, h, (int)(s * 100.0f + 0.5f),
               g_cfg.fg_blur, g_cfg.fg_refract, g_cfg.fg_bend, g_cfg.fg_dispersion, g_cfg.fg_height,
               g_cfg.fg_rim, g_cfg.fg_tint, g_cfg.fg_tint_dark, g_cfg.fg_lift, g_cfg.fg_bias, g_cfg.fg_dark,
               g_cfg.fg_rim_light, g_cfg.fg_rim_base, g_cfg.fg_rim_spec, g_cfg.fg_rim_dark,
               g_cfg.fg_glare, g_cfg.fg_top, fieldPol, g_cfg.dim,
               g_cfg.fgd_dim, g_cfg.fgd_rim, g_cfg.fgd_rim_soft, g_cfg.fgd_rim_sat, g_cfg.fg_edge);
    const int shakeOffset = (int)lroundf(shakeDx);
    std::wstring key = g_cfg.bg_mode + kb + L"|dx" + std::to_wstring(shakeOffset);
    Microsoft::WRL::ComPtr<ID2D1Bitmap1>& dstGlass = showArrow ? fieldArrowGlass : fieldGlass;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1>& dstRim = showArrow ? fieldArrowRim : fieldRim;
    std::wstring& dstKey = showArrow ? fieldArrowGlassKey : fieldGlassKey;
    bool& dstDark = showArrow ? fieldArrowGlassDark : fieldGlassDark;
    ULONGLONG& dstLastBake = showArrow ? lastFieldArrowBake : lastFieldBake;
    const ULONGLONG tNow = GetTickCount64();
    const bool sameKey = dstGlass && key == dstKey;
    if (!video && !scene && sameKey) return true;
    if ((video || scene) && sameKey) {
        // One clock date, one field bake and its occasional arrow warm-up all share the same
        // serialised ticket window. Never let two of them run back-to-back in one paint tick.
        if ((!g_state.error && tNow - lastInputTick < 260) ||
            (lastGlassBakeAny && tNow - lastGlassBakeAny < 12)) return true;
        const ULONGLONG ownCadence = (std::max)((ULONGLONG)g_cfg.glass_refresh_ms,
                                                showArrow ? (ULONGLONG)400 : (ULONGLONG)33);
        if (tNow - dstLastBake < ownCadence) {
            if (!showArrow && shakeOffset == 0) {
                const bool needArrow = !fieldArrowGlass || fieldArrowGlassKey != key ||
                                       tNow - lastFieldArrowBake >= 400;
                if (needArrow) BuildFieldGlass(true);
            }
            return true;
        }
    }

    float fw = 204.0f * s, fh = 31.0f * s;
    int rw = (int)ceilf(fw), rh = (int)ceilf(fh);
    int x0 = (int)floorf(w * 0.5f - rw * 0.5f) + shakeOffset;
    int y0 = (int)floorf(h * 0.895f - rh * 0.5f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 + rw > w) rw = w - x0;
    if (y0 + rh > h) rh = h - y0;
    if (rw < 8 || rh < 8) return false;

    // ---- 1) pill alpha mask: antialiased rounded rectangle rendered into a WIC bitmap -----------
    Microsoft::WRL::ComPtr<IWICBitmap> wic;
    if (FAILED(g_wic.f->CreateBitmap((UINT)rw, (UINT)rh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wic)) || !wic)
        return false;
    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(g_gfx.factory->CreateWicBitmapRenderTarget(wic.Get(), rtp, &rt)) || !rt) return false;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> wb;
    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &wb);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, (float)rw, (float)rh), (float)rh * 0.5f, (float)rh * 0.5f), wb.Get());
    rt->EndDraw();
    std::vector<BYTE> px;
    UINT stride = 0;
    ReadWicBgra(wic.Get(), rw, rh, px, &stride);
    if (px.empty()) return false;
    std::vector<float> mask((size_t)rw * rh);
    for (int y = 0; y < rh; ++y)
        for (int x = 0; x < rw; ++x)
            mask[(size_t)y * rw + x] = px[(size_t)y * stride + x * 4 + 3] / 255.0f;

    // ---- 1b) cut-out mask for the submit button -------------------------------------------------
    // The ring and the arrow are knocked straight out of the glass bitmap (alpha -> 0), so the
    // real wallpaper behind the pill shows through them instead of a painted white icon.
    std::vector<float> cut;
    if (showArrow) {
        Microsoft::WRL::ComPtr<IWICBitmap> wh;
        if (SUCCEEDED(g_wic.f->CreateBitmap((UINT)rw, (UINT)rh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wh)) && wh) {
            Microsoft::WRL::ComPtr<ID2D1RenderTarget> rth;
            if (SUCCEEDED(g_gfx.factory->CreateWicBitmapRenderTarget(wh.Get(), rtp, &rth)) && rth) {
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hb;
                rth->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &hb);
                rth->BeginDraw();
                rth->Clear(D2D1::ColorF(0, 0, 0, 0));
                float fh2 = 31.0f * s;
                float brh = fh2 * 0.5f - 5.0f * s;
                float bxh = (float)rw - fh2 * 0.5f, cyh = (float)rh * 0.5f;
                rth->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(bxh, cyh), brh, brh), hb.Get(), 1.7f * s, roundStroke.Get());
                float k = brh * 1.15f;
                rth->DrawLine(D2D1::Point2F(bxh - 0.42f * k, cyh), D2D1::Point2F(bxh + 0.42f * k, cyh), hb.Get(), 1.7f * s, roundStroke.Get());
                rth->DrawLine(D2D1::Point2F(bxh + 0.08f * k, cyh - 0.32f * k), D2D1::Point2F(bxh + 0.42f * k, cyh), hb.Get(), 1.7f * s, roundStroke.Get());
                rth->DrawLine(D2D1::Point2F(bxh + 0.08f * k, cyh + 0.32f * k), D2D1::Point2F(bxh + 0.42f * k, cyh), hb.Get(), 1.7f * s, roundStroke.Get());
                rth->EndDraw();
                std::vector<BYTE> hp;
                UINT hs = 0;
                ReadWicBgra(wh.Get(), rw, rh, hp, &hs);
                if (!hp.empty()) {
                    cut.assign((size_t)rw * rh, 0.0f);
                    for (int y = 0; y < rh; ++y)
                        for (int x = 0; x < rw; ++x)
                            cut[(size_t)y * rw + x] = hp[(size_t)y * hs + x * 4 + 3] / 255.0f;
                }
            }
        }
    }

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> glassOut, rimOut;
    bool fd = false;
    if (!BakeGlassSurface(mask, x0, y0, rw, rh, 1.0f, (float)rh * 0.9f, nullptr, 0.0f, glassOut, rimOut,
                          fieldPol == 0 ? -3.0f : (fieldPol == 1 ? -1.0f : 999.0f), &fd, true,
                          cut.empty() ? nullptr : &cut)) return false;   // explicit colour mode for the field
    dstDark = fd;
    dstGlass = glassOut;
    dstRim = rimOut;
    dstKey = key;
    fieldGlassRect = D2D1::RectF((float)x0, (float)y0, (float)(x0 + rw), (float)(y0 + rh));
    dstLastBake = GetTickCount64();
    lastGlassBakeAny = dstLastBake;
    if (!showArrow && !video && !scene && shakeOffset == 0 &&
        (!fieldArrowGlass || fieldArrowGlassKey != key)) {
        // Still images never need a second refresh: warm the submit-arrow cut-out once, right
        // after the normal pill. Live wallpapers warm theirs on a later, staggered cache hit.
        BuildFieldGlass(true);
    }
    return true;
}

// Frosted-glass date line: the date glyphs mask a strongly gaussian-blurred copy of the wallpaper
// behind them (same clear-glass colour treatment as the clock: lifted, slightly milky, top-lit).
// Re-baked on every paint while a dynamic wallpaper is playing so the blur follows the picture.
bool LockWindow::BuildDateGlass(const std::wstring& date) {
    if (!g_wic.f || !fmtDate || !gv.dc || date.empty()) return false;
    wchar_t kb[256];
    swprintf_s(kb, L"|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d",
               (int)(g_cfg.clock_scale * 100.0 + 0.5), w, h,
               g_cfg.glass_blur, g_cfg.glass_tint, g_cfg.glass_tint_dark, g_cfg.glass_lift, g_cfg.glass_bias, g_cfg.glass_dark,
               g_cfg.glass_glare, g_cfg.glass_top, g_cfg.dim, g_cfg.auto_invert ? 3 : g_cfg.theme_text);
    std::wstring key = date + kb;
    key += L"|" + std::to_wstring(g_cfg.date_blur) + L"|" + std::to_wstring(g_cfg.date_white_mask);
    if (!video && !scene && dateGlass && key == dateGlassKey) return true;
    if ((video || scene) && dateGlass) {
        const ULONGLONG tNow = GetTickCount64();
        if (tNow - lastInputTick < 260) return true;
        if (lastGlassBakeAny && tNow - lastGlassBakeAny < 12) return true;
        const ULONGLONG cadence = (std::max)((ULONGLONG)g_cfg.glass_refresh_ms, (ULONGLONG)67);
        if (key == dateGlassKey && tNow - lastDateBake < cadence) return true;
    }

    float cs = s * (float)g_cfg.clock_scale;
    if (cs < 0.2f) cs = 0.2f;
    float fontSize = 27.0f * cs;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> probe;
    if (FAILED(g_gfx.dwrite->CreateTextLayout(date.c_str(), (UINT32)date.size(), fmtDate.Get(), 4096.0f, 4096.0f, &probe)) || !probe)
        return false;
    DWRITE_TEXT_METRICS mm{};
    probe->GetMetrics(&mm);
    // The date has its own Gaussian blur, independent of the clock's liquid-glass backdrop.
    // Unlike the old fixed frost, zero really means an unblurred wallpaper sample.
    float sigma = (float)g_cfg.date_blur * s * (float)g_cfg.clock_scale;
    if (sigma > 96.0f) sigma = 96.0f;
    float padX = 12.0f * s + sigma * 2.2f, padY = 8.0f * s + sigma * 2.2f;
    int halfW = (int)ceilf(mm.width * 0.5f + padX);
    int halfH = (int)ceilf(mm.height * 0.5f + padY);
    int x0 = (int)floorf(w * 0.5f) - halfW, y0 = (int)floorf(h * 0.106f) - halfH;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    int rw = halfW * 2, rh = halfH * 2;
    if (x0 + rw > w) rw = w - x0;
    if (y0 + rh > h) rh = h - y0;
    if (rw < 8 || rh < 8) return false;

    // ---- 1) glyph alpha mask ------------------------------------------------------------------
    Microsoft::WRL::ComPtr<IWICBitmap> wic;
    if (FAILED(g_wic.f->CreateBitmap((UINT)rw, (UINT)rh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wic)) || !wic)
        return false;
    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(g_gfx.factory->CreateWicBitmapRenderTarget(wic.Get(), rtp, &rt)) || !rt) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_gfx.dwrite->CreateTextLayout(date.c_str(), (UINT32)date.size(), fmtDate.Get(), (float)rw, (float)rh, &lay)) || !lay)
        return false;
    lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> wb;
    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &wb);
    rt->DrawTextLayout(D2D1::Point2F(0, 0), lay.Get(), wb.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
    rt->EndDraw();
    std::vector<BYTE> px;
    UINT stride = 0;
    ReadWicBgra(wic.Get(), rw, rh, px, &stride);
    if (px.empty()) return false;
    std::vector<float> mask((size_t)rw * rh);
    for (int y = 0; y < rh; ++y)
        for (int x = 0; x < rw; ++x)
            mask[(size_t)y * rw + x] = px[(size_t)y * stride + x * 4 + 3] / 255.0f;

    // ---- 2) the blurred wallpaper behind the date ------------------------------------------------
    std::vector<float> bg((size_t)rw * rh * 3, 0.0f);
    if (g_cfg.bg_mode == L"color") {
        float r = 0.12f, g = 0.15f, b = 0.19f;
        ParseHexColor(g_cfg.color, r, g, b);
        for (size_t i = 0; i < (size_t)rw * rh; ++i) { bg[i * 3] = r; bg[i * 3 + 1] = g; bg[i * 3 + 2] = b; }
    } else {
        auto sampleSrc = [&](IWICBitmapSource* src) -> bool {
            if (!src) return false;
            WICRect wrt = {x0, y0, rw, rh};
            UINT bs = (UINT)rw * 4;
            std::vector<BYTE> bp((size_t)rw * rh * 4, 0);
            if (FAILED(src->CopyPixels(&wrt, bs, (UINT)bp.size(), bp.data()))) return false;
            float dimK = 1.0f - g_cfg.dim / 100.0f;
            if (dimK < 0) dimK = 0;
            HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
            for (int y = yBegin; y < yEnd; ++y)
                for (int x = 0; x < rw; ++x) {
                    const BYTE* q = &bp[((size_t)y * rw + x) * 4];
                    size_t o = ((size_t)y * rw + x) * 3;
                    bg[o + 0] = q[2] / 255.0f * dimK;
                    bg[o + 1] = q[1] / 255.0f * dimK;
                    bg[o + 2] = q[0] / 255.0f * dimK;
                }
            });
            return true;
        };
        bool filled = false;
        if (video || scene) {
            std::vector<BYTE> reg;
            bool got = video ? video->CopyFrameRegion(x0, y0, rw, rh, w, h, reg)
                             : scene->CopyFrameRegion(x0, y0, rw, rh, w, h, reg);
            if (got && reg.size() >= (size_t)rw * rh * 4) {
                float dimK = 1.0f - g_cfg.dim / 100.0f;
                if (dimK < 0) dimK = 0;
                HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
                    for (size_t i = (size_t)yBegin * rw; i < (size_t)yEnd * rw; ++i) {
                        const BYTE* q = &reg[i * 4];
                        bg[i * 3 + 0] = q[2] / 255.0f * dimK;
                        bg[i * 3 + 1] = q[1] / 255.0f * dimK;
                        bg[i * 3 + 2] = q[0] / 255.0f * dimK;
                    }
                });
                filled = true;
            }
        }
        if (!filled) {
            // The date glass must read the displayed still too: on first boot that is the dynamic
            // wallpaper's native HD snapshot, not a freshly resolved catalogue preview image.
            if (bgStillSource) {
                sampleSrc(bgStillSource.Get());
            } else {
                std::wstring bp = ResolveBackgroundImage(monIndex, w, h);
                if (!bp.empty()) {
                    auto src = (bgFit && !video && !scene) ? g_wic.LoadFit(bp, w, h) : g_wic.LoadCover(bp, w, h);
                    sampleSrc(src.Get());
                }
            }
        }
    }
    std::vector<float> plane((size_t)rw * rh);
    std::vector<float> bl((size_t)rw * rh * 3, 0.0f);
    for (int ch = 0; ch < 3; ++ch) {
        for (size_t i = 0; i < plane.size(); ++i) plane[i] = bg[i * 3 + ch];
        BlurField(plane, rw, rh, sigma);
        for (size_t i = 0; i < plane.size(); ++i) bl[i * 3 + ch] = plane[i];
    }
    // colour mode for the date text: auto (WCAG contrast of both glass candidates) or fixed by theme_text
    bool darkGlass = (g_cfg.theme_text == 1);
    if (g_cfg.auto_invert) {
        double sr = 0, sg = 0, sb = 0; long cnt = 0;
        for (size_t i = 0; i < mask.size(); ++i) if (mask[i] > 0.5f) { sr += bl[i * 3]; sg += bl[i * 3 + 1]; sb += bl[i * 3 + 2]; ++cnt; }
        float mr = cnt ? (float)(sr / cnt) : 0.5f, mg = cnt ? (float)(sg / cnt) : 0.5f, mb = cnt ? (float)(sb / cnt) : 0.5f;
        darkGlass = AutoGlassDark(mr, mg, mb, g_cfg.glass_lift, g_cfg.glass_bias, g_cfg.glass_tint, g_cfg.glass_tint_dark, g_cfg.glass_dark);
    }

    // ---- 3) composite ---------------------------------------------------------------------------
    std::vector<BYTE> out((size_t)rw * rh * 4, 0);
    // Loop-invariant constants hoisted out of the per-pixel loop (powf per pixel was costly).
    const float liftK = (float)g_cfg.glass_lift / 100.0f, liftB = (float)g_cfg.glass_bias / 100.0f;
    const float tint0 = (float)g_cfg.glass_tint / 100.0f, tintD = (float)g_cfg.glass_tint_dark / 100.0f;
    const float glareK = (float)g_cfg.glass_glare / 100.0f, topK = (float)g_cfg.glass_top / 100.0f;
    const float dateWhiteK = Clamp01((float)g_cfg.date_white_mask / 100.0f);
    float darkK = 0.0f, darkDk = 0.0f, darkLiftB = 0.0f;
    if (darkGlass) {
        darkK = liftK > 0.05f ? powf(1.0f / liftK, 1.5f) : 0.0f;
        darkDk = Clamp01((float)g_cfg.glass_dark / 100.0f);   // dark-glass opacity: 100 = full darkening, lower = more see-through
        darkK = 1.0f - darkDk * (1.0f - darkK);
        darkLiftB = liftB * darkDk;
    }
    HostGlassItems(rh, 8, [&](int yBegin, int yEnd) {
    for (int y = yBegin; y < yEnd; ++y) {
        const float topRow = Clamp01(0.28f - (((float)y / (float)rh) - 0.5f) * 1.15f) * topK;
        const float v = ((float)y - rh * 0.5f) / fontSize;
        for (int x = 0; x < rw; ++x) {
            size_t i = (size_t)y * rw + x;
            float m = mask[i];
            if (m <= 0.002f) continue;
            float cr = bl[i * 3], cg = bl[i * 3 + 1], cb = bl[i * 3 + 2];
            float lum = 0.30f * cr + 0.59f * cg + 0.11f * cb;
            float tint = tint0 + tintD * Clamp01((0.30f - lum) * 2.2f);
            float r, g, b;
            if (darkGlass) {
                float lr = cr * darkK - darkLiftB, lg = cg * darkK - darkLiftB, lb = cb * darkK - darkLiftB;
                float ink = Clamp01(tint) * darkDk;
                r = lr * (1.0f - ink) + 0.050f * ink;
                g = lg * (1.0f - ink) + 0.055f * ink;
                b = lb * (1.0f - ink) + 0.070f * ink;
            } else {
                float lr = cr * liftK + liftB, lg = cg * liftK + liftB, lb = cb * liftK + liftB;
                r = lr * (1.0f - tint) + 1.000f * tint;
                g = lg * (1.0f - tint) + 0.995f * tint;
                b = lb * (1.0f - tint) + 0.985f * tint;
                // The date reads a touch brighter/whiter in light mode: pull the glass glyph colour
                // a little further toward white (only on the date; the clock keeps its own mix).
                const float kDateWhite = 0.20f;
                r = r * (1.0f - kDateWhite) + 1.000f * kDateWhite;
                g = g * (1.0f - kDateWhite) + 1.000f * kDateWhite;
                b = b * (1.0f - kDateWhite) + 1.000f * kDateWhite;
            }
            if (glareK > 0.0f) {
                float u = ((float)x - rw * 0.5f) / fontSize;
                float bd = (u * 0.62f + v * 0.78f + 0.05f) / 0.085f;
                float glare = expf(-bd * bd) * m * glareK;
                r += glare; g += glare; b += glare;
            }
            float topLight = topRow * m;
            r += topLight; g += topLight; b += topLight;
            if (dateWhiteK > 0.0f) {
                // Extra pure-white veil on top of the date's original colour (both light and dark glass).
                r = r * (1.0f - dateWhiteK) + dateWhiteK;
                g = g * (1.0f - dateWhiteK) + dateWhiteK;
                b = b * (1.0f - dateWhiteK) + dateWhiteK;
            }
            r = Clamp01(r); g = Clamp01(g); b = Clamp01(b);
            BYTE* q = &out[i * 4];
            q[0] = (BYTE)(b * m * 255.0f + 0.5f);
            q[1] = (BYTE)(g * m * 255.0f + 0.5f);
            q[2] = (BYTE)(r * m * 255.0f + 0.5f);
            q[3] = (BYTE)(m * 255.0f + 0.5f);
        }
    }
    });
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> baked;
    {
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        HRESULT hr = gv.dc->CreateBitmap(D2D1::SizeU((UINT32)rw, (UINT32)rh), out.data(), (UINT32)rw * 4, &bp, &baked);
        if (FAILED(hr) || !baked) return false;
    }
    dateGlass = baked;
    dateGlassKey = key;
    dateGlassRect = D2D1::RectF((float)x0, (float)y0, (float)(x0 + rw), (float)(y0 + rh));
    lastDateBake = GetTickCount64();
    lastGlassBakeAny = lastDateBake;
    return true;
}

static void DrawClock(LockWindow* lw, ID2D1DeviceContext* dc) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    float w = (float)lw->w, h = (float)lw->h;
    float cx = w * 0.5f;
    if (g_cfg.show_date && lw->fmtDate) {
        std::wstring date = FormatDateAuto(g_cfg.date_format, st, g_lang);
        bool dateDrawn = false;
        bool dateOk = g_cfg.clock_glass && lw->BuildDateGlass(date);
        if (dateOk) {
            dc->DrawBitmap(lw->dateGlass.Get(), lw->dateGlassRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            dateDrawn = true;
        }
        if (!dateDrawn) {
            lw->white->SetColor(Ink(lw->darkInk, 0.90f));
            DrawTextAt(dc, lw->fmtDate.Get(), date, cx, h * 0.106f, lw->white.Get());
        }
    }
    if (g_cfg.show_time && lw->fmtClock) {
        std::wstring tm = FormatTimePattern(st.wHour, st.wMinute, g_cfg.show_seconds ? (int)st.wSecond : -1, g_cfg.time_24h, g_lang);
        bool glassDrawn = false;
        bool glassOk = g_cfg.clock_glass && lw->BuildClockGlass(tm);
        if (glassOk) {
            dc->DrawBitmap(lw->clockGlass.Get(), lw->clockGlassRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            if (lw->clockRim)
                dc->DrawBitmap(lw->clockRim.Get(), lw->clockGlassRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            glassDrawn = true;
        }
        if (!glassDrawn) {
            lw->white->SetColor(Ink(g_cfg.auto_invert ? lw->darkInk : (g_cfg.theme_clock == 1), 0.98f));
            DrawTextAt(dc, lw->fmtClock.Get(), tm, cx, h * 0.190f, lw->white.Get());
        }
    }
}

// macOS-style login progress bar, drawn in place of the password field once the credential has
// been submitted (indeterminate while verifying) and while the session is being opened.
static void DrawProgressBar(LockWindow* lw, ID2D1DeviceContext* dc, float cx, float cy, float bw, ULONGLONG now, float opacity = 1.0f) {
    const LockState& S = g_state;
    if (opacity < 1.0f) {
        D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters();
        lp.opacity = opacity;
        dc->PushLayer(lp, nullptr);
    }
    float bh = 5.0f * lw->s;
    D2D1_RECT_F track = D2D1::RectF(cx - bw / 2, cy - bh / 2, cx + bw / 2, cy + bh / 2);
    lw->white->SetColor(Ink(lw->darkInk, 0.26f));
    dc->FillRoundedRectangle(D2D1::RoundedRect(track, bh / 2, bh / 2), lw->white.Get());
    if (S.accepted || S.verified) {
        // The bar advances while Windows verifies and opens the session, but it never reaches
        // 100% on a timer. It approaches the end asymptotically and the final fill is anchored
        // to the real desktop becoming visible with its shell ready (g_loginReadyTick).
        ULONGLONG fillStart = S.verified ? S.verifiedTick : S.acceptedTick;
        float t = (float)(now - fillStart) / 1000.0f;
        if (t < 0) t = 0;
        float p;
        if (!g_bootStatic) {
            // Normal lock / unlock: independent of desktop readiness. Same fast ease-out as before.
            p = t / 1.25f;
            if (p > 1.0f) p = 1.0f;
            p = 1.0f - (1.0f - p) * (1.0f - p);
        } else {
            // First boot logon only. There is no fixed total duration: the ending is driven by
            // the actual Windows hand-over. The smooth approach keeps the bar moving while
            // Windows prepares the profile; the short final fill coincides with the reveal fade.
            p = 0.94f * (1.0f - expf(-t / 2.8f));
            if (g_loginReadyTick) {
                float u = (float)(now - g_loginReadyTick) / 140.0f;
                if (u < 0.0f) u = 0.0f;
                if (u > 1.0f) u = 1.0f;
                float e = u * u * (3.0f - 2.0f * u);
                p = p + (1.0f - p) * e;
            }
        }
        if (p < 0.025f) p = 0.025f;
        float fillW = bw * p;
        if (fillW < bh) fillW = bh;
        D2D1_RECT_F fill = D2D1::RectF(cx - bw / 2, cy - bh / 2, cx - bw / 2 + fillW, cy + bh / 2);
        lw->white->SetColor(Ink(lw->darkInk, 0.97f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(fill, bh / 2, bh / 2), lw->white.Get());
    } else {
        float cyc = fmodf((float)(now - S.submitTick) / 1300.0f, 1.0f);
        if (cyc < 0) cyc = 0;
        float e = cyc < 0.5f ? 2.0f * cyc * cyc : 1.0f - powf(-2.0f * cyc + 2.0f, 2.0f) / 2.0f;
        float segW = bw * 0.32f;
        float x = cx - bw / 2 + e * (bw - segW);
        D2D1_RECT_F seg = D2D1::RectF(x, cy - bh / 2, x + segW, cy + bh / 2);
        lw->white->SetColor(Ink(lw->darkInk, 0.92f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(seg, bh / 2, bh / 2), lw->white.Get());
    }
    if (opacity < 1.0f) dc->PopLayer();
}

static void DrawLogin(LockWindow* lw, ID2D1DeviceContext* dc, ULONGLONG now) {
    const LockState& S = g_state;
    float w = (float)lw->w, h = (float)lw->h, s = lw->s;
    float cx = w * 0.5f;

    // password field geometry (smaller field); the avatar sits right on top of the field
    float fw = 204.0f * s, fh = 31.0f * s;
    float fcy = h * 0.895f;

    // ---- password-field glass state + ink polarity (also used by the user name) -------------
    float verT = 0.0f;
    if (S.accepted) verT = 1.0f;
    else if (S.submitting) {
        float t = (float)(now - S.submitTick) / 260.0f;
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        verT = t * t * (3.0f - 2.0f * t);
    }
    size_t n = S.password.size();
    bool showSubmit = n > 0 && !S.accepted && (!S.submitting || verT > 0.0f);
    float errT = (float)(now - S.errorTick) / 1000.0f;
    float shake = 0.0f;
    if (S.error && errT < 0.55f) shake = 10.0f * s * sinf(errT * 42.0f) * (1.0f - errT / 0.55f);
    // Snap the whole pill (glass, rim, dots and hit target) to the same whole-pixel offset.  The
    // glass must be re-baked there: merely translating the old bitmap would move the wallpaper
    // pixels baked inside it too, so they would not match the live background under the shake.
    const float fieldDx = roundf(shake);
    bool fieldGlassOk = g_cfg.clock_glass && lw->BuildFieldGlass(showSubmit, fieldDx);
    // Same ink polarity as the field contents: white ink on the dark glass, dark ink on light glass.
    bool inkDark = lw->darkInk;
    if (fieldGlassOk) inkDark = !(showSubmit ? lw->fieldArrowGlassDark : lw->fieldGlassDark);

    // ---- avatar / user name ----------------------------------------------------------------
    float avatarD = 60.0f * s;
    std::wstring name = g_displayUser;
    bool showName = g_cfg.show_user && !name.empty() && lw->fmtUser;
    // Vertical rhythm with the user name shown (macOS reference): avatar -> name -> field.
    // name centre: 33*s above the field top (glyph bottom ~26*s above it, 0.85 field heights);
    // avatar bottom: 85*s above the field top (name top ~45*s below the avatar bottom).
    // Without the name the old tight 15*s gap stays.
    float avatarCy = fcy - fh / 2.0f - avatarD / 2.0f - (showName ? 64.0f * s : 15.0f * s);
    if (g_cfg.show_avatar) {
        D2D1_POINT_2F c = D2D1::Point2F(cx, avatarCy);
        if (lw->avatarBitmap) {
            Microsoft::WRL::ComPtr<ID2D1EllipseGeometry> eg;
            g_gfx.factory->CreateEllipseGeometry(D2D1::Ellipse(c, avatarD / 2, avatarD / 2), &eg);
            if (eg) {
                dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), eg.Get()), nullptr);
                dc->DrawBitmap(lw->avatarBitmap.Get(),
                               D2D1::RectF(cx - avatarD / 2, avatarCy - avatarD / 2, cx + avatarD / 2, avatarCy + avatarD / 2),
                               1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                dc->PopLayer();
            }
        } else {
            lw->white->SetColor(Ink(lw->darkInk, 0.22f));
            dc->FillEllipse(D2D1::Ellipse(c, avatarD / 2, avatarD / 2), lw->white.Get());
            std::wstring initial = L"";
            if (!name.empty()) {
                initial = name.substr(0, 1);
                CharUpperBuffW(initial.data(), 1);
            } else {
                initial = L"U";
            }
            lw->white->SetColor(Ink(lw->darkInk, 0.92f));
            DrawTextAt(dc, lw->fmtInitial.Get(), initial, cx, avatarCy, lw->white.Get());
        }
        lw->white->SetColor(Ink(lw->darkInk, 0.28f));
        dc->DrawEllipse(D2D1::Ellipse(c, avatarD / 2, avatarD / 2), lw->white.Get(), 1.3f * s);
    }
    if (showName) {
        lw->white->SetColor(Ink(inkDark, 0.96f));   // follows the field glass polarity (white on dark glass)
        DrawTextAt(dc, lw->fmtUser.Get(), name, cx, fcy - fh / 2.0f - 33.0f * s, lw->white.Get());
    }

    // ---- password field -----------------------------------------------------------------

    // ---- verifying / signing in -------------------------------------------------------------
    // Cross-fade the swap: the glass pill (with its hint) fades out while the progress bar fades
    // in (smoothstep over 260 ms). verT: 0 = ordinary password field, 1 = progress bar only.
    if (verT >= 1.0f) {
        lw->hasSubmitHit = false;
        lw->hasPowerNormal = false;
        lw->hasPowerArmed = false;
        lw->hasPowerIcon = false;
        lw->hasTunerHit = false;
        DrawProgressBar(lw, dc, cx, fcy, fw, now, 1.0f);
        return;
    }
    if (verT > 0.0f) {
        D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters();
        lp.opacity = 1.0f - verT;
        dc->PushLayer(lp, nullptr);
    }
    float fcx = cx + fieldDx;
    D2D1_RECT_F fr = D2D1::RectF(fcx - fw / 2, fcy - fh / 2, fcx + fw / 2, fcy + fh / 2);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(fr, fh / 2, fh / 2);

    // Liquid-Glass password field: the same optics as the clock glass (frosted, Snell-refracted
    // wallpaper, tint, top light, optional rim) with the rounded pill itself as the alpha mask.
    if (fieldGlassOk) {
        D2D1_RECT_F dr = lw->fieldGlassRect;
        ID2D1Bitmap1* fieldBmp = showSubmit ? lw->fieldArrowGlass.Get() : lw->fieldGlass.Get();
        ID2D1Bitmap1* fieldRimBmp = showSubmit ? lw->fieldArrowRim.Get() : lw->fieldRim.Get();
        dc->DrawBitmap(fieldBmp, dr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        if (fieldRimBmp)
            dc->DrawBitmap(fieldRimBmp, dr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        // fallback: the old frosted-glass field (strongly blurred wallpaper clipped to the pill)
        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> fieldGeo;
        g_gfx.factory->CreateRoundedRectangleGeometry(rr, &fieldGeo);
        if (lw->fieldBlur && fieldGeo) {
            dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), fieldGeo.Get()), nullptr);
            dc->DrawImage(lw->fieldBlur.Get(), D2D1::Point2F(0, 0));
            dc->PopLayer();
            if (lw->darkInk) {
                lw->white->SetColor(ColWhite(S.error ? 0.42f : 0.32f));
                dc->FillRoundedRectangle(rr, lw->white.Get());
            } else {
                lw->black->SetColor(ColBlack(S.error ? 0.22f : 0.14f));
                dc->FillRoundedRectangle(rr, lw->black.Get());
            }
        } else {
            // solid colour background or no bitmap: soft translucent fill (still no border)
            if (lw->darkInk) {
                lw->white->SetColor(ColWhite(0.46f));
                dc->FillRoundedRectangle(rr, lw->white.Get());
            } else {
                lw->black->SetColor(ColBlack(0.28f));
                dc->FillRoundedRectangle(rr, lw->black.Get());
            }
        }
    }

    float dotR = 2.7f * s, gap = 11.0f * s;
    // Secure fields keep a fixed-size viewport instead of growing through the submit button.
    // Once full, the oldest dot leaves on the left for every new character; the most recent
    // 13 dots stay anchored, so the caret remains inside the editable region at any length.
    const size_t visibleCap = 13;
    const size_t firstDot = n > visibleCap ? n - visibleCap : 0;
    const size_t visibleDots = n - firstDot;
    float dotsW = visibleDots > 0 ? (float)(visibleDots - 1) * gap : 0.0f;
    float padL = 20.0f * s;                    // inner left padding of the field
    float x0 = fr.left + padL + dotR;          // first visible dot's centre
    bool caretOn = !S.accepted && (!S.submitting || verT > 0.0f) && ((now / 530) & 1);
    if (n == 0) {
        // empty field: blinking caret at the very left, placeholder sits right behind it
        if (caretOn) {
            float cxp = fr.left + padL;
            lw->white->SetColor(Ink(inkDark, 0.85f));
            dc->FillRectangle(D2D1::RectF(cxp, fcy - 9.5f * s, cxp + 1.7f * s, fcy + 9.5f * s), lw->white.Get());
        }
        if (lw->fmtPlaceholder) {
            lw->white->SetColor(Ink(inkDark, 0.62f));
            // Translate the shipped default with the selected language; a custom hint is kept verbatim.
            std::wstring placeholder = (g_cfg.hint.empty() || g_cfg.hint == L"输入密码")
                ? I18nText(g_lang, L"输入密码", L"Enter password") : g_cfg.hint;
            DrawTextLeftAt(dc, lw->fmtPlaceholder.Get(), placeholder, fr.left + padL + 3.9f * s, fcy, lw->white.Get());
        }
    } else {
        lw->white->SetColor(Ink(inkDark, (S.submitting && verT <= 0.0f) ? 0.50f : 0.96f));
        const D2D1_RECT_F dotClip = D2D1::RectF(fr.left + padL - dotR, fr.top,
                                               fr.right - fh + 2.0f * s, fr.bottom);
        dc->PushAxisAlignedClip(dotClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        for (size_t i = firstDot; i < n; ++i) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x0 + (float)(i - firstDot) * gap, fcy), dotR, dotR), lw->white.Get());
        }
        if (caretOn) {
            // the caret sits right AFTER the last dot (previously it was pinned just right of the
            // field centre, so with 2+ characters it ended up inside the row of dots)
            float cxp = x0 + dotsW + dotR + 6.0f * s;
            lw->white->SetColor(Ink(inkDark, 0.85f));
            dc->FillRectangle(D2D1::RectF(cxp, fcy - 9.5f * s, cxp + 1.7f * s, fcy + 9.5f * s), lw->white.Get());
        }
        dc->PopAxisAlignedClip();
    }

    // ---- submit button ---------------------------------------------------------------------
    // The ring + arrow are cut straight out of the baked glass (see BuildFieldGlass), so the
    // wallpaper shows through them; nothing is painted here any more - only the hit target.
    lw->hasSubmitHit = false;
    if (showSubmit) {
        float br = fh * 0.5f - 5.0f * s;
        float bx = fr.right - fh * 0.5f;
        lw->hitSubmit = D2D1::RectF(bx - br - 3 * s, fcy - br - 3 * s, bx + br + 3 * s, fcy + br + 3 * s);
        lw->hasSubmitHit = true;
    }

    // ---- hint line -------------------------------------------------------------------------
    if (lw->fmtHint) {
        std::wstring hint;
        ID2D1Brush* brush = nullptr;
        if (S.lockedOut) {
            hint = I18nText(g_lang, L"已锁定，请按 ESC 返回原版锁屏登录", L"Account locked. Press ESC to return to the original lock screen");
            lw->white->SetColor(Ink(inkDark, 0.78f));
            brush = lw->white.Get();
        } else if (S.error && now - S.errorTick < 3500) {
            hint = (g_cfg.wrong_text.empty() || g_cfg.wrong_text == L"密码错误，请重试" || g_cfg.wrong_text == L"请重试")
                ? I18nText(g_lang, L"请重试", L"Please try again") : g_cfg.wrong_text;
            // Keep the error hint in the same neutral ink family as the idle hint, not the red accent.
            lw->white->SetColor(Ink(inkDark, 0.78f));
            brush = lw->white.Get();
        } else {
            hint = I18nText(g_lang, L"输入密码以解锁", L"Enter your password to unlock");
            // same ink polarity as the field contents (white on the dark glass, dark ink on light glass);
            // the hint itself gets a slight gaussian blur (softly frosted, still clearly white ink)
            if (BuildHintBlur(lw, dc, hint, cx, fcy + fh / 2 + 21.0f * s, inkDark)) {
                D2D1_RECT_F hr = D2D1::RectF(lw->hintBlurLeft, lw->hintBlurTop,
                                             lw->hintBlurLeft + lw->hintBlurW, lw->hintBlurTop + lw->hintBlurH);
                dc->DrawBitmap(lw->hintBlurBmp.Get(), hr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                lw->white->SetColor(Ink(inkDark, 0.68f));
                brush = lw->white.Get();
            }
        }
        if (brush) DrawTextAt(dc, lw->fmtHint.Get(), hint, cx, fcy + fh / 2 + 21.0f * s, brush);
    }

    if (verT > 0.0f) {
        // cross-fade in progress: the pill + hint have just been drawn at opacity 1-verT
        dc->PopLayer();
        lw->hasSubmitHit = false;
        lw->hasPowerNormal = false;
        lw->hasPowerArmed = false;
        lw->hasPowerIcon = false;
        lw->hasTunerHit = false;
        DrawProgressBar(lw, dc, cx, fcy, fw, now, verT);
        return;
    }

    // ---- power button: icon in the top-right corner; a click opens a small dropdown ---------
    lw->hasPowerNormal = false;
    lw->hasPowerArmed = false;
    lw->hasPowerIcon = false;
    if (g_cfg.show_power) {
        float icx = w - 25.0f * s, icy = 20.0f * s;   // snug in the top-right corner, closer to the top edge
        float ir = 6.0f * s;                         // small glyph (~12px)
        bool hovIcon = (lw->mouseX - icx) * (lw->mouseX - icx) + (lw->mouseY - icy) * (lw->mouseY - icy) <= (16.0f * s) * (16.0f * s);
        bool active = hovIcon || S.powerMode != 0;
        if (active) {
            lw->white->SetColor(Ink(lw->iconDark, 0.16f));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(icx, icy), 12.0f * s, 12.0f * s), lw->white.Get());
        }
        lw->white->SetColor(Ink(lw->iconDark, active ? 0.98f : 0.78f));
        // classic power glyph: a near-closed ring with a gap at the top plus a vertical bar
        const float kPi = 3.14159265f;
        float a0 = (-90.0f + 42.0f) * kPi / 180.0f;
        float a1 = (270.0f - 42.0f) * kPi / 180.0f;
        const int steps = 40;
        D2D1_POINT_2F prev = D2D1::Point2F(icx + ir * cosf(a0), icy + ir * sinf(a0));
        for (int i = 1; i <= steps; ++i) {
            float a = a0 + (a1 - a0) * (float)i / (float)steps;
            D2D1_POINT_2F pt = D2D1::Point2F(icx + ir * cosf(a), icy + ir * sinf(a));
            dc->DrawLine(prev, pt, lw->white.Get(), 1.35f * s, lw->roundStroke.Get());
            prev = pt;
        }
        dc->DrawLine(D2D1::Point2F(icx, icy - ir * 1.30f), D2D1::Point2F(icx, icy - ir * 0.10f), lw->white.Get(), 1.35f * s,
                     lw->roundStroke.Get());
        lw->hitPower = D2D1::RectF(icx - 16.0f * s, icy - 16.0f * s, icx + 16.0f * s, icy + 16.0f * s);
        lw->hasPowerIcon = true;

        if (S.powerMode != 0 && now - S.powerTick < 6000 && lw->fmtPower) {
            float mw = 228.0f * s, mright = w - 14.0f * s, mtop = 44.0f * s, ih = 34.0f * s, pad = 6.0f * s;
            D2D1_RECT_F panel = D2D1::RectF(mright - mw, mtop, mright, mtop + pad * 2 + ih * 2);
            if (lw->iconDark) {
                lw->white->SetColor(ColWhite(0.86f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(panel, 10.0f * s, 10.0f * s), lw->white.Get());
            } else {
                lw->black->SetColor(ColBlack(0.58f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(panel, 10.0f * s, 10.0f * s), lw->black.Get());
            }
            lw->white->SetColor(Ink(lw->iconDark, 0.16f));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(panel, 10.0f * s, 10.0f * s), lw->white.Get(), 1.0f * s);
            D2D1_RECT_F r1 = D2D1::RectF(panel.left + pad, mtop + pad, panel.right - pad, mtop + pad + ih);
            D2D1_RECT_F r2 = D2D1::RectF(r1.left, r1.bottom, r1.right, r1.bottom + ih);
            bool armed = (S.powerMode == 1 || S.powerMode == 2);
            std::wstring t1, t2;
            if (armed) {
                t1 = S.powerMode == 1 ? I18nText(g_lang, L"确认关机", L"Confirm shut down")
                                      : I18nText(g_lang, L"确认重新启动", L"Confirm restart");
                t2 = I18nText(g_lang, L"取消", L"Cancel");
            } else {
                t1 = S.powerMode == 1 ? I18nText(g_lang, L"关机", L"Shut down")
                                      : I18nText(g_lang, L"重新启动", L"Restart");
                t2 = I18nText(g_lang, L"重新启动", L"Restart");
            }
            bool h1 = InRect(r1, lw->mouseX, lw->mouseY);
            if (h1) {
                lw->white->SetColor(Ink(lw->iconDark, 0.16f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r1.left + 2 * s, r1.top + 1 * s, r1.right - 2 * s, r1.bottom - 1 * s), 7 * s, 7 * s), lw->white.Get());
            }
            lw->white->SetColor(Ink(lw->iconDark, h1 ? 1.0f : 0.92f));
            DrawTextLeftAt(dc, lw->fmtPower.Get(), t1, r1.left + 16.0f * s, (r1.top + r1.bottom) * 0.5f, lw->white.Get());
            bool h2 = InRect(r2, lw->mouseX, lw->mouseY);
            if (h2) {
                lw->white->SetColor(Ink(lw->iconDark, 0.16f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r2.left + 2 * s, r2.top + 1 * s, r2.right - 2 * s, r2.bottom - 1 * s), 7 * s, 7 * s), lw->white.Get());
            }
            lw->white->SetColor(Ink(lw->iconDark, h2 ? 1.0f : 0.92f));
            DrawTextLeftAt(dc, lw->fmtPower.Get(), t2, r2.left + 16.0f * s, (r2.top + r2.bottom) * 0.5f, lw->white.Get());
            if (armed) {
                lw->hitConfirm = r1;
                lw->hitCancel = r2;
                lw->hasPowerArmed = true;
            } else {
                lw->hitShutdown = r1;
                lw->hitRestart = r2;
                lw->hasPowerNormal = true;
            }
        }
    }

    // ---- temporary tuning button (sliders glyph) to the left of the power icon ---------------
    // 只有设置 → 高级 → 打开了「临时参数调试」(config: tune_enabled) 才显示这个图标。
    lw->hasTunerHit = false;
    if (g_cfg.tune_enabled) {
        float tx = w - (g_cfg.show_power ? 52.0f : 25.0f) * s, ty = 20.0f * s;
        bool hov = (lw->mouseX - tx) * (lw->mouseX - tx) + (lw->mouseY - ty) * (lw->mouseY - ty) <= (16.0f * s) * (16.0f * s);
        if (hov || g_state.menuOpen) {
            lw->white->SetColor(Ink(lw->iconDark, 0.16f));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tx, ty), 12.0f * s, 12.0f * s), lw->white.Get());
        }
        lw->white->SetColor(Ink(lw->iconDark, (hov || g_state.menuOpen) ? 0.98f : 0.78f));
        const float ys[3] = {ty - 4.5f * s, ty, ty + 4.5f * s};
        const float kn[3] = {-1.5f, 3.0f, -3.5f};   // knob x offsets (px at s=1)
        for (int i = 0; i < 3; ++i) {
            dc->DrawLine(D2D1::Point2F(tx - 7.5f * s, ys[i]), D2D1::Point2F(tx + 7.5f * s, ys[i]), lw->white.Get(), 1.25f * s,
                         lw->roundStroke.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tx + kn[i] * s, ys[i]), 2.1f * s, 2.1f * s), lw->white.Get());
        }
        lw->hitTuner = D2D1::RectF(tx - 16.0f * s, ty - 16.0f * s, tx + 16.0f * s, ty + 16.0f * s);
        lw->hasTunerHit = true;
    }
}

// ------------------------------------------------------------------------------------------------
// Temporary tuning menu ("临时调参"): a top-right button opens a panel that exposes EVERY config.ini
// parameter (toggle / number / choice / text) and applies each change live + saves config.ini.
// ------------------------------------------------------------------------------------------------
namespace {

struct TuneParam {
    const wchar_t* zh;
    const wchar_t* en;
    int kind;            // -1 header, 0 bool, 1 int, 2 text, 3 choice, 4 percent (double)
    bool* b = nullptr;
    int* i = nullptr;
    double* d = nullptr;
    std::wstring* s = nullptr;
    int lo = 0, hi = 0, step = 1;
    const wchar_t* const* choices = nullptr;
    int nChoices = 0;
};

const wchar_t* kTuneLang[] = {L"auto", L"zh-CN", L"en-US"};
const wchar_t* kTuneBg[] = {L"system", L"image", L"we", L"color"};

std::vector<TuneParam>& TuneTable() {
    static std::vector<TuneParam> t = []() {
        std::vector<TuneParam> v;
        auto H = [&](const wchar_t* zh, const wchar_t* en) { TuneParam q; q.zh = zh; q.en = en; q.kind = -1; v.push_back(q); };
        auto B = [&](const wchar_t* zh, const wchar_t* en, bool* p) { TuneParam q; q.zh = zh; q.en = en; q.kind = 0; q.b = p; v.push_back(q); };
        auto I = [&](const wchar_t* zh, const wchar_t* en, int* p, int lo, int hi, int step) {
            TuneParam q; q.zh = zh; q.en = en; q.kind = 1; q.i = p; q.lo = lo; q.hi = hi; q.step = step; v.push_back(q);
        };
        auto D = [&](const wchar_t* zh, const wchar_t* en, double* p, int lo, int hi, int step) {
            TuneParam q; q.zh = zh; q.en = en; q.kind = 4; q.d = p; q.lo = lo; q.hi = hi; q.step = step; v.push_back(q);
        };
        auto S = [&](const wchar_t* zh, const wchar_t* en, std::wstring* p) { TuneParam q; q.zh = zh; q.en = en; q.kind = 2; q.s = p; v.push_back(q); };
        auto C = [&](const wchar_t* zh, const wchar_t* en, std::wstring* p, const wchar_t* const* ch, int n) {
            TuneParam q; q.zh = zh; q.en = en; q.kind = 3; q.s = p; q.choices = ch; q.nChoices = n; v.push_back(q);
        };
        H(L"通用", L"General");
        B(L"显示日期", L"Show date", &g_cfg.show_date);
        B(L"显示时间", L"Show time", &g_cfg.show_time);
        B(L"24 小时制", L"24-hour clock", &g_cfg.time_24h);
        B(L"显示秒", L"Show seconds", &g_cfg.show_seconds);
        B(L"显示头像", L"Show avatar", &g_cfg.show_avatar);
        B(L"显示用户名", L"Show user name", &g_cfg.show_user);
        B(L"显示电源按钮", L"Show power button", &g_cfg.show_power);
        S(L"提示文字", L"Hint text", &g_cfg.hint);
        S(L"错误提示", L"Wrong-password text", &g_cfg.wrong_text);
        S(L"日期格式", L"Date format", &g_cfg.date_format);
        S(L"用户名", L"User name override", &g_cfg.user);
        S(L"头像路径", L"Avatar path", &g_cfg.avatar);
        C(L"语言", L"Language", &g_cfg.language, kTuneLang, 3);
        H(L"背景", L"Background");
        C(L"背景模式", L"Background mode", &g_cfg.bg_mode, kTuneBg, 4);
        S(L"背景图片", L"Background image", &g_cfg.image_path);
        S(L"纯色", L"Solid colour", &g_cfg.color);
        I(L"模糊", L"Blur", &g_cfg.blur, 0, 120, 4);
        I(L"压暗", L"Dim", &g_cfg.dim, 0, 85, 5);
        B(L"WE 动态", L"WE live frames", &g_cfg.we_dynamic);
        B(L"WE 模糊", L"WE blur", &g_cfg.we_blur);
        S(L"WE 目录", L"WE folder", &g_cfg.we_dir);
        H(L"外观", L"Appearance");
        D(L"时钟大小", L"Clock size", &g_cfg.clock_scale, 0, 160, 5);
        B(L"液态玻璃时钟", L"Liquid Glass clock", &g_cfg.clock_glass);
        S(L"时钟字体", L"Clock font", &g_cfg.clock_font);
        S(L"文字字体", L"Text font", &g_cfg.text_font);
        H(L"液态玻璃", L"Liquid Glass");
        I(L"折射强度", L"Refraction", &g_cfg.glass_refract, 0, 100, 2);
        I(L"最大偏移", L"Max bend", &g_cfg.glass_bend, 0, 80, 1);
        I(L"色散", L"Dispersion", &g_cfg.glass_dispersion, 0, 100, 2);
        I(L"背景模糊sigma(px)", L"Backdrop blur sigma (px)", &g_cfg.glass_blur, 0, 40, 1);
        I(L"边缘折射宽度(px)", L"Edge ring width (px)", &g_cfg.glass_edge, 0, 60, 1);
        I(L"光环宽度×0.1", L"Rim blur", &g_cfg.glass_rim, 0, 80, 1);
        I(L"背景提亮", L"Brightness", &g_cfg.glass_lift, 0, 400, 10);
        I(L"深色玻璃不透明度", L"Dark glass opacity", &g_cfg.glass_dark, 0, 100, 5);
        I(L"提亮偏置", L"Lift bias", &g_cfg.glass_bias, 0, 30, 1);
        I(L"边缘光强度", L"Rim light", &g_cfg.glass_rim_light, 0, 300, 10);
        I(L"刷新延迟(ms) 0=每帧", L"Refresh delay (ms) 0=every frame", &g_cfg.glass_refresh_ms, 0, 500, 5);
        H(L"输入框液态玻璃", L"Input glass");
        I(L"边缘折射宽度(px)", L"Edge ring width (px)", &g_cfg.fg_edge, 0, 60, 1);
        I(L"折射强度", L"Refraction", &g_cfg.fg_refract, 0, 100, 2);
        I(L"最大偏移", L"Max bend", &g_cfg.fg_bend, 0, 80, 1);
        I(L"色散", L"Dispersion", &g_cfg.fg_dispersion, 0, 100, 2);
        I(L"背景模糊sigma(px)", L"Backdrop blur sigma (px)", &g_cfg.fg_blur, 0, 40, 1);
        I(L"光环宽度×0.1", L"Rim blur", &g_cfg.fg_rim, 0, 80, 1);
        I(L"背景压暗强度", L"Darken power", &g_cfg.fg_lift, 0, 400, 10);
        I(L"深色不透明度", L"Dark opacity", &g_cfg.fg_dark, 0, 100, 5);
        I(L"提亮偏置", L"Lift bias", &g_cfg.fg_bias, 0, 30, 1);
        I(L"边缘光强度", L"Rim light", &g_cfg.fg_rim_light, 0, 300, 10);
        I(L"刷新延迟(ms) 0=每帧", L"Refresh delay (ms) 0=every frame", &g_cfg.glass_refresh_ms, 0, 500, 5);
        H(L"深色输入框玻璃（背景色柔光边）", L"Dark input glass");
        I(L"深色压暗程度%", L"Dark dim %", &g_cfg.fgd_dim, 0, 100, 2);
        I(L"边缘亮色强度%", L"Dark rim strength %", &g_cfg.fgd_rim, 0, 300, 5);
        I(L"边缘亮色宽度%", L"Dark rim softness %", &g_cfg.fgd_rim_soft, 20, 600, 10);
        I(L"边缘亮色饱和度%", L"Dark rim saturation %", &g_cfg.fgd_rim_sat, 0, 600, 10);
        H(L"高级", L"Advanced");
        B(L"写日志", L"Enable log", &g_cfg.log);
        return v;
    }();
    return t;
}

struct TuneRow {
    int idx;
    D2D1_RECT_F r;
};

void TuneLayout(float s, float w, float& px0, float& py0, float& px1, float& py1, std::vector<TuneRow>& rows) {
    auto& tbl = TuneTable();
    // Three columns: (1) 通用 + 背景, (2) 外观 + 液态玻璃 + 高级, (3) 输入框液态玻璃 (its own material, split before its header).
    int split = -1, splitFg = -1;
    for (int i = 1; i < (int)tbl.size(); ++i) {
        if (tbl[i].kind != -1 || !tbl[i].zh) continue;
        std::wstring h = tbl[i].zh;
        if (split < 0 && h == L"外观") split = i;
        else if (splitFg < 0 && h == L"输入框液态玻璃") splitFg = i;
    }
    float colW = 360.0f * s, colGap = 10.0f * s, pad = 8.0f * s;
    px1 = w - 14.0f * s;
    px0 = px1 - (colW * 3 + colGap * 2 + pad * 2);
    if (px0 < 6.0f * s) px0 = 6.0f * s;
    py0 = 44.0f * s;
    float rowH = 26.0f * s, headH = 22.0f * s;
    float y[3] = {py0 + 34.0f * s, py0 + 34.0f * s, py0 + 34.0f * s};
    for (int i = 0; i < (int)tbl.size(); ++i) {
        int col = 0;
        if (split > 0 && i >= split) col = 1;
        if (splitFg > 0 && i >= splitFg) col = 2;
        float h = tbl[i].kind == -1 ? headH : rowH;
        float x0 = px0 + pad + (float)col * (colW + colGap);
        rows.push_back({i, D2D1::RectF(x0, y[col], x0 + colW, y[col] + h)});
        y[col] += h;
    }
    float ym = y[0] > y[1] ? y[0] : y[1];
    if (y[2] > ym) ym = y[2];
    py1 = ym + 10.0f * s;
}

std::wstring TuneClip(const std::wstring& t, size_t maxLen = 20) {
    if (t.size() <= maxLen) return t;
    return t.substr(0, maxLen - 1) + L"\x2026";
}

} // namespace

bool LockWindow::TunerClick(float x, float y) {
    float px0, py0, px1, py1;
    std::vector<TuneRow> rows;
    TuneLayout(s, (float)w, px0, py0, px1, py1, rows);
    // close button (×) in the panel's top-right corner
    if (InRect(D2D1::RectF(px1 - 36.0f * s, py0 + 2.0f * s, px1 - 6.0f * s, py0 + 32.0f * s), x, y)) {
        g_state.menuOpen = false;
        g_state.menuEdit = -1;
        return true;
    }
    if (!InRect(D2D1::RectF(px0, py0, px1, py1), x, y)) {
        // clicking anywhere outside the panel closes it
        g_state.menuOpen = false;
        g_state.menuEdit = -1;
        return true;
    }
    auto& tbl = TuneTable();
    for (auto& rr : rows) {
        if (!InRect(rr.r, x, y)) continue;
        if (rr.idx < 0 || rr.idx >= (int)tbl.size()) return true;
        TuneParam& p = tbl[rr.idx];
        if (p.kind == -1) return true; // section header
        g_state.menuEdit = -1;
        float cy = (rr.r.top + rr.r.bottom) * 0.5f;
        float R = rr.r.right - 4.0f * s;
        switch (p.kind) {
        case 0:
            *p.b = !*p.b;
            OnLiveConfigChanged();
            return true;
        case 3: {
            int cur = 0;
            for (int k = 0; k < p.nChoices; ++k)
                if (*p.s == p.choices[k]) cur = k;
            *p.s = p.choices[(cur + 1) % p.nChoices];
            OnLiveConfigChanged();
            return true;
        }
        case 1:
        case 4: {
            // left half of the stepper = −, right half = +
            int dir = x < (R - 40.0f * s) ? -1 : 1;
            if (p.kind == 1) {
                int v = *p.i + dir * p.step;
                if (v < p.lo) v = p.lo;
                if (v > p.hi) v = p.hi;
                *p.i = v;
            } else {
                int v = (int)lround(*p.d * 100.0) + dir * p.step;
                if (v < p.lo) v = p.lo;
                if (v > p.hi) v = p.hi;
                *p.d = v / 100.0;
            }
            OnLiveConfigChanged();
            return true;
        }
        case 2: // start inline text editing of this parameter
            g_state.menuEdit = rr.idx;
            g_state.menuBuf = *p.s;
            return true;
        default:
            return true;
        }
    }
    return true;
}

bool LockWindow::TunerChar(wchar_t ch) {
    auto& tbl = TuneTable();
    if (g_state.menuEdit >= 0 && g_state.menuEdit < (int)tbl.size()) {
        if (ch == 8) { // backspace
            if (!g_state.menuBuf.empty()) g_state.menuBuf.pop_back();
            return true;
        }
        if (ch == 13) { // Enter: commit
            TuneParam& p = tbl[g_state.menuEdit];
            if (p.s) *p.s = Trim(g_state.menuBuf);
            g_state.menuEdit = -1;
            OnLiveConfigChanged();
            return true;
        }
        if (ch >= 32 && ch != 127 && g_state.menuBuf.size() < 180) g_state.menuBuf.push_back(ch);
        return true;
    }
    return true;
}

bool LockWindow::TunerKey(UINT vk) {
    if (g_state.menuEdit >= 0) {
        if (vk == VK_ESCAPE) g_state.menuEdit = -1; // cancel the text edit
        return true;
    }
    if (vk == VK_ESCAPE) g_state.menuOpen = false; // first Esc closes the menu (next one goes native)
    return true;
}

void LockWindow::DrawTuner(ID2D1DeviceContext* dc, ULONGLONG now) {
    float px0, py0, px1, py1;
    std::vector<TuneRow> rows;
    TuneLayout(s, (float)w, px0, py0, px1, py1, rows);
    D2D1_ROUNDED_RECT panel = D2D1::RoundedRect(D2D1::RectF(px0, py0, px1, py1), 12.0f * s, 12.0f * s);
    if (darkInk) {
        white->SetColor(ColWhite(0.90f));
        dc->FillRoundedRectangle(panel, white.Get());
    } else {
        black->SetColor(ColBlack(0.88f));
        dc->FillRoundedRectangle(panel, black.Get());
    }
    white->SetColor(Ink(darkInk, 0.18f));
    dc->DrawRoundedRectangle(panel, white.Get(), 1.0f * s);
    // title bar
    white->SetColor(Ink(darkInk, 0.96f));
    DrawTextLeftAt(dc, fmtPower.Get(), g_zh ? L"临时调参" : L"Quick tune", px0 + 16.0f * s, py0 + 18.0f * s, white.Get());
    {
        D2D1_RECT_F cb = D2D1::RectF(px1 - 36.0f * s, py0 + 2.0f * s, px1 - 6.0f * s, py0 + 32.0f * s);
        bool hov = InRect(cb, mouseX, mouseY);
        white->SetColor(Ink(darkInk, hov ? 1.0f : 0.70f));
        float ccx = (cb.left + cb.right) * 0.5f, ccy = (cb.top + cb.bottom) * 0.5f, d = 4.5f * s;
        dc->DrawLine(D2D1::Point2F(ccx - d, ccy - d), D2D1::Point2F(ccx + d, ccy + d), white.Get(), 1.5f * s, roundStroke.Get());
        dc->DrawLine(D2D1::Point2F(ccx - d, ccy + d), D2D1::Point2F(ccx + d, ccy - d), white.Get(), 1.5f * s, roundStroke.Get());
    }
    auto& tbl = TuneTable();
    for (auto& rr : rows) {
        if (rr.idx < 0 || rr.idx >= (int)tbl.size()) continue;
        TuneParam& p = tbl[rr.idx];
        float cy = (rr.r.top + rr.r.bottom) * 0.5f;
        if (p.kind == -1) {
            white->SetColor(Ink(darkInk, 0.55f));
            DrawTextLeftAt(dc, fmtPower.Get(), g_zh ? p.zh : p.en, rr.r.left + 10.0f * s, cy, white.Get());
            continue;
        }
        bool hov = InRect(rr.r, mouseX, mouseY);
        if (hov && p.kind != 2) {
            white->SetColor(Ink(darkInk, 0.08f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(rr.r, 6.0f * s, 6.0f * s), white.Get());
        }
        white->SetColor(Ink(darkInk, 0.88f));
        {
            // On a bright wallpaper the glass "lift" knob means darkening, so name it accordingly.
            const std::wstring& lab = (p.i == &g_cfg.glass_lift && darkInk)
                                          ? (g_zh ? std::wstring(L"背景压暗") : std::wstring(L"Darken"))
                                          : (g_zh ? p.zh : p.en);
            DrawTextLeftAt(dc, fmtPower.Get(), lab, rr.r.left + 10.0f * s, cy, white.Get());
        }
        float R = rr.r.right - 4.0f * s;
        if (p.kind == 0) {
            bool on = *p.b;
            D2D1_RECT_F sw = D2D1::RectF(R - 36.0f * s, cy - 9.0f * s, R, cy + 9.0f * s);
            white->SetColor(Ink(darkInk, on ? 0.78f : 0.26f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(sw, 9.0f * s, 9.0f * s), white.Get());
            float kx = on ? sw.right - 9.0f * s : sw.left + 9.0f * s;
            white->SetColor(ColWhite(on ? 1.0f : 0.85f));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cy), 7.0f * s, 7.0f * s), white.Get());
        } else if (p.kind == 1 || p.kind == 4) {
            std::wstring val;
            if (p.kind == 1) val = std::to_wstring(*p.i);
            else val = std::to_wstring((int)lround(*p.d * 100.0)) + L"%";
            D2D1_RECT_F mb = D2D1::RectF(R - 118.0f * s, cy - 10.0f * s, R - 94.0f * s, cy + 10.0f * s);
            D2D1_RECT_F pb = D2D1::RectF(R - 24.0f * s, cy - 10.0f * s, R, cy + 10.0f * s);
            bool hm = InRect(mb, mouseX, mouseY), hp = InRect(pb, mouseX, mouseY);
            white->SetColor(Ink(darkInk, hm ? 0.30f : 0.14f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(mb, 4.0f * s, 4.0f * s), white.Get());
            white->SetColor(Ink(darkInk, hp ? 0.30f : 0.14f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(pb, 4.0f * s, 4.0f * s), white.Get());
            white->SetColor(Ink(darkInk, hm ? 1.0f : 0.85f));
            dc->DrawLine(D2D1::Point2F(mb.left + 7.0f * s, cy), D2D1::Point2F(mb.right - 7.0f * s, cy), white.Get(), 1.5f * s, roundStroke.Get());
            white->SetColor(Ink(darkInk, hp ? 1.0f : 0.85f));
            dc->DrawLine(D2D1::Point2F(pb.left + 7.0f * s, cy), D2D1::Point2F(pb.right - 7.0f * s, cy), white.Get(), 1.5f * s, roundStroke.Get());
            dc->DrawLine(D2D1::Point2F((pb.left + pb.right) * 0.5f, cy - 5.0f * s), D2D1::Point2F((pb.left + pb.right) * 0.5f, cy + 5.0f * s), white.Get(), 1.5f * s, roundStroke.Get());
            white->SetColor(Ink(darkInk, 0.98f));
            DrawTextAt(dc, fmtPower.Get(), val, R - 68.0f * s, cy, white.Get());
        } else if (p.kind == 3) {
            white->SetColor(Ink(darkInk, 0.98f));
            DrawTextAt(dc, fmtPower.Get(), TuneClip(*p.s, 14), R - 60.0f * s, cy, white.Get());
            white->SetColor(Ink(darkInk, 0.60f));
            DrawTextAt(dc, fmtPower.Get(), L"\x203A", R - 10.0f * s, cy, white.Get());
        } else if (p.kind == 2) {
            bool editing = g_state.menuEdit == rr.idx;
            std::wstring txt = editing ? (g_state.menuBuf + L"|") : TuneClip(*p.s, 22);
            if (txt.empty() && !editing) txt = g_zh ? L"\xFF08空\xFF09" : L"(empty)";
            if (editing) {
                white->SetColor(Ink(darkInk, 0.20f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(R - 190.0f * s, cy - 11.0f * s, R, cy + 11.0f * s), 4.0f * s, 4.0f * s), white.Get());
                accent->SetOpacity(1.0f);
                DrawTextAt(dc, fmtPower.Get(), TuneClip(txt, 24), R - 95.0f * s, cy, accent.Get());
            } else {
                white->SetColor(Ink(darkInk, 0.98f));
                DrawTextAt(dc, fmtPower.Get(), txt, R - 95.0f * s, cy, white.Get());
            }
        }
    }
}

extern volatile LONG g_revealCapture;
void PublishRevealSnapshot(const std::vector<BYTE>& pixels, int w, int h);

void LockWindow::Paint() {
    if (!gv.dc || w <= 0 || h <= 0) return;
    ULONGLONG now = GetTickCount64();
    auto* dc = gv.dc.Get();
    gv.Begin();
    UpdateInkTheme(this);   // ink polarity follows the wallpaper behind the login block
    DrawBackground(this, dc);
    DrawClock(this, dc);
    if (primary) DrawLogin(this, dc, now);
    if (primary && g_state.menuOpen && !g_state.accepted && !g_state.submitting) DrawTuner(dc, now);
    // Intro: the lock UI becomes visible on top of the opaque black guard cover. To avoid the UI popping in
    // abruptly, the first visible frame is covered by a full-window black layer that fades out quickly
    // (ease-out cubic, 280 ms) - from black straight into the lock screen.
    if (g_state.shownTick) {
        ULONGLONG t = now - g_state.shownTick;
        if (t < LockState::kIntroMs) {
            float p = (float)t / (float)LockState::kIntroMs;
            if (p < 0.0f) p = 0.0f;
            // smoothstep: slow start (stays dark for a moment), steady middle, gentle landing
            float e = p * p * (3.0f - 2.0f * p);
            float a = 1.0f - e;
            if (a > 0.0f) {
                // NOTE: the shared "black" brush was last used (by DrawBackground/DrawClock) with a
                // low alpha (dim / text shadow). Its colour alpha must be reset to 1 here or the
                // veil is only ~22% opaque and the fade is practically invisible.
                black->SetColor(ColBlack(1.0f));
                black->SetOpacity(a);
                dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, (float)w, (float)h), black.Get());
                black->SetOpacity(1.0f);
            }
        }
    }
    bool captureForReveal = false;
    static ULONGLONG lastRevealCapture = 0;
    if (primary && InterlockedCompareExchange(&g_revealCapture, 0, 0) != 0 && now - lastRevealCapture >= 55) {
        lastRevealCapture = now;
        captureForReveal = true;
    }
    static std::vector<BYTE> revealPixels;
    int revealW = 0, revealH = 0;
    if (captureForReveal) revealPixels.clear();
    gv.End(captureForReveal, &revealPixels, &revealW, &revealH);
    if (captureForReveal && revealW > 0 && revealH > 0) PublishRevealSnapshot(revealPixels, revealW, revealH);
    lastPaint = now;
    lastSig = Signature(now);
}
