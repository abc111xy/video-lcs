// 采集实现：屏幕 DXGI / GDI、摄像头 Media Foundation、WIC JPEG、缩略图
#include "capture.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wincodec.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

// ---------------------------------------------------------------- 缩放

// 等比缩放（contain），四周黑边；dst 已是 dw×dh×4
void blitFit(uint8_t* dst, int dw, int dh, const uint8_t* src, int sw, int sh) {
    std::memset(dst, 0, (size_t)dw * dh * 4);
    if (sw <= 0 || sh <= 0) return;

    double scale = std::min((double)dw / sw, (double)dh / sh);
    int fw = std::max(1, (int)std::lround(sw * scale));
    int fh = std::max(1, (int)std::lround(sh * scale));
    int ox = (dw - fw) / 2;
    int oy = (dh - fh) / 2;

    for (int y = 0; y < fh; ++y) {
        double sy = (y + 0.5) * sh / fh - 0.5;
        int y0 = (int)std::floor(sy);
        double fy = sy - y0;
        int y1 = std::min(sh - 1, std::max(0, y0 + 1));
        y0 = std::min(sh - 1, std::max(0, y0));

        uint8_t* drow = dst + ((size_t)(oy + y) * dw + ox) * 4;
        const uint8_t* r0 = src + (size_t)y0 * sw * 4;
        const uint8_t* r1 = src + (size_t)y1 * sw * 4;
        int ify = (int)(fy * 256.0);

        for (int x = 0; x < fw; ++x) {
            double sx = (x + 0.5) * sw / fw - 0.5;
            int x0 = (int)std::floor(sx);
            int ifx = (int)((sx - x0) * 256.0);
            int x1 = std::min(sw - 1, std::max(0, x0 + 1));
            x0 = std::min(sw - 1, std::max(0, x0));

            const uint8_t* p00 = r0 + (size_t)x0 * 4;
            const uint8_t* p10 = r0 + (size_t)x1 * 4;
            const uint8_t* p01 = r1 + (size_t)x0 * 4;
            const uint8_t* p11 = r1 + (size_t)x1 * 4;

            for (int c = 0; c < 4; ++c) {
                int top = p00[c] * (256 - ifx) + p10[c] * ifx;
                int bot = p01[c] * (256 - ifx) + p11[c] * ifx;
                drow[(size_t)x * 4 + c] = (uint8_t)((top * (256 - ify) + bot * ify) >> 16);
            }
        }
    }
}

/**
 * 缩略图：cover 裁剪（填满不改形），双线性取样。
 * 只用于界面预览，目标尺寸很小（320×180），成本可忽略。
 */
void makeThumb(const RawFrame& src, int dw, int dh, std::vector<uint8_t>& out) {
    out.resize((size_t)dw * dh * 4);
    if (!src.bgra || src.w <= 0 || src.h <= 0 || src.stride == 0) {
        std::memset(out.data(), 0, out.size());
        return;
    }
    const int absStride = src.stride < 0 ? -src.stride : src.stride;
    double scale = std::max((double)dw / src.w, (double)dh / src.h);
    double cropW = dw / scale, cropH = dh / scale;
    double ox = (src.w - cropW) * 0.5, oy = (src.h - cropH) * 0.5;

    for (int y = 0; y < dh; ++y) {
        double sy = oy + (y + 0.5) / scale - 0.5;
        int y0 = (int)std::floor(sy);
        int fy = (int)((sy - y0) * 256.0);
        int y1 = y0 + 1;
        y0 = std::min(src.h - 1, std::max(0, y0));
        y1 = std::min(src.h - 1, std::max(0, y1));

        const uint8_t* base0 = src.bgra + (size_t)(src.stride < 0 ? (src.h - 1 - y0) : y0) * absStride;
        const uint8_t* base1 = src.bgra + (size_t)(src.stride < 0 ? (src.h - 1 - y1) : y1) * absStride;
        uint8_t* drow = out.data() + (size_t)y * dw * 4;

        for (int x = 0; x < dw; ++x) {
            double sx = ox + (x + 0.5) / scale - 0.5;
            int x0 = (int)std::floor(sx);
            int fx = (int)((sx - x0) * 256.0);
            int x1 = x0 + 1;
            x0 = std::min(src.w - 1, std::max(0, x0));
            x1 = std::min(src.w - 1, std::max(0, x1));

            const uint8_t* p00 = base0 + (size_t)x0 * 4;
            const uint8_t* p10 = base0 + (size_t)x1 * 4;
            const uint8_t* p01 = base1 + (size_t)x0 * 4;
            const uint8_t* p11 = base1 + (size_t)x1 * 4;
            for (int c = 0; c < 4; ++c) {
                int top = p00[c] * (256 - fx) + p10[c] * fx;
                int bot = p01[c] * (256 - fx) + p11[c] * fx;
                drow[(size_t)x * 4 + c] = (uint8_t)((top * (256 - fy) + bot * fy) >> 16);
            }
        }
    }
}

// ---------------------------------------------------------------- 屏幕

bool ScreenCapture::open(const CaptureOptions& opt, std::wstring& err) {
    close();
    opt_ = opt;
    if (openDxgi()) return true;
    return openGdi(err);
}

bool ScreenCapture::openDxgi() {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL lvl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, &dev, &lvl, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        if (dev) dev->Release();
        if (ctx) ctx->Release();
        return false;
    }

    IDXGIDevice* dxdev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIOutput* output = nullptr;
    IDXGIOutput1* output1 = nullptr;
    IDXGIOutputDuplication* dup = nullptr;

    bool ok = false;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxdev))) && dxdev &&
        SUCCEEDED(dxdev->GetAdapter(&adapter)) && adapter &&
        SUCCEEDED(adapter->EnumOutputs(0, &output)) && output &&
        SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output1))) && output1 &&
        SUCCEEDED(output1->DuplicateOutput(dev, &dup)) && dup) {
        DXGI_OUTDUPL_DESC desc{};
        dup->GetDesc(&desc);
        sw_ = (int)desc.ModeDesc.Width;
        sh_ = (int)desc.ModeDesc.Height;
        if (sw_ > 0 && sh_ > 0) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = (UINT)sw_;
            td.Height = (UINT)sh_;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* staging = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &staging)) && staging) {
                staging_ = staging;
                ok = true;
            }
        }
    }

    if (output1) output1->Release();
    if (output) output->Release();
    if (adapter) adapter->Release();
    if (dxdev) dxdev->Release();

    if (ok) {
        dev_ = dev;
        ctx_ = ctx;
        dup_ = dup;
        return true;
    }
    if (dup) dup->Release();
    dev->Release();
    ctx->Release();
    return false;
}

bool ScreenCapture::openGdi(std::wstring& err) {
    sw_ = ::GetSystemMetrics(SM_CXSCREEN);
    sh_ = ::GetSystemMetrics(SM_CYSCREEN);
    if (sw_ <= 0 || sh_ <= 0) {
        err = L"无法获取屏幕尺寸";
        return false;
    }

    HDC screen = ::GetDC(nullptr);
    srcDc_ = ::CreateCompatibleDC(screen);
    ::ReleaseDC(nullptr, screen);

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = sw_;
    bi.bmiHeader.biHeight = -sh_;          // 自上而下
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    srcBmp_ = ::CreateDIBSection(srcDc_, &bi, DIB_RGB_COLORS, (void**)&srcBits_, nullptr, 0);
    if (!srcBmp_ || !srcBits_) {
        err = L"创建屏幕采集缓冲区失败";
        close();
        return false;
    }
    oldSrc_ = (HBITMAP)::SelectObject(srcDc_, srcBmp_);
    return true;
}

bool ScreenCapture::grabDxgi(RawFrame& out) {
    auto* ctx = (ID3D11DeviceContext*)ctx_;
    auto* staging = (ID3D11Texture2D*)staging_;
    auto* dup = (IDXGIOutputDuplication*)dup_;
    if (!ctx || !staging || !dup) return false;

    if (mapped_) { ctx->Unmap(staging, 0); mapped_ = false; }

    DXGI_OUTDUPL_FRAME_INFO info{};
    IDXGIResource* res = nullptr;
    HRESULT hr = dup->AcquireNextFrame(8, &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;   // 画面没变化
    if (FAILED(hr)) return false;

    ID3D11Texture2D* tex = nullptr;
    if (res) {
        res->QueryInterface(IID_PPV_ARGS(&tex));
        res->Release();
    }
    if (!tex) { dup->ReleaseFrame(); return false; }

    ctx->CopyResource(staging, tex);
    tex->Release();
    dup->ReleaseFrame();

    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return false;
    mapped_ = true;

    out.bgra = (const uint8_t*)m.pData;
    out.w = sw_;
    out.h = sh_;
    out.stride = (int)m.RowPitch;
    return true;
}

bool ScreenCapture::grabGdi(RawFrame& out) {
    if (!srcDc_ || !srcBits_) return false;
    HDC screen = ::GetDC(nullptr);
    BOOL ok = ::BitBlt(srcDc_, 0, 0, sw_, sh_, screen, 0, 0, SRCCOPY | CAPTUREBLT);
    ::ReleaseDC(nullptr, screen);
    if (!ok) return false;

    out.bgra = srcBits_;
    out.w = sw_;
    out.h = sh_;
    out.stride = sw_ * 4;
    return true;
}

bool ScreenCapture::grab(RawFrame& out) {
    if (dup_) return grabDxgi(out);
    return grabGdi(out);
}

void ScreenCapture::close() {
    if (mapped_ && ctx_) {
        ((ID3D11DeviceContext*)ctx_)->Unmap((ID3D11Texture2D*)staging_, 0);
        mapped_ = false;
    }
    if (staging_) { ((ID3D11Texture2D*)staging_)->Release(); staging_ = nullptr; }
    if (dup_) { ((IDXGIOutputDuplication*)dup_)->Release(); dup_ = nullptr; }
    if (ctx_) { ((ID3D11DeviceContext*)ctx_)->Release(); ctx_ = nullptr; }
    if (dev_) { ((ID3D11Device*)dev_)->Release(); dev_ = nullptr; }

    if (oldSrc_ && srcDc_) { ::SelectObject(srcDc_, oldSrc_); oldSrc_ = nullptr; }
    if (srcBmp_) { ::DeleteObject(srcBmp_); srcBmp_ = nullptr; }
    if (srcDc_) { ::DeleteDC(srcDc_); srcDc_ = nullptr; }
    srcBits_ = nullptr;
}

// ---------------------------------------------------------------- 摄像头

static std::once_flag g_mfOnce;
static bool g_mfOk = false;
static std::mutex g_mfMutex;

// mingw 的 mfplat 导入库缺 MFEnumDeviceSources，运行时从 DLL 取
typedef HRESULT (WINAPI *PFN_MFEnumDeviceSources)(IMFAttributes*, IMFActivate***, UINT32*);

static PFN_MFEnumDeviceSources enumDeviceSourcesFn() {
    static PFN_MFEnumDeviceSources fn = [] {
        HMODULE m = ::LoadLibraryW(L"mfplat.dll");
        return m ? (PFN_MFEnumDeviceSources)::GetProcAddress(m, "MFEnumDeviceSources") : nullptr;
    }();
    return fn;
}

static bool ensureMediaFoundation() {
    std::call_once(g_mfOnce, [] {
        g_mfOk = SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE));
    });
    return g_mfOk;
}

std::vector<std::wstring> listCameras() {
    std::vector<std::wstring> names;
    if (!ensureMediaFoundation()) return names;

    std::lock_guard<std::mutex> lock(g_mfMutex);
    IMFAttributes* attrs = nullptr;
    if (FAILED(::MFCreateAttributes(&attrs, 1)) || !attrs) return names;
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devs = nullptr;
    UINT32 count = 0;
    auto enumFn = enumDeviceSourcesFn();
    if (enumFn && SUCCEEDED(enumFn(attrs, &devs, &count))) {
        for (UINT32 i = 0; i < count; ++i) {
            WCHAR* name = nullptr;
            UINT32 len = 0;
            if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len)) && name) {
                names.emplace_back(name, len);
                ::CoTaskMemFree(name);
            } else {
                names.push_back(L"摄像头 " + std::to_wstring(i + 1));
            }
            devs[i]->Release();
        }
        ::CoTaskMemFree(devs);
    }
    attrs->Release();
    return names;
}

bool CameraCapture::open(const CaptureOptions& opt, std::wstring& err) {
    close();
    opt_ = opt;
    if (!ensureMediaFoundation()) {
        err = L"系统未启用媒体组件（Media Foundation）";
        return false;
    }
    if (FAILED(::CoInitializeEx(nullptr, COINIT_MULTITHREADED)) &&
        FAILED(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        // 已初始化过也继续
    }

    std::lock_guard<std::mutex> lock(g_mfMutex);

    IMFAttributes* attrs = nullptr;
    if (FAILED(::MFCreateAttributes(&attrs, 1))) {
        err = L"初始化摄像头失败";
        return false;
    }
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devs = nullptr;
    UINT32 count = 0;
    HRESULT hr = enumDeviceSourcesFn() ? enumDeviceSourcesFn()(attrs, &devs, &count) : E_FAIL;
    attrs->Release();
    if (FAILED(hr) || count == 0) {
        err = L"没有检测到摄像头";
        return false;
    }

    int idx = std::min<int>(deviceIndex_, (int)count - 1);
    idx = std::max(0, idx);
    IMFMediaSource* src = nullptr;
    hr = devs[idx]->ActivateObject(IID_PPV_ARGS(&src));
    for (UINT32 i = 0; i < count; ++i) devs[i]->Release();
    ::CoTaskMemFree(devs);
    if (FAILED(hr) || !src) {
        err = L"摄像头被占用或无法打开";
        return false;
    }

    IMFAttributes* rattrs = nullptr;
    ::MFCreateAttributes(&rattrs, 1);
    if (rattrs) rattrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    IMFSourceReader* reader = nullptr;
    hr = ::MFCreateSourceReaderFromMediaSource(src, rattrs, &reader);
    if (rattrs) rattrs->Release();
    if (FAILED(hr) || !reader) {
        src->Release();
        err = L"创建采集器失败";
        return false;
    }

    // 请求 RGB32；先带目标尺寸（省掉后面的大幅缩放），不行再退回原生尺寸
    auto setType = [&](bool withSize) -> HRESULT {
        IMFMediaType* mt = nullptr;
        if (FAILED(::MFCreateMediaType(&mt))) return E_FAIL;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        if (withSize) ::MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, opt_.targetW, opt_.targetH);
        HRESULT r = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
        mt->Release();
        return r;
    };

    hr = setType(true);
    if (FAILED(hr)) hr = setType(false);
    if (FAILED(hr)) {
        reader->Release();
        src->Release();
        err = L"摄像头不支持 RGB 输出";
        return false;
    }

    IMFMediaType* cur = nullptr;
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
        UINT32 w = 0, h = 0;
        ::MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
        srcW_ = (int)w;
        srcH_ = (int)h;
        cur->Release();
    }
    if (srcW_ <= 0 || srcH_ <= 0) {
        reader->Release();
        src->Release();
        err = L"摄像头输出尺寸无效";
        return false;
    }

    reader_ = reader;
    source_ = src;
    buf_.resize((size_t)srcW_ * srcH_ * 4);

    // 丢掉开头几帧，等自动曝光稳定
    for (int i = 0; i < 5; ++i) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (sample) sample->Release();
    }
    return true;
}

bool CameraCapture::grab(RawFrame& out) {
    if (!reader_) return false;
    IMFSourceReader* reader = (IMFSourceReader*)reader_;

    DWORD flags = 0;
    LONGLONG ts = 0;
    IMFSample* sample = nullptr;
    HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
    if (FAILED(hr) || !sample) return false;   // 可能只是流事件

    IMFMediaBuffer* buf = nullptr;
    hr = sample->ConvertToContiguousBuffer(&buf);
    if (FAILED(hr) || !buf) { sample->Release(); return false; }

    BYTE* p = nullptr;
    DWORD len = 0;
    hr = buf->Lock(&p, nullptr, &len);
    if (FAILED(hr) || !p) { buf->Release(); sample->Release(); return false; }

    LONG stride = (LONG)srcW_ * 4;
    IMFMediaType* cur = nullptr;
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
        UINT32 v = 0;
        if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &v))) stride = (LONG)(int32_t)v;
        cur->Release();
    }
    if (stride == 0) stride = (LONG)srcW_ * 4;
    const LONG absStride = stride < 0 ? -stride : stride;
    const size_t rowBytes = (size_t)srcW_ * 4;

    if (buf_.size() < (size_t)srcW_ * srcH_ * 4) buf_.resize((size_t)srcW_ * srcH_ * 4);
    for (int y = 0; y < srcH_; ++y) {
        const BYTE* row = stride > 0 ? (p + (size_t)y * absStride)
                                     : (p + (size_t)(srcH_ - 1 - y) * absStride);
        std::memcpy(buf_.data() + (size_t)y * rowBytes, row,
                    std::min(rowBytes, (size_t)absStride));
    }

    buf->Unlock();
    buf->Release();
    sample->Release();

    out.bgra = buf_.data();
    out.w = srcW_;
    out.h = srcH_;
    out.stride = (int)rowBytes;
    return true;
}

void CameraCapture::close() {
    if (reader_) {
        ((IMFSourceReader*)reader_)->Release();
        reader_ = nullptr;
    }
    if (source_) {
        ((IMFMediaSource*)source_)->Release();
        source_ = nullptr;
    }
}

// ---------------------------------------------------------------- JPEG

bool encodeJpeg(const Frame& f, int quality, std::vector<uint8_t>& out) {
    out.clear();
    if (f.w <= 0 || f.h <= 0 || f.bgra.empty()) return false;

    static IWICImagingFactory* factory = nullptr;
    static std::mutex factoryMutex;
    {
        std::lock_guard<std::mutex> lock(factoryMutex);
        if (!factory) {
            if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(&factory)))) {
                return false;
            }
        }
    }

    IWICBitmap* bmp = nullptr;
    HRESULT hr = factory->CreateBitmapFromMemory(
        (UINT)f.w, (UINT)f.h, GUID_WICPixelFormat32bppBGRA,
        (UINT)f.w * 4, (UINT)f.bgra.size(), (BYTE*)f.bgra.data(), &bmp);
    if (FAILED(hr) || !bmp) return false;

    IStream* stream = nullptr;
    if (FAILED(::CreateStreamOnHGlobal(nullptr, TRUE, &stream))) { bmp->Release(); return false; }

    IWICBitmapEncoder* enc = nullptr;
    hr = factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc);
    if (FAILED(hr) || !enc) { stream->Release(); bmp->Release(); return false; }

    hr = enc->Initialize(stream, WICBitmapEncoderNoCache);
    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* props = nullptr;
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, &props);
    if (SUCCEEDED(hr) && props) {
        PROPBAG2 opt = {};
        opt.pstrName = (LPOLESTR)L"ImageQuality";
        VARIANT var;
        ::VariantInit(&var);
        var.vt = VT_R4;
        var.fltVal = (float)std::min(100, std::max(10, quality)) / 100.0f;
        props->Write(1, &opt, &var);
        ::VariantClear(&var);
    }
    if (SUCCEEDED(hr)) hr = frame->Initialize(props);
    if (SUCCEEDED(hr)) hr = frame->SetSize((UINT)f.w, (UINT)f.h);

    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(bmp, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();

    if (SUCCEEDED(hr)) {
        HGLOBAL hg = nullptr;
        if (SUCCEEDED(::GetHGlobalFromStream(stream, &hg)) && hg) {
            SIZE_T size = ::GlobalSize(hg);
            void* p = ::GlobalLock(hg);
            if (p && size > 0) out.assign((uint8_t*)p, (uint8_t*)p + size);
            if (p) ::GlobalUnlock(hg);
        }
    }

    if (props) props->Release();
    if (frame) frame->Release();
    if (enc) enc->Release();
    stream->Release();
    bmp->Release();
    return !out.empty();
}
