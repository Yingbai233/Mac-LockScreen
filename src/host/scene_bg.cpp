// SceneBg: live Wallpaper Engine "Scene" wallpaper rendering.
//
// The rendering engine is WebWallGL (MIT, npm "webwallgl" 3.5.1, https://github.com/oneincase/webwallgl),
// the same engine the DSH plugin dsh-plugin-wallpaper-engine uses for live scenes. The engine is a
// browser WebGL2 library, so the host embeds WebView2 running web/scene.html and receives JPEG frames
// of the rendered canvas through the WebView2 web-message channel.
//
//   host exe dir \ web \ scene.html + webwallgl.global.min.js   (the page + engine)
//   loopback HTTP server:  /scene.html, /webwallgl.global.min.js  -> web dir
//                          /wp/<relative>                         -> wallpaper folder (scene.pkg...)
//   WebView2 window is placed far off-screen and never shown on the desktop; Chromium background /
//   occlusion throttling is disabled through --disable-backgrounding-occluded-windows etc., and the
//   baked-in "refuse to run as SYSTEM" check is bypassed with --allow-run-as-system (the lock screen
//   host runs as SYSTEM on WinSta0\Winlogon).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincodec.h>
#include <emmintrin.h>
#include <wrl.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>

#include "host/scene_bg.h"
#include "common/util.h"

#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <deque>
#include <functional>
#include <thread>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

// Always-on diagnostic trace for the scene wallpaper (independent of config log=1, which is off by
// default): %ProgramData%\MacLockScreen\scene_trace.log, UTF-16LE like the host logs. Very low
// volume: engine lifecycle, WebView2 process failures, page errors and a frame count every 60
// frames. Used to diagnose "moves for a while then freezes".
void SceneTrace(const wchar_t* fmt, ...) {
    wchar_t msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[1200];
    swprintf_s(line, _countof(line), L"[%02d:%02d:%02d.%03d pid=%lu tid=%lu] %s\r\n", st.wHour, st.wMinute, st.wSecond,
               st.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId(), msg);
    static SRWLOCK lk = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lk);
    HANDLE h = CreateFileW(L"C:\\ProgramData\\MacLockScreen\\scene_trace.log", FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        SetFilePointer(h, 0, nullptr, FILE_END);
        DWORD wr = 0;
        WriteFile(h, line, (DWORD)(wcslen(line) * sizeof(wchar_t)), &wr, nullptr);
        CloseHandle(h);
    }
    ReleaseSRWLockExclusive(&lk);
}

void DeleteDirTree(const std::wstring& dir) {
    if (dir.empty()) return;
    wchar_t pat[MAX_PATH + 8];
    swprintf_s(pat, L"%s\\*", dir.c_str());
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring p = PathJoin(dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                DeleteDirTree(p);
            } else {
                SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(p.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

std::wstring DirOfFilePath(const std::wstring& path) {
    size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? L"" : path.substr(0, p);
}

std::string UrlDecodePath(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '%' && i + 2 < in.size()) {
            auto hex = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            int a = hex(in[i + 1]), b = hex(in[i + 2]);
            if (a >= 0 && b >= 0) {
                out.push_back((char)((a << 4) | b));
                i += 2;
                continue;
            }
        }
        out.push_back(c);
    }
    return out;
}

std::wstring WidenAscii(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

const char* MimeOf(const std::wstring& path) {
    size_t d = path.find_last_of(L'.');
    std::wstring e = d == std::wstring::npos ? L"" : ToLower(path.substr(d));
    if (e == L".html" || e == L".htm") return "text/html; charset=utf-8";
    if (e == L".js" || e == L".mjs") return "application/javascript; charset=utf-8";
    if (e == L".json") return "application/json; charset=utf-8";
    if (e == L".jpg" || e == L".jpeg") return "image/jpeg";
    if (e == L".png") return "image/png";
    if (e == L".gif") return "image/gif";
    if (e == L".webp") return "image/webp";
    if (e == L".bmp") return "image/bmp";
    if (e == L".svg") return "image/svg+xml";
    if (e == L".mp4" || e == L".m4v") return "video/mp4";
    if (e == L".webm") return "video/webm";
    if (e == L".mov") return "video/quicktime";
    if (e == L".mp3") return "audio/mpeg";
    if (e == L".ogg" || e == L".oga") return "audio/ogg";
    if (e == L".wav") return "audio/wav";
    if (e == L".ttf") return "font/ttf";
    if (e == L".otf") return "font/otf";
    if (e == L".woff") return "font/woff";
    if (e == L".woff2") return "font/woff2";
    if (e == L".txt" || e == L".xml" || e == L".ini") return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

// Minimal loopback HTTP file server: WebView2 pages cannot fetch file:// URLs, and a (same-origin)
// http://127.0.0.1 origin lets the WebWallGL engine read scene.pkg / textures / project.json exactly
// like it does in the DSH plugin (which also serves media from a loopback origin).
class LoopbackServer {
public:
    ~LoopbackServer() { Stop(); }

    bool Start(const std::wstring& webDir, const std::wstring& wpDir) {
        this->webDir = webDir;
        this->wpDir = wpDir;
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ls == INVALID_SOCKET) return false;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0) return false;
        int len = sizeof(a);
        if (getsockname(ls, (sockaddr*)&a, &len) != 0) return false;
        port = ntohs(a.sin_port);
        if (listen(ls, 16) != 0) return false;
        // A speculative/client socket that connects but never sends a request used to block Handle()
        // forever (the server is single-threaded), which could stall the page load for good.
        DWORD tmo = 3000;
        setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
        setsockopt(ls, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof(tmo));
        th = std::thread([this] { Loop(); });
        return true;
    }

    void Stop() {
        stop = true;
        if (ls != INVALID_SOCKET) {
            closesocket(ls);
            ls = INVALID_SOCKET;
        }
        if (th.joinable()) th.join();
        WSACleanup();
    }

    int port = 0;

private:
    static bool SendAll(SOCKET s, const char* p, size_t n) {
        while (n > 0) {
            int k = send(s, p, (int)(n > 1 << 20 ? 1 << 20 : n), 0);
            if (k <= 0) return false;
            p += k;
            n -= (size_t)k;
        }
        return true;
    }

    void ReplyError(SOCKET c, const char* status, const char* body) {
        char hdr[512];
        int n = snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n%s",
                         status, strlen(body), body);
        if (n > 0) SendAll(c, hdr, (size_t)n);
    }

    void Loop() {
        while (!stop) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(ls, &rfds);
            timeval tv{0, 200000};
            int r = select(0, &rfds, nullptr, nullptr, &tv);
            if (stop) break;
            if (r <= 0) continue;
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET) continue;
            DWORD tmo = 3000;
            setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
            setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof(tmo));
            Handle(c);
            closesocket(c);
        }
    }

    void Handle(SOCKET c) {
        char buf[16384];
        int n = 0;
        while (n < (int)sizeof(buf) - 1) {
            int r = recv(c, buf + n, (int)sizeof(buf) - 1 - n, 0);
            if (r <= 0) break;
            n += r;
            buf[n] = 0;
            if (strstr(buf, "\r\n\r\n")) break;
        }
        if (n <= 0) return;
        if (strncmp(buf, "GET ", 4) != 0) {
            ReplyError(c, "405 Method Not Allowed", "only GET");
            return;
        }
        const char* sp = strchr(buf + 4, ' ');
        if (!sp) {
            ReplyError(c, "400 Bad Request", "bad request");
            return;
        }
        std::string path(buf + 4, (size_t)(sp - (buf + 4)));
        size_t q = path.find('?');
        if (q != std::string::npos) path.resize(q);
        path = UrlDecodePath(path);
        std::wstring rel = WidenAscii(path);
        for (auto& ch : rel) if (ch == L'/') ch = L'\\';
        std::wstring file;
        if (rel == L"\\scene.html" || rel == L"\\index.html") {
            file = PathJoin(webDir, L"scene.html");
        } else if (rel == L"\\webwallgl.global.min.js" || rel == L"\\webwallgl.LICENSE.txt") {
            file = PathJoin(webDir, rel.substr(1));
        } else if (rel.compare(0, 4, L"\\wp\\") == 0) {
            std::wstring sub = rel.substr(4);
            if (sub.find(L"..") != std::wstring::npos) sub.clear();
            if (!sub.empty()) file = PathJoin(wpDir, sub);
        }
        if (file.empty()) {
            ReplyError(c, "404 Not Found", "not found");
            return;
        }
        HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            ReplyError(c, "404 Not Found", "not found");
            return;
        }
        LARGE_INTEGER sz{};
        GetFileSizeEx(h, &sz);
        char hdr[512];
        int hn = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\nCache-Control: no-store\r\n"
                          "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                          MimeOf(file), (long long)sz.QuadPart);
        bool ok = hn > 0 && SendAll(c, hdr, (size_t)hn);
        std::vector<char> chunk(1 << 18);
        while (ok) {
            DWORD rd = 0;
            if (!ReadFile(h, chunk.data(), (DWORD)chunk.size(), &rd, nullptr) || rd == 0) break;
            ok = SendAll(c, chunk.data(), rd);
        }
        CloseHandle(h);
    }

    SOCKET ls = INVALID_SOCKET;
    std::thread th;
    std::atomic<bool> stop{false};
    std::wstring webDir, wpDir;
};

} // namespace

struct SceneBg::Impl {
    SceneBg* owner = nullptr;
    HWND hwnd = nullptr;
    int outW = 0, outH = 0;
    int fps = 30;
    std::atomic<bool> paused{false};
    std::wstring sceneDir;
    std::wstring userDataDir;   // per-instance WebView2 user-data folder (deleted again on Stop)
    LoopbackServer server;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> web;
    ComPtr<ICoreWebView2_17> web17;
    ComPtr<ICoreWebView2Environment12> env12;
    ComPtr<ICoreWebView2SharedBuffer> sbuf[4];   // raw RGBA frames, written by the page in place
    BYTE* sbufPtr[4] = {};
    int sbufCount = 0;
    int sbufRawFrames = 0;
    bool sbufFallbackLogged = false;
    EventRegistrationToken msgTok{};
    std::thread worker;
    std::mutex qmu;
    std::condition_variable qcv;
    std::deque<std::string> q;   // base64 JPEG payloads (the part after "base64,")
    std::deque<int> rawq;        // shared-buffer frames waiting for RGBA -> BGRA on the worker
    std::atomic<bool> stop{false};
    std::atomic<unsigned long long> msgCount{0};
    std::atomic<unsigned long long> decoded{0};
    ComPtr<IWICImagingFactory> wic;
    std::atomic<unsigned long long> lastDiagLog{0};
    std::atomic<unsigned long long> lastLog{0};
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static void Worker(Impl* im);
    std::thread ui;
    DWORD uiTid = 0;
    std::atomic<bool> uiReady{false};
    static void UiMain(Impl* im);
};

namespace {

// Canvas ImageData is RGBA; D2D expects premultiplied BGRA with an opaque alpha channel. Do the
// channel exchange and the alpha fill in one streaming pass over the shared buffer. SSE2 processes
// four pixels without changing any of the original scalar formula's bits.
static void ConvertRgbaToOpaqueBgra(const BYTE* src, BYTE* dst, size_t pixels) {
    const __m128i keepGA = _mm_set1_epi32((int)0xFF00FF00u);
    const __m128i redBlue = _mm_set1_epi32(0x00FF00FF);
    const __m128i opaque = _mm_set1_epi32((int)0xFF000000u);
    size_t i = 0;
    for (; i + 4 <= pixels; i += 4) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * 4));
        __m128i rb = _mm_and_si128(v, redBlue);
        __m128i swapped = _mm_or_si128(_mm_slli_epi32(rb, 16), _mm_srli_epi32(rb, 16));
        __m128i out = _mm_or_si128(opaque, _mm_or_si128(_mm_and_si128(v, keepGA), swapped));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 4), out);
    }
    for (; i < pixels; ++i) {
        DWORD v;
        memcpy(&v, src + i * 4, sizeof(v));
        v = (v & 0xFF00FF00u) | ((v & 0x000000FFu) << 16) | ((v >> 16) & 0x000000FFu) | 0xFF000000u;
        memcpy(dst + i * 4, &v, sizeof(v));
    }
}

// base64 payload -> JPEG bytes -> WIC decode+scale -> PBGRA outW*outH*4
bool DecodeFrame(IWICImagingFactory* fac, const std::string& b64, int outW, int outH, std::vector<BYTE>& dst) {
    if (!fac || b64.empty()) return false;
    std::vector<BYTE> jpeg = Base64Decode(b64);
    if (jpeg.size() < 100) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(fac->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(jpeg.data(), (DWORD)jpeg.size()))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(fac->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &dec))) return false;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame(0, &fr))) return false;
    UINT sw = 0, sh = 0;
    fr->GetSize(&sw, &sh);
    ComPtr<IWICBitmapSource> source = fr;
    if ((int)sw != outW || (int)sh != outH) {
        ComPtr<IWICBitmapScaler> sc;
        if (FAILED(fac->CreateBitmapScaler(&sc))) return false;
        if (FAILED(sc->Initialize(fr.Get(), (UINT)outW, (UINT)outH, WICBitmapInterpolationModeFant))) return false;
        source = sc;
    }
    ComPtr<IWICFormatConverter> cv;
    if (FAILED(fac->CreateFormatConverter(&cv))) return false;
    if (FAILED(cv->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom)))
        return false;
    dst.resize((size_t)outW * outH * 4);
    return SUCCEEDED(cv->CopyPixels(nullptr, (UINT)outW * 4, (UINT)dst.size(), dst.data()));
}

} // namespace

void SceneBg::Impl::Worker(SceneBg::Impl* im) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&im->wic));
    if (FAILED(hr)) LogLine(L"scene: WIC factory failed hr=0x%08lX", (unsigned long)hr);
    std::vector<BYTE> dst;
    std::vector<BYTE> raw;
    bool loggedFirst = false;
    while (!im->stop) {
        std::string payload;
        int rawIdx = -1;
        {
            std::unique_lock<std::mutex> lk(im->qmu);
            im->qcv.wait_for(lk, std::chrono::milliseconds(200), [&] {
                return im->stop.load() || !im->rawq.empty() || !im->q.empty();
            });
            if (!im->rawq.empty()) {
                rawIdx = im->rawq.front();
                im->rawq.pop_front();
            } else if (!im->q.empty()) {
                payload = std::move(im->q.front());
                im->q.pop_front();
            } else {
                continue;
            }
        }
        if (rawIdx >= 0) {
            const size_t bytes = (size_t)im->outW * (size_t)im->outH * 4;
            if (rawIdx >= im->sbufCount || !im->sbufPtr[rawIdx] || bytes == 0) continue;
            raw.resize(bytes);
            ConvertRgbaToOpaqueBgra(im->sbufPtr[rawIdx], raw.data(), bytes / 4);
            SceneBg* o = im->owner;
            {
                std::lock_guard<std::mutex> lk(o->mu);
                o->frame.swap(raw);
                o->frameSeq++;
                o->seqA.store(o->frameSeq);
            }
            o->active = true;
            o->lastFrameMs.store(GetTickCount64());
            unsigned long long n = ++o->framesShown;
            int rc = ++im->sbufRawFrames;
            if (rc == 1 || rc % 600 == 0) LogLine(L"scene: frame %llu raw (%dx%d via shared buffer)", n, im->outW, im->outH);
            if (rc == 1 || rc % 60 == 0) SceneTrace(L"raw frame n=%llu (%dx%d)", n, im->outW, im->outH);
            // The WebView2 callback and all COM calls stay on its apartment thread. This small
            // notification only asks that thread to send the ack after the worker has finished
            // reading the shared slot; the page is free to reuse it as soon as the ack arrives.
            if (im->hwnd) PostMessageW(im->hwnd, WM_APP + 0x51, (WPARAM)rawIdx, 0);
            continue;
        }
        if (DecodeFrame(im->wic.Get(), payload, im->outW, im->outH, dst)) {
            SceneBg* o = im->owner;
            {
                std::lock_guard<std::mutex> lk(o->mu);
                o->frame.swap(dst);
                o->frameSeq++;
                o->seqA.store(o->frameSeq);
            }
            o->active = true;
            o->lastFrameMs.store(GetTickCount64());
            unsigned long long n = ++o->framesShown;
            im->decoded++;
            if (!loggedFirst || n % 600 == 0) {
                LogLine(L"scene: frame %llu decoded (%dx%d) msgs=%llu", n, im->outW, im->outH, im->msgCount.load());
                loggedFirst = true;
            }
            if (n == 1 || n % 60 == 0) SceneTrace(L"jpeg frame n=%llu (%dx%d)", n, im->outW, im->outH);
        } else {
            static std::atomic<int> failCount{0};
            if (failCount++ < 5) LogLine(L"scene: frame decode failed (payload %zu chars)", payload.size());
            if (failCount < 5) SceneTrace(L"frame decode failed (payload %zu chars)", payload.size());
        }
    }
    im->wic.Reset();
    CoUninitialize();
}

LRESULT CALLBACK SceneBg::Impl::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        const CREATESTRUCTW* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
    } else if (msg == WM_APP + 0x51) {
        Impl* im = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        int idx = (int)wp;
        if (im && im->web && idx >= 0 && idx < im->sbufCount) {
            wchar_t ack[64];
            swprintf_s(ack, L"{\"t\":\"ack\",\"i\":%d}", idx);
            im->web->PostWebMessageAsJson(ack);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Microsoft::WRL::Callback is not part of the WRL shipped with the Windows SDK for desktop apps,
// so the three WebView2 completion / event handlers are implemented by hand.
template <class TItf>
class ComCallback : public TItf {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(TItf)) {
            *ppv = static_cast<TItf*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    LONG ref = 1;
};

struct EnvCompleted : ComCallback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> {
    std::function<HRESULT(HRESULT, ICoreWebView2Environment*)> fn;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Environment* env) override { return fn ? fn(hr, env) : S_OK; }
};

struct ControllerCompleted : ComCallback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler> {
    std::function<HRESULT(HRESULT, ICoreWebView2Controller*)> fn;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Controller* ctrl) override { return fn ? fn(hr, ctrl) : S_OK; }
};

struct NavCompleted : ComCallback<ICoreWebView2NavigationCompletedEventHandler> {
    std::function<HRESULT(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*)> fn;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) override {
        return fn ? fn(sender, args) : S_OK;
    }
};

struct ProcessFailed : ComCallback<ICoreWebView2ProcessFailedEventHandler> {
    std::function<HRESULT(ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs*)> fn;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2ProcessFailedEventArgs* args) override {
        return fn ? fn(sender, args) : S_OK;
    }
};

struct WebMessageReceived : ComCallback<ICoreWebView2WebMessageReceivedEventHandler> {
    std::function<HRESULT(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*)> fn;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        return fn ? fn(sender, args) : S_OK;
    }
};

void SceneBg::OnWebMessage(const std::wstring& msg) {
    if (!impl) return;
    impl->msgCount++;
    // Cheap type sniffing without a JSON parser: the page always posts {"t":"...", ...}
    size_t tp = msg.find(L"\"t\":\"");
    if (tp == std::wstring::npos) return;
    tp += 5;
    size_t te = msg.find(L'"', tp);
    if (te == std::wstring::npos) return;
    std::wstring type = msg.substr(tp, te - tp);
    if (type == L"frame") {
        size_t dp = msg.find(L"\"d\":\"");
        if (dp == std::wstring::npos) return;
        dp += 5;
        size_t de = msg.rfind(L'"');
        if (de == std::wstring::npos || de <= dp) return;
        std::wstring data = msg.substr(dp, de - dp);
        size_t comma = data.find(L"base64,");
        if (comma == std::wstring::npos) return;
        std::wstring b64w = data.substr(comma + 7);
        std::string b64(b64w.begin(), b64w.end());
        {
            std::lock_guard<std::mutex> lk(impl->qmu);
            while (impl->q.size() >= 3) impl->q.pop_front();   // never fall behind: keep the newest frames
            impl->q.push_back(std::move(b64));
        }
        impl->qcv.notify_one();
        return;
    }
    if (type == L"raw") {
        // Raw pixel frame: the page wrote RGBA straight into one of the shared buffers and only
        // sent a tiny notification. Keep this WebView2 callback short: the worker does the bulk
        // copy, colour conversion and publish, then asks this UI thread to send the slot ack.
        int idx = -1;
        size_t ip = msg.find(L"\"i\":");
        if (ip != std::wstring::npos) idx = _wtoi(msg.c_str() + ip + 4);
        if (idx < 0 || idx >= impl->sbufCount || !impl->sbufPtr[idx] || impl->outW <= 0 || impl->outH <= 0) return;
        {
            std::lock_guard<std::mutex> lk(impl->qmu);
            impl->rawq.push_back(idx);
        }
        impl->qcv.notify_one();
        return;
    }
    // log / diag / loaded / ready ...
    std::wstring text = msg.substr(0, 500);
    if (type == L"diag") {
        // diagnostics can be chatty: at most one line every 2 seconds
        ULONGLONG now = GetTickCount64();
        unsigned long long last = impl->lastDiagLog.load();
        if (now - last < 2000) return;
        impl->lastDiagLog = now;
    }
    LogLine(L"scene page: %s", text.c_str());
    SceneTrace(L"page: %s", text.c_str());
}

void SceneBg::SetPaused(bool p) {
    if (!impl) return;
    if (impl->paused.load() == p) return;
    impl->paused.store(p);
    // Message channel to the page (WebView2 UI thread owns the web object; PostWebMessageAsJson is
    // safe to call from other threads on the same apartment - here we simply post from whoever asks).
    if (impl->web) {
        impl->web->PostWebMessageAsJson(p ? L"{\"t\":\"ctrl\",\"paused\":true}" : L"{\"t\":\"ctrl\",\"paused\":false}");
    }
    LogLine(L"scene: %s", p ? L"paused (lock UI hidden)" : L"resumed");
}

bool SceneBg::Start(const std::wstring& sceneDir, int outW, int outH, int fps) {
    Stop();
    if (!FileExists(PathJoin(sceneDir, L"project.json")) && !FileExists(PathJoin(sceneDir, L"scene.pkg"))) {
        LogLine(L"scene: %s is not a scene wallpaper folder (no project.json / scene.pkg)", sceneDir.c_str());
        return false;
    }
    std::wstring webDir = PathJoin(GetExeDirOf(nullptr), L"web");
    if (!FileExists(PathJoin(webDir, L"scene.html")) || !FileExists(PathJoin(webDir, L"webwallgl.global.min.js"))) {
        LogLine(L"scene: web engine missing in %s", webDir.c_str());
        return false;
    }
    Impl* im = new Impl();
    im->owner = this;
    im->outW = outW;
    im->outH = outH;
    if (fps < 5) fps = 5;
    if (fps > 120) fps = 120;
    im->fps = fps;
    im->sceneDir = sceneDir;
    impl = im;
    w = outW;
    h = outH;
    lastDir = sceneDir;
    lastW = outW;
    lastH = outH;
    lastFps = fps;
    startMs.store(GetTickCount64());
    lastFrameMs.store(0);
    running = true;

    if (!im->server.Start(webDir, sceneDir)) {
        LogLine(L"scene: loopback server failed to start (err=%d)", WSAGetLastError());
        Stop();
        return false;
    }
    LogLine(L"scene: loopback server on 127.0.0.1:%d (web=%s wp=%s)", im->server.port, webDir.c_str(), sceneDir.c_str());
    SceneTrace(L"start: dir=%s out=%dx%d fps=%d", sceneDir.c_str(), outW, outH, fps);

    im->ui = std::thread(SceneBg::Impl::UiMain, im);
    im->worker = std::thread(SceneBg::Impl::Worker, im);
    // Asynchronous start: the WebView2 environment + engine mount takes 1-3 s from warm caches and
    // can take a lot longer on a cold start (first run after boot, antivirus scanning scene.pkg...).
    // Blocking the UI thread here froze the lock screen, and the old 4 s timeout then gave up for
    // good and left a blurry upscaled preview.jpg on screen. Now Start() returns immediately: the
    // host shows the still preview meanwhile and SceneBg::GetBitmap() starts returning frames as
    // soon as the first one arrives (no timeout - the engine may take as long as it needs).
    LogLine(L"scene: started (asynchronous; waiting for the first frame)");
    return true;
}

// The WebView2 (Chromium) browser process does not accept a parent window that lives on the
// Winlogon "secure" desktop: CreateCoreWebView2Controller fails with 0x80070578
// (ERROR_INVALID_WINDOW_HANDLE). The warm lock host runs as SYSTEM on WinSta0\Winlogon, so the
// whole WebView2 - window, environment, controller and its message loop - is created on a dedicated
// thread that switched to the interactive "Default" desktop of the same window station. The page
// window sits at (-4000,-4000), i.e. completely off-screen; when the lock screen is up the
// Default desktop is not displayed anyway. Only the frames travel back (web message -> JPEG ->
// BGRA), the lock UI itself still paints on the Winlogon desktop.
void SceneBg::Impl::UiMain(Impl* im) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    im->uiTid = GetCurrentThreadId();
    HDESK desk = OpenDesktopW(L"Default", 0, FALSE, GENERIC_ALL);
    if (desk) {
        if (!SetThreadDesktop(desk)) LogLine(L"scene: SetThreadDesktop(Default) failed err=%lu", GetLastError());
    } else {
        LogLine(L"scene: OpenDesktop(Default) failed err=%lu -> staying on the current desktop", GetLastError());
    }

    {
        static bool classReady = false;
        if (!classReady) {
            WNDCLASSW wc{};
            wc.lpfnWndProc = &Impl::WndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"MacLockSceneView";
            RegisterClassW(&wc);
            classReady = true;
        }
    }
    im->hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"MacLockSceneView", L"MacLockSceneView", WS_POPUP,
                               -4000, -4000, im->outW, im->outH, nullptr, nullptr, GetModuleHandleW(nullptr), im);
    if (!im->hwnd) {
        LogLine(L"scene: CreateWindowExW failed err=%lu", GetLastError());
        im->uiReady = true;
        if (desk) CloseDesktop(desk);
        CoUninitialize();
        return;
    }
    ShowWindow(im->hwnd, SW_SHOWNOACTIVATE);
    LogLine(L"scene: render window created on the interactive desktop (hwnd=%p)", im->hwnd);

    wchar_t progData[MAX_PATH];
    DWORD pn = GetEnvironmentVariableW(L"ProgramData", progData, MAX_PATH);
    std::wstring userData = (pn && pn < MAX_PATH ? std::wstring(progData) : L"C:\\ProgramData");
    // Unique folder per engine instance: a watchdog Restart() runs in the same process (same pid),
    // and WebView2 cannot create a second environment on a user-data folder that the previous
    // environment is still tearing down (ERROR_INVALID_STATE) - the restart would fail for good.
    static std::atomic<unsigned> sSceneSerial{0};
    unsigned serial = ++sSceneSerial;
    wchar_t pidbuf[48];
    swprintf_s(pidbuf, L"%lu_%u", GetCurrentProcessId(), serial);
    userData = PathJoin(PathJoin(PathJoin(userData, L"MacLockScreen"), L"WebView2"), pidbuf);
    CreateDirRecursive(userData);
    im->userDataDir = userData;
    SceneTrace(L"WebView2 user data: %s", userData.c_str());

    std::wstring args =
        L"--allow-run-as-system --disable-backgrounding-occluded-windows --disable-renderer-backgrounding "
        L"--disable-background-timer-throttling --disable-features=CalculateNativeWinOcclusion,msWebOOUI,msPdfOOUI "
        L"--autoplay-policy=no-user-gesture-required --no-first-run --disable-extensions --disable-sync";
    auto options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (options) options->put_AdditionalBrowserArguments(args.c_str());

    SceneBg* self = im->owner;
    auto* envh = new EnvCompleted();
    envh->fn = [self, im](HRESULT hr2, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(hr2) || !env) {
            LogLine(L"scene: CreateCoreWebView2Environment failed hr=0x%08lX", (unsigned long)hr2);
            return S_OK;
        }
        LogLine(L"scene: WebView2 environment ready");
        env->QueryInterface(IID_PPV_ARGS(&im->env12));
        auto* ctrlh = new ControllerCompleted();
        ctrlh->fn = [self, im](HRESULT hr3, ICoreWebView2Controller* ctrl) -> HRESULT {
            if (FAILED(hr3) || !ctrl) {
                LogLine(L"scene: CreateCoreWebView2Controller failed hr=0x%08lX", (unsigned long)hr3);
                return S_OK;
            }
            im->controller = ctrl;
            ctrl->put_IsVisible(TRUE);
            RECT rc{0, 0, im->outW, im->outH};
            ctrl->put_Bounds(rc);
            ctrl->put_ZoomFactor(1.0);
            ctrl->get_CoreWebView2(&im->web);
            if (!im->web) return S_OK;
            ComPtr<ICoreWebView2Settings> st;
            if (SUCCEEDED(im->web->get_Settings(&st)) && st) {
                st->put_AreDefaultContextMenusEnabled(FALSE);
                st->put_IsStatusBarEnabled(FALSE);
                st->put_AreDevToolsEnabled(FALSE);
                st->put_IsZoomControlEnabled(FALSE);
            }
            auto* msgh = new WebMessageReceived();
            msgh->fn = [self](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR s = nullptr;
                if (SUCCEEDED(args->TryGetWebMessageAsString(&s)) && s) {
                    self->OnWebMessage(s);
                    CoTaskMemFree(s);
                }
                return S_OK;
            };
            msgh->AddRef();
            im->web->add_WebMessageReceived(msgh, &im->msgTok);
            msgh->Release();
            auto* pfh = new ProcessFailed();
            pfh->fn = [](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* pf) -> HRESULT {
                COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
                if (pf) pf->get_ProcessFailedKind(&kind);
                LogLine(L"scene: WebView2 process failed (kind=%d) -> watchdog will restart the engine", (int)kind);
                SceneTrace(L"WebView2 process failed (kind=%d)", (int)kind);
                return S_OK;
            };
            pfh->AddRef();
            EventRegistrationToken pfTok{};
            im->web->add_ProcessFailed(pfh, &pfTok);
            pfh->Release();
            im->web.As(&im->web17);
            // Once the page has loaded, hand it a few shared pixel buffers. The page writes raw RGBA
            // frames straight into them (no JPEG / base64) and only posts a tiny "raw" notification.
            auto* navh = new NavCompleted();
            navh->fn = [im](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* navArgs) -> HRESULT {
                if (!im->web17 || !im->env12 || im->sbufCount > 0) return S_OK;
                BOOL ok = FALSE;
                if (navArgs && SUCCEEDED(navArgs->get_IsSuccess(&ok)) && !ok) return S_OK;
                const size_t bytes = (size_t)im->outW * (size_t)im->outH * 4;
                for (int i = 0; i < 4; i++) {
                    ComPtr<ICoreWebView2SharedBuffer> sb;
                    if (FAILED(im->env12->CreateSharedBuffer((UINT64)bytes, &sb)) || !sb) break;
                    BYTE* ptr = nullptr;
                    if (FAILED(sb->get_Buffer(&ptr)) || !ptr) break;
                    wchar_t j[64];
                    swprintf_s(j, L"{\"t\":\"buf\",\"i\":%d}", i);
                    HRESULT bhr = im->web17->PostSharedBufferToScript(sb.Get(), COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_WRITE, j);
                    if (FAILED(bhr)) {
                        LogLine(L"scene: PostSharedBufferToScript failed hr=0x%08lX (using JPEG frames)", (unsigned long)bhr);
                        break;
                    }
                    im->sbuf[i] = sb;
                    im->sbufPtr[i] = ptr;
                    im->sbufCount = i + 1;
                }
                LogLine(L"scene: shared pixel buffers posted: %d x %zu bytes (%dx%d)", im->sbufCount, bytes, im->outW, im->outH);
                return S_OK;
            };
            navh->AddRef();
            EventRegistrationToken navTok{};
            im->web->add_NavigationCompleted(navh, &navTok);
            navh->Release();
            wchar_t url[200];
            swprintf_s(url, L"http://127.0.0.1:%d/scene.html?fps=%d", im->server.port, im->fps);
            LogLine(L"scene: navigating to %s", url);
            im->web->Navigate(url);
            return S_OK;
        };
        ctrlh->AddRef();
        env->CreateCoreWebView2Controller(im->hwnd, ctrlh);
        ctrlh->Release();
        return S_OK;
    };
    envh->AddRef();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), options.Get(), envh);
    envh->Release();
    if (FAILED(hr)) LogLine(L"scene: CreateCoreWebView2EnvironmentWithOptions failed hr=0x%08lX", (unsigned long)hr);
    im->uiReady = true;

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (im->controller) im->controller->Close();
    im->controller.Reset();
    im->web.Reset();
    if (im->hwnd) {
        DestroyWindow(im->hwnd);
        im->hwnd = nullptr;
    }
    if (desk) CloseDesktop(desk);
    CoUninitialize();
}

bool SceneBg::Stalled(ULONGLONG now) {
    if (!running.load() || !impl) return false;
    ULONGLONG s = startMs.load();
    ULONGLONG f = lastFrameMs.load();
    if (f >= s) return now - f > 4000;    // was live -> >4 s without a new frame
    return now - s > 25000;               // never produced a frame yet (slow cold load)
}

bool SceneBg::Restart() {
    if (lastDir.empty()) return false;
    LogLine(L"scene: watchdog is restarting the scene engine (dir=%s)", lastDir.c_str());
    SceneTrace(L"watchdog Restart()");
    return Start(lastDir, lastW, lastH, lastFps);
}

void SceneBg::Stop() {
    running = false;
    if (!impl) return;
    Impl* im = impl;
    impl = nullptr;
    SceneTrace(L"stop: framesShown=%llu", framesShown.load());
    im->stop = true;
    im->qcv.notify_all();
    im->server.Stop();
    // The worker only reads the shared slots and posts acknowledgements. Drain it while the UI
    // thread (which owns the WebView2 objects and the window) is still alive.
    if (im->worker.joinable()) im->worker.join();
    if (im->ui.joinable()) {
        if (im->uiTid) PostThreadMessageW(im->uiTid, WM_QUIT, 0, 0);
        im->ui.join();
    }
    for (int i = 0; i < 4; i++) { im->sbuf[i].Reset(); im->sbufPtr[i] = nullptr; }
    im->sbufCount = 0;
    if (!im->userDataDir.empty()) DeleteDirTree(im->userDataDir);   // best effort
    delete im;
    {
        std::lock_guard<std::mutex> lk(mu);
        frame.clear();
        frameSeq = 0;
    }
    seqA.store(0);
    active = false;
    framesShown = 0;
    bitmap.Reset();
    appliedSeq = 0;
    w = 0;
    h = 0;
}

ID2D1Bitmap1* SceneBg::GetBitmap(ID2D1DeviceContext* dc) {
    if (!dc) return nullptr;
    if (!bitmap) {
        int bw = w.load(), bh = h.load();
        if (bw <= 0 || bh <= 0) return nullptr;
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        HRESULT hr = dc->CreateBitmap(D2D1::SizeU((UINT32)bw, (UINT32)bh), nullptr, 0, &props, &bitmap);
        if (FAILED(hr) || !bitmap) {
            LogLine(L"scene: CreateBitmap failed hr=0x%08lX", (unsigned long)hr);
            return nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> lk(mu);
        if (frameSeq != appliedSeq && !frame.empty()) {
            int bw = w.load(), bh = h.load();
            if (frame.size() >= (size_t)bw * bh * 4) {
                HRESULT hr = bitmap->CopyFromMemory(nullptr, frame.data(), (UINT32)bw * 4);
                if (SUCCEEDED(hr)) appliedSeq = frameSeq;
                else LogLine(L"scene: CopyFromMemory failed hr=0x%08lX", (unsigned long)hr);
            }
        }
        // Nothing uploaded yet (async start still loading the engine): tell the caller so it keeps
        // drawing the still fallback picture instead of an empty bitmap.
        if (appliedSeq == 0) return nullptr;
    }
    return bitmap.Get();
}

bool SceneBg::CopyFrame(std::vector<BYTE>& out, int& outW, int& outH) {
    std::lock_guard<std::mutex> lk(mu);
    if (frame.empty() || frameSeq == 0) return false;
    out = frame;
    outW = w.load();
    outH = h.load();
    return true;
}

bool SceneBg::CopyFrameRegion(int x, int y, int rw, int rh, int outW, int outH, std::vector<BYTE>& out) {
    std::lock_guard<std::mutex> lk(mu);
    if (frame.empty() || frameSeq == 0 || rw <= 0 || rh <= 0 || outW <= 0 || outH <= 0) return false;
    int fw = w.load(), fh = h.load();
    if (fw < 2 || fh < 2 || frame.size() < (size_t)fw * fh * 4) return false;
    out.resize((size_t)rw * rh * 4);
    const BYTE* src = frame.data();
    for (int j = 0; j < rh; ++j) {
        float fy = ((float)(y + j) + 0.5f) / (float)outH * fh - 0.5f;
        int iy = (int)floorf(fy);
        float wy = fy - iy;
        if (iy < 0) { iy = 0; wy = 0.0f; }
        if (iy > fh - 2) { iy = fh - 2; if (fy >= fh - 1) wy = 1.0f; }
        BYTE* dst = out.data() + (size_t)j * rw * 4;
        const BYTE* r0 = src + (size_t)iy * fw * 4;
        const BYTE* r1 = src + (size_t)(iy + 1) * fw * 4;
        for (int i = 0; i < rw; ++i) {
            float fx = ((float)(x + i) + 0.5f) / (float)outW * fw - 0.5f;
            int ix = (int)floorf(fx);
            float wx = fx - ix;
            if (ix < 0) { ix = 0; wx = 0.0f; }
            if (ix > fw - 2) { ix = fw - 2; if (fx >= fw - 1) wx = 1.0f; }
            const BYTE* p0 = r0 + (size_t)ix * 4;
            const BYTE* p1 = r1 + (size_t)ix * 4;
            BYTE* q = dst + (size_t)i * 4;
            for (int c = 0; c < 4; ++c) {
                float top = p0[c] + (p0[4 + c] - p0[c]) * wx;
                float bot = p1[c] + (p1[4 + c] - p1[c]) * wx;
                q[c] = (BYTE)(top + (bot - top) * wy + 0.5f);
            }
            q[3] = 255;
        }
    }
    return true;
}
