#pragma once
#include "host/gfx.h"
#include "common/config.h"
#include "common/wic_util.h"
#include <string>
#include <vector>

struct LockState {
    std::wstring password;
    bool error = false;
    ULONGLONG errorTick = 0;
    bool lockedOut = false;         // OS temporarily locked the account: stop submitting until Esc
    bool submitting = false;
    ULONGLONG submitTick = 0;
    bool verified = false;          // CP pre-check passed: progress bar is filling
    ULONGLONG verifiedTick = 0;
    bool accepted = false;
    ULONGLONG acceptedTick = 0;
    int powerMode = 0;          // 0 = none, 3 = power menu open, 1 = shutdown armed, 2 = restart armed
    ULONGLONG powerTick = 0;
    ULONGLONG shownTick = 0;    // when the lock UI first became visible: intro fade-in from black starts here (0 = none)
    // Temporary tuning menu (top-right button): adjust every config.ini parameter live.
    bool menuOpen = false;
    int menuEdit = -1;          // parameter index being text-edited (-1 = none)
    std::wstring menuBuf;       // text edit buffer
    // Quick "appear from black" intro: the first visible frame is fully covered by black and the cover fades out
    // over this many milliseconds (ease-out), so the lock screen does not pop in abruptly after the black cover.
    static constexpr ULONGLONG kIntroMs = 180;
};

extern Config g_cfg;
extern LockState g_state;
extern bool g_preview;
extern bool g_zh;
extern int g_lang;
extern std::wstring g_displayUser;
extern std::wstring g_avatarPath;
extern std::wstring g_fontDisplay;
extern std::wstring g_fontText;
extern GfxShared g_gfx;
extern WicLoader g_wic;

// Actions implemented in main.cpp
void ActionSubmit();
void ActionEscape();
void ActionPower(int mode);   // executed confirmation: 1 = shutdown, 2 = restart
void ActionQuit();

class VideoBg;
class SceneBg;

class LockWindow {
public:
    HWND hwnd = nullptr;
    int monIndex = 0;
    bool primary = false;
    int w = 0, h = 0;
    float s = 1.0f;

    GfxView gv;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bgBitmap;
    Microsoft::WRL::ComPtr<IWICBitmapSource> bgStillSource;   // displayed still, used by glass until live frames arrive
    Microsoft::WRL::ComPtr<ID2D1Effect> bgBlur;
    Microsoft::WRL::ComPtr<ID2D1Effect> fieldBlur;   // frosted-glass: strong blur of bgBitmap for the password field
    std::wstring bgPath;                             // image currently loaded (to detect wallpaper changes)
    bool bgFit = false;                              // square/portrait artwork: contain-fit over a soft ambient fill
    VideoBg* video = nullptr;                        // dynamic (video) wallpaper player, null for still images
    SceneBg* scene = nullptr;                        // live Wallpaper Engine "Scene" renderer (WebWallGL in WebView2)
    // Screen-resolution still captured from the first real dynamic frame. It replaces WE's tiny
    // preview.jpg as the instant fallback while the live renderer is still starting / restarting.
    std::wstring bgSnapshotPath;
    bool bgSnapshotPending = false;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> clockGlass; // baked "Liquid Glass" clock numerals (refracted background + rim light)
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> clockRim;   // rim-light highlight layer, drawn over the glass body (SS for sub-pixel widths)
    std::wstring clockGlassKey;                      // text|scale|size the bitmap was baked for
    D2D1_RECT_F clockGlassRect{};                    // where the baked bitmap goes (client pixels)
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> dateGlass;  // frosted-glass (gaussian blurred wallpaper behind) date text
    std::wstring dateGlassKey;
    D2D1_RECT_F dateGlassRect{};
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> fieldGlass; // Liquid-Glass password field (same optics as the clock)
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> fieldRim;
    std::wstring fieldGlassKey;
    // Second, persistent variant of the same pill with the submit ring/arrow cut out.  It is
    // prepared while the field is empty, so the first typed character only selects a ready
    // bitmap instead of running the optical bake inside the keystroke frame.
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> fieldArrowGlass;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> fieldArrowRim;
    std::wstring fieldArrowGlassKey;
    bool fieldArrowGlassDark = false;
    ULONGLONG lastFieldArrowBake = 0;
    // cache of text-derived glass fields (mask blur / distance field / rim ring): valid while the
    // text and the material knobs are unchanged (see BakeGlassSurface)
    std::wstring glassFieldKey;
    std::vector<float> gcfBm, gcfGdist, gcfWloc, gcfRimField, gcfRimSS, gcfRimField1x;
    int gcfRsw = 0, gcfRsh = 0;
    // cached glyph alpha mask of the clock (text + font geometry unchanged -> reuse)
    std::wstring clockMaskKey;
    std::vector<float> clockMask;
    int clockMaskX0 = 0, clockMaskY0 = 0, clockMaskRw = 0, clockMaskRh = 0;
    bool fieldGlassDark = false;                     // baked field glass is dark (bright wallpaper): draw light ink on it
    // blurred "Enter your password to unlock" hint bitmap (cached while text/scale/font/ink stay)
    Microsoft::WRL::ComPtr<ID2D1Effect> hintBlurFx;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> hintBlurBmp;
    std::wstring hintBlurKey;
    float hintBlurLeft = 0.0f, hintBlurTop = 0.0f, hintBlurW = 0.0f, hintBlurH = 0.0f;
    D2D1_RECT_F fieldGlassRect{};
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> avatarBitmap;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> white;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> black;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accent;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtDate, fmtClock, fmtUser, fmtPlaceholder, fmtHint, fmtPower, fmtInitial;

    Microsoft::WRL::ComPtr<ID2D1PathGeometry> chevron;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> roundStroke;

    // cached hit areas (client pixels)
    D2D1_RECT_F hitSubmit{};
    bool hasSubmitHit = false;
    D2D1_RECT_F hitPower{}, hitShutdown{}, hitRestart{}, hitConfirm{}, hitCancel{};
    D2D1_RECT_F hitTuner{};    // top-right temporary tuning button
    bool hasTunerHit = false;
    bool hasPowerIcon = false;
    bool hasPowerNormal = false;
    bool hasPowerArmed = false;
    float mouseX = -1, mouseY = -1;

    std::wstring lastSig;
    ULONGLONG lastPaint = 0;
    mutable unsigned long long lastDynSeq = 0;      // last dynamic-wallpaper frame drawn (paint only on new frames)
    ULONGLONG lastClockBake = 0, lastDateBake = 0, lastFieldBake = 0;  // dynamic-wallpaper glass re-bake throttle (ms)
    ULONGLONG lastInputTick = 0;                    // last key typed: pause glass re-bakes while typing
    ULONGLONG lastGlassBakeAny = 0;                 // last time ANY glass was baked (stagger: at most one per paint)

    // ---- ink theme: text / icons / glass follow the wallpaper brightness ----
    bool darkInk = false;            // true = dark ink on a bright wallpaper (light theme)
    float uiLuma = -1.0f;            // smoothed wallpaper luminance around the login block (auto theme)
    float loginLumaBase = 0.5f;      // static wallpaper luminance behind the login block (computed at ReloadBackground)
    float dynLuma = -1.0f;           // last luminance sampled from the dynamic wallpaper (video / scene)
    bool iconDark = false;           // ink polarity of the top-right icons (sampled at their own corner)
    float iconLuma = -1.0f;          // smoothed luminance behind the icons
    float iconLumaBase = 0.5f;       // static wallpaper luminance behind the icons
    float dynIconLuma = -1.0f;       // last dynamic-frame luminance behind the icons
    // Auto colour: WCAG relative-luminance range (15th / 85th percentile) of the static wallpaper
    // behind the login block and behind the corner icons. Used when g_cfg.auto_invert is on.
    float loginP15 = 0.30f, loginP85 = 0.60f;
    float iconP15 = 0.30f, iconP85 = 0.60f;

    bool Init(HWND hw, int index, int width, int height, bool isPrimary);
    void RebuildFonts();        // (re)create the text formats from g_fontDisplay/g_fontText/clock_scale
    void LoadAvatar();       // (re)load only the avatar bitmap (no background reload)
    void LoadResources();
    bool CaptureDynamicSnapshotIfReady();             // one-shot, UI thread; saves the first full frame as PNG
    void DrawTuner(ID2D1DeviceContext* dc, ULONGLONG now);   // temporary: live parameter menu
    bool TunerClick(float x, float y);
    bool TunerChar(wchar_t ch);
    bool TunerKey(UINT vk);
    void ReloadBackground();
    bool BuildClockGlass(const std::wstring& text);   // (re)bake the Liquid-Glass clock bitmap when text/scale changed
    bool BuildDateGlass(const std::wstring& date);    // frosted-glass date line: blurred wallpaper masked by the date glyphs
    bool BakeGlassSurface(const std::vector<float>& mask, int x0, int y0, int rw, int rh, float scaleK, float glareScale,
                          const std::wstring* rimText, float rimFontSize,
                          Microsoft::WRL::ComPtr<ID2D1Bitmap1>& outGlass, Microsoft::WRL::ComPtr<ID2D1Bitmap1>& outRim, float darkThresh,
                          bool* outDarkGlass, bool field = false, const std::vector<float>* cutMask = nullptr);
    // Liquid-Glass password pill: rounded-rect mask -> BakeGlassSurface.  shakeDx is the
    // whole-pixel error-shake offset; shifting the baked pill without re-sampling the background
    // at its new position would make the wallpaper inside the pill lag behind the shake.
    bool BuildFieldGlass(bool showArrow = false, float shakeDx = 0.0f);
    void Paint();
    std::wstring Signature(ULONGLONG now) const;
    bool IsAnimating(ULONGLONG now) const;
    bool HitTestClickable(float x, float y) const;
};

// Resolve a still image path for this monitor according to config (empty = use color / fallback).
std::wstring ResolveBackgroundImage(int monIndex, int width, int height);
// Video wallpaper path for this monitor ("" = the current wallpaper is not a video).
std::wstring ResolveBackgroundVideo(int monIndex);
// Wallpaper Engine "Scene" wallpaper folder for this monitor ("" = not a scene).
std::wstring ResolveBackgroundSceneDir(int monIndex);

// Implemented in main.cpp: re-read fonts/user/avatar from g_cfg, reload every window, save config.ini.
void OnLiveConfigChanged();
