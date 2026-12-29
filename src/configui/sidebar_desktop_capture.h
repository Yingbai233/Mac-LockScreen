// Live, self-excluded desktop image for the settings window's translucent sidebar.
// Windows.Graphics.Capture returns the monitor without this window (WDA_EXCLUDEFROMCAPTURE),
// so sampling the sidebar rectangle yields the actual desktop *behind* the sidebar.
#pragma once
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3d10.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

class SidebarDesktopCapture {
public:
    using Notify = void (*)(void*);
    ~SidebarDesktopCapture() { Stop(); }

    bool Start(HWND hwnd, Notify notify, void* ctx, DWORD appMessage) {
        Stop();
        try {
            m_hwnd = hwnd; m_notify = notify; m_ctx = ctx; m_message = appMessage;
            m_requested.store(false);
            winrt::com_ptr<ID3D11Device> dev;
            winrt::com_ptr<ID3D11DeviceContext> dc;
            D3D_FEATURE_LEVEL fl{};
            HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                dev.put(), &fl, dc.put());
            if (FAILED(hr)) return false;
            winrt::com_ptr<ID3D10Multithread> mt;
            if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(mt.put())))) mt->SetMultithreadProtected(TRUE);
            winrt::com_ptr<IDXGIDevice> dxgi;
            if (FAILED(dev->QueryInterface(IID_PPV_ARGS(dxgi.put())))) return false;
            ::IInspectable* rawDevice = nullptr;
            winrt::check_hresult(::CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), &rawDevice));
            winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice rtDevice{rawDevice,
                winrt::take_ownership_from_abi};
            auto item = winrt::Windows::Graphics::Capture::GraphicsCaptureItem{ nullptr };
            auto interop = winrt::get_activation_factory<winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
                IGraphicsCaptureItemInterop>();
            // Capture the display, not this window: WGC window capture would only
            // reproduce the excluded window itself and could never see what lies behind it.
            const HMONITOR sourceMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            winrt::check_hresult(interop->CreateForMonitor(sourceMonitor,
                winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(), winrt::put_abi(item)));
            auto pool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                rtDevice, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2, item.Size());
            auto session = pool.CreateCaptureSession(item);
            try { session.IsCursorCaptureEnabled(false); } catch (...) {}
            try { session.IsBorderRequired(false); } catch (...) {}
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_device = dev; m_context = dc; m_pool = pool; m_session = session; m_item = item;
                m_staging = nullptr; m_stageW = m_stageH = 0;
            }
            m_token = pool.FrameArrived([this](auto const& sender, auto const&) { OnFrame(sender); });
            session.StartCapture();
            m_active = true;
            return true;
        } catch (...) {
            Stop();
            return false;
        }
    }

    void Stop() {
        if (!m_active && !m_item && !m_pool) return;
        m_active = false;
        try {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_pool) {
                try { m_pool.FrameArrived(m_token); } catch (...) {}
                try { m_pool.Close(); } catch (...) {}
            }
            if (m_session) { try { m_session.Close(); } catch (...) {} }
            m_session = nullptr; m_pool = nullptr; m_item = nullptr;
            m_staging = nullptr; m_device = nullptr; m_context = nullptr;
        } catch (...) {}
    }

    // Region is the sidebar rectangle in monitor-local physical pixels.
    void SetRegion(int x, int y, int w, int h) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        if (x == m_reqX && y == m_reqY && w == m_reqW && h == m_reqH) return;
        m_reqX = x; m_reqY = y; m_reqW = w; m_reqH = h; m_revision++;
        m_hasFrame = false;
    }

    // Copies the latest BGRA sidebar image. revision advances for every new frame or region.
    bool Read(std::vector<BYTE>& out, int& w, int& h, unsigned long long& revision) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_hasFrame || m_latest.empty()) return false;
        out = m_latest; w = m_latestW; h = m_latestH; revision = m_revision;
        return true;
    }
    bool Active() const { return m_active && m_reqW > 0; }

private:
    void OnFrame(winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool const& sender) {
        try {
            auto frame = sender.TryGetNextFrame();
            if (!frame) return;
            auto surface = frame.Surface();
            auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            winrt::com_ptr<ID3D11Texture2D> tex;
            winrt::check_hresult(access->GetInterface(__uuidof(ID3D11Texture2D), tex.put_void()));
            if (!tex) return;
            D3D11_TEXTURE2D_DESC desc{};
            tex->GetDesc(&desc);
            int fw = (int)desc.Width, fh = (int)desc.Height;
            const ULONGLONG tick = GetTickCount64();
            bool produce = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_active || !m_context || m_reqW < 1 || m_reqH < 1) return;
                if (!m_staging || m_stageW != m_reqW || m_stageH != m_reqH) {
                    D3D11_TEXTURE2D_DESC sd{};
                    sd.Width = (UINT)m_reqW; sd.Height = (UINT)m_reqH; sd.MipLevels = 1; sd.ArraySize = 1;
                    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
                    sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    m_staging = nullptr;
                    if (FAILED(m_device->CreateTexture2D(&sd, nullptr, m_staging.put()))) return;
                    m_stageW = m_reqW; m_stageH = m_reqH;
                }
                const int sx = std::max(0, m_reqX), sy = std::max(0, m_reqY);
                const int ex = std::min(fw, m_reqX + m_reqW), ey = std::min(fh, m_reqY + m_reqH);
                if (ex > sx && ey > sy) {
                    D3D11_BOX box{(UINT)sx, (UINT)sy, 0, (UINT)ex, (UINT)ey, 1};
                    m_context->CopySubresourceRegion(m_staging.get(), 0, (UINT)(sx - m_reqX), (UINT)(sy - m_reqY), 0, tex.get(), 0, &box);
                }
                D3D11_MAPPED_SUBRESOURCE map{};
                if (SUCCEEDED(m_context->Map(m_staging.get(), 0, D3D11_MAP_READ, 0, &map))) {
                    const int stride = m_reqW * 4;
                    const size_t total = (size_t)stride * (size_t)m_reqH;
                    if (m_latest.size() != total) m_latest.assign(total, 0);
                    const int cx0 = std::max(0, -m_reqX), cy0 = std::max(0, -m_reqY);
                    const int cx1 = std::min(m_reqW, fw - m_reqX), cy1 = std::min(m_reqH, fh - m_reqY);
                    if (cx0 > 0 || cy0 > 0 || cx1 < m_reqW || cy1 < m_reqH) std::fill(m_latest.begin(), m_latest.end(), 0);
                    for (int y = cy0; y < cy1; ++y) {
                        const BYTE* src = (const BYTE*)map.pData + (size_t)y * map.RowPitch;
                        memcpy(&m_latest[(size_t)y * stride], src, (size_t)stride);
                    }
                    m_context->Unmap(m_staging.get(), 0);
                    m_latestW = m_reqW; m_latestH = m_reqH; m_hasFrame = true; m_revision++;
                    if (tick - m_lastPostTick >= 25) { m_lastPostTick = tick; produce = true; }
                }
            }
            if (produce && !m_posted.exchange(true)) PostMessageW(m_hwnd, m_message, 0, 0);
        } catch (...) {}
    }

    std::mutex m_mutex;
    HWND m_hwnd = nullptr; Notify m_notify = nullptr; void* m_ctx = nullptr; DWORD m_message = 0;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem m_item{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool m_pool{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession m_session{ nullptr };
    winrt::event_token m_token{};
    winrt::com_ptr<ID3D11Device> m_device; winrt::com_ptr<ID3D11DeviceContext> m_context;
    winrt::com_ptr<ID3D11Texture2D> m_staging;
    int m_stageW = 0, m_stageH = 0;
    int m_reqX = 0, m_reqY = 0, m_reqW = 0, m_reqH = 0;
    std::vector<BYTE> m_latest; int m_latestW = 0, m_latestH = 0;
    unsigned long long m_revision = 0; ULONGLONG m_lastPostTick = 0;
    std::atomic<bool> m_posted{ false }, m_requested{ false };
    bool m_active = false, m_hasFrame = false;
public:
    void FramePosted() { m_posted.store(false); }
};

// Posted when WGC has a new sidebar frame. The window handler releases the coalescing flag.
static constexpr UINT kSidebarFrameMessage = WM_APP + 29;
static inline void SidebarCaptureWake(void* context) {
    if (!context) return;
    // Kept for ABI completeness; actual coalescing is performed in OnFrame via PostMessage.
    (void)context;
}
