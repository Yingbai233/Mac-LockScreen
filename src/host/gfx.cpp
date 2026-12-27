#include "host/gfx.h"
#include "common/util.h"
#include <initguid.h>
#include <d2d1effects.h>
#include <d2d1helper.h>
#include <cstring>

bool GfxShared::Init() {
    D2D1_FACTORY_OPTIONS fo{};
    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                                   (void**)factory.GetAddressOf());
    if (FAILED(hr)) {
        LogLine(L"gfx: D2D1CreateFactory failed 0x%08X", hr);
        return false;
    }

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fl{};
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &d3d, &fl,
                           nullptr);
    if (FAILED(hr)) {
        LogLine(L"gfx: D3D11 hardware device failed 0x%08X, trying WARP", hr);
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &d3d, &fl,
                               nullptr);
    }
    if (FAILED(hr)) {
        LogLine(L"gfx: D3D11CreateDevice failed 0x%08X", hr);
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    hr = d3d.As(&dxgiDevice);
    if (FAILED(hr)) return false;
    hr = factory->CreateDevice(dxgiDevice.Get(), &d2d);
    if (FAILED(hr)) {
        LogLine(L"gfx: ID2D1Factory1::CreateDevice failed 0x%08X", hr);
        return false;
    }
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)dwrite.GetAddressOf());
    if (FAILED(hr)) {
        LogLine(L"gfx: DWriteCreateFactory failed 0x%08X", hr);
        return false;
    }
    return true;
}

bool GfxView::Init(GfxShared* s, HWND hwnd, int width, int height) {
    shared = s;
    w = width;
    h = height;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(s->d3d.As(&dxgiDevice))) return false;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) return false;
    Microsoft::WRL::ComPtr<IDXGIFactory2> f2;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&f2)))) return false;

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.SampleDesc.Count = 1;
    sd.BufferCount = 2;
    sd.Width = (UINT)width;
    sd.Height = (UINT)height;
    HRESULT hr = f2->CreateSwapChainForHwnd(s->d3d.Get(), hwnd, &sd, nullptr, nullptr, &swap);
    if (FAILED(hr)) {
        LogLine(L"gfx: CreateSwapChainForHwnd failed 0x%08X", hr);
        return false;
    }
    f2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    hr = s->d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc);
    if (FAILED(hr)) {
        LogLine(L"gfx: CreateDeviceContext failed 0x%08X", hr);
        return false;
    }
    dc->SetDpi(96.0f, 96.0f);
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    return Resize(width, height);
}

bool GfxView::Resize(int width, int height) {
    if (!swap || !dc) return false;
    if (width <= 0 || height <= 0) return false;
    dc->SetTarget(nullptr);
    target.Reset();
    HRESULT hr = swap->ResizeBuffers(0, (UINT)width, (UINT)height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        LogLine(L"gfx: ResizeBuffers(%d,%d) failed 0x%08X", width, height, hr);
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    hr = swap->GetBuffer(0, IID_PPV_ARGS(&surface));
    if (FAILED(hr)) return false;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    hr = dc->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &target);
    if (FAILED(hr)) {
        LogLine(L"gfx: CreateBitmapFromDxgiSurface failed 0x%08X", hr);
        return false;
    }
    dc->SetTarget(target.Get());
    w = width;
    h = height;
    return true;
}

void GfxView::Begin() {
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
}

bool GfxView::End(bool capture, std::vector<BYTE>* pixels, int* capturedW, int* capturedH) {
    HRESULT hr = dc->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) return false;
    if (hr != S_OK) {
        static ULONGLONG lastLog = 0;
        if (GetTickCount64() - lastLog > 5000) {
            lastLog = GetTickCount64();
            LogLine(L"gfx: EndDraw hr=0x%08X", hr);
        }
    }
    if (capture && pixels && capturedW && capturedH && shared && shared->d3d && swap && w > 0 && h > 0) {
        // Reveal mirror: read back the frame that is about to be presented. Only active for the
        // short accepted -> desktop handover, so normal rendering pays nothing for this path.
        Microsoft::WRL::ComPtr<ID3D11Texture2D> back, staging;
        HRESULT chr = swap->GetBuffer(0, IID_PPV_ARGS(&back));
        if (SUCCEEDED(chr)) {
            D3D11_TEXTURE2D_DESC td{};
            back->GetDesc(&td);
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            td.MiscFlags = 0;
            chr = shared->d3d->CreateTexture2D(&td, nullptr, &staging);
        }
        if (SUCCEEDED(chr)) {
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
            shared->d3d->GetImmediateContext(&ctx);
            ctx->CopyResource(staging.Get(), back.Get());
            D3D11_MAPPED_SUBRESOURCE map{};
            chr = ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map);
            if (SUCCEEDED(chr)) {
                const size_t rowBytes = (size_t)w * 4;
                pixels->resize(rowBytes * (size_t)h);
                for (int y = 0; y < h; ++y)
                    memcpy(pixels->data() + (size_t)y * rowBytes, (const BYTE*)map.pData + (size_t)y * map.RowPitch, rowBytes);
                ctx->Unmap(staging.Get(), 0);
                *capturedW = w;
                *capturedH = h;
            }
        }
        if (FAILED(chr)) {
            static ULONGLONG lastCapLog = 0;
            if (GetTickCount64() - lastCapLog > 5000) {
                lastCapLog = GetTickCount64();
                LogLine(L"gfx: reveal frame readback failed 0x%08X", chr);
            }
        }
    }
    swap->Present(1, 0);
    return true;
}

Microsoft::WRL::ComPtr<ID2D1Bitmap1> CreateD2DBitmapFromWic(ID2D1DeviceContext* dc, IWICBitmapSource* src) {
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
    if (!dc || !src) return bmp;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    HRESULT hr = dc->CreateBitmapFromWicBitmap(src, &bp, &bmp);
    if (FAILED(hr)) LogLine(L"gfx: CreateBitmapFromWicBitmap failed 0x%08X", hr);
    return bmp;
}
