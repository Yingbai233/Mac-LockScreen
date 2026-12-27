#pragma once
#include <windows.h>
#include <wincodec.h>
#include <d2d1_1.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Dynamic (video) lock screen wallpaper: decodes a video file with Media Foundation (IMFSourceReader,
// RGB32 output scaled to the lock window size) on a worker thread, paced by the sample timestamps
// and looped at end-of-stream. The UI thread copies the newest frame into an ID2D1Bitmap1
// (GetBitmap) or into a WIC bitmap (for the Liquid-Glass clock background sampling).
class VideoBg {
public:
    VideoBg() = default;
    ~VideoBg() { Stop(); }

    // Starts playback. outW/outH: size the frames are scaled to (lock window size).
    bool Start(const std::wstring& path, int outW, int outH, int fps = 30);
    void Stop();
    // Pause/resume decoding (used while the lock UI is hidden, e.g. a warm host waiting for the next lock).
    void SetPaused(bool p) { paused.store(p); }
    bool Paused() const { return paused.load(); }
    bool Running() const { return running.load(); }
    bool Active() const { return active.load(); }

    // UI thread. Returns the newest frame as a D2D bitmap (lazily created); may be null until the
    // first frame has been decoded.
    ID2D1Bitmap1* GetBitmap(ID2D1DeviceContext* dc);

    // Thread-safe copy of the newest frame (BGRA premultiplied, w*h*4).
    bool CopyFrame(std::vector<BYTE>& out, int& outW, int& outH);
    // Fills `out` (w*h*4, BGRA) with the newest frame sampled on the window grid: pixel (x,y) of
    // the region corresponds to window pixel (x, y) of the outW x outH lock window. The frame's
    // own render resolution (wp_res) and Media Foundation's letterbox/pillarbox bars are mapped
    // away (only the real picture content is sampled), bilinear filtered.
    bool CopyFrameRegion(int x, int y, int w, int h, int outW, int outH, std::vector<BYTE>& out);
    // Monotonic counter bumped for every new frame (UI thread uses it to repaint only when needed).
    unsigned long long FrameSeq() const { return seqA.load(); }
    // Visible picture rectangle (0..1) of the decoded frame (excludes letterbox bars). Until the
    // first frame is decoded it defaults to the whole frame.
    void ContentRect(float& x0, float& y0, float& x1, float& y1) const {
        x0 = cx0.load(); y0 = cy0.load(); x1 = cx1.load(); y1 = cy1.load();
    }

    int Width() const { return w.load(); }
    int Height() const { return h.load(); }
    unsigned long long FramesShown() const { return framesShown.load(); }

private:
    void ThreadMain(std::wstring path);

    std::thread th;
    std::atomic<bool> running{false};
    std::atomic<bool> stopReq{false};
    std::atomic<bool> paused{false};
    std::atomic<int> fpsCap{30};
    std::atomic<bool> active{false};   // at least one frame decoded
    std::atomic<int> w{0}, h{0};
    std::atomic<unsigned long long> framesShown{0};

    std::mutex mu;
    std::vector<BYTE> frame;      // newest decoded frame
    unsigned long long frameSeq = 0;
    std::atomic<unsigned long long> seqA{0};
    // Visible content rectangle of the decoded frame (0..1): Media Foundation fits the source with
    // its aspect ratio preserved, so e.g. a 21:9 video inside a 16:9 frame has black bars.
    std::atomic<float> cx0{0.0f}, cy0{0.0f}, cx1{1.0f}, cy1{1.0f};

    // UI-thread only
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    unsigned long long appliedSeq = 0;
};
