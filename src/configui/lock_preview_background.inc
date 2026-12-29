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

