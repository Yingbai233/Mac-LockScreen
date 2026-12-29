// Mac-LockScreen – lock screen host.
//   MacLockScreen.exe                       preview mode (window on the normal desktop, fake verdict)
//   MacLockScreen.exe --cp [--user <name>]  lock screen mode, launched by the credential provider
//                                           (cp_probe\MacLockScreenCP.dll) inside Winlogon.
//                                           Talks to the CP over the fixed pipe \\.\pipe\PhigrOSCP_UI using the
//                                           PHIGR JSON protocol ported from PhigrOSLock:
//                                             host -> CP : PHIGR {"type":"host-ready"}  | PHIGR {"type":"submit","password":"..."} | BYENATIVE
//                                             CP -> host : VERDICT accept | VERDICT wrong
#include <windows.h>
#include <imm.h>
#include <wtsapi32.h>
#include <shlobj.h>
#include <sddl.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <mfapi.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <string>
#include <vector>
#include "host/host_window.h"
#include "host/video_bg.h"
#include "host/scene_bg.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/util.h"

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

static HINSTANCE g_hInst = nullptr;
static bool g_cpMode = false;
bool g_bootStatic = false;           // first boot / first logon: static native HD still only
ULONGLONG g_loginReadyTick = 0;      // when the real shell desktop became ready (progress may finish)
static ULONGLONG g_desktopReadyCandidate = 0;
static std::wstring g_userArg;
static const wchar_t* kPipeName = L"\\\\.\\pipe\\PhigrOSCP_UI";
static const wchar_t* kLoginPendingEvent = L"Local\\MacLockScreen_LoginPending";
static const wchar_t* kBootGuardFlag = L"C:\\ProgramData\\MacLockScreen\\boot_guard.done";
static HANDLE g_loginPendingEvent = nullptr;

// --- temporary lock-entry frame trace (remove after diagnosis) ---
static ULONGLONG g_traceT0 = 0;
static void LockTrace(const wchar_t* fmt, ...) {
    if (g_traceT0 == 0 || GetTickCount64() - g_traceT0 > 8000) return;
    wchar_t buf[400];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    char line[1200];
    int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, line, sizeof(line), nullptr, nullptr);
    if (n <= 1) return;
    HANDLE h = CreateFileW(L"C:\\ProgramData\\MacLockScreen\\locktrace.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) { DWORD wr = 0; WriteFile(h, line, (DWORD)(n - 1), &wr, nullptr); CloseHandle(h); }
}

static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_pipeCs;
static HANDLE g_pipeWriteEvent = nullptr;
static std::atomic<bool> g_pipeConnected{false};
static HHOOK g_kbHook = nullptr;
static std::vector<LockWindow*> g_windows;
static std::vector<HWND> g_backdropHwnds; // pure black covers for the non-primary monitors (lock screen stays on the primary only)
static HWND g_primaryHwnd = nullptr;
static ULONGLONG g_previewVerdictWhen = 0;
static bool g_previewVerdictPending = false;
static bool g_shuttingDown = false;
static HWND g_lastForeground = nullptr;
static ULONGLONG g_lastDesktopCheck = 0;
static std::wstring g_cfgPathUsed;   // the --config path this process loaded: saves go back HERE, never to the default when previewing

// ---- slow poll (1 Hz): keeps the background in sync with Wallpaper Engine / the config file
static ULONGLONG g_lastBgPoll = 0;
static bool g_cfgSeenInit = false;
static FILETIME g_cfgSeenTime{};
static void PollWallpaperAndConfig(ULONGLONG now) {
    if (now - g_lastBgPoll < 1000) return;
    g_lastBgPoll = now;
    // A hidden warm host is only a preloaded UI for the *next* lock. If config.ini changes while it
    // is hidden (settings window -> Save), leave so the guard service spawns a fresh warm host
    // that loads the new config / wallpaper. A visible lock UI never does this.
    if (g_cpMode && !g_state.shownTick && !g_state.accepted) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(GetConfigPath().c_str(), GetFileExInfoStandard, &fad)) {
            if (!g_cfgSeenInit) {
                g_cfgSeenInit = true;
                g_cfgSeenTime = fad.ftLastWriteTime;
            } else if (CompareFileTime(&fad.ftLastWriteTime, &g_cfgSeenTime) != 0) {
                LogLine(L"config.ini changed while warm host hidden -> exit so the guard respawns it");
                ExitProcess(0);
            }
        }
    }
    // Wallpaper Engine selection changed (or chosen wallpaper removed) -> reload the background in place.
    for (auto* lw : g_windows) {
        if (!lw->hwnd) continue;
        if (g_cfg.bg_mode != L"we" && g_cfg.bg_mode != L"image") continue;
        std::wstring curV = g_cfg.bg_mode == L"we" ? ResolveBackgroundVideo(lw->monIndex) : L"";
        std::wstring curS = g_cfg.bg_mode == L"we" ? ResolveBackgroundSceneDir(lw->monIndex) : L"";
        std::wstring cur = curV.empty() ? (curS.empty() ? ResolveBackgroundImage(lw->monIndex, lw->w, lw->h) : curS) : curV;
        if (!cur.empty() && cur != lw->bgPath) {
            LogLine(L"wallpaper changed -> reload: %s", cur.c_str());
            lw->ReloadBackground();
            lw->lastSig.clear();
        }
    }
}
static bool g_pipeGone = false;
static bool g_warmMode = false;   // --warm: preloaded instance living (hidden) on the Winlogon desktop until the CP claims it
static bool g_hostShown = false;  // our windows are actually visible to the user

// ------------------------------------------------------------------ helpers

static bool InRect(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

static std::wstring DirOfPath(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"" : path.substr(0, pos);
}

static std::wstring NormalizeSlashes(std::wstring s) {
    for (auto& c : s)
        if (c == L'/') c = L'\\';
    return s;
}

static bool IsSystemToken() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    BYTE buf[512];
    DWORD ret = 0;
    bool isSystem = false;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &ret)) {
        LPWSTR sid = nullptr;
        if (ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &sid)) {
            isSystem = wcscmp(sid, L"S-1-5-18") == 0;
            LocalFree(sid);
        }
    }
    CloseHandle(tok);
    return isSystem;
}

static std::wstring UserSidString(const std::wstring& user) {
    DWORD cbSid = 0, cbDom = 0;
    SID_NAME_USE use;
    LookupAccountNameW(nullptr, user.c_str(), nullptr, &cbSid, nullptr, &cbDom, &use);
    if (cbSid == 0) return L"";
    std::vector<BYTE> sidBuf(cbSid);
    std::vector<wchar_t> domBuf(cbDom + 1);
    if (!LookupAccountNameW(nullptr, user.c_str(), sidBuf.data(), &cbSid, domBuf.data(), &cbDom, &use)) return L"";
    LPWSTR s = nullptr;
    if (!ConvertSidToStringSidW((PSID)sidBuf.data(), &s)) return L"";
    std::wstring r = s;
    LocalFree(s);
    return r;
}

// Reads a registry string (REG_SZ / REG_EXPAND_SZ) from an open key.
static std::wstring RegReadStr(HKEY key, const wchar_t* name) {
    DWORD type = 0, cb = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS) return L"";
    if (type != REG_SZ && type != REG_EXPAND_SZ) return L"";
    std::vector<wchar_t> buf(cb / 2 + 2, 0);
    if (RegQueryValueExW(key, name, nullptr, &type, (LPBYTE)buf.data(), &cb) != ERROR_SUCCESS) return L"";
    std::wstring v = buf.data();
    if (type == REG_EXPAND_SZ) v = ExpandEnv(v);
    return v;
}

// Opens the interactive user's key under HKCU (when we run as that user) or HKEY_USERS\<sid> (when SYSTEM).
static bool OpenUserKey(const std::wstring& subKey, REGSAM sam, HKEY* out) {
    *out = nullptr;
    if (!IsSystemToken()) {
        if (RegOpenKeyExW(HKEY_CURRENT_USER, subKey.c_str(), 0, sam, out) == ERROR_SUCCESS) return true;
    }
    std::wstring sid = UserSidString(g_displayUser);
    if (!sid.empty()) {
        std::wstring p = L"" + sid + L"\\" + subKey;
        if (RegOpenKeyExW(HKEY_USERS, p.c_str(), 0, sam, out) == ERROR_SUCCESS) return true;
    }
    if (RegOpenKeyExW(HKEY_CURRENT_USER, subKey.c_str(), 0, sam, out) == ERROR_SUCCESS) return true;
    return false;
}

static std::wstring QuerySessionUserName() {
    DWORD sess = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sess);
    LPWSTR buf = nullptr;
    DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sess, WTSUserName, &buf, &bytes) && buf) {
        std::wstring n = buf;
        WTSFreeMemory(buf);
        if (!n.empty() && _wcsicmp(n.c_str(), L"SYSTEM") != 0) return n;
    }
    return GetLocalUserName();
}

static std::wstring FindAccountPicture(const std::wstring& sid) {
    if (sid.empty()) return L"";
    std::wstring key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AccountPicture\\Users\\" + sid;
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) return L"";
    std::wstring best;
    int bestScore = -1;
    for (DWORD i = 0;; ++i) {
        wchar_t name[256];
        DWORD cch = 256;
        LONG r = RegEnumValueW(k, i, name, &cch, nullptr, nullptr, nullptr, nullptr);
        if (r != ERROR_SUCCESS) break;
        if (wcsncmp(name, L"Image", 5) != 0) continue;
        std::wstring v = RegReadStr(k, name);
        if (v.empty() || !FileExists(v)) continue;
        std::wstring lower = ToLower(v);
        if (lower.find(L"user account pictures\\user.") != std::wstring::npos) continue;
        if (lower.find(L"user account pictures\\guest.") != std::wstring::npos) continue;
        int score = _wtoi(name + 5);
        if (score > bestScore) {
            bestScore = score;
            best = v;
        }
    }
    RegCloseKey(k);
    return best;
}

static std::wstring ResolveAvatarPath() {
    // config override: [general] avatar=...
    if (!g_cfg.avatar.empty()) {
        std::wstring a = g_cfg.avatar;
        if (FileExists(a)) return a;
        std::wstring rel = PathJoin(GetExeDir(), a);
        if (FileExists(rel)) return rel;
    }
    return FindAccountPicture(UserSidString(g_displayUser));
}

// ------------------------------------------------------------------ backgrounds

static std::wstring GetSystemWallpaperPath() {
    HKEY k = nullptr;
    if (OpenUserKey(L"Control Panel\\Desktop", KEY_READ, &k)) {
        std::wstring p = RegReadStr(k, L"WallPaper");
        RegCloseKey(k);
        if (!p.empty() && FileExists(p)) return p;
    }
    if (OpenUserKey(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers", KEY_READ, &k)) {
        std::wstring p = RegReadStr(k, L"CurrentWallpaperPath");
        RegCloseKey(k);
        if (!p.empty() && FileExists(p)) return p;
    }
    std::wstring sid = UserSidString(g_displayUser);
    if (!sid.empty()) {
        std::wstring pl = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ProfileList\\" + sid;
        HKEY pk = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, pl.c_str(), 0, KEY_READ, &pk) == ERROR_SUCCESS) {
            std::wstring prof = RegReadStr(pk, L"ProfileImagePath");
            RegCloseKey(pk);
            if (!prof.empty()) {
                std::wstring t = PathJoin(prof, L"AppData\\Roaming\\Microsoft\\Windows\\Themes\\TranscodedWallpaper");
                if (FileExists(t)) return t;
                std::wstring t2 = PathJoin(prof, L"AppData\\Roaming\\Microsoft\\Windows\\Themes\\CachedFiles\\CachedImage_1920_1080_POS4.jpg");
                if (FileExists(t2)) return t2;
            }
        }
    }
    return L"";
}

// Windows may hand us a single bitmap that covers the whole virtual desktop (Wallpaper Engine's
// multi-monitor composite, for example). The host only draws on the primary display, so crop that
// display's region out of the source bitmap before the regular cover-fit loader sees it.
static std::wstring PrimaryRegionOfSystemWallpaper(const std::wstring& src) {
    if (src.empty() || !g_wic.f) return src;
    RECT primary{};
    if (!GetPrimaryMonitorRect(&primary)) return src;
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const int pw = primary.right - primary.left, ph = primary.bottom - primary.top;
    if (vw <= 0 || vh <= 0 || pw <= 0 || ph <= 0) return src;
    if (pw >= vw && ph >= vh) return src;   // already a single-display desktop

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(g_wic.f->CreateDecoderFromFilename(src.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnLoad, &dec))) return src;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return src;
    UINT sw = 0, sh = 0;
    if (FAILED(frame->GetSize(&sw, &sh)) || !sw || !sh) return src;
    // Only a virtual-desktop-shaped source is a multi-monitor composite. A normal single-screen
    // wallpaper with a different aspect ratio must be passed through untouched.
    const double srcAspect = (double)sw / (double)sh, virtualAspect = (double)vw / (double)vh;
    if (std::fabs(srcAspect - virtualAspect) > virtualAspect * 0.012) return src;

    const int dx = primary.left - vx, dy = primary.top - vy;
    const int x0 = (int)llround((double)dx * sw / vw);
    const int y0 = (int)llround((double)dy * sh / vh);
    const int x1 = (int)llround((double)(dx + pw) * sw / vw);
    const int y1 = (int)llround((double)(dy + ph) * sh / vh);
    WICRect crop{ x0, y0, x1 - x0, y1 - y0 };
    if (crop.Width <= 0 || crop.Height <= 0 || crop.Width >= (int)sw || crop.Height >= (int)sh) return src;

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fad)) return src;
    unsigned long long h = 1469598103934665603ull;
    auto mix = [&h](const wchar_t* text) {
        while (*text) { h ^= (unsigned short)*text++; h *= 1099511628211ull; }
    };
    auto mixNum = [&h](unsigned long long v) { for (int i = 0; i < 8; ++i) { h ^= (v >> (i * 8)) & 0xff; h *= 1099511628211ull; } };
    mix(src.c_str());
    mixNum(((unsigned long long)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime);
    mixNum(((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow);
    mixNum(((unsigned long long)sw << 32) | sh);
    mixNum(((unsigned long long)(unsigned int)crop.X << 48) | ((unsigned long long)(unsigned int)crop.Y << 32) |
           ((unsigned long long)(unsigned int)crop.Width << 16) | (unsigned int)crop.Height);
    wchar_t hx[24]{};
    swprintf_s(hx, L"%016llX", h);
    wchar_t pd[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    std::wstring dir = std::wstring(n && n < MAX_PATH ? pd : L"C:\\ProgramData") + L"\\MacLockScreen\\cache\\system-primary";
    CreateDirRecursive(dir);
    std::wstring out = dir + L"\\primary_" + hx + L".png";
    if (FileExists(out)) return out;

    Microsoft::WRL::ComPtr<IWICBitmapClipper> clip;
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(g_wic.f->CreateBitmapClipper(&clip)) || FAILED(clip->Initialize(frame.Get(), &crop)) ||
        FAILED(g_wic.f->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(clip.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
        LogLine(L"system wallpaper: primary crop decode failed -> original");
        return src;
    }
    std::wstring tmp = out + L".tmp";
    DeleteFileW(tmp.c_str());
    Microsoft::WRL::ComPtr<IWICStream> stream;
    Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
    Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> ef;
    WICPixelFormatGUID pngFormat = GUID_WICPixelFormat32bppBGRA;
    bool ok = SUCCEEDED(g_wic.f->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(tmp.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(g_wic.f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
              SUCCEEDED(enc->CreateNewFrame(&ef, nullptr)) && SUCCEEDED(ef->Initialize(nullptr)) &&
              SUCCEEDED(ef->SetSize(crop.Width, crop.Height)) && SUCCEEDED(ef->SetPixelFormat(&pngFormat)) &&
              SUCCEEDED(ef->WriteSource(conv.Get(), nullptr)) && SUCCEEDED(ef->Commit()) && SUCCEEDED(enc->Commit());
    ef.Reset(); enc.Reset(); stream.Reset();
    if (!ok || !MoveFileExW(tmp.c_str(), out.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        LogLine(L"system wallpaper: primary crop save failed -> original");
        return src;
    }
    LogLine(L"system wallpaper: virtual %dx%d source %ux%u -> primary crop %dx%d at %d,%d (%s)", vw, vh, sw, sh,
            crop.Width, crop.Height, crop.X, crop.Y, out.c_str());
    return out;
}

static std::wstring FindWeDir() {
    auto normDir = [](const std::wstring& p) {
        if (p.empty()) return p;
        std::wstring lower = ToLower(p);
        if (lower.size() > 4 && lower.substr(lower.size() - 4) == L".exe") return DirOfPath(p);
        return p;
    };
    if (!g_cfg.we_dir.empty()) {
        std::wstring d = normDir(g_cfg.we_dir);
        if (FileExists(PathJoin(d, L"config.json"))) return d;
    }
    // registry: HKCU\Software\WallpaperEngine installPath (or HKU\<sid>)
    HKEY k = nullptr;
    if (OpenUserKey(L"Software\\WallpaperEngine", KEY_READ, &k)) {
        std::wstring ip = normDir(RegReadStr(k, L"installPath"));
        RegCloseKey(k);
        if (!ip.empty() && FileExists(PathJoin(ip, L"config.json"))) return ip;
    }
    // running process: wallpaper64.exe / wallpaper32.exe / wallpaper.exe
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                std::wstring nm = ToLower(pe.szExeFile);
                if (nm == L"wallpaper64.exe" || nm == L"wallpaper32.exe" || nm == L"wallpaper.exe") {
                    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                    if (hp) {
                        wchar_t path[MAX_PATH * 2];
                        DWORD n = MAX_PATH * 2;
                        if (QueryFullProcessImageNameW(hp, 0, path, &n)) {
                            std::wstring d = DirOfPath(path);
                            if (FileExists(PathJoin(d, L"config.json"))) {
                                CloseHandle(hp);
                                CloseHandle(snap);
                                return d;
                            }
                        }
                        CloseHandle(hp);
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    // Steam locations
    std::vector<std::wstring> cands;
    if (OpenUserKey(L"Software\\Valve\\Steam", KEY_READ, &k)) {
        std::wstring sp = RegReadStr(k, L"SteamPath");
        RegCloseKey(k);
        if (!sp.empty()) cands.push_back(PathJoin(sp, L"steamapps\\common\\wallpaper_engine"));
    }
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        std::wstring ip = RegReadStr(hk, L"InstallPath");
        RegCloseKey(hk);
        if (!ip.empty()) cands.push_back(PathJoin(ip, L"steamapps\\common\\wallpaper_engine"));
    }
    cands.push_back(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\wallpaper_engine");
    cands.push_back(L"D:\\Steam\\steamapps\\common\\wallpaper_engine");
    for (auto& c : cands)
        if (FileExists(PathJoin(c, L"config.json"))) return c;
    return L"";
}

// Wallpaper Engine's preview.jpg is often a small square crop, which looks badly zoomed when used as a
// 16:9 lock screen background. Web / scene wallpapers usually ship the real full-resolution background
// next to it (e.g. "background_*.png"), so prefer the biggest landscape image in the wallpaper folder.
static std::wstring FindWeBetterAsset(const std::wstring& dir) {
    static const wchar_t* kExts[] = {L"png", L"jpg", L"jpeg", L"webp", L"bmp"};
    std::wstring best;
    UINT bestW = 0, bestH = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return best;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName;
        std::wstring lower = ToLower(name);
        if (lower.rfind(L"preview", 0) == 0) continue;
        bool isImage = false;
        for (auto* ex : kExts) {
            size_t l = wcslen(ex);
            if (lower.size() > l + 1 && lower[lower.size() - l - 1] == L'.' && lower.compare(lower.size() - l, l, ex) == 0) {
                isImage = true;
                break;
            }
        }
        if (!isImage) continue;
        UINT w = 0, h2 = 0;
        std::wstring full = PathJoin(dir, name);
        if (!g_wic.GetSize(full, &w, &h2)) continue;
        if (w >= 1280 && h2 > 0 && (double)w / (double)h2 >= 1.5) {
            if ((unsigned long long)w * h2 > (unsigned long long)bestW * bestH) {
                best = full;
                bestW = w;
                bestH = h2;
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}

// Reads config.json of Wallpaper Engine and returns the wallpaper file selected for a monitor.
static std::wstring WeSelectedFile(const std::wstring& weDir, int monIndex) {
    std::wstring text;
    if (!TextFileReadW(PathJoin(weDir, L"config.json"), text)) return L"";
    size_t p = text.find(L"\"wallpaperconfig\"");
    if (p == std::wstring::npos) return L"";
    size_t s = text.find(L"\"selectedwallpapers\"", p);
    if (s == std::wstring::npos) return L"";
    wchar_t key[32];
    swprintf_s(key, L"\"Monitor%d\"", monIndex);
    size_t m = text.find(key, s);
    if (m == std::wstring::npos) return L"";
    size_t f = text.find(L"\"file\"", m);
    if (f == std::wstring::npos) return L"";
    size_t colon = text.find(L':', f);
    if (colon == std::wstring::npos) return L"";
    size_t q1 = text.find(L'"', colon + 1);
    if (q1 == std::wstring::npos) return L"";
    size_t q2 = text.find(L'"', q1 + 1);
    if (q2 == std::wstring::npos) return L"";
    std::wstring file = NormalizeSlashes(text.substr(q1 + 1, q2 - q1 - 1));
    if (file.size() > 2 && file[1] == L':') {
        // absolute path
    } else {
        file = PathJoin(weDir, file);
    }
    return file;
}

static bool IsVideoFile(const std::wstring& path) {
    std::wstring lower = ToLower(path);
    static const wchar_t* kExts[] = {L".mp4", L".webm", L".mov", L".avi", L".mkv", L".m4v", L".wmv"};
    for (auto* ex : kExts) {
        size_t l = wcslen(ex);
        if (lower.size() > l && lower.compare(lower.size() - l, l, ex) == 0) return true;
    }
    return false;
}

// Minimal JSON string lookup: finds "key" : "value" (escaped quotes handled) and returns value.
static std::wstring JsonGetString(const std::wstring& text, const wchar_t* key) {
    std::wstring k = std::wstring(L"\"") + key + L"\"";
    size_t p = text.find(k);
    while (p != std::wstring::npos) {
        size_t c = text.find(L':', p + k.size());
        if (c == std::wstring::npos) return L"";
        size_t q = c + 1;
        while (q < text.size() && (text[q] == L' ' || text[q] == L'\t' || text[q] == L'\r' || text[q] == L'\n')) ++q;
        // only accept a string value (and don't run past the next structural character)
        if (q < text.size() && text[q] == L'"') {
            std::wstring out;
            for (size_t i = q + 1; i < text.size(); ++i) {
                wchar_t ch = text[i];
                if (ch == L'\\' && i + 1 < text.size()) {
                    wchar_t nx = text[i + 1];
                    if (nx == L'"' || nx == L'\\' || nx == L'/') { out += nx; ++i; continue; }
                    if (nx == L'n') { out += L'\n'; ++i; continue; }
                    if (nx == L'r') { out += L'\r'; ++i; continue; }
                    if (nx == L't') { out += L'\t'; ++i; continue; }
                }
                if (ch == L'"') return out;
                out += ch;
            }
            return L"";
        }
        p = text.find(k, p + k.size());
    }
    return L"";
}

// Finds the video file of a Wallpaper Engine wallpaper folder (project.json type == video, or a video
// file shipped next to it). Returns "" when the wallpaper is not a video.
static std::wstring FindWeVideoAsset(const std::wstring& dir) {
    std::wstring text;
    if (TextFileReadW(PathJoin(dir, L"project.json"), text)) {
        std::wstring type = ToLower(JsonGetString(text, L"type"));
        std::wstring file = JsonGetString(text, L"file");
        if (type == L"video" || IsVideoFile(file)) {
            std::wstring p = PathJoin(dir, NormalizeSlashes(file));
            if (IsVideoFile(p) && FileExists(p)) return p;
        }
    }
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring f = PathJoin(dir, fd.cFileName);
            if (IsVideoFile(f)) {
                FindClose(h);
                return f;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return L"";
}

// Still image for a Wallpaper Engine wallpaper folder (bigger landscape asset first, then preview.*).
static std::wstring WeStillImageInDir(const std::wstring& dir) {
    std::wstring better = FindWeBetterAsset(dir);
    if (!better.empty()) return better;
    static const wchar_t* kPreview[] = {L"preview.jpg", L"preview.png", L"preview.webp", L"preview.jpeg", L"preview.gif"};
    for (auto* n : kPreview) {
        std::wstring pv = PathJoin(dir, n);
        if (FileExists(pv)) return pv;
    }
    return L"";
}

// Video wallpaper path for this monitor ("" = not a video wallpaper / not available).
std::wstring ResolveBackgroundVideo(int monIndex) {
    if (g_cfg.bg_mode != L"we") return L"";
    if (!g_cfg.we_item.empty()) {
        std::wstring itemDir = NormalizeSlashes(g_cfg.we_item);
        if (FileExists(itemDir)) itemDir = DirOfPath(itemDir);
        if (DirExists(itemDir)) return FindWeVideoAsset(itemDir);
        return L"";
    }
    std::wstring we = FindWeDir();
    if (we.empty()) return L"";
    std::wstring file = WeSelectedFile(we, monIndex);
    if (file.empty()) return L"";
    if (IsVideoFile(file) && FileExists(file)) return file;
    std::wstring dir = DirOfPath(file);
    if (DirExists(dir)) return FindWeVideoAsset(dir);
    return L"";
}

// True when the Wallpaper Engine folder is a "Scene" wallpaper (project.json type == scene and the
// package it needs exists).
static bool IsWeSceneDir(const std::wstring& dir) {
    if (dir.empty() || !DirExists(dir)) return false;
    std::wstring text;
    if (!TextFileReadW(PathJoin(dir, L"project.json"), text)) return false;
    // NOTE: project.json also contains nested "type" fields (general.properties.schemecolor), so the
    // top-level type is the LAST "type" entry, not the first one.
    size_t tp = text.rfind(L"\"type\"");
    std::wstring type = (tp == std::wstring::npos) ? L"" : ToLower(JsonGetString(text.substr(tp), L"type"));
    std::wstring pkg = PathJoin(dir, L"scene.pkg");
    if (type != L"scene" && !FileExists(pkg)) return false;
    std::wstring file = NormalizeSlashes(JsonGetString(text, L"file"));
    // WE scenes keep their package in scene.pkg; "file" (scene.json) is the entry inside the package.
    if (!FileExists(pkg) && !file.empty()) pkg = PathJoin(dir, file);
    return FileExists(pkg);
}

// Scene wallpaper folder for this monitor ("" = not a scene wallpaper).
std::wstring ResolveBackgroundSceneDir(int monIndex) {
    if (g_cfg.bg_mode != L"we") return L"";
    if (!g_cfg.we_item.empty()) {
        std::wstring itemDir = NormalizeSlashes(g_cfg.we_item);
        if (FileExists(itemDir)) itemDir = DirOfPath(itemDir);
        return IsWeSceneDir(itemDir) ? itemDir : L"";
    }
    std::wstring we = FindWeDir();
    if (we.empty()) return L"";
    std::wstring file = WeSelectedFile(we, monIndex);
    if (file.empty()) return L"";
    std::wstring dir = DirOfPath(file);
    if (IsWeSceneDir(dir)) return dir;
    if (DirExists(file) && IsWeSceneDir(file)) return file;
    return L"";
}

std::wstring ResolveBackgroundImage(int monIndex, int, int) {
    if (g_cfg.bg_mode == L"color") return L"";
    if (g_cfg.bg_mode == L"image") {
        if (!g_cfg.image_path.empty() && FileExists(g_cfg.image_path)) return g_cfg.image_path;
    } else if (g_cfg.bg_mode == L"we") {
        // 1) a wallpaper picked by the user in the settings page wins
        if (!g_cfg.we_item.empty()) {
            std::wstring itemDir = g_cfg.we_item;
            if (FileExists(itemDir)) itemDir = DirOfPath(itemDir);
            if (DirExists(itemDir)) {
                std::wstring img = WeStillImageInDir(itemDir);
                if (!img.empty()) return img;
            }
        }
        // 2) otherwise follow the wallpaper currently selected in Wallpaper Engine
        std::wstring dir = FindWeDir();
        if (!dir.empty()) {
            static bool logged = false;
            if (!logged) {
                LogLine(L"WE dir: %s", dir.c_str());
                logged = true;
            }
            std::wstring file = WeSelectedFile(dir, monIndex);
            if (!file.empty()) {
                std::wstring img = WeStillImageInDir(DirOfPath(file));
                if (!img.empty()) return img;
            }
        }
    }
    return PrimaryRegionOfSystemWallpaper(GetSystemWallpaperPath());
}

// ------------------------------------------------------------------ actions

// Overlapped write: the pipe handle was opened with FILE_FLAG_OVERLAPPED, so a pending ReadFile in the
// reader thread never blocks a WriteFile from the UI thread (the synchronous-handle deadlock that bit
// the reference CP on 2026-12-22).
static void PipeSend(const std::string& line) {
    EnterCriticalSection(&g_pipeCs);
    HANDLE p = g_pipe;
    if (p != INVALID_HANDLE_VALUE && g_pipeWriteEvent) {
        OVERLAPPED ov{};
        ov.hEvent = g_pipeWriteEvent;
        ResetEvent(g_pipeWriteEvent);
        DWORD wr = 0;
        BOOL ok = WriteFile(p, line.data(), (DWORD)line.size(), &wr, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            DWORD w = WaitForSingleObject(g_pipeWriteEvent, 1500);
            if (w == WAIT_OBJECT_0) {
                ok = GetOverlappedResult(p, &ov, &wr, FALSE);
            } else {
                CancelIoEx(p, &ov);
                LogLine(L"pipe write timeout");
                ok = FALSE;
            }
        }
        if (!ok || wr != line.size()) LogLine(L"pipe write failed (ok=%d wr=%lu/%zu)", (int)ok, wr, line.size());
    } else {
        LogLine(L"pipe write skipped: not connected");
    }
    LeaveCriticalSection(&g_pipeCs);
}

static std::string JsonEscapeUtf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), u.data(), n, nullptr, nullptr);
    std::string out;
    out.reserve(u.size() + 16);
    for (unsigned char c : u) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char b[8];
            sprintf_s(b, "\\u%04x", (unsigned)c);
            out += b;
        } else {
            out += (char)c;
        }
    }
    return out;
}

static void DoAccept(ULONGLONG now) {
    if (g_state.accepted) return;
    g_state.submitting = false;
    g_state.accepted = true;
    g_state.acceptedTick = now;
    g_state.error = false;
    g_state.lockedOut = false;
    g_state.powerMode = 0;
    if (g_cpMode && !g_loginPendingEvent) {
        g_loginPendingEvent = CreateEventW(nullptr, TRUE, FALSE, kLoginPendingEvent);
    }
    if (g_cpMode && g_loginPendingEvent) {
        SetEvent(g_loginPendingEvent);
        LogLine(L"login pending event set (accepted host stays until the real desktop is ready)");
    }
    LogLine(L"accepted");
}

static void StartRevealOverlay();
static void RevealCancel();

// "VERDICT verified": the password passed the CP pre-check; Windows is about to log the user in.
// Start filling the progress bar now (the bar takes 1.25 s; the CP waits 1.5 s before handing the
// credential to Windows). Also arm the desktop reveal overlay on the user's Default desktop.
static void DoVerified(ULONGLONG now) {
    if (g_state.accepted) return;
    g_loginReadyTick = 0;
    g_desktopReadyCandidate = 0;
    g_state.verified = true;
    g_state.verifiedTick = now;
    g_state.error = false;
    g_state.lockedOut = false;
    g_state.powerMode = 0;
    LogLine(L"verified -> progress bar filling");
    StartRevealOverlay();
}

void ActionSubmit() {
    if (g_state.submitting || g_state.accepted || g_state.lockedOut || g_state.password.empty()) return;
    ULONGLONG now = GetTickCount64();
    g_state.submitting = true;
    g_state.submitTick = now;
    g_loginReadyTick = 0;
    g_desktopReadyCandidate = 0;
    g_state.error = false;
    g_state.powerMode = 0;
    if (g_cpMode) {
        LogLine(L"submit (%zu chars)", g_state.password.size());
        PipeSend("PHIGR {\"type\":\"submit\",\"password\":\"" + JsonEscapeUtf8(g_state.password) + "\"}\n");
    } else {
        g_previewVerdictWhen = now + 450;
        g_previewVerdictPending = true;
    }
}

void ActionEscape() {
    if (g_warmMode && !g_hostShown) return; // hidden warm host: never react to Esc while unlocked
    RevealCancel();
    if (g_cpMode) {
        LogLine(L"escape -> native");
        PipeSend("BYENATIVE\n");
    }
    ExitProcess(0);
}

// Low-level keyboard hook (installed only in --cp mode): even if our topmost window somehow lost
// focus, Esc is swallowed and routed to the host so the user always gets back to the native logon UI.
static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (g_hostShown && nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const KBDLLHOOKSTRUCT* kb = (const KBDLLHOOKSTRUCT*)lParam;
        if (kb && kb->vkCode == VK_ESCAPE) {
            if (g_primaryHwnd) PostMessageW(g_primaryHwnd, WM_APP + 20, 0, 0);
            return 1;
        }
    }
    return CallNextHookEx(g_kbHook, nCode, wParam, lParam);
}

static bool EnableShutdownPrivilege() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    if (!LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid)) {
        CloseHandle(tok);
        return false;
    }
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    DWORD e = GetLastError();
    CloseHandle(tok);
    return e == ERROR_SUCCESS;
}

void ActionPower(int mode) {
    if (g_preview) {
        LogLine(L"power action (preview only, ignored) mode=%d", mode);
        return;
    }
    EnableShutdownPrivilege();
    UINT flags = EWX_FORCEIFHUNG | (mode == 2 ? EWX_REBOOT : (EWX_SHUTDOWN | EWX_POWEROFF));
    if (!ExitWindowsEx(flags, SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED))
        LogLine(L"ExitWindowsEx failed: %s", FormatWinError(GetLastError()).c_str());
}

void ActionQuit() { ExitProcess(0); }

static void PaintNow() {
    for (auto* lw : g_windows)
        if (lw->hwnd) lw->Paint();
}

static bool FontExists(const wchar_t* fam);
static std::wstring QuerySessionUserName();
static std::wstring ResolveAvatarPath();

// Temporary tuning menu: every parameter edit is applied live and written back to config.ini.
void OnLiveConfigChanged() {
    g_zh = IsZh(g_cfg);
    g_lang = LanguageOf(g_cfg);
    LogEnable(g_cfg.log || g_bootStatic);
    std::wstring fd = FontExists(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
    std::wstring ft = FontExists(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
    if (!g_cfg.clock_font.empty() && FontExists(g_cfg.clock_font.c_str())) fd = g_cfg.clock_font;
    if (!g_cfg.text_font.empty() && FontExists(g_cfg.text_font.c_str())) ft = g_cfg.text_font;
    g_fontDisplay = fd;
    g_fontText = ft;
    g_displayUser = QuerySessionUserName();
    if (!g_userArg.empty()) g_displayUser = g_userArg;
    if (!g_cfg.user.empty()) g_displayUser = g_cfg.user;
    g_avatarPath = ResolveAvatarPath();
    // ---- granular live refresh ------------------------------------------------------------------
    // Editing one knob of the quick-tune panel must only redraw the component that depends on it.
    // Before this, every edit called RebuildFonts() + LoadResources() + ReloadBackground(), which
    // stopped and restarted the WebView2 scene / video decoder (and reloaded the avatar) for each
    // slider click: slow, and the repeated teardown crashed the host. Diff against the snapshot
    // taken after the previous edit and invalidate only the affected caches.
    static Config prev;
    static bool hasPrev = false;
    if (!hasPrev) { prev = g_cfg; hasPrev = true; }
    auto ne = [](const auto& a, const auto& b) { return !(a == b); };
    bool chFont = ne(prev.language, g_cfg.language) || ne(prev.clock_font, g_cfg.clock_font) || ne(prev.text_font, g_cfg.text_font);
    bool chAvatar = ne(prev.show_avatar, g_cfg.show_avatar) || ne(prev.avatar, g_cfg.avatar) || ne(prev.user, g_cfg.user);
    bool chBg = ne(prev.bg_mode, g_cfg.bg_mode) || ne(prev.image_path, g_cfg.image_path) || ne(prev.color, g_cfg.color) ||
                ne(prev.blur, g_cfg.blur) || ne(prev.dim, g_cfg.dim) || ne(prev.we_dynamic, g_cfg.we_dynamic) ||
                ne(prev.we_blur, g_cfg.we_blur) || ne(prev.we_dir, g_cfg.we_dir) || ne(prev.we_item, g_cfg.we_item) ||
                ne(prev.wp_fps, g_cfg.wp_fps) || ne(prev.wp_res, g_cfg.wp_res) || ne(prev.wp_fill, g_cfg.wp_fill);
    bool chGlassMat = ne(prev.glass_blur, g_cfg.glass_blur) || ne(prev.glass_refract, g_cfg.glass_refract) ||
                      ne(prev.glass_bend, g_cfg.glass_bend) || ne(prev.glass_dispersion, g_cfg.glass_dispersion) ||
                      ne(prev.glass_height, g_cfg.glass_height) || ne(prev.glass_edge, g_cfg.glass_edge) ||
                      ne(prev.glass_rim, g_cfg.glass_rim) || ne(prev.glass_tint, g_cfg.glass_tint) ||
                      ne(prev.glass_tint_dark, g_cfg.glass_tint_dark) || ne(prev.glass_lift, g_cfg.glass_lift) ||
                      ne(prev.glass_bias, g_cfg.glass_bias) || ne(prev.glass_dark, g_cfg.glass_dark) ||
                      ne(prev.glass_rim_light, g_cfg.glass_rim_light) || ne(prev.glass_rim_base, g_cfg.glass_rim_base) ||
                      ne(prev.glass_rim_spec, g_cfg.glass_rim_spec) || ne(prev.glass_rim_dark, g_cfg.glass_rim_dark) ||
                      ne(prev.glass_glare, g_cfg.glass_glare) || ne(prev.glass_top, g_cfg.glass_top) ||
                      ne(prev.date_blur, g_cfg.date_blur) || ne(prev.date_white_mask, g_cfg.date_white_mask);
    bool chFgMat = ne(prev.fg_blur, g_cfg.fg_blur) || ne(prev.fg_refract, g_cfg.fg_refract) || ne(prev.fg_bend, g_cfg.fg_bend) ||
                   ne(prev.fg_dispersion, g_cfg.fg_dispersion) || ne(prev.fg_height, g_cfg.fg_height) || ne(prev.fg_rim, g_cfg.fg_rim) ||
                   ne(prev.fg_tint, g_cfg.fg_tint) || ne(prev.fg_tint_dark, g_cfg.fg_tint_dark) || ne(prev.fg_lift, g_cfg.fg_lift) ||
                   ne(prev.fg_bias, g_cfg.fg_bias) || ne(prev.fg_dark, g_cfg.fg_dark) || ne(prev.fg_rim_light, g_cfg.fg_rim_light) ||
                   ne(prev.fg_rim_base, g_cfg.fg_rim_base) || ne(prev.fg_rim_spec, g_cfg.fg_rim_spec) || ne(prev.fg_rim_dark, g_cfg.fg_rim_dark) ||
                   ne(prev.fg_glare, g_cfg.fg_glare) || ne(prev.fg_top, g_cfg.fg_top) ||
        ne(prev.fg_edge, g_cfg.fg_edge) || ne(prev.fgd_dim, g_cfg.fgd_dim) || ne(prev.fgd_rim, g_cfg.fgd_rim) || ne(prev.fgd_rim_soft, g_cfg.fgd_rim_soft) || ne(prev.fgd_rim_sat, g_cfg.fgd_rim_sat);
    bool chClockLayout = ne(prev.language, g_cfg.language) || ne(prev.clock_scale, g_cfg.clock_scale) || ne(prev.clock_glass, g_cfg.clock_glass) ||
                         ne(prev.show_time, g_cfg.show_time) || ne(prev.show_date, g_cfg.show_date) ||
                         ne(prev.time_24h, g_cfg.time_24h) || ne(prev.show_seconds, g_cfg.show_seconds) ||
                         ne(prev.date_format, g_cfg.date_format);
    bool chInk = ne(prev.auto_invert, g_cfg.auto_invert) || ne(prev.theme_clock, g_cfg.theme_clock) || ne(prev.theme_icon, g_cfg.theme_icon) ||
                 ne(prev.theme_field, g_cfg.theme_field) || ne(prev.theme_text, g_cfg.theme_text);
    if (!g_cfg.tune_enabled && g_state.menuOpen) { g_state.menuOpen = false; g_state.menuEdit = -1; }
    for (auto* lw : g_windows) {
        if (!lw->hwnd) continue;
        if (chFont) lw->RebuildFonts();
        if (chBg) {
            lw->LoadResources();        // background really changed -> reload it (and the avatar)
        } else {
            if (chAvatar) lw->LoadAvatar();
            if (chGlassMat || chClockLayout || chInk) {
                // only the glass caches: next Paint re-bakes them on top of the SAME background
                lw->clockGlassKey.clear();
                lw->dateGlassKey.clear();
            }
            if (chFgMat || chInk) {
                lw->fieldGlassKey.clear();
                lw->fieldArrowGlassKey.clear();
            }
        }
        lw->lastSig.clear();
        lw->Paint();
    }
    prev = g_cfg;
    LogLine(L"live config: refreshed (font=%d avatar=%d bg=%d clockGlass=%d fieldGlass=%d)", (int)chFont, (int)chAvatar,
            (int)chBg, (int)(chGlassMat || chClockLayout || chInk), (int)(chFgMat || chInk));
    // Never write a preview/test instance's config (--config x.ini) over the user's real config.ini!
    const std::wstring savePath = g_cfgPathUsed.empty() ? GetConfigPath() : g_cfgPathUsed;
    if (g_cfg.Save(savePath))
        LogLine(L"live config: changed + saved (mode=%s blur=%d dim=%d scale=%.2f glass=%d)", g_cfg.bg_mode.c_str(),
                g_cfg.blur, g_cfg.dim, g_cfg.clock_scale, g_cfg.clock_glass ? 1 : 0);
    else
        LogLine(L"live config: save failed");
}

static int HoverId(LockWindow* lw) {
    if (!lw->primary) return 0;
    float x = lw->mouseX, y = lw->mouseY;
    if (lw->hasSubmitHit && InRect(lw->hitSubmit, x, y)) return 1;
    if (lw->hasTunerHit && InRect(lw->hitTuner, x, y)) return 7;
    if (lw->hasPowerIcon && InRect(lw->hitPower, x, y)) return 6;
    if (lw->hasPowerNormal && InRect(lw->hitShutdown, x, y)) return 2;
    if (lw->hasPowerNormal && InRect(lw->hitRestart, x, y)) return 3;
    if (lw->hasPowerArmed && InRect(lw->hitConfirm, x, y)) return 4;
    if (lw->hasPowerArmed && InRect(lw->hitCancel, x, y)) return 5;
    return 0;
}

static void OnPrimaryClick(LockWindow* lw, float x, float y) {
    ULONGLONG now = GetTickCount64();
    if (g_state.accepted) return;
    if (lw->hasTunerHit && InRect(lw->hitTuner, x, y)) {
        // top-right temporary tuning button: click to toggle the parameter menu
        g_state.menuOpen = !g_state.menuOpen;
        g_state.menuEdit = -1;
        if (g_state.menuOpen) g_state.powerMode = 0;
        PaintNow();
        return;
    }
    if (g_state.menuOpen) {
        if (lw->TunerClick(x, y)) PaintNow();
        return;
    }
    if (g_state.powerMode != 0) {
        if (g_state.powerMode == 3) {
            // dropdown menu open: pick an action (it then asks for one confirmation click)
            if (lw->hasPowerNormal && InRect(lw->hitShutdown, x, y)) {
                g_state.powerMode = 1;
                g_state.powerTick = now;
            } else if (lw->hasPowerNormal && InRect(lw->hitRestart, x, y)) {
                g_state.powerMode = 2;
                g_state.powerTick = now;
            } else {
                g_state.powerMode = 0;
            }
        } else if (InRect(lw->hitCancel, x, y)) {
            g_state.powerMode = 0;
        } else if (InRect(lw->hitConfirm, x, y)) {
            int m = g_state.powerMode;
            g_state.powerMode = 0;
            ActionPower(m);
        } else {
            g_state.powerMode = 0;
        }
        PaintNow();
        return;
    }
    if (g_state.submitting || g_state.lockedOut) return;
    if (lw->hasSubmitHit && InRect(lw->hitSubmit, x, y)) {
        ActionSubmit();
        PaintNow();
        return;
    }
    if (lw->hasPowerIcon && InRect(lw->hitPower, x, y)) {
        g_state.powerMode = 3;   // open the power menu below the top-right icon
        g_state.powerTick = now;
        PaintNow();
        return;
    }
    if (g_state.error) {
        g_state.error = false;
        PaintNow();
    }
}

// ------------------------------------------------------------------ pipe (client side; CP is the server)

static DWORD WINAPI PipeThread(LPVOID) {
    ULONGLONG start = GetTickCount64();
    HANDLE p = INVALID_HANDLE_VALUE;
    while (g_warmMode || GetTickCount64() - start < 15000) {
        p = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (p != INVALID_HANDLE_VALUE) break;
        Sleep(20);
    }
    if (p == INVALID_HANDLE_VALUE) {
        LogLine(L"pipe connect failed: %s", FormatWinError(GetLastError()).c_str());
        if (g_primaryHwnd) PostMessageW(g_primaryHwnd, WM_APP + 9, 0, 0);
        return 0;
    }
    EnterCriticalSection(&g_pipeCs);
    g_pipe = p;
    g_pipeWriteEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_pipeConnected = true;
    LeaveCriticalSection(&g_pipeCs);
    LogLine(L"pipe connected");
    if (g_warmMode) {
        // Preloaded host: tell the CP who we are; it adopts this process and later sends WARM_SHOW.
        wchar_t hello[64];
        swprintf_s(hello, L"WARM_HELLO %lu\n", (unsigned long)GetCurrentProcessId());
        LogLine(L"warm: connected, sending WARM_HELLO");
        PipeSend(WideToUtf8(hello));
    } else {
        // Tell the CP the host is alive (resets its retry counter).
        PipeSend("PHIGR {\"type\":\"host-ready\"}\n");
    }
    HANDLE rdEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::string pending;
    char buf[1024];
    bool closing = false;
    while (!closing) {
        OVERLAPPED ov{};
        ov.hEvent = rdEvent;
        ResetEvent(rdEvent);
        DWORD r = 0;
        BOOL ok = ReadFile(p, buf, sizeof(buf), &r, &ov);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            if (!GetOverlappedResult(p, &ov, &r, TRUE)) break;
        }
        if (r == 0) break;
        pending.append(buf, r);
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            LogLine(L"pipe <- %hs", line.c_str());
            if (line == "VERDICT accept") {
                PostMessageW(g_primaryHwnd, WM_APP + 1, 1, 0);
            } else if (line == "VERDICT verified") {
                PostMessageW(g_primaryHwnd, WM_APP + 1, 2, 0);
            } else if (line == "VERDICT locked") {
                PostMessageW(g_primaryHwnd, WM_APP + 1, 3, 0);
            } else if (line == "VERDICT wrong") {
                PostMessageW(g_primaryHwnd, WM_APP + 1, 0, 0);
            } else if (line == "CLOSE") {
                closing = true;
                break;
            } else if (line.compare(0, 9, "WARM_SHOW") == 0) {
                if (g_primaryHwnd) PostMessageW(g_primaryHwnd, WM_APP + 6, 0, 0);
            }
        }
    }
    CloseHandle(rdEvent);
    LogLine(L"pipe closed");
    if (g_primaryHwnd) PostMessageW(g_primaryHwnd, WM_APP + 2, 0, 0);
    return 0;
}

// ------------------------------------------------------------------ timer

// True while the active input desktop in this session is the Winlogon (logon) desktop.
static bool IsLogonDesktopActive() {
    HDESK h = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!h) return true; // cannot tell: keep waiting
    wchar_t name[128] = {0};
    DWORD need = 0;
    GetUserObjectInformationW(h, UOI_NAME, name, sizeof(name), &need);
    CloseDesktop(h);
    bool logon = (_wcsicmp(name, L"Winlogon") == 0);
    static bool loggedOnce = false;
    if (!logon && !loggedOnce) {
        loggedOnce = true;
        LogLine(L"input desktop is now '%s'", name);
    }
    return logon;
}

// The real shell desktop exists only after explorer.exe has started in this logon session.
// During the first logon Windows can briefly switch to Default and then return to Winlogon
// while the profile / shell is still being prepared; explorer is absent during that interval.
static bool SessionShellReady() {
    DWORD sid = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &sid)) return true;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"explorer.exe") == 0) {
                DWORD es = 0;
                if (ProcessIdToSessionId(pe.th32ProcessID, &es) && es == sid) {
                    found = true;
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// ------------------------------------------------------------------ desktop reveal (fade-in)
//
// When the credential provider reports success Windows switches from the logon desktop back to
// the user's "Default" desktop abruptly, which looks like a flash. While the progress bar is
// filling we therefore place a fully opaque black layered window on the Default desktop (it is not
// visible yet because Default is not the input desktop). The moment Default becomes the input
// desktop the overlay fades out (smoothstep, ~0.45 s) so the desktop appears gradually.
//
// g_revealState: 0 = not started, 1 = overlay shown / waiting, 2 = failed, 3 = fade finished.
static volatile LONG g_revealState = 0;
static volatile LONG g_revealCancel = 0;
static bool g_testReveal = false;

// While the logon desktop is handing over to the user's desktop, the host publishes its latest
// composed frame. The reveal layer on Default mirrors that frame instead of cutting to black.
volatile LONG g_revealCapture = 0;
static SRWLOCK g_revealSnapLock = SRWLOCK_INIT;
static std::vector<BYTE> g_revealSnap;
static int g_revealSnapW = 0, g_revealSnapH = 0;
static volatile LONG g_revealSnapSeq = 0;

void PublishRevealSnapshot(const std::vector<BYTE>& pixels, int w, int h) {
    if (w <= 0 || h <= 0 || pixels.size() < (size_t)w * (size_t)h * 4) return;
    AcquireSRWLockExclusive(&g_revealSnapLock);
    g_revealSnap = pixels;
    g_revealSnapW = w;
    g_revealSnapH = h;
    ReleaseSRWLockExclusive(&g_revealSnapLock);
    InterlockedIncrement(&g_revealSnapSeq);
}

static LRESULT CALLBACK RevealWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI RevealThreadProc(LPVOID) {
    InterlockedExchange(&g_revealCapture, 0);
    HDESK hDesk = OpenDesktopW(L"Default", 0, FALSE,
                               DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP);
    if (!hDesk) {
        LogLine(L"reveal: OpenDesktop(Default) failed: %s", FormatWinError(GetLastError()).c_str());
        InterlockedExchange(&g_revealState, 2);
        return 0;
    }
    if (!SetThreadDesktop(hDesk)) {
        LogLine(L"reveal: SetThreadDesktop failed: %s", FormatWinError(GetLastError()).c_str());
        CloseDesktop(hDesk);
        InterlockedExchange(&g_revealState, 2);
        return 0;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = RevealWndProc;
    wc.hInstance = g_hInst;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"MacLockScreenReveal";
    RegisterClassExW(&wc);
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    HWND hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                                L"MacLockScreenReveal", L"", WS_POPUP, vx, vy, vw, vh, nullptr, nullptr, g_hInst, nullptr);
    if (!hwnd) {
        LogLine(L"reveal: CreateWindowExW failed: %s", FormatWinError(GetLastError()).c_str());
        CloseDesktop(hDesk);
        InterlockedExchange(&g_revealState, 2);
        return 0;
    }
    // A premultiplied 32-bit top-down DIB is the reveal layer's surface. It starts as opaque
    // black (safe fallback), then mirrors the host's real frame as soon as one is published.
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = vw;
    bmi.bmiHeader.biHeight = -vh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screenDC = GetDC(nullptr);
    HBITMAP dib = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screenDC) ReleaseDC(nullptr, screenDC);
    HDC memDC = CreateCompatibleDC(nullptr);
    HGDIOBJ oldBmp = nullptr;
    if (memDC && dib && bits) {
        oldBmp = SelectObject(memDC, dib);
        for (size_t i = 0, n = (size_t)vw * (size_t)vh; i < n; ++i) ((DWORD*)bits)[i] = 0xFF000000u;
    } else {
        LogLine(L"reveal: CreateDIBSection/memDC failed: %s", FormatWinError(GetLastError()).c_str());
        if (memDC) DeleteDC(memDC);
        if (dib) DeleteObject(dib);
        DestroyWindow(hwnd);
        CloseDesktop(hDesk);
        InterlockedExchange(&g_revealState, 2);
        return 0;
    }
    POINT dstPt{vx, vy}, srcPt{0, 0};
    SIZE layerSize{vw, vh};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    if (!UpdateLayeredWindow(hwnd, nullptr, &dstPt, &layerSize, memDC, &srcPt, 0, &blend, ULW_ALPHA))
        LogLine(L"reveal: initial UpdateLayeredWindow failed: %s", FormatWinError(GetLastError()).c_str());
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(hwnd, HWND_TOPMOST, vx, vy, vw, vh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InterlockedExchange(&g_revealState, 1);
    InterlockedExchange(&g_revealCapture, 1);
    LogLine(L"reveal overlay ready (%dx%d at %d,%d), mirroring host frame", vw, vh, vx, vy);

    // The host only renders the primary monitor; other monitors stay black on this layer.
    MONITORINFO pmi{};
    pmi.cbSize = sizeof(pmi);
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &pmi);
    const int primaryOx = pmi.rcMonitor.left - vx;
    const int primaryOy = pmi.rcMonitor.top - vy;

    // Phase 0: wait until the real user desktop is ready (first boot) / is the input desktop (normal unlock).
    // Phase 1: hold the mirrored host frame briefly, then fade the overlay out.
    // The message pump keeps the layered window painted while it is on the (previously inactive) desktop.
    int phase = 0;
    ULONGLONG t0 = 0, tSwitch = 0;
    const float DUR = g_bootStatic ? 0.16f : 0.42f;
    // DWM briefly shows a solid backdrop colour on monitors whose wallpaper has not been composed
    // yet right after the desktop switch. Keep the black overlay fully opaque a bit longer so that
    // this "grey flash" (most visible on secondary monitors) is hidden, then fade to the desktop.
    // First boot: the progress bar must not linger on top of the already visible desktop.
    // The short cross-fade is the only post-ready animation; its duration is not a loading delay.
    // First boot: let the mirrored frame show the final 100% fill while still opaque, then fade.
    const ULONGLONG HOLD_MS = g_bootStatic ? 160 : 420;
    LONG lastSeq = 0;
    int alpha = 255;
    for (;;) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        LONG seq = InterlockedCompareExchange(&g_revealSnapSeq, 0, 0);
        if (seq != lastSeq) {
            AcquireSRWLockShared(&g_revealSnapLock);
            if (seq == InterlockedCompareExchange(&g_revealSnapSeq, 0, 0) &&
                g_revealSnapW > 0 && g_revealSnapH > 0 &&
                g_revealSnap.size() >= (size_t)g_revealSnapW * (size_t)g_revealSnapH * 4) {
                const int sw = g_revealSnapW, sh = g_revealSnapH;
                for (int y = 0; y < sh; ++y) {
                    const int dy = primaryOy + y;
                    if (dy < 0 || dy >= vh) continue;
                    const int x0 = primaryOx < 0 ? 0 : primaryOx;
                    const int x1 = primaryOx + sw > vw ? vw : primaryOx + sw;
                    if (x1 <= x0) continue;
                    const BYTE* srcRow = g_revealSnap.data() + (size_t)y * (size_t)sw * 4 + (size_t)(x0 - primaryOx) * 4;
                    BYTE* dstRow = (BYTE*)bits + ((size_t)dy * (size_t)vw + (size_t)x0) * 4;
                    memcpy(dstRow, srcRow, (size_t)(x1 - x0) * 4);
                    for (int x = x0; x < x1; ++x) dstRow[(size_t)(x - x0) * 4 + 3] = 255;
                }
                lastSeq = seq;
                blend.SourceConstantAlpha = (BYTE)alpha;
                UpdateLayeredWindow(hwnd, nullptr, &dstPt, &layerSize, memDC, &srcPt, 0, &blend, ULW_ALPHA);
            }
            ReleaseSRWLockShared(&g_revealSnapLock);
        }
        if (phase == 0 && g_bootStatic) {
            // On the first logon Windows may briefly paint its own welcome/loading page above every
            // normal topmost window. Keep this cover above it while it is opaque; it only mirrors
            // our already rendered lock frame and never takes focus or input.
            static ULONGLONG lastRaise = 0;
            ULONGLONG nnow = GetTickCount64();
            if (nnow - lastRaise >= 16) {
                lastRaise = nnow;
                SetWindowPos(hwnd, HWND_TOPMOST, vx, vy, vw, vh,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
        if (phase == 0) {
            if (InterlockedCompareExchange(&g_revealCancel, 0, 0) != 0) {
                LogLine(L"reveal cancelled");
                break;
            }
            if (!g_bootStatic ? !IsLogonDesktopActive() : (g_loginReadyTick != 0)) {
                phase = 1;
                tSwitch = GetTickCount64();
                LogLine(L"reveal: desktop ready, holding opaque for %llums before smooth fade (%llums)", (unsigned long long)HOLD_MS, (unsigned long long)(DUR * 1000.0f));
            }
        } else if (phase == 1) {
            if (GetTickCount64() - tSwitch >= HOLD_MS) {
                phase = 2;
                t0 = GetTickCount64();
                // Normal unlock freezes the mirrored frame for its long cross-fade. First boot keeps
                // mirroring until the fade ends, so the last final-fill frame can never be missed.
                if (!g_bootStatic) InterlockedExchange(&g_revealCapture, 0);
                LogLine(L"reveal: fading from host frame to desktop (held %llums)", (unsigned long long)(t0 - tSwitch));
            }
        } else {
            float t = (float)(GetTickCount64() - t0) / 1000.0f / DUR;
            if (t > 1.0f) t = 1.0f;
            float e = t * t * (3.0f - 2.0f * t);
            alpha = (int)(255.0f * (1.0f - e));
            if (alpha < 0) alpha = 0;
            blend.SourceConstantAlpha = (BYTE)alpha;
            UpdateLayeredWindow(hwnd, nullptr, &dstPt, &layerSize, memDC, &srcPt, 0, &blend, ULW_ALPHA);
            if (t >= 1.0f) break;
        }
        Sleep(8);
    }
    InterlockedExchange(&g_revealCapture, 0);
    if (oldBmp) SelectObject(memDC, oldBmp);
    DeleteDC(memDC);
    DeleteObject(dib);
    DestroyWindow(hwnd);
    CloseDesktop(hDesk);
    InterlockedExchange(&g_revealState, 3);
    LogLine(L"reveal: fade done (%llums)", (unsigned long long)(GetTickCount64() - t0));
    return 0;
}

static void StartRevealOverlay() {
    if (!g_cpMode && !g_testReveal) return;
    if (InterlockedCompareExchange(&g_revealState, 0, 0) != 0) return;
    InterlockedExchange(&g_revealState, -1);
    InterlockedExchange(&g_revealCancel, 0);
    InterlockedExchange(&g_revealCapture, 0);
    AcquireSRWLockExclusive(&g_revealSnapLock);
    g_revealSnap.clear();
    g_revealSnapW = 0;
    g_revealSnapH = 0;
    InterlockedExchange(&g_revealSnapSeq, 0);
    ReleaseSRWLockExclusive(&g_revealSnapLock);
    HANDLE h = CreateThread(nullptr, 0, RevealThreadProc, nullptr, 0, nullptr);
    if (h) {
        CloseHandle(h);
    } else {
        LogLine(L"reveal: CreateThread failed: %s", FormatWinError(GetLastError()).c_str());
        InterlockedExchange(&g_revealState, 2);
    }
}

static void RevealCancel() {
    LONG st = InterlockedCompareExchange(&g_revealState, 0, 0);
    if (st == 1 || st == -1) InterlockedExchange(&g_revealCancel, 1);
}

// Dynamic wallpapers (video / Wallpaper Engine Scene) must not keep decoding video or rendering
// the scene while the lock UI is not visible to the user (the warm host waits hidden on the
// Winlogon desktop after unlocking, for the next lock). Once it is claimed and shown (WARM_SHOW)
// the wallpaper resumes where it left off.
static bool g_dynPausedApplied = false;
static void SyncDynamicWallpaperPause() {
    bool wantPaused = !g_hostShown;
    for (auto* lw : g_windows) {
        if (!lw->hwnd) continue;
        if (lw->video && lw->video->FramesShown() > 0) lw->video->SetPaused(wantPaused);
        // The Wallpaper Engine scene is NOT paused while the warm host waits hidden: pausing it and
        // resuming on WARM_SHOW made the first frames after resume blank / stutter (the WebGL canvas
        // is cleared between presents), which showed up as a black flash when locking. Keeping the
        // scene alive means the newest frame is already there the instant the lock UI appears.
        if (lw->scene && lw->scene->FramesShown() > 0) lw->scene->SetPaused(false);
    }
    if (wantPaused != g_dynPausedApplied) {
        g_dynPausedApplied = wantPaused;
        LogLine(L"dynamic wallpaper %s (lock UI %s)", wantPaused ? L"paused" : L"resumed", wantPaused ? L"hidden" : L"visible");
    }
}

// Scene-engine liveness watchdog. WebView2 can silently stop delivering frames: WebGL context lost
// after a GPU reset, renderer process crash, an engine load that never finishes ... Until now the
// host then showed the still preview forever ("scene wallpaper does not move"). Detect the stall
// and recreate the scene engine, with exponential backoff (3 s, 6 s, 12 s ... up to 60 s).
static ULONGLONG g_sceneRetryAt = 0;
static int g_sceneRetryLevel = 0;
static void CheckSceneLiveness(ULONGLONG now) {
    for (auto* lw : g_windows) {
        if (!lw->scene) continue;
        if (!lw->scene->Stalled(now)) { g_sceneRetryLevel = 0; continue; }
        if (now < g_sceneRetryAt) continue;
        bool ok = lw->scene->Restart();
        g_sceneRetryLevel++;
        int shift = g_sceneRetryLevel < 5 ? g_sceneRetryLevel : 5;
        ULONGLONG delay = 3000ull << shift;
        if (delay > 60000) delay = 60000;
        g_sceneRetryAt = GetTickCount64() + delay;
        LogLine(L"scene: watchdog restart %s (attempt %d, no frame for too long; next retry in %llums)",
                ok ? L"started" : L"failed", g_sceneRetryLevel, delay);
    }
}

static void OnTimer() {
    ULONGLONG now = GetTickCount64();
    PollWallpaperAndConfig(now);
    SyncDynamicWallpaperPause();
    CheckSceneLiveness(now);
    // Capture the first real native-resolution frame even while this is a hidden warm host, so
    // the next lock can show a crisp still immediately instead of WE's blurry preview.jpg.
    for (auto* lw : g_windows) {
        if (lw->hwnd) lw->CaptureDynamicSnapshotIfReady();
    }
    if (g_warmMode && !g_hostShown) return;   // hidden preloaded host: do no UI work until the CP claims it
    if (g_testReveal && InterlockedCompareExchange(&g_revealState, 0, 0) == 3) ExitProcess(0);
    if (g_state.accepted) {
        if (g_bootStatic && g_state.verified && !g_loginReadyTick) {
            // First boot only: keep our lock UI above the native welcome/loading page while Windows
            // prepares the profile. OnTimer runs at 16 ms, matching the guard's anti-flash strategy.
            // This changes z-order only; Windows keeps doing the real logon underneath.
            for (auto* lw : g_windows) {
                if (lw->hwnd) SetWindowPos(lw->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
            for (HWND bh : g_backdropHwnds) {
                SetWindowPos(bh, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
        if (!g_cpMode) {
            // preview: show the progress bar briefly, then close
            if (now - g_state.acceptedTick > 1600) {
                LogLine(L"preview progress done -> exit");
                ExitProcess(0);
            }
        } else if (now - g_lastDesktopCheck > 50) {
            g_lastDesktopCheck = now;
            ULONGLONG fillStart = g_state.verified ? g_state.verifiedTick : g_state.acceptedTick;
            if (!g_bootStatic) {
                // Normal lock / unlock: completely independent of shell readiness and progress.
                // The bar already fills in 1.25 s from "verified"; leave as soon as Windows switches.
                if (now - fillStart > 1300 && !IsLogonDesktopActive()) {
                    LogLine(L"input desktop switched after %llums -> wait for reveal fade", (unsigned long long)(now - g_state.acceptedTick));
                    ULONGLONG w0 = GetTickCount64();
                    LONG st = InterlockedCompareExchange(&g_revealState, 0, 0);
                    while (GetTickCount64() - w0 < 2500) {
                        st = InterlockedCompareExchange(&g_revealState, 0, 0);
                        if (st == 0 || st == 2 || st == 3) break;
                        Sleep(5);
                    }
                    LogLine(L"reveal state=%ld waited %llums -> exit", st, (unsigned long long)(GetTickCount64() - w0));
                    ExitProcess(0);
                }
                if (now - g_state.acceptedTick > 180000) {
                    RevealCancel();
                    LogLine(L"accepted timeout -> exit");
                    ExitProcess(0);
                }
            } else {
                // First boot logon only. Progress has no fixed lifetime: it ends when Windows has
                // actually switched to the user's desktop AND the shell (explorer) is present.
                // A transient Default desktop without explorer is not ready; the opaque reveal
                // overlay keeps showing our progress frame during that hand-over.
                if (!g_loginReadyTick) {
                    const bool onLogon = IsLogonDesktopActive();
                    const bool shellReady = !onLogon && SessionShellReady();
                    static int lastBootStage = -1;
                    const int stage = onLogon ? 0 : (shellReady ? 2 : 1);
                    if (stage != lastBootStage) {
                        lastBootStage = stage;
                        LogLine(L"first boot stage=%d (%s) t=%llums", stage,
                                stage == 0 ? L"Winlogon/input logon desktop" :
                                (stage == 1 ? L"Default visible, shell not ready" : L"Default visible, shell ready"),
                                (unsigned long long)(now - g_state.verifiedTick));
                    }
                    if (shellReady) {
                        g_loginReadyTick = now;
                        LogLine(L"first boot: real desktop ready after %llums (verified->ready %llums) -> progress finishing",
                                (unsigned long long)(now - g_state.acceptedTick),
                                (unsigned long long)(now - g_state.verifiedTick));
                    }
                }
                if (g_loginReadyTick && now - g_loginReadyTick >= 180) {
                    LogLine(L"first boot: progress complete after %llums -> wait for reveal fade", (unsigned long long)(now - g_state.acceptedTick));
                    ULONGLONG w0 = GetTickCount64();
                    LONG st = InterlockedCompareExchange(&g_revealState, 0, 0);
                    while (GetTickCount64() - w0 < 1500) {
                        st = InterlockedCompareExchange(&g_revealState, 0, 0);
                        if (st == 0 || st == 2 || st == 3) break;
                        Sleep(5);
                    }
                    LogLine(L"reveal state=%ld waited %llums -> exit", st, (unsigned long long)(GetTickCount64() - w0));
                    ExitProcess(0);
                }
                if (now - g_state.acceptedTick > 600000) {
                    RevealCancel();
                    LogLine(L"accepted timeout -> exit");
                    ExitProcess(0);
                }
            }
        }
        if (g_preview && g_state.submitting && g_previewVerdictPending && now >= g_previewVerdictWhen) {
            g_previewVerdictPending = false;
            DoAccept(now);
        }
        if (g_state.submitting && !g_preview && now - g_state.submitTick > 12000) {
            g_state.submitting = false;
            g_state.verified = false;
            g_state.error = true;
            g_state.errorTick = now;
            g_state.password.clear();
            RevealCancel();
            LogLine(L"submit timeout");
        }
        if (g_state.powerMode != 0 && now - g_state.powerTick > 6000) g_state.powerMode = 0;

        for (auto* lw : g_windows) {
            if (!lw->hwnd) continue;
            if (lw->IsAnimating(now) || lw->Signature(now) != lw->lastSig) lw->Paint();
        }
        return;
    }
    if (g_preview && g_state.submitting && g_previewVerdictPending && now >= g_previewVerdictWhen) {
        g_previewVerdictPending = false;
        DoAccept(now);
    }
    if (g_state.submitting && !g_preview && now - g_state.submitTick > 12000) {
        g_state.submitting = false;
        g_state.verified = false;
        g_state.error = true;
        g_state.errorTick = now;
        g_state.password.clear();
        RevealCancel();
        LogLine(L"submit timeout");
    }
    if (g_state.powerMode != 0 && now - g_state.powerTick > 6000) g_state.powerMode = 0;

    for (auto* lw : g_windows) {
        if (!lw->hwnd) continue;
        ULONGLONG _tp0 = GetTickCount64();
        if (lw->IsAnimating(now) || lw->Signature(now) != lw->lastSig) {
            lw->Paint();
            LockTrace(L"paint(timer) start=+%llu took=%llu", (unsigned long long)(_tp0 - g_traceT0), (unsigned long long)(GetTickCount64() - _tp0));
        }
    }

    // A 16 ms WM_TIMER is only delivered again 16 ms AFTER the previous one was dispatched, and the
    // Paint() above blocks the UI thread for ~10-25 ms - so the host never got past ~25 fps even
    // though the frames were there. If another wallpaper frame arrived while we painted, paint it
    // straight away (bounded to 3 extra rounds so this can never spin).
    for (int extra = 0; extra < 3; ++extra) {
        bool newFrame = false;
        for (auto* lw : g_windows) {
            if (!lw->hwnd) continue;
            unsigned long long seq = lw->video ? lw->video->FrameSeq() : (lw->scene ? lw->scene->FrameSeq() : 0);
            if (seq && seq != lw->lastDynSeq) { newFrame = true; break; }
        }
        if (!newFrame) break;
        now = GetTickCount64();
        for (auto* lw : g_windows) {
            if (!lw->hwnd) continue;
            ULONGLONG _tx0 = GetTickCount64();
            if (lw->IsAnimating(now)) {
                lw->Paint();
                LockTrace(L"paint(extra) start=+%llu took=%llu", (unsigned long long)(_tx0 - g_traceT0), (unsigned long long)(GetTickCount64() - _tx0));
            }
            now = GetTickCount64();
        }
    }

    if (g_cpMode && g_hostShown && !g_state.accepted && (now & 0x3FF) < 16) {
        HWND fg = GetForegroundWindow();
        if (fg != g_primaryHwnd && fg != g_lastForeground && g_primaryHwnd) {
            g_lastForeground = fg;
            LogLine(L"foreground changed (fg=%p), trying to re-focus", fg);
            DWORD tidFg = GetWindowThreadProcessId(fg, nullptr);
            DWORD tid = GetCurrentThreadId();
            if (tidFg) AttachThreadInput(tid, tidFg, TRUE);
            SetForegroundWindow(g_primaryHwnd);
            SetFocus(g_primaryHwnd);
            if (tidFg) AttachThreadInput(tid, tidFg, FALSE);
        }
    }
}

// ------------------------------------------------------------------ window management

static bool FontExists(const wchar_t* fam) {
    Microsoft::WRL::ComPtr<IDWriteFontCollection> fc;
    if (FAILED(g_gfx.dwrite->GetSystemFontCollection(&fc))) return false;
    UINT idx = 0;
    BOOL ex = FALSE;
    fc->FindFamilyName(fam, &idx, &ex);
    return ex != FALSE;
}

static void ForceForeground(HWND hwnd);

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LockWindow* lw = (LockWindow*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE: {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }
    case WM_CREATE: {
        if (!lw) return -1;
        lw->hwnd = hwnd;
        if (!lw->Init(hwnd, lw->monIndex, lw->w, lw->h, lw->primary)) {
            LogLine(L"LockWindow::Init failed");
            return -1;
        }
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == 1) OnTimer();
        return 0;
    case WM_CHAR: {
        if (!lw || !lw->primary) break;
        lw->lastInputTick = GetTickCount64();
        if (g_state.menuOpen) {
            if (lw->TunerChar((wchar_t)wp)) lw->Paint();
            return 0;
        }
        wchar_t ch = (wchar_t)wp;
        if (ch >= 32 && ch != 127 && !g_state.submitting && !g_state.accepted && !g_state.lockedOut && g_state.password.size() < 128) {
            g_state.password.push_back(ch);
            g_state.error = false;
            g_state.powerMode = 0;
            // Let OnTimer coalesce this state change with the next animation/frame tick.  A
            // synchronous full Paint here used to add an extra 15-47 ms frame on every key.
        }
        return 0;
    }
    case WM_KEYDOWN: {
        if (!lw || !lw->primary) break;
        lw->lastInputTick = GetTickCount64();
        if (g_state.menuOpen) {
            if (lw->TunerKey((UINT)wp)) lw->Paint();
            return 0;
        }
        if (wp == VK_BACK) {
            if (!g_state.submitting && !g_state.accepted && !g_state.lockedOut && !g_state.password.empty()) {
                g_state.password.pop_back();
            }
        } else if (wp == VK_RETURN) {
            ActionSubmit();
            lw->Paint();
        } else if (wp == VK_ESCAPE) {
            ActionEscape();
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (lw && lw->primary) {
            int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
            lw->mouseX = (float)x;
            lw->mouseY = (float)y;
            OnPrimaryClick(lw, (float)x, (float)y);
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (!lw) break;
        float x = (float)(short)LOWORD(lp), y = (float)(short)HIWORD(lp);
        if (x != lw->mouseX || y != lw->mouseY) {
            int was = HoverId(lw);
            lw->mouseX = x;
            lw->mouseY = y;
            int now = HoverId(lw);
            if (was != now && lw->primary) lw->Paint();
        }
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lp) == HTCLIENT) {
            if (lw && lw->primary && lw->HitTestClickable(lw->mouseX, lw->mouseY)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        break;
    }
    case WM_CLOSE:
        return 0; // Alt+F4 must not close the lock screen
    case WM_APP + 1: { // verdict from CP
        if (wp == 2) {
            DoVerified(GetTickCount64());
        } else if (wp == 1) {
            DoAccept(GetTickCount64());
        } else if (wp == 3 && !g_state.accepted) {
            // Windows returned ERROR_ACCOUNT_LOCKED_OUT before evaluating this password. Do not run
            // the verification animation or claim it was wrong; keep a stable hint until Esc.
            g_state.submitting = false;
            g_state.verified = false;
            g_loginReadyTick = 0;
            g_desktopReadyCandidate = 0;
            g_state.error = false;
            g_state.lockedOut = true;
            g_state.password.clear();
            g_state.powerMode = 0;
            RevealCancel();
            LogLine(L"verdict: account temporarily locked - press Esc for native logon");
            PaintNow();
        } else if (!g_state.accepted) {
            g_state.submitting = false;
            g_state.verified = false;
            g_state.lockedOut = false;
            g_loginReadyTick = 0;
            g_desktopReadyCandidate = 0;
            g_state.error = true;
            g_state.errorTick = GetTickCount64();
            g_state.password.clear();
            g_state.powerMode = 0;
            RevealCancel();
            LogLine(L"verdict: wrong");
            PaintNow();
        }
        return 0;
    }
    case WM_APP + 2: // pipe closed
        if (g_state.accepted) {
            g_pipeGone = true;
            LogLine(L"pipe gone after accept: keep showing progress until desktop switch");
            return 0;
        }
        LogLine(L"pipe gone -> exit");
        ExitProcess(0);
        return 0;
    case WM_APP + 9: // connect failed
        LogLine(L"pipe connect failed -> exit");
        ExitProcess(0);
        return 0;
    case WM_APP + 21: { // guard: the session just locked. Show the preloaded UI NOW - waiting for
                          // LogonUI + the credential provider handshake cost ~0.5 s of black cover.
                          // We stay g_warmMode until the CP's WARM_SHOW arrives (WARM_HELLO/host-ready
                          // still go through the pipe exactly as before).
        if (g_warmMode && !g_hostShown) {
            g_hostShown = true;
            g_state.shownTick = GetTickCount64() - LockState::kIntroMs;
            // Render the fresh frame while hidden, then show the window and paint once more:
            // DWM only picks up the swapchain content after a Present that follows ShowWindow
            // (dropping that second Paint made the lock UI flash black for a frame).
            g_traceT0 = GetTickCount64();
            LockTrace(L"--- preshow t0 ---");
            for (auto* w : g_windows) { if (w->hwnd) w->Paint(); }
            LockTrace(L"preshow hidden paint done +%llu", (unsigned long long)(GetTickCount64() - g_traceT0));
            for (auto* w : g_windows) {
                if (!w->hwnd) continue;
                ShowWindow(w->hwnd, SW_SHOWNA);
                SetWindowPos(w->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                w->Paint();
            }
            LockTrace(L"preshow shown+paint done +%llu", (unsigned long long)(GetTickCount64() - g_traceT0));
            for (HWND bh : g_backdropHwnds) {
                ShowWindow(bh, SW_SHOWNA);
                SetWindowPos(bh, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
            if (g_primaryHwnd) ForceForeground(g_primaryHwnd);
            LockTrace(L"preshow focus done +%llu", (unsigned long long)(GetTickCount64() - g_traceT0));
            LogLine(L"warm host pre-shown by guard (lock detected) at tick=%llu", (unsigned long long)GetTickCount64());
        }
        return 0;
    }
    case WM_APP + 6: { // CP claimed this preloaded (warm) host: show the already initialised UI now
        if (g_warmMode) {
            g_warmMode = false;
            if (!g_hostShown) {
                g_hostShown = true;
                // No intro fade here: the preloaded host already holds a ready frame, so show the lock
                // UI immediately (the 180ms black veil read as an extra black flash on lock).
                g_state.shownTick = GetTickCount64() - LockState::kIntroMs;
                for (auto* w : g_windows) { if (w->hwnd) w->Paint(); }
                for (auto* w : g_windows) {
                    if (!w->hwnd) continue;
                    ShowWindow(w->hwnd, SW_SHOWNA);
                    SetWindowPos(w->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    w->Paint();
                }
                for (HWND bh : g_backdropHwnds) {
                    ShowWindow(bh, SW_SHOWNA);
                    SetWindowPos(bh, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
                if (g_primaryHwnd) ForceForeground(g_primaryHwnd);
                LogLine(L"warm host shown (WARM_SHOW) at tick=%llu", (unsigned long long)GetTickCount64());
            } else {
                LockTrace(L"WARM_SHOW (already shown) +%llu", (unsigned long long)(g_traceT0 ? GetTickCount64() - g_traceT0 : 0));
                // Already shown by the guard before LogonUI existed: LogonUI has come up since, so make
                // sure the host is still the topmost, focused window.
                for (auto* w : g_windows) {
                    if (!w->hwnd) continue;
                    SetWindowPos(w->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
                if (g_primaryHwnd && GetForegroundWindow() != g_primaryHwnd) ForceForeground(g_primaryHwnd);
                LogLine(L"warm host claimed after guard pre-show (WARM_SHOW): topmost re-asserted at tick=%llu", (unsigned long long)GetTickCount64());
            }
            PipeSend("PHIGR {\"type\":\"host-ready\"}\n");
        }
        return 0;
    }
    case WM_APP + 3: // relayout request
        PostQuitMessage(1);
        return 0;
    case WM_APP + 20: // Esc from the low-level keyboard hook: always fall back to the native logon UI
        if (g_state.menuOpen) { // first Esc closes the temporary tuning menu
            g_state.menuOpen = false;
            g_state.menuEdit = -1;
            PaintNow();
            return 0;
        }
        ActionEscape();
        return 0;
    case WM_DISPLAYCHANGE:
        if (g_bootStatic && g_state.verified) {
            // Windows emits a display-change notification while opening the first user session.
            // Rebuilding the windows here dropped the progress bar for several frames and briefly
            // exposed the native loading page. The boot host exits right after the hand-over, so
            // keep the existing topmost windows and surfaces untouched for this short window.
            LogLine(L"WM_DISPLAYCHANGE ignored during first-boot hand-over (windows kept intact)");
            return 0;
        }
        PostMessageW(hwnd, WM_APP + 3, 0, 0);
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Plain black window for a non-primary monitor: the lock UI is shown on the primary monitor only, but the other
// monitors must not show the native logon screen / wallpaper while locked.
static LRESULT CALLBACK BackdropWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void DestroyAllWindows() {
    for (HWND bh : g_backdropHwnds)
        if (bh && IsWindow(bh)) DestroyWindow(bh);
    g_backdropHwnds.clear();
    for (auto* lw : g_windows) {
        if (lw->hwnd) {
            KillTimer(lw->hwnd, 1);
            SetWindowLongPtrW(lw->hwnd, GWLP_USERDATA, 0);
            DestroyWindow(lw->hwnd);
        }
        delete lw;
    }
    g_windows.clear();
    g_primaryHwnd = nullptr;
}

struct MonitorEntry {
    RECT rc;
    bool primary;
};

static BOOL CALLBACK EnumMonProc(HMONITOR hm, HDC, LPRECT, LPARAM lp) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hm, &mi)) ((std::vector<MonitorEntry>*)lp)->push_back({mi.rcMonitor, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
    return TRUE;
}

static void ForceForeground(HWND hwnd);

static bool CreateAllWindows() {
    static bool clsRegistered = false;
    if (!clsRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"MacLockScreenHost";
        if (!RegisterClassExW(&wc)) {
            LogLine(L"RegisterClassExW failed: %lu", GetLastError());
            return false;
        }
        clsRegistered = true;
    }
    static bool backdropRegistered = false;
    if (!backdropRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = BackdropWndProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.lpszClassName = L"MacLockScreenBackdrop";
        if (RegisterClassExW(&wc)) backdropRegistered = true;
        else LogLine(L"RegisterClassExW(backdrop) failed: %lu", GetLastError());
    }
    std::vector<MonitorEntry> mons;
    EnumDisplayMonitors(nullptr, nullptr, EnumMonProc, (LPARAM)&mons);
    LogLine(L"monitors: %zu", mons.size());
    // Only the primary monitor gets a lock screen window.
    size_t pick = mons.size();
    for (size_t i = 0; i < mons.size(); ++i) {
        if (mons[i].primary) {
            pick = i;
            break;
        }
    }
    if (pick == mons.size() && !mons.empty()) pick = 0;
    for (size_t i = pick; i < mons.size() && pick < mons.size(); ++i) {
        const RECT& rc = mons[i].rc;
        int w = rc.right - rc.left, h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) continue;
        auto* lw = new LockWindow();
        lw->monIndex = (int)i;
        lw->w = w;
        lw->h = h;
        lw->primary = true;
        g_windows.push_back(lw);
        // Created hidden on purpose: the window is shown only after the first frame has been rendered.
        HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"MacLockScreenHost", L"Mac-LockScreen",
                                    WS_POPUP, rc.left, rc.top, w, h, nullptr, nullptr, g_hInst, lw);
        if (!hwnd) {
            LogLine(L"CreateWindowExW failed: %lu", GetLastError());
            g_windows.pop_back();
            delete lw;
            continue;
        }
        lw->hwnd = hwnd;
        if (lw->primary) g_primaryHwnd = hwnd;
        LogLine(L"window[%zu/%zu] %dx%d at %ld,%ld primary-only", i, mons.size(), w, h, rc.left, rc.top);
        break;
    }
    if (!g_primaryHwnd) {
        // make the first window the primary one if monitor flags were missing
        if (!g_windows.empty()) {
            g_windows[0]->primary = true;
            g_primaryHwnd = g_windows[0]->hwnd;
        } else {
            return false;
        }
    }
    // Pure black covers for every other monitor (they sit on the same Winlogon desktop as the host window).
    for (size_t i = 0; i < mons.size(); ++i) {
        if (i == pick) continue;
        const RECT& rc = mons[i].rc;
        int w = rc.right - rc.left, h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) continue;
        HWND bh = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"MacLockScreenBackdrop", L"Mac-LockScreen Backdrop",
                                  WS_POPUP, rc.left, rc.top, w, h, nullptr, nullptr, g_hInst, nullptr);
        if (bh) {
            g_backdropHwnds.push_back(bh);
            LogLine(L"backdrop[%zu] %dx%d at %ld,%ld (black, secondary monitor)", i, w, h, rc.left, rc.top);
        } else {
            LogLine(L"backdrop CreateWindowExW failed: %lu", GetLastError());
        }
    }
    // Render the first frame while the windows are still invisible, then show everything at once:
    // the black early cover (in LogonUI) is released only after this, so no empty window is ever exposed.
    for (auto* lw : g_windows) lw->Paint();
    if (g_warmMode) {
        LogLine(L"warm: windows created hidden on the Winlogon desktop; waiting for CP WARM_SHOW");
    } else {
        g_hostShown = true;
        g_state.shownTick = GetTickCount64();   // start the quick fade-in-from-black intro
        // Paint the fully black intro frame BEFORE the window becomes visible, so the very first
        // composed frame is black (not the bright lock UI) and the fade starts from black.
        for (auto* lw : g_windows) lw->Paint();
        for (auto* lw : g_windows) {
            ShowWindow(lw->hwnd, SW_SHOWNA);
            SetWindowPos(lw->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            ImmAssociateContext(lw->hwnd, nullptr);
            lw->Paint();
        }
        for (HWND bh : g_backdropHwnds) {
            ShowWindow(bh, SW_SHOWNA);
            SetWindowPos(bh, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        if (g_primaryHwnd) ForceForeground(g_primaryHwnd);
    }
    if (g_primaryHwnd) SetTimer(g_primaryHwnd, 1, 16, nullptr);
    return true;
}

static void ForceForeground(HWND hwnd) {
    HWND fg = GetForegroundWindow();
    DWORD tidFg = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD tid = GetCurrentThreadId();
    BOOL attached = FALSE;
    if (tidFg && tidFg != tid) attached = AttachThreadInput(tid, tidFg, TRUE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    if (attached) AttachThreadInput(tid, tidFg, FALSE);
}

// ------------------------------------------------------------------ entry point

int APIENTRY wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    g_hInst = hInst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    InitializeCriticalSection(&g_pipeCs);

    std::wstring cfgPath;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--cp") g_cpMode = true;
        else if (a == L"--warm") { g_cpMode = true; g_warmMode = true; }
        else if (a == L"--preview") g_cpMode = false;
        else if (a == L"--test-reveal") { g_testReveal = true; g_cpMode = false; }
        else if (a == L"--pipe" && i + 1 < argc) ++i; // legacy argument, ignored (pipe name is fixed now)
        else if (a == L"--config" && i + 1 < argc) cfgPath = argv[++i];
        else if (a.rfind(L"--user=", 0) == 0) g_userArg = a.substr(7);
        else if (a == L"--user" && i + 1 < argc) g_userArg = argv[++i];
    }
    if (argv) LocalFree(argv);
    if (cfgPath.empty()) cfgPath = GetConfigPath();
    g_cfgPathUsed = cfgPath;

    g_cfg = Config::Load(cfgPath);
    g_zh = IsZh(g_cfg);
    g_lang = LanguageOf(g_cfg);
    g_preview = !g_cpMode;
    bool bootFlagPresent = (GetFileAttributesW(kBootGuardFlag) != INVALID_FILE_ATTRIBUTES);
    bool shellPresent = SessionShellReady();
    g_bootStatic = g_cpMode && (!bootFlagPresent || !shellPresent);
    LogInit(g_cpMode ? L"host-cp.log" : L"host-preview.log", g_cfg.log || g_bootStatic);
    LogLine(L"host start mode=%s exe=%s cfg=%s bootStatic=%d bootFlag=%d explorer=%d", g_cpMode ? L"cp" : L"preview",
            GetExePath().c_str(), cfgPath.c_str(), g_bootStatic ? 1 : 0, bootFlagPresent ? 1 : 0, shellPresent ? 1 : 0);

    ULONGLONG tInit = GetTickCount64();
    g_wic.Init();
    if (!g_gfx.Init()) {
        LogLine(L"GfxShared::Init failed");
        return 1;
    }
    LogLine(L"init timing: graphics (D3D/D2D/DWrite) ready at %llums", GetTickCount64() - tInit);
    g_fontDisplay = FontExists(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
    g_fontText = FontExists(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
    if (!g_cfg.clock_font.empty() && FontExists(g_cfg.clock_font.c_str())) g_fontDisplay = g_cfg.clock_font;
    if (!g_cfg.text_font.empty() && FontExists(g_cfg.text_font.c_str())) g_fontText = g_cfg.text_font;
    LogLine(L"init timing: fonts checked at %llums", GetTickCount64() - tInit);
    g_displayUser = QuerySessionUserName();
    if (!g_userArg.empty()) g_displayUser = g_userArg;
    if (!g_cfg.user.empty()) g_displayUser = g_cfg.user;
    LogLine(L"init timing: user name resolved at %llums", GetTickCount64() - tInit);
    g_avatarPath = ResolveAvatarPath();
    LogLine(L"init timing: avatar resolved at %llums", GetTickCount64() - tInit);
    LogLine(L"user=%s avatar=%s displayFont=%s textFont=%s", g_displayUser.c_str(), g_avatarPath.c_str(),
            g_fontDisplay.c_str(), g_fontText.c_str());

    // The low-level hook is also installed in --preview / test modes: the preview window is
    // topmost fullscreen and can take the desktop over, so Esc must ALWAYS get the user back.
    if (g_cpMode || g_preview || g_testReveal) {
        g_kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, g_hInst, 0);
        if (g_kbHook) LogLine(L"WH_KEYBOARD_LL installed (Esc => native logon UI / exit preview)");
        else LogLine(L"WH_KEYBOARD_LL failed: %s", FormatWinError(GetLastError()).c_str());
    }

    for (;;) {
        g_windows.clear();
        if (!CreateAllWindows()) {
            LogLine(L"CreateAllWindows failed");
            return 1;
        }
        LogLine(L"init timing: windows created + first paint at %llums", GetTickCount64() - tInit);
        if (g_testReveal) StartRevealOverlay();
        if (g_cpMode && g_pipe == INVALID_HANDLE_VALUE) {
            HANDLE h = CreateThread(nullptr, 0, PipeThread, nullptr, 0, nullptr);
            if (h) CloseHandle(h);
        }
        MSG msg;
        BOOL r;
        while ((r = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (r < 0) break;
        if (msg.wParam == 1) { // display change → rebuild windows
            DestroyAllWindows();
            continue;
        }
        break;
    }
    DestroyAllWindows();
    return 0;
}
