#include "common/util.h"
#include "common/i18n.h"
#include <shlwapi.h>
#include <cstdarg>
#include <cstdio>
#include <mutex>

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Trim(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && iswspace(s[a])) ++a;
    while (b > a && iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::wstring ToLower(const std::wstring& s) {
    std::wstring r = s;
    for (auto& c : r) c = (wchar_t)towlower(c);
    return r;
}

bool FileExists(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool DirExists(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool CreateDirRecursive(const std::wstring& path) {
    if (path.empty()) return false;
    if (DirExists(path)) return true;
    std::wstring parent = path;
    while (!parent.empty() && (parent.back() == L'\\' || parent.back() == L'/')) parent.pop_back();
    size_t pos = parent.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 0) {
        CreateDirRecursive(parent.substr(0, pos));
    }
    return CreateDirectoryW(parent.c_str(), nullptr) != 0 || GetLastError() == ERROR_ALREADY_EXISTS;
}

std::wstring GetExeDirOf(HMODULE mod) {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(mod, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    std::wstring p(buf, n);
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

std::wstring PathJoin(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (b.size() > 1 && (b[0] == L'\\' || b[0] == L'/') && (b[1] == L'\\' || b[1] == L'/')) return b;
    if (b[0] == L'\\' || b[0] == L'/') return a + b;
    wchar_t last = a.back();
    if (last == L'\\' || last == L'/') return a + b;
    return a + L"\\" + b;
}

std::wstring FileNameOf(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

std::wstring ExpandEnv(const std::wstring& s) {
    wchar_t buf[2048];
    DWORD n = ExpandEnvironmentStringsW(s.c_str(), buf, 2048);
    if (n == 0 || n > 2048) return s;
    return buf;
}

static bool ReadAllBytesShared(const std::wstring& path, std::vector<BYTE>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (LONGLONG)256 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    size_t got = 0;
    while (got < out.size()) {
        DWORD r = 0;
        DWORD chunk = (DWORD)((out.size() - got) > 0x100000 ? 0x100000 : (out.size() - got));
        if (!ReadFile(h, out.data() + got, chunk, &r, nullptr) || r == 0) break;
        got += r;
    }
    CloseHandle(h);
    return got == out.size();
}

bool ReadFileBytes(const std::wstring& path, std::vector<BYTE>& out) {
    return ReadAllBytesShared(path, out);
}

bool TextFileReadW(const std::wstring& path, std::wstring& out) {
    std::vector<BYTE> data;
    if (!ReadAllBytesShared(path, data)) return false;
    if (data.size() >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
        out.assign((const wchar_t*)(data.data() + 2), (data.size() - 2) / 2);
        return true;
    }
    if (data.size() >= 2 && data[0] == 0xFE && data[1] == 0xFF) {
        out.assign((data.size() - 2) / 2, L'\0');
        for (size_t i = 0; i < out.size(); ++i)
            out[i] = (wchar_t)((data[2 + i * 2] << 8) | data[3 + i * 2]);
        return true;
    }
    size_t off = 0;
    if (data.size() >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) off = 3;
    out = Utf8ToWide(std::string((const char*)data.data() + off, data.size() - off));
    return true;
}

bool TextFileWriteUtf8(const std::wstring& path, const std::wstring& text) {
    std::string u8 = WideToUtf8(text);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const BYTE bom[3] = {0xEF, 0xBB, 0xBF};
    DWORD wr = 0;
    WriteFile(h, bom, 3, &wr, nullptr);
    size_t off = 0;
    bool ok = true;
    while (off < u8.size()) {
        DWORD w = 0;
        DWORD chunk = (DWORD)((u8.size() - off) > 0x100000 ? 0x100000 : (u8.size() - off));
        if (!WriteFile(h, u8.data() + off, chunk, &w, nullptr) || w == 0) { ok = false; break; }
        off += w;
    }
    CloseHandle(h);
    return ok;
}

// ---------------------------------------------------------------- base64
static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64Encode(const BYTE* data, size_t len) {
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        unsigned v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back(kB64[v & 63]);
        i += 3;
    }
    if (len - i == 1) {
        unsigned v = data[i] << 16;
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back('=');
        out.push_back('=');
    } else if (len - i == 2) {
        unsigned v = (data[i] << 16) | (data[i + 1] << 8);
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back('=');
    }
    return out;
}

std::vector<BYTE> Base64Decode(const std::string& s) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    std::vector<BYTE> out;
    int acc = 0, bits = 0;
    for (char c : s) {
        if (c == '=' || isspace((unsigned char)c)) continue;
        int v = val(c);
        if (v < 0) continue;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((BYTE)((acc >> bits) & 0xFF));
        }
    }
    return out;
}

// ---------------------------------------------------------------- misc
std::wstring GetLocalUserName() {
    wchar_t buf[256];
    DWORD n = 256;
    if (!GetUserNameW(buf, &n)) return L"";
    return buf;
}

std::wstring GetComputerNameStr() {
    wchar_t buf[256];
    DWORD n = 256;
    if (!GetComputerNameW(buf, &n)) return L"";
    return buf;
}

bool IsUserAdmin() {
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID admin = nullptr;
    BOOL ok = AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admin);
    BOOL member = FALSE;
    if (ok) {
        CheckTokenMembership(nullptr, admin, &member);
        FreeSid(admin);
    }
    return member != FALSE;
}

bool GetPrimaryMonitorRect(RECT* out) {
    if (!out) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi)) {
        *out = mi.rcMonitor;
        return true;
    }
    out->left = 0;
    out->top = 0;
    out->right = GetSystemMetrics(SM_CXSCREEN);
    out->bottom = GetSystemMetrics(SM_CYSCREEN);
    return out->right > out->left && out->bottom > out->top;
}

std::wstring FormatWinError(DWORD err) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err, 0, (LPWSTR)&msg, 0, nullptr);
    std::wstring r = msg ? msg : L"";
    if (msg) LocalFree(msg);
    while (!r.empty() && (r.back() == L'\r' || r.back() == L'\n' || r.back() == L' ')) r.pop_back();
    wchar_t code[32];
    swprintf_s(code, L" (0x%08X)", err);
    return r + code;
}

bool ParseHexColor(const std::wstring& s, float& r, float& g, float& b) {
    std::wstring t = Trim(s);
    if (!t.empty() && t[0] == L'#') t = t.substr(1);
    if (t.size() == 3) t = std::wstring(1, t[0]) + t[0] + t[1] + t[1] + t[2] + t[2];
    if (t.size() != 6) return false;
    wchar_t* end = nullptr;
    unsigned long v = wcstoul(t.c_str(), &end, 16);
    if (!end || *end) return false;
    r = (float)((v >> 16) & 0xFF) / 255.0f;
    g = (float)((v >> 8) & 0xFF) / 255.0f;
    b = (float)(v & 0xFF) / 255.0f;
    return true;
}

std::wstring FormatTimePattern(int h, int m, int s, bool h24) {
    wchar_t buf[32];
    if (h24) {
        if (s >= 0) swprintf_s(buf, L"%02d:%02d:%02d", h, m, s);
        else swprintf_s(buf, L"%02d:%02d", h, m);
    } else {
        int hh = h % 12;
        if (hh == 0) hh = 12;
        if (s >= 0) swprintf_s(buf, L"%d:%02d:%02d", hh, m, s);
        else swprintf_s(buf, L"%d:%02d", hh, m);
    }
    return buf;
}

std::wstring FormatTimePattern(int h, int m, int s, bool h24, int lang) {
    SYSTEMTIME st{};
    st.wYear = 2000; st.wMonth = 1; st.wDay = 1; st.wHour = (WORD)h; st.wMinute = (WORD)m; st.wSecond = (WORD)(s < 0 ? 0 : s);
    // Turning off 24-hour mode switches to a 12-hour clock (1–12) only.  Do not add
    // AM/PM or localized day-period text: the lock-screen face shows digits alone.
    const wchar_t* fmt = h24 ? (s >= 0 ? L"HH:mm:ss" : L"HH:mm")
                       : (s >= 0 ? L"h:mm:ss" : L"h:mm");
    wchar_t buf[128] = {};
    int n = GetTimeFormatEx(LanguageLocale(lang), 0, &st, fmt, buf, 128);
    if (n > 0) return std::wstring(buf, (size_t)n - 1);
    return FormatTimePattern(h, m, s, h24);   // numeric fallback
}

std::wstring FormatDateAuto(const std::wstring& customFormat, const SYSTEMTIME& st, bool zh) {
    return FormatDateAuto(customFormat, st, zh ? LANG_ZH_CN : LANG_EN);
}

std::wstring FormatDateAuto(const std::wstring& customFormat, const SYSTEMTIME& st, int lang) {
    const wchar_t* loc = LanguageLocale(lang);
    std::wstring fmt = customFormat;
    if (fmt.empty()) {
        // GetDateFormatEx does not reliably combine a quoted literal and dddd, so build the
        // default string from two calls: localized date + weekday name.
        const wchar_t* datePic = L"MMMM d";
        if (lang == LANG_ZH_CN || lang == LANG_ZH_TW || lang == LANG_JA) datePic = L"M'月'd'日'";
        else if (lang == LANG_DE) datePic = L"d. MMMM";
        else if (lang == LANG_FR || lang == LANG_RU) datePic = L"d MMMM";
        wchar_t d[128] = {}, wd[128] = {};
        int n1 = GetDateFormatEx(loc, 0, &st, datePic, d, 128, nullptr);
        int n2 = GetDateFormatEx(loc, 0, &st, L"dddd", wd, 128, nullptr);
        std::wstring ds = n1 > 0 ? std::wstring(d, (size_t)n1 - 1) : L"";
        std::wstring ws = n2 > 0 ? std::wstring(wd, (size_t)n2 - 1) : L"";
        if (ws.empty()) return ds;
        if (ds.empty()) return ws;
        switch (lang) {
        case LANG_ZH_CN: case LANG_ZH_TW: case LANG_JA: return ds + L" " + ws;
        case LANG_DE: return ws + L", " + ds;
        case LANG_FR: return ws + L" " + ds;
        case LANG_RU: return ds + L", " + ws;
        default: return ws + L", " + ds;
        }
    }
    wchar_t buf[256];
    int n = GetDateFormatEx(loc, 0, &st, fmt.c_str(), buf, 256, nullptr);
    if (n == 0) {
        n = GetDateFormatEx(nullptr, 0, &st, L"yyyy-MM-dd", buf, 256, nullptr);
    }
    return n > 0 ? std::wstring(buf, (size_t)n - 1) : L"";
}

// ---------------------------------------------------------------- logging
static std::wstring g_logPath;
static bool g_logEnabled = false;
static SRWLOCK g_logLock = SRWLOCK_INIT;

void LogInit(const std::wstring& fileName, bool enabled) {
    wchar_t pd[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    std::wstring dir = (n > 0 ? std::wstring(pd) : L"C:\\ProgramData") + L"\\MacLockScreen\\logs";
    CreateDirRecursive(dir);
    AcquireSRWLockExclusive(&g_logLock);
    g_logPath = PathJoin(dir, fileName);
    g_logEnabled = enabled;
    ReleaseSRWLockExclusive(&g_logLock);
}

void LogEnable(bool enabled) {
    AcquireSRWLockExclusive(&g_logLock);
    g_logEnabled = enabled;
    ReleaseSRWLockExclusive(&g_logLock);
}

bool LogIsEnabled() {
    AcquireSRWLockShared(&g_logLock);
    bool e = g_logEnabled;
    ReleaseSRWLockShared(&g_logLock);
    return e;
}

void LogLine(const wchar_t* fmt, ...) {
    if (!LogIsEnabled()) return;
    wchar_t msg[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[2400];
    swprintf_s(line, L"[%02d:%02d:%02d.%03d pid=%lu tid=%lu] %s\r\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
               GetCurrentProcessId(), GetCurrentThreadId(), msg);
    AcquireSRWLockExclusive(&g_logLock);
    if (!g_logEnabled || g_logPath.empty()) {
        ReleaseSRWLockExclusive(&g_logLock);
        return;
    }
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeHigh == 0 &&
        fa.nFileSizeLow > 2 * 1024 * 1024) {
        std::wstring old = g_logPath + L".old";
        DeleteFileW(old.c_str());
        MoveFileExW(g_logPath.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE h = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(h, line, (DWORD)(wcslen(line) * sizeof(wchar_t)), &wr, nullptr);
        CloseHandle(h);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}
