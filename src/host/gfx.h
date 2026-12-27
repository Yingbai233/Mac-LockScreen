#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <string>
#include <vector>

// Process-wide D3D11 / Direct2D / DirectWrite resources (shared by every monitor window).
struct GfxShared {
    Microsoft::WRL::ComPtr<ID2D1Factory1> factory;
    Microsoft::WRL::ComPtr<ID3D11Device> d3d;
    Microsoft::WRL::ComPtr<ID2D1Device> d2d;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite;
    bool Init();
};

// Per-monitor swap chain + device context.
struct GfxView {
    GfxShared* shared = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> target;
    int w = 0, h = 0;

    bool Init(GfxShared* s, HWND hwnd, int width, int height);
    bool Resize(int width, int height);
    void Begin();
    bool End(bool capture = false, std::vector<BYTE>* pixels = nullptr, int* capturedW = nullptr, int* capturedH = nullptr);
};

// Creates a D2D bitmap (BGRA premultiplied, 96 DPI) from a WIC bitmap source.
Microsoft::WRL::ComPtr<ID2D1Bitmap1> CreateD2DBitmapFromWic(ID2D1DeviceContext* dc, IWICBitmapSource* src);

// Helper to make a solid colour brush (shared white brush pattern is handled by callers).
inline D2D1_COLOR_F Col(float r, float g, float b, float a = 1.0f) { return D2D1::ColorF(r, g, b, a); }
inline D2D1_COLOR_F ColWhite(float a) { return D2D1::ColorF(1.0f, 1.0f, 1.0f, a); }
inline D2D1_COLOR_F ColBlack(float a) { return D2D1::ColorF(0.0f, 0.0f, 0.0f, a); }

std::wstring GetWideString(const std::wstring&);
