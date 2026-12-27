// Mac-LockScreen guard service.
//
// Ported from Yingbai233/PhigrOSLock native/guard/phigr_guard.cpp (MIT License, Copyright (c) 2026 SeaSinvo),
// trimmed (no warm-host logic, no PhigrConfig dependency; this project has its own config.ini).
//
// Why: the credential provider DLL is only loaded by LogonUI ~0.5-0.9 s AFTER the Winlogon desktop became
// the input desktop, so the native lock screen is visible for that long before the DLL's InProcCover can
// appear.  This service is started at boot (session 0, SYSTEM) and re-launches itself on the
// WinSta0\Winlogon desktop of the active console session, where it waits permanently for the input
// desktop to become Winlogon; at that instant it shows a full-screen (whole virtual screen, all monitors)
// top-most pure black window, which is hidden again as soon as the MacLockScreen host window is visible.
//
// Usage:
//   MacLockScreenGuard.exe              launcher (started by the service; duplicates winlogon's token)
//   MacLockScreenGuard.exe --service    service entry (SERVICE_WIN32_OWN_PROCESS, name MacLockScreenGuard)
//   MacLockScreenGuard.exe --guard      the resident cover on the Winlogon desktop
#include <windows.h>
#include <wtsapi32.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <wchar.h>
#include <string>

static const wchar_t* kLogPath = L"C:\\ProgramData\\MacLockScreen\\guard.log";
static const wchar_t* kCoverClass = L"MacLockScreenGuardWnd";
static const wchar_t* kHostClass = L"MacLockScreenHost";
static const wchar_t* kUnlockEvtName = L"Local\\PhigrOS_UnlockCover";
static const wchar_t* kLoginPendingEvtName = L"Local\\MacLockScreen_LoginPending";
static const wchar_t* kBootDoneFlag = L"C:\\ProgramData\\MacLockScreen\\boot_guard.done";
static const wchar_t* kServiceName = L"MacLockScreenGuard";

static void LogGuard(const wchar_t* fmt, ...)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[1024];
    int n = _snwprintf(line, 1023, L"[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    if (n < 0) n = 0;
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(line + n, 1023 - n, fmt, ap);
    va_end(ap);
    wcscat_s(line, L"\r\n");
    FILE* f = nullptr;
    if (_wfopen_s(&f, kLogPath, L"a, ccs=UTF-8") == 0 && f) {
        fputws(line, f);
        fclose(f);
    }
}

// ------------------------------------------------------------------ guard desktop window

static HWND g_wnd = nullptr;
static bool g_inLock = false;
static bool g_lockArmed = false;        // WTS session LOCK / LOGOFF received: cover the next Winlogon desktop immediately
static bool g_sessionHostSeen = false;  // the custom host was visible during this lock: never cover again until next lock

static void MarkBootDone(bool* bootDone, const wchar_t* why)
{
    if (*bootDone) return;
    *bootDone = true;
    FILE* f = nullptr;
    if (_wfopen_s(&f, kBootDoneFlag, L"w") == 0 && f) fclose(f);
    LogGuard(L"guard: boot phase finished (%s)", why);
}

static bool InputIsWinlogon()
{
    HDESK h = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!h) return false;
    wchar_t name[128] = {};
    DWORD need = 0;
    BOOL ok = GetUserObjectInformationW(h, UOI_NAME, name, sizeof(name), &need);
    CloseDesktop(h);
    return ok && _wcsicmp(name, L"Winlogon") == 0;
}

static bool UnlockEventSet()
{
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, kUnlockEvtName);
    if (!h) return false;
    bool set = WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
    CloseHandle(h);
    return set;
}

// The UAC elevation prompt (consent.exe) also lives on the Winlogon desktop: never cover it.
static bool ForegroundIsConsent()
{
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid) return false;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return false;
    wchar_t path[MAX_PATH] = {};
    DWORD len = MAX_PATH;
    bool isConsent = false;
    if (QueryFullProcessImageNameW(hp, 0, path, &len)) {
        const wchar_t* base = wcsrchr(path, L'\\');
        base = base ? base + 1 : path;
        isConsent = _wcsicmp(base, L"consent.exe") == 0;
    }
    CloseHandle(hp);
    return isConsent;
}

// Diagnostics: list the visible top-level windows that sit above our cover in the z-order.
// Only logs when the list changes, so it is cheap enough to call while a lock screen is on.
static void LogAboveCoverIfChanged(HWND cover)
{
    HWND arr[16];
    int n = 0;
    for (HWND h = GetTopWindow(nullptr); h && n < 16; h = GetWindow(h, GW_HWNDNEXT)) {
        if (h == cover) break;
        if (!IsWindowVisible(h)) continue;
        RECT r;
        if (!GetWindowRect(h, &r) || r.right <= r.left || r.bottom <= r.top) continue;
        arr[n++] = h;
    }
    static HWND seen[16];
    static int seenN = 0;
    if (n == seenN && memcmp(seen, arr, n * sizeof(HWND)) == 0) return;
    seenN = n;
    memcpy(seen, arr, n * sizeof(HWND));
    std::wstring s;
    for (int i = 0; i < n; ++i) {
        wchar_t cls[64] = {}, exe[64] = L"?";
        GetClassNameW(arr[i], cls, 63);
        DWORD pid = 0;
        GetWindowThreadProcessId(arr[i], &pid);
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hp) {
            wchar_t p[MAX_PATH];
            DWORD l = MAX_PATH;
            if (QueryFullProcessImageNameW(hp, 0, p, &l)) {
                const wchar_t* b = wcsrchr(p, L'\\');
                wcscpy_s(exe, b ? b + 1 : p);
            }
            CloseHandle(hp);
        }
        wchar_t item[260];
        swprintf_s(item, L" [%d:%s/%s/%lu]", i, exe, cls, pid);
        s += item;
    }
    LogGuard(L"guard: windows above cover: %d%s", n, n ? s.c_str() : L" (none)");
}

static LRESULT CALLBACK GuardWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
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
    case WM_WTSSESSION_CHANGE:
        if (wp == WTS_SESSION_LOCK || wp == WTS_SESSION_LOGOFF) {
            g_lockArmed = true;
            g_sessionHostSeen = false;
            LogGuard(L"guard: WTS session %s -> arm cover for next Winlogon", wp == WTS_SESSION_LOCK ? L"LOCK" : L"LOGOFF");
            // Show the preloaded (warm) host right now instead of waiting for LogonUI to start and the
            // credential provider to claim it (~0.5 s of black cover in between). The host keeps its
            // warm handshake (WARM_HELLO -> WARM_SHOW -> host-ready) - only the visible frame comes early.
            HWND pre = FindWindowW(kHostClass, nullptr);
            if (pre) {
                DWORD prePid = 0;
                GetWindowThreadProcessId(pre, &prePid);
                PostMessageW(pre, WM_APP + 21, 0, 0);
                LogGuard(L"guard: warm host pre-show posted (pid=%lu)", (unsigned long)prePid);
            } else {
                LogGuard(L"guard: warm host window not found -> no pre-show");
            }
            // the lock is confirmed: make sure our (already primed) cover is the top-most window
            if (hwnd && IsWindowVisible(hwnd))
                ::SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        } else if (wp == WTS_SESSION_UNLOCK || wp == WTS_SESSION_LOGON) {
            g_lockArmed = false;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- warm host preload ----------------------------------------------------
// While the session is unlocked (we are still sitting on the Winlogon desktop, invisible to the user)
// start a hidden MacLockScreen.exe --warm.  It loads Direct2D/D3D, the wallpaper, avatar and fonts and
// renders its first frame right now.  When the next lock starts, the credential provider claims that
// warm instance with WARM_SHOW and the lock UI is visible within a few milliseconds instead of the
// ~0.5 s a cold start needs (no black gap between the cover and the lock UI).
static HANDLE g_warmProc = nullptr;
static ULONGLONG g_lastWarmAttempt = 0;

// The credential provider lives next to the guard exe in cp_probe\. Without it LogonUI never starts the
// host, so covering Winlogon would only ever show a black screen.
static bool CpDllPresent()
{
    wchar_t exe[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    wchar_t* b = wcsrchr(exe, L'\\');
    if (!b) return false;
    wcscpy_s(b + 1, (size_t)(MAX_PATH - (b + 1 - exe)), L"cp_probe\\MacLockScreenCP.dll");
    return GetFileAttributesW(exe) != INVALID_FILE_ATTRIBUTES;
}

static void MaybeSpawnWarmHost()
{
    // The accepted host is still on Winlogon showing progress while Windows prepares the real
    // desktop. Never preload a second host over that transition (it would be claimed and shown
    // by a transient LogonUI instance, resetting the bar). The event clears when the host exits.
    {
        HANDLE pending = OpenEventW(SYNCHRONIZE, FALSE, kLoginPendingEvtName);
        if (pending) {
            CloseHandle(pending);
            return;
        }
    }
    if (g_warmProc && WaitForSingleObject(g_warmProc, 0) == WAIT_TIMEOUT) return; // still running
    if (g_warmProc) { CloseHandle(g_warmProc); g_warmProc = nullptr; }
    ULONGLONG now = GetTickCount64();
    if (now - g_lastWarmAttempt < 3000) return;
    // any existing host window (the visible lock UI, or a warm instance we do not own) => nothing to do
    if (FindWindowW(kHostClass, nullptr)) return;
    g_lastWarmAttempt = now;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (!slash) return;
    *slash = 0;
    std::wstring dir = exe;
    std::wstring hostExe = dir + L"\\MacLockScreen.exe";
    std::wstring cmd = L"\"" + hostExe + L"\" --warm";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(hostExe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
        g_warmProc = pi.hProcess;
        CloseHandle(pi.hThread);
        LogGuard(L"guard: warm host spawned pid=%lu on Winlogon desktop (preload for next lock)", pi.dwProcessId);
    } else {
        LogGuard(L"guard: warm host spawn failed err=%lu", GetLastError());
    }
}

static int GuardMain()
{
    LogGuard(L"guard: start (session=%lu tid=%lu)", (unsigned long)WTSGetActiveConsoleSessionId(), GetCurrentThreadId());
    WNDCLASSW wc = {};
    wc.lpfnWndProc = GuardWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = kCoverClass;
    RegisterClassW(&wc);
    // cover the whole virtual screen: all monitors, not only the primary one
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) { vx = 0; vy = 0; vw = GetSystemMetrics(SM_CXSCREEN); vh = GetSystemMetrics(SM_CYSCREEN); }
    g_wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCoverClass, L"Mac-LockScreen Guard",
                            WS_POPUP, vx, vy, vw, vh, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_wnd) { LogGuard(L"guard: CreateWindow failed err=%lu", GetLastError()); return 1; }
    LogGuard(L"guard: window created %dx%d at %d,%d (virtual screen)", vw, vh, vx, vy);
    if (!WTSRegisterSessionNotification(g_wnd, NOTIFY_FOR_THIS_SESSION))
        LogGuard(L"guard: WTSRegisterSessionNotification failed err=%lu", GetLastError());
    else
        LogGuard(L"guard: WTSRegisterSessionNotification ok");

    MSG msg;
    ULONGLONG lastTopmost = 0;
    ULONGLONG coverStart = 0;
    bool bootDone = (GetFileAttributesW(kBootDoneFlag) != INVALID_FILE_ATTRIBUTES);
    bool seenWinlogon = false;
    bool timedOut = false;        // latched for the rest of this lock: the cover stays hidden until unlock / next lock
    bool cpMissingLogged = false;
    bool coverShowing = false;
    bool graceArmed = false;       // the cover was already primed when this Winlogon visit started
    ULONGLONG inLockSince = 0;
    // Fail-open deadline.  Normally the CP's in-proc cover appears ~0.3 s after the desktop switch and the
    // host window within another few hundred ms.  If the host is not visible after this long, get out of the
    // way for good (until unlock / next lock) so the native Windows logon UI is on screen and usable.
    const int timeoutMs = 8000;
    const ULONGLONG graceMs = 150; // WTS LOCK arrives ~25-30 ms after the desktop switch; anything later is Ctrl+Alt+Del
    for (;;) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        ULONGLONG now = GetTickCount64();
        bool inLock = InputIsWinlogon();
        if (inLock != g_inLock) {
            g_inLock = inLock;
            LogGuard(L"guard: input desktop -> %s", inLock ? L"Winlogon" : L"other");
            if (inLock) {
                inLockSince = now;
                graceArmed = coverShowing;   // we were already covering the Winlogon desktop
                timedOut = false;            // a fresh lock starts with a fresh fail-open deadline
                coverStart = 0;
            } else {
                inLockSince = 0;
                graceArmed = false;
            }
        }
        if (inLock) seenWinlogon = true;
        if (!inLock && !bootDone) MarkBootDone(&bootDone, seenWinlogon ? L"left Winlogon" : L"started outside Winlogon (post-boot)");

        HWND host = FindWindowW(kHostClass, nullptr);
        bool hostVisible = host && IsWindowVisible(host);
        if (hostVisible && !bootDone) MarkBootDone(&bootDone, L"host visible");
        if (hostVisible && !g_sessionHostSeen) {
            g_sessionHostSeen = true;
            LogGuard(L"guard: host visible -> session cover permanently released (until next lock)");
        }
        if (hostVisible && g_lockArmed) {
            g_lockArmed = false;
            LogGuard(L"guard: host visible -> disarm lock cover");
        }
        bool evtSet = UnlockEventSet();
        bool consent = inLock && ForegroundIsConsent();
        bool allow = false;
        bool grace = false;
        if (inLock) {
            bool confirmed = !bootDone || evtSet || g_lockArmed;
            bool base = !hostVisible && !consent;
            if (confirmed) {
                allow = base && !g_sessionHostSeen;
            } else if (graceArmed && inLockSince && now - inLockSince < graceMs) {
                // grace window: we were primed before the switch; WTS LOCK has not arrived yet
                grace = base;
                allow = grace;
            }
            if (allow) {
                if (coverStart == 0) {
                    coverStart = now;
                    if (bootDone) LogGuard(L"guard: unlock cover armed (evt=%d armed=%d grace=%d, host not ready)", (int)evtSet, (int)g_lockArmed, (int)grace);
                }
                if (now - coverStart > (ULONGLONG)timeoutMs && !timedOut) {
                    timedOut = true;   // latch: never cover this lock again (the old code set allow=false for a
                                       // single pass only, so the next iteration showed the black cover again
                                       // and the screen stayed black forever when the CP never arrived)
                    LogGuard(L"guard: cover timeout %dms (host never appeared) -> reveal native UI until unlock", timeoutMs);
                }
            } else if (!confirmed) {
                // no confirmed lock (Ctrl+Alt+Del / other Winlogon visit): reset the timeout bookkeeping
                coverStart = 0;
            }
            if (timedOut) allow = false;
        } else {
            // Unlocked or boot: keep the cover shown on the Winlogon desktop as a "primed" window once the
            // boot phase is over.  Winlogon is not the input desktop now, so nothing of it is visible to
            // the user - but when the next lock switches back, the screen is black from the very first frame.
            allow = bootDone;
            coverStart = 0;
            timedOut = false;
            graceArmed = false;
        }
        // Never cover Winlogon with a black window when the credential provider cannot be loaded: the native
        // logon UI is the only thing that would ever appear, and covering it means a black screen with no
        // way in (this is exactly what happened after a clean build left cp_probe\MacLockScreenCP.dll missing).
        if (allow && !CpDllPresent()) {
            if (!cpMissingLogged) {
                cpMissingLogged = true;
                LogGuard(L"guard: cp_probe\\MacLockScreenCP.dll is missing -> NOT covering, native logon UI is shown");
            }
            allow = false;
        } else if (cpMissingLogged) {
            cpMissingLogged = false;
        }
        if (!allow) {
            if (coverShowing) {
                ShowWindow(g_wnd, SW_HIDE);
                coverShowing = false;
                LogGuard(L"guard: cover hidden (inLock=%d bootDone=%d evt=%d armed=%d host=%d consent=%d grace=%d)",
                         (int)inLock, (int)bootDone, (int)evtSet, (int)g_lockArmed, (int)hostVisible, (int)consent, (int)grace);
            }
        } else if (!coverShowing) {
            ShowWindow(g_wnd, SW_SHOWNOACTIVATE);
            UpdateWindow(g_wnd);
            coverShowing = true;
            if (inLock) {
                LogGuard(L"guard: cover shown (inLock=%d boot=%d evt=%d armed=%d grace=%d)", (int)inLock, (int)!bootDone, (int)evtSet, (int)g_lockArmed, (int)grace);
            } else {
                LogGuard(L"guard: cover primed on Winlogon desktop (invisible while unlocked)");
            }
        }
        if (allow && coverShowing && inLock) {
            // While a lock cover is up keep re-asserting topmost at a very high rate: LogonUI creates its
            // own top-most window on this desktop ~150 ms after the switch, and it must never cover us.
            if (now - lastTopmost >= 2) {
                // Re-check the host right before re-topping: if the lock UI became visible in the last
                // millisecond, hide the cover immediately instead of pushing it above the UI once more.
                HWND h2 = FindWindowW(kHostClass, nullptr);
                if (h2 && IsWindowVisible(h2)) {
                    ShowWindow(g_wnd, SW_HIDE);
                    coverShowing = false;
                    lastTopmost = now;
                    LogGuard(L"guard: host visible during topmost loop -> cover hidden immediately");
                } else {
                    ::SetWindowPos(g_wnd, HWND_TOPMOST, vx, vy, vw, vh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    lastTopmost = now;
                    LogAboveCoverIfChanged(g_wnd);
                }
            }
        } else if (allow && coverShowing && now - lastTopmost >= 1000) {
            ::SetWindowPos(g_wnd, HWND_TOPMOST, vx, vy, vw, vh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            lastTopmost = now;
        }
        if (!inLock && bootDone) MaybeSpawnWarmHost();
        if (inLock) Sleep(1); // fast polling only while the Winlogon desktop is the input desktop
        else MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT); // wake immediately on WTS notifications
    }
    return 0;
}

// ------------------------------------------------------------------ launcher / service

static bool EnablePriv(const wchar_t* name)
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    LUID luid = {};
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, name, &luid)) {
        TOKEN_PRIVILEGES tp = {};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok);
    return ok;
}

static DWORD FindWinlogonPid(DWORD* outSid)
{
    DWORD activeSid = WTSGetActiveConsoleSessionId();
    DWORD firstPid = 0, firstSid = 0, activePid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"winlogon.exe") != 0) continue;
            DWORD sid = 0;
            if (!ProcessIdToSessionId(pe.th32ProcessID, &sid) || sid == 0) continue;
            if (!firstPid) { firstPid = pe.th32ProcessID; firstSid = sid; }
            if (sid == activeSid) { activePid = pe.th32ProcessID; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    if (activePid) { *outSid = activeSid; return activePid; }
    if (firstPid) { *outSid = firstSid; return firstPid; }
    return 0;
}

static int LauncherMain()
{
    LogGuard(L"launcher: start, waiting for winlogon...");
    DeleteFileW(kBootDoneFlag); // a new service start begins a new boot phase
    EnablePriv(SE_DEBUG_NAME);
    EnablePriv(SE_ASSIGNPRIMARYTOKEN_NAME);
    EnablePriv(SE_INCREASE_QUOTA_NAME);
    EnablePriv(SE_TCB_NAME);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    for (;;) {
        DWORD sid = 0;
        DWORD wlPid = FindWinlogonPid(&sid);
        if (wlPid) {
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, wlPid);
            HANDLE hTok = nullptr;
            if (hProc && OpenProcessToken(hProc, TOKEN_DUPLICATE | TOKEN_QUERY, &hTok)) {
                HANDLE hDup = nullptr;
                if (DuplicateTokenEx(hTok, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &hDup)) {
                    wchar_t cmd[MAX_PATH + 32];
                    _snwprintf(cmd, MAX_PATH + 31, L"\"%s\" --guard", exe);
                    STARTUPINFOW si = {};
                    si.cb = sizeof(si);
                    si.lpDesktop = (LPWSTR)L"WinSta0\\Winlogon";
                    PROCESS_INFORMATION pi = {};
                    if (CreateProcessAsUserW(hDup, exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                        LogGuard(L"launcher: spawned guard pid=%lu in winlogon pid=%lu sid=%lu", pi.dwProcessId, wlPid, sid);
                        CloseHandle(pi.hThread);
                        WaitForSingleObject(pi.hProcess, INFINITE);
                        DWORD ec = 0;
                        GetExitCodeProcess(pi.hProcess, &ec);
                        LogGuard(L"launcher: guard exited ec=%lu -> respawn", ec);
                        CloseHandle(pi.hProcess);
                    } else {
                        LogGuard(L"launcher: CreateProcessAsUser failed err=%lu (winlogon pid=%lu)", GetLastError(), wlPid);
                    }
                    CloseHandle(hDup);
                } else {
                    LogGuard(L"launcher: DuplicateTokenEx failed err=%lu", GetLastError());
                }
                CloseHandle(hTok);
            } else {
                LogGuard(L"launcher: open winlogon token failed err=%lu", GetLastError());
            }
            if (hProc) CloseHandle(hProc);
        }
        Sleep(500);
    }
    return 0;
}

static SERVICE_STATUS_HANDLE g_ssh = nullptr;
static SERVICE_STATUS g_ss = {};

static void WINAPI SvcCtrlHandler(DWORD code)
{
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN) {
        g_ss.dwCurrentState = SERVICE_STOPPED;
        SetServiceStatus(g_ssh, &g_ss);
        ExitProcess(0);
    }
}

static void WINAPI SvcMain(DWORD, LPWSTR*)
{
    g_ssh = RegisterServiceCtrlHandlerW(kServiceName, SvcCtrlHandler);
    if (!g_ssh) return;
    g_ss.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ss.dwCurrentState = SERVICE_RUNNING;
    g_ss.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    g_ss.dwWin32ExitCode = 0;
    SetServiceStatus(g_ssh, &g_ss);
    LogGuard(L"service: running");
    LauncherMain();
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR cmdLine, int)
{
    CreateDirectoryW(L"C:\\ProgramData\\MacLockScreen", nullptr);
    if (cmdLine && wcsstr(cmdLine, L"--guard")) return GuardMain();
    if (cmdLine && wcsstr(cmdLine, L"--service")) {
        SERVICE_TABLE_ENTRYW tbl[] = { { (LPWSTR)kServiceName, SvcMain }, { nullptr, nullptr } };
        StartServiceCtrlDispatcherW(tbl);
        return 0;
    }
    return LauncherMain();
}
