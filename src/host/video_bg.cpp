#include "host/video_bg.h"
#include "common/util.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <cstring>
#include <emmintrin.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

// Copy a decoded RGB32 row into the lock-window buffer and force its fourth byte opaque. The
// hardware decoder leaves that padding byte at zero. SSE2 does four pixels per move and ORs only
// the alpha lanes, so BGR bits are byte-for-byte identical to the old memcpy + scalar alpha fill.
static void CopyRgb32RowOpaque(BYTE* dst, const BYTE* src, int pixels) {
    const __m128i opaque = _mm_set1_epi32((int)0xFF000000u);
    int x = 0;
    for (; x + 4 <= pixels; x += 4) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (size_t)x * 4));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (size_t)x * 4), _mm_or_si128(v, opaque));
    }
    for (; x < pixels; ++x) {
        const BYTE* s = src + (size_t)x * 4;
        BYTE* d = dst + (size_t)x * 4;
        d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
    }
}

// Sleep in small slices so Stop() is responsive.
static void SleepWhile(std::atomic<bool>& stopReq, int ms) {
    ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
    while (!stopReq.load()) {
        ULONGLONG now = GetTickCount64();
        if (now >= end) break;
        ULONGLONG left = end - now;
        Sleep(left > 10 ? 10 : (DWORD)left);
    }
}

// Presentation pacing: wait on a high-resolution waitable timer in short slices so Stop stays
// responsive. The old millisecond sleep was quantised by GetTickCount64's ~15.6 ms clock, which
// could delay a 33 ms video frame by most of a frame interval. If the timer is unavailable the
// loop still waits on QPC and falls back to a short Sleep; it never publishes ahead of target.
static bool WaitUntilQpc(std::atomic<bool>& stopReq, LONGLONG target, LONGLONG qpf, HANDLE timer) {
    const LONGLONG maxSlice = qpf / 100;   // at most 10 ms between stop checks
    while (!stopReq.load()) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        LONGLONG left = target - now.QuadPart;
        if (left <= 0) return true;
        if (timer) {
            LONGLONG slice = left < maxSlice ? left : maxSlice;
            LARGE_INTEGER due;
            due.QuadPart = -(slice * 10000000LL / qpf);
            if (due.QuadPart == 0) due.QuadPart = -1;
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer, INFINITE);
                continue;
            }
        }
        int ms = (int)((left * 1000LL + qpf - 1) / qpf);
        if (ms < 1) ms = 1;
        if (ms > 10) ms = 10;
        Sleep((DWORD)ms);
    }
    return false;
}

bool VideoBg::Start(const std::wstring& path, int outW, int outH, int fps) {
    Stop();
    if (path.empty() || outW <= 0 || outH <= 0) return false;
    if (fps < 5) fps = 5;
    if (fps > 120) fps = 120;
    fpsCap.store(fps);
    paused.store(false);
    w.store(outW);
    h.store(outH);
    stopReq.store(false);
    running.store(true);
    active.store(false);
    framesShown.store(0);
    frameSeq = 0;
    seqA.store(0);
    cx0.store(0.0f); cy0.store(0.0f); cx1.store(1.0f); cy1.store(1.0f);
    appliedSeq = 0;
    bitmap.Reset();
    th = std::thread(&VideoBg::ThreadMain, this, path);
    return true;
}

void VideoBg::Stop() {
    stopReq.store(true);
    if (th.joinable()) th.join();
    running.store(false);
    active.store(false);
    {
        std::lock_guard<std::mutex> lk(mu);
        frame.clear();
        frame.shrink_to_fit();
        frameSeq = 0;
    }
    seqA.store(0);
    bitmap.Reset();
    appliedSeq = 0;
}

void VideoBg::ThreadMain(std::wstring path) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    unsigned long long shown = 0;
    ULONGLONG lastLog = GetTickCount64();
    int loops = 0;
    // Hardware decoding (what Wallpaper Engine / every player does): hand the source reader a
    // D3D11 device manager so H.264/HEVC is decoded by the GPU (DXVA2) instead of eating several
    // CPU cores in software. If any piece is unavailable the reader is built without it.
    IMFDXGIDeviceManager* hwMgr = nullptr;
    ID3D11Device* hwDev = nullptr;
    ID3D11DeviceContext* hwCtx = nullptr;
    bool hwDisabled = false;
    {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        HRESULT hrDev = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
            D3D11_SDK_VERSION, &hwDev, &fl, &hwCtx);
        if (FAILED(hrDev) || !hwDev || !hwCtx) {
            LogLine(L"video: no D3D11 video device (hr=0x%08lX) -> software decoding", (unsigned long)hrDev);
        } else {
            ComPtr<ID3D10Multithread> mt;
            if (SUCCEEDED(hwCtx->QueryInterface(IID_PPV_ARGS(&mt))) && mt) mt->SetMultithreadProtected(TRUE);
            UINT token = 0;
            HRESULT hrm = MFCreateDXGIDeviceManager(&token, &hwMgr);
            if (FAILED(hrm) || !hwMgr || FAILED(hwMgr->ResetDevice(hwDev, token))) {
                LogLine(L"video: D3D device manager failed (hr=0x%08lX) -> software decoding", (unsigned long)hrm);
                if (hwMgr) { hwMgr->Release(); hwMgr = nullptr; }
            } else {
                LogLine(L"video: D3D11 video device manager ready (hardware decoding requested)");
            }
        }
    }
    // Loop the clip forever: when the source reports end-of-stream we release the source reader and
    // build a fresh one from the start (SetCurrentPosition on an EOS reader was unreliable: playback
    // simply stopped at the end of the first pass).
    HANDLE paceTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    while (!stopReq.load()) {
        IMFSourceReader* reader = nullptr;
        HRESULT hr = E_FAIL;
        // Advanced video processing is what lets the source reader scale the decoder's native frames
        // (e.g. 4K) down to the lock-window size while converting to RGB32. Older systems may reject
        // the attribute, so fall back to plain video processing (we then scale the frames ourselves).
        for (int mode = 0; mode < 2 && FAILED(hr); ++mode) {
            IMFAttributes* attrs = nullptr;
            if (SUCCEEDED(MFCreateAttributes(&attrs, 4)) && attrs) {
                attrs->SetUINT32(mode == 0 ? MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING
                                           : MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING,
                                 TRUE);
                if (hwMgr && !hwDisabled) {
                    attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, hwMgr);
                    // The decoder runs on the GPU through the device manager. Note: hardware-decoded
                    // RGB32 frames come back with alpha = 0 (the 4th byte is only padding), which
                    // used to render as a blown-out white picture with premultiplied D2D bitmaps —
                    // the copy loop below now forces alpha = 255.
                }
            }
            hr = MFCreateSourceReaderFromURL(path.c_str(), attrs, &reader);
            if (attrs) attrs->Release();
            if (SUCCEEDED(hr) && reader)
                LogLine(L"video: source reader created (%s video processing, %s)", mode == 0 ? L"advanced" : L"basic",
                        (hwMgr && !hwDisabled) ? L"hardware decode requested" : L"software decode");
        }
        if (FAILED(hr) && hwMgr && !hwDisabled) {
            LogLine(L"video: reader creation with the D3D manager failed hr=0x%08lX -> software decoding", (unsigned long)hr);
            hwDisabled = true;
            for (int mode = 0; mode < 2 && FAILED(hr); ++mode) {
                IMFAttributes* attrs = nullptr;
                if (SUCCEEDED(MFCreateAttributes(&attrs, 2)) && attrs) {
                    attrs->SetUINT32(mode == 0 ? MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING
                                               : MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
                }
                hr = MFCreateSourceReaderFromURL(path.c_str(), attrs, &reader);
                if (attrs) attrs->Release();
            }
        }
        if (FAILED(hr)) {
            LogLine(L"video: create with processing attrs failed hr=0x%08lX, retrying without", (unsigned long)hr);
            hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader);
        }
        if (FAILED(hr) || !reader) {
            LogLine(L"video: MFCreateSourceReaderFromURL failed hr=0x%08lX path=%s", (unsigned long)hr, path.c_str());
            running.store(false);
            CoUninitialize();
            return;
        }
        reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

        int fw = w.load(), fh = h.load();
        // Ask for RGB32 frames scaled to the lock window size (the video processor MFT does the scaling).
        bool configured = false;
        for (int attempt = 0; attempt < 2 && !configured; ++attempt) {
            IMFMediaType* mt = nullptr;
            if (FAILED(MFCreateMediaType(&mt))) break;
            mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
            if (attempt == 0) MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, (UINT32)fw, (UINT32)fh);
            hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
            mt->Release();
            if (SUCCEEDED(hr)) { configured = true; break; }
        }
        if (!configured) {
            LogLine(L"video: SetCurrentMediaType(RGB32) failed hr=0x%08lX, trying native decode", (unsigned long)hr);
            // Last resort: let the reader pick its default uncompressed format.
            IMFMediaType* mt = nullptr;
            if (SUCCEEDED(reader->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &mt)) && mt) {
                hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
                mt->Release();
                configured = SUCCEEDED(hr);
            }
        }
        if (!configured) {
            if (hwMgr && !hwDisabled) {
                LogLine(L"video: hardware decode path could not configure RGB32 output -> retry with software decoding");
                hwDisabled = true;
                reader->Release();
                continue;
            }
            LogLine(L"video: could not configure output for %s", path.c_str());
            reader->Release();
            running.store(false);
            CoUninitialize();
            return;
        }

        // Read back the actual output format (size + stride).
        IMFMediaType* cur = nullptr;
        if (SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
            UINT32 aw = 0, ah = 0;
            if (SUCCEEDED(MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &aw, &ah)) && aw && ah) {
                if ((int)aw != w.load() || (int)ah != h.load()) {
                    LogLine(L"video: actual frame size %ux%u (requested %dx%d) -> downscaling in the worker", aw, ah,
                            w.load(), h.load());
                    fw = (int)aw;
                    fh = (int)ah;
                }
            }
            cur->Release();
        }
        LogLine(L"video: playing %s (%dx%d)%s", path.c_str(), fw, fh, loops > 0 ? L" [loop]" : L"");
        // Media Foundation's video processor fits the source into the requested frame size with
        // the source aspect ratio preserved (black bars on the short axis). Remember the content
        // rectangle so the UI can crop to the picture (cover-fill) instead of showing the bars.
        {
            UINT32 nw = 0, nh = 0;
            IMFMediaType* nat = nullptr;
            if (SUCCEEDED(reader->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nat)) && nat) {
                MFGetAttributeSize(nat, MF_MT_FRAME_SIZE, &nw, &nh);
                nat->Release();
            }
            float a0 = 0.0f, b0 = 0.0f, a1 = 1.0f, b1 = 1.0f;
            if (nw > 0 && nh > 0 && fw > 0 && fh > 0) {
                float ar = (float)nw / (float)nh, fr = (float)fw / (float)fh;
                float cw = 1.0f, ch = 1.0f;
                if (ar > fr) ch = fr / ar;
                else if (ar < fr) cw = ar / fr;
                a0 = (1.0f - cw) * 0.5f; a1 = a0 + cw;
                b0 = (1.0f - ch) * 0.5f; b1 = b0 + ch;
                LogLine(L"video: source %ux%u -> content rect %.3f..%.3f x %.3f..%.3f inside the %dx%d frame", nw, nh,
                        a0, a1, b0, b1, fw, fh);
            }
            cx0.store(a0); cy0.store(b0); cx1.store(a1); cy1.store(b1);
        }

        LARGE_INTEGER qpf;
        QueryPerformanceFrequency(&qpf);
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        const int ow = w.load(), oh = h.load();
        std::vector<BYTE> local((size_t)ow * oh * 4);
        ULONGLONG lastShownMs = 0;
        LARGE_INTEGER lastShownQ = {};
        bool eos = false;
        ULONGLONG pausedSince = 0;

        while (!stopReq.load()) {
            if (paused.load()) {
                if (!pausedSince) pausedSince = GetTickCount64();
                SleepWhile(stopReq, 10);
                continue;
            }
            if (pausedSince) {
                // Resume where we left off: shift the playback clock forward by the paused duration.
                ULONGLONG d = GetTickCount64() - pausedSince;
                t0.QuadPart += (LONGLONG)(d * (ULONGLONG)qpf.QuadPart / 1000ULL);
                pausedSince = 0;
            }
            DWORD idx = 0, flags = 0;
            LONGLONG ts = 0;
            IMFSample* sample = nullptr;
            hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &sample);
            if (FAILED(hr)) {
                LogLine(L"video: ReadSample failed hr=0x%08lX", (unsigned long)hr);
                break;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (sample) sample->Release();
                eos = true;
                break;
            }
            if (!sample) { SleepWhile(stopReq, 1); continue; }

            // Decode to a contiguous RGB32 buffer and copy it row by row (pitch may be padded).
            IMFMediaBuffer* buf = nullptr;
            bool haveFrame = false;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                BYTE* data = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(buf->Lock(&data, nullptr, &len)) && data && len >= (DWORD)(fw * fh * 4)) {
                    UINT pitch = len / (DWORD)fh;
                    if (fw == ow && fh == oh) {
                        for (int y = 0; y < oh; ++y) {
                            CopyRgb32RowOpaque(local.data() + (size_t)y * ow * 4, data + (size_t)y * pitch, ow);
                        }
                    } else {
                        // The decoder delivered a bigger frame than the lock window (e.g. 4K source):
                        // box-downscale to the window size here (BGRA) so the UI thread copies stay small.
                        for (int y = 0; y < oh; ++y) {
                            int sy0 = (int)((long long)y * fh / oh), sy1 = (int)((long long)(y + 1) * fh / oh);
                            if (sy1 <= sy0) sy1 = sy0 + 1;
                            if (sy1 > fh) sy1 = fh;
                            BYTE* dst = local.data() + (size_t)y * ow * 4;
                            for (int x = 0; x < ow; ++x) {
                                int sx0 = (int)((long long)x * fw / ow), sx1 = (int)((long long)(x + 1) * fw / ow);
                                if (sx1 <= sx0) sx1 = sx0 + 1;
                                if (sx1 > fw) sx1 = fw;
                                unsigned b = 0, g = 0, r = 0, n = 0;
                                for (int yy = sy0; yy < sy1; ++yy) {
                                    const BYTE* p = data + (size_t)yy * pitch + (size_t)sx0 * 4;
                                    for (int xx = sx0; xx < sx1; ++xx, p += 4) {
                                        b += p[0];
                                        g += p[1];
                                        r += p[2];
                                        ++n;
                                    }
                                }
                                dst[x * 4 + 0] = (BYTE)(b / n);
                                dst[x * 4 + 1] = (BYTE)(g / n);
                                dst[x * 4 + 2] = (BYTE)(r / n);
                                dst[x * 4 + 3] = 255;
                            }
                        }
                    }
                    buf->Unlock();
                    haveFrame = true;
                } else if (data) {
                    buf->Unlock();
                }
                buf->Release();
            }
            // Prepare the frame first, then pace its publication against the sample timestamp
            // (100 ns units since loop start). Conversion is no longer added after the deadline.
            if (haveFrame && ts > 0) {
                LONGLONG target = t0.QuadPart + (ts / 10000000LL) * qpf.QuadPart
                                  + ((ts % 10000000LL) * qpf.QuadPart) / 10000000LL;
                WaitUntilQpc(stopReq, target, qpf.QuadPart, paceTimer);
            }
            if (haveFrame) {
                {

                    // Cap the displayed rate at the configured wallpaper frame rate. QPC (not
                    // GetTickCount64, whose ~15.6 ms granularity made a "30 fps" cap really deliver
                    // 15 fps: every second 33 ms frame looked like 31 ms and got skipped).
                    LARGE_INTEGER nowq2;
                    QueryPerformanceCounter(&nowq2);
                    int cap = fpsCap.load();
                    if (cap < 5) cap = 5;
                    if (cap > 120) cap = 120;
                    double intervalMs = 1000.0 / (double)cap;
                    double sinceMs = (double)(nowq2.QuadPart - lastShownQ.QuadPart) * 1000.0 / (double)qpf.QuadPart;
                    if (shown == 0 || sinceMs + 3.0 >= intervalMs) {
                        {
                            std::lock_guard<std::mutex> lk(mu);
                            frame.swap(local);
                            frameSeq++;
                            seqA.store(frameSeq);
                        }
                        // After the very first swap "local" holds the previously empty frame buffer:
                        // make sure it is allocated again for the next downscale pass.
                        if (local.size() != (size_t)ow * oh * 4) local.assign((size_t)ow * oh * 4, 0);
                        lastShownMs = GetTickCount64();
                        lastShownQ = nowq2;
                        shown++;
                        framesShown.store(shown);
                        active.store(true);
                    }
                }
            }
            sample->Release();

            if (GetTickCount64() - lastLog > 15000) {
                lastLog = GetTickCount64();
                LogLine(L"video: %llu frames shown", shown);
            }
        }
        reader->Release();
        if (stopReq.load()) break;
        if (!eos) break;   // read error: do not spin on it
        loops++;
        LogLine(L"video: end of stream -> looping (loop %d, %llu frames shown)", loops, shown);
    }
    if (paceTimer) CloseHandle(paceTimer);
    running.store(false);
    LogLine(L"video: stopped (%llu frames shown)", shown);
    if (hwCtx) hwCtx->Release();
    if (hwDev) hwDev->Release();
    if (hwMgr) hwMgr->Release();
    CoUninitialize();
}

ID2D1Bitmap1* VideoBg::GetBitmap(ID2D1DeviceContext* dc) {
    if (!dc) return nullptr;
    if (!bitmap) {
        int bw = w.load(), bh = h.load();
        if (bw <= 0 || bh <= 0) return nullptr;
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        HRESULT hr = dc->CreateBitmap(D2D1::SizeU((UINT32)bw, (UINT32)bh), nullptr, 0, &props, &bitmap);
        if (FAILED(hr) || !bitmap) {
            LogLine(L"video: CreateBitmap failed hr=0x%08lX", (unsigned long)hr);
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
                else LogLine(L"video: CopyFromMemory failed hr=0x%08lX", (unsigned long)hr);
            }
        }
        // Asynchronous startup: no decoded frame yet means no live bitmap. Returning the freshly
        // allocated (all-black) bitmap hid the high-resolution still fallback until frame #1.
        if (appliedSeq == 0) return nullptr;
    }
    return bitmap.Get();
}

bool VideoBg::CopyFrame(std::vector<BYTE>& out, int& outW, int& outH) {
    std::lock_guard<std::mutex> lk(mu);
    if (frame.empty() || frameSeq == 0) return false;
    out = frame;
    outW = w.load();
    outH = h.load();
    return true;
}

bool VideoBg::CopyFrameRegion(int x, int y, int rw, int rh, int outW, int outH, std::vector<BYTE>& out) {
    std::lock_guard<std::mutex> lk(mu);
    if (frame.empty() || frameSeq == 0 || rw <= 0 || rh <= 0 || outW <= 0 || outH <= 0) return false;
    int fw = w.load(), fh = h.load();
    if (fw < 2 || fh < 2 || frame.size() < (size_t)fw * fh * 4) return false;
    float a0 = cx0.load(), b0 = cy0.load(), a1 = cx1.load(), b1 = cy1.load();
    if (a1 <= a0 || b1 <= b0) { a0 = 0.0f; b0 = 0.0f; a1 = 1.0f; b1 = 1.0f; }
    out.resize((size_t)rw * rh * 4);
    const BYTE* src = frame.data();
    for (int j = 0; j < rh; ++j) {
        float ty = ((float)(y + j) + 0.5f) / (float)outH;
        float fy = (b0 + ty * (b1 - b0)) * fh - 0.5f;
        int iy = (int)floorf(fy);
        float wy = fy - iy;
        if (iy < 0) { iy = 0; wy = 0.0f; }
        if (iy > fh - 2) { iy = fh - 2; wy = (fy >= fh - 1) ? 1.0f : wy; }
        if (iy < 0) iy = 0;
        BYTE* dst = out.data() + (size_t)j * rw * 4;
        const BYTE* r0 = src + (size_t)iy * fw * 4;
        const BYTE* r1 = src + (size_t)(iy + 1) * fw * 4;
        for (int i = 0; i < rw; ++i) {
            float tx = ((float)(x + i) + 0.5f) / (float)outW;
            float fx = (a0 + tx * (a1 - a0)) * fw - 0.5f;
            int ix = (int)floorf(fx);
            float wx = fx - ix;
            if (ix < 0) { ix = 0; wx = 0.0f; }
            if (ix > fw - 2) { ix = fw - 2; if (fx >= fw - 1) wx = 1.0f; }
            if (ix < 0) ix = 0;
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
