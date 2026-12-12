// 视频编码：Media Foundation H.264（硬件优先）+ WIC JPEG 回退
#include "encoder.h"
#include "capture.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <mferror.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

// mingw 头文件里没有这两个 CLSID，按 Windows SDK 定义补齐
static const GUID CLSID_H264_ENCODER_MFT =
    {0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}};

// mingw 的 codecapi.h 没有 IID 声明，手写一份
static const GUID IID_CODEC_API =
    {0x901db4c7, 0x31ce, 0x41dc, {0x85, 0xa2, 0x8f, 0xa0, 0x10, 0x0e, 0xb1, 0x0b}};

static std::once_flag g_mfOnce;
static bool ensureMF() {
    static bool ok = false;
    std::call_once(g_mfOnce, [] { ok = SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE)); });
    return ok;
}

VideoEncoder::~VideoEncoder() { close(); }

// ---------------------------------------------------------------- 缩放 + NV12

void VideoEncoder::buildAxisMaps(int sw, int sh) {
    mapSw_ = sw;
    mapSh_ = sh;

    double scale = (std::min)((double)w_ / sw, (double)h_ / sh);
    fitW_ = std::max(2, (int)std::lround(sw * scale)) & ~1;
    fitH_ = std::max(2, (int)std::lround(sh * scale)) & ~1;
    fitW_ = std::min(fitW_, w_);
    fitH_ = std::min(fitH_, h_);
    offX_ = ((w_ - fitW_) / 2) & ~1;
    offY_ = ((h_ - fitH_) / 2) & ~1;

    xIdx0_.resize(fitW_); xIdx1_.resize(fitW_); xFrac_.resize(fitW_);
    for (int i = 0; i < fitW_; ++i) {
        double sx = (i + 0.5) * sw / fitW_ - 0.5;
        int s0 = (int)std::floor(sx);
        double f = sx - s0;
        int s1 = std::min(sw - 1, std::max(0, s0 + 1));
        s0 = std::min(sw - 1, std::max(0, s0));
        xIdx0_[i] = s0;
        xIdx1_[i] = s1;
        xFrac_[i] = (int)(f * 256.0);
    }
    yIdx0_.resize(fitH_); yIdx1_.resize(fitH_); yFrac_.resize(fitH_);
    for (int j = 0; j < fitH_; ++j) {
        double sy = (j + 0.5) * sh / fitH_ - 0.5;
        int s0 = (int)std::floor(sy);
        double f = sy - s0;
        int s1 = std::min(sh - 1, std::max(0, s0 + 1));
        s0 = std::min(sh - 1, std::max(0, s0));
        yIdx0_[j] = s0;
        yIdx1_[j] = s1;
        yFrac_[j] = (int)(f * 256.0);
    }
}

/**
 * 一遍完成缩放与色彩转换，直接写进编码器的输入缓冲（NV12）。
 * 源与目标同尺寸时走零缩放快路径，1080p 单帧约 2 ms。
 */
void VideoEncoder::scaleToNv12(const RawFrame& src, uint8_t* dst) {
    const int sw = src.w, sh = src.h;
    const size_t ySize = (size_t)w_ * h_;
    std::memset(dst, 16, ySize);                                  // Y = 16（黑）
    std::memset(dst + ySize, 128, ySize / 2);                     // UV = 128（中性）
    if (!src.bgra || sw <= 0 || sh <= 0) return;

    if (sw != mapSw_ || sh != mapSh_) buildAxisMaps(sw, sh);

    uint8_t* yPlane = dst;
    uint8_t* uvPlane = dst + ySize;
    const int absStride = src.stride < 0 ? -src.stride : src.stride;
    const int flip = src.stride < 0 ? (sh - 1) : 0;
    const int ydir = src.stride < 0 ? -1 : 1;

    const int fitW = fitW_, fitH = fitH_, offX = offX_, offY = offY_;
    const int* xi0 = xIdx0_.data();
    const int* xi1 = xIdx1_.data();
    const int* xf = xFrac_.data();
    const int* yi0 = yIdx0_.data();
    const int* yi1 = yIdx1_.data();
    const int* yf = yFrac_.data();

    // ---- 源尺寸与目标一致：跳过插值，只做色彩转换（1080p 约 2 ms）
    if (fitW == sw && fitH == sh) {
        for (int j = 0; j < sh; ++j) {
            const uint8_t* row = src.bgra + (size_t)(flip + ydir * j) * absStride;
            uint8_t* yrow = yPlane + (size_t)(offY + j) * w_ + offX;
            for (int i = 0; i < sw; ++i) {
                const uint8_t* p = row + (size_t)i * 4;
                int y = (66 * p[2] + 129 * p[1] + 25 * p[0] + 128) >> 8;
                yrow[i] = (uint8_t)(y + 16);
            }
            if ((j & 1) == 0) {
                uint8_t* urow = uvPlane + (size_t)((offY + j) >> 1) * w_ + (offX & ~1);
                for (int i = 0; i < sw; i += 2) {
                    const uint8_t* p = row + (size_t)i * 4;
                    int u = ((-38 * p[2] - 74 * p[1] + 112 * p[0] + 128) >> 8) + 128;
                    int v = ((112 * p[2] - 94 * p[1] - 18 * p[0] + 128) >> 8) + 128;
                    size_t o = (size_t)(i >> 1) * 2;
                    urow[o] = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
                    urow[o + 1] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                }
            }
        }
        return;
    }

    // ---- Y 平面
    for (int j = 0; j < fitH; ++j) {
        const uint8_t* r0 = src.bgra + (size_t)(flip + ydir * yi0[j]) * absStride;
        const uint8_t* r1 = src.bgra + (size_t)(flip + ydir * yi1[j]) * absStride;
        const int fy = yf[j];
        const int fy1 = 256 - fy;
        uint8_t* drow = yPlane + (size_t)(offY + j) * w_ + offX;
        for (int i = 0; i < fitW; ++i) {
            const uint8_t* p00 = r0 + (size_t)xi0[i] * 4;
            const uint8_t* p10 = r0 + (size_t)xi1[i] * 4;
            const uint8_t* p01 = r1 + (size_t)xi0[i] * 4;
            const uint8_t* p11 = r1 + (size_t)xi1[i] * 4;
            const int fx = xf[i], fx1 = 256 - fx;

            int b = ((p00[0] * fx1 + p10[0] * fx) * fy1 + (p01[0] * fx1 + p11[0] * fx) * fy) >> 16;
            int g = ((p00[1] * fx1 + p10[1] * fx) * fy1 + (p01[1] * fx1 + p11[1] * fx) * fy) >> 16;
            int r = ((p00[2] * fx1 + p10[2] * fx) * fy1 + (p01[2] * fx1 + p11[2] * fx) * fy) >> 16;

            int y = (66 * r + 129 * g + 25 * b + 128) >> 8;
            drow[i] = (uint8_t)(y + 16 > 255 ? 255 : (y + 16 < 16 ? 16 : y + 16));
        }
    }

    // ---- UV 平面（4:2:0，每 2×2 取一个色度样本）
    for (int j = 0; j < fitH; j += 2) {
        const uint8_t* r0 = src.bgra + (size_t)(flip + ydir * yi0[j]) * absStride;
        const uint8_t* r1 = src.bgra + (size_t)(flip + ydir * yi1[j]) * absStride;
        const int fy = yf[j], fy1 = 256 - fy;
        uint8_t* drow = uvPlane + (size_t)((offY + j) >> 1) * w_ + (offX & ~1);
        for (int i = 0; i < fitW; i += 2) {
            const uint8_t* p00 = r0 + (size_t)xi0[i] * 4;
            const uint8_t* p10 = r0 + (size_t)xi1[i] * 4;
            const uint8_t* p01 = r1 + (size_t)xi0[i] * 4;
            const uint8_t* p11 = r1 + (size_t)xi1[i] * 4;
            const int fx = xf[i], fx1 = 256 - fx;

            int b = ((p00[0] * fx1 + p10[0] * fx) * fy1 + (p01[0] * fx1 + p11[0] * fx) * fy) >> 16;
            int g = ((p00[1] * fx1 + p10[1] * fx) * fy1 + (p01[1] * fx1 + p11[1] * fx) * fy) >> 16;
            int r = ((p00[2] * fx1 + p10[2] * fx) * fy1 + (p01[2] * fx1 + p11[2] * fx) * fy) >> 16;

            int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            size_t o = (size_t)(i >> 1) * 2;
            drow[o] = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
            drow[o + 1] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
        }
    }
}

// ---------------------------------------------------------------- H.264

static void setCodecU32(ICodecAPI* api, const GUID& id, ULONG v) {
    VARIANT var;
    ::VariantInit(&var);
    var.vt = VT_UI4;
    var.ulVal = v;
    api->SetValue(&id, &var);
    ::VariantClear(&var);
}

static void setCodecBool(ICodecAPI* api, const GUID& id, BOOL v) {
    VARIANT var;
    ::VariantInit(&var);
    var.vt = VT_BOOL;
    var.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
    api->SetValue(&id, &var);
    ::VariantClear(&var);
}

bool VideoEncoder::openH264(int width, int height, int fps, int bitrateKbps) {
    if (!ensureMF()) return false;

    IMFTransform* mft = nullptr;
    bool hw = false;

    // 1) 硬件编码器（只考虑同步 MFT，异步 MFT 需要事件回调，收益不大）
    MFT_REGISTER_TYPE_INFO inInfo = { MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    if (SUCCEEDED(::MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                              MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SYNCMFT |
                              MFT_ENUM_FLAG_SORTANDFILTER,
                              &inInfo, &outInfo, &acts, &count)) && count > 0) {
        for (UINT32 i = 0; i < count && !mft; ++i) {
            if (SUCCEEDED(acts[i]->ActivateObject(IID_PPV_ARGS(&mft))) && mft) hw = true;
            acts[i]->Release();
        }
        ::CoTaskMemFree(acts);
    }

    // 2) 系统自带软件编码器
    if (!mft) {
        if (FAILED(::CoCreateInstance(CLSID_H264_ENCODER_MFT, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&mft))) || !mft) {
            return false;
        }
        hw = false;
    }

    const UINT32 bitrate = (UINT32)bitrateKbps * 1000;

    IMFMediaType* outType = nullptr;
    ::MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    outType->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    ::MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, width, height);
    ::MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, fps, 1);
    ::MFSetAttributeRatio(outType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    HRESULT hr = mft->SetOutputType(0, outType, 0);
    if (FAILED(hr)) {
        // 退一步：从可用类型里挑 H.264
        for (DWORD i = 0; ; ++i) {
            IMFMediaType* t = nullptr;
            if (mft->GetOutputAvailableType(0, i, &t) != S_OK || !t) break;
            GUID sub{};
            if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_H264) {
                t->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
                ::MFSetAttributeSize(t, MF_MT_FRAME_SIZE, width, height);
                ::MFSetAttributeRatio(t, MF_MT_FRAME_RATE, fps, 1);
                hr = mft->SetOutputType(0, t, 0);
                t->Release();
                if (SUCCEEDED(hr)) break;
            } else {
                t->Release();
            }
        }
    }
    outType->Release();
    if (FAILED(hr)) {
        mft->Release();
        return false;
    }

    IMFMediaType* inType = nullptr;
    ::MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    ::MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, width, height);
    ::MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, fps, 1);
    ::MFSetAttributeRatio(inType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = mft->SetInputType(0, inType, 0);
    inType->Release();
    if (FAILED(hr)) {
        mft->Release();
        return false;
    }

    ICodecAPI* api = nullptr;
    if (SUCCEEDED(mft->QueryInterface(IID_CODEC_API, (void**)&api)) && api) {
        setCodecU32(api, CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        setCodecU32(api, CODECAPI_AVEncCommonMeanBitRate, bitrate);
        setCodecU32(api, CODECAPI_AVEncCommonMaxBitRate, bitrate * 3 / 2);
        setCodecU32(api, CODECAPI_AVEncMPVGOPSize, (ULONG)(fps * 2));
        setCodecU32(api, CODECAPI_AVEncMPVDefaultBPictureCount, 0);   // 不要 B 帧：低延迟
        setCodecBool(api, CODECAPI_AVLowLatencyMode, TRUE);
        setCodecBool(api, CODECAPI_AVEncCommonRealTime, TRUE);
        api->Release();
    }

    // 序列参数集（H.264 的 SPS/PPS）
    csd_.clear();
    IMFMediaType* cur = nullptr;
    if (SUCCEEDED(mft->GetOutputCurrentType(0, &cur)) && cur) {
        UINT32 size = 0;
        if (SUCCEEDED(cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size > 0) {
            csd_.resize(size);
            UINT32 got = 0;
            if (FAILED(cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, csd_.data(), size, &got))) csd_.clear();
            else csd_.resize(got);
        }
        cur->Release();
    }

    MFT_OUTPUT_STREAM_INFO si{};
    mft->GetOutputStreamInfo(0, &si);
    mftProvides_ = (si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

    if (!mftProvides_) {
        IMFMediaBuffer* buf = nullptr;
        IMFSample* smp = nullptr;
        if (FAILED(::MFCreateMemoryBuffer((DWORD)((size_t)width * height * 3 / 2 + 65536), &buf)) ||
            !buf || FAILED(::MFCreateSample(&smp)) || !smp) {
            if (buf) buf->Release();
            if (smp) smp->Release();
            mft->Release();
            return false;
        }
        smp->AddBuffer(buf);
        buf->Release();
        outSample_ = smp;
    }

    // 输入 sample（复用，避免每帧分配 3 MB）
    IMFMediaBuffer* inBuf = nullptr;
    IMFSample* inSmp = nullptr;
    const DWORD nv12Size = (DWORD)((size_t)width * height * 3 / 2);
    if (FAILED(::MFCreateMemoryBuffer(nv12Size, &inBuf)) || !inBuf ||
        FAILED(::MFCreateSample(&inSmp)) || !inSmp) {
        if (inBuf) inBuf->Release();
        if (inSmp) inSmp->Release();
        if (outSample_) { ((IMFSample*)outSample_)->Release(); outSample_ = nullptr; }
        mft->Release();
        return false;
    }
    inSmp->AddBuffer(inBuf);
    inSample_ = inSmp;
    inBuffer_ = inBuf;   // sample 已持有一份引用，直到 close 才释放


    mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    mft_ = mft;
    hardware_ = hw;
    nv12Size_ = nv12Size;
    needKey_ = true;
    needConfig_ = true;
    ts_ = 0;
    frameIndex_ = 0;
    return true;
}

void VideoEncoder::appendAnnexB(const uint8_t* p, size_t n) {
    if (n < 4) return;
    // 已经是 Annex-B（部分硬件 MFT 直接给起始码）
    if (p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1))) {
        annexb_.insert(annexb_.end(), p, p + n);
        return;
    }
    size_t i = 0;
    while (i + 4 <= n) {
        uint32_t len = ((uint32_t)p[i] << 24) | ((uint32_t)p[i + 1] << 16) |
                       ((uint32_t)p[i + 2] << 8) | (uint32_t)p[i + 3];
        i += 4;
        if (len == 0 || i + len > n) break;
        annexb_.insert(annexb_.end(), {0, 0, 0, 1});
        annexb_.insert(annexb_.end(), p + i, p + i + len);
        i += len;
    }
}

/** 从 Annex-B 里抽出 SPS/PPS，供没有 MF_MT_MPEG_SEQUENCE_HEADER 的编码器使用 */
void VideoEncoder::extractCsdFromNal() {
    csd_.clear();
    size_t i = 0;
    const size_t n = annexb_.size();
    while (i + 4 <= n) {
        if (!(annexb_[i] == 0 && annexb_[i + 1] == 0 && annexb_[i + 2] == 1)) break;
        size_t start = i;
        i += 3;
        size_t j = i;
        while (j + 3 <= n) {
            if (annexb_[j] == 0 && annexb_[j + 1] == 0 && annexb_[j + 2] == 1) break;
            ++j;
        }
        if (j > i) {
            int nalType = annexb_[i] & 0x1F;
            if (nalType == 7 || nalType == 8) {
                csd_.insert(csd_.end(), annexb_.begin() + start, annexb_.begin() + j);
            }
        }
        i = j;
    }
}

bool VideoEncoder::drainOutput(EncodeResult& out) {
    IMFTransform* mft = (IMFTransform*)mft_;
    if (!mft) return false;

    for (;;) {
        MFT_OUTPUT_DATA_BUFFER ob{};
        ob.dwStreamID = 0;
        ob.pSample = mftProvides_ ? nullptr : (IMFSample*)outSample_;

        DWORD status = 0;
        HRESULT hr = mft->ProcessOutput(0, 1, &ob, &status);
        if (ob.pEvents) ob.pEvents->Release();

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            IMFMediaType* t = nullptr;
            if (SUCCEEDED(mft->GetOutputAvailableType(0, 0, &t)) && t) {
                mft->SetOutputType(0, t, 0);
                t->Release();
            }
            // 重新协商后参数集可能变化，重新读一份
            IMFMediaType* cur = nullptr;
            if (SUCCEEDED(mft->GetOutputCurrentType(0, &cur)) && cur) {
                UINT32 size = 0;
                if (SUCCEEDED(cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size > 0) {
                    std::vector<uint8_t> csd(size);
                    UINT32 got = 0;
                    if (SUCCEEDED(cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, csd.data(), size, &got)) && got) {
                        csd.resize(got);
                        if (csd != csd_) { csd_ = std::move(csd); needConfig_ = true; }
                    }
                }
                cur->Release();
            }
            continue;
        }
        if (FAILED(hr)) break;

        IMFSample* smp = ob.pSample;
        if (!smp) break;

        if (!mftProvides_ && smp != (IMFSample*)outSample_) {
            // MFT 换了一个更大的输出 sample
            if (outSample_) ((IMFSample*)outSample_)->Release();
            outSample_ = smp;
        }

        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(smp->ConvertToContiguousBuffer(&buf)) && buf) {
            BYTE* p = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&p, nullptr, &len)) && p && len) {
                appendAnnexB(p, len);
                buf->Unlock();
            }
            buf->Release();
        }

        UINT32 clean = 0;
        if (SUCCEEDED(smp->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean) {
            out.keyframe = true;
        }

        if (mftProvides_) smp->Release();
    }
    return true;
}

bool VideoEncoder::encodeH264(const RawFrame& src, EncodeResult& out) {
    IMFTransform* mft = (IMFTransform*)mft_;
    if (!mft || !inSample_ || !inBuffer_) return false;

    IMFMediaBuffer* inBuf = (IMFMediaBuffer*)inBuffer_;
    BYTE* p = nullptr;
    DWORD cap = 0;
    if (FAILED(inBuf->Lock(&p, nullptr, &cap)) || !p || cap < nv12Size_) {
        if (p) inBuf->Unlock();
        return false;
    }
    scaleToNv12(src, p);
    inBuf->Unlock();
    inBuf->SetCurrentLength(nv12Size_);

    IMFSample* inSmp = (IMFSample*)inSample_;
    inSmp->SetSampleTime(ts_);
    inSmp->SetSampleDuration(10000000LL / (fps_ > 0 ? fps_ : 15));

    if (needKey_) {
        // 部分 MFT 支持强制 IDR，不支持也无所谓（GOP 只有 2 秒）
        ICodecAPI* api = nullptr;
        if (SUCCEEDED(mft->QueryInterface(IID_CODEC_API, (void**)&api)) && api) {
            VARIANT var;
            ::VariantInit(&var);
            var.vt = VT_UI4;
            var.ulVal = 1;
            api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &var);
            ::VariantClear(&var);
            api->Release();
        }
        needKey_ = false;
    }

    annexb_.clear();
    HRESULT hr = mft->ProcessInput(0, inSmp, 0);
    if (hr == MF_E_NOTACCEPTING) {
        drainOutput(out);
        annexb_.clear();
        hr = mft->ProcessInput(0, inSmp, 0);
    }
    if (FAILED(hr)) return false;

    ts_ += 10000000LL / (fps_ > 0 ? fps_ : 15);
    ++frameIndex_;

    bool keyframe = false;
    drainOutput(out);
    keyframe = out.keyframe;

    if (annexb_.empty()) return true;

    if (csd_.empty()) {
        extractCsdFromNal();
        if (!csd_.empty()) needConfig_ = true;
    }

    // 首个关键帧前补发一次参数集；重连后由主循环再次请求
    if (needConfig_ && !csd_.empty() && (keyframe || frameIndex_ > 1)) {
        out.config.resize(5 + csd_.size());
        out.config[0] = 0x04;
        out.config[1] = (uint8_t)((w_ >> 8) & 0xFF);
        out.config[2] = (uint8_t)(w_ & 0xFF);
        out.config[3] = (uint8_t)((h_ >> 8) & 0xFF);
        out.config[4] = (uint8_t)(h_ & 0xFF);
        std::memcpy(out.config.data() + 5, csd_.data(), csd_.size());
        needConfig_ = false;
    }

    out.frame.resize(1 + annexb_.size());
    out.frame[0] = 0x03;
    std::memcpy(out.frame.data() + 1, annexb_.data(), annexb_.size());
    out.keyframe = keyframe;
    return true;
}

// ---------------------------------------------------------------- JPEG

bool VideoEncoder::encodeJpegFrame(const RawFrame& src, EncodeResult& out) {
    Frame f;
    f.w = w_;
    f.h = h_;
    f.bgra.resize((size_t)w_ * h_ * 4);
    if (src.bgra && src.w > 0 && src.h > 0) {
        // blitFit 只认紧凑排布，先把非紧凑/自下而上的行摆正
        static thread_local std::vector<uint8_t> tight;
        const int stride = src.stride < 0 ? -src.stride : src.stride;
        const size_t rowBytes = (size_t)src.w * 4;
        tight.resize(rowBytes * src.h);
        for (int y = 0; y < src.h; ++y) {
            const uint8_t* row = src.bgra + (size_t)(src.stride < 0 ? src.h - 1 - y : y) * stride;
            std::memcpy(tight.data() + (size_t)y * rowBytes, row, rowBytes);
        }
        blitFit(f.bgra.data(), w_, h_, tight.data(), src.w, src.h);
    }
    std::vector<uint8_t> jpg;
    if (!encodeJpeg(f, jpegQuality_, jpg) || jpg.empty()) return false;
    out.frame = std::move(jpg);
    out.keyframe = true;
    return true;
}

// ---------------------------------------------------------------- 对外

bool VideoEncoder::open(int width, int height, int fps, int bitrateKbps, int jpegQuality,
                        int codecPref, std::wstring& err) {
    close();
    w_ = width & ~1;
    h_ = height & ~1;
    if (w_ < 16) w_ = 16;
    if (h_ < 16) h_ = 16;
    fps_ = fps > 0 ? fps : 15;
    bitrate_ = bitrateKbps > 100 ? bitrateKbps : 100;
    jpegQuality_ = jpegQuality;
    mapSw_ = mapSh_ = 0;

    if (codecPref != JpegOnly) {
        if (openH264(w_, h_, fps_, bitrate_)) return true;
        if (codecPref == H264Only) {
            err = L"H.264 编码器不可用";
            return false;
        }
    }
    // JPEG 回退：WIC 在首次编码时初始化，这里不用准备
    return true;
}

bool VideoEncoder::encode(const RawFrame& src, EncodeResult& out) {
    out.config.clear();
    out.frame.clear();
    out.keyframe = false;
    if (mft_) return encodeH264(src, out);
    return encodeJpegFrame(src, out);
}

void VideoEncoder::close() {
    if (outSample_) { ((IMFSample*)outSample_)->Release(); outSample_ = nullptr; }
    if (inSample_) { ((IMFSample*)inSample_)->Release(); inSample_ = nullptr; }
    inBuffer_ = nullptr;   // sample 持引用
    if (mft_) { ((IMFTransform*)mft_)->Release(); mft_ = nullptr; }
    csd_.clear();
    annexb_.clear();
    needConfig_ = true;
    ts_ = 0;
    frameIndex_ = 0;
}

void VideoEncoder::setBitrateKbps(int kbps) {
    if (kbps < 100) kbps = 100;
    if (kbps == bitrate_) return;
    bitrate_ = kbps;
    if (!mft_) return;
    ICodecAPI* api = nullptr;
    if (SUCCEEDED(((IMFTransform*)mft_)->QueryInterface(IID_CODEC_API, (void**)&api)) && api) {
        setCodecU32(api, CODECAPI_AVEncCommonMeanBitRate, (ULONG)kbps * 1000);
        setCodecU32(api, CODECAPI_AVEncCommonMaxBitRate, (ULONG)kbps * 1500);
        api->Release();
    }
}

void VideoEncoder::forceKeyframe() {
    needKey_ = true;
    needConfig_ = true;
}

const wchar_t* VideoEncoder::codecLabel() const {
    if (!mft_) return L"JPEG";
    return hardware_ ? L"H.264 硬编" : L"H.264 软编";
}
