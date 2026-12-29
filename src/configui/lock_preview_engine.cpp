// Isolated developer preview engine.  The actual lock-screen drawing code remains in
// src/host/host_window.cpp and is compiled unchanged; this translation unit only supplies
// the process state and a hidden swap chain that the renderer normally gets from the host.
#include "host/host_window.h"
#include "host/video_bg.h"
#include "host/scene_bg.h"
#include "common/i18n.h"
#include "common/util.h"
#include "lock_preview.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <d2d1helper.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <wtsapi32.h>
#include <vector>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

// Globals referenced by the original renderer.
Config g_cfg;
LockState g_state;
bool g_preview = true;
bool g_zh = true;
int g_lang = LANG_ZH_CN;
std::wstring g_displayUser;
std::wstring g_avatarPath;
std::wstring g_fontDisplay = L"Segoe UI";
std::wstring g_fontText = L"Segoe UI";
GfxShared g_gfx;
WicLoader g_wic;
bool g_bootStatic = true;
ULONGLONG g_loginReadyTick = 0;
volatile LONG g_revealCapture = 1;

namespace {
HWND g_previewHwnd = nullptr;
LockWindow* g_previewWindow = nullptr;
int g_curW = 0, g_curH = 0;
std::vector<unsigned char> g_pixels;
std::wstring g_bgSignature, g_fontSignature, g_avatarSignature;
bool g_engineReady = false;
int g_frameCount = 0;
}

const wchar_t* LockPreviewBackgroundVariant();

// The renderer's accepted->desktop reveal mirror is also our read-back hook.  The preview's
// window is hidden and not tied to a real lock screen, so the captured frame is simply kept
// in this process for the settings page to draw.
void PublishRevealSnapshot(const std::vector<BYTE>& pixels, int w, int h) {
    if (pixels.size() != (size_t)w * h * 4 || w != g_curW || h != g_curH) return;
    g_pixels = pixels;
    ++g_frameCount;
}

void ActionSubmit() {}
void ActionEscape() {}
void ActionPower(int) {}
void ActionQuit() {}
void OnLiveConfigChanged() {}

// Dynamic backends are intentionally absent from this process.  g_bootStatic makes the
// renderer choose the native-resolution still and never start either backend.
bool VideoBg::Start(const std::wstring&, int, int, int) { return false; }
void VideoBg::Stop() {}
ID2D1Bitmap1* VideoBg::GetBitmap(ID2D1DeviceContext*) { return nullptr; }
bool VideoBg::CopyFrame(std::vector<BYTE>&, int&, int&) { return false; }
bool VideoBg::CopyFrameRegion(int, int, int, int, int, int, std::vector<BYTE>&) { return false; }
bool SceneBg::Start(const std::wstring&, int, int, int) { return false; }
void SceneBg::Stop() {}
void SceneBg::SetPaused(bool) {}
ID2D1Bitmap1* SceneBg::GetBitmap(ID2D1DeviceContext*) { return nullptr; }
bool SceneBg::CopyFrame(std::vector<BYTE>&, int&, int&) { return false; }
bool SceneBg::CopyFrameRegion(int, int, int, int, int, int, std::vector<BYTE>&) { return false; }
bool SceneBg::Stalled(ULONGLONG) { return false; }
bool SceneBg::Restart() { return false; }
void SceneBg::OnWebMessage(const std::wstring&) {}

// The wallpaper-resolution helpers are copied verbatim from the host at build preparation
// time (see lock_preview_background.inc); only those pure resolution helpers are shared.
#include "lock_preview_background.inc"

namespace {

bool FontExistsPreview(const wchar_t* fam) {
    ComPtr<IDWriteFontCollection> fc;
    if (!g_gfx.dwrite || FAILED(g_gfx.dwrite->GetSystemFontCollection(&fc))) return false;
    UINT idx = 0;
    BOOL ex = FALSE;
    fc->FindFamilyName(fam, &idx, &ex);
    return ex != FALSE;
}

void SetFontsAndAvatar(bool fonts, bool avatar) {
    if (fonts) {
        std::wstring fd = FontExistsPreview(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
        std::wstring ft = FontExistsPreview(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
        if (!g_cfg.clock_font.empty() && FontExistsPreview(g_cfg.clock_font.c_str())) fd = g_cfg.clock_font;
        if (!g_cfg.text_font.empty() && FontExistsPreview(g_cfg.text_font.c_str())) ft = g_cfg.text_font;
        g_fontDisplay = fd;
        g_fontText = ft;
        g_previewWindow->RebuildFonts();
    }
    if (avatar) {
        std::wstring name;
        DWORD nc = 257;
        wchar_t nb[257]{};
        if (GetUserNameW(nb, &nc)) name = nb;
        g_displayUser = g_cfg.user.empty() ? name : g_cfg.user;
        g_avatarPath = ResolveAvatarPath();
        g_previewWindow->LoadAvatar();
    }
}

std::wstring PreviewBackgroundSignature() {
    std::wstring k = g_cfg.bg_mode + L"|" + g_cfg.image_path + L"|" + g_cfg.color + L"|" +
        std::to_wstring(g_cfg.blur) + L"|" + std::to_wstring(g_cfg.dim) + L"|" +
        std::to_wstring(g_cfg.we_dynamic) + L"|" + g_cfg.we_dir + L"|" + g_cfg.we_item + L"|" +
        std::to_wstring(g_cfg.wp_res) + L"|" + std::to_wstring(g_cfg.wp_fill);
    return k + L"|" + LockPreviewBackgroundVariant();
}

void DestroyEngine() {
    if (g_previewWindow) {
        delete g_previewWindow;
        g_previewWindow = nullptr;
    }
    if (g_previewHwnd) {
        DestroyWindow(g_previewHwnd);
        g_previewHwnd = nullptr;
    }
    g_engineReady = false;
    g_pixels.clear();
    g_curW = g_curH = 0;
    g_frameCount = 0;
}

bool CreateEngine(int w, int h) {
    DestroyEngine();
    if (w < 64 || h < 64) return false;
    if (!g_wic.Init() || !g_gfx.Init()) return false;
    g_previewHwnd = CreateWindowExW(0, L"STATIC", L"MacLockScreen preview", WS_POPUP, 0, 0, w, h,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_previewHwnd) return false;
    g_curW = w; g_curH = h;
    LockState fresh;
    g_state = fresh;
    g_pixels.clear();
    g_frameCount = 0;
    g_previewWindow = new LockWindow();
    g_bgSignature = PreviewBackgroundSignature();
    // Init() built its first formats from the neutral defaults above.  Leave these signatures
    // empty so the first Render applies the configured families and account picture.
    g_fontSignature.clear();
    g_avatarSignature.clear();
    if (!g_previewWindow->Init(g_previewHwnd, 0, w, h, true)) {
        DestroyEngine();
        return false;
    }
    g_engineReady = true;
    return true;
}

} // namespace

const std::vector<unsigned char>* LockPreviewRender(const Config& cfg, int lang, int outW, int outH) {
    if (!g_engineReady || g_curW != outW || g_curH != outH) {
        g_cfg = cfg;
        g_lang = lang;
        if (!CreateEngine(outW, outH)) return nullptr;
    }
    g_cfg = cfg;
    g_lang = lang;
    g_zh = (lang == LANG_ZH_CN || lang == LANG_ZH_TW);

    std::wstring fs = g_cfg.clock_font + L"|" + g_cfg.text_font + L"|" + std::to_wstring(g_cfg.clock_scale);
    std::wstring as = g_cfg.user + L"|" + g_cfg.avatar + L"|" + std::to_wstring(g_cfg.show_avatar);
    const bool fontsChanged = fs != g_fontSignature;
    const bool avatarChanged = as != g_avatarSignature;
    if (fontsChanged) g_fontSignature = fs;
    if (avatarChanged) g_avatarSignature = as;
    if (fontsChanged || avatarChanged) SetFontsAndAvatar(fontsChanged, avatarChanged);

    std::wstring bs = PreviewBackgroundSignature();
    if (bs != g_bgSignature) {
        g_bgSignature = bs;
        g_previewWindow->LoadResources();
    }

    const int before = g_frameCount;
    g_state = LockState();
    g_previewWindow->Paint();
    if (g_frameCount == before) return nullptr;
    return &g_pixels;
}

const std::vector<unsigned char>* LockPreviewPixels() {
    return g_frameCount ? &g_pixels : nullptr;
}
int LockPreviewWidth() { return g_curW; }
int LockPreviewHeight() { return g_curH; }
void LockPreviewShutdown() { DestroyEngine(); }
