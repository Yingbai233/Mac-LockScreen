// Mac-LockScreen 设置 — a macOS-style settings window (custom frame, traffic lights, Direct2D).
// Writes config.ini next to the executables.
#include <windows.h>
#include <windowsx.h>
#include <winsvc.h>
#include <tlhelp32.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <wrl.h>
#include <WebView2.h>
#include <wincodec.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include "common/config.h"
#include "common/i18n.h"
#include "common/util.h"
#include "lock_preview.h"

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Callback;

static const wchar_t* kClass = L"MacLockScreenSettingWnd";
static const wchar_t* kGlisseClass = L"MacLockScreenSettingGlisseHost";
static const float kWinW = 940.f, kWinH = 760.f, kSideW = 232.f, kTitleH = 46.f, kWinRadius = 22.f;
// The sidebar is a floating rounded glass island inset from the window edges.
static const float kGlassInset = 8.f, kGlassTop = 8.f, kGlassBottomGap = 10.f, kGlassRadius = 16.f;
// Glass backdrop blur radius in logical pixels (real blur of the app's own pixels).
static const float kGlassBlurSigma = 14.f;

static HWND g_hwnd = nullptr;
static float g_scale = 1.f;
static float g_layoutW = kWinW, g_layoutH = kWinH;   // logical size of the client area (grows when maximized)
static bool g_zh = true;
static int g_langId = LANG_ZH_CN;
static bool g_langOpen = false;
static D2D1_RECT_F g_langPopupRect = {0, 0, 0, 0};
static ComPtr<ID2D1Factory> g_d2d;
static ComPtr<IDWriteFactory> g_dw;
static ComPtr<ID2D1RenderTarget> g_rt;
static ComPtr<ID2D1SolidColorBrush> g_brush;
static ComPtr<IWICImagingFactory> g_wic;
static ComPtr<IWICBitmap> g_frameBmp;     // current frame (premultiplied PBGRA), also the backdrop source
static ComPtr<IWICBitmap> g_glassBmp;     // blurred copy of the pixels behind the sidebar card
static ComPtr<ID2D1Bitmap> g_glassD2D;  // stable D2D view of the lifted WIC underlay
static ID2D1RenderTarget* g_glassD2DTarget = nullptr;
static IWICBitmap* g_glassD2DSource = nullptr;
static int g_gbX = 0, g_gbY = 0, g_gbW = 0, g_gbH = 0;   // ROI of g_glassBmp inside the logical frame
static UINT g_frameW = 0, g_frameH = 0;
static bool g_scrollFastPaint = false;     // this frame only moves scroll content; sidebar glass is reusable
static bool ControlMotionActive();
static HBITMAP g_presentDib = nullptr;     // persistent layered-window upload surface
static HDC g_presentDc = nullptr;
static void* g_presentBits = nullptr;
static int g_presentW = 0, g_presentH = 0;
static ComPtr<IDWriteTextFormat> g_tTitle, g_tLabel, g_tRowLabel, g_tValue, g_tSmall, g_tSide, g_tSideBold, g_tCenter, g_tCenterBold, g_tSideTitle, g_tPopup;
static std::wstring g_fontFamily;

static Config g_cfg;
static bool g_dirty = false;
static bool g_glassDirtyOnly = false;      // debounce timer: only the sidebar search glass changed
static int g_page = 1;   // open on Lock Screen Wallpaper by default
static int g_langIdx = 0, g_bgIdx = 0;
static std::wstring g_status;
static bool g_statusGood = true;
static ULONGLONG g_statusTick = 0;
static int g_focusId = -1;
static int g_hover = -1;
static int g_tlDown = -1;                 // traffic light currently held down (0 close, 1 minimize, 2 zoom)
static ComPtr<ID2D1StrokeStyle> g_tlStroke;
// Official 0kzh/glisse React controls, hosted over the right-hand content pane by WebView2.
static HWND g_wvHwnd = nullptr;
static ComPtr<ICoreWebView2Controller> g_wvController;
static ComPtr<ICoreWebView2> g_wv;
static bool g_wvReady = false;
static int g_dragUid = -1;
static bool g_searchPaintPosted = false;   // coalesce async partial repaints while dragging
static int g_popupUid = 0;                 // uid of the open popup menu on the wallpaper page (0 = none)
static D2D1_RECT_F g_wpPopupAnchor = D2D1::RectF(0, 0, 0, 0);
static int g_shotPopupUid = 0;             // --popup UID: offscreen preview of a wallpaper-page menu
static bool g_bgOnly = false;              // clean backdrop pass: draw page content only, no controls/menu

// Read-only font preview rendered by the product's own LockWindow in this process.  It uses
// the same current wallpaper still and liquid-glass clock as the lock screen; only the top
// band is drawn into the settings card.  It never loads or controls the running host/service.
static bool g_lockPreviewDirty = true;
static int g_lockPreviewKind = 0;          // 2 = font preview, 3 = full ordinary lock-screen style preview
static std::wstring g_fontPreviewTimeKey; // displayed minute/second of the cached preview
static std::wstring g_stylePreviewTimeKey;
static ComPtr<IWICBitmap> g_lockPreviewWic;
static ComPtr<ID2D1Bitmap> g_lockPreviewBmp;
static D2D1_RECT_F g_lockPreviewRect = {0, 0, 0, 0};
static bool g_lockPreviewFull = false;
static bool g_escapeAfterPreviewFull = false;
static LONG_PTR g_lockFullSavedStyle = 0, g_lockFullSavedExStyle = 0;
static WINDOWPLACEMENT g_lockFullSavedPlacement{sizeof(WINDOWPLACEMENT)};
static int g_styleMaxScroll = 0;
// Smooth wheel scrolling: wheel input advances a target, and a frame timer eases the
// displayed offset toward it on a curve instead of jumping one wheel notch at a time.
static float g_styleScrollPos = 0.f, g_styleScrollTarget = 0.f;
static ULONGLONG g_styleScrollTick = 0;
static bool g_styleScrollAnim = false;
static constexpr UINT_PTR kStyleScrollTimer = 1341;
static D2D1_RECT_F g_styleCardRect = {0, 0, 0, 0};

// Wallpaper-page popup menus: their own liquid-glass material (settings-only, persisted in
// data\PopupGlass.ini).  Kept out of Config on purpose so tuning a menu
// never changes the lock-screen host ABI or rewrites its LiquidGlass.ini.
struct PopupGlassParams {
    int blur = 3, refract = 93, bend = 72, dispersion = 0, height = 0, edge = 20;
    int tint = 0, tintDark = 8, lift = 149, bias = 0, rimLight = 32, rimDark = 0, rimWidth = 3;
    int glare = 4, top = 8, dim = 0;
    // Pure white veil inside the menu. 0..100 is its opacity in percent.
    int whiteMask = 49;
    // Settings-window title backdrop: linear-light blur, white veil and fade radius.
    int topBlur = 0, topWhiteMask = 50, topRadius = 59, topHeight = 9;
    // height / tint / tintDark / glare / top are fixed internal constants now:
    // they are not loaded, exposed as controls, or written back to PopupGlass.ini.
};
static PopupGlassParams SidebarGlassDefaults() {
    PopupGlassParams d;
    d.blur = 3; d.refract = 150; d.bend = 80; d.dispersion = 0; d.edge = 20;
    d.whiteMask = 72; d.rimLight = 32; d.rimWidth = 3; d.rimDark = 0;
    return d;
}
static PopupGlassParams g_sbg;
static bool g_sbgLoaded = false, g_sbgDirty = false;
static PopupGlassParams g_pg;
static void DrawTopGradientBlur();
static bool g_pgLoaded = false, g_pgDirty = false;
// Pure white veil inside the search capsule (0..100%).  The value lives in the
// settings-owned data\SearchGlassDev.ini sidecar, not in the lock-screen config ABI.
static constexpr int kSearchWhiteMaskDefault = 69;
static int g_searchWhiteMask = kSearchWhiteMaskDefault;
static std::wstring GlassDataDir() { return PathJoin(GetExeDir(), L"data"); }
static std::wstring PopupGlassPath() { return PathJoin(GlassDataDir(), L"PopupGlass.ini"); }
static std::wstring SidebarGlassPath() { return PathJoin(GlassDataDir(), L"SidebarGlass.ini"); }

// ---- lock-screen HD still snapshots (written by the host for dynamic video/Scene wallpapers) ----
// The cache is disposable: the host keeps the currently displayed still in memory and re-captures
// it on the next background load. These helpers only ever touch files in this dedicated folder.
static std::wstring DynamicCacheDir() {
    wchar_t pd[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    return std::wstring(n && n < MAX_PATH ? pd : L"C:\\ProgramData") + L"\\MacLockScreen\\cache\\dynamic";
}
static unsigned long long DynamicCacheBytes() {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(PathJoin(DynamicCacheDir(), L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    unsigned long long total = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            ULARGE_INTEGER sz{}; sz.LowPart = fd.nFileSizeLow; sz.HighPart = fd.nFileSizeHigh;
            total += sz.QuadPart;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return total;
}
static std::wstring CacheSizeText(unsigned long long bytes) {
    wchar_t buf[64]{};
    swprintf_s(buf, L"%.1f MB", (double)bytes / (1024.0 * 1024.0));
    return buf;
}
static int ClearDynamicCacheFiles() {
    const std::wstring dir = DynamicCacheDir();
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : 2;
    }
    bool failed = false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring file = PathJoin(dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
            SetFileAttributesW(file.c_str(), fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
        if (!DeleteFileW(file.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) failed = true;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return failed ? 2 : 0;
}
static bool RunElevatedCacheCleanup(DWORD& exitCode) {
    exitCode = 1;
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";                  // snapshots live in ProgramData and need administrator rights
    sei.lpFile = exe;
    sei.lpParameters = L"--clear-cache-helper";
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) return false;
    bool finished = WaitForSingleObject(sei.hProcess, 30000) == WAIT_OBJECT_0;
    if (finished) GetExitCodeProcess(sei.hProcess, &exitCode);
    CloseHandle(sei.hProcess);
    return finished;
}

// ---- About > Software service -----------------------------------------------------------
// The settings UI runs as the signed-in user. Starting/stopping the lock-screen guard needs
// administrator rights, so the button re-launches this same executable elevated with a
// windowless --service-helper argument. Stopping must also clean up the guard's child
// processes: the SCM only owns the launcher, while the guard child and the pre-warmed host
// are separate processes on the Winlogon desktop.
static const wchar_t* kGuardServiceName = L"MacLockScreenGuard";
static const int SVC_STATE_CHECKING = 102, SVC_STATE_NOT_INSTALLED = 100, SVC_STATE_UNKNOWN = 101;
static int g_serviceState = SVC_STATE_CHECKING;
static ULONGLONG g_serviceStateTick = 0;
static bool g_serviceBusy = false;

static int QueryGuardServiceState() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return SVC_STATE_UNKNOWN;
    SC_HANDLE svc = OpenServiceW(scm, kGuardServiceName, SERVICE_QUERY_STATUS);
    if (!svc) {
        const DWORD err = GetLastError();
        CloseServiceHandle(scm);
        return err == ERROR_SERVICE_DOES_NOT_EXIST ? SVC_STATE_NOT_INSTALLED : SVC_STATE_UNKNOWN;
    }
    SERVICE_STATUS_PROCESS ssp{};
    DWORD needed = 0;
    const BOOL ok = QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &needed);
    const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok ? (int)ssp.dwCurrentState : (err == ERROR_SERVICE_DOES_NOT_EXIST ? SVC_STATE_NOT_INSTALLED : SVC_STATE_UNKNOWN);
}
static void RefreshGuardServiceState(bool force) {
    const ULONGLONG now = GetTickCount64();
    if (!force && now - g_serviceStateTick < 700) return;
    g_serviceState = QueryGuardServiceState();
    g_serviceStateTick = now;
}
static DWORD WaitGuardServiceState(DWORD want, DWORD timeoutMs) {
    const ULONGLONG start = GetTickCount64();
    for (;;) {
        // Query through a fresh SCM handle: the old service handle can report ERROR_BROKEN_PIPE
        // as soon as the launcher exits, even though the service is already stopped.
        const int state = QueryGuardServiceState();
        if (state == (int)want) return ERROR_SUCCESS;
        if (want == SERVICE_RUNNING && state == SVC_STATE_NOT_INSTALLED) return ERROR_SERVICE_DOES_NOT_EXIST;
        if (GetTickCount64() - start >= timeoutMs) return ERROR_TIMEOUT;
        Sleep(150);
    }
}
static bool EnableServiceDebugPrivilege() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &tp.Privileges[0].Luid)) {
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok);
    return ok;
}

// The About switch is a master switch, not just an SCM start/stop button. Disabling must
// unregister the credential provider, remove cp_probe\probe.on, restore the user's original
// lock-screen policy and disable the service's boot start. Otherwise LogonUI would simply
// launch the custom lock screen again on the next lock / reboot.
static const wchar_t* kCredProviderKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}";
static const wchar_t* kCredClsidKey = L"SOFTWARE\\Classes\\CLSID\\{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}";
static const wchar_t* kCredInprocKey = L"SOFTWARE\\Classes\\CLSID\\{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}\\InprocServer32";
static const wchar_t* kPersonalizationPolicyKey = L"SOFTWARE\\Policies\\Microsoft\\Windows\\Personalization";
static DWORD SetRegistryString(HKEY root, const wchar_t* subkey, const wchar_t* name, const wchar_t* value) {
    HKEY key = nullptr;
    const LSTATUS st = RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) return (DWORD)st;
    const DWORD bytes = (DWORD)((wcslen(value) + 1) * sizeof(wchar_t));
    const LSTATUS set = RegSetValueExW(key, name, 0, REG_SZ, (const BYTE*)value, bytes);
    RegCloseKey(key);
    return (DWORD)set;
}
static DWORD SetRegistryDword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD value) {
    HKEY key = nullptr;
    const LSTATUS st = RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) return (DWORD)st;
    const LSTATUS set = RegSetValueExW(key, name, 0, REG_DWORD, (const BYTE*)&value, sizeof(value));
    RegCloseKey(key);
    return (DWORD)set;
}
static DWORD DeleteRegistryTree(HKEY root, const wchar_t* subkey) {
    const LSTATUS st = RegDeleteTreeW(root, subkey);
    if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
    return (DWORD)st;
}
static DWORD DeleteRegistryValue(HKEY root, const wchar_t* subkey, const wchar_t* name) {
    HKEY key = nullptr;
    const LSTATUS open = RegOpenKeyExW(root, subkey, 0, KEY_SET_VALUE, &key);
    if (open == ERROR_FILE_NOT_FOUND || open == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
    if (open != ERROR_SUCCESS) return (DWORD)open;
    const LSTATUS del = RegDeleteValueW(key, name);
    RegCloseKey(key);
    if (del == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    return (DWORD)del;
}
// Older installers recorded the pre-install value in scripts\install-state.json. Keep reading
// that legacy state so existing installations still restore the exact original policy.
static bool ReadLegacyInstallStatePolicy(bool& existed, DWORD& value) {
    existed = false;
    value = 0;
    std::wstring path = GetExeDir() + L"\\scripts\\install-state.json";
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto field = [&](const char* key, std::string& out) -> bool {
        const std::string needle = std::string("\"") + key + "\"";
        size_t pos = text.find(needle);
        if (pos == std::string::npos) return false;
        pos = text.find(':', pos + needle.size());
        if (pos == std::string::npos) return false;
        ++pos;
        while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) ++pos;
        const size_t begin = pos;
        while (pos < text.size() && text[pos] != ',' && text[pos] != '\r' && text[pos] != '\n' && text[pos] != '}' && text[pos] != ']') ++pos;
        out = text.substr(begin, pos - begin);
        while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
        return !out.empty();
    };
    std::string ex, val;
    if (!field("NoLockScreenExisted", ex) || !field("NoLockScreenValue", val)) return false;
    existed = (ex == "true" || ex == "True" || ex == "1");
    value = (DWORD)strtoul(val.c_str(), nullptr, 10);
    return true;
}
static std::wstring ServicePolicyStatePath() { return PathJoin(GlassDataDir(), L"ServiceState.ini"); }
static DWORD QueryLockScreenPolicy(bool& existed, DWORD& value) {
    existed = false;
    value = 0;
    HKEY key = nullptr;
    const LSTATUS open = RegOpenKeyExW(HKEY_LOCAL_MACHINE, kPersonalizationPolicyKey, 0, KEY_QUERY_VALUE, &key);
    if (open == ERROR_FILE_NOT_FOUND || open == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
    if (open != ERROR_SUCCESS) return (DWORD)open;
    DWORD type = 0, bytes = sizeof(value);
    const LSTATUS q = RegQueryValueExW(key, L"NoLockScreen", nullptr, &type, (BYTE*)&value, &bytes);
    RegCloseKey(key);
    if (q == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (q != ERROR_SUCCESS) return (DWORD)q;
    existed = true;
    if (type != REG_DWORD) value = 0;
    return ERROR_SUCCESS;
}
static bool ReadSavedPolicyState(bool& existed, DWORD& value) {
    const std::wstring path = ServicePolicyStatePath();
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        existed = GetPrivateProfileIntW(L"policy", L"existed", 0, path.c_str()) != 0;
        value = (DWORD)GetPrivateProfileIntW(L"policy", L"value", 0, path.c_str());
        return true;
    }
    return ReadLegacyInstallStatePolicy(existed, value);
}
static DWORD SaveOriginalPolicyStateIfNeeded() {
    bool existed = false;
    DWORD value = 0;
    if (ReadSavedPolicyState(existed, value)) return ERROR_SUCCESS;
    const DWORD q = QueryLockScreenPolicy(existed, value);
    if (q != ERROR_SUCCESS) return q;
    if (!CreateDirRecursive(GlassDataDir())) return ERROR_PATH_NOT_FOUND;
    const std::wstring path = ServicePolicyStatePath();
    WritePrivateProfileStringW(L"policy", L"existed", existed ? L"1" : L"0", path.c_str());
    WritePrivateProfileStringW(L"policy", L"value", std::to_wstring(value).c_str(), path.c_str());
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_HIDDEN);
    return ERROR_SUCCESS;
}
static DWORD RestoreOriginalLockScreenPolicy() {
    bool existed = false;
    DWORD value = 0;
    if (!ReadSavedPolicyState(existed, value)) {
        // No saved state: return to the Windows default rather than leaving our override.
        return DeleteRegistryValue(HKEY_LOCAL_MACHINE, kPersonalizationPolicyKey, L"NoLockScreen");
    }
    if (existed) return SetRegistryDword(HKEY_LOCAL_MACHINE, kPersonalizationPolicyKey, L"NoLockScreen", value);
    return DeleteRegistryValue(HKEY_LOCAL_MACHINE, kPersonalizationPolicyKey, L"NoLockScreen");
}
static DWORD RemoveLockScreenReplacement() {
    DWORD firstError = ERROR_SUCCESS;
    auto note = [&](DWORD err) { if (firstError == ERROR_SUCCESS && err != ERROR_SUCCESS) firstError = err; };
    const std::wstring probe = GetExeDir() + L"\\cp_probe\\probe.on";
    if (!DeleteFileW(probe.c_str())) {
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) note(err);
    }
    note(DeleteRegistryTree(HKEY_LOCAL_MACHINE, kCredInprocKey));
    note(DeleteRegistryTree(HKEY_LOCAL_MACHINE, kCredClsidKey));
    note(DeleteRegistryTree(HKEY_LOCAL_MACHINE, kCredProviderKey));
    note(RestoreOriginalLockScreenPolicy());
    return firstError;
}
static DWORD InstallLockScreenReplacement() {
    const std::wstring root = GetExeDir();
    const std::wstring dll = root + L"\\cp_probe\\MacLockScreenCP.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) return ERROR_FILE_NOT_FOUND;
    const std::wstring probe = root + L"\\cp_probe\\probe.on";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(h);
    DWORD err = SaveOriginalPolicyStateIfNeeded();
    if (err == ERROR_SUCCESS) err = SetRegistryString(HKEY_LOCAL_MACHINE, kCredProviderKey, nullptr, L"Mac-Lock-Screen Credential Provider");
    if (err == ERROR_SUCCESS) err = SetRegistryString(HKEY_LOCAL_MACHINE, kCredClsidKey, nullptr, L"MacLockScreen");
    if (err == ERROR_SUCCESS) err = SetRegistryString(HKEY_LOCAL_MACHINE, kCredInprocKey, nullptr, dll.c_str());
    if (err == ERROR_SUCCESS) err = SetRegistryString(HKEY_LOCAL_MACHINE, kCredInprocKey, L"ThreadingModel", L"Apartment");
    if (err == ERROR_SUCCESS) err = SetRegistryDword(HKEY_LOCAL_MACHINE, kPersonalizationPolicyKey, L"NoLockScreen", 1);
    if (err != ERROR_SUCCESS) RemoveLockScreenReplacement();
    return err;
}
static DWORD StartGuardService() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (!scm) return GetLastError();
    const std::wstring guardExe = GetExeDir() + L"\\MacLockScreenGuard.exe";
    const std::wstring guardBinPath = L"\"" + guardExe + L"\" --service";
    if (GetFileAttributesW(guardExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        CloseServiceHandle(scm);
        return ERROR_FILE_NOT_FOUND;
    }
    SC_HANDLE svc = OpenServiceW(scm, kGuardServiceName, SERVICE_START | SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG);
    bool created = false;
    if (!svc) {
        const DWORD err = GetLastError();
        if (err != ERROR_SERVICE_DOES_NOT_EXIST) {
            CloseServiceHandle(scm);
            return err;
        }
        // A fresh portable copy has no installer: the About switch creates the service itself.
        svc = CreateServiceW(scm, kGuardServiceName, L"Mac-LockScreen Guard",
                             SERVICE_START | SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG,
                             SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                             guardBinPath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
        if (!svc) {
            const DWORD createErr = GetLastError();
            CloseServiceHandle(scm);
            return createErr;
        }
        created = true;
    }
    DWORD result = ERROR_SUCCESS;
    // Existing services may have been disabled by the master switch. Restore automatic startup
    // and refresh the binary path so a portable folder can be moved while the switch is off.
    if (!created && !ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE,
                              guardBinPath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
        result = GetLastError();
    }
    if (result == ERROR_SUCCESS && !StartServiceW(svc, 0, nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_SERVICE_ALREADY_RUNNING) result = err;
    }
    if (result == ERROR_SUCCESS) result = WaitGuardServiceState(SERVICE_RUNNING, 20000);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return result;
}
struct GuardProcEntry { DWORD pid = 0, ppid = 0; std::wstring name; };
static std::vector<GuardProcEntry> SnapshotGuardProcesses() {
    std::vector<GuardProcEntry> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            GuardProcEntry e;
            e.pid = pe.th32ProcessID;
            e.ppid = pe.th32ParentProcessID;
            e.name = pe.szExeFile;
            out.push_back(e);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}
static std::wstring GuardProcessCommandLine(DWORD pid) {
    std::wstring cmd;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return cmd;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    using NtQueryInformationProcessFn = LONG (NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    auto fn = nt ? (NtQueryInformationProcessFn)GetProcAddress(nt, "NtQueryInformationProcess") : nullptr;
    if (fn) {
        __declspec(align(8)) BYTE buf[4096]{};
        ULONG ret = 0;
        if (fn(h, 60 /*ProcessCommandLineInformation*/, buf, sizeof(buf), &ret) >= 0) {
            struct CommandLineString { USHORT length; USHORT maximumLength; PVOID buffer; };
            const CommandLineString* us = (const CommandLineString*)buf;
            if (us->buffer && us->length && us->length < sizeof(buf))
                cmd.assign((const wchar_t*)us->buffer, us->length / sizeof(wchar_t));
        }
    }
    CloseHandle(h);
    return cmd;
}
static bool TerminateGuardPid(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        const DWORD err = GetLastError();
        return err == ERROR_INVALID_PARAMETER;   // already exited
    }
    const BOOL ok = TerminateProcess(h, 0);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    if (WaitForSingleObject(h, 4000) == WAIT_OBJECT_0) err = ERROR_SUCCESS;
    else if (err == ERROR_SUCCESS) err = ERROR_TIMEOUT;
    CloseHandle(h);
    return err == ERROR_SUCCESS;
}
static DWORD StopGuardService() {
    EnableServiceDebugPrivilege();   // guard child and warm host run with a Winlogon token
    // Record the pre-warmed host before stopping the launcher (its parent is the guard child).
    const std::vector<GuardProcEntry> before = SnapshotGuardProcesses();
    std::vector<DWORD> guardPids, warmPids;
    for (const auto& e : before) {
        if (_wcsicmp(e.name.c_str(), L"MacLockScreenGuard.exe") == 0) guardPids.push_back(e.pid);
    }
    for (const auto& e : before) {
        if (_wcsicmp(e.name.c_str(), L"MacLockScreen.exe") != 0) continue;
        const bool childOfGuard = std::find(guardPids.begin(), guardPids.end(), e.ppid) != guardPids.end();
        const std::wstring cmd = childOfGuard ? std::wstring() : GuardProcessCommandLine(e.pid);
        if (childOfGuard || cmd.find(L"--warm") != std::wstring::npos) warmPids.push_back(e.pid);
    }

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return GetLastError();
    SC_HANDLE svc = OpenServiceW(scm, kGuardServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG);
    if (!svc) {
        const DWORD err = GetLastError();
        CloseServiceHandle(scm);
        if (err != ERROR_SERVICE_DOES_NOT_EXIST) return err;
        // No service object (for example after uninstall): still remove any stale CP registration.
        return RemoveLockScreenReplacement();
    }
    DWORD result = ERROR_SUCCESS;
    // Make sure the guard cannot come back at the next boot. The service stays installed so the
    // About switch can enable it again; only its automatic startup is disabled here.
    if (!ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE,
                              nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
        result = GetLastError();
    }
    SERVICE_STATUS ss{};
    if (result != ERROR_SUCCESS) {
        // Error already recorded above.
    } else if (!QueryServiceStatus(svc, &ss)) result = GetLastError();
    else if (ss.dwCurrentState != SERVICE_STOPPED) {
        if (!ControlService(svc, SERVICE_CONTROL_STOP, &ss)) {
            const DWORD err = GetLastError();
            // The launcher exits as soon as it accepts STOP, so the RPC can end with
            // ERROR_BROKEN_PIPE before ControlService returns. The fresh state poll below
            // is authoritative; do not skip the child-process cleanup because of that.
            if (err != ERROR_SERVICE_NOT_ACTIVE && err != ERROR_SERVICE_CANNOT_ACCEPT_CTRL && err != ERROR_BROKEN_PIPE) result = err;
        }
        if (result == ERROR_SUCCESS) result = WaitGuardServiceState(SERVICE_STOPPED, 20000);
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (result != ERROR_SUCCESS) return result;

    // SCM has stopped the service launcher. Remove its surviving guard children and every
    // pre-warmed host. A guard may spawn its warm host in the tiny window between our first
    // snapshot and the service stopping, so terminate guards first and sweep again until no
    // guard child or warm host remains. Remember every guard PID to recognise late children.
    std::vector<DWORD> allGuardPids = guardPids;
    for (int pass = 0; pass < 6; ++pass) {
        bool found = false;
        const std::vector<GuardProcEntry> now = SnapshotGuardProcesses();
        for (const auto& e : now) {
            if (_wcsicmp(e.name.c_str(), L"MacLockScreenGuard.exe") == 0) {
                found = true;
                if (std::find(allGuardPids.begin(), allGuardPids.end(), e.pid) == allGuardPids.end()) allGuardPids.push_back(e.pid);
                if (!TerminateGuardPid(e.pid)) result = ERROR_ACCESS_DENIED;
            }
        }
        const std::vector<GuardProcEntry> hosts = SnapshotGuardProcesses();
        for (const auto& e : hosts) {
            if (_wcsicmp(e.name.c_str(), L"MacLockScreen.exe") != 0) continue;
            const bool wasWarm = std::find(warmPids.begin(), warmPids.end(), e.pid) != warmPids.end();
            const bool childOfGuard = std::find(allGuardPids.begin(), allGuardPids.end(), e.ppid) != allGuardPids.end();
            if (wasWarm || childOfGuard || GuardProcessCommandLine(e.pid).find(L"--warm") != std::wstring::npos) {
                found = true;
                if (!TerminateGuardPid(e.pid)) result = ERROR_ACCESS_DENIED;
            }
        }
        if (!found) break;
        Sleep(80);
    }
    if (result == ERROR_SUCCESS) result = RemoveLockScreenReplacement();
    return result;
}
static bool RunElevatedServiceHelper(const wchar_t* verb, DWORD& exitCode) {
    exitCode = 1;
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    const std::wstring params = std::wstring(L"--service-helper ") + verb;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) return false;
    const bool finished = WaitForSingleObject(sei.hProcess, 45000) == WAIT_OBJECT_0;
    if (finished) GetExitCodeProcess(sei.hProcess, &exitCode);
    CloseHandle(sei.hProcess);
    return finished;
}
static bool DrawPopupLiquidGlass(const D2D1_RECT_F& rc, float radius, int previewBg = 0);
static bool DrawSidebarLiquidGlass(const D2D1_RECT_F& rc, float radius, int previewBg = 0);
static void LoadPopupGlass() {
    if (g_pgLoaded) return;
    g_pgLoaded = true;
    std::wstring path = PopupGlassPath();
    // Compatibility with older portable copies; the next save migrates it into data\.
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const std::wstring legacy = PathJoin(GetExeDir(), L"PopupGlass.ini");
        if (GetFileAttributesW(legacy.c_str()) != INVALID_FILE_ATTRIBUTES) path = legacy;
    }
    PopupGlassParams d;
    const bool hasProfile = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    g_pg.blur = GetPrivateProfileIntW(L"popup", L"blur", d.blur, path.c_str());
    g_pg.refract = GetPrivateProfileIntW(L"popup", L"refract", d.refract, path.c_str());
    g_pg.bend = GetPrivateProfileIntW(L"popup", L"bend", d.bend, path.c_str());
    g_pg.dispersion = GetPrivateProfileIntW(L"popup", L"dispersion", d.dispersion, path.c_str());
    g_pg.edge = GetPrivateProfileIntW(L"popup", L"edge", d.edge, path.c_str());
    g_pg.lift = GetPrivateProfileIntW(L"popup", L"lift", d.lift, path.c_str());
    int storedMask = GetPrivateProfileIntW(L"popup", L"white_mask", -1, path.c_str());
    if (storedMask >= 0) {
        g_pg.whiteMask = storedMask;
    } else if (hasProfile) {
        // Migrate the old brightness gain (+34% for lift=134) to the same amount of white veil.
        g_pg.whiteMask = (g_pg.lift > 100) ? (g_pg.lift - 100) : 0;
    } else {
        g_pg.whiteMask = d.whiteMask;
    }
    g_pg.bias = GetPrivateProfileIntW(L"popup", L"bias", d.bias, path.c_str());
    g_pg.rimLight = GetPrivateProfileIntW(L"popup", L"rim_light", d.rimLight, path.c_str());
    g_pg.rimDark = GetPrivateProfileIntW(L"popup", L"rim_dark", d.rimDark, path.c_str());
    g_pg.rimWidth = GetPrivateProfileIntW(L"popup", L"rim_width", d.rimWidth, path.c_str());
    g_pg.dim = GetPrivateProfileIntW(L"popup", L"dim", d.dim, path.c_str());
    g_pg.topBlur = GetPrivateProfileIntW(L"popup", L"top_blur", d.topBlur, path.c_str());
    g_pg.topWhiteMask = GetPrivateProfileIntW(L"popup", L"top_white_mask", d.topWhiteMask, path.c_str());
    g_pg.topRadius = GetPrivateProfileIntW(L"popup", L"top_radius", d.topRadius, path.c_str());
    g_pg.topHeight = GetPrivateProfileIntW(L"popup", L"top_height", d.topHeight, path.c_str());
    g_pg.blur = std::max(0, std::min(40, g_pg.blur));
    g_pg.refract = std::max(0, std::min(150, g_pg.refract));
    g_pg.bend = std::max(0, std::min(80, g_pg.bend));
    g_pg.dispersion = std::max(0, std::min(100, g_pg.dispersion));
    g_pg.edge = std::max(0, std::min(60, g_pg.edge));
    g_pg.lift = std::max(0, std::min(400, g_pg.lift));
    g_pg.whiteMask = std::max(0, std::min(100, g_pg.whiteMask));
    g_pg.bias = std::max(0, std::min(30, g_pg.bias));
    g_pg.rimLight = std::max(0, std::min(300, g_pg.rimLight));
    g_pg.rimDark = std::max(0, std::min(100, g_pg.rimDark));
    g_pg.rimWidth = std::max(0, std::min(120, g_pg.rimWidth));
    g_pg.dim = std::max(0, std::min(60, g_pg.dim));
    g_pg.topBlur = std::max(0, std::min(40, g_pg.topBlur));
    g_pg.topWhiteMask = std::max(0, std::min(100, g_pg.topWhiteMask));
    g_pg.topRadius = std::max(0, std::min(400, g_pg.topRadius));
    g_pg.topHeight = std::max(0, std::min(400, g_pg.topHeight));
}
static void SavePopupGlass() {
    const std::wstring path = PopupGlassPath();
    CreateDirRecursive(GlassDataDir());
    // Rewrite from scratch so removed legacy keys do not linger in the profile.
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(path.c_str());
    auto put = [&](const wchar_t* key, int value) {
        WritePrivateProfileStringW(L"popup", key, std::to_wstring(value).c_str(), path.c_str());
    };
    put(L"blur", g_pg.blur); put(L"refract", g_pg.refract); put(L"bend", g_pg.bend);
    put(L"dispersion", g_pg.dispersion); put(L"edge", g_pg.edge); put(L"lift", g_pg.lift);
    put(L"white_mask", g_pg.whiteMask);
    put(L"bias", g_pg.bias); put(L"rim_light", g_pg.rimLight); put(L"rim_width", g_pg.rimWidth);
    put(L"dim", g_pg.dim); put(L"rim_dark", g_pg.rimDark);
    put(L"top_blur", g_pg.topBlur); put(L"top_white_mask", g_pg.topWhiteMask); put(L"top_radius", g_pg.topRadius);
    put(L"top_height", g_pg.topHeight);
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_HIDDEN);
}

static void LoadSidebarGlass() {
    if (g_sbgLoaded) return;
    g_sbgLoaded = true;
    const std::wstring path = SidebarGlassPath();
    const PopupGlassParams d = SidebarGlassDefaults();
    g_sbg.blur = GetPrivateProfileIntW(L"sidebar", L"blur", d.blur, path.c_str());
    g_sbg.refract = GetPrivateProfileIntW(L"sidebar", L"refract", d.refract, path.c_str());
    g_sbg.bend = GetPrivateProfileIntW(L"sidebar", L"bend", d.bend, path.c_str());
    g_sbg.dispersion = GetPrivateProfileIntW(L"sidebar", L"dispersion", d.dispersion, path.c_str());
    g_sbg.edge = GetPrivateProfileIntW(L"sidebar", L"edge", d.edge, path.c_str());
    g_sbg.whiteMask = GetPrivateProfileIntW(L"sidebar", L"white_mask", d.whiteMask, path.c_str());
    g_sbg.rimLight = GetPrivateProfileIntW(L"sidebar", L"rim_light", d.rimLight, path.c_str());
    g_sbg.rimDark = GetPrivateProfileIntW(L"sidebar", L"rim_dark", d.rimDark, path.c_str());
    g_sbg.rimWidth = GetPrivateProfileIntW(L"sidebar", L"rim_width", d.rimWidth, path.c_str());
    g_sbg.blur = std::max(0, std::min(40, g_sbg.blur));
    g_sbg.refract = std::max(0, std::min(150, g_sbg.refract));
    g_sbg.bend = std::max(0, std::min(80, g_sbg.bend));
    g_sbg.dispersion = std::max(0, std::min(100, g_sbg.dispersion));
    g_sbg.edge = std::max(0, std::min(60, g_sbg.edge));
    g_sbg.whiteMask = std::max(0, std::min(100, g_sbg.whiteMask));
    g_sbg.rimLight = std::max(0, std::min(300, g_sbg.rimLight));
    g_sbg.rimDark = std::max(0, std::min(100, g_sbg.rimDark));
    g_sbg.rimWidth = std::max(0, std::min(120, g_sbg.rimWidth));
}
static void SaveSidebarGlass() {
    const std::wstring path = SidebarGlassPath();
    CreateDirRecursive(GlassDataDir());
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(path.c_str());
    auto put = [&](const wchar_t* key, int value) {
        WritePrivateProfileStringW(L"sidebar", key, std::to_wstring(value).c_str(), path.c_str());
    };
    put(L"blur", g_sbg.blur); put(L"refract", g_sbg.refract); put(L"bend", g_sbg.bend);
    put(L"dispersion", g_sbg.dispersion); put(L"edge", g_sbg.edge);
    put(L"white_mask", g_sbg.whiteMask); put(L"rim_light", g_sbg.rimLight);
    put(L"rim_width", g_sbg.rimWidth); put(L"rim_dark", g_sbg.rimDark);
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_HIDDEN);
}

static std::wstring SearchDevGlassPath() { return PathJoin(GlassDataDir(), L"SearchGlassDev.ini"); }
static void LoadSearchDevGlass() {
    const std::wstring path = SearchDevGlassPath();
    int mask = GetPrivateProfileIntW(L"search", L"white_mask", -1, path.c_str());
    if (mask < 0) mask = g_searchWhiteMask;
    g_searchWhiteMask = std::max(0, std::min(100, mask));
}
static void SaveSearchDevGlass() {
    const std::wstring path = SearchDevGlassPath();
    CreateDirRecursive(GlassDataDir());
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    const std::wstring value = std::to_wstring(std::max(0, std::min(100, g_searchWhiteMask)));
    WritePrivateProfileStringW(L"search", L"white_mask", value.c_str(), path.c_str());
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_HIDDEN);
}

// ---- debug-mode gate (settings-only; never touches the lock-screen config/ABI)

static const wchar_t* kBgModes[4] = {L"system", L"image", L"we", L"color"};

// ---- font page state
static int g_fontSlot = 0;                 // 0 = clock font, 1 = text font
static std::vector<std::wstring> g_fonts;  // installed system font family names
static bool g_fontsLoaded = false;
static std::wstring g_fontQuery;
static bool g_fontFocus = false;
static bool g_offscreenShot = false;       // --shot: paint a simulated defocused desktop behind the glass island
static std::wstring g_sideQuery;           // sidebar search text
static bool g_sideFocus = false;
static int g_searchScroll = 0;             // first visible row in the floating search-results menu
static int g_searchMaxScroll = 0;
static int g_searchVisibleRows = 0;
static int g_searchTotalRows = 0;
static D2D1_RECT_F g_searchMenuRect = D2D1::RectF(0, 0, 0, 0);
static float g_searchTrackTop = 0, g_searchTrackBottom = 0;
static int g_jumpUid = 0;                  // setting highlighted briefly after jumping from search
static int g_fontScroll = 0;
static D2D1_RECT_F g_fontListRect = D2D1::RectF(0, 0, 0, 0);
static int g_fontViewCount = 0;
static int g_fontVisibleRows = 0;
static float g_fontTrackTop = 0, g_fontTrackBottom = 0;

// ---- Wallpaper Engine picker state (background page, mode = we)
struct WeWallpaper {
    std::wstring dir;
    std::wstring title;
    std::wstring type;
    std::wstring preview;
    std::wstring dependency;   // preset parent item id (when project.json omits type)
    std::wstring legacyFile;   // old official projects use a JSON scene file without type
    Microsoft::WRL::ComPtr<ID2D1Bitmap> thumb;   // lazily decoded preview thumbnail (render-target bound)
    bool thumbTried = false;
    bool thumbFailed = false;
};
static std::vector<WeWallpaper> g_weItems;
static bool g_weLoaded = false;
static std::wstring g_weLoadedDir;
static int g_weScroll = 0;                 // legacy first-column hint (layout is horizontal now)
static std::wstring g_weQuery;             // wallpaper grid search text
static int g_weMaxScroll = 0;              // horizontal travel in logical pixels
static D2D1_RECT_F g_weListRect = D2D1::RectF(0, 0, 0, 0);
static int g_weViewCount = 0;
static int g_weVisibleRows = 0;
static float g_weTrackTop = 0, g_weTrackBottom = 0;
// Horizontal type lanes.  Three populated kinds (the usual scene/video/web
// library) get generous previews; if an "other" kind also exists, all four are
// compacted just enough to keep every lane inside the same viewport.  These
// dimensions drive both thumbnail decoding and painting.
static float kWeTileW = 154.f;
static constexpr float kWeTileAspect = 0.5625f;
static float kWeTileH = 99.f;
static constexpr float kWeGapX = 14.f;
static constexpr float kWeHeadingH = 20.f;
static constexpr float kWeHeadingGap = 10.f;
static constexpr float kWeTitleH = 17.f;
static float kWeLaneGap = 30.f;
static float kWeLaneH = kWeHeadingH + kWeHeadingGap + kWeTileH + kWeTitleH + kWeLaneGap;
static void WeThumbTargetSize(int& tw, int& th) {
    tw = (int)(kWeTileW * 1.3f);
    th = (int)(kWeTileH * 1.3f);
}

// Smooth wheel scrolling for every list.  Wheel input advances a target; a frame timer
// eases the fractional position toward it with a frame-rate independent ease-out curve.
struct SmoothScrollState {
    float pos = 0.f, target = 0.f;
    ULONGLONG tick = 0;
    bool anim = false;
};
static SmoothScrollState g_searchSmooth, g_fontSmooth;
// Every wallpaper shelf scrolls on its own, so wheeling one row leaves the others still.
static SmoothScrollState g_weSmooth[4];
static float g_weLaneMaxScroll[4] = {};
static D2D1_RECT_F g_weLaneWheelRect[4] = {};
static float g_weRowStep = 80.f;
static void ResetSmoothScroll(SmoothScrollState& s) { s.pos = 0.f; s.target = 0.f; s.tick = 0; s.anim = false; }
static void ResetWeSmoothScrolls() {
    for (auto& s : g_weSmooth) ResetSmoothScroll(s);
}
static bool WeLanesAnimating() {
    for (const auto& s : g_weSmooth) if (s.anim) return true;
    return false;
}
static bool WeLanesTravelling() {
    for (const auto& s : g_weSmooth) if (s.anim && s.pos > 0.001f) return true;
    return false;
}
static void ClampSmoothScroll(SmoothScrollState& s, float maxPx) {
    maxPx = std::max(0.f, maxPx);
    s.target = std::max(0.f, std::min(maxPx, s.target));
    s.pos = std::max(0.f, std::min(maxPx, s.pos));
    if (s.anim && fabsf(s.target - s.pos) < 0.05f) { s.pos = s.target; s.anim = false; }
}
static void WheelSmoothScroll(SmoothScrollState& s, float deltaPx, float maxPx) {
    maxPx = std::max(0.f, maxPx);
    if (!s.anim) {
        s.pos = std::max(0.f, std::min(maxPx, s.pos));
        s.target = s.pos;
        s.tick = GetTickCount64();
    }
    s.target = std::max(0.f, std::min(maxPx, s.target + deltaPx));
    if (fabsf(s.target - s.pos) < 0.05f) {
        s.pos = s.target;
        s.anim = false;
    } else {
        // Start from the current position and let the timer animate every pixel of the travel.
        s.anim = true;
        // Re-arm unconditionally: the shared timer may have been stopped by another pane.
        SetTimer(g_hwnd, kStyleScrollTimer, 15, nullptr);
        g_scrollFastPaint = true;
        InvalidateRect(g_hwnd, nullptr, FALSE);
    }
}
static bool StepSmoothScroll(SmoothScrollState& s, ULONGLONG now) {
    if (fabsf(s.target - s.pos) < 0.05f) { s.pos = s.target; s.anim = false; return false; }
    float dt = s.tick ? (float)(now - s.tick) * 0.001f : 0.015f;
    s.tick = now;
    if (dt > 0.05f) dt = 0.05f;
    const float k = 1.f - expf(-dt * 22.f);
    s.pos += (s.target - s.pos) * k;
    if (fabsf(s.target - s.pos) < 0.05f) { s.pos = s.target; s.anim = false; }
    else s.anim = true;
    return true;
}

// The sidebar navigation uses its own vertical motion. A short list has no in-range
// travel, so wheel input stretches the list with rubber-band resistance; after input
// stops it eases back to the in-range position. Longer lists still scroll normally.
struct SidebarNavMotion {
    float pos = 0.f;       // scrollTop: positive carries rows upward
    float logical = 0.f;   // in-range scroll position
    float pull = 0.f;      // raw out-of-range distance
    float target = 0.f;
    ULONGLONG tick = 0, lastWheel = 0;
    bool anim = false;
};
static SidebarNavMotion g_sidebarNavMotion;
static D2D1_RECT_F g_sidebarNavViewport = {0, 0, 0, 0};
static float g_sidebarNavMaxScroll = 0.f;
static float SidebarNavRubber(float pull, float extent) {
    const float limit = std::max(24.f, std::min(68.f, extent * 0.12f));
    return limit * pull / (limit + fabsf(pull));
}
static bool SidebarNavAnimating() { return g_sidebarNavMotion.anim; }
static void SidebarNavWheel(float deltaPx) {
    SidebarNavMotion& m = g_sidebarNavMotion;
    const ULONGLONG now = GetTickCount64();
    if (!m.anim) {
        m.pos = m.target;
        m.tick = now;
    }
    m.lastWheel = now;
    float next = m.logical + m.pull + deltaPx;
    const float maxPx = std::max(0.f, g_sidebarNavMaxScroll);
    if (next < 0.f) {
        m.logical = 0.f;
        m.pull = next;
    } else if (next > maxPx) {
        m.logical = maxPx;
        m.pull = next - maxPx;
    } else {
        m.logical = next;
        m.pull = 0.f;
    }
    const float extent = std::max(1.f, g_sidebarNavViewport.bottom - g_sidebarNavViewport.top);
    m.target = m.logical + SidebarNavRubber(m.pull, extent);
    m.anim = true;
    SetTimer(g_hwnd, kStyleScrollTimer, 15, nullptr);
    g_scrollFastPaint = true;
    InvalidateRect(g_hwnd, nullptr, FALSE);
}
static bool StepSidebarNavMotion(ULONGLONG now) {
    SidebarNavMotion& m = g_sidebarNavMotion;
    if (!m.anim) return false;
    if (m.pull != 0.f && now - m.lastWheel > 72) {
        m.pull = 0.f;
        m.target = m.logical;
    }
    float dt = m.tick ? (float)(now - m.tick) * 0.001f : 0.015f;
    m.tick = now;
    if (dt > 0.05f) dt = 0.05f;
    const bool returning = m.pull == 0.f;
    const float k = 1.f - expf(-dt * (returning ? 17.f : 24.f));
    m.pos += (m.target - m.pos) * k;
    if (fabsf(m.target - m.pos) < 0.04f) {
        m.pos = m.target;
        if (returning) m.anim = false;
    }
    return true;
}


enum HitKind { H_TRAFFIC, H_SIDEBAR, H_TOGGLE, H_CHOICE, H_SLIDER, H_TEXT, H_BUTTON, H_FONTSLOT, H_FONTITEM, H_FONTSCROLL, H_FONTSEARCH, H_SIDESEARCH, H_SEARCHITEM, H_SEARCHSCROLL,
               H_WEITEM, H_WESCROLL, H_WEFOLLOW, H_DROPDOWN, H_POPUPITEM, H_FOLDERPICK };

struct Hit {
    int kind = 0;
    int uid = 0;
    int arg = 0;
    D2D1_RECT_F r = D2D1::RectF(0, 0, 0, 0);
    void* ptr = nullptr;
    double mn = 0, mx = 1;
};

static Hit g_dragHit;

struct Row {
    int type = 0; // 0 toggle, 1 choice, 2 slider, 3 text, 4 button
    int uid = 0;
    std::wstring label;
    std::wstring hint;
    bool* pb = nullptr;
    int* pi = nullptr;
    double* pd = nullptr;
    std::wstring* ps = nullptr;
    double mn = 0, mx = 1;
    std::vector<std::wstring> opts;
    int action = 0;
};

static std::vector<Hit> g_hits;
static std::vector<Hit> g_hitsPrev;       // hit map of the last painted frame (used while painting)
// Fast wallpaper-shelf scrolling: the page outside the moving shelves is rendered
// once into a reusable WIC pixmap.  Wheel frames restore that exact page-only base and
// redraw only the shelves, instead of rebuilding every static control, preview and text.
static bool g_weSuppressGridPaint = false;
static bool g_weBaseValid = false;
static int g_weBaseW = 0, g_weBaseH = 0;
static float g_weBaseCx = 0.f, g_weBaseCw = 0.f, g_weBaseY = 0.f;
static std::vector<BYTE> g_weBasePixels;
static std::vector<Hit> g_weBaseHits;
static void InvalidateWePaintCache() { g_weBaseValid = false; }
static bool SnapshotWePaintBase() {
    if (!g_frameBmp || g_frameW == 0 || g_frameH == 0) return false;
    ComPtr<IWICBitmapLock> sl;
    WICRect rc = {0, 0, (INT)g_frameW, (INT)g_frameH};
    if (FAILED(g_frameBmp->Lock(&rc, WICBitmapLockRead, &sl))) return false;
    UINT stride = 0, cb = 0; BYTE* sp = nullptr;
    if (FAILED(sl->GetStride(&stride)) || FAILED(sl->GetDataPointer(&cb, &sp)) || !sp || cb < (size_t)stride * g_frameH) return false;
    g_weBaseW = g_frameW; g_weBaseH = g_frameH;
    const size_t rowBytes = (size_t)g_frameW * 4;
    g_weBasePixels.resize(rowBytes * (size_t)g_frameH);
    for (int y = 0; y < g_frameH; ++y)
        memcpy(g_weBasePixels.data() + rowBytes * (size_t)y, sp + (size_t)stride * (size_t)y, rowBytes);
    return true;
}
static bool RestoreWePaintBase() {
    if (!g_frameBmp || !g_weBaseValid || g_weBaseW != (int)g_frameW || g_weBaseH != (int)g_frameH) return false;
    ComPtr<IWICBitmapLock> sl;
    WICRect rc = {0, 0, (INT)g_frameW, (INT)g_frameH};
    if (FAILED(g_frameBmp->Lock(&rc, WICBitmapLockWrite, &sl))) return false;
    UINT stride = 0, cb = 0; BYTE* sp = nullptr;
    if (FAILED(sl->GetStride(&stride)) || FAILED(sl->GetDataPointer(&cb, &sp)) || !sp || cb < (size_t)stride * g_frameH) return false;
    const size_t rowBytes = (size_t)g_frameW * 4;
    for (int y = 0; y < g_frameH; ++y)
        memcpy(sp + (size_t)stride * (size_t)y, g_weBasePixels.data() + rowBytes * (size_t)y, rowBytes);
    return true;
}


static std::wstring L(const wchar_t* zh, const wchar_t* en) { return I18nText(g_langId, zh, en); }

static D2D1_COLOR_F Col(float r, float g, float b, float a = 1.0f) { return D2D1::ColorF(r, g, b, a); }
static D2D1_COLOR_F Hex(unsigned rgb) { return D2D1::ColorF((UINT32)rgb, 1.0f); }

static D2D1_RECT_F SidebarGlassRect() {
    return D2D1::RectF(kGlassInset, kGlassTop, kSideW - kGlassInset, g_layoutH - kGlassBottomGap);
}

// Anti-aliased rounded-rectangle clip for layers drawn inside the floating card.
// (An axis-aligned clip leaves square corners poking out of the rounded glass.)
static bool PushRoundedClip(const D2D1_RECT_F& rc, float radius, ComPtr<ID2D1Layer>& layer) {
    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    if (FAILED(g_d2d->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rc, radius, radius), &geo))) return false;
    if (FAILED(g_rt->CreateLayer(&layer))) return false;
    D2D1_LAYER_PARAMETERS lp{};
    lp.contentBounds = D2D1::InfiniteRect();
    lp.geometricMask = geo.Get();
    lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
    lp.maskTransform = D2D1::Matrix3x2F::Identity();
    lp.opacity = 1.0f;
    lp.opacityBrush = nullptr;
    lp.layerOptions = D2D1_LAYER_OPTIONS_NONE;
    g_rt->PushLayer(lp, layer.Get());
    return true;
}

// ------------------------------------------------------------------ drawing helpers

static void FillRect(float l, float t, float r, float b, const D2D1_COLOR_F& c, float radius = 0.f) {
    g_brush->SetColor(c);
    D2D1_RECT_F rc = D2D1::RectF(l, t, r, b);
    if (radius > 0.f) g_rt->FillRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), g_brush.Get());
    else g_rt->FillRectangle(rc, g_brush.Get());
}

// Continuous-curvature ("squircle") rounded fill.  Unlike a circular arc, the corner
// eases in and out of the straight edges the way macOS/iOS shapes do, which reads softer
// without simply making the corner a bigger circle.  Here n=5 superellipse quadrants.
static void FillMacRounded(float l, float t, float r, float b, float rad, const D2D1_COLOR_F& c) {
    if (rad <= 0.f) { FillRect(l, t, r, b, c); return; }
    ComPtr<ID2D1PathGeometry> pg;
    if (FAILED(g_d2d->CreatePathGeometry(&pg))) { FillRect(l, t, r, b, c, rad); return; }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(pg->Open(&sink))) { FillRect(l, t, r, b, c, rad); return; }
    const float e = 2.0f / 5.0f;
    const float step = 1.57079632679f / 20.0f;
    auto curv = [e](float v) { return powf(std::max(0.0f, v), e); };
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(D2D1::Point2F(l + rad, t), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(r - rad, t));
    for (int i = 1; i <= 20; ++i) {   // top-right: top -> right
        float a = step * i, s = curv(sinf(a)), co = curv(cosf(a));
        sink->AddLine(D2D1::Point2F(r - rad + rad * s, t + rad - rad * co));
    }
    sink->AddLine(D2D1::Point2F(r, b - rad));
    for (int i = 1; i <= 20; ++i) {   // bottom-right: right -> bottom
        float a = step * i, s = curv(sinf(a)), co = curv(cosf(a));
        sink->AddLine(D2D1::Point2F(r - rad + rad * co, b - rad + rad * s));
    }
    sink->AddLine(D2D1::Point2F(l + rad, b));
    for (int i = 1; i <= 20; ++i) {   // bottom-left: bottom -> left
        float a = step * i, s = curv(sinf(a)), co = curv(cosf(a));
        sink->AddLine(D2D1::Point2F(l + rad - rad * s, b - rad + rad * co));
    }
    sink->AddLine(D2D1::Point2F(l, t + rad));
    for (int i = 1; i <= 20; ++i) {   // top-left: left -> top
        float a = step * i, s = curv(sinf(a)), co = curv(cosf(a));
        sink->AddLine(D2D1::Point2F(l + rad - rad * co, t + rad - rad * s));
    }
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    g_brush->SetColor(c);
    g_rt->FillGeometry(pg.Get(), g_brush.Get());
}

static void StrokeRect(float l, float t, float r, float b, const D2D1_COLOR_F& c, float radius = 0.f, float w = 1.f) {
    g_brush->SetColor(c);
    D2D1_RECT_F rc = D2D1::RectF(l, t, r, b);
    if (radius > 0.f) g_rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), g_brush.Get(), w);
    else g_rt->DrawRectangle(rc, g_brush.Get(), w);
}

static void Text(IDWriteTextFormat* f, const std::wstring& s, float l, float t, float r, float b, const D2D1_COLOR_F& c) {
    if (s.empty()) return;
    g_brush->SetColor(c);
    g_rt->DrawText(s.c_str(), (UINT32)s.size(), f, D2D1::RectF(l, t, r, b), g_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

static void AddHit(int kind, int uid, int arg, D2D1_RECT_F r, void* ptr = nullptr, double mn = 0, double mx = 1) {
    Hit h;
    h.kind = kind;
    h.uid = uid;
    h.arg = arg;
    h.r = r;
    h.ptr = ptr;
    h.mn = mn;
    h.mx = mx;
    g_hits.push_back(h);
}

static int HitIndexAt(float x, float y) {
    for (int i = (int)g_hits.size() - 1; i >= 0; --i) {
        const auto& h = g_hits[i];
        if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return i;
    }
    return -1;
}

static const Hit* HitByUid(int uid) {
    for (const auto& h : g_hits)
        if (h.uid == uid) return &h;
    return nullptr;
}

// ------------------------------------------------------------------ state helpers

static void SaveConfig();
static void CreateFormats();
static void PaintSearchOnly();

static void SetDirty() {
    InvalidateWePaintCache();  // static page pixels changed
    g_glassDirtyOnly = false;
    g_dirty = true;
    g_lockPreviewDirty = true;
    g_status.clear();
    CreateFormats();  // font choices apply to this window at once
    // Apply immediately: write config.ini a moment after the last change; the lock screen host
    // watches the file and reloads the live config by itself, so no "save" press is needed.
    SetTimer(g_hwnd, 1337, 180, nullptr);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// Search-glass sub-panel: rebuild only the cached capsule bitmap and repaint that component.
static void SetSearchGlassDirty() {
    g_dirty = true;
    g_glassDirtyOnly = true;
    g_status.clear();
    SetTimer(g_hwnd, 1337, 180, nullptr);
    // Never call UpdateLayeredWindow synchronously from a mouse handler: doing so during a
    // captured slider drag broke the drag for the search-glass sliders.  Coalesce repaint
    // requests and let the message loop paint the capsule after the mouse message returns.
    if (!g_searchPaintPosted) {
        g_searchPaintPosted = true;
        PostMessageW(g_hwnd, WM_APP + 21, 0, 0);
    }
}

static void ApplyLangIdx() {
    if (g_langIdx < 0 || g_langIdx >= LANG_COUNT) g_langIdx = 0;
    g_cfg.language = LanguageTag(g_langIdx);
    g_langId = ResolveLanguage(g_cfg.language);
    g_zh = IsZh(g_cfg);
}

static void ApplyBgIdx() { g_cfg.bg_mode = kBgModes[g_bgIdx < 0 || g_bgIdx > 3 ? 0 : g_bgIdx]; }

static void SaveConfig() {
    // The lock screen's quick-tune panel edits the Liquid Glass knobs straight into config.ini while
    // this window is open. We only loaded the file once at start-up, so saving our stale copy would
    // overwrite those live changes (e.g. "背景提亮" jumping back). Merge: take everything the file
    // has now, then write back only the fields this page actually edits.
    Config disk = Config::Load(GetConfigPath());
    disk.language = g_cfg.language;
    disk.show_date = g_cfg.show_date;
    disk.show_time = g_cfg.show_time;
    disk.time_24h = g_cfg.time_24h;
    disk.show_seconds = g_cfg.show_seconds;
    disk.show_avatar = g_cfg.show_avatar;
    disk.show_user = g_cfg.show_user;
    disk.show_power = g_cfg.show_power;
    disk.hint = g_cfg.hint;
    disk.wrong_text = g_cfg.wrong_text;
    disk.date_format = g_cfg.date_format;
    disk.user = g_cfg.user;
    disk.avatar = g_cfg.avatar;
    disk.bg_mode = g_cfg.bg_mode;
    disk.image_path = g_cfg.image_path;
    disk.color = g_cfg.color;
    disk.blur = g_cfg.blur;
    disk.dim = g_cfg.dim;
    disk.we_dir = g_cfg.we_dir;
    disk.we_item = g_cfg.we_item;
    disk.wp_fps = g_cfg.wp_fps;
    disk.wp_res = g_cfg.wp_res;
    disk.wp_fill = g_cfg.wp_fill;
    disk.clock_scale = g_cfg.clock_scale;
    disk.clock_glass = g_cfg.clock_glass;
    disk.ui_theme = g_cfg.ui_theme;
    disk.theme_clock = g_cfg.theme_clock;
    disk.theme_icon = g_cfg.theme_icon;
    disk.theme_field = g_cfg.theme_field;
    disk.theme_text = g_cfg.theme_text;
        disk.auto_invert = g_cfg.auto_invert;
    disk.glass_refresh_ms = g_cfg.glass_refresh_ms;
    disk.glass_edge = g_cfg.glass_edge;
    disk.fg_edge = g_cfg.fg_edge;
    disk.sg_blur = g_cfg.sg_blur; disk.sg_refract = g_cfg.sg_refract; disk.sg_bend = g_cfg.sg_bend;
    disk.sg_dispersion = g_cfg.sg_dispersion; disk.sg_height = g_cfg.sg_height; disk.sg_edge = g_cfg.sg_edge;
    disk.sg_tint = g_cfg.sg_tint; disk.sg_tint_dark = g_cfg.sg_tint_dark; disk.sg_lift = g_cfg.sg_lift;
    disk.sg_bias = g_cfg.sg_bias; disk.sg_rim_light = g_cfg.sg_rim_light; disk.sg_glare = g_cfg.sg_glare;
    disk.sg_top = g_cfg.sg_top;
    disk.clock_font = g_cfg.clock_font;
    disk.text_font = g_cfg.text_font;
    disk.log = g_cfg.log;
    g_cfg = disk;
    bool ok = g_cfg.Save(GetConfigPath());
    if (ok) SaveSearchDevGlass();
    g_status = ok ? L(L"已保存", L"Saved") : L(L"保存失败，请检查写入权限", L"Could not save - check write permission");
    g_statusGood = ok;
    g_statusTick = GetTickCount64();
    if (ok) g_dirty = false;
}

static std::wstring Fmt(const wchar_t* fmt, ...) {
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    return buf;
}

static std::wstring SliderValueText(int uid, double v) {
    if (uid == 1) return Fmt(L"%d%%", (int)lround(v * 100.0));
    if (uid == 25) return Fmt(L"%d%%", (int)lround(v));
    if (uid == 27) return Fmt(L"%d fps", (int)lround(v));
    if (uid == 30) return Fmt(L"%d ms", (int)lround(v));
    return Fmt(L"%d", (int)lround(v));
}

// ------------------------------------------------------------------ system fonts

static bool SystemFontExists(const std::wstring& fam) {
    if (fam.empty()) return false;
    ComPtr<IDWriteFontCollection> fc;
    if (FAILED(g_dw->GetSystemFontCollection(&fc))) return false;
    UINT idx = 0;
    BOOL ex = FALSE;
    fc->FindFamilyName(fam.c_str(), &idx, &ex);
    return ex != FALSE;
}

static std::wstring DefaultClockFont() { return SystemFontExists(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI"; }
static std::wstring DefaultTextFont() { return SystemFontExists(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI"; }

// Enumerates the fonts installed on this system (DirectWrite system font collection).
static void LoadSystemFonts() {
    if (g_fontsLoaded) return;
    g_fontsLoaded = true;
    ComPtr<IDWriteFontCollection> fc;
    if (FAILED(g_dw->GetSystemFontCollection(&fc))) return;
    UINT n = fc->GetFontFamilyCount();
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IDWriteFontFamily> ff;
        if (FAILED(fc->GetFontFamily(i, &ff))) continue;
        ComPtr<IDWriteLocalizedStrings> names;
        if (FAILED(ff->GetFamilyNames(&names)) || names->GetCount() == 0) continue;
        UINT32 len = 0;
        if (FAILED(names->GetStringLength(0, &len)) || len == 0) continue;
        std::wstring s(len + 1, L'\0');
        if (FAILED(names->GetString(0, s.data(), len + 1))) continue;
        s.resize(wcslen(s.c_str()));
        if (s.empty() || s[0] == L'@') continue;
        g_fonts.push_back(s);
    }
    std::sort(g_fonts.begin(), g_fonts.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    g_fonts.erase(std::unique(g_fonts.begin(), g_fonts.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }), g_fonts.end());
}

static bool FontNameMatches(const std::wstring& name) {
    if (g_fontQuery.empty()) return true;
    return ToLower(name).find(ToLower(g_fontQuery)) != std::wstring::npos;
}

// ---- Wallpaper Engine: locate install dir, enumerate wallpapers (projects + Steam workshop)
static std::wstring WeFolderOfExe(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    if (k == std::wstring::npos) return p;
    return p.substr(0, k);
}

static std::wstring WeNormDir(const std::wstring& p) {
    if (p.empty()) return p;
    std::wstring lower = ToLower(p);
    if (lower.size() > 4 && lower.substr(lower.size() - 4) == L".exe") return WeFolderOfExe(p);
    return p;
}

static std::wstring UiWeDir() {
    if (!g_cfg.we_dir.empty()) {
        std::wstring d = WeNormDir(g_cfg.we_dir);
        if (FileExists(PathJoin(d, L"config.json"))) return d;
    }
    wchar_t buf[1024];
    DWORD sz = sizeof(buf), type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\WallpaperEngine", L"installPath", RRF_RT_REG_SZ, &type, buf, &sz) == ERROR_SUCCESS) {
        std::wstring d = WeNormDir(buf);
        if (FileExists(PathJoin(d, L"config.json"))) return d;
    }
    sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, &type, buf, &sz) == ERROR_SUCCESS) {
        std::wstring d = PathJoin(buf, L"steamapps\\common\\wallpaper_engine");
        if (FileExists(PathJoin(d, L"config.json"))) return d;
    }
    sz = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath", RRF_RT_REG_SZ, &type, buf, &sz) == ERROR_SUCCESS) {
        std::wstring d = PathJoin(buf, L"steamapps\\common\\wallpaper_engine");
        if (FileExists(PathJoin(d, L"config.json"))) return d;
    }
    for (auto* c : {L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\wallpaper_engine", L"D:\\Steam\\steamapps\\common\\wallpaper_engine"})
        if (FileExists(PathJoin(c, L"config.json"))) return c;
    return L"";
}

// Reads a string field of project.json's OUTERMOST object.  Nested property
// definitions also contain "type":"color"/"slider"/"combo"; searching the raw
// file for the first "type" misclassified those projects as "other".
static std::wstring JsonTopStringField(const std::wstring& text, const wchar_t* key) {
    const size_t n = text.size();
    size_t i = 0;
    auto skipWs = [&]() {
        while (i < n && (text[i] == L' ' || text[i] == L'\t' || text[i] == L'\r' ||
                         text[i] == L'\n' || text[i] == 0xFEFF)) ++i;
    };
    auto readString = [&](std::wstring* out) -> bool {
        if (i >= n || text[i] != L'"') return false;
        ++i;
        std::wstring s;
        while (i < n) {
            wchar_t ch = text[i++];
            if (ch == L'"') { if (out) *out = std::move(s); return true; }
            if (ch == L'\\') {
                if (i >= n) return false;
                wchar_t e = text[i++];
                if (e == L'n' || e == L't' || e == L'r') s += L' ';
                else if (e == L'u') { if (i + 4 > n) return false; i += 4; s += L'?'; }
                else s += e;
            } else s += ch;
        }
        return false;
    };
    skipWs();
    if (i >= n || text[i] != L'{') return L"";
    ++i;
    const std::wstring wanted(key);
    while (i < n) {
        skipWs();
        if (i >= n || text[i] == L'}') break;
        std::wstring name;
        if (!readString(&name)) break;
        skipWs();
        if (i >= n || text[i] != L':') break;
        ++i;
        skipWs();
        if (name == wanted) {
            std::wstring value;
            return readString(&value) ? value : L"";
        }
        // Skip a non-matching value, including strings/braces inside nested objects.
        if (i < n && text[i] == L'"') { if (!readString(nullptr)) break; }
        else if (i < n && (text[i] == L'{' || text[i] == L'[')) {
            const wchar_t open = text[i], close = open == L'{' ? L'}' : L']';
            int depth = 0;
            while (i < n) {
                const wchar_t ch = text[i++];
                if (ch == L'"') { --i; if (!readString(nullptr)) { i = n; break; } continue; }
                if (ch == open) ++depth;
                else if (ch == close && --depth == 0) break;
            }
        } else {
            while (i < n && text[i] != L',' && text[i] != L'}') ++i;
        }
        skipWs();
        if (i < n && text[i] == L',') { ++i; continue; }
        if (i < n && text[i] == L'}') break;
    }
    return L"";
}

static void ScanWeFolder(const std::wstring& parent, std::vector<std::wstring>& seen) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(PathJoin(parent, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        std::wstring dir = PathJoin(parent, name);
        wchar_t full[1024];
        DWORD fl = GetFullPathNameW(dir.c_str(), 1024, full, nullptr);
        if (fl > 0 && fl < 1024) dir.assign(full, fl);
        std::wstring pj = PathJoin(dir, L"project.json");
        if (!FileExists(pj)) continue;
        std::wstring text;
        if (!TextFileReadW(pj, text)) continue;
        WeWallpaper it;
        it.dir = dir;
        it.title = JsonTopStringField(text, L"title");
        it.type = JsonTopStringField(text, L"type");
        it.dependency = JsonTopStringField(text, L"dependency");
        it.legacyFile = JsonTopStringField(text, L"file");
        if (it.title.empty()) it.title = name;
        std::wstring pvName = JsonTopStringField(text, L"preview");
        if (!pvName.empty()) {
            std::wstring f = PathJoin(dir, pvName);
            if (FileExists(f)) it.preview = f;
        }
        if (it.preview.empty()) {
            for (auto* n : {L"preview.jpg", L"preview.png"})
                if (FileExists(PathJoin(dir, n))) { it.preview = PathJoin(dir, n); break; }
        }
        bool dup = false;
        for (auto& s : seen) if (_wcsicmp(s.c_str(), dir.c_str()) == 0) { dup = true; break; }
        if (dup) continue;
        seen.push_back(dir);
        g_weItems.push_back(it);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void LoadWeWallpapers() {
    std::wstring weDir = UiWeDir();
    if (g_weLoaded && g_weLoadedDir == weDir) return;
    g_weLoaded = true;
    g_weLoadedDir = weDir;
    g_weItems.clear();
    g_weScroll = 0; ResetWeSmoothScrolls();
    if (weDir.empty()) return;
    std::vector<std::wstring> seen;
    ScanWeFolder(PathJoin(weDir, L"projects\\defaultprojects"), seen);
    ScanWeFolder(PathJoin(weDir, L"projects\\myprojects"), seen);
    // Steam workshop: app 431960 is Wallpaper Engine
    std::vector<std::wstring> workspaces;
    workspaces.push_back(PathJoin(weDir, L"..\\..\\workshop\\content\\431960"));
    wchar_t buf[1024];
    DWORD sz = sizeof(buf), type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, &type, buf, &sz) == ERROR_SUCCESS)
        workspaces.push_back(PathJoin(buf, L"steamapps\\workshop\\content\\431960"));
    for (auto& ws : workspaces) ScanWeFolder(ws, seen);
    // Preset projects may omit their own type and point at an installed parent
    // via "dependency".  Resolve that parent's real type; old built-in visualizer
    // projects have no type at all but contain a JSON scene instead.
    auto pathLeaf = [](const std::wstring& p) {
        const size_t k = p.find_last_of(L"\\/");
        return k == std::wstring::npos ? p : p.substr(k + 1);
    };
    for (int pass = 0; pass < 3; ++pass) {
        for (auto& it : g_weItems) {
            if (!it.type.empty() || it.dependency.empty()) continue;
            for (const auto& parent : g_weItems) {
                if (!parent.type.empty() &&
                    _wcsicmp(pathLeaf(parent.dir).c_str(), it.dependency.c_str()) == 0) {
                    it.type = parent.type;
                    break;
                }
            }
        }
    }
    for (auto& it : g_weItems) {
        if (it.type.empty()) {
            const std::wstring legacy = ToLower(it.legacyFile);
            if (legacy.size() >= 5 && legacy.compare(legacy.size() - 5, 5, L".json") == 0)
                it.type = L"scene";
        }
    }
    int laneMask = 0;
    for (const auto& it : g_weItems) {
        const std::wstring t = ToLower(it.type);
        laneMask |= t == L"scene" ? 1 : (t == L"video" ? 2 : (t == L"web" ? 4 : 8));
    }
    int laneCount = 0;
    for (int bit : {1, 2, 4, 8}) if (laneMask & bit) ++laneCount;
    if (laneCount >= 4) {
        kWeTileW = 124.f;
        kWeTileH = kWeTileW * kWeTileAspect;
        kWeLaneGap = 4.f;
    } else {
        kWeTileW = 154.f;
        kWeTileH = 99.f;
        kWeLaneGap = 30.f;
    }
    kWeLaneH = kWeHeadingH + kWeHeadingGap + kWeTileH + kWeTitleH + kWeLaneGap;
    std::sort(g_weItems.begin(), g_weItems.end(), [](const WeWallpaper& a, const WeWallpaper& b) { return _wcsicmp(a.title.c_str(), b.title.c_str()) < 0; });
}

// ---- WE list thumbnails (WIC decode -> cover-cropped to tw x th -> D2D bitmap bound to g_rt)
static ComPtr<IWICImagingFactory> g_wicfac;
static ComPtr<ID2D1Bitmap> LoadThumb(const std::wstring& path, int tw, int th) {
    ComPtr<ID2D1Bitmap> out;
    if (!g_rt || path.empty() || tw <= 0 || th <= 0) return out;
    if (!g_wicfac) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wicfac));
    if (!g_wicfac) return out;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(g_wicfac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) return out;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame(0, &fr))) return out;
    UINT sw = 0, sh = 0;
    fr->GetSize(&sw, &sh);
    if (!sw || !sh) return out;
    double k = (double)tw / (double)sw;
    double k2 = (double)th / (double)sh;
    if (k2 > k) k = k2;
    UINT scw = (UINT)(sw * k + 0.5), sch = (UINT)(sh * k + 0.5);
    if (scw < (UINT)tw) scw = (UINT)tw;
    if (sch < (UINT)th) sch = (UINT)th;
    ComPtr<IWICBitmapScaler> sc;
    if (FAILED(g_wicfac->CreateBitmapScaler(&sc))) return out;
    if (FAILED(sc->Initialize(fr.Get(), scw, sch, WICBitmapInterpolationModeFant))) return out;
    WICRect rc;
    rc.X = (int)((scw - (UINT)tw) / 2);
    rc.Y = (int)((sch - (UINT)th) / 2);
    rc.Width = tw;
    rc.Height = th;
    ComPtr<IWICBitmapClipper> clip;
    if (FAILED(g_wicfac->CreateBitmapClipper(&clip))) return out;
    if (FAILED(clip->Initialize(sc.Get(), &rc))) return out;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(g_wicfac->CreateFormatConverter(&conv))) return out;
    if (FAILED(conv->Initialize(clip.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return out;
    g_rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &out);
    return out;
}

// Wallpaper previews are much larger than the cells that display them.  Decode the
// cells' small previews on a small background pool instead of inside a paint or wheel
// event.  The UI thread only uploads the finished PBGRA pixels to the render target.
struct WeDecodedThumb {
    int w = 0, h = 0;
    std::vector<BYTE> pixels;
};
struct WeThumbJob {
    std::wstring path;
    int w = 0, h = 0;
    bool urgent = false;
};
struct WeThumbDone {
    std::wstring path;
    int w = 0, h = 0;
    std::shared_ptr<const WeDecodedThumb> data;
};
struct WeThumbState {
    std::mutex lock;
    std::condition_variable wake;
    std::vector<WeThumbJob> jobs;
    std::vector<WeThumbDone> done;
    bool started = false;
};
static WeThumbState* g_weThumbs = nullptr;
static std::atomic<bool> g_weThumbNotify{false};

static void WeThumbWorker(WeThumbState* st) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
    ComPtr<IWICImagingFactory> fac;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
    for (;;) {
        WeThumbJob job;
        {
            std::unique_lock<std::mutex> guard(st->lock);
            st->wake.wait(guard, [st] { return !st->jobs.empty(); });
            size_t pick = 0;
            for (size_t i = 0; i < st->jobs.size(); ++i) {
                if (st->jobs[i].urgent) { pick = i; break; }
            }
            job = std::move(st->jobs[pick]);
            st->jobs.erase(st->jobs.begin() + (ptrdiff_t)pick);
        }
        std::shared_ptr<WeDecodedThumb> out;
        if (fac && !job.path.empty() && job.w > 0 && job.h > 0) {
            ComPtr<IWICBitmapDecoder> dec;
            ComPtr<IWICBitmapFrameDecode> fr;
            UINT sw = 0, sh = 0;
            if (SUCCEEDED(fac->CreateDecoderFromFilename(job.path.c_str(), nullptr, GENERIC_READ,
                                                          WICDecodeMetadataCacheOnDemand, &dec)) &&
                SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&sw, &sh)) && sw && sh) {
                double k = (double)job.w / (double)sw;
                const double k2 = (double)job.h / (double)sh;
                if (k2 > k) k = k2;
                UINT scw = (UINT)(sw * k + 0.5), sch = (UINT)(sh * k + 0.5);
                if (scw < (UINT)job.w) scw = (UINT)job.w;
                if (sch < (UINT)job.h) sch = (UINT)job.h;
                ComPtr<IWICBitmapScaler> sc;
                ComPtr<IWICBitmapClipper> clip;
                ComPtr<IWICFormatConverter> conv;
                const WICRect rc{(int)((scw - (UINT)job.w) / 2), (int)((sch - (UINT)job.h) / 2), job.w, job.h};
                if (SUCCEEDED(fac->CreateBitmapScaler(&sc)) &&
                    SUCCEEDED(sc->Initialize(fr.Get(), scw, sch, WICBitmapInterpolationModeFant)) &&
                    SUCCEEDED(fac->CreateBitmapClipper(&clip)) && SUCCEEDED(clip->Initialize(sc.Get(), &rc)) &&
                    SUCCEEDED(fac->CreateFormatConverter(&conv)) &&
                    SUCCEEDED(conv->Initialize(clip.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                               nullptr, 0, WICBitmapPaletteTypeCustom))) {
                    auto image = std::make_shared<WeDecodedThumb>();
                    const UINT stride = (UINT)job.w * 4;
                    image->pixels.resize((size_t)stride * (size_t)job.h);
                    if (SUCCEEDED(conv->CopyPixels(nullptr, stride, (UINT)image->pixels.size(), image->pixels.data()))) {
                        image->w = job.w; image->h = job.h;
                        out = std::move(image);
                    }
                }
            }
        }
        {
            std::lock_guard<std::mutex> guard(st->lock);
            st->done.push_back({job.path, job.w, job.h, out});
        }
        if (!g_weThumbNotify.exchange(true) && g_hwnd) PostMessageW(g_hwnd, WM_APP + 22, 0, 0);
    }
}

static void RequestWeThumb(const std::wstring& path, int tw, int th, bool urgent) {
    if (path.empty() || tw <= 0 || th <= 0) return;
    if (!g_weThumbs) g_weThumbs = new WeThumbState();
    WeThumbState& st = *g_weThumbs;
    std::lock_guard<std::mutex> guard(st.lock);
    for (const auto& d : st.done) if (d.w == tw && d.h == th && d.path == path) return;
    for (auto& j : st.jobs) {
        if (j.w == tw && j.h == th && j.path == path) {
            if (urgent && !j.urgent) { j.urgent = true; st.wake.notify_one(); }
            return;
        }
    }
    st.jobs.push_back({path, tw, th, urgent});
    if (!st.started) {
        st.started = true;
        const unsigned hc = std::thread::hardware_concurrency();
        const int workerCount = std::max(2, std::min(6, (int)hc));
        for (int i = 0; i < workerCount; ++i) std::thread(WeThumbWorker, &st).detach();
    }
    st.wake.notify_one();
}

static std::shared_ptr<const WeDecodedThumb> TakeWeThumb(const std::wstring& path, int tw, int th, bool& finished) {
    finished = false;
    if (!g_weThumbs) return nullptr;
    WeThumbState& st = *g_weThumbs;
    std::lock_guard<std::mutex> guard(st.lock);
    for (size_t i = 0; i < st.done.size(); ++i) {
        if (st.done[i].w == tw && st.done[i].h == th && st.done[i].path == path) {
            auto image = st.done[i].data;
            st.done[i] = std::move(st.done.back());
            st.done.pop_back();
            finished = true;
            return image;
        }
    }
    return nullptr;
}

// Start warming the grid as soon as the settings window is created, rather than
// waiting for a scroll to ask for the cells.  The final row is queued as urgent first:
// the first paint promotes the initially visible rows to urgent too, and if those top
// rows arrived first they would overtake the bottom row and delay it until last.
static void PreloadWeThumbnails() {
    if (g_offscreenShot || g_weItems.empty()) return;
    int tw = 0, th = 0;
    WeThumbTargetSize(tw, th);
    const int total = (int)g_weItems.size();
    const int tail = std::max(0, total - 4);
    for (int i = tail; i < total; ++i) {
        const auto& item = g_weItems[i];
        if (!item.preview.empty()) RequestWeThumb(item.preview, tw, th, true);
    }
    for (int i = 0; i < tail; ++i) {
        const auto& item = g_weItems[i];
        if (!item.preview.empty()) RequestWeThumb(item.preview, tw, th, false);
    }
}

// ---- sidebar icons: macOS 26 artwork from zagnut531/macOS-26-Icons, embedded at native 28 px.
#include "sidebar_icons.inc"
static ID2D1RenderTarget* g_sideIconTarget = nullptr;
static ComPtr<ID2D1Bitmap> g_sideIconBitmaps[7];
static ID2D1Bitmap* SidebarIconForPage(int pg) {
    if (!g_rt || pg < 0 || pg >= 7) return nullptr;
    if (g_sideIconTarget != g_rt.Get()) {
        for (auto& b : g_sideIconBitmaps) b.Reset();
        g_sideIconTarget = g_rt.Get();
    }
    if (g_sideIconBitmaps[pg]) return g_sideIconBitmaps[pg].Get();
    const unsigned char* data = nullptr;
    UINT size = 0;
    switch (pg) {
    case 0: data = kSideIcon_Appearance; size = (UINT)sizeof(kSideIcon_Appearance); break;
    case 1: data = kSideIcon_Wallpaper; size = (UINT)sizeof(kSideIcon_Wallpaper); break;
    case 3: data = kSideIcon_Fonts; size = (UINT)sizeof(kSideIcon_Fonts); break;
    case 4: data = kSideIcon_Advanced; size = (UINT)sizeof(kSideIcon_Advanced); break;
    case 5: data = kSideIcon_About; size = (UINT)sizeof(kSideIcon_About); break;
    case 6: data = kSideIcon_Tuning; size = (UINT)sizeof(kSideIcon_Tuning); break;
    default: return nullptr;
    }
    if (!g_wicfac) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wicfac));
    if (!g_wicfac) return nullptr;
    if (size != kSideIconSize * kSideIconSize * 4) return nullptr;
    ComPtr<IWICBitmap> wic;
    if (FAILED(g_wicfac->CreateBitmapFromMemory(kSideIconSize, kSideIconSize, GUID_WICPixelFormat32bppPBGRA,
                                                kSideIconSize * 4, size, const_cast<BYTE*>(data), &wic))) return nullptr;
    ComPtr<ID2D1Bitmap> bmp;
    if (SUCCEEDED(g_rt->CreateBitmapFromWicBitmap(wic.Get(), nullptr, &bmp))) g_sideIconBitmaps[pg] = bmp;
    return g_sideIconBitmaps[pg].Get();
}


// ------------------------------------------------------------------ rows

static std::vector<Row> BuildRows(int page) {
    std::vector<Row> v;
    auto toggle = [&](int uid, const wchar_t* zh, const wchar_t* en, bool* p) {
        Row r; r.type = 0; r.uid = uid; r.label = L(zh, en); r.pb = p; v.push_back(r);
    };
    auto slider = [&](int uid, const wchar_t* zh, const wchar_t* en, double* p, double mn, double mx) {
        Row r; r.type = 2; r.uid = uid; r.label = L(zh, en); r.pd = p; r.mn = mn; r.mx = mx; v.push_back(r);
    };
    auto text = [&](int uid, const wchar_t* zh, const wchar_t* en, std::wstring* p, const wchar_t* hzh, const wchar_t* hen) {
        Row r; r.type = 3; r.uid = uid; r.label = L(zh, en); r.ps = p; r.hint = L(hzh, hen); v.push_back(r);
    };
    auto button = [&](int uid, int action, const wchar_t* zh, const wchar_t* en) {
        Row r; r.type = 4; r.uid = uid; r.label = L(zh, en); r.action = action; v.push_back(r);
    };
    if (page == 0) {
        toggle(9, L"Liquid Glass", L"Liquid Glass", &g_cfg.clock_glass);
        slider(1, L"时钟大小", L"Clock size", &g_cfg.clock_scale, 0.6, 1.6);
        toggle(3, L"显示时间", L"Show time", &g_cfg.show_time);
        toggle(4, L"二十四小时制", L"24-hour clock", &g_cfg.time_24h);
        toggle(5, L"显示秒", L"Show seconds", &g_cfg.show_seconds);
        toggle(6, L"显示头像", L"Show avatar", &g_cfg.show_avatar);
        toggle(8, L"显示电源按钮", L"Show power buttons", &g_cfg.show_power);
        toggle(7, L"显示用户名", L"Show user name", &g_cfg.show_user);
        text(42, L"登录用户名", L"Account user name", &g_cfg.user, L"留空 = 当前登录用户", L"empty = current session user");
        toggle(2, L"显示日期", L"Show date", &g_cfg.show_date);
        text(33, L"日期格式", L"Date format", &g_cfg.date_format, L"M月d日 dddd", L"M月d日 dddd");
    } else if (page == 1) {
        // drawn by PaintWallpaperPage (preview card + WallpaperEngine grid)
    } else if (page == 3) {
        {
            Row r; r.type = 5; r.uid = 51; r.label = L(L"时钟字体", L"Clock font"); r.ps = &g_cfg.clock_font; v.push_back(r);
        }
        {
            Row r; r.type = 5; r.uid = 52; r.label = L(L"文字字体", L"Text font"); r.ps = &g_cfg.text_font; v.push_back(r);
        }
        button(54, 6, L"恢复默认字体", L"Use default fonts");
    } else if (page == 5) {
        {
            Row r; r.type = 7; r.uid = 47; r.label = L(L"Version", L"Version"); r.hint = L"v1.0.1"; v.push_back(r);
        }
        {
            Row r; r.type = 4; r.uid = 50; r.action = 8;
            r.label = L(L"软件服务", L"Software service");
            switch (g_serviceState) {
            case SERVICE_RUNNING: r.hint = L(L"关闭服务", L"Stop service"); break;
            case SERVICE_STOPPED: r.hint = L(L"启动服务", L"Start service"); break;
            case SERVICE_START_PENDING: r.hint = L(L"正在启动服务…", L"Starting service…"); break;
            case SERVICE_STOP_PENDING: r.hint = L(L"正在停止服务…", L"Stopping service…"); break;
            case SVC_STATE_NOT_INSTALLED: r.hint = L(L"启动服务", L"Start service"); break;
            case SVC_STATE_UNKNOWN: r.hint = L(L"服务状态未知", L"Service status unknown"); break;
            default: r.hint = L(L"正在检测服务…", L"Checking service…"); break;
            }
            v.push_back(r);
        }
        {
            Row r; r.type = 9; r.uid = 20; r.label = L(L"语言", L"Language");
            r.pi = &g_langIdx;
            for (int i = 0; i < LANG_COUNT; ++i) r.opts.push_back(LanguageNativeName(i));
            v.push_back(r);
        }
        {
            Row r; r.type = 4; r.uid = 49; r.action = 7;
            r.label = L(L"清理缓存", L"Clear cache");
            r.hint = r.label + L" " + CacheSizeText(DynamicCacheBytes());   // right-hand button shows the size
            v.push_back(r);
        }
        {
            Row r; r.type = 8; r.uid = 26; r.label = L(L"Wallpaper Engine 目录", L"Wallpaper Engine folder"); r.ps = &g_cfg.we_dir;
            r.hint = L(L"留空 = 自动检测", L"empty = detect automatically"); v.push_back(r);
        }
        button(44, 1, L"恢复全部默认设置", L"Restore all defaults");
        button(45, 2, L"打开安装目录", L"Open install folder");
    }
    return v;
}

// ---- settings search index -------------------------------------------------------------
// Every user-facing row is searchable in Chinese and English. A result remembers the page and row uid.
struct SearchResult {
    int page = 0;
    int uid = 0;       // 0 = the page itself, otherwise the target row
    int score = 1;     // 0 = matched the item name, 1 = matched its page/category
    std::wstring label;
    std::wstring category;
};

static std::vector<SearchResult> BuildSearchResults() {
    std::vector<SearchResult> out;
    std::vector<std::wstring> tokens;
    std::wstring cur;
    for (wchar_t c : g_sideQuery) {
        if (c == L' ' || c == L'\t') {
            if (!cur.empty()) { tokens.push_back(ToLower(cur)); cur.clear(); }
        } else cur.push_back(c);
    }
    if (!cur.empty()) tokens.push_back(ToLower(cur));
    if (tokens.empty()) return out;
    auto allIn = [&](const std::wstring& hay) {
        const std::wstring h = ToLower(hay);
        for (const auto& t : tokens) if (h.find(t) == std::wstring::npos) return false;
        return true;
    };
    auto add = [&](int page, int uid, const std::wstring& label, const std::wstring& hay,
                   const std::wstring& nameHay, const std::wstring& zhCat, const std::wstring& enCat) {
        if (!allIn(hay)) return;
        SearchResult r;
        r.page = page; r.uid = uid;
        r.label = label;
        r.category = I18nText(g_langId, zhCat.c_str(), enCat.c_str());
        r.score = allIn(nameHay) ? 0 : 1;
        out.push_back(std::move(r));
    };
    const int savedLang = g_langId;
    const int pages[] = {1, 0, 3, 5};
    const wchar_t* namesZh[] = {L"锁屏壁纸", L"锁屏样式", L"字体", L"关于"};
    const wchar_t* namesEn[] = {L"Lock Screen Wallpaper", L"Lock Screen Style", L"Fonts", L"About"};
    for (int pi = 0; pi < 4; ++pi) {
        const int pg = pages[pi];
        const std::wstring zhName = namesZh[pi], enName = namesEn[pi];
        std::wstring nameHay;
        for (int lang = 0; lang < LANG_COUNT; ++lang) {
            nameHay += I18nText(lang, zhName.c_str(), enName.c_str()) + L" ";
            nameHay += I18nText(lang, L"设置页面", L"Settings page") + L" ";
        }
        add(pg, 0, I18nText(g_langId, zhName.c_str(), enName.c_str()), nameHay, nameHay, zhName, enName);
        if (pg == 1) {
            struct WpItem { int uid; const wchar_t* zh; const wchar_t* en; };
            static const WpItem wpItems[] = {
                {27, L"帧率", L"Frame rate"}, {28, L"分辨率", L"Resolution"},
                {21, L"背景来源", L"Background source"}, {29, L"填充方式", L"Fill mode"},
            };
            for (const auto& it : wpItems) {
                std::wstring hay;
                for (int lang = 0; lang < LANG_COUNT; ++lang) hay += I18nText(lang, it.zh, it.en) + L" ";
                add(1, it.uid, I18nText(g_langId, it.zh, it.en), hay, hay, zhName, enName);
            }
        } else {
            // Collect the translated row labels for every UI language so search works in each
            // language (and still finds rows by their English/Chinese name).
            g_langId = savedLang;
            std::vector<Row> current = BuildRows(pg);
            std::vector<std::wstring> hay(current.size());
            for (int lang = 0; lang < LANG_COUNT; ++lang) {
                g_langId = lang;
                std::vector<Row> rv = BuildRows(pg);
                const size_t n = (std::min)(hay.size(), rv.size());
                for (size_t i = 0; i < n; ++i) hay[i] += rv[i].label + L" ";
            }
            g_langId = savedLang;
            for (size_t i = 0; i < current.size(); ++i) {
                if (current[i].type == 7) continue; // read-only version
                add(pg, current[i].uid, current[i].label, hay[i], hay[i], zhName, enName);
            }
        }
    }
    g_langId = savedLang;
    std::stable_sort(out.begin(), out.end(), [](const SearchResult& a, const SearchResult& b) { return a.score < b.score; });
    return out;
}

// Sliders for blur/dim live in int fields; handled specially by uid in the paint + drag code.
static double* SliderPtr(const Row& r) {
    if (r.uid == 24) { static double tmp; tmp = g_cfg.blur; return &tmp; }
    if (r.uid == 25) { static double tmp; tmp = g_cfg.dim; return &tmp; }
    if (r.uid == 27) { static double tmp; tmp = g_cfg.wp_fps; return &tmp; }
    return r.pd;
}

// Resolution choices map to a render height (index 0 = auto = 0, else 2160/1440/1080/720/480/360).
static int ChoiceIndex(int uid, int val) {
    if (uid == 28) {
        static const int kv[] = {0, 2160, 1440, 1080, 720, 480, 360};
        for (int i = 0; i < 7; ++i)
            if (kv[i] == val) return i;
        return 0;
    }
    return val;
}
static int ChoiceValue(int uid, int idx) {
    if (uid == 28) {
        static const int kv[] = {0, 2160, 1440, 1080, 720, 480, 360};
        return kv[idx >= 0 && idx < 7 ? idx : 0];
    }
    return idx;
}

static void SetSliderFromHit(const Hit& h, float x) {
    double t = (x - h.r.left) / (h.r.right - h.r.left);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    double val = h.mn + (h.mx - h.mn) * t;
    if (h.uid == 24 || h.uid == 25) {
        int iv = (int)lround(val);
        if (h.uid == 24) g_cfg.blur = iv; else g_cfg.dim = iv;
    } else if (h.uid == 27) {
        int iv = (int)lround(val);
        if (iv < 5) iv = 5;
        if (iv > 120) iv = 120;
        g_cfg.wp_fps = iv;
    } else if (h.ptr) {
        *(double*)h.ptr = val;
    }
    SetDirty();
}

// ------------------------------------------------------------------ navigation / actions

static void DoAction(int action) {
    switch (action) {
    case 1: {
        g_cfg = Config();
        g_searchWhiteMask = kSearchWhiteMaskDefault;
        g_pg = PopupGlassParams();
        g_pgDirty = true;
        g_sbg = SidebarGlassDefaults();
        g_sbgDirty = true;
        g_langIdx = 0;
        g_langId = LanguageOf(g_cfg);
        g_langOpen = false;
        g_bgIdx = 0;
        g_zh = IsZh(g_cfg);
        g_focusId = -1;
        g_status = L(L"已恢复默认设置（尚未保存）", L"Defaults restored (not saved yet)");
        g_statusGood = true;
        g_statusTick = GetTickCount64();
        g_dirty = true;
        SetTimer(g_hwnd, 1337, 180, nullptr);
        InvalidateRect(g_hwnd, nullptr, FALSE);
        break;
    }
    case 2: {
        std::wstring dir = GetExeDir();
        ShellExecuteW(g_hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    }
    case 5:
        g_cfg.date_format.clear();
        SetDirty();
        break;
    case 6:
        g_cfg.clock_font.clear();
        g_cfg.text_font.clear();
        SetDirty();
        break;
    case 7: {   // About > Clear cache: remove lock-screen HD still snapshots
        const unsigned long long before = DynamicCacheBytes();
        bool good = true;
        if (before == 0) {
            g_status = L(L"缓存已经是空的", L"Cache is already empty");
        } else {
            DWORD helperExit = 1;
            const bool launched = RunElevatedCacheCleanup(helperExit);
            const unsigned long long after = DynamicCacheBytes();
            const unsigned long long freed = before > after ? before - after : 0;
            if (after == 0) {
                g_status = L(L"缓存已清理", L"Cache cleared") + L" · " + CacheSizeText(freed);
            } else if (freed > 0) {
                good = false;
                g_status = L(L"部分缓存已清理，其余文件暂时无法删除", L"Cache partly cleared; some files could not be removed");
            } else if (!launched) {
                good = false;
                g_status = L(L"已取消清理缓存", L"Cache cleanup cancelled");
            } else {
                good = false;
                g_status = L(L"缓存清理失败", L"Cache cleanup failed");
            }
        }
        g_statusGood = good;
        g_statusTick = GetTickCount64();
        InvalidateRect(g_hwnd, nullptr, FALSE);
        break;
    }
    case 8: {   // About > Software service: start/stop the lock-screen guard (elevated helper)
        RefreshGuardServiceState(true);
        bool good = true;
        if (g_serviceState == SERVICE_START_PENDING || g_serviceState == SERVICE_STOP_PENDING) {
            g_status = L(L"服务正在切换状态，请稍候", L"Service is busy changing state; please wait");
            good = false;
        } else {
            const bool wantStop = g_serviceState == SERVICE_RUNNING;
            g_serviceBusy = true;
            DWORD helperExit = 1;
            const bool launched = RunElevatedServiceHelper(wantStop ? L"stop" : L"start", helperExit);
            g_serviceBusy = false;
            RefreshGuardServiceState(true);
            if (!launched) {
                g_status = L(L"已取消服务操作", L"Service operation cancelled");
                good = false;
            } else if (wantStop) {
                if (g_serviceState == SERVICE_STOPPED) {
                    g_status = L(L"服务已关闭", L"Service stopped");
                } else {
                    g_status = L(L"关闭服务失败", L"Could not stop service");
                    good = false;
                }
            } else {
                if (g_serviceState == SERVICE_RUNNING) {
                    g_status = L(L"服务已启动", L"Service started");
                } else {
                    g_status = L(L"启动服务失败", L"Could not start service");
                    good = false;
                }
            }
        }
        g_statusGood = good;
        g_statusTick = GetTickCount64();
        InvalidateRect(g_hwnd, nullptr, FALSE);
        break;
    }
    default:
        break;
    }
}

// Native Explorer folder picker for the Wallpaper Engine directory.
static void PickWallpaperFolder(std::wstring* dest) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.GetAddressOf())))) return;
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts)))
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"选择 Wallpaper Engine 目录");
    if (dest && !dest->empty()) {
        ComPtr<IShellItem> cur;
        if (SUCCEEDED(SHCreateItemFromParsingName(dest->c_str(), nullptr, IID_PPV_ARGS(cur.GetAddressOf()))))
            dlg->SetFolder(cur.Get());
    }
    if (FAILED(dlg->Show(g_hwnd))) return;   // cancelled or failed: keep the current value
    ComPtr<IShellItem> res;
    if (FAILED(dlg->GetResult(&res))) return;
    PWSTR path = nullptr;
    if (SUCCEEDED(res->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
        *dest = path;
        CoTaskMemFree(path);
        g_weLoaded = false;   // rescan the new folder
        SetDirty();
    }
}

static void DoPreview() {
    if (g_dirty) SaveConfig();
    std::wstring exe = PathJoin(GetExeDir(), L"MacLockScreen.exe");
    if (!FileExists(exe)) {
        g_status = L(L"找不到 MacLockScreen.exe", L"MacLockScreen.exe not found");
        g_statusGood = false;
        g_statusTick = GetTickCount64();
        InvalidateRect(g_hwnd, nullptr, FALSE);
        return;
    }
    ShellExecuteW(g_hwnd, L"open", exe.c_str(), nullptr, GetExeDir().c_str(), SW_SHOWNORMAL);
}

// ------------------------------------------------------------------ official glisse UI (WebView2)
//
// The controls in the right-hand pane are the unmodified 0kzh/glisse React components
// (glisse@1.0.2, MIT), rendered over glisse's own sonoma.webp backdrop marked with
// data-glisse-backdrop so its WebGL optics sample and bend real pixels. C++ keeps the
// native sidebar, traffic lights, config merge/save and all file/folder actions.

static bool IsGlissePage(int page) {
    return page == 0 || page == 5;
}

static bool IsUserPage(int page) {
    return page == 0 || page == 1 || page == 3 || page == 5;
}

static void SyncGlisseUi();
static void PositionGlisseOverlay();

static std::vector<std::wstring> SplitTabMessage(const std::wstring& s) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (true) {
        size_t p = s.find(L'\t', start);
        if (p == std::wstring::npos) { out.push_back(s.substr(start)); break; }
        out.push_back(s.substr(start, p - start));
        start = p + 1;
    }
    return out;
}

static std::wstring JsonQuote(const std::wstring& s) {
    std::wstring o = L"\"";
    for (wchar_t c : s) {
        switch (c) {
        case L'\"': o += L"\\\""; break;
        case L'\\': o += L"\\\\"; break;
        case L'\b': o += L"\\b"; break;
        case L'\f': o += L"\\f"; break;
        case L'\n': o += L"\\n"; break;
        case L'\r': o += L"\\r"; break;
        case L'\t': o += L"\\t"; break;
        default:
            if (c < 0x20) {
                wchar_t b[8];
                swprintf_s(b, L"\\u%04x", (unsigned)c);
                o += b;
            } else {
                o.push_back(c);
            }
        }
    }
    o += L"\"";
    return o;
}

static std::wstring JsonNumber(double v) {
    wchar_t b[64];
    swprintf_s(b, L"%.6g", v);
    return b;
}

static void SyncGlisseUi() {
    if (!g_wvReady || !g_wv) return;
    const auto rows = BuildRows(g_page);
    std::wstring j = L"{\"page\":" + std::to_wstring(g_page) + L",\"zh\":" + (g_zh ? L"true" : L"false") + L",\"rows\":[";
    bool first = true;
    for (const Row& r : rows) {
        if (!first) j += L",";
        first = false;
        j += L"{\"type\":" + std::to_wstring(r.type) + L",\"uid\":" + std::to_wstring(r.uid) +
             L",\"label\":" + JsonQuote(r.label) + L",\"hint\":" + JsonQuote(r.hint);
        if (r.type == 0) {
            j += L",\"value\":" + std::wstring((r.pb && *r.pb) ? L"true" : L"false");
        } else if (r.type == 2) {
            const double* vp = SliderPtr(r);
            j += L",\"value\":" + JsonNumber(vp ? *vp : 0.0) + L",\"min\":" + JsonNumber(r.mn) +
                 L",\"max\":" + JsonNumber(r.mx);
        } else if (r.type == 3 || r.type == 8) {
            j += L",\"value\":" + JsonQuote(r.ps ? *r.ps : L"");
        } else if (r.type == 7) {
            j += L",\"value\":" + JsonQuote(r.hint);
        } else if (r.type == 4) {
            j += L",\"action\":" + std::to_wstring(r.action);
        }
        j += L"}";
    }
    j += L"]}";
    g_wv->PostWebMessageAsJson(j.c_str());
}

static void HandleGlisseMessage(const std::wstring& msg) {
    const auto p = SplitTabMessage(msg);
    if (p.empty()) return;
    if (p[0] == L"ready") {
        SyncGlisseUi();
        return;
    }
    if (p[0] == L"toggle" && p.size() >= 3) {
        const int uid = _wtoi(p[1].c_str());
        const bool value = p[2] != L"0";
        for (const Row& r : BuildRows(g_page)) {
            if (r.type == 0 && r.uid == uid && r.pb) {
                *r.pb = value;
                SetDirty();
                break;
            }
        }
        SyncGlisseUi();
        PositionGlisseOverlay();
        return;
    }
    if (p[0] == L"slider" && p.size() >= 3) {
        const int uid = _wtoi(p[1].c_str());
        const double value = _wtof(p[2].c_str());
        for (const Row& r : BuildRows(g_page)) {
            if (r.type == 2 && r.uid == uid) {
                if (r.pd) *r.pd = value;
                SetDirty();
                break;
            }
        }
        SyncGlisseUi();
        return;
    }
    if (p[0] == L"text" && p.size() >= 3) {
        const int uid = _wtoi(p[1].c_str());
        for (const Row& r : BuildRows(g_page)) {
            if (r.type == 3 && r.uid == uid && r.ps) {
                *r.ps = p[2];
                SetDirty();
                break;
            }
        }
        SyncGlisseUi();
        return;
    }
    if (p[0] == L"action" && p.size() >= 2) {
        DoAction(_wtoi(p[1].c_str()));
        SyncGlisseUi();
        PositionGlisseOverlay();
        return;
    }
    if (p[0] == L"folder" && p.size() >= 2) {
        const int uid = _wtoi(p[1].c_str());
        for (const Row& r : BuildRows(g_page)) {
            if (r.type == 8 && r.uid == uid && r.ps) {
                PickWallpaperFolder(r.ps);
                break;
            }
        }
        SyncGlisseUi();
        return;
    }
}

static LRESULT CALLBACK GlisseWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE:
        if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        return 0;
    case WM_ACTIVATE:
        if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
        return 0;
    case WM_DESTROY:
        if (g_wvHwnd == hwnd) g_wvHwnd = nullptr;
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static void CloseGlisseWebView() {
    if (g_wvController) {
        g_wvController->Close();
        g_wvController.Reset();
    }
    g_wv.Reset();
    g_wvReady = false;
}

static void PositionGlisseOverlay() {
    if (!g_wvHwnd) return;
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    const int x = (int)lround(kSideW * g_scale);
    const int w = rc.right - x;
    const int h = rc.bottom;
    bool show = g_wvReady && IsGlissePage(g_page) && !g_lockPreviewFull && !IsIconic(g_hwnd) && IsWindowVisible(g_hwnd) && w > 0 && h > 0;
    if (g_wvController) {
        RECT b{0, 0, w > 0 ? w : 1, h > 0 ? h : 1};
        g_wvController->put_Bounds(b);
    }
    if (!show) {
        ShowWindow(g_wvHwnd, SW_HIDE);
        return;
    }
    POINT pt{x, 0};
    ClientToScreen(g_hwnd, &pt);
    const int r = (int)lround(kWinRadius * g_scale);
    HRGN rgn = CreateRoundRectRgn(-2 * r, 0, w + 1, h + 1, 2 * r, 2 * r);
    if (rgn) SetWindowRgn(g_wvHwnd, rgn, TRUE);
    SetWindowPos(g_wvHwnd, HWND_TOP, pt.x, pt.y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static HRESULT OnGlisseEnvironmentCreated(ICoreWebView2Environment* env) {
    if (!env || !g_wvHwnd) return S_OK;
    return env->CreateCoreWebView2Controller(
        g_wvHwnd,
        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [](HRESULT controllerResult, ICoreWebView2Controller* controller) -> HRESULT {
                if (FAILED(controllerResult) || !controller || !g_wvHwnd) return S_OK;
                g_wvController = controller;
                controller->get_CoreWebView2(&g_wv);
                if (!g_wv) return S_OK;
                ComPtr<ICoreWebView2Settings> st;
                if (SUCCEEDED(g_wv->get_Settings(&st)) && st) {
                    st->put_IsScriptEnabled(TRUE);
                    st->put_AreDefaultContextMenusEnabled(FALSE);
                    st->put_AreDevToolsEnabled(FALSE);
                    st->put_IsStatusBarEnabled(FALSE);
                    st->put_IsZoomControlEnabled(FALSE);
                    st->put_IsBuiltInErrorPageEnabled(FALSE);
                }
                const std::wstring folder = PathJoin(GetExeDir(), L"glisse_ui");
                ComPtr<ICoreWebView2_3> wv3;
                if (SUCCEEDED(g_wv.As(&wv3)) && wv3) {
                    wv3->SetVirtualHostNameToFolderMapping(
                        L"glisse.local", folder.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                }
                EventRegistrationToken tok{};
                g_wv->add_WebMessageReceived(
                    Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                        [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                            LPWSTR m = nullptr;
                            if (args && SUCCEEDED(args->TryGetWebMessageAsString(&m)) && m) {
                                HandleGlisseMessage(m);
                                CoTaskMemFree(m);
                            }
                            return S_OK;
                        }).Get(), &tok);
                g_wv->add_NavigationCompleted(
                    Callback<ICoreWebView2NavigationCompletedEventHandler>(
                        [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                            SyncGlisseUi();
                            return S_OK;
                        }).Get(), &tok);
                g_wvReady = true;
                PositionGlisseOverlay();
                g_wv->Navigate(L"https://glisse.local/index.html");
                return S_OK;
            }).Get());
}

static void InitGlisseWebView(HINSTANCE hInst) {
    if (g_offscreenShot || !g_hwnd) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = GlisseWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kGlisseClass;
    RegisterClassExW(&wc);
    g_wvHwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kGlisseClass, L"", WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                               0, 0, 10, 10, g_hwnd, nullptr, hInst, nullptr);
    if (!g_wvHwnd) return;
    wchar_t localApp[MAX_PATH]{};
    std::wstring udf;
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, _countof(localApp))) {
        const std::wstring base = PathJoin(localApp, L"MacLockScreen");
        CreateDirectoryW(base.c_str(), nullptr);
        udf = PathJoin(base, L"GlisseWebView2");
        CreateDirectoryW(udf.c_str(), nullptr);
    } else {
        udf = PathJoin(GetExeDir(), L"glisse_webview2");
        CreateDirectoryW(udf.c_str(), nullptr);
    }
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, udf.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(result) || !env) return S_OK;
                return OnGlisseEnvironmentCreated(env);
            }).Get());
    (void)hr;
}

// ------------------------------------------------------------------ paint

// Rasterises the liquid-glass search capsule from the light-mode [fg_*] material in
// LiquidGlass.ini (same SDF edge-ring optics as the lock-screen password field).
static bool DrawSearchLiquidGlass(const D2D1_RECT_F& sr, int previewBg = -1);
static bool CaptureSearchBackdrop(const D2D1_RECT_F& sr);
// Fixed-preset liquid glass for settings controls (buttons, sliders, switches).
// kind: 0 frosted face, 1 pressed clear lens, 2 accent rail, 3 neutral rail.
static bool DrawLiquidControl(const D2D1_RECT_F& rc, int kind, bool hot, bool pressed);

static D2D1_RECT_F SearchFieldRect(const D2D1_RECT_F& gp) {
    // There is no inset card anymore, but keep the capsule at its original comfortable
    // title-bar offset; navigation rows below move by the same amount.
    const float srTop = gp.top + 52.f, srH = 30.f;
    return D2D1::RectF(gp.left + 11.f, srTop, gp.right - 11.f, srTop + srH);
}

// Draws only the search capsule (glass + magnifier + query/placeholder).  addHits=false is
// used by the hot-update path, which repaints this component in place without touching hits.
static void PaintSearchField(bool addHits) {
    // The clean backdrop must contain the real sidebar underneath, never the lens itself.
    if (g_bgOnly) return;
    const D2D1_RECT_F gp = SidebarGlassRect();
    const D2D1_RECT_F sr = SearchFieldRect(gp);
    const float srH = sr.bottom - sr.top;
    const float pillR = srH * 0.5f;
    if (!DrawSearchLiquidGlass(sr)) {
        FillRect(sr.left, sr.top, sr.right, sr.bottom, Col(0.55f, 0.58f, 0.63f, g_sideFocus ? 0.16f : 0.13f), pillR);
    }
    const float iconCy = sr.top + srH * 0.5f;
    g_brush->SetColor(Col(0.34f, 0.36f, 0.41f, 0.95f));
    g_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(sr.left + 19.f, iconCy - 1.f), 4.6f, 4.6f), g_brush.Get(), 1.55f);
    g_rt->DrawLine(D2D1::Point2F(sr.left + 22.5f, iconCy + 2.5f), D2D1::Point2F(sr.left + 27.f, iconCy + 7.f), g_brush.Get(), 1.75f, g_tlStroke.Get());
    if (g_sideQuery.empty() && !g_sideFocus) {
        Text(g_tSide.Get(), L(L"搜索", L"Search"), sr.left + 36.f, sr.top - 1.f, sr.right - 10.f, sr.bottom, Col(0.37f, 0.39f, 0.44f));
    } else {
        std::wstring shownQuery = g_sideQuery;
        if (g_sideFocus) shownQuery += L"|";
        g_rt->PushAxisAlignedClip(D2D1::RectF(sr.left + 34.f, sr.top + 2.f, sr.right - 10.f, sr.bottom - 2.f), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        Text(g_tSide.Get(), shownQuery, sr.left + 36.f, sr.top - 1.f, sr.right - 8.f, sr.bottom, Col(0.10f, 0.11f, 0.13f));
        g_rt->PopAxisAlignedClip();
    }
    if (addHits) AddHit(H_SIDESEARCH, 0, 0, sr);
}

// Floating search-results menu.  It is anchored directly below the capsule, has exactly
// the capsule's width, and borrows the wallpaper popup menus' rounded layout and independent
// PopupGlass.ini material (the same DrawPopupLiquidGlass call and 22 px corner radius).
// Height is content-sized and capped at ten search-capsule heights; overflow scrolls.
static void PaintSearchPopup(const D2D1_RECT_F& sr) {
    g_searchMenuRect = D2D1::RectF(0, 0, 0, 0);
    g_searchMaxScroll = 0; g_searchVisibleRows = 0; g_searchTotalRows = 0;
    g_searchTrackTop = g_searchTrackBottom = 0;
    if (g_bgOnly || !g_sideFocus || g_sideQuery.empty()) return;

    std::vector<SearchResult> results = BuildSearchResults();
    const float itemH = 44.f, pad = 10.f, radius = 22.f;
    // The floating results menu is deliberately 2 px wider than the search capsule
    // (1 px on each side, keeping it optically centred under the capsule).
    const float l = sr.left - 1.f, w = sr.right - sr.left + 2.f;
    const float t = sr.bottom + 4.f;
    const float maxH = (sr.bottom - sr.top) * 10.f;
    const int total = (int)results.size();
    int shown = 0;
    float h = 50.f;
    if (total > 0) {
        int capacity = (int)floorf((maxH - pad * 2.f) / itemH);
        if (capacity < 1) capacity = 1;
        shown = (std::min)(total, capacity);
        h = pad * 2.f + itemH * (float)shown;
    }
    g_searchVisibleRows = shown;
    g_searchTotalRows = total;
    g_searchMaxScroll = total > shown ? total - shown : 0;
    ClampSmoothScroll(g_searchSmooth, (float)g_searchMaxScroll * itemH);
    const float searchPos = g_searchSmooth.pos;
    const int firstSearchRow = (std::min)(total, (int)floorf(searchPos / itemH));
    g_searchScroll = firstSearchRow;

    const D2D1_RECT_F rc = D2D1::RectF(l, t, l + w, t + h);
    g_searchMenuRect = rc;
    const bool glass = DrawPopupLiquidGlass(rc, radius);
    if (!glass) {
        FillRect(l + 1, t + 3, l + w + 1, t + h + 3, Col(0, 0, 0, 0.10f), radius);
        FillRect(l, t, l + w, t + h, Col(1, 1, 1), radius);
        StrokeRect(l, t, l + w, t + h, Col(0, 0, 0, 0.14f), radius, 1.f);
    }
    AddHit(H_SEARCHITEM, 0, -1, rc);   // the floating surface blocks clicks on the sidebar beneath it

    if (total == 0) {
        Text(g_tSmall.Get(), L(L"没有匹配的设置项", L"No matching settings"),
             l + 17, t, l + w - 12, t + h, Col(0.38f, 0.40f, 0.44f));
        return;
    }
    ComPtr<ID2D1Layer> listClip;
    if (PushRoundedClip(rc, radius, listClip)) {
        const float frac = searchPos - (float)firstSearchRow * itemH;
        for (int r = 0; ; ++r) {
            const int idx = firstSearchRow + r;
            if (idx < 0 || idx >= total) break;
            const float iy = t + pad + itemH * (float)r - frac;
            if (iy >= t + h) break;
            const SearchResult& res = results[idx];
            const D2D1_RECT_F ir = D2D1::RectF(l + pad, iy, l + w - pad, iy + itemH);
            const bool hov = g_hover >= 0 && g_hover < (int)g_hitsPrev.size() &&
                             g_hitsPrev[g_hover].kind == H_SEARCHITEM && g_hitsPrev[g_hover].arg == idx;
            if (hov) FillMacRounded(ir.left, ir.top + 1.f, ir.right, ir.bottom - 1.f, 14.f,
                                    glass ? Col(1, 1, 1, 0.30f) : Col(0, 0, 0, 0.06f));
            Text(g_tPopup.Get(), res.label, ir.left + 17.f, iy + 2.f, ir.right - 8.f, iy + 25.f, Col(0.11f, 0.11f, 0.12f));
            Text(g_tSmall.Get(), res.category, ir.left + 17.f, iy + 23.f, ir.right - 8.f, iy + 42.f, Col(0.37f, 0.39f, 0.44f));
            const float hitT = std::max(iy, t + pad), hitB = std::min(iy + itemH, t + h - pad);
            if (hitB > hitT) AddHit(H_SEARCHITEM, 0, idx, D2D1::RectF(l + pad, hitT, l + w - pad, hitB));
        }
        g_rt->PopLayer();
    }
}

static void PaintTrafficAndSidebar() {
    const D2D1_RECT_F gp = SidebarGlassRect();

    // Left sidebar: independent liquid glass using the menu optics over the page-only
    // snapshot.  The pre-pass and failure paths retain the original flat material.
    const bool sidebarGlass = !g_bgOnly && DrawSidebarLiquidGlass(gp, kGlassRadius);
    if (!sidebarGlass) {
        FillRect(gp.left, gp.top, gp.right, gp.bottom, Col(0.95f, 0.97f, 1.0f, 0.34f), kGlassRadius);
        ComPtr<ID2D1Layer> sheenClip;
        if (PushRoundedClip(gp, kGlassRadius, sheenClip)) {
            FillRect(gp.left, gp.top, gp.right, gp.top + 96.f, Col(1.0f, 1.0f, 1.0f, 0.11f));
            g_rt->PopLayer();
        }
        StrokeRect(gp.left + 0.5f, gp.top + 0.5f, gp.right - 0.5f, gp.bottom - 0.5f, Col(1.0f, 1.0f, 1.0f, 0.72f), kGlassRadius - 0.5f, 1.2f);
        StrokeRect(gp.left, gp.top, gp.right, gp.bottom, Col(0.0f, 0.0f, 0.0f, 0.10f), kGlassRadius, 1.0f);
    }

    // ---- navigation rows.  Searching no longer filters the sidebar in place: matches are
    // listed in the floating menu below the capsule, leaving the navigation intact.
    const wchar_t* namesZh[4] = {L"锁屏壁纸", L"锁屏样式", L"字体", L"关于"};
    const wchar_t* namesEn[4] = {L"Lock Screen Wallpaper", L"Lock Screen Style", L"Fonts", L"About"};
    const int sidebarOrder[4] = {1, 0, 3, 5};
    g_sidebarNavViewport = D2D1::RectF(gp.left + 1.f, gp.top + 96.f, gp.right - 1.f, gp.bottom - 8.f);
    g_sidebarNavMaxScroll = std::max(0.f, 4.f * 44.f - (g_sidebarNavViewport.bottom - g_sidebarNavViewport.top));
    g_sidebarNavMotion.logical = std::max(0.f, std::min(g_sidebarNavMaxScroll, g_sidebarNavMotion.logical));
    float y = gp.top + 96.f - g_sidebarNavMotion.pos;
    ComPtr<ID2D1Layer> navClip;
    const bool navClipped = PushRoundedClip(gp, kGlassRadius, navClip);
    for (int i = 0; i < 4; ++i) {
        int pg = sidebarOrder[i];
        // 40 px hit row; the rounded highlight inside it is 35 px tall.
        D2D1_RECT_F r = D2D1::RectF(gp.left + 10.f, y, gp.right - 10.f, y + 40.f);
        // The visible highlight is 5 px shorter than the 40 px hit row, centred vertically.
        D2D1_RECT_F rh = D2D1::RectF(r.left, r.top + 2.5f, r.right, r.bottom - 2.5f);
        bool hovered = g_hover >= 0 && g_hover < (int)g_hitsPrev.size() && g_hitsPrev[g_hover].kind == H_SIDEBAR && g_hitsPrev[g_hover].arg == pg;
        if (g_page == pg) {
            // Restored the brighter blue, in a generously rounded macOS-style shape.
            FillMacRounded(rh.left, rh.top, rh.right, rh.bottom, 17.5f, Col(0.030f, 0.390f, 0.965f, 1.0f));
        } else if (hovered) {
            FillMacRounded(rh.left, rh.top, rh.right, rh.bottom, 17.5f, Col(0.15f, 0.17f, 0.22f, 0.060f));
        }
        // macOS-style leading icon column: identical 26 px slot (centred on the old 28 px box) and 40 px text inset on every row.
        const float iconX = r.left + 7.f, iconY = r.top + 7.f;
        if (ID2D1Bitmap* icon = SidebarIconForPage(pg)) {
            g_rt->DrawBitmap(icon, D2D1::RectF(iconX, iconY, iconX + 26.f, iconY + 26.f), 1.0f,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        Text(g_page == pg ? g_tSideBold.Get() : g_tSide.Get(), L(namesZh[i], namesEn[i]), r.left + 40.f, r.top, r.right - 6.f, r.bottom,
             g_page == pg ? Col(1.0f, 1.0f, 1.0f, 0.99f) : Col(0.11f, 0.11f, 0.12f));
        D2D1_RECT_F vr = D2D1::RectF(std::max(r.left, g_sidebarNavViewport.left), std::max(r.top, g_sidebarNavViewport.top),
                                    std::min(r.right, g_sidebarNavViewport.right), std::min(r.bottom, g_sidebarNavViewport.bottom));
        if (vr.right > vr.left && vr.bottom > vr.top) AddHit(H_SIDEBAR, 0, pg, vr);
        y += 44.f;
    }
    if (navClipped) g_rt->PopLayer();

    // ---- traffic lights: vector rendition of the macOS 26 (Tahoe) icons from
    // aw3r1se/macOS-traffic-lights (MIT).  The SVGs are 14 px on a 28-unit viewBox,
    // mapped through k = 0.5 around the button centre.
    struct TlStyle { unsigned outer, inner, glyph; };
    static const TlStyle kDefault[3] = {
        {0xF2001B, 0xFF5C60, 0}, {0xEFAE00, 0xFAC800, 0}, {0x00AC00, 0x35C759, 0}};
    static const TlStyle kHover[3] = {
        {0xF2001B, 0xFF5C60, 0x802F31}, {0xEFAE00, 0xFAC800, 0x7E640C}, {0x00AC00, 0x35C759, 0x1E632D}};
    static const TlStyle kPressed[3] = {
        {0xCB0518, 0xD44C50, 0x6A2728}, {0xC89200, 0xD0A505, 0x68530B}, {0x008F03, 0x2EA44B, 0x195225}};
    static const TlStyle kInactive = {0xB9BBC1, 0xD4D5DA, 0};
    const HWND fg = GetForegroundWindow();
    const bool winActive = (g_hwnd == nullptr) || (fg == g_hwnd) || (g_wvHwnd && fg == g_wvHwnd);
    const float k = 0.5f;
    // Keep the red light's outer-left edge aligned with the search capsule's left edge.
    const float tlRadius = 14.f * k;
    const float tlCx0 = SearchFieldRect(gp).left + tlRadius;
    for (int i = 0; i < 3; ++i) {
        float cx = tlCx0 + 20.f * i, cy = 24.f;
        bool hovered = g_hover >= 0 && g_hover < (int)g_hitsPrev.size() &&
                       g_hitsPrev[g_hover].kind == H_TRAFFIC && g_hitsPrev[g_hover].arg == i;
        bool pressed = g_tlDown == i && hovered;
        const TlStyle* st = &kDefault[i];
        bool glyph = false;
        if (i == 2) {
            // The zoom / full-screen control is intentionally disabled: always
            // keep its neutral grey appearance, regardless of focus or hover.
            st = &kInactive;
        } else if (!winActive && !hovered) {
            st = &kInactive;
        } else if (pressed) {
            st = &kPressed[i];
            glyph = true;
        } else if (hovered) {
            st = &kHover[i];
            glyph = true;
        }
        g_brush->SetColor(Hex(st->outer));
        g_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), tlRadius, tlRadius), g_brush.Get());
        g_brush->SetColor(Hex(st->inner));
        g_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13.f * k, 13.f * k), g_brush.Get());
        if (glyph) {
            g_brush->SetColor(Hex(st->glyph));
            auto P = [&](float x, float y) { return D2D1::Point2F(cx + (x - 14.f) * k, cy + (y - 14.f) * k); };
            if (i == 0) {
                g_rt->DrawLine(P(9, 9), P(19, 19), g_brush.Get(), 4.5f * k, g_tlStroke.Get());
                g_rt->DrawLine(P(19, 9), P(9, 19), g_brush.Get(), 4.5f * k, g_tlStroke.Get());
            } else if (i == 1) {
                g_rt->DrawLine(P(8, 14), P(20, 14), g_brush.Get(), 4.f * k, g_tlStroke.Get());
            } else {
                ComPtr<ID2D1PathGeometry> pg;
                if (SUCCEEDED(g_d2d->CreatePathGeometry(&pg))) {
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(pg->Open(&sink))) {
                        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
                        sink->BeginFigure(P(8, 8), D2D1_FIGURE_BEGIN_FILLED);
                        D2D1_POINT_2F a[] = {P(18, 8), P(8, 18)};
                        sink->AddLines(a, 2);
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->BeginFigure(P(20, 20), D2D1_FIGURE_BEGIN_FILLED);
                        D2D1_POINT_2F b[] = {P(10, 20), P(20, 10)};
                        sink->AddLines(b, 2);
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();
                        g_rt->FillGeometry(pg.Get(), g_brush.Get());
                    }
                }
            }
        }
        if (i < 2) AddHit(H_TRAFFIC, 0, i, D2D1::RectF(cx - 9, cy - 9, cx + 9, cy + 9));
    }

    // The capsule is the top foreground layer. Rows remain visible underneath it and
    // continue into the upper glass instead of ending at an artificial white cut-off.
    if (!g_bgOnly) {
        const D2D1_RECT_F sr = SearchFieldRect(gp);
        CaptureSearchBackdrop(sr);
        PaintSearchField(true);
        PaintSearchPopup(sr);
    }
}

// ------------------------------------------------------------------ lock screen wallpaper page

static ComPtr<ID2D1Bitmap> g_wpPreview;
static std::wstring g_wpPreviewKey;

struct WpPopupSpec {
    std::vector<std::pair<std::wstring, int>> items;
    int cur = -1;
};

static WpPopupSpec WpPopupForUid(int uid) {
    WpPopupSpec ps;
    if (uid == 27) {   // wallpaper frame rate
        ps.items.push_back(std::make_pair(L(L"自动", L"Auto"), 30));
        static const int fps[] = {15, 30, 60, 90, 120, 144};
        for (int f : fps) ps.items.push_back(std::make_pair(Fmt(L"%d fps", f), f));
        // 30 fps is also the historic "Auto" value; prefer showing the explicit 30 fps entry.
        for (size_t i = 1; i < ps.items.size(); ++i) if (ps.items[i].second == g_cfg.wp_fps) ps.cur = (int)i;
    } else if (uid == 28) {
        std::wstring n[] = {L(L"自动", L"Auto"), L"2160p", L"1440p", L"1080p", L"720p", L"480p", L"360p"};
        const int v[] = {0, 2160, 1440, 1080, 720, 480, 360};
        for (int i = 0; i < 7; ++i) ps.items.push_back(std::make_pair(std::wstring(n[i]), v[i]));
        ps.cur = ChoiceIndex(28, g_cfg.wp_res);
    } else if (uid == 29) {
        ps.items.push_back(std::make_pair(L(L"填满屏幕", L"Fill screen"), 0));
        ps.items.push_back(std::make_pair(L(L"保持原大小", L"Original size"), 1));
        ps.cur = g_cfg.wp_fill ? 1 : 0;
    } else if (uid == 21) {
        ps.items.push_back(std::make_pair(L(L"跟随系统", L"System"), 0));
        ps.items.push_back(std::make_pair(L(L"图片", L"Picture"), 1));
        ps.items.push_back(std::make_pair(L(L"Wallpaper Engine", L"Wallpaper Engine"), 2));
        ps.items.push_back(std::make_pair(L(L"纯色", L"Solid"), 3));
        ps.cur = g_bgIdx;
    }
    return ps;
}

static std::wstring WpDropdownText(int uid) {
    WpPopupSpec ps = WpPopupForUid(uid);
    if (ps.cur >= 0 && ps.cur < (int)ps.items.size()) return ps.items[ps.cur].first;
    if (uid == 27) return Fmt(L"%d fps", g_cfg.wp_fps);
    return ps.items.empty() ? std::wstring() : ps.items[0].first;
}

static void WpPushRound(float l, float t, float r, float b, float rad) {
    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    g_d2d->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(l, t, r, b), rad, rad), &geo);
    g_rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get()), nullptr);
}

static void PaintWpTextField(float cx, float cw, float y0, int uid, const std::wstring& label, std::wstring* ps, const std::wstring& hint) {
    const float accent[3] = {0.04f, 0.52f, 1.0f};
    const float rowH = 50.f;
    float cy = y0 + rowH / 2.f;
    FillRect(cx, y0, cx + cw, y0 + rowH, Col(0.957f, 0.957f, 0.965f), 12.f);
    Text(g_tLabel.Get(), label, cx + 16, y0, cx + cw - 330, y0 + rowH, Col(0.11f, 0.11f, 0.12f));
    float w = 300.f, h = 30.f, x1 = cx + cw - 14.f, x0 = x1 - w;
    D2D1_RECT_F r = D2D1::RectF(x0, cy - h / 2, x1, cy + h / 2);
    bool focused = g_focusId == uid;
    FillRect(r.left, r.top, r.right, r.bottom, Col(1, 1, 1), 10.f);
    if (focused) StrokeRect(r.left, r.top, r.right, r.bottom, Col(accent[0], accent[1], accent[2]), 10.f, 2.f);
    std::wstring txt = ps ? *ps : L"";
    g_rt->PushAxisAlignedClip(D2D1::RectF(x0 + 2, cy - h / 2 + 2, x1 - 2, cy + h / 2 - 2), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (txt.empty() && !focused) {
        Text(g_tValue.Get(), hint, x0 + 16, cy - h / 2, x1 - 14, cy + h / 2, Col(0.58f, 0.58f, 0.61f));
    } else {
        std::wstring shown = txt;
        if (focused) shown += L"|";
        Text(g_tValue.Get(), shown, x0 + 16, cy - h / 2, x1 - 14, cy + h / 2, Col(0.11f, 0.11f, 0.12f));
    }
    g_rt->PopAxisAlignedClip();
    AddHit(H_TEXT, uid, 0, r, ps);
}

// Fit a wallpaper title into one grid cell: too-long names end in an ellipsis instead of
// running past the cell / window edge.
static std::wstring FitWallpaperTitle(const std::wstring& text, float maxW) {
    if (text.empty() || maxW <= 0.0f) return text;
    static ComPtr<IDWriteTextFormat> mf;
    if (!mf) {
        g_dw->CreateTextFormat(g_fontFamily.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL, 12.5f, LanguageLocale(g_langId), &mf);
        if (mf) mf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    if (!mf) return text;
    auto widthOf = [&](const std::wstring& t) -> float {
        if (t.empty()) return 0.0f;
        ComPtr<IDWriteTextLayout> lay;
        if (FAILED(g_dw->CreateTextLayout(t.c_str(), (UINT32)t.size(), mf.Get(), 4096.0f, 64.0f, &lay))) return 0.0f;
        DWRITE_TEXT_METRICS m{};
        lay->GetMetrics(&m);
        return m.widthIncludingTrailingWhitespace;
    };
    if (widthOf(text) <= maxW) return text;
    const std::wstring ell = L"\x2026";
    if (widthOf(ell) > maxW) return std::wstring();
    auto isHigh = [](wchar_t ch) { return ch >= 0xD800 && ch <= 0xDBFF; };
    size_t lo = 0, hi = text.size();
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        size_t cut = mid;
        if (cut > 0 && isHigh(text[cut - 1])) --cut;
        if (widthOf(text.substr(0, cut) + ell) <= maxW) lo = mid; else hi = mid;
    }
    if (lo > 0 && isHigh(text[lo - 1])) --lo;
    std::wstring out = text.substr(0, lo) + ell;
    if (widthOf(out) > maxW) out = ell;
    return out;
}

static void PaintWeGrid(float cx, float cw, float y0) {
    const float accent[3] = {0.04f, 0.52f, 1.0f};
    LoadWeWallpapers();
    const float gridTop = y0;
    const float gridBottom = g_layoutH - kGlassBottomGap;
    g_weListRect = D2D1::RectF(cx, gridTop, cx + cw, gridBottom);
    const float viewLeft = SidebarGlassRect().left;       // cards may travel underneath the glass
    const float viewRight = cx + cw;
    const float sidebarRight = SidebarGlassRect().right;
    g_weRowStep = kWeTileW + kWeGapX;

    struct WeLane {
        std::wstring title;
        std::vector<int> items;
        float maxPx = 0.f;
    };
    WeLane lanes[4];
    std::wstring q = ToLower(g_weQuery);
    int total = 0;
    for (int i = 0; i < (int)g_weItems.size(); ++i) {
        const WeWallpaper& item = g_weItems[i];
        if (!q.empty() && ToLower(item.title).find(q) == std::wstring::npos) continue;
        const std::wstring type = ToLower(item.type);
        const int lane = type == L"scene" ? 0 : (type == L"video" ? 1 : (type == L"web" ? 2 : 3));
        lanes[lane].items.push_back(i);
        ++total;
    }
    static const wchar_t* laneZh[4] = {L"场景", L"视频", L"网页", L"其他"};
    static const wchar_t* laneEn[4] = {L"Scenes", L"Videos", L"Web", L"Other"};
    float furthest = 0.f;
    for (int k = 0; k < 4; ++k) {
        if (lanes[k].items.empty()) continue;
        lanes[k].title = L(laneZh[k], laneEn[k]);
        const float n = (float)lanes[k].items.size();
        const float totalW = n * kWeTileW + (n - 1.f) * kWeGapX;
        lanes[k].maxPx = std::max(0.f, totalW - cw);
        furthest = std::max(furthest, lanes[k].maxPx);
    }
    g_weMaxScroll = (int)ceilf(furthest);
    for (int k = 0; k < 4; ++k) {
        g_weLaneMaxScroll[k] = lanes[k].maxPx;
        g_weLaneWheelRect[k] = D2D1::RectF(0, 0, 0, 0);
        ClampSmoothScroll(g_weSmooth[k], lanes[k].maxPx);
    }
    const float wePos = 0.f;   // legacy scrollbar hint only; drawing uses each shelf's position
    g_weScroll = (std::min)(std::max(0, total), (int)floorf(wePos / g_weRowStep));
    g_weTrackTop = g_weTrackBottom = 0;
    g_weViewCount = total;
    g_weVisibleRows = 4;
    if (total == 0) {
        std::wstring msg = UiWeDir().empty() ? L(L"没有找到 Wallpaper Engine，请在关于中填写安装目录", L"Wallpaper Engine not found — fill in the folder in About")
            : (g_weItems.empty() ? L(L"没有找到壁纸项目", L"No wallpapers found") : L(L"没有匹配的壁纸", L"No matching wallpapers"));
        Text(g_tLabel.Get(), msg, cx + 6, gridTop + 6, cx + cw, gridTop + 36, Col(0.55f, 0.55f, 0.58f));
        return;
    }
    int thumbTw = 0, thumbTh = 0;
    WeThumbTargetSize(thumbTw, thumbTh);
    if (!g_offscreenShot) {
        // Put every card currently visible in any lane (including the exposed strip
        // beside the sidebar) at the head of the queue.
        for (int k = 0; k < 4; ++k) {
            if (lanes[k].items.empty()) continue;
            const float lanePos = g_weSmooth[k].pos;
            for (int j = 0; j < (int)lanes[k].items.size(); ++j) {
                const float x0 = cx + j * g_weRowStep - lanePos;
                if (x0 >= viewRight) break;
                if (x0 + kWeTileW <= viewLeft) continue;
                const auto& item = g_weItems[lanes[k].items[j]];
                if (!item.thumb && !item.thumbFailed && !item.preview.empty())
                    RequestWeThumb(item.preview, thumbTw, thumbTh, true);
            }
        }
        // Warm the rest while the user reads or scrolls.  Later paints promote newly
        // visible cards above, so sliding sideways never waits for the whole library.
        for (const auto& item : g_weItems) {
            if (!item.thumb && !item.thumbFailed && !item.preview.empty())
                RequestWeThumb(item.preview, thumbTw, thumbTh, false);
        }
    }
    if (g_weSuppressGridPaint) return;
    ComPtr<ID2D1Layer> gridClipLayer;
    const D2D1_RECT_F gridClip = D2D1::RectF(viewLeft, gridTop, viewRight, gridBottom);
    const bool gridClipIsLayer = PushRoundedClip(gridClip, 12.f, gridClipLayer);
    if (!gridClipIsLayer) g_rt->PushAxisAlignedClip(gridClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    int laneSlot = 0;
    for (int k = 0; k < 4; ++k) {
        if (lanes[k].items.empty()) continue;
        const float laneTop = gridTop + laneSlot * kWeLaneH;
        ++laneSlot;
        g_weLaneWheelRect[k] = D2D1::RectF(cx, laneTop, viewRight, std::min(gridBottom, laneTop + kWeLaneH));
        Text(g_tSideBold.Get(), lanes[k].title.c_str(), cx, laneTop, viewRight, laneTop + kWeHeadingH,
             Col(0.11f, 0.11f, 0.12f));
        const float y0c = laneTop + kWeHeadingH + kWeHeadingGap;
        const float lanePos = g_weSmooth[k].pos;
        for (int j = 0; j < (int)lanes[k].items.size(); ++j) {
            const int idx = lanes[k].items[j];
            WeWallpaper& it = g_weItems[idx];
            const float x0 = cx + j * g_weRowStep - lanePos;
            if (x0 >= viewRight) break;
            if (x0 + kWeTileW <= viewLeft) continue;
            D2D1_RECT_F tr = D2D1::RectF(x0, y0c, x0 + kWeTileW, y0c + kWeTileH);
            bool sel = !g_cfg.we_item.empty() && _wcsicmp(g_cfg.we_item.c_str(), it.dir.c_str()) == 0;
            if (!it.thumbTried) {
                it.thumbTried = true;
                if (g_offscreenShot) it.thumb = LoadThumb(it.preview, thumbTw, thumbTh);
                else if (!it.preview.empty()) RequestWeThumb(it.preview, thumbTw, thumbTh, true);
                else it.thumbFailed = true;
            }
            if (!it.thumb && !it.thumbFailed && !g_offscreenShot) {
                bool finished = false;
                auto decoded = TakeWeThumb(it.preview, thumbTw, thumbTh, finished);
                if (finished) {
                    if (decoded && decoded->w == thumbTw && decoded->h == thumbTh && g_wic) {
                        ComPtr<IWICBitmap> wb;
                        const UINT stride = (UINT)decoded->w * 4;
                        if (SUCCEEDED(g_wic->CreateBitmapFromMemory((UINT)decoded->w, (UINT)decoded->h,
                                GUID_WICPixelFormat32bppPBGRA, stride, (UINT)decoded->pixels.size(),
                                const_cast<BYTE*>(decoded->pixels.data()), &wb))) {
                            g_rt->CreateBitmapFromWicBitmap(wb.Get(), nullptr, &it.thumb);
                        }
                    }
                    if (!it.thumb) it.thumbFailed = true;
                }
            }
            if (!it.thumb && !it.thumbFailed && !g_offscreenShot) {
                // A cell that is already visible must never wait for a background handoff:
                // upload its preloaded result above, or decode it in this very frame.
                it.thumb = LoadThumb(it.preview, thumbTw, thumbTh);
                if (!it.thumb) it.thumbFailed = true;
            }
            if (it.thumb) {
                // Round the visible cut edge too when a shelf continues past the right side.
                const float shownRight = std::min(tr.right, viewRight);
                const float tileRadius = std::min(8.f, std::max(0.f, shownRight - tr.left) * 0.5f);
                WpPushRound(tr.left, tr.top, shownRight, tr.bottom, tileRadius);
                g_rt->DrawBitmap(it.thumb.Get(), tr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                g_rt->PopLayer();
            } else {
                const float shownRight = std::min(tr.right, viewRight);
                FillRect(tr.left, tr.top, shownRight, tr.bottom, Col(0.90f, 0.91f, 0.93f), 8.f);
            }
            if (sel) StrokeRect(tr.left, tr.top, std::min(tr.right, viewRight), tr.bottom, Col(accent[0], accent[1], accent[2]), 8.f, 2.5f);

            std::wstring titleShown = FitWallpaperTitle(it.title, kWeTileW - 6.0f);
            Text(g_tSmall.Get(), titleShown, x0 + 3, y0c + kWeTileH + 1, x0 + kWeTileW - 3, y0c + kWeTileH + 1 + kWeTitleH,
                 sel ? Col(accent[0], accent[1], accent[2]) : Col(0.13f, 0.13f, 0.15f));
            // Only the exposed part of a card is clickable.  The glass sidebar keeps
            // ownership of its own surface, including its otherwise empty lower half.
            const float hitL = std::max(x0, sidebarRight), hitR = std::min(x0 + kWeTileW, viewRight);
            const float hitT = std::max(y0c, gridTop), hitB = std::min(y0c + kWeTileH + 1 + kWeTitleH, gridBottom);
            if (hitR > hitL + 0.5f && hitB > hitT + 0.5f)
                AddHit(H_WEITEM, 800, idx, D2D1_RECT_F(hitL, hitT, hitR, hitB));
        }
    }
    if (gridClipIsLayer) g_rt->PopLayer();
    else g_rt->PopAxisAlignedClip();
}
static void PaintWallpaperPage(float cx, float cw) {
    const float top = kTitleH + 10.f;
    const float cardH = 152.f;
    const float accent[3] = {0.04f, 0.52f, 1.0f};

    // (no card box here: the preview and the dropdown rows sit directly on the page background)

    // ---- selected wallpaper preview
    if (g_cfg.bg_mode == L"we") LoadWeWallpapers();
    std::wstring src;
    if (g_cfg.bg_mode == L"we") {
        for (auto& it : g_weItems)
            if (!g_cfg.we_item.empty() && _wcsicmp(it.dir.c_str(), g_cfg.we_item.c_str()) == 0) { src = it.preview; break; }
        if (src.empty())
            for (auto& it : g_weItems) if (!it.preview.empty()) { src = it.preview; break; }
    } else if (g_cfg.bg_mode == L"image") {
        src = g_cfg.image_path;
    }
    // Keep the preview vertically centred on the right-hand label group (centre y=164):
    // the extra height grows symmetrically above and below rather than only downward.
    const float pvH = 123.f, pvW = 204.25f, pvX = cx, pvY = top + 76.f - pvH / 2.f;
    if (g_wpPreviewKey != src) {
        g_wpPreviewKey = src;
        g_wpPreview = src.empty() ? nullptr : LoadThumb(src, 392, 224);
    }
    FillRect(pvX, pvY, pvX + pvW, pvY + pvH, Col(0.957f, 0.957f, 0.965f), 12.f);
    if (g_wpPreview) {
        WpPushRound(pvX, pvY, pvX + pvW, pvY + pvH, 12.f);
        g_rt->DrawBitmap(g_wpPreview.Get(), D2D1::RectF(pvX, pvY, pvX + pvW, pvY + pvH), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        g_rt->PopLayer();
    } else {
        Text(g_tCenter.Get(), L(L"暂无预览", L"No preview"), pvX, pvY, pvX + pvW, pvY + pvH, Col(0.45f, 0.45f, 0.48f));
    }

    // ---- dropdown rows: frame rate / resolution / background source / fill mode
    const int uids[4] = {27, 28, 21, 29};
    const wchar_t* zhLabel[4] = {L"帧率", L"分辨率", L"背景来源", L"填充方式"};
    const wchar_t* enLabel[4] = {L"Frame rate", L"Resolution", L"Background source", L"Fill mode"};
    const float rx0 = pvX + pvW + 26.f, rx1 = cx + cw - 16.f;
    const float startY = top + 8.f, rh = 34.f;
    for (int i = 0; i < 4; ++i) {
        float y0 = startY + rh * i, cy = y0 + rh / 2.f;
        if (g_jumpUid == uids[i]) {
            FillMacRounded(rx0 - 8, y0 + 2, rx1 + 8, y0 + rh - 2, 8.f, Col(accent[0], accent[1], accent[2], 0.13f));
        }
        Text(g_tLabel.Get(), L(zhLabel[i], enLabel[i]), rx0, y0, rx0 + 160, y0 + rh, Col(0.11f, 0.11f, 0.12f));
        float bw = 148.f, bh = 26.f;
        D2D1_RECT_F r = D2D1::RectF(rx1 - bw, cy - bh / 2, rx1, cy + bh / 2);
        AddHit(H_DROPDOWN, uids[i], 0, r);
        bool active = g_popupUid == uids[i];
        Text(g_tValue.Get(), WpDropdownText(uids[i]), r.left + 8, r.top, r.right - 28, r.bottom, active ? Col(accent[0], accent[1], accent[2]) : Col(0.11f, 0.11f, 0.12f));
        float ax = r.right - 15.f, ay = cy;
        g_brush->SetColor(Col(0.34f, 0.34f, 0.37f));
        g_rt->DrawLine(D2D1::Point2F(ax - 4, ay - 1.5f), D2D1::Point2F(ax, ay - 5.5f), g_brush.Get(), 1.3f);
        g_rt->DrawLine(D2D1::Point2F(ax, ay - 5.5f), D2D1::Point2F(ax + 4, ay - 1.5f), g_brush.Get(), 1.3f);
        g_rt->DrawLine(D2D1::Point2F(ax - 4, ay + 1.5f), D2D1::Point2F(ax, ay + 5.5f), g_brush.Get(), 1.3f);
        g_rt->DrawLine(D2D1::Point2F(ax, ay + 5.5f), D2D1::Point2F(ax + 4, ay + 1.5f), g_brush.Get(), 1.3f);
        if (active) g_wpPopupAnchor = r;
    }

    // Hairline between the preview/options block and the wallpaper shelves.  Same neutral
    // tone as the settings row dividers; the shelf layout below stays unchanged.
    const float dividerY = top + cardH + 6.f;
    FillRect(cx, dividerY, cx + cw, dividerY + 1.f, Col(0.885f, 0.885f, 0.90f));

    if (g_cfg.bg_mode == L"we") {
        g_weBaseCx = cx; g_weBaseCw = cw; g_weBaseY = top + cardH + 18.f;
        PaintWeGrid(cx, cw, g_weBaseY);
    } else if (g_cfg.bg_mode == L"image") {
        PaintWpTextField(cx, cw, top + cardH + 18.f, 22, L(L"图片路径", L"Picture path"), &g_cfg.image_path, L(L"例如 C:\\Pictures\\wall.jpg", L"e.g. C:\\Pictures\\wall.jpg"));
    } else if (g_cfg.bg_mode == L"color") {
        PaintWpTextField(cx, cw, top + cardH + 18.f, 23, L(L"纯色颜色", L"Solid colour"), &g_cfg.color, L"#1E2430");
    } else {
        Text(g_tSmall.Get(), L(L"跟随系统当前的桌面壁纸（可在“背景来源”中更换）", L"Follows the current Windows desktop wallpaper (change it in Background source)"), cx + 4, top + cardH + 18.f, cx + cw, top + cardH + 46.f, Col(0.45f, 0.45f, 0.48f));
    }

    // ---- popup menu (drawn last so it floats above everything on this page)
    if (g_popupUid != 0 && !g_bgOnly) {
        WpPopupSpec ps = WpPopupForUid(g_popupUid);
        if (!ps.items.empty()) {
            const float itemH = 30.f, pad = 10.f;
            float w = g_wpPopupAnchor.right - g_wpPopupAnchor.left + 22.f;
            if (w < 176.f) w = 176.f;
            float l = g_wpPopupAnchor.right - w, t = g_wpPopupAnchor.bottom + 4.f;
            float h = itemH * (float)ps.items.size() + pad * 2;
            if (t + h > g_layoutH - 78.f) t = g_wpPopupAnchor.top - h - 4.f;
            if (t < 4.f) t = 4.f;
            const float popR = 22.f;
            const bool glassMenu = DrawPopupLiquidGlass(D2D1::RectF(l, t, l + w, t + h), popR);
            if (!glassMenu) {
                FillRect(l + 1, t + 3, l + w + 1, t + h + 3, Col(0, 0, 0, 0.10f), 9.f);
                FillRect(l, t, l + w, t + h, Col(1, 1, 1), 9.f);
                StrokeRect(l, t, l + w, t + h, Col(0, 0, 0, 0.14f), 9.f, 1.f);
            }
            for (int i = 0; i < (int)ps.items.size(); ++i) {
                float iy = t + pad + itemH * i;
                D2D1_RECT_F ir = D2D1::RectF(l + pad, iy, l + w - pad, iy + itemH);
                AddHit(H_POPUPITEM, g_popupUid, ps.items[i].second, ir);
                bool hov = g_hover == (int)g_hits.size() - 1;
                bool cur = i == ps.cur;
                if (hov) FillMacRounded(ir.left, ir.top + 0.5f, ir.right, ir.bottom - 0.5f, 14.f,
                                        glassMenu ? Col(1, 1, 1, 0.30f) : Col(0, 0, 0, 0.06f));
                Text(g_tPopup.Get(), ps.items[i].first, ir.left + 17, ir.top, ir.right - 12, ir.bottom, Col(0.11f, 0.11f, 0.12f));
            }
        }
    }
}

// Fonts preview: a read-only crop of the real lock screen, rendered at native display
// resolution from the current wallpaper still.  The date/clock use the same liquid-glass
// renderer and Gaussian text treatment as the lock screen; the settings page only scales
// and clips the finished frame to this card.
static std::wstring FontPreviewTimeKey() {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t b[80];
    if (g_cfg.show_seconds)
        swprintf_s(b, L"%04u-%02u-%02u %02u:%02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    else
        swprintf_s(b, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return b;
}

static void PaintFontPreview(float cx, float cw, float top, float h) {
    const D2D1_RECT_F pr = D2D1::RectF(cx, top, cx + cw, top + h);
    if (g_lockPreviewKind != 2) g_lockPreviewDirty = true;
    const std::wstring timeKey = FontPreviewTimeKey();
    if (timeKey != g_fontPreviewTimeKey) g_lockPreviewDirty = true;
    if (!g_bgOnly && g_lockPreviewDirty && !ControlMotionActive() && (g_hwnd || g_offscreenShot)) {
        RECT mon{};
        int pw = 1920, ph = 1080;
        if (GetPrimaryMonitorRect(&mon)) {
            pw = mon.right - mon.left;
            ph = mon.bottom - mon.top;
        }
        if (pw >= 64 && ph >= 64) {
            // Use the real lock-screen renderer at the user's current font sizes, with the
            // clock and date enlarged 2x for this preview frame only. Never save these
            // overrides and never draw the power button in the preview.
            LockPreviewSetMaterialMode(false);
            Config previewCfg = g_cfg;
            previewCfg.clock_scale *= 2.0f;
            previewCfg.show_power = false;
            const std::vector<unsigned char>* px = LockPreviewRender(previewCfg, g_langId, pw, ph);
            if (px && px->size() == (size_t)pw * ph * 4) {
                ComPtr<IWICBitmap> wb;
                HRESULT hr = g_wic->CreateBitmapFromMemory((UINT)pw, (UINT)ph, GUID_WICPixelFormat32bppPBGRA,
                    (UINT)pw * 4, (UINT)px->size(), const_cast<BYTE*>(px->data()), &wb);
                ComPtr<ID2D1Bitmap> bmp;
                if (SUCCEEDED(hr) && SUCCEEDED(g_rt->CreateBitmapFromWicBitmap(wb.Get(), nullptr, &bmp))) {
                    g_lockPreviewWic = wb;
                    g_lockPreviewBmp = bmp;
                    g_lockPreviewDirty = false;
                    g_lockPreviewKind = 2;
                    g_fontPreviewTimeKey = timeKey;
                    if (g_hwnd) KillTimer(g_hwnd, 1340);
                }
            }
        }
    }
    if (g_lockPreviewDirty && g_hwnd && !ControlMotionActive()) SetTimer(g_hwnd, 1340, 75, nullptr);
    if (g_lockPreviewBmp && g_lockPreviewKind == 2) {
        const D2D1_SIZE_U ps = g_lockPreviewBmp->GetPixelSize();
        const float sw = (float)ps.width, sh = (float)ps.height;
        // Full width of the lock screen's upper band; for a portrait primary, keep the crop
        // centred on the clock instead of stretching the picture.
        float cropW = sw, cropH = sw * h / cw;
        if (cropH > sh) { cropH = sh; cropW = cropH * cw / h; }
        const float cropX = (sw - cropW) * 0.5f;
        float cropY = (cropH < sh - 0.5f) ? floorf(sh * 0.190f - cropH * 0.5f) : 0.f;
        if (cropY < 0.f) cropY = 0.f;
        if (cropY > sh - cropH) cropY = sh - cropH;
        const D2D1_RECT_F src = D2D1::RectF(cropX, cropY, cropX + cropW, cropY + cropH);
        ComPtr<ID2D1Layer> clip;
        if (PushRoundedClip(pr, 16.f, clip)) {
            g_rt->DrawBitmap(g_lockPreviewBmp.Get(), pr, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
            g_rt->PopLayer();
        }
    } else {
        FillRect(cx, top, cx + cw, top + h, Col(0.075f, 0.090f, 0.115f), 16.f);
        Text(g_tCenter.Get(), L(L"正在生成预览…", L"Rendering preview…"), cx, top, cx + cw, top + h,
             Col(1.f, 1.f, 1.f, 0.72f));
    }
    StrokeRect(cx + 0.5f, top + 0.5f, cx + cw - 0.5f, top + h - 0.5f, Col(0, 0, 0, 0.10f), 16.f, 1.f);
}

// Lock Screen Style preview: ordinary lock-screen composition rendered read-only by the
// product's own renderer, with the current style settings, wallpaper still, date/time,
// avatar/name, password field and power controls. Nothing is enlarged or cropped.
static void PaintStylePreview(float l, float t, float w, float h) {
    const D2D1_RECT_F pr = D2D1::RectF(l, t, l + w, t + h);
    g_lockPreviewRect = pr;
    if (g_lockPreviewKind != 3) g_lockPreviewDirty = true;
    const std::wstring timeKey = FontPreviewTimeKey();
    if (timeKey != g_stylePreviewTimeKey) g_lockPreviewDirty = true;
    if (!g_bgOnly && g_lockPreviewDirty && !ControlMotionActive() && (g_hwnd || g_offscreenShot)) {
        RECT mon{};
        int pw = 1920, ph = 1080;
        if (GetPrimaryMonitorRect(&mon)) {
            pw = mon.right - mon.left;
            ph = mon.bottom - mon.top;
        }
        if (pw >= 64 && ph >= 64) {
            LockPreviewSetStyleMode();
            const std::vector<unsigned char>* px = LockPreviewRender(g_cfg, g_langId, pw, ph);
            if (px && px->size() == (size_t)pw * ph * 4) {
                ComPtr<IWICBitmap> wb;
                HRESULT hr = g_wic->CreateBitmapFromMemory((UINT)pw, (UINT)ph, GUID_WICPixelFormat32bppPBGRA,
                    (UINT)pw * 4, (UINT)px->size(), const_cast<BYTE*>(px->data()), &wb);
                ComPtr<ID2D1Bitmap> bmp;
                if (SUCCEEDED(hr) && SUCCEEDED(g_rt->CreateBitmapFromWicBitmap(wb.Get(), nullptr, &bmp))) {
                    g_lockPreviewWic = wb;
                    g_lockPreviewBmp = bmp;
                    g_lockPreviewDirty = false;
                    g_lockPreviewKind = 3;
                    g_stylePreviewTimeKey = timeKey;
                    if (g_hwnd) KillTimer(g_hwnd, 1340);
                }
            }
        }
    }
    if (g_lockPreviewDirty && g_hwnd && !ControlMotionActive()) SetTimer(g_hwnd, 1340, 75, nullptr);
    if (g_lockPreviewBmp && g_lockPreviewKind == 3) {
        if (g_lockPreviewFull) {
            g_rt->DrawBitmap(g_lockPreviewBmp.Get(), pr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            ComPtr<ID2D1Layer> clip;
            if (PushRoundedClip(pr, 16.f, clip)) {
                g_rt->DrawBitmap(g_lockPreviewBmp.Get(), pr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                g_rt->PopLayer();
            }
        }
    } else {
        FillRect(pr.left, pr.top, pr.right, pr.bottom, Col(0.075f, 0.090f, 0.115f), 16.f);
        Text(g_tCenter.Get(), L(L"正在生成预览…", L"Rendering preview…"), pr.left, pr.top, pr.right, pr.bottom,
             Col(1.f, 1.f, 1.f, 0.72f));
    }
    if (!g_lockPreviewFull)
        StrokeRect(pr.left + 0.5f, pr.top + 0.5f, pr.right - 0.5f, pr.bottom - 0.5f, Col(0, 0, 0, 0.10f), 16.f, 1.f);
}


static bool ControlHovered(int uid) {
    return g_hover >= 0 && g_hover < (int)g_hitsPrev.size() && g_hitsPrev[g_hover].uid == uid;
}

static void DrawPageTitle() {
    const float cx = kSideW + 30.f;
    const wchar_t* titlesZh[6] = {L"锁屏样式", L"锁屏壁纸", L"", L"字体", L"", L"关于"};
    const wchar_t* titlesEn[6] = {L"Lock Screen Style", L"Lock Screen Wallpaper", L"", L"Fonts", L"", L"About"};
    Text(g_tTitle.Get(), L(titlesZh[g_page], titlesEn[g_page]), cx, 0, g_layoutW - 30, 48, Col(0.11f, 0.11f, 0.12f));
}


// Formal settings only: flat colour, with the wider capsule and oval knob silhouette.
// The knob glides between the two ends; the dev settings keep their own smaller switch.
struct ToggleKnobMotion {
    int uid;
    float from;
    float pos;
    int target;
    ULONGLONG startTick;
};
static std::vector<ToggleKnobMotion> g_toggleMotions;
static constexpr UINT_PTR kToggleAnimTimer = 1342;
static constexpr float kToggleWidth = 48.f, kToggleHeight = 22.f;
// A toggle or slider is moving.  Those controls live in the right-hand page column,
// so the sidebar and the app-backdrop snapshot used by its glass do not change.
// Keep the last preview bitmap on screen during the interaction; render the new
// preview once the control settles instead of blocking every animation frame with
// a full-screen lock-screen render.
static bool ControlMotionActive() { return !g_toggleMotions.empty() || g_dragUid >= 0; }

static float ToggleKnobPosition(int uid, bool on) {
    const int target = on ? 1 : 0;
    for (const auto& m : g_toggleMotions) {
        if (m.uid == uid && m.target == target) return m.pos;
    }
    return on ? 1.f : 0.f;
}

static void StartToggleMotion(int uid, bool oldOn, bool newOn) {
    const int oldTarget = oldOn ? 1 : 0;
    float from = oldOn ? 1.f : 0.f;
    for (const auto& m : g_toggleMotions) {
        if (m.uid == uid && m.target == oldTarget) {
            from = m.pos;   // a second click catches the knob mid-flight
            break;
        }
    }
    g_toggleMotions.erase(std::remove_if(g_toggleMotions.begin(), g_toggleMotions.end(),
        [uid](const ToggleKnobMotion& m) { return m.uid == uid; }), g_toggleMotions.end());
    g_toggleMotions.push_back({uid, from, from, newOn ? 1 : 0, GetTickCount64()});
    if (g_hwnd) {
        KillTimer(g_hwnd, 1340);
        // The animated knob is the only changing part of this frame.  Reuse the
        // static sidebar/backdrop and keep the preview until the knob has landed.
        g_scrollFastPaint = true;
    }
    if (g_hwnd) SetTimer(g_hwnd, kToggleAnimTimer, 10, nullptr);
}

static bool StepToggleMotions(ULONGLONG now) {
    for (size_t i = 0; i < g_toggleMotions.size();) {
        ToggleKnobMotion& m = g_toggleMotions[i];
        float t = (float)(now - m.startTick) / 220.f;
        if (t >= 1.f) {
            m.pos = (float)m.target;
            g_toggleMotions.erase(g_toggleMotions.begin() + (ptrdiff_t)i);
            continue;
        }
        if (t < 0.f) t = 0.f;
        const float inv = 1.f - t;
        const float eased = 1.f - inv * inv * inv;   // quick response, gentle landing
        m.pos = m.from + ((float)m.target - m.from) * eased;
        ++i;
    }
    return !g_toggleMotions.empty();
}

static void DrawSettingsToggle(const D2D1_RECT_F& r, int uid, bool on) {
    const float w = r.right - r.left, h = r.bottom - r.top, rad = h * 0.5f;
    const float progress = ToggleKnobPosition(uid, on);

    // The original flat colours: a single solid track fill and a pure white knob.
    // No gradient, rim stroke, highlight or drop shadow.
    g_brush->SetColor(on ? Col(0.04f, 0.52f, 1.f) : Col(0.81f, 0.81f, 0.84f));
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), g_brush.Get());

    // Whole control scaled down slightly from 52 x 24 to 48 x 22, keeping
    // the same proportions: pure white capsule knob 28 x 18 with 2 px margins.
    // Identical endpoint insets and radii keep the travel symmetric, and ky is
    // the track midpoint at every animation frame.
    const float knobInset = 2.f;
    const float knobRx = 14.f;
    const float knobRy = 9.f;
    const float leftCentre = r.left + knobInset + knobRx;
    const float rightCentre = r.right - knobInset - knobRx;
    const float kx = leftCentre + (rightCentre - leftCentre) * progress;
    const float ky = (r.top + r.bottom) * 0.5f;
    g_brush->SetColor(Col(1.f, 1.f, 1.f));
    const D2D1_RECT_F knobRect = D2D1::RectF(kx - knobRx, ky - knobRy, kx + knobRx, ky + knobRy);
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(knobRect, knobRy, knobRy), g_brush.Get());
}

static void PaintContent() {
    const float cw = g_layoutW - kSideW - 60.f;
    float cx = kSideW + 30.f;
    const wchar_t* titlesZh[6] = {L"锁屏样式", L"锁屏壁纸", L"", L"字体", L"", L"关于"};
    const wchar_t* titlesEn[6] = {L"Lock Screen Style", L"Lock Screen Wallpaper", L"", L"Fonts", L"", L"About"};

    std::vector<Row> rows = BuildRows(g_page);
    g_langPopupRect = D2D1::RectF(0, 0, 0, 0);
    const bool stylePreviewMode = g_page == 0;
    float stylePreviewH = 0.f;
    if (stylePreviewMode) {
        RECT mon{};
        float aspect = 1080.f / 1920.f;
        if (GetPrimaryMonitorRect(&mon) && mon.right > mon.left && mon.bottom > mon.top)
            aspect = (float)(mon.bottom - mon.top) / (float)(mon.right - mon.left);
        stylePreviewH = cw * aspect;
        if (stylePreviewH > 390.f) stylePreviewH = 390.f;
    }
    float rowH = (g_page == 1) ? 44.f : 42.f;
    const float top = kTitleH + 10.f;
    // Match the floating sidebar's bottom edge when the scrolling content is clipped.
    const float contentBottom = g_layoutH - kGlassBottomGap;
    const float previewH = 150.f;
    const float cardTop = (g_page == 3) ? top + previewH + 14.f : (stylePreviewMode ? top + stylePreviewH + 12.f : top);
    float cardH = rowH * rows.size();
    if (stylePreviewMode) {
        const float totalH = stylePreviewH + 12.f + cardH;
        const float viewH = contentBottom - top;
        g_styleMaxScroll = std::max(0, (int)ceilf(totalH - viewH));
        const float maxScroll = (float)g_styleMaxScroll;
        g_styleScrollTarget = std::max(0.f, std::min(maxScroll, g_styleScrollTarget));
        g_styleScrollPos = std::max(0.f, std::min(maxScroll, g_styleScrollPos));
        if (g_styleScrollAnim && fabsf(g_styleScrollTarget - g_styleScrollPos) < 0.05f) {
            g_styleScrollPos = g_styleScrollTarget;
            g_styleScrollAnim = false;
        }
        g_styleCardRect = D2D1::RectF(cx, top, cx + cw, contentBottom);
    } else {
        g_styleScrollPos = 0.f;
        g_styleScrollTarget = 0.f;
        g_styleScrollAnim = false;
        g_styleMaxScroll = 0;
        g_styleCardRect = D2D1::RectF(0, 0, 0, 0);
    }
    const float accent[3] = {0.04f, 0.52f, 1.0f};
    const float styleScrollPx = stylePreviewMode ? g_styleScrollPos : 0.f;
    const float drawPreviewTop = top - styleScrollPx;
    const float drawCardTop = cardTop - styleScrollPx;
    // At rest the page starts below the title bar.  Pull it upward to pass under
    // the gradient header; the header veil is painted afterward, not a solid block.
    // Use a rounded viewport clip so both bottom corners of the truncated content
    // are rounded rather than flat-cut, and align its foot with the sidebar card.
    ComPtr<ID2D1Layer> contentClipLayer;
    bool contentClipIsLayer = false;
    if (stylePreviewMode) {
        contentClipIsLayer = PushRoundedClip(D2D1::RectF(cx, 0.f, cx + cw, contentBottom), 12.f, contentClipLayer);
        if (!contentClipIsLayer) g_rt->PushAxisAlignedClip(D2D1::RectF(cx, 0.f, cx + cw, contentBottom), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    }
    if (g_page == 3) PaintFontPreview(cx, cw, top, previewH);
    if (stylePreviewMode) PaintStylePreview(cx, drawPreviewTop, cw, stylePreviewH);
    if (g_page != 1) {
    FillRect(cx, drawCardTop, cx + cw, drawCardTop + cardH, Col(0.957f, 0.957f, 0.965f), 12.f);
    const size_t styleHitStart = g_hits.size();

    for (size_t i = 0; i < rows.size(); ++i) {
        const Row& row = rows[i];
        float y0 = drawCardTop + rowH * i, cy = y0 + rowH / 2.f;
        if (stylePreviewMode && (y0 + rowH <= (g_styleScrollPos > 0.01f ? 0.f : top) + 0.5f || y0 >= contentBottom - 0.5f)) continue;
        if (g_jumpUid != 0 && g_jumpUid == row.uid && row.type != 7) {
            // Brief macOS-style landing highlight: makes the exact row obvious after a search jump.
            FillMacRounded(cx + 6, y0 + 2, cx + cw - 6, y0 + rowH - 2, 8.f, Col(accent[0], accent[1], accent[2], 0.13f));
        }
        if (i > 0) FillRect(cx + 16, y0, cx + cw - 16, y0 + 1, Col(0.885f, 0.885f, 0.90f));
        Text(g_tRowLabel.Get(), row.label, cx + 18, y0, cx + cw - 300, y0 + rowH, Col(0.11f, 0.11f, 0.12f));

        if (row.type == 7) { // static info value shown on the right
            Text(g_tValue.Get(), row.hint, cx + cw - 300.f, y0, cx + cw - 18.f, y0 + rowH, Col(0.42f, 0.42f, 0.45f));
        } else if (row.type == 8) { // folder picker: same white rounded button as the other action buttons
            float w = 180.f, h = 30.f, x1 = cx + cw - 14.f, x0 = x1 - w;
            D2D1_RECT_F r = D2D1::RectF(x0, cy - h / 2, x1, cy + h / 2);
            FillRect(r.left, r.top, r.right, r.bottom, Col(1, 1, 1), 9.f);
            Text(g_tCenter.Get(), L(L"选择目录…", L"Choose folder…"), r.left, r.top, r.right, r.bottom, Col(0.11f, 0.11f, 0.12f));
            AddHit(H_FOLDERPICK, row.uid, 0, r, row.ps);
        } else if (row.type == 9) { // language dropdown (native names, all seven UI languages)
            float w = 180.f, h = 30.f, x1 = cx + cw - 14.f, x0 = x1 - w;
            D2D1_RECT_F r = D2D1::RectF(x0, cy - h / 2, x1, cy + h / 2);
            FillRect(r.left, r.top, r.right, r.bottom, Col(1, 1, 1), 9.f);
            if (g_langOpen) StrokeRect(r.left, r.top, r.right, r.bottom, Col(accent[0], accent[1], accent[2]), 9.f, 1.6f);
            int sel = (row.pi && *row.pi >= 0 && *row.pi < LANG_COUNT) ? *row.pi : 0;
            std::wstring cur = sel < (int)row.opts.size() ? row.opts[sel] : L"";
            Text(g_tLabel.Get(), cur, r.left + 12, r.top, r.right - 30, r.bottom, Col(0.11f, 0.11f, 0.12f));
            Text(g_tCenter.Get(), L"\x25BE", r.right - 28, r.top, r.right - 7, r.bottom, Col(0.42f, 0.42f, 0.45f));
            AddHit(H_DROPDOWN, row.uid, 0, r, row.pi);
            g_langPopupRect = D2D1::RectF(x0, r.bottom + 4.f, x1, r.bottom + 4.f + 8.f + 32.f * LANG_COUNT);
        } else if (row.type == 0) { // toggle
            const float w = kToggleWidth, h = kToggleHeight, x1 = cx + cw - 16.f, x0 = x1 - w;
            D2D1_RECT_F r = D2D1::RectF(x0, cy - h / 2, x1, cy + h / 2);
            bool on = row.pb && *row.pb;
            DrawSettingsToggle(r, row.uid, on);
            AddHit(H_TOGGLE, row.uid, 0, r, row.pb);
        } else if (row.type == 1) { // segmented choice
            int n = (int)row.opts.size();
            float w = (n >= 6) ? 68.f : 86.f;
            float total = w * n, x1 = cx + cw - 14.f, x0 = x1 - total;
            D2D1_RECT_F bg = D2D1::RectF(x0, cy - 15, x1, cy + 15);
            FillRect(bg.left, bg.top, bg.right, bg.bottom, Col(0.91f, 0.91f, 0.92f), 8.f);
            int sel = row.pi ? ChoiceIndex(row.uid, *row.pi) : 0;
            for (int j = 0; j < n; ++j) {
                D2D1_RECT_F sr = D2D1::RectF(x0 + w * j + 2, bg.top + 2, x0 + w * (j + 1) - 2, bg.bottom - 2);
                if (j == sel) {
                    FillRect(sr.left, sr.top, sr.right, sr.bottom, Col(1, 1, 1), 6.5f);
                    StrokeRect(sr.left, sr.top, sr.right, sr.bottom, Col(0, 0, 0, 0.08f), 6.5f, 1.f);
                }
                Text(j == sel ? g_tCenterBold.Get() : g_tCenter.Get(), row.opts[j], sr.left, sr.top, sr.right, sr.bottom, Col(0.11f, 0.11f, 0.12f));
                AddHit(H_CHOICE, row.uid, j, D2D1::RectF(x0 + w * j, bg.top, x0 + w * (j + 1), bg.bottom), row.pi);
            }
        } else if (row.type == 2) { // slider
            double* pv = SliderPtr(row);
            double v = pv ? *pv : row.mn;
            float tw = 150.f, x1 = cx + cw - 18.f, x0 = x1 - tw;
            FillRect(x0, cy - 2, x1, cy + 2, Col(0.84f, 0.84f, 0.87f), 2.f);
            double t = (v - row.mn) / (row.mx - row.mn);
            if (t < 0) t = 0;
            if (t > 1) t = 1;
            float tx = x0 + (float)t * tw;
            if (tx > x0) FillRect(x0, cy - 2, tx, cy + 2, Col(accent[0], accent[1], accent[2]), 2.f);
            // White capsule thumb (macOS-style wide slider knob).
            FillRect(tx - 14.f, cy - 8.f, tx + 14.f, cy + 8.f, Col(1, 1, 1), 8.f);
            Text(g_tValue.Get(), SliderValueText(row.uid, v), x0 - 88, y0, x0 - 20, y0 + rowH, Col(0.42f, 0.42f, 0.45f));
            AddHit(H_SLIDER, row.uid, 0, D2D1::RectF(x0 - 16, cy - 16, x1 + 16, cy + 16), pv, row.mn, row.mx);
        } else if (row.type == 3) { // text field
            float w = 280.f, h = 30.f, x1 = cx + cw - 14.f, x0 = x1 - w;
            D2D1_RECT_F r = D2D1::RectF(x0, cy - h / 2, x1, cy + h / 2);
            bool focused = g_focusId == row.uid;
            FillRect(r.left, r.top, r.right, r.bottom, Col(1, 1, 1), 10.f);
            if (focused) StrokeRect(r.left, r.top, r.right, r.bottom, Col(accent[0], accent[1], accent[2]), 10.f, 2.f);
            std::wstring txt = row.ps ? *row.ps : L"";
            g_brush->SetColor(focused ? Col(accent[0], accent[1], accent[2], 0.9f) : Col(0, 0, 0, 0.05f));
            g_rt->PushAxisAlignedClip(D2D1::RectF(x0 + 2, cy - h / 2 + 2, x1 - 2, cy + h / 2 - 2), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            if (txt.empty() && !focused) {
                Text(g_tValue.Get(), row.hint, x0 + 16, cy - h / 2, x1 - 14, cy + h / 2, Col(0.58f, 0.58f, 0.61f));
            } else {
                std::wstring shown = txt;
                if (focused) shown += L"|";
                Text(g_tValue.Get(), shown, x0 + 16, cy - h / 2, x1 - 14, cy + h / 2, Col(0.11f, 0.11f, 0.12f));
            }
            g_rt->PopAxisAlignedClip();
            AddHit(H_TEXT, row.uid, 0, r, row.ps);
        } else if (row.type == 4) { // button
            float w = 180.f, h = 30.f, x1 = cx + cw - 14.f, x0 = x1 - w;
            D2D1_RECT_F r = D2D1::RectF(x0, cy - h / 2, x1, cy + h / 2);
            FillRect(r.left, r.top, r.right, r.bottom, Col(1, 1, 1), 9.f);
            Text(g_tCenter.Get(), row.hint.empty() ? row.label : row.hint, r.left, r.top, r.right, r.bottom, Col(0.11f, 0.11f, 0.12f));
            AddHit(H_BUTTON, row.uid, row.action, r, nullptr);
        } else if (row.type == 5) { // font slot: value shown on the right, click to choose which slot the list edits
            int slot = row.uid == 51 ? 0 : 1;
            std::wstring fam = (row.ps && !row.ps->empty()) ? *row.ps : (slot == 0 ? DefaultClockFont() : DefaultTextFont());
            bool active = g_fontSlot == slot;
            float w = 280.f, h = 30.f, x1 = cx + cw - 14.f, x0 = x1 - w;
            D2D1_RECT_F r = D2D1::RectF(x0, cy - h / 2, x1, cy + h / 2);
            FillRect(r.left, r.top, r.right, r.bottom, Col(1, 1, 1), 10.f);
            if (active) StrokeRect(r.left, r.top, r.right, r.bottom, Col(accent[0], accent[1], accent[2]), 10.f, 2.f);
                Text(g_tValue.Get(), fam, x0 + 16, cy - h / 2, x1 - 16, cy + h / 2, Col(0.11f, 0.11f, 0.12f));
            AddHit(H_FONTSLOT, row.uid, slot, r);
        }
    }

    if (stylePreviewMode) {
        if (contentClipIsLayer) g_rt->PopLayer();
        else g_rt->PopAxisAlignedClip();
        for (size_t k = styleHitStart; k < g_hits.size();) {
            D2D1_RECT_F& hr = g_hits[k].r;
            hr.top = std::max(hr.top, top);
            hr.bottom = std::min(hr.bottom, contentBottom);
            if (hr.bottom - hr.top < 6.f) g_hits.erase(g_hits.begin() + (ptrdiff_t)k);
            else ++k;
        }
    }

    if (g_page == 5 && g_langOpen && g_langPopupRect.right > g_langPopupRect.left) {
        const D2D1_RECT_F pr = g_langPopupRect;
        const float popR = 22.f;
        // Same independent pg_* liquid-glass material as the wallpaper menu and the tuning page's Menu tab.
        const bool glassMenu = DrawPopupLiquidGlass(pr, popR);
        if (!glassMenu) {
            FillRect(pr.left + 1, pr.top + 3, pr.right + 1, pr.bottom + 3, Col(0, 0, 0, 0.10f), 9.f);
            FillRect(pr.left, pr.top, pr.right, pr.bottom, Col(1, 1, 1), 9.f);
            StrokeRect(pr.left, pr.top, pr.right, pr.bottom, Col(0, 0, 0, 0.14f), 9.f, 1.f);
        }
        for (int i = 0; i < LANG_COUNT; ++i) {
            D2D1_RECT_F ir = D2D1::RectF(pr.left + 9, pr.top + 4 + 32.f * i, pr.right - 9, pr.top + 4 + 32.f * (i + 1));
            bool hov = g_hover >= 0 && g_hover < (int)g_hitsPrev.size() && g_hitsPrev[g_hover].kind == H_POPUPITEM &&
                       g_hitsPrev[g_hover].uid == 20 && g_hitsPrev[g_hover].arg == i;
            if (i == g_langIdx) FillMacRounded(ir.left, ir.top + 1, ir.right, ir.bottom - 1, 14.f, Col(accent[0], accent[1], accent[2], 0.17f));
            else if (hov) FillMacRounded(ir.left, ir.top + 1, ir.right, ir.bottom - 1, 14.f, glassMenu ? Col(1, 1, 1, 0.30f) : Col(0, 0, 0, 0.06f));
            Text(g_tLabel.Get(), LanguageNativeName(i), ir.left + 10, ir.top, ir.right - 8, ir.bottom,
                 i == g_langIdx ? Col(0.02f, 0.38f, 0.95f) : Col(0.11f, 0.11f, 0.12f));
        }
        // Add the option hits last so they sit above every row painted underneath the menu.
        for (int i = 0; i < LANG_COUNT; ++i)
            AddHit(H_POPUPITEM, 20, i, D2D1::RectF(pr.left + 9, pr.top + 4 + 32.f * i, pr.right - 9, pr.top + 4 + 32.f * (i + 1)));
    }

    }  // end if (g_page != 1)

    // ---- fonts page: search box + scrollable list of installed system fonts
    if (g_page == 3) {
        LoadSystemFonts();
        float px0 = cx, px1 = cx + cw;
        float py0 = cardTop + cardH + 12.f;
        float py1 = g_layoutH - 34.f - 34.f - 6.f;
        FillRect(px0, py0, px1, py1, Col(0.957f, 0.957f, 0.965f), 12.f);

        D2D1_RECT_F sr = D2D1::RectF(px0 + 14, py0 + 10, px1 - 14, py0 + 40);
        FillRect(sr.left, sr.top, sr.right, sr.bottom, Col(1, 1, 1), 10.f);
        if (g_fontFocus) StrokeRect(sr.left, sr.top, sr.right, sr.bottom, Col(accent[0], accent[1], accent[2]), 10.f, 2.f);
        if (g_fontQuery.empty() && !g_fontFocus) {
            Text(g_tLabel.Get(), L(L"搜索已安装的字体…", L"Search installed fonts…"), sr.left + 16, sr.top, sr.right - 14, sr.bottom, Col(0.58f, 0.58f, 0.61f));
        } else {
            std::wstring shown = g_fontQuery + (g_fontFocus ? L"|" : L"");
            Text(g_tLabel.Get(), shown, sr.left + 16, sr.top, sr.right - 14, sr.bottom, Col(0.11f, 0.11f, 0.12f));
        }
        AddHit(H_FONTSEARCH, 99, 0, sr);

        g_fontListRect = D2D1::RectF(px0 + 14, py0 + 48, px1 - 26, py1 - 10);
        float listH = g_fontListRect.bottom - g_fontListRect.top;
        const float itemH = 30.f;
        int visible = (int)(listH / itemH);
        if (visible < 1) visible = 1;
        std::vector<int> view;
        view.reserve(g_fonts.size());
        for (int i = 0; i < (int)g_fonts.size(); ++i)
            if (FontNameMatches(g_fonts[i])) view.push_back(i);
        g_fontViewCount = (int)view.size();
        g_fontVisibleRows = visible;
        int maxScroll = g_fontViewCount > visible ? g_fontViewCount - visible : 0;
        ClampSmoothScroll(g_fontSmooth, (float)maxScroll * itemH);
        const float fontPos = g_fontSmooth.pos;
        const int firstFontRow = (std::min)((int)view.size(), (int)floorf(fontPos / itemH));
        const float fontFrac = fontPos - (float)firstFontRow * itemH;
        g_fontScroll = firstFontRow;
        g_fontTrackTop = g_fontTrackBottom = 0;
        const std::wstring& curFam = g_fontSlot == 0 ? g_cfg.clock_font : g_cfg.text_font;
        if (view.empty()) {
            Text(g_tLabel.Get(), L(L"没有匹配的字体", L"No matching fonts"), g_fontListRect.left + 10, g_fontListRect.top, g_fontListRect.right, g_fontListRect.top + itemH, Col(0.55f, 0.55f, 0.58f));
        }
        g_rt->PushAxisAlignedClip(g_fontListRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        for (int i = 0; i < visible + 1 && firstFontRow + i < (int)view.size(); ++i) {
            int fi = view[firstFontRow + i];
            float ry = g_fontListRect.top + itemH * (float)i - fontFrac;
            if (ry >= g_fontListRect.bottom) break;
            D2D1_RECT_F r = D2D1::RectF(g_fontListRect.left, ry, g_fontListRect.right - 8, ry + itemH);
            bool sel = !curFam.empty() && _wcsicmp(curFam.c_str(), g_fonts[fi].c_str()) == 0;
            if (sel) {
                float sw = 140.f;
                ComPtr<IDWriteTextLayout> tl;
                if (SUCCEEDED(g_dw->CreateTextLayout(g_fonts[fi].c_str(), (UINT32)g_fonts[fi].size(), g_tLabel.Get(), 10000.f, itemH, &tl)) && tl) {
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(tl->GetMetrics(&tm))) sw = tm.width + 32.f;
                }
                const float maxW = r.right - r.left;
                if (sw < 120.f) sw = 120.f;
                if (sw > maxW) sw = maxW;
                FillRect(r.left, r.top, r.left + sw, r.bottom, Col(1, 1, 1), 10.f);
                StrokeRect(r.left, r.top, r.left + sw, r.bottom, Col(accent[0], accent[1], accent[2]), 10.f, 2.f);
            }
            Text(g_tLabel.Get(), g_fonts[fi], r.left + 12, r.top, r.right - 6, r.bottom, sel ? Col(accent[0], accent[1], accent[2]) : Col(0.13f, 0.13f, 0.15f));
            const float hitT = std::max(ry, g_fontListRect.top), hitB = std::min(ry + itemH, g_fontListRect.bottom);
            if (hitB > hitT) AddHit(H_FONTITEM, 700, fi, D2D1::RectF(r.left, hitT, r.right, hitB));
        }
        g_rt->PopAxisAlignedClip();
    }

    if (g_page == 1) PaintWallpaperPage(cx, cw);

}

// ------------------------------------------------------------------ render target / paint

static void CreateFormats() {
    // Follow the "Text font" setting from config.ini (empty = default UI family).
    std::wstring fam = g_cfg.text_font.empty() ? DefaultTextFont() : g_cfg.text_font;
    if (!fam.empty()) g_fontFamily = fam;
    if (g_fontFamily.empty()) g_fontFamily = L"Segoe UI";
    auto make = [](float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align) {
        ComPtr<IDWriteTextFormat> f;
        g_dw->CreateTextFormat(g_fontFamily.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, LanguageLocale(g_langId), &f);
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        f->SetTextAlignment(align);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        return f;
    };
    g_tTitle = make(15.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_tLabel = make(13.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_tPopup = make(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
    // Setting rows use the Medium face: a touch heavier than body copy without becoming bold.
    g_tRowLabel = make(13.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_tValue = make(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
    g_tSmall = make(11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_tSide = make(13.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_tSideBold = make(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_tCenter = make(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
    g_tCenterBold = make(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    g_tSideTitle = make(16.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
}

static bool EnsureTarget() {
    if (g_rt) return true;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    UINT w = (UINT)std::max(1L, rc.right - rc.left), h = (UINT)std::max(1L, rc.bottom - rc.top);
    if (!g_wic) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic));
    if (!g_wic) return false;
    ComPtr<IWICBitmap> bmp;
    if (FAILED(g_wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(g_d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return false;
    g_frameBmp = bmp;
    g_frameW = w;
    g_frameH = h;
    g_glassBmp.Reset();
    g_rt = rt;
    g_rt->CreateSolidColorBrush(Col(0, 0, 0), &g_brush);
    return true;
}

static bool SaveWicBitmapToPng(IWICImagingFactory* fac, IWICBitmap* bmp, const std::wstring& path) {
    ComPtr<IWICStream> stream;
    if (FAILED(fac->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(enc->CreateNewFrame(&fr, nullptr))) return false;
    if (FAILED(fr->Initialize(nullptr))) return false;
    UINT w = 0, h = 0;
    bmp->GetSize(&w, &h);
    fr->SetSize(w, h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    fr->SetPixelFormat(&pf);
    if (FAILED(fr->WriteSource(bmp, nullptr))) return false;
    fr->Commit();
    enc->Commit();
    stream.Reset();
    return true;
}

static void Paint();

// Development helper: render one settings page offscreen to a PNG (no window is shown):
//   MacLockScreenSetting.exe --shot out.png [--page N]
static bool OffscreenShot(const std::wstring& shotPath) {
    ComPtr<IWICImagingFactory> wf;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wf));
    ComPtr<IWICBitmap> bmp;
    const UINT W = (UINT)kWinW, H = (UINT)kWinH;
    if (!wf || FAILED(wf->CreateBitmap(W, H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(g_d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return false;
    g_scale = 1.0f;
    g_layoutW = kWinW;
    g_layoutH = kWinH;
    g_wic = wf;
    g_frameBmp = bmp;
    g_frameW = W;
    g_frameH = H;
    g_glassBmp.Reset();
    g_rt = rt;
    g_rt->CreateSolidColorBrush(Col(0, 0, 0), &g_brush);
    g_offscreenShot = true;
    if (g_shotPopupUid != 0) g_popupUid = g_shotPopupUid;
    Paint();
    return SaveWicBitmapToPng(wf.Get(), bmp.Get(), shotPath);
}

// ------------------------------------------------------------------ own-content frosted glass
// The sidebar card must show a blurred view of what is behind it in THIS application
// (the white page / any future content under the floating card), not the desktop.
// We render the frame into a WIC bitmap, blur a cropped copy of the card footprint with
// two separable box passes (a close, cheap Gaussian approximation), then draw that
// snapshot underneath the translucent glass tint.

static void FillCallerRoundedRect(float l, float t, float r, float b, float radius, const D2D1_COLOR_F& c) {
    g_brush->SetColor(c);
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(l, t, r, b), radius, radius), g_brush.Get());
}

// Settings-only persistent CPU collaborators for the software glass renderer.
#include "glass_scheduler.inc"

static void BoxBlurH(const float* src, float* dst, int w, int h, int r) {
    const float inv = 1.0f / (float)(2 * r + 1);
    auto rows = [&](int yb, int ye) {
        for (int y = yb; y < ye; ++y) {
            const float* row = src + (size_t)y * w;
            float* out = dst + (size_t)y * w;
            float sum = 0.0f;
            for (int k = -r; k <= r; ++k) sum += row[k < 0 ? 0 : (k >= w ? w - 1 : k)];
            for (int x = 0; x < w; ++x) {
                out[x] = sum * inv;
                int add = x + r + 1; if (add >= w) add = w - 1;
                int sub = x - r;     if (sub < 0) sub = 0;
                sum += row[add] - row[sub];
            }
        }
    };
    if ((size_t)w * (size_t)h < 12288u || h < 8) rows(0, h);
    else GlassParallelItems(h, 8, rows);
}

static void BoxBlurV(const float* src, float* dst, int w, int h, int r) {
    const float inv = 1.0f / (float)(2 * r + 1);
    auto columns = [&](int xb, int xe) {
        for (int x = xb; x < xe; ++x) {
            float sum = 0.0f;
            for (int k = -r; k <= r; ++k) sum += src[(size_t)(k < 0 ? 0 : (k >= h ? h - 1 : k)) * w + x];
            for (int y = 0; y < h; ++y) {
                dst[(size_t)y * w + x] = sum * inv;
                int add = y + r + 1; if (add >= h) add = h - 1;
                int sub = y - r;     if (sub < 0) sub = 0;
                sum += src[(size_t)add * w + x] - src[(size_t)sub * w + x];
            }
        }
    };
    if ((size_t)w * (size_t)h < 12288u || w < 8) columns(0, w);
    else {
        // A vertical pass touches one float per row.  Dispatching single columns
        // made neighbouring workers write the same cache lines.  Keep each job
        // on a 16-column (one 64-byte line) band; the arithmetic in columns()
        // is untouched, including its original summation order.
        const int bandCols = 16;
        const int bands = (w + bandCols - 1) / bandCols;
        GlassParallelItems(bands, 8, [&](int bb, int be) {
            columns(bb * bandCols, (std::min)(w, be * bandCols));
        });
    }
}

static inline float GlassSrgbToLinear(float v);
static inline float GlassLinearToSrgb(float v);
static ComPtr<IWICBitmap> g_topGlassWic;
static ComPtr<ID2D1Bitmap> g_topGlassBmp;
static bool g_topGlassDirty = true;
static int g_topGlassW = 0, g_topGlassOutH = 0;
static bool g_topBlurSkipRebuild = false;
static unsigned long long g_topGlassHash = 0;
static int g_topGlassBlurK = -1, g_topGlassMaskK = -1, g_topGlassRadiusK = -1, g_topGlassHeightK = -1;
static int g_topGlassFW = 0, g_topGlassFH = 0, g_topGlassTopPx = 0;
static float g_topGlassScaleK = 0.f;

// The title row itself is reserved by layout.  For its background, repeat the first row
// of real page content upward, blur it in linear light, then fade that blurred veil back
// into the sharp content.  Thus the header is a soft colour gradient derived from the
// page, not a solid white strip or a white rectangle painted over the avoidance area.
static void DrawTopGradientBlur() {
    // Pure white gradient veil over this window's own content.  It samples nothing from
    // the desktop and applies no blur; underlying page pixels show through as alpha falls
    // smoothly to zero at the gradient radius.
    if (g_bgOnly || !g_rt || g_layoutW <= 0) return;
    const float mask = (float)(std::max)(0, (std::min)(g_pg.topWhiteMask, 100)) / 100.0f;
    const float height = (float)(std::max)(0, (std::min)(g_pg.topHeight, 400));
    const float radius = (float)(std::max)(0, (std::min)(g_pg.topRadius, 400));
    if (mask <= 0.f || radius <= 0.f) return;
    // Height is the strong upper band; radius is the soft tail below it.  Both the
    // band and tail are gradients, so there is never a flat white rectangle or hard cut.
    const float total = height + radius;
    if (total <= 0.f) return;
    const int N = 24;
    std::vector<D2D1_GRADIENT_STOP> gs((size_t)N + 1);
    for (int i = 0; i <= N; ++i) {
        const float y = total * (float)i / (float)N;
        float fade;
        if (height > 0.f && y <= height) {
            float u = y / height; u = u * u * (3.0f - 2.0f * u);
            fade = 1.0f - 0.16f * u;
        } else {
            float u = (y - height) / radius; u = u * u * (3.0f - 2.0f * u);
            const float tailTop = height > 0.f ? 0.84f : 1.0f;
            fade = tailTop * (1.0f - u);
        }
        gs[(size_t)i].position = y / total;
        gs[(size_t)i].color = Col(1.0f, 1.0f, 1.0f, mask * fade);
    }
    ComPtr<ID2D1GradientStopCollection> stops;
    if (FAILED(g_rt->CreateGradientStopCollection(gs.data(), N + 1, D2D1_GAMMA_1_0, D2D1_EXTEND_MODE_CLAMP, &stops))) return;
    ComPtr<ID2D1LinearGradientBrush> veil;
    const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES props = D2D1::LinearGradientBrushProperties(
        D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, total));
    if (FAILED(g_rt->CreateLinearGradientBrush(props, stops.Get(), &veil))) return;
    ComPtr<ID2D1Layer> clip;
    if (PushRoundedClip(D2D1::RectF(0.f, 0.f, g_layoutW, g_layoutH), kWinRadius, clip)) {
        g_rt->FillRectangle(D2D1::RectF(0.f, 0.f, g_layoutW, total), veil.Get());
        g_rt->PopLayer();
    }
}

// The settings window's search capsule uses the same liquid-glass material as the lock-screen
// password field: the light-mode [fg_*] optics from LiquidGlass.ini.  A clean, high-key backdrop
// (cool-white light from above, softly shaded toward the bottom) is lensed through the pill's
// rounded SDF, so the edge ring bends the gradient while the middle stays softly frosted.
// Rendered into a small ARGB surface and cached by geometry + material values.
// Mix blurred light in linear space, then encode back to sRGB for display.
static inline float GlassSrgbToLinear(float v) {
    v = (std::max)(0.0f, (std::min)(v, 1.0f));
    return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}
static inline float GlassLinearToSrgb(float v) {
    v = (std::max)(0.0f, (std::min)(v, 1.0f));
    return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}
static ComPtr<IWICBitmap> g_searchGlassBmp[4];
static std::wstring g_searchGlassKey[4];

// TEMP debug picture on the floating sidebar card (temporary tuning only).  One generator
// feeds both the bitmap drawn on the card and the capsule's lens input, so the glass bends
// the exact colours that are visible around it.  Coordinates are physical window pixels.
static void DebugGeoPixel(int px, int py, float& r, float& g, float& b) {
    const float cell = 14.0f * g_scale;
    const float gx = (float)px / cell, gy = (float)py / cell;
    const int ix = (int)floorf(gx), iy = (int)floorf(gy);
    const float fx = gx - (float)ix - 0.5f, fy = gy - (float)iy - 0.5f;
    const float diamond = fabsf(fx) + fabsf(fy);
    const float aa = 0.9f / cell;
    static const float pal[4][3] = {
        {0.10f, 0.24f, 0.62f},   // cobalt
        {0.83f, 0.18f, 0.18f},   // vermilion
        {0.02f, 0.52f, 0.50f},   // teal
        {0.93f, 0.58f, 0.06f},   // amber
    };
    const int ci = ((ix + iy * 3) % 4 + 4) % 4;
    if (diamond < 0.47f - aa) {
        r = pal[ci][0]; g = pal[ci][1]; b = pal[ci][2];
    } else if (diamond < 0.47f + aa) {
        const float t = (diamond - (0.47f - aa)) / (2.0f * aa);
        r = pal[ci][0] * (1.0f - t) + 0.90f * t;
        g = pal[ci][1] * (1.0f - t) + 0.93f * t;
        b = pal[ci][2] * (1.0f - t) + 0.97f * t;
    } else {
        const float shade = 0.018f * fy;
        r = 0.90f - shade; g = 0.93f - shade; b = 0.97f - shade * 0.8f;
    }
}

static std::vector<BYTE> g_bgPixels;

// Sampling radius actually reachable by the search lens for the current material.
// The old estimate reserved the maximum bend limit, although the optical profile only
// reaches a much smaller deflection; the unused pixels never influenced the output.
static int SearchGlassMarginPx(int pw, int ph, float S) {
    const float sigma = (std::max)(0.0f, (float)g_cfg.sg_blur * S);
    int rr[3] = {0, 0, 0};
    if (sigma > 0.2f) {
        const int base = (std::max)(0, (int)floorf(sqrtf(sigma * sigma + 0.25f) - 0.5f));
        double bestErr = 1e30;
        for (int mask = 0; mask < 8; ++mask) {
            int cand[3]; double variance = 0.0;
            for (int k = 0; k < 3; ++k) {
                cand[k] = base + ((mask >> k) & 1);
                variance += (double)cand[k] * (double)(cand[k] + 1) / 3.0;
            }
            const double err = fabs(variance - (double)sigma * (double)sigma);
            if (err < bestErr) {
                bestErr = err;
                for (int k = 0; k < 3; ++k) rr[k] = cand[k];
            }
        }
    }
    const int blurSupport = rr[0] + rr[1] + rr[2];
    const float minDim = (std::min)((float)pw, (float)ph);
    const float bevel = g_cfg.sg_edge > 0 ? (float)g_cfg.sg_edge * S : (float)g_cfg.sg_height * S * 2.5f;
    const float bevelField = (std::max)(2.0f, (std::min)(bevel, minDim * 0.45f));
    const float ringField = (std::max)(2.0f, (std::min)(bevelField * 0.6f, minDim * 0.24f));
    const float refractK = (std::max)(0.1f, (std::min)((float)g_cfg.sg_refract / 32.0f, 3.5f));
    float amp = ringField * 0.45f * refractK;
    const float maxOff = (float)g_cfg.sg_bend * 3.0f * S;
    if (amp > maxOff) amp = maxOff;
    const float disp = (float)g_cfg.sg_dispersion / 100.0f;
    return (int)ceilf(amp * (1.0f + disp)) + blurSupport + 4;
}

// Pixels for the search capsule are captured AFTER the moving navigation rows have been
// painted and BEFORE the capsule itself. The capsule is therefore a true front layer over
// the rows rather than a fixed white panel masking them at the top of the list.
static std::vector<BYTE> g_searchBgPixels;
static UINT g_searchBgStride = 0;
static int g_searchBgW = 0, g_searchBgH = 0;
static bool g_searchBgValid = false;

static bool CaptureSearchBackdrop(const D2D1_RECT_F& sr) {
    g_searchBgValid = false;
    if (!g_frameBmp || !g_rt || g_frameW <= 0 || g_frameH <= 0) return false;
    const float sc = g_scale;
    const int pw = (std::max)(8, (int)lroundf((sr.right - sr.left) * sc));
    const int ph = (std::max)(8, (int)lroundf((sr.bottom - sr.top) * sc));
    if (pw > 1600 || ph > 256) return false;
    const int margin = SearchGlassMarginPx(pw, ph, sc);
    const int x0 = (int)floorf(sr.left * sc) - margin;
    const int y0 = (int)floorf(sr.top * sc) - margin;
    const int rw = pw + margin * 2, rh = ph + margin * 2;
    // Commit the rows already drawn into this frame's WIC surface, read the real colours,
    // then reopen the same target for the search glass and the popup above it.
    HRESULT hf = g_rt->EndDraw();
    if (FAILED(hf)) {
        g_rt->BeginDraw();
        g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_scale, g_scale));
        return false;
    }
    bool ok = false;
    WICRect full = {0, 0, (INT)g_frameW, (INT)g_frameH};
    ComPtr<IWICBitmapLock> lock;
    if (SUCCEEDED(g_frameBmp->Lock(&full, WICBitmapLockRead, &lock))) {
        UINT stride = 0, size = 0; BYTE* src = nullptr;
        if (SUCCEEDED(lock->GetStride(&stride)) && SUCCEEDED(lock->GetDataPointer(&size, &src)) && src && size >= (size_t)stride * (size_t)g_frameH) {
            g_searchBgPixels.resize((size_t)rw * (size_t)rh * 4);
            for (int y = 0; y < rh; ++y) {
                const int gy = std::max(0, std::min((int)g_frameH - 1, y0 + y));
                const BYTE* srrow = src + (size_t)gy * stride;
                BYTE* drrow = &g_searchBgPixels[(size_t)y * (size_t)rw * 4];
                for (int x = 0; x < rw; ++x) {
                    const int gx = std::max(0, std::min((int)g_frameW - 1, x0 + x));
                    memcpy(drrow + (size_t)x * 4, srrow + (size_t)gx * 4, 4);
                }
            }
            g_searchBgStride = (UINT)((size_t)rw * 4);
            g_searchBgW = rw; g_searchBgH = rh;
            ok = true;
        }
    }
    // WIC forbids D2D from committing while our read lock is alive.
    lock.Reset();
    // WIC forbids D2D from committing while our read lock is alive.
    lock.Reset();
    g_rt->BeginDraw();
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_scale, g_scale));
    g_searchBgValid = ok;
    return ok;
}

static std::vector<BYTE> g_sidebarBgPixels;
static UINT g_sidebarBgStride = 0;
static int g_sidebarBgW = 0, g_sidebarBgH = 0;
static UINT g_bgStride = 0;
static int g_bgW = 0, g_bgH = 0;

static bool DrawSearchLiquidGlass(const D2D1_RECT_F& sr, int previewBg) {
    const float lw = sr.right - sr.left, lh = sr.bottom - sr.top;
    if (lw < 8.0f || lh < 8.0f || !g_wic || !g_rt) return false;
    if (previewBg < -1 || previewBg > 2) return false;
    const int slot = previewBg + 1;
    const float sc = g_scale;
    const int pw = (std::max)(8, (int)lroundf(lw * sc));
    const int ph = (std::max)(8, (int)lroundf(lh * sc));
    if (pw > 1600 || ph > 256) return false;

    // Developer tuning for the search capsule.  The outer ring uses the SAME water-drop
    // optics as the popup menu: a compact, strong bend around the perimeter and a flat,
    // colourless Gaussian-blurred interior.  The only interior fill is the pure white veil.
    const int fBlur = g_cfg.sg_blur, fRefract = g_cfg.sg_refract, fBend = g_cfg.sg_bend;
    const int fDisp = g_cfg.sg_dispersion, fEdge = g_cfg.sg_edge, fHeight = g_cfg.sg_height;
    const int fRimLight = g_cfg.sg_rim_light;
    const bool geoBackdrop = previewBg == 2;
    const int srPx0 = (int)floorf(sr.left * sc), srPy0 = (int)floorf(sr.top * sc);
    wchar_t kb[512];
    int kn = swprintf_s(kb, L"search-drop3-realbackdrop|%d|%d|%.3f", pw, ph, sc);
    auto keyPart = [&](int v) {
        if (kn > 0 && kn < 500) kn += swprintf_s(kb + kn, (size_t)(512 - kn), L"|%d", v);
    };
    keyPart(fBlur); keyPart(fRefract); keyPart(fBend); keyPart(fDisp); keyPart(fEdge); keyPart(fHeight);
    keyPart(fRimLight); keyPart(g_searchWhiteMask); keyPart((int)geoBackdrop); keyPart(previewBg);
    keyPart(srPx0); keyPart(srPy0);
    const bool realBackdrop = previewBg == -1 && !geoBackdrop;
    const bool liveBackdrop = realBackdrop && g_searchBgValid && !g_searchBgPixels.empty() && g_searchBgW > 0 && g_searchBgH > 0;
    keyPart(realBackdrop ? 1 : 0);
    keyPart(liveBackdrop ? 3 : 0);
    unsigned int backdropHash = 2166136261u;
    if (liveBackdrop) {
        // Fingerprint every pixel of the small live ROI. Any movement of a row, icon,
        // selection colour or the glass behind the capsule invalidates the lens at once.
        for (int by = 0; by < g_searchBgH; ++by) {
            const BYTE* row = &g_searchBgPixels[(size_t)by * g_searchBgStride];
            for (int bx = 0; bx < g_searchBgW; ++bx) {
                const BYTE* q = row + (size_t)bx * 4;
                backdropHash = (backdropHash ^ q[0]) * 16777619u;
                backdropHash = (backdropHash ^ q[1]) * 16777619u;
                backdropHash = (backdropHash ^ q[2]) * 16777619u;
            }
        }
    } else if (realBackdrop && !g_bgPixels.empty() && g_bgW > 0 && g_bgH > 0) {
        for (int by = 0; by < g_bgH; by += 3) {
            const BYTE* row = &g_bgPixels[(size_t)by * g_bgStride];
            for (int bx = 0; bx < g_bgW; bx += 4) {
                const BYTE* q = row + (size_t)bx * 4;
                backdropHash = (backdropHash ^ q[0]) * 16777619u;
                backdropHash = (backdropHash ^ q[1]) * 16777619u;
                backdropHash = (backdropHash ^ q[2]) * 16777619u;
            }
        }
    }
    keyPart((int)backdropHash);

    if (g_searchGlassKey[slot] != kb || !g_searchGlassBmp[slot]) {
        const float S = sc;
        const float blurSigma = (std::max)(0.0f, (float)fBlur * S);
        // Three separable box passes approximate a true Gaussian; pick the integer radii
        // whose summed variance is closest to sigma squared.
        int blurR[3] = {0, 0, 0};
        if (blurSigma > 0.2f) {
            const int base = (std::max)(0, (int)floorf(sqrtf(blurSigma * blurSigma + 0.25f) - 0.5f));
            double bestErr = 1e30;
            for (int mask = 0; mask < 8; ++mask) {
                int rr[3]; double variance = 0.0;
                for (int k = 0; k < 3; ++k) {
                    rr[k] = base + ((mask >> k) & 1);
                    variance += (double)rr[k] * (double)(rr[k] + 1) / 3.0;
                }
                const double err = fabs(variance - (double)blurSigma * (double)blurSigma);
                if (err < bestErr) {
                    bestErr = err;
                    for (int k = 0; k < 3; ++k) blurR[k] = rr[k];
                }
            }
        }
        const int blurSupport = blurR[0] + blurR[1] + blurR[2];
        const float dropBendK = 3.0f;
        const int maxBendPx = (int)ceilf((float)fBend * dropBendK * S);
        const int margin = SearchGlassMarginPx(pw, ph, S);
        const int rw = pw + margin * 2, rh = ph + margin * 2;
        const int ax0 = srPx0 - margin, ay0 = srPy0 - margin;
        const size_t rn = (size_t)rw * (size_t)rh;
        std::vector<float> er(rn), eg(rn), eb(rn), tmp(rn);
        auto loadAndDecode = [&](int yb, int ye) {
        for (int y = yb; y < ye; ++y) {
            const int sy = ay0 + y;
            for (int x = 0; x < rw; ++x) {
                const int sx = ax0 + x;
                const size_t k = (size_t)y * rw + x;
                if (previewBg == 1) {
                    er[k] = 1.0f; eg[k] = 1.0f; eb[k] = 1.0f;
                } else if (geoBackdrop) {
                    DebugGeoPixel(sx, sy, er[k], eg[k], eb[k]);
                } else if (liveBackdrop) {
                    // This frame's real pixels: liquid-glass sidebar + moving icons/labels.
                    // x,y are local ROI coordinates; sx,sy are full-window coordinates.
                    const int bx = x < 0 ? 0 : (x >= g_searchBgW ? g_searchBgW - 1 : x);
                    const int by = y < 0 ? 0 : (y >= g_searchBgH ? g_searchBgH - 1 : y);
                    const BYTE* q = &g_searchBgPixels[(size_t)by * g_searchBgStride + (size_t)bx * 4];
                    const float a = (float)q[3] * (1.0f / 255.0f);
                    const float inv = a > 0.001f ? 1.0f / (a * 255.0f) : 0.0f;
                    er[k] = (float)q[2] * inv; eg[k] = (float)q[1] * inv; eb[k] = (float)q[0] * inv;
                } else if (!g_bgPixels.empty() && g_bgW > 0 && g_bgH > 0) {
                    // Offscreen previews / first frames before the live ROI is available.
                    const int bx = sx < 0 ? 0 : (sx >= g_bgW ? g_bgW - 1 : sx);
                    const int by = sy < 0 ? 0 : (sy >= g_bgH ? g_bgH - 1 : sy);
                    const BYTE* q = &g_bgPixels[(size_t)by * g_bgStride + (size_t)bx * 4];
                    const float a = (float)q[3] * (1.0f / 255.0f);
                    const float inv = a > 0.001f ? 1.0f / (a * 255.0f) : 0.0f;
                    er[k] = (float)q[2] * inv; eg[k] = (float)q[1] * inv; eb[k] = (float)q[0] * inv;
                } else {
                    // No snapshot yet (first paint): the sidebar base is white, not grey.
                    er[k] = 1.0f; eg[k] = 1.0f; eb[k] = 1.0f;
                }
            }
        // A Gaussian is a mix of light, not a mix of gamma-encoded numbers.  Decode before
        // blurring so a large sigma keeps the brightness of the backdrop instead of sinking
        // toward a dark grey; encode each sampled channel again before applying the white veil.
            for (size_t i = (size_t)y * rw; i < (size_t)(y + 1) * rw; ++i) {
                er[i] = GlassSrgbToLinear(er[i]);
                eg[i] = GlassSrgbToLinear(eg[i]);
                eb[i] = GlassSrgbToLinear(eb[i]);
            }
        }
        };
        GlassParallelItems(rh, 8, loadAndDecode);
        if (blurSupport > 0) {
            std::vector<float>* chans[3] = { &er, &eg, &eb };
            for (auto* ch : chans) {
                for (int pass = 0; pass < 3; ++pass) {
                    const int r = blurR[pass];
                    if (r <= 0) continue;
                    BoxBlurH(ch->data(), tmp.data(), rw, rh, r);
                    BoxBlurV(tmp.data(), ch->data(), rw, rh, r);
                }
            }
        }
        auto sampleAt = [&](float fx, float fy, float& rr, float& gg, float& bb) {
            float gx = fx - 0.5f, gy = fy - 0.5f;
            gx = (std::max)(0.0f, (std::min)(gx, (float)rw - 1.001f));
            gy = (std::max)(0.0f, (std::min)(gy, (float)rh - 1.001f));
            const int x0 = (int)gx, y0 = (int)gy;
            const int x1 = (std::min)(x0 + 1, rw - 1), y1 = (std::min)(y0 + 1, rh - 1);
            const float tx = gx - x0, ty = gy - y0;
            const size_t i00 = (size_t)y0 * rw + x0, i10 = (size_t)y0 * rw + x1;
            const size_t i01 = (size_t)y1 * rw + x0, i11 = (size_t)y1 * rw + x1;
            auto bil = [&](const std::vector<float>& a) {
                const float a0 = a[i00] + (a[i10] - a[i00]) * tx;
                const float a1 = a[i01] + (a[i11] - a[i01]) * tx;
                return a0 + (a1 - a0) * ty;
            };
            rr = bil(er); gg = bil(eg); bb = bil(eb);
        };

        // The signed distance is evaluated in capsule-local pixels (0..pw, 0..ph).
        // The ROI margin belongs only to the sampling arrays, never to this SDF.
        const float cx = pw * 0.5f, cy = ph * 0.5f, rad = ph * 0.5f;
        auto sdPill = [&](float sx, float sy) -> float {
            const float qx = fabsf(sx - cx) - (cx - rad);
            const float qy = fabsf(sy - cy) - (cy - rad);
            const float ax = qx > 0.0f ? qx : 0.0f, ay = qy > 0.0f ? qy : 0.0f;
            const float outside = sqrtf(ax * ax + ay * ay);
            float ins = qx > qy ? qx : qy;
            if (ins > 0.0f) ins = 0.0f;
            return -(outside + ins - rad);
        };
        const float minDim = (std::min)((float)pw, (float)ph);
        const float bevel = fEdge > 0 ? (float)fEdge * S : (float)fHeight * S * 2.5f;
        const float bevelField = (std::max)(2.0f, (std::min)(bevel, minDim * 0.45f));
        const float ringField = (std::max)(2.0f, (std::min)(bevelField * 0.6f, minDim * 0.24f));
        const float refractK = (std::max)(0.1f, (std::min)((float)fRefract / 32.0f, 3.5f));
        float amp = ringField * 0.45f * refractK;
        const float maxOff = (float)fBend * dropBendK * S;
        if (amp > maxOff) amp = maxOff;
        const float disp = (float)fDisp / 100.0f;
        const float rimK = (float)fRimLight / 100.0f;
        const float whiteMask = (std::max)(0.0f, (std::min)((float)g_searchWhiteMask / 100.0f, 1.0f));

        const size_t n = (size_t)pw * (size_t)ph;
        std::vector<BYTE> out(n * 4, 0);
        auto shadeRows = [&](int yb, int ye) {
        for (int y = yb; y < ye; ++y) {
            const float fy = y + 0.5f;
            for (int x = 0; x < pw; ++x) {
                const size_t i = (size_t)y * pw + x;
                const float fx = x + 0.5f;
                const float d0 = sdPill(fx, fy);
                float m = d0 + 0.5f; m = m < 0.0f ? 0.0f : (m > 1.0f ? 1.0f : m);
                if (m <= 0.001f) continue;
                float ddx = sdPill(fx + 1.0f, fy) - sdPill(fx - 1.0f, fy);
                float ddy = sdPill(fx, fy + 1.0f) - sdPill(fx, fy - 1.0f);
                const float dl = sqrtf(ddx * ddx + ddy * ddy);
                if (dl > 1e-6f) { ddx /= dl; ddy /= dl; }
                float tt = 1.0f - d0 / ringField;
                tt = tt < 0.0f ? 0.0f : (tt > 1.0f ? 1.0f : tt);
                // Water-drop rim: bend sharply along the outline normal, exactly zero inside.
                // There is no whole-surface inward pull and no lens magnification at the centre.
                const float prof = tt > 0.0f ? powf(tt, 2.2f) : 0.0f;
                const float ox = ddx * prof * amp;
                const float oy = ddy * prof * amp;
                float cr = 0.9f, cg = 0.92f, cb = 0.95f, j1, j2;
                const float sx = margin + fx + ox, sy = margin + fy + oy;
                sampleAt(sx + ox * disp, sy + oy * disp, cr, j1, j2);
                sampleAt(sx, sy, j1, cg, j2);
                sampleAt(sx - ox * disp, sy - oy * disp, j1, j2, cb);
                cr = GlassLinearToSrgb(cr);
                cg = GlassLinearToSrgb(cg);
                cb = GlassLinearToSrgb(cb);
                // Interior: colourless Gaussian blur + pure white veil.  No brightness lift,
                // lift bias, coloured tint, shoulder, glare or top sheen are applied.
                float r = cr + (1.0f - cr) * whiteMask;
                float g = cg + (1.0f - cg) * whiteMask;
                float b = cb + (1.0f - cb) * whiteMask;
                const float facing = ddx * 0.6f + ddy * 0.8f;
                const float lit = facing > 0.0f ? facing : 0.0f;
                const float dpx = d0 > 0.0f ? d0 : 0.0f;
                // Same thin specular rim as the popup menu (fixed 3-unit rim width).
                const float rimWidthPx = 0.3f;
                const float edgeWell = expf(-dpx / (rimWidthPx * 2.18f * S));
                r *= 1.0f - 0.130f * edgeWell;
                g *= 1.0f - 0.112f * edgeWell;
                b *= 1.0f - 0.082f * edgeWell;
                const float band = expf(-dpx / (rimWidthPx * S));
                float wt = 1.0f - dpx / (0.9f * bevelField);
                const float wide = wt > 0.0f ? wt * wt * wt : 0.0f;
                const float hi = band * rimK * 0.9f * 1.7f * (0.88f + 0.12f * lit * lit) + wide * rimK * 0.14f;
                r += (1.0f - r) * hi; g += (1.0f - g) * hi; b += (1.0f - b) * hi;
                r = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
                g = g < 0.0f ? 0.0f : (g > 1.0f ? 1.0f : g);
                b = b < 0.0f ? 0.0f : (b > 1.0f ? 1.0f : b);
                float n0 = 0.06711056f * (float)x + 0.00583715f * (float)y;
                n0 -= floorf(n0);
                float n1 = 52.9829189f * n0;
                n1 -= floorf(n1);
                const float dn = n1 - 0.5f;
                BYTE* q = &out[i * 4];
                auto toByte = [&](float v) { return (BYTE)(std::max)(0.0f, (std::min)(v * m * 255.0f + 0.5f + dn, 255.0f)); };
                q[0] = toByte(b); q[1] = toByte(g); q[2] = toByte(r);
                q[3] = (BYTE)(std::max)(0.0f, (std::min)(m * 255.0f + 0.5f, 255.0f));
            }
        }
        };
        GlassParallelItems(ph, 8, shadeRows);
        ComPtr<IWICBitmap> bmp;
        HRESULT hsm = g_wic->CreateBitmapFromMemory(pw, ph, GUID_WICPixelFormat32bppPBGRA, (UINT)(pw * 4), (UINT)out.size(), out.data(), &bmp);
        if (FAILED(hsm)) return false;
        g_searchGlassBmp[slot] = bmp;
        g_searchGlassKey[slot] = kb;
    }
    ComPtr<ID2D1Bitmap> d2b;
    HRESULT hsd = g_rt->CreateBitmapFromWicBitmap(g_searchGlassBmp[slot].Get(), nullptr, &d2b);
    if (FAILED(hsd)) return false;
    g_rt->DrawBitmap(d2b.Get(), sr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    return true;
}

// ---- Liquid glass for settings controls ------------------------------------------------
// TRUE backdrop glass: the lens reads the application's own rendered pixels behind the
// control.  The clean snapshot is painted WITHOUT controls, so each lens sees only the
// real page background (card colour, text, wallpaper preview, anything underneath).

#include "popup_glass.inc"

static void BuildControlBackdrop() {
    if (!g_wic || !g_d2d || !g_rt || g_frameW <= 0 || g_frameH <= 0) return;
    ComPtr<IWICBitmap> bmp;
    if (FAILED(g_wic->CreateBitmap((UINT)g_frameW, (UINT)g_frameH, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    ComPtr<ID2D1RenderTarget> brt;
    if (FAILED(g_d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &brt))) return;
    ComPtr<ID2D1RenderTarget> mainRt = g_rt;
    ComPtr<ID2D1SolidColorBrush> mainBrush = g_brush;
    g_rt = brt;
    g_rt->CreateSolidColorBrush(Col(0, 0, 0), &g_brush);
    g_bgOnly = true;
    g_rt->BeginDraw();
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_scale, g_scale));
    if (g_offscreenShot) g_rt->Clear(Col(0.80f, 0.85f, 0.91f, 1.0f));
    else g_rt->Clear(Col(0, 0, 0, 0));
    FillCallerRoundedRect(0, 0, g_layoutW, g_layoutH, kWinRadius, Col(1.f, 1.f, 1.f, 1.f));
    PaintContent();
    HRESULT hr = g_rt->EndDraw();
    // A page-only snapshot is the sidebar lens' backdrop.  Keep the older snapshot with
    // the sidebar foreground for menus floating over it.
    if (SUCCEEDED(hr)) {
        bool captured = false;
        {
            WICRect lr = {0, 0, (INT)g_frameW, (INT)g_frameH};
            ComPtr<IWICBitmapLock> lock;
            if (SUCCEEDED(bmp->Lock(&lr, WICBitmapLockRead, &lock))) {
                UINT stride = 0, cb = 0, cw = 0, ch = 0; BYTE* px = nullptr;
                if (SUCCEEDED(lock->GetStride(&stride)) && SUCCEEDED(lock->GetSize(&cw, &ch)) && SUCCEEDED(lock->GetDataPointer(&cb, &px))) {
                    g_sidebarBgStride = stride;
                    g_sidebarBgW = g_frameW; g_sidebarBgH = g_frameH;
                    g_sidebarBgPixels.assign(px, px + (size_t)stride * (size_t)g_frameH);
                    captured = true;
                }
            }
        }
        if (!captured) hr = E_FAIL;
    }
    if (SUCCEEDED(hr)) {
        g_rt->BeginDraw();
        {
            g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_scale, g_scale));
            if (g_bgOnly) PaintTrafficAndSidebar();
            hr = g_rt->EndDraw();
        }
    }
    g_bgOnly = false;
    g_rt = mainRt;
    g_brush = mainBrush;
    if (FAILED(hr)) return;
    WICRect lr = {0, 0, (INT)g_frameW, (INT)g_frameH};
    ComPtr<IWICBitmapLock> lock;
    if (FAILED(bmp->Lock(&lr, WICBitmapLockRead, &lock))) return;
    UINT stride = 0, cb = 0, cw = 0, ch = 0; BYTE* px = nullptr;
    if (FAILED(lock->GetStride(&stride)) || FAILED(lock->GetSize(&cw, &ch)) || FAILED(lock->GetDataPointer(&cb, &px))) return;
    g_bgStride = stride;
    g_bgW = g_frameW; g_bgH = g_frameH;
    g_bgPixels.assign(px, px + (size_t)stride * (size_t)g_frameH);
}


enum { LQ_FROST = 0, LQ_CLEAR = 1, LQ_ACCENT = 2, LQ_RAIL = 3 };
struct LiquidCtlCacheEntry { std::wstring key; ComPtr<IWICBitmap> bmp; };
static std::vector<LiquidCtlCacheEntry> g_liqCtlCache;

// Native software port of the backdrop optics of rdev/liquid-glass-react (MIT, 7028 stars):
// Gaussian backdrop blur + SVG-style edge displacement + RGB channel aberration + the two
// thin 135-degree specular border layers.  The colour comes 100% from the sampled app
// backdrop; the only deliberate colour is the existing azure ON-state of a switch/progress.
static bool DrawLiquidControl(const D2D1_RECT_F& rc, int kind, bool hot, bool pressed) {
    // Rolled back at the user's request: every settings control uses its ordinary native fallback.
    (void)rc; (void)kind; (void)hot; (void)pressed;
    return false;
    if (g_bgOnly) return true;   // clean backdrop pass: reserve space, draw no control/label
    const float lw = rc.right - rc.left, lh = rc.bottom - rc.top;
    if (lw < 2.f || lh < 2.f || !g_wic || !g_rt || g_bgPixels.empty()) return false;
    const float S = g_scale;
    const int pw = (std::max)(2, (int)lroundf(lw * S));
    const int ph = (std::max)(2, (int)lroundf(lh * S));
    if (pw > 1600 || ph > 512) return false;

    // The cache is keyed by the real backdrop bytes under/around this lens.  Change the page
    // behind it and the key changes; never reuse a previous page's colour.
    unsigned int bh = 2166136261u;
    const int pad = (int)ceilf(72.f * S);
    const int hx0 = (std::max)(0, (int)floorf(rc.left * S) - pad), hx1 = (std::min)(g_bgW, (int)ceilf(rc.right * S) + pad);
    const int hy0 = (std::max)(0, (int)floorf(rc.top * S) - pad), hy1 = (std::min)(g_bgH, (int)ceilf(rc.bottom * S) + pad);
    for (int y = hy0; y < hy1; y += 2)
        for (int x = hx0; x < hx1; x += 2) {
            const BYTE* q = &g_bgPixels[(size_t)y * g_bgStride + (size_t)x * 4];
            bh = (bh ^ q[0]) * 16777619u; bh = (bh ^ q[1]) * 16777619u; bh = (bh ^ q[2]) * 16777619u;
        }
    wchar_t kb[128];
    swprintf_s(kb, L"real2|%d|%d|%.3f|%d|%d|%d|%08X", pw, ph, S, kind, (int)hot, (int)pressed, bh);

    ComPtr<IWICBitmap> cached;
    for (const auto& e : g_liqCtlCache)
        if (e.key == kb && e.bmp) { cached = e.bmp; break; }
    if (!cached) {
        if (g_liqCtlCache.size() > 96) g_liqCtlCache.clear();
        const float cx = pw * 0.5f, cy = ph * 0.5f;
        const float rad = (std::min)(ph * 0.5f, pw * 0.5f);
        auto sd = [&](float sx, float sy) -> float {
            const float qx = fabsf(sx - cx) - (pw * 0.5f - rad);
            const float qy = fabsf(sy - cy) - (ph * 0.5f - rad);
            const float ax = qx > 0.f ? qx : 0.f, ay = qy > 0.f ? qy : 0.f;
            float ins = qx > qy ? qx : qy;
            if (ins > 0.f) ins = 0.f;
            return -(sqrtf(ax * ax + ay * ay) + ins - rad);
        };
        auto clamp01 = [](float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); };
        auto mix = [](float a, float b, float t) { return a + (b - a) * t; };
        auto sm = [](float e0, float e1, float x) { float t = (x - e0) / (e1 - e0); t = t < 0.f ? 0.f : (t > 1.f ? 1.f : t); return t * t * (3.f - 2.f * t); };

        const bool blue = kind == LQ_ACCENT;
        const bool rail = blue || kind == LQ_RAIL;
        const bool clear = kind == LQ_CLEAR;
        const float ox0 = rc.left * S, oy0 = rc.top * S;
        // Bilinear read of the actual application framebuffer captured without controls.
        auto sampleRaw = [&](float gx, float gy, float& r, float& g, float& b) {
            gx -= 0.5f; gy -= 0.5f;
            gx = (std::max)(0.f, (std::min)(gx, (float)g_bgW - 1.001f));
            gy = (std::max)(0.f, (std::min)(gy, (float)g_bgH - 1.001f));
            const int x0 = (int)gx, y0 = (int)gy;
            const int x1 = (std::min)(x0 + 1, g_bgW - 1), y1 = (std::min)(y0 + 1, g_bgH - 1);
            const float tx = gx - x0, ty = gy - y0;
            auto chan = [&](int ch) {
                const BYTE* p00 = &g_bgPixels[(size_t)y0 * g_bgStride + (size_t)x0 * 4];
                const BYTE* p10 = &g_bgPixels[(size_t)y0 * g_bgStride + (size_t)x1 * 4];
                const BYTE* p01 = &g_bgPixels[(size_t)y1 * g_bgStride + (size_t)x0 * 4];
                const BYTE* p11 = &g_bgPixels[(size_t)y1 * g_bgStride + (size_t)x1 * 4];
                const float a0 = p00[ch] + (p10[ch] - p00[ch]) * tx;
                const float a1 = p01[ch] + (p11[ch] - p01[ch]) * tx;
                return (a0 + (a1 - a0) * ty) * (1.f / 255.f);
            };
            r = chan(2); g = chan(1); b = chan(0);
        };
        // CSS backdrop blur (default rdev: 4 + blurAmount*32 = 7.2px): 3x3 Gaussian footprint.
        auto blurred = [&](float gx, float gy, float& r, float& g, float& b) {
            const float br = (rail ? 0.62f : 1.0f) * 7.2f * S;
            r = g = b = 0.f; float wsum = 0.f;
            for (int j = -1; j <= 1; ++j)
                for (int i = -1; i <= 1; ++i) {
                    const float w = expf(-(float)(i * i + j * j) * 0.58f);
                    float rr, gg, bb;
                    sampleRaw(gx + i * br, gy + j * br, rr, gg, bb);
                    r += rr * w; g += gg * w; b += bb * w; wsum += w;
                }
            r /= wsum; g /= wsum; b /= wsum;
        };

        const size_t n = (size_t)pw * ph;
        std::vector<BYTE> out(n * 4, 0);
        // rdev defaults: displacementScale 70 (64 in its button demo), aberration 2, sat140.
        const float aberration = 2.0f;
        const float shorter = (float)(std::min)(pw, ph);
        const float bezel = (std::max)(2.f, (std::min)(ph * 0.48f, (rail ? 5.2f : 16.f) * S));
        const float amp = 64.f * S * (shorter / (69.f * S)) * (rail ? 0.55f : 0.92f) * (clear ? 1.10f : 1.0f);
        for (int y = 0; y < ph; ++y) {
            const float vv = (y + 0.5f) / (float)ph;
            for (int x = 0; x < pw; ++x) {
                const size_t i = (size_t)y * pw + x;
                const float fx = x + 0.5f, fy = y + 0.5f;
                const float d0 = sd(fx, fy);
                float m = d0 + 0.5f; m = m < 0.f ? 0.f : (m > 1.f ? 1.f : m);
                if (m <= 0.001f) continue;
                float nx = sd(fx + 1.f, fy) - sd(fx - 1.f, fy);
                float ny = sd(fx, fy + 1.f) - sd(fx, fy - 1.f);
                const float nl = sqrtf(nx * nx + ny * ny);
                if (nl > 1e-6f) { nx /= nl; ny /= nl; }
                // Edge refraction profile: strongest at the rounded rim, zero in the flat centre.
                const float et = clamp01(d0 / bezel);
                const float lens = powf(1.f - et, 2.15f);
                // Convex lens: rim pulls surrounding real page pixels inward across the glass.
                const float ox = -nx * lens * amp, oy = -ny * lens * amp;
                const float gx = ox0 + fx + ox, gy = oy0 + fy + oy;
                float r, g, b, j1, j2;
                blurred(gx, gy, r, j1, j2);
                blurred(ox0 + fx + ox * (1.f - aberration * 0.05f), oy0 + fy + oy * (1.f - aberration * 0.05f), j1, g, j2);
                blurred(ox0 + fx + ox * (1.f - aberration * 0.10f), oy0 + fy + oy * (1.f - aberration * 0.10f), j1, j2, b);
                // saturate(140%) of the real backdrop only.
                const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                const float sat = 1.40f;
                r = clamp01(luma + (r - luma) * sat); g = clamp01(luma + (g - luma) * sat); b = clamp01(luma + (b - luma) * sat);
                // overLight=true in rdev: only a slight black smoke so clear glass remains
                // legible on a bright page.  No hue is introduced.
                const float smoke = kind == LQ_RAIL ? 0.84f : (blue ? 1.0f : 0.93f);
                r *= smoke; g *= smoke; b *= smoke;
                if (blue) {
                    // Functional ON state: translucent azure accent glass, still no fake scenery.
                    r = mix(r, 0.035f, 0.68f); g = mix(g, 0.47f, 0.66f); b = mix(b, 0.98f, 0.68f);
                    if (hot) { r += (1.f - r) * 0.04f; g += (1.f - g) * 0.04f; b += (1.f - b) * 0.02f; }
                }
                // rdev border layer 1 (screen, .2) + layer 2 (overlay): thin 135deg gradients.
                const float diag = (float)x / (float)pw * 0.58f + (float)y / (float)ph * 0.42f;
                const float g1 = sm(0.06f, 0.38f, diag) * (1.f - sm(0.60f, 0.98f, diag));
                const float g2 = sm(0.12f, 0.42f, diag) * (1.f - sm(0.66f, 0.96f, diag));
                const float dpx = d0 > 0.f ? d0 : 0.f;
                const float rim = expf(-dpx / (1.15f * S));
                const float rimHi = rim * (0.045f + 0.20f * g1) * (hot ? 1.20f : 1.f);
                r += (1.f - r) * rimHi; g += (1.f - g) * rimHi; b += (1.f - b) * rimHi;
                const float ov = rim * g2 * (hot ? 0.46f : 0.38f);
                r += (0.95f - r) * ov; g += (0.98f - g) * ov; b += (1.f - b) * ov;
                // white inset hairline + soft top glow + dark glass foot (rdev inset shadows).
                const float hair = expf(-dpx / (0.52f * S));
                r += (1.f - r) * hair * 0.28f; g += (1.f - g) * hair * 0.28f; b += (1.f - b) * hair * 0.28f;
                const float topLit = ny < 0.f ? -ny : 0.f;
                const float glow = expf(-dpx / (2.3f * S)) * (0.10f + 0.12f * topLit);
                r += (1.f - r) * glow; g += (1.f - g) * glow; b += (1.f - b) * glow;
                const float foot = expf(-dpx / (1.45f * S)) * (0.10f + 0.22f * (vv > 0.55f ? (vv - 0.55f) / 0.45f : 0.f));
                r *= 1.f - foot; g *= 1.f - foot; b *= 1.f - foot;
                r = clamp01(r); g = clamp01(g); b = clamp01(b);
                float n0 = 0.06711056f * (float)x + 0.00583715f * (float)y;
                n0 -= floorf(n0); float n1 = 52.9829189f * n0; n1 -= floorf(n1);
                const float dn = n1 - 0.5f;
                BYTE* q = &out[i * 4];
                auto toByte = [&](float c) { return (BYTE)(std::max)(0.0f, (std::min)(c * m * 255.f + 0.5f + dn, 255.f)); };
                q[0] = toByte(b); q[1] = toByte(g); q[2] = toByte(r);
                q[3] = (BYTE)(std::max)(0.0f, (std::min)(m * 255.f + 0.5f, 255.f));
            }
        }
        ComPtr<IWICBitmap> bmp;
        if (FAILED(g_wic->CreateBitmapFromMemory(pw, ph, GUID_WICPixelFormat32bppPBGRA, (UINT)(pw * 4), (UINT)out.size(), out.data(), &bmp))) return false;
        LiquidCtlCacheEntry e; e.key = kb; e.bmp = bmp;
        g_liqCtlCache.push_back(e);
        cached = bmp;
    }
    // rdev overLight outer shadow, approximated under the clear lens.
    const float rad = lh * 0.5f;
    for (int i = 0; i < 3; ++i) {
        const float grow = 0.6f + i * 1.4f, oy = 1.1f + i * 1.0f;
        g_brush->SetColor(Col(0.02f, 0.07f, 0.12f, 0.055f));
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.left + 1.5f - grow, rc.top + oy, rc.right - 1.5f + grow, rc.bottom + oy + grow), rad, rad), g_brush.Get());
    }
    ComPtr<ID2D1Bitmap> d2b;
    if (FAILED(g_rt->CreateBitmapFromWicBitmap(cached.Get(), nullptr, &d2b))) return false;
    g_rt->DrawBitmap(d2b.Get(), rc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    return true;
}

struct GlassBackdrop { int x = 0, y = 0, w = 0, h = 0; };

// Blur the already-rendered frame behind the sidebar footprint.  Returns its pixel ROI.
static GlassBackdrop BuildGlassBackdrop() {
    GlassBackdrop out;
    if (!g_frameBmp || !g_wic || g_frameW == 0 || g_frameH == 0) return out;
    const D2D1_RECT_F gp = SidebarGlassRect();
    const int cardL = (int)floorf(gp.left * g_scale), cardT = (int)floorf(gp.top * g_scale);
    const int cardR = (int)ceilf(gp.right * g_scale), cardB = (int)ceilf(gp.bottom * g_scale);
    const int r = std::max(2, (int)lroundf(kGlassBlurSigma * g_scale));
    const int passes = 2, support = r * passes + 2;
    const int roiL = std::max(0, cardL - support), roiT = std::max(0, cardT - support);
    const int roiR = std::min((int)g_frameW, cardR + support), roiB = std::min((int)g_frameH, cardB + support);
    const int rw = roiR - roiL, rh = roiB - roiT;
    if (rw <= 0 || rh <= 0) return out;

    ComPtr<IWICBitmapLock> lock;
    WICRect lr = {0, 0, (INT)g_frameW, (INT)g_frameH};
    if (FAILED(g_frameBmp->Lock(&lr, WICBitmapLockRead, &lock))) return out;
    UINT stride = 0, cbSize = 0;
    BYTE* frame = nullptr;
    lock->GetStride(&stride);
    lock->GetDataPointer(&cbSize, &frame);
    if (!frame) return out;

    const size_t n = (size_t)rw * rh;
    std::vector<float> ch[3], tmp(n);
    for (int c = 0; c < 3; ++c) ch[c].resize(n);
    auto snapshotRows = [&](int yb, int ye) {
    for (int y = yb; y < ye; ++y) {
        const BYTE* p = frame + (size_t)(roiT + y) * stride + (size_t)roiL * 4;
        const size_t row = (size_t)y * rw;
        for (int x = 0; x < rw; ++x, p += 4) {
            // The snapshot ROI reaches past the window's rounded edge.  Outside it the
            // premultiplied frame is transparent black; feeding that raw into the blur
            // bleeds black into the card's corners (a dark smudge inside the glass).
            // Composite the app's own pixels over the white app background first, so
            // transparent/AA pixels contribute white rather than black.
            const float invA = 255.0f - (float)p[3];
            ch[0][row + x] = (float)p[0] + invA;   // B over white
            ch[1][row + x] = (float)p[1] + invA;   // G over white
            ch[2][row + x] = (float)p[2] + invA;   // R over white
        }
    }
    };
    GlassParallelItems(rh, 8, snapshotRows);
    frame = nullptr;
    lock.Reset();

    for (int p = 0; p < passes; ++p) {
        for (int c = 0; c < 3; ++c) {
            BoxBlurH(ch[c].data(), tmp.data(), rw, rh, r);
            BoxBlurV(tmp.data(), ch[c].data(), rw, rh, r);
        }
    }

    ComPtr<IWICBitmap> blur;
    if (FAILED(g_wic->CreateBitmap((UINT)rw, (UINT)rh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &blur))) return out;
    ComPtr<IWICBitmapLock> wl;
    WICRect wr = {0, 0, rw, rh};
    if (FAILED(blur->Lock(&wr, WICBitmapLockWrite, &wl))) return out;
    UINT dstStride = 0, dstSize = 0;
    BYTE* dst = nullptr;
    wl->GetStride(&dstStride);
    wl->GetDataPointer(&dstSize, &dst);
    if (!dst) return out;
    auto toByte = [](float v) -> BYTE { return (BYTE)std::min(255.0f, std::max(0.0f, v + 0.5f)); };
    auto packRows = [&](int yb, int ye) {
    for (int y = yb; y < ye; ++y) {
        BYTE* q = dst + (size_t)y * dstStride;
        const size_t row = (size_t)y * rw;
        for (int x = 0; x < rw; ++x, q += 4) {
            q[0] = toByte(ch[0][row + x]);
            q[1] = toByte(ch[1][row + x]);
            q[2] = toByte(ch[2][row + x]);
            q[3] = 255;
        }
    }
    };
    GlassParallelItems(rh, 8, packRows);
    wl.Reset();
    g_glassBmp = blur;
    out.x = roiL; out.y = roiT; out.w = rw; out.h = rh;
    return out;
}

// Show the premultiplied WIC frame on a layered window: smooth per-pixel alpha gives
// anti-aliased large outer corners with no aliased region and no second DWM rounding.
static void PresentLayered() {
    if (g_offscreenShot || !g_hwnd || !g_frameBmp || g_frameW == 0 || g_frameH == 0) return;
    ComPtr<IWICBitmapLock> lock;
    WICRect lr = {0, 0, (INT)g_frameW, (INT)g_frameH};
    if (FAILED(g_frameBmp->Lock(&lr, WICBitmapLockRead, &lock))) return;
    UINT stride = 0, cbSize = 0;
    BYTE* pixels = nullptr;
    lock->GetStride(&stride);
    lock->GetDataPointer(&cbSize, &pixels);
    if (!pixels) return;

    HDC screen = GetDC(nullptr);
    if (g_presentDib && (g_presentW != (int)g_frameW || g_presentH != (int)g_frameH)) {
        DeleteObject(g_presentDib);
        g_presentDib = nullptr;
        DeleteDC(g_presentDc);
        g_presentDc = nullptr;
        g_presentBits = nullptr;
        g_presentW = g_presentH = 0;
    }
    if (!g_presentDib) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = (LONG)g_frameW;
        bmi.bmiHeader.biHeight = -(LONG)g_frameH;   // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        g_presentDc = CreateCompatibleDC(screen);
        g_presentDib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &g_presentBits, nullptr, 0);
        if (g_presentDib && g_presentBits && g_presentDc) {
            g_presentW = (int)g_frameW;
            g_presentH = (int)g_frameH;
        } else {
            if (g_presentDib) DeleteObject(g_presentDib);
            if (g_presentDc) DeleteDC(g_presentDc);
            g_presentDib = nullptr; g_presentDc = nullptr; g_presentBits = nullptr;
        }
    }
    if (g_presentDib && g_presentBits && g_presentDc) {
        const size_t rowBytes = (size_t)g_frameW * 4;
        BYTE* q = (BYTE*)g_presentBits;
        if (stride == rowBytes) memcpy(q, pixels, rowBytes * g_frameH);
        else for (UINT y = 0; y < g_frameH; ++y) memcpy(q + (size_t)y * rowBytes, pixels + (size_t)y * stride, rowBytes);
        HGDIOBJ old = SelectObject(g_presentDc, g_presentDib);
        SIZE sz = {(LONG)g_frameW, (LONG)g_frameH};
        POINT src = {0, 0};
        BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(g_hwnd, screen, nullptr, &sz, g_presentDc, &src, 0, &blend, ULW_ALPHA);
        SelectObject(g_presentDc, old);
    }
    ReleaseDC(nullptr, screen);
}

// Double-click the style preview to show the same read-only frame full screen on the
// primary monitor. Esc restores the settings window exactly where it was.
static void EnterLockPreviewFullscreen() {
    if (!g_hwnd || g_lockPreviewFull || g_page != 0) return;
    g_lockFullSavedPlacement.length = sizeof(g_lockFullSavedPlacement);
    GetWindowPlacement(g_hwnd, &g_lockFullSavedPlacement);
    g_lockFullSavedStyle = GetWindowLongPtrW(g_hwnd, GWL_STYLE);
    g_lockFullSavedExStyle = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
    RECT mon{};
    if (!GetPrimaryMonitorRect(&mon)) return;
    g_lockPreviewFull = true;
    g_hover = -1;
    g_dragUid = -1;
    g_popupUid = 0;
    g_langOpen = false;
    g_lockPreviewBmp.Reset();
    g_lockPreviewWic.Reset();
    g_lockPreviewDirty = true;
    SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowPos(g_hwnd, HWND_TOPMOST, mon.left, mon.top, mon.right - mon.left, mon.bottom - mon.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void ExitLockPreviewFullscreen() {
    if (!g_hwnd || !g_lockPreviewFull) return;
    g_lockPreviewFull = false;
    SetWindowLongPtrW(g_hwnd, GWL_STYLE, g_lockFullSavedStyle);
    SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, g_lockFullSavedExStyle);
    SetWindowPlacement(g_hwnd, &g_lockFullSavedPlacement);
    SetWindowPos(g_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    g_lockPreviewBmp.Reset();
    g_lockPreviewWic.Reset();
    g_lockPreviewDirty = true;
    SetFocus(g_hwnd);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void Paint() {
    if (!EnsureTarget()) return;
    const D2D1_RECT_F gp = SidebarGlassRect();
    g_hitsPrev.swap(g_hits);
    g_hits.clear();
    if (g_lockPreviewFull) {
        g_rt->BeginDraw();
        g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_scale, g_scale));
        g_rt->Clear(Col(0, 0, 0, 0));
        PaintStylePreview(0.f, 0.f, g_layoutW, g_layoutH);
        HRESULT hrf = g_rt->EndDraw();
        if (hrf == D2DERR_RECREATE_TARGET) {
            g_rt.Reset(); g_brush.Reset(); g_frameBmp.Reset(); g_glassBmp.Reset(); g_topGlassBmp.Reset(); g_topGlassDirty = true; g_frameW = 0; g_frameH = 0;
            g_lockPreviewBmp.Reset(); g_lockPreviewWic.Reset(); g_lockPreviewDirty = true;
            return;
        }
        PresentLayered();
        return;
    }
    // During wheel scrolling only the right-hand content moves.  The sidebar's glass
    // background and the clean control backdrop are unchanged, so reuse both and run
    // only the main pass plus presentation.  A full paint refreshes them on any other event.
    const bool fastScrollFrame = g_scrollFastPaint && g_glassBmp && g_gbW > 0 && g_gbH > 0;
    // Wallpaper lanes now travel underneath the floating sidebar.  Re-snapshot and
    // blur only the glass ROI on those animation frames; the control backdrop is still
    // reused, so the moving cards are refracted instead of sliding behind a frozen tile.
    const bool liveWallpaperSidebar = fastScrollFrame && g_page == 1 && g_cfg.bg_mode == L"we" &&
                                      WeLanesTravelling();
    g_scrollFastPaint = false;
    g_topBlurSkipRebuild = fastScrollFrame;
    if (!fastScrollFrame) BuildControlBackdrop();
    g_hits.clear();

    // ---- pass 1: opaque white page.  During horizontal shelf motion keep the static
    // page pixels instead of drawing the controls, preview, header and text every tick.
    if (!liveWallpaperSidebar) InvalidateWePaintCache();
    const bool reuseWallpaperBase = liveWallpaperSidebar && g_weBaseValid &&
                                    g_weBaseW == (int)g_frameW && g_weBaseH == (int)g_frameH;
    HRESULT hr = S_OK;
    if (!reuseWallpaperBase) {
        g_hits.clear();
        g_weSuppressGridPaint = liveWallpaperSidebar;
        g_rt->BeginDraw();
        g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_scale, g_scale));
        if (g_offscreenShot) g_rt->Clear(Col(0.80f, 0.85f, 0.91f, 1.0f));
        else g_rt->Clear(Col(0.0f, 0.0f, 0.0f, 0.0f));
        FillCallerRoundedRect(0, 0, g_layoutW, g_layoutH, kWinRadius, Col(1.0f, 1.0f, 1.0f, 1.0f));
        PaintContent();
        g_weSuppressGridPaint = false;
        hr = g_rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            g_rt.Reset(); g_brush.Reset(); g_frameBmp.Reset(); g_glassBmp.Reset(); g_topGlassBmp.Reset(); g_topGlassDirty = true; g_frameW = 0; g_frameH = 0;
            return;
        }
        if (liveWallpaperSidebar) {
            g_weBaseValid = SnapshotWePaintBase();
            if (g_weBaseValid) g_weBaseHits = g_hits;
        }
    }
    if (liveWallpaperSidebar && g_weBaseValid) {
        // A fresh base is already in the target. Later ticks restore its static pixels,
        // then only the independently scrolling wallpaper shelves are painted again.
        if (reuseWallpaperBase && !RestoreWePaintBase()) { g_weBaseValid = false; return; }
        g_hits = g_weBaseHits;
        g_rt->BeginDraw();
        g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_scale, g_scale));
        PaintWeGrid(g_weBaseCx, g_weBaseCw, g_weBaseY);
        hr = g_rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            g_rt.Reset(); g_brush.Reset(); g_frameBmp.Reset(); g_glassBmp.Reset(); g_topGlassBmp.Reset(); g_topGlassDirty = true; g_frameW = 0; g_frameH = 0;
            g_weBaseValid = false;
            return;
        }
    }

    if (liveWallpaperSidebar) {
        // The regular pass already rendered this frame's page without the sidebar.  That
        // is the sidebar's backdrop source, so copy it here instead of rendering the whole
        // page a second time (and copying the full frame twice) on every wheel tick.
        // Do not touch g_bgPixels: popup menus keep their last complete snapshot and are
        // never open while the wallpaper lanes handle the wheel.
        ComPtr<IWICBitmapLock> sl;
        WICRect srect = {0, 0, (INT)g_frameW, (INT)g_frameH};
        if (SUCCEEDED(g_frameBmp->Lock(&srect, WICBitmapLockRead, &sl))) {
            UINT sstride = 0, ssize = 0;
            BYTE* sp = nullptr;
            if (SUCCEEDED(sl->GetStride(&sstride)) && SUCCEEDED(sl->GetDataPointer(&ssize, &sp)) && sp && ssize >= (size_t)sstride * g_frameH) {
                g_sidebarBgStride = sstride;
                g_sidebarBgW = (int)g_frameW;
                g_sidebarBgH = (int)g_frameH;
                g_sidebarBgPixels.assign(sp, sp + (size_t)sstride * g_frameH);
            }
        }
    }

    // ---- pass 2: soft elevation shadow + real blurred snapshot of the app's own pixels
    GlassBackdrop gb;
    if (fastScrollFrame) {
        gb.x = g_gbX; gb.y = g_gbY; gb.w = g_gbW; gb.h = g_gbH;
    } else {
        gb = BuildGlassBackdrop();
        g_gbX = gb.x; g_gbY = gb.y; g_gbW = gb.w; g_gbH = gb.h;
    }
    g_rt->BeginDraw();
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_scale, g_scale));
    DrawTopGradientBlur();
    DrawPageTitle();
    // faint layered halo so the card floats above the white page even when the content behind it is plain white
    for (int i = 6; i >= 1; --i) {
        float d = (float)i * 0.9f;
        FillCallerRoundedRect(gp.left - d, gp.top - d + 0.8f, gp.right + d, gp.bottom + d + 0.8f,
                              kGlassRadius + d, Col(0.0f, 0.0f, 0.0f, 0.020f));
    }
    if (g_glassBmp) {
        if (!g_glassD2D || g_glassD2DTarget != g_rt.Get() || g_glassD2DSource != g_glassBmp.Get()) {
            g_glassD2D.Reset();
            if (SUCCEEDED(g_rt->CreateBitmapFromWicBitmap(g_glassBmp.Get(), nullptr, &g_glassD2D))) {
                g_glassD2DTarget = g_rt.Get(); g_glassD2DSource = g_glassBmp.Get();
            }
        }
        if (g_glassD2D) {
            ComPtr<ID2D1Layer> blurClip;
            if (PushRoundedClip(gp, kGlassRadius, blurClip)) {
                D2D1_RECT_F dst = D2D1::RectF(gb.x / g_scale, gb.y / g_scale, (gb.x + gb.w) / g_scale, (gb.y + gb.h) / g_scale);
                D2D1_RECT_F src = D2D1::RectF(0, 0, (float)gb.w, (float)gb.h);
                g_rt->DrawBitmap(g_glassD2D.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
                g_rt->PopLayer();
            }
        }
    }
    PaintTrafficAndSidebar();
    hr = g_rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        g_rt.Reset(); g_brush.Reset(); g_frameBmp.Reset(); g_glassBmp.Reset(); g_topGlassBmp.Reset(); g_topGlassDirty = true; g_frameW = 0; g_frameH = 0;
        return;
    }
    PresentLayered();
}

// Hot update for the search-glass tuning page: restore the few pixels under the capsule
// (blurred sidebar backdrop + tint + top sheen), then draw the capsule again.  The rest of
// the window is never repainted and its backdrop blur is not rebuilt.
static void PaintSearchOnly() {
    if (g_offscreenShot || !g_hwnd) return;
    // A capsule-only patch would cover the rows with yesterday's flat sidebar and reuse a
    // stale glass bitmap. Re-run the normal paint so its live front-layer backdrop and
    // material are both refreshed from the new settings.
    g_scrollFastPaint = false;
    g_searchBgValid = false;
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// ------------------------------------------------------------------ input

static void UpdateSliderDrag(float x) {
    const Hit& h = g_dragHit;
    if (g_dragUid >= 0 && h.kind == H_SLIDER) {
        g_scrollFastPaint = true;   // drag repaints only the live controls, not the whole backdrop
        SetSliderFromHit(h, x);
    }
}

static void PasteClipboard() {
    if (g_focusId < 0) return;
    const Hit* h = HitByUid(g_focusId);
    if (!h || h->kind != H_TEXT || !h->ptr) return;
    auto* s = (std::wstring*)h->ptr;
    if (!OpenClipboard(g_hwnd)) return;
    HANDLE d = GetClipboardData(CF_UNICODETEXT);
    if (d) {
        LPCWSTR p = (LPCWSTR)GlobalLock(d);
        if (p) {
            std::wstring t = p;
            GlobalUnlock(d);
            std::wstring clean;
            for (wchar_t c : t)
                if (c != L'\r' && c != L'\n' && c != L'\t') clean.push_back(c);
            if (s->size() + clean.size() > 240) clean.resize(240 - s->size());
            *s += clean;
            SetDirty();
        }
    }
    CloseClipboard();
}

static void CloseWindow() {
    if (g_dirty) SaveConfig();
    if (g_pgDirty) { SavePopupGlass(); g_pgDirty = false; }
    if (g_sbgDirty) { SaveSidebarGlass(); g_sbgDirty = false; }
    DestroyWindow(g_hwnd);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        if (wp == kStyleScrollTimer) {
            const ULONGLONG now = GetTickCount64();
            bool painted = false;
            if (g_styleScrollAnim) {
                float dt = g_styleScrollTick ? (float)(now - g_styleScrollTick) * 0.001f : 0.015f;
                g_styleScrollTick = now;
                if (dt > 0.05f) dt = 0.05f;
                // Frame-rate independent exponential ease-out; new wheel events retarget the
                // same motion without restarting or stacking separate animations.
                const float k = 1.f - expf(-dt * 22.f);
                g_styleScrollPos += (g_styleScrollTarget - g_styleScrollPos) * k;
                if (fabsf(g_styleScrollTarget - g_styleScrollPos) < 0.05f) {
                    g_styleScrollPos = g_styleScrollTarget;
                    g_styleScrollAnim = false;
                }
                painted = true;
            }
            if (StepSmoothScroll(g_searchSmooth, now)) painted = true;
            if (StepSmoothScroll(g_fontSmooth, now)) painted = true;
            for (auto& s : g_weSmooth) if (StepSmoothScroll(s, now)) painted = true;
            if (StepSidebarNavMotion(now)) painted = true;
            const bool stillAnimating = g_styleScrollAnim || g_searchSmooth.anim || g_fontSmooth.anim || WeLanesAnimating() || SidebarNavAnimating();
            if (!stillAnimating) {
                KillTimer(hwnd, kStyleScrollTimer);
            }
            if (painted) {
                // The last animation tick requests one normal paint so labels and rounded corners return.
                g_scrollFastPaint = stillAnimating;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wp == kToggleAnimTimer) {
            const bool stillMoving = StepToggleMotions(GetTickCount64());
            // Intermediate ticks only move the knob.  The final tick is a normal paint:
            // it refreshes the static backdrop, preview and rounded corners at the landed state.
            g_scrollFastPaint = stillMoving;
            InvalidateRect(hwnd, nullptr, FALSE);
            if (!stillMoving) KillTimer(hwnd, kToggleAnimTimer);
            return 0;
        }
        if (wp == 1339) {
            KillTimer(hwnd, 1339);
            if (g_jumpUid != 0) {
                g_jumpUid = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wp == 1340) {
            if (ControlMotionActive()) {
                // Do not let a stale preview timer interrupt a live control animation.
                SetTimer(hwnd, 1340, 75, nullptr);
                return 0;
            }
            if ((g_page == 3 || g_page == 0) && g_lockPreviewDirty) InvalidateRect(hwnd, nullptr, FALSE);
            else KillTimer(hwnd, 1340);
            return 0;
        }
        if (wp == 1338) {
            // Font preview follows the real clock; About refreshes its cache-size readout.
            if (g_page == 5) RefreshGuardServiceState(false);
            if (g_page == 3) {
                if (FontPreviewTimeKey() != g_fontPreviewTimeKey) g_lockPreviewDirty = true;
                if (g_lockPreviewDirty) InvalidateRect(hwnd, nullptr, FALSE);
            } else if (g_page == 0) {
                if (FontPreviewTimeKey() != g_stylePreviewTimeKey) g_lockPreviewDirty = true;
                if (g_lockPreviewDirty) InvalidateRect(hwnd, nullptr, FALSE);
            } else if (g_page == 5) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wp == 1337) {
            KillTimer(hwnd, 1337);
            if (g_dirty || g_pgDirty || g_sbgDirty) {
                const bool glassOnly = g_glassDirtyOnly;
                if (g_dirty) SaveConfig();
                if (g_pgDirty) { SavePopupGlass(); g_pgDirty = false; }
                if (g_sbgDirty) { SaveSidebarGlass(); g_sbgDirty = false; }
                g_glassDirtyOnly = false;
                if (!glassOnly) InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        break;
    case WM_SYSCOMMAND:
        // Maximising the settings window is intentionally disabled.
        if ((wp & 0xFFF0u) == SC_MAXIMIZE) return 0;
        break;
    case WM_NCHITTEST: {
        if (g_lockPreviewFull) return HTCLIENT;
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd, &p);
        float x = p.x / g_scale, y = p.y / g_scale;
        if (y >= 0 && y < kTitleH && x > 74.f) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_NCLBUTTONDBLCLK:
        return 0;
    case WM_NCCALCSIZE:
        if (wp) return 0;
        break;
    case WM_GETMINMAXINFO: {
        // Maximize fills the monitor work area (never the taskbar or the full
        // screen), exactly like a normal overlapped window.
        MINMAXINFO* mmi = (MINMAXINFO*)lp;
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon && GetMonitorInfoW(mon, &mi)) {
            mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
            mmi->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
            mmi->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left;
            mmi->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top;
            return 0;
        }
        break;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_APP + 21:
        g_searchPaintPosted = false;
        PaintSearchOnly();
        return 0;
    case WM_APP + 22:
        g_weThumbNotify.store(false);
        if (g_page == 1 && g_cfg.bg_mode == L"we" && !WeLanesAnimating()) {
            g_scrollFastPaint = true;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        Paint();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SIZE: {
        int pw = LOWORD(lp), ph = HIWORD(lp);
        // Per-pixel layered rendering: drop the old frame buffer and let the next paint
        // allocate a WIC bitmap at the new physical size.
        g_rt.Reset(); g_brush.Reset(); g_frameBmp.Reset(); g_glassBmp.Reset(); g_topGlassBmp.Reset(); g_topGlassDirty = true; g_frameW = 0; g_frameH = 0;
        g_lockPreviewBmp.Reset(); g_lockPreviewWic.Reset(); g_lockPreviewDirty = true;
        if (pw > 0 && ph > 0) {
            // The UI keeps its logical 940x760 design but its content column
            // expands when the window is maximized.
            g_layoutW = std::max(kWinW, pw / g_scale);
            g_layoutH = std::max(kWinH, ph / g_scale);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        PositionGlisseOverlay();
        return 0;
    }
    case WM_MOVE:
        g_topGlassDirty = true;
        PositionGlisseOverlay();
        break;
    case WM_MOUSEMOVE: {
        if (g_lockPreviewFull) return 0;
        float x = GET_X_LPARAM(lp) / g_scale, y = GET_Y_LPARAM(lp) / g_scale;
        if (g_dragUid >= 0) {
            UpdateSliderDrag(x);
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return 0;
        }
        int h = HitIndexAt(x, y);
        if (h != g_hover) {
            g_hover = h;
            InvalidateRect(hwnd, nullptr, FALSE);
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
        }
        bool hand = false;
        if (h >= 0) {
            int k = g_hits[h].kind;
            hand = (k == H_TRAFFIC || k == H_SIDEBAR || k == H_SIDESEARCH || k == H_TOGGLE || k == H_CHOICE || k == H_DROPDOWN || k == H_POPUPITEM || k == H_BUTTON || k == H_TEXT || k == H_SLIDER ||
                    k == H_FONTSLOT || k == H_FONTITEM || k == H_FONTSCROLL || k == H_FONTSEARCH ||
                    k == H_WEITEM || k == H_WESCROLL || k == H_WEFOLLOW || k == H_FOLDERPICK ||
                    k == H_SEARCHSCROLL || (k == H_SEARCHITEM && g_hits[h].arg >= 0));
        }
        SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
        return 0;
    }
    case WM_SETCURSOR:
        if (g_lockPreviewFull && LOWORD(lp) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_MOUSELEAVE:
        if (g_hover != -1) {
            g_hover = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDBLCLK: {
        if (g_lockPreviewFull) return 0;
        float x = GET_X_LPARAM(lp) / g_scale, y = GET_Y_LPARAM(lp) / g_scale;
        if (g_page == 0 &&
            x >= g_lockPreviewRect.left && x <= g_lockPreviewRect.right &&
            y >= g_lockPreviewRect.top && y <= g_lockPreviewRect.bottom) {
            EnterLockPreviewFullscreen();
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (g_lockPreviewFull) return 0;
        SetFocus(hwnd);
        float x = GET_X_LPARAM(lp) / g_scale, y = GET_Y_LPARAM(lp) / g_scale;
        int hi = HitIndexAt(x, y);
        bool onSideSearch = hi >= 0 && (g_hits[hi].kind == H_SIDESEARCH || g_hits[hi].kind == H_SEARCHITEM || g_hits[hi].kind == H_SEARCHSCROLL);
        if (!onSideSearch && g_sideFocus) { g_sideFocus = false; InvalidateRect(hwnd, nullptr, FALSE); }
        if (hi < 0) {
            if (g_langOpen) {
                g_langOpen = false;
                g_hover = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (g_focusId >= 0) {
                g_focusId = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        Hit h = g_hits[hi];
        if (g_langOpen && !((h.kind == H_DROPDOWN || h.kind == H_POPUPITEM) && h.uid == 20)) {
            g_langOpen = false;
            g_hover = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g_popupUid != 0 && h.kind != H_POPUPITEM && h.kind != H_DROPDOWN) {
            g_popupUid = 0;
            g_wpPopupAnchor = D2D1::RectF(0, 0, 0, 0);
            g_hover = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (h.kind != H_FONTSEARCH && g_fontFocus) {
            g_fontFocus = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (h.kind != H_TEXT && g_focusId >= 0) g_focusId = -1;
        if (h.kind == H_TRAFFIC) {
            // Press feedback only; the system command is posted on release so
            // the shell/DWM plays the normal window animation.
            g_tlDown = h.arg;
            g_hover = hi;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        switch (h.kind) {
        case H_SIDESEARCH:
            if (!g_sideFocus) g_searchScroll = 0; ResetSmoothScroll(g_searchSmooth);
            g_sideFocus = true;
            g_fontFocus = false;
            g_focusId = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case H_SEARCHSCROLL:
            if (g_searchMaxScroll > 0 && g_searchTrackBottom > g_searchTrackTop) {
                float tt = (y - g_searchTrackTop) / (g_searchTrackBottom - g_searchTrackTop);
                if (tt < 0) tt = 0;
                if (tt > 1) tt = 1;
                g_searchScroll = (int)lround(tt * (double)g_searchMaxScroll);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case H_SEARCHITEM: {
            if (h.arg < 0) return 0;   // padding / empty-state surface: keep focus, swallow click
            std::vector<SearchResult> found = BuildSearchResults();
            if (h.arg >= (int)found.size()) return 0;
            const SearchResult target = found[h.arg];
            g_sideFocus = false;
            g_sideQuery.clear();
            g_searchScroll = 0; ResetSmoothScroll(g_searchSmooth);
            g_fontFocus = false;
            g_focusId = -1;
            g_hover = -1;
            g_weLoaded = false;
            g_popupUid = 0;
            g_wpPopupAnchor = D2D1::RectF(0, 0, 0, 0);
            g_page = target.page;
            if (target.uid != 0) {
                g_jumpUid = target.uid;
                SetTimer(hwnd, 1339, 1800, nullptr);
            } else {
                g_jumpUid = 0;
                KillTimer(hwnd, 1339);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            SyncGlisseUi();
            PositionGlisseOverlay();
            return 0;
        }
        case H_SIDEBAR:
            if (g_page != h.arg) {
                g_page = h.arg;
                g_focusId = -1;
                g_hover = -1;
                g_fontFocus = false;
                g_sideFocus = false;
                g_weLoaded = false;
                g_popupUid = 0;
                g_wpPopupAnchor = D2D1::RectF(0, 0, 0, 0);
                g_jumpUid = 0;
                KillTimer(hwnd, 1339);
                InvalidateRect(hwnd, nullptr, FALSE);
                SyncGlisseUi();
                PositionGlisseOverlay();
            }
            return 0;
        case H_DROPDOWN:
            if (h.uid == 20) {
                g_langOpen = !g_langOpen;
                g_hover = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            g_popupUid = (g_popupUid == h.uid) ? 0 : h.uid;
            g_hover = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case H_POPUPITEM: {
            int uid = h.uid, val = h.arg;
            if (uid == 20) {
                if (val >= 0 && val < LANG_COUNT) {
                    g_langIdx = val;
                    ApplyLangIdx();
                }
                g_langOpen = false;
                g_hover = -1;
                SetDirty();
                return 0;
            } else if (uid == 21) {
                g_bgIdx = val < 0 ? 0 : (val > 3 ? 3 : val);
                ApplyBgIdx();
                g_weLoaded = false;
                g_weScroll = 0; ResetWeSmoothScrolls();
            } else if (uid == 27) {
                if (val < 5) val = 5;
                if (val > 120) val = 120;
                g_cfg.wp_fps = val;
            } else if (uid == 28) {
                g_cfg.wp_res = val;
            } else if (uid == 29) {
                g_cfg.wp_fill = val ? 1 : 0;
            }
            g_popupUid = 0;
            g_hover = -1;
            g_wpPopupAnchor = D2D1::RectF(0, 0, 0, 0);
            SetDirty();
            return 0;
        }
        case H_TOGGLE:
            if (h.ptr) {
                const bool oldOn = *(bool*)h.ptr;
                *(bool*)h.ptr = !oldOn;
                StartToggleMotion(h.uid, oldOn, *(bool*)h.ptr);
                SetDirty();
            }
            return 0;
        case H_CHOICE:
            if (h.ptr) {
                *(int*)h.ptr = ChoiceValue(h.uid, h.arg);
                if (h.uid == 20) ApplyLangIdx();
                else if (h.uid == 21) { ApplyBgIdx(); g_weLoaded = false; }
                g_hover = -1;
                SetDirty();
            }
            return 0;
        case H_SLIDER:
            g_dragUid = h.uid;
            g_dragHit = h;
            SetCapture(hwnd);
            KillTimer(hwnd, 1340);
            g_scrollFastPaint = true;
            SetSliderFromHit(h, x);
            return 0;
        case H_TEXT:
            g_focusId = h.uid;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case H_BUTTON:
            if (h.arg == 3) DoPreview();
            else if (h.arg == 4) {
                SaveConfig();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else DoAction(h.arg);
            return 0;
        case H_FONTSLOT:
            g_fontSlot = h.arg == 1 ? 1 : 0;
            g_fontFocus = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case H_FONTITEM:
            if (h.arg >= 0 && h.arg < (int)g_fonts.size()) {
                if (g_fontSlot == 0) g_cfg.clock_font = g_fonts[h.arg];
                else g_cfg.text_font = g_fonts[h.arg];
                SetDirty();
            }
            return 0;
        case H_FONTSCROLL:
            if (g_fontTrackBottom > g_fontTrackTop) {
                float t = (y - g_fontTrackTop) / (g_fontTrackBottom - g_fontTrackTop);
                if (t < 0) t = 0;
                if (t > 1) t = 1;
                int maxScroll = g_fontViewCount > g_fontVisibleRows ? g_fontViewCount - g_fontVisibleRows : 0;
                g_fontScroll = (int)lround(t * maxScroll);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case H_FONTSEARCH:
            g_fontFocus = true;
            g_focusId = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case H_FOLDERPICK:
            if (h.ptr) PickWallpaperFolder((std::wstring*)h.ptr);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case H_WEITEM:
            if (h.arg >= 0 && h.arg < (int)g_weItems.size()) {
                g_cfg.we_item = g_weItems[h.arg].dir;
                SetDirty();
            }
            return 0;
        case H_WEFOLLOW:
            g_cfg.we_item.clear();
            SetDirty();
            return 0;
        case H_WESCROLL:
            if (g_weTrackBottom > g_weTrackTop) {
                float t = (y - g_weTrackTop) / (g_weTrackBottom - g_weTrackTop);
                if (t < 0) t = 0;
                if (t > 1) t = 1;
                g_weScroll = (int)lround(t * (double)g_weMaxScroll);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        default:
            return 0;
        }
    }
    case WM_LBUTTONUP:
        if (g_lockPreviewFull) return 0;
        if (g_tlDown >= 0) {
            int which = g_tlDown;
            g_tlDown = -1;
            if (GetCapture() == hwnd) ReleaseCapture();
            float x = GET_X_LPARAM(lp) / g_scale, y = GET_Y_LPARAM(lp) / g_scale;
            int hi = HitIndexAt(x, y);
            bool same = hi >= 0 && g_hits[hi].kind == H_TRAFFIC && g_hits[hi].arg == which;
            InvalidateRect(hwnd, nullptr, FALSE);
            if (same) {
                if (which == 0) {
                    // Same native command path as the title-bar close button.
                    PostMessageW(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
                } else if (which == 1) {
                    // Post the native minimize command asynchronously so shell hooks
                    // (e.g. MyDockFinder) can play the minimize animation.
                    if (!PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0)) ShowWindow(hwnd, SW_MINIMIZE);
                } else {
                    ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                }
            }
            return 0;
        }
        if (g_dragUid >= 0) {
            g_dragUid = -1;
            g_dragHit = Hit{};
            ReleaseCapture();
            // One settled normal paint after release refreshes the deferred preview.
            g_scrollFastPaint = false;
            g_lockPreviewDirty = true;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEWHEEL: {
        if (g_lockPreviewFull) return 0;
        {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            const float x = p.x / g_scale, y = p.y / g_scale;
            if (x >= g_sidebarNavViewport.left && x <= g_sidebarNavViewport.right &&
                y >= g_sidebarNavViewport.top && y <= g_sidebarNavViewport.bottom) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                SidebarNavWheel(-(float)delta * 44.f / (float)WHEEL_DELTA);
                return 0;
            }
        }
        if (g_page == 0 && g_styleMaxScroll > 0) {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            float x = p.x / g_scale, y = p.y / g_scale;
            if (x >= g_styleCardRect.left && x <= g_styleCardRect.right &&
                y >= g_styleCardRect.top && y <= g_styleCardRect.bottom) {
                const float maxScroll = (float)g_styleMaxScroll;
                if (!g_styleScrollAnim) {
                    g_styleScrollPos = std::max(0.f, std::min(maxScroll, g_styleScrollPos));
                    g_styleScrollTarget = g_styleScrollPos;
                    g_styleScrollTick = GetTickCount64();
                }
                const float wheelPx = (float)GET_WHEEL_DELTA_WPARAM(wp) * 0.85f;
                g_styleScrollTarget = std::max(0.f, std::min(maxScroll, g_styleScrollTarget - wheelPx));
                if (fabsf(g_styleScrollTarget - g_styleScrollPos) < 0.05f) {
                    g_styleScrollPos = g_styleScrollTarget;
                    g_styleScrollAnim = false;
                    if (!g_searchSmooth.anim && !g_fontSmooth.anim && !WeLanesAnimating()) KillTimer(hwnd, kStyleScrollTimer);
                } else {
                    // Keep the existing cadence while a precision touchpad keeps retargeting.
                    if (!g_styleScrollAnim) {
                        g_styleScrollAnim = true;
                        SetTimer(hwnd, kStyleScrollTimer, 15, nullptr);
                    }
                }
                return 0;
            }
        }
        if (g_sideFocus && g_searchMaxScroll > 0) {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            float x = p.x / g_scale, y = p.y / g_scale;
            if (x >= g_searchMenuRect.left && x <= g_searchMenuRect.right &&
                y >= g_searchMenuRect.top && y <= g_searchMenuRect.bottom) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                WheelSmoothScroll(g_searchSmooth, -(float)delta * 44.f / (float)WHEEL_DELTA,
                                  (float)g_searchMaxScroll * 44.f);
                return 0;
            }
        }
        if (g_page == 3) {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            float x = p.x / g_scale, y = p.y / g_scale;
            if (x >= g_fontListRect.left && x <= g_layoutW - 20.f && y >= g_fontListRect.top && y <= g_fontListRect.bottom) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                WheelSmoothScroll(g_fontSmooth, -(float)delta * 30.f / (float)WHEEL_DELTA * 3.f,
                                  (float)std::max(0, g_fontViewCount - g_fontVisibleRows) * 30.f);
                return 0;
            }
        }
        if (g_page == 1 && g_cfg.bg_mode == L"we") {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            float x = p.x / g_scale, y = p.y / g_scale;
            if (x >= g_weListRect.left && x <= g_weListRect.right && y >= g_weListRect.top && y <= g_weListRect.bottom) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                for (int k = 0; k < 4; ++k) {
                    const D2D1_RECT_F& lane = g_weLaneWheelRect[k];
                    if (x >= lane.left && x <= lane.right && y >= lane.top && y <= lane.bottom) {
                        WheelSmoothScroll(g_weSmooth[k], -(float)delta * g_weRowStep / (float)WHEEL_DELTA,
                                          g_weLaneMaxScroll[k]);
                        return 0;
                    }
                }
                return 0;
            }
        }
        break;
    }
    case WM_CHAR: {
        if (g_lockPreviewFull || (g_escapeAfterPreviewFull && wp == VK_ESCAPE)) return 0;
        if (g_sideFocus) {
            wchar_t ch = (wchar_t)wp;
            if (ch == 8) {
                if (!g_sideQuery.empty()) g_sideQuery.pop_back();
                g_searchScroll = 0; ResetSmoothScroll(g_searchSmooth);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (ch == 27 || ch == L'\r') {
                g_sideFocus = false;
                g_searchScroll = 0; ResetSmoothScroll(g_searchSmooth);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (ch >= 32 && g_sideQuery.size() < 32) {
                g_sideQuery.push_back(ch);
                g_searchScroll = 0; ResetSmoothScroll(g_searchSmooth);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (g_fontFocus) {
            wchar_t ch = (wchar_t)wp;
            if (ch == 8) {
                if (!g_fontQuery.empty()) g_fontQuery.pop_back();
                g_fontScroll = 0; ResetSmoothScroll(g_fontSmooth);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (ch == 27 || ch == L'\r') {
                g_fontFocus = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (ch >= 32 && g_fontQuery.size() < 40) {
                g_fontQuery.push_back(ch);
                g_fontScroll = 0; ResetSmoothScroll(g_fontSmooth);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (g_focusId >= 0) {
            const Hit* h = HitByUid(g_focusId);
            if (h && h->kind == H_TEXT && h->ptr) {
                auto* s = (std::wstring*)h->ptr;
                wchar_t ch = (wchar_t)wp;
                if (ch == 8) {
                    if (!s->empty()) {
                        s->pop_back();
                        SetDirty();
                    }
                } else if (ch == 27) {
                    g_focusId = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (ch == L'\r') {
                    g_focusId = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (ch >= 32 && s->size() < 240) {
                    s->push_back(ch);
                    if (h->uid == 26) g_weLoaded = false;   // edition of the WE folder -> rescan list
                    if (h->uid == 80) g_weScroll = 0; ResetWeSmoothScrolls();      // wallpaper search changed -> back to the first column
                    SetDirty();
                }
            }
            return 0;
        }
        if (g_popupUid != 0) {
            if (wp == 27) {
                g_popupUid = 0;
                g_wpPopupAnchor = D2D1::RectF(0, 0, 0, 0);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (g_langOpen) {
            if (wp == VK_ESCAPE) {
                g_langOpen = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wp == 27) CloseWindow();
        return 0;
    }
    case WM_KEYDOWN:
        if (g_lockPreviewFull) {
            if (wp == VK_ESCAPE) {
                g_escapeAfterPreviewFull = true;
                ExitLockPreviewFullscreen();
            }
            return 0;
        }
        if (g_escapeAfterPreviewFull && wp == VK_ESCAPE) return 0;
        if (g_fontFocus || g_sideFocus) return 0; // keys are consumed through WM_CHAR while a search box has focus
        if (g_focusId >= 0) {
            if (wp == VK_ESCAPE || wp == VK_RETURN) {
                g_focusId = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (wp == 'V' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                PasteClipboard();
            }
            return 0;
        }
        if (g_popupUid != 0) {
            if (wp == VK_ESCAPE) {
                g_popupUid = 0;
                g_wpPopupAnchor = D2D1::RectF(0, 0, 0, 0);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wp == VK_ESCAPE) CloseWindow();
        return 0;
    case WM_KEYUP:
        if (wp == VK_ESCAPE) g_escapeAfterPreviewFull = false;
        break;
    case WM_CLOSE:
        CloseWindow();
        return 0;
    case WM_CAPTURECHANGED:
        if (g_tlDown >= 0) {
            g_tlDown = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (g_dragUid >= 0) {
            g_dragUid = -1;
            g_dragHit = Hit{};
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_ACTIVATE:
        g_topGlassDirty = true;
        // Repaint the traffic lights (graphite when the window is inactive).
        InvalidateRect(hwnd, nullptr, FALSE);
        PositionGlisseOverlay();
        return 0;
    case WM_DESTROY:
        CloseGlisseWebView();
        if (g_wvHwnd) DestroyWindow(g_wvHwnd);
        if (g_presentDib) { DeleteObject(g_presentDib); g_presentDib = nullptr; }
        if (g_presentDc) { DeleteDC(g_presentDc); g_presentDc = nullptr; }
        g_presentBits = nullptr; g_presentW = g_presentH = 0;
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int APIENTRY wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    {
        // Elevated, windowless helper used only by About > Clear cache (UAC is requested by the UI process).
        int argC = 0;
        LPWSTR* argV = CommandLineToArgvW(GetCommandLineW(), &argC);
        bool clearCacheHelper = false;
        bool serviceHelper = false;
        std::wstring serviceVerb;
        for (int i = 1; argV && i < argC; ++i) {
            if (_wcsicmp(argV[i], L"--clear-cache-helper") == 0) clearCacheHelper = true;
            else if (_wcsicmp(argV[i], L"--service-helper") == 0 && i + 1 < argC) {
                serviceHelper = true;
                serviceVerb = argV[++i];
            }
        }
        if (argV) LocalFree(argV);
        if (clearCacheHelper) {
            const int rc = ClearDynamicCacheFiles();
            CoUninitialize();
            return rc;
        }
        if (serviceHelper) {
            DWORD rc = ERROR_INVALID_PARAMETER;
            if (_wcsicmp(serviceVerb.c_str(), L"start") == 0) {
                rc = InstallLockScreenReplacement();
                if (rc == ERROR_SUCCESS) rc = StartGuardService();
            }
            else if (_wcsicmp(serviceVerb.c_str(), L"stop") == 0) rc = StopGuardService();
            CoUninitialize();
            return (int)rc;
        }
    }
    g_cfg = Config::Load(GetConfigPath());
    // The search material accepts the same refraction ceiling as the menu material.
    const std::wstring liquidPath = PathJoin(GlassDataDir(), L"LiquidGlass.ini");
    const int rawSearchRefract = (int)GetPrivateProfileIntW(L"appearance", L"sg_refract",
        (UINT)g_cfg.sg_refract, liquidPath.c_str());
    g_cfg.sg_refract = std::max(0, std::min(150, rawSearchRefract));
    // Frame-rate presets changed: migrate old saved choices to their new values.
    if (g_cfg.wp_fps == 24) { g_cfg.wp_fps = 15; SaveConfig(); }
    else if (g_cfg.wp_fps == 48) { g_cfg.wp_fps = 30; SaveConfig(); }
    LoadPopupGlass();
    LoadSidebarGlass();
    LoadSearchDevGlass();
    g_zh = IsZh(g_cfg);
    g_langIdx = LanguageSelection(g_cfg.language);
    g_langId = ResolveLanguage(g_cfg.language);
    g_bgIdx = 0;
    for (int i = 0; i < 4; ++i)
        if (g_cfg.bg_mode == kBgModes[i]) g_bgIdx = i;
    RefreshGuardServiceState(true);

    D2D1_FACTORY_OPTIONS opts{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &opts, (void**)g_d2d.GetAddressOf());
    {
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND, 1.f, D2D1_DASH_STYLE_SOLID, 0.f);
        g_d2d->CreateStrokeStyle(sp, nullptr, 0, &g_tlStroke);
    }
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)g_dw.GetAddressOf());
    CreateFormats();

    {
        int argC = 0;
        LPWSTR* argV = CommandLineToArgvW(GetCommandLineW(), &argC);
        std::wstring shotPath;
        for (int i = 1; argV && i < argC; ++i) {
    if (_wcsicmp(argV[i], L"--shot") == 0 && i + 1 < argC) shotPath = argV[++i];
    else if (_wcsicmp(argV[i], L"--page") == 0 && i + 1 < argC) g_page = _wtoi(argV[++i]);
    else if (_wcsicmp(argV[i], L"--popup") == 0 && i + 1 < argC) g_shotPopupUid = _wtoi(argV[++i]);
        }
        if (argV) LocalFree(argV);
        if (!IsUserPage(g_page)) g_page = 5;
        if (!shotPath.empty()) {
            OffscreenShot(shotPath);
            return 0;
        }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(32512));
    RegisterClassExW(&wc);

    int sx = GetSystemMetrics(SM_CXSCREEN), sy = GetSystemMetrics(SM_CYSCREEN);
    // A regular overlapped top-level window (custom-painted borderless client)
    // so the shell/DWM recognises it as a normal app window: minimize/close
    // and maximize/restore can use their native animations, and maximize fills
    // the work area instead of the whole screen.
    g_hwnd = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_LAYERED, kClass, L"MacLockScreenSetting", WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX, 0, 0, 100, 100, nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) return 1;
    SetTimer(g_hwnd, 1338, 1000, nullptr);
    g_scale = GetDpiForWindow(g_hwnd) / 96.0f;
    int w = (int)lround(kWinW * g_scale), h = (int)lround(kWinH * g_scale);
    int x = (sx - w) / 2, y = (sy - h) / 2;
    SetWindowPos(g_hwnd, nullptr, x < 0 ? 0 : x, y < 0 ? 0 : y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    // Corners are part of the per-pixel layered surface painted by the app: tell DWM
    // not to add its own corner rounding/frame, otherwise a second outline appears.
    DWORD corner = 1; // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(g_hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));
    DWORD noBorder = 0xFFFFFFFEu; // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(g_hwnd, 34 /*DWMWA_BORDER_COLOR*/, &noBorder, sizeof(noBorder));
    BOOL dark = FALSE;
    DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));

    // Thumbnail preloading is independent of the visible pane: start it before the
    // first frame, so the grid is already warm when the wallpaper page is opened.
    if (g_cfg.bg_mode == L"we") {
        LoadWeWallpapers();
        PreloadWeThumbnails();
    }

    // Capture the monitor underneath without capturing this window itself.  Exclusive
    // layered alpha cannot blur the desktop, so the captured real pixels feed the material.
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    // Glisse/WebView2 controls are disabled; the settings pane uses ordinary native controls.

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
