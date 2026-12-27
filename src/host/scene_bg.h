#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

// Wallpaper Engine "Scene" wallpapers, rendered live.
//
// Follows the approach of the DSH plugin dsh-plugin-wallpaper-engine: the scene is drawn in real time
// by the open-source WebWallGL engine (MIT, npm "webwallgl", https://github.com/oneincase/webwallgl),
// which interprets scene.pkg with WebGL2 (layers, particles, puppet animation, SceneScript...).
// Because WebWallGL is a browser library, the host embeds a (never visible) WebView2 window running
// web/scene.html; the page posts JPEG frames of its canvas back over the WebView2 web-message channel
// and a worker thread decodes them into a BGRA frame buffer.
//
// The class exposes the same GetBitmap/CopyFrame contract as VideoBg, so the lock window's dynamic
// background path (per-frame repaint, Liquid-Glass clock rebuilt from the current frame) is reused.
class SceneBg {
public:
    SceneBg() = default;
    ~SceneBg() { Stop(); }
    SceneBg(const SceneBg&) = delete;
    SceneBg& operator=(const SceneBg&) = delete;

    // sceneDir: the Wallpaper Engine wallpaper folder (contains project.json + scene.pkg).
    // outW/outH: render size (the WebView2 window and the decoded frames use this size).
    // fps: animation / capture frame rate passed to the engine.
    bool Start(const std::wstring& sceneDir, int outW, int outH, int fps = 30);
    void Stop();
    // Pause/resume the engine while the lock UI is hidden (warm host waiting for the next lock).
    void SetPaused(bool p);

    // UI thread. Returns the newest frame as a D2D bitmap (created lazily); null until the first
    // frame has arrived.
    ID2D1Bitmap1* GetBitmap(ID2D1DeviceContext* dc);

    // Thread-safe copy of the newest frame (BGRA premultiplied, w*h*4).
    bool CopyFrame(std::vector<BYTE>& out, int& outW, int& outH);
    // Newest frame sampled on the window grid (see VideoBg::CopyFrameRegion).
    bool CopyFrameRegion(int x, int y, int w, int h, int outW, int outH, std::vector<BYTE>& out);
    unsigned long long FrameSeq() const { return seqA.load(); }

    int Width() const { return w.load(); }
    int Height() const { return h.load(); }
    unsigned long long FramesShown() const { return framesShown.load(); }
    bool Running() const { return running.load(); }

    // Liveness watchdog (host timer thread). Returns true when the engine has stopped producing
    // frames: more than 4 s after the first frame, or more than 25 s without any frame at all
    // (a cold engine load may legitimately take a while).
    bool Stalled(ULONGLONG now);
    // Recreate the engine with the same parameters (used by the watchdog after a stall:
    // WebGL context lost, renderer process gone, page stuck ...).
    bool Restart();

    // Called from the WebView2 message handler (UI thread) with the JSON string posted by the page.
    void OnWebMessage(const std::wstring& msg);

private:
    struct Impl;
    Impl* impl = nullptr;

    std::atomic<bool> running{false};
    std::atomic<bool> active{false};
    std::atomic<int> w{0}, h{0};
    std::atomic<unsigned long long> framesShown{0};
    std::atomic<ULONGLONG> startMs{0};      // when the current engine instance was started
    std::atomic<ULONGLONG> lastFrameMs{0};  // when the last frame was handed to the host
    std::wstring lastDir;                   // parameters of the last Start() for Restart()
    int lastW = 0, lastH = 0, lastFps = 30;

    std::mutex mu;
    std::vector<BYTE> frame;
    unsigned long long frameSeq = 0;
    std::atomic<unsigned long long> seqA{0};

    // UI-thread only
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    unsigned long long appliedSeq = 0;
};
