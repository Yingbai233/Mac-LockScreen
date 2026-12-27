#include "common/wic_util.h"
#include "common/util.h"
#include <shlwapi.h>
#include <vector>

bool WicLoader::Init() {
    if (f) return true;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    return SUCCEEDED(hr);
}

static Microsoft::WRL::ComPtr<IWICBitmapDecoder> OpenDecoder(IWICImagingFactory* f, const std::wstring& path) {
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
    std::vector<BYTE> bytes;
    if (!ReadFileBytes(path, bytes)) return dec;
    Microsoft::WRL::ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return dec;
    ULONG wr = 0;
    stream->Write(bytes.data(), (ULONG)bytes.size(), &wr);
    LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    if (FAILED(f->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &dec))) dec.Reset();
    return dec;
}

Microsoft::WRL::ComPtr<IWICBitmapSource> WicLoader::LoadOriginal(const std::wstring& path) {
    Microsoft::WRL::ComPtr<IWICBitmapSource> out;
    if (!f) return out;
    auto dec = OpenDecoder(f.Get(), path);
    if (!dec) return out;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return out;
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(f->CreateFormatConverter(&conv))) return out;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)))
        return out;
    Microsoft::WRL::ComPtr<IWICBitmap> baked;
    if (FAILED(f->CreateBitmapFromSource(conv.Get(), WICBitmapCacheOnLoad, &baked))) return out;
    return baked;
}

bool WicLoader::GetSize(const std::wstring& path, UINT* w, UINT* h) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (!f) return false;
    auto dec = OpenDecoder(f.Get(), path);
    if (!dec) return false;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    UINT sw = 0, sh = 0;
    if (FAILED(frame->GetSize(&sw, &sh))) return false;
    if (w) *w = sw;
    if (h) *h = sh;
    return sw > 0 && sh > 0;
}

Microsoft::WRL::ComPtr<IWICBitmapSource> WicLoader::LoadPreview(const std::wstring& path, int maxDim) {
    Microsoft::WRL::ComPtr<IWICBitmapSource> out;
    if (!f) return out;
    auto dec = OpenDecoder(f.Get(), path);
    if (!dec) return out;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return out;
    UINT sw = 0, sh = 0;
    frame->GetSize(&sw, &sh);
    if (sw == 0 || sh == 0) return out;
    Microsoft::WRL::ComPtr<IWICBitmapSource> src = frame;
    if ((int)sw > maxDim || (int)sh > maxDim) {
        double k = (double)maxDim / (double)(sw > sh ? sw : sh);
        Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(f->CreateBitmapScaler(&scaler))) return out;
        if (FAILED(scaler->Initialize(frame.Get(), (UINT)(sw * k + 0.5), (UINT)(sh * k + 0.5), WICBitmapInterpolationModeFant)))
            return out;
        src = scaler;
    }
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(f->CreateFormatConverter(&conv))) return out;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)))
        return out;
    Microsoft::WRL::ComPtr<IWICBitmap> baked;
    if (FAILED(f->CreateBitmapFromSource(conv.Get(), WICBitmapCacheOnLoad, &baked))) return out;
    return baked;
}

Microsoft::WRL::ComPtr<IWICBitmapSource> WicLoader::LoadCover(const std::wstring& path, int targetW, int targetH) {
    Microsoft::WRL::ComPtr<IWICBitmapSource> out;
    if (!f || targetW <= 0 || targetH <= 0) return out;
    auto dec = OpenDecoder(f.Get(), path);
    if (!dec) return out;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return out;
    UINT sw = 0, sh = 0;
    frame->GetSize(&sw, &sh);
    if (sw == 0 || sh == 0) return out;

    // cover: scale = max(tw/sw, th/sh)
    double s = (double)targetW / (double)sw;
    double s2 = (double)targetH / (double)sh;
    if (s2 > s) s = s2;
    UINT scaledW = (UINT)(sw * s + 0.5);
    UINT scaledH = (UINT)(sh * s + 0.5);
    if (scaledW < (UINT)targetW) scaledW = targetW;
    if (scaledH < (UINT)targetH) scaledH = targetH;

    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(f->CreateBitmapScaler(&scaler))) return out;
    if (FAILED(scaler->Initialize(frame.Get(), scaledW, scaledH, WICBitmapInterpolationModeFant))) return out;

    Microsoft::WRL::ComPtr<IWICBitmapClipper> clip;
    if (FAILED(f->CreateBitmapClipper(&clip))) return out;
    WICRect rc;
    rc.X = (int)((scaledW - (UINT)targetW) / 2);
    rc.Y = (int)((scaledH - (UINT)targetH) / 2);
    rc.Width = targetW;
    rc.Height = targetH;
    if (FAILED(clip->Initialize(scaler.Get(), &rc))) return out;

    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(f->CreateFormatConverter(&conv))) return out;
    if (FAILED(conv->Initialize(clip.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)))
        return out;

    Microsoft::WRL::ComPtr<IWICBitmap> baked;
    if (FAILED(f->CreateBitmapFromSource(conv.Get(), WICBitmapCacheOnLoad, &baked))) return out;
    return baked;
}

Microsoft::WRL::ComPtr<IWICBitmapSource> WicLoader::LoadFit(const std::wstring& path, int targetW, int targetH) {
    Microsoft::WRL::ComPtr<IWICBitmapSource> out;
    if (!f || targetW <= 0 || targetH <= 0) return out;
    auto dec = OpenDecoder(f.Get(), path);
    if (!dec) return out;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return out;
    UINT sw = 0, sh = 0;
    frame->GetSize(&sw, &sh);
    if (sw == 0 || sh == 0) return out;

    const int tw = targetW, th = targetH;
    // --- ambient fill: cover-scaled, shrunk to a tiny bitmap and stretched back => soft blur
    auto cover = LoadCover(path, tw, th);
    if (!cover) return out;
    Microsoft::WRL::ComPtr<IWICBitmapScaler> a1, a2;
    if (FAILED(f->CreateBitmapScaler(&a1))) return out;
    UINT aw = (UINT)(tw / 28); if (aw < 8) aw = 8;
    UINT ah = (UINT)(th / 28); if (ah < 8) ah = 8;
    if (FAILED(a1->Initialize(cover.Get(), aw, ah, WICBitmapInterpolationModeFant))) return out;
    if (FAILED(f->CreateBitmapScaler(&a2))) return out;
    if (FAILED(a2->Initialize(a1.Get(), (UINT)tw, (UINT)th, WICBitmapInterpolationModeFant))) return out;
    Microsoft::WRL::ComPtr<IWICFormatConverter> ac;
    if (FAILED(f->CreateFormatConverter(&ac))) return out;
    if (FAILED(ac->Initialize(a2.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return out;
    std::vector<BYTE> ambient((size_t)tw * th * 4, 0);
    if (FAILED(ac->CopyPixels(nullptr, (UINT)tw * 4, (UINT)ambient.size(), ambient.data()))) return out;

    // --- foreground: the whole picture, contain-fitted and centred
    double sf = (double)tw / (double)sw;
    double sf2 = (double)th / (double)sh;
    if (sf2 < sf) sf = sf2;
    UINT fw = (UINT)(sw * sf + 0.5);
    UINT fh = (UINT)(sh * sf + 0.5);
    if (fw < 1) fw = 1;
    if (fh < 1) fh = 1;
    Microsoft::WRL::ComPtr<IWICBitmapScaler> fs;
    if (FAILED(f->CreateBitmapScaler(&fs))) return out;
    if (FAILED(fs->Initialize(frame.Get(), fw, fh, WICBitmapInterpolationModeFant))) return out;
    Microsoft::WRL::ComPtr<IWICFormatConverter> fc;
    if (FAILED(f->CreateFormatConverter(&fc))) return out;
    if (FAILED(fc->Initialize(fs.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return out;
    std::vector<BYTE> fore((size_t)fw * fh * 4, 0);
    if (FAILED(fc->CopyPixels(nullptr, (UINT)fw * 4, (UINT)fore.size(), fore.data()))) return out;

    int fx = ((int)tw - (int)fw) / 2, fy = ((int)th - (int)fh) / 2;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    if (fx + (int)fw > tw) fw = (UINT)(tw - fx);
    if (fy + (int)fh > th) fh = (UINT)(th - fy);
    for (UINT y = 0; y < fh; ++y) {
        memcpy(&ambient[((size_t)(fy + y) * tw + fx) * 4], &fore[(size_t)y * fw * 4], (size_t)fw * 4);
    }
    Microsoft::WRL::ComPtr<IWICBitmap> bmp;
    if (FAILED(f->CreateBitmap((UINT)tw, (UINT)th, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return out;
    WICRect all = {0, 0, tw, th};
    Microsoft::WRL::ComPtr<IWICBitmapLock> lock;
    if (FAILED(bmp->Lock(&all, WICBitmapLockWrite, &lock))) return out;
    UINT stride = 0;
    BYTE* dst = nullptr;
    UINT bufSize = 0;
    if (FAILED(lock->GetStride(&stride)) || FAILED(lock->GetDataPointer(&bufSize, &dst)) || !dst) return out;
    for (int y = 0; y < th; ++y) memcpy(dst + (size_t)y * stride, &ambient[(size_t)y * tw * 4], (size_t)tw * 4);
    lock.Reset();
    return bmp;
}
