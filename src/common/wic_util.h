#pragma once
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <string>

// Thin WIC helper: decode any GDI+/WIC supported image into a premultiplied BGRA bitmap source,
// optionally scaled to "cover" a target rectangle and center-cropped.
struct WicLoader {
    Microsoft::WRL::ComPtr<IWICImagingFactory> f;

    bool Init();
    // Returns a self-contained (fully decoded) 32bppPBGRA bitmap of exactly targetW x targetH.
    Microsoft::WRL::ComPtr<IWICBitmapSource> LoadCover(const std::wstring& path, int targetW, int targetH);
    // Returns the image at its original size (32bppPBGRA).
    Microsoft::WRL::ComPtr<IWICBitmapSource> LoadOriginal(const std::wstring& path);
    // Returns the first frame of a file only (no conversion) - used for thumbnails/previews.
    Microsoft::WRL::ComPtr<IWICBitmapSource> LoadPreview(const std::wstring& path, int maxDim);
    // Reads the pixel dimensions of the first frame without decoding the pixels.
    bool GetSize(const std::wstring& path, UINT* w, UINT* h);
    // "Fit" composition for square/portrait artwork (e.g. Wallpaper Engine's 1:1 preview.jpg):
    // the whole picture is fitted (contain) in the centre, the sides are filled with a soft,
    // heavily blurred copy of the same image. Returns a targetW x targetH 32bppPBGRA bitmap.
    Microsoft::WRL::ComPtr<IWICBitmapSource> LoadFit(const std::wstring& path, int targetW, int targetH);
};

// Image file types we accept in image pickers.
inline const wchar_t* kImageFilter = L"图像 (*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.webp;*.tif)\0*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.webp;*.tif\0所有文件\0*.*\0";
