// AAC 编码：Media Foundation MFT，输出 ADTS
#include "aacenc.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <cstring>
#include <mutex>

static std::once_flag g_mfOnce;
static bool ensureMF() {
    static bool ok = false;
    std::call_once(g_mfOnce, [] { ok = SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE)); });
    return ok;
}


bool AacEncoder::open(int rate, int channels, int bitrateKbps) {
    close();
    if (!ensureMF()) return false;

    MFT_REGISTER_TYPE_INFO inInfo = { MFMediaType_Audio, MFAudioFormat_PCM };
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Audio, MFAudioFormat_AAC };
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    IMFTransform* mft = nullptr;
    if (SUCCEEDED(::MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER,
                              MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                              &inInfo, &outInfo, &acts, &count)) && count > 0) {
        for (UINT32 i = 0; i < count && !mft; ++i) {
            acts[i]->ActivateObject(IID_PPV_ARGS(&mft));
            acts[i]->Release();
        }
        ::CoTaskMemFree(acts);
    }
    if (!mft) return false;

    IMFMediaType* outT = nullptr;
    ::MFCreateMediaType(&outT);
    outT->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outT->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    outT->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    outT->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)rate);
    outT->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
    outT->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)(bitrateKbps * 1000 / 8));
    outT->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 1);                        // 1 = ADTS
    outT->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);   // AAC-LC
    HRESULT hr = mft->SetOutputType(0, outT, 0);
    outT->Release();
    if (FAILED(hr)) { mft->Release(); return false; }

    IMFMediaType* inT = nullptr;
    ::MFCreateMediaType(&inT);
    inT->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inT->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inT->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    inT->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)rate);
    inT->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
    inT->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, (UINT32)(channels * 2));
    inT->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)(rate * channels * 2));
    hr = mft->SetInputType(0, inT, 0);
    inT->Release();
    if (FAILED(hr)) { mft->Release(); return false; }

    MFT_OUTPUT_STREAM_INFO si{};
    mft->GetOutputStreamInfo(0, &si);
    provides_ = (si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

    const DWORD bytes = 1024 * (DWORD)channels * 2;
    IMFMediaBuffer* buf = nullptr;
    IMFSample* smp = nullptr;
    ::MFCreateMemoryBuffer(bytes, &buf);
    ::MFCreateSample(&smp);
    if (!buf || !smp) {
        if (buf) buf->Release();
        if (smp) smp->Release();
        mft->Release();
        return false;
    }
    smp->AddBuffer(buf);
    inSample_ = smp;
    inBuffer_ = buf;

    if (!provides_) {
        IMFMediaBuffer* ob = nullptr;
        IMFSample* os = nullptr;
        ::MFCreateMemoryBuffer(bytes * 2, &ob);
        ::MFCreateSample(&os);
        if (ob && os) {
            os->AddBuffer(ob);
            outSample_ = os;
        } else {
            if (os) os->Release();
        }
        if (ob) ob->Release();
    }

    mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    mft_ = mft;
    rate_ = rate;
    channels_ = channels;
    ts_ = 0;
    return true;
}

bool AacEncoder::encode(const int16_t* pcm, int frames, std::vector<uint8_t>& adts) {
    adts.clear();
    IMFTransform* mft = (IMFTransform*)mft_;
    if (!mft || !inSample_ || !inBuffer_ || !pcm) return false;

    const DWORD bytes = (DWORD)frames * channels_ * 2;
    IMFMediaBuffer* buf = (IMFMediaBuffer*)inBuffer_;
    BYTE* p = nullptr;
    DWORD cap = 0;
    if (FAILED(buf->Lock(&p, nullptr, &cap)) || !p || cap < bytes) {
        if (p) buf->Unlock();
        return false;
    }
    std::memcpy(p, pcm, bytes);
    buf->Unlock();
    buf->SetCurrentLength(bytes);

    IMFSample* smp = (IMFSample*)inSample_;
    smp->SetSampleTime(ts_);
    const LONGLONG dur = (LONGLONG)frames * 10000000LL / (rate_ > 0 ? rate_ : 48000);
    smp->SetSampleDuration(dur);
    ts_ += dur;

    HRESULT hr = mft->ProcessInput(0, smp, 0);
    if (hr == MF_E_NOTACCEPTING) {
        MFT_OUTPUT_DATA_BUFFER ob{};
        DWORD st = 0;
        ob.pSample = provides_ ? nullptr : (IMFSample*)outSample_;
        mft->ProcessOutput(0, 1, &ob, &st);
        if (ob.pEvents) ob.pEvents->Release();
        if (ob.pSample && provides_) ob.pSample->Release();
        hr = mft->ProcessInput(0, smp, 0);
    }
    if (FAILED(hr)) return false;

    for (;;) {
        MFT_OUTPUT_DATA_BUFFER ob{};
        ob.dwStreamID = 0;
        ob.pSample = provides_ ? nullptr : (IMFSample*)outSample_;
        DWORD status = 0;
        hr = mft->ProcessOutput(0, 1, &ob, &status);
        if (ob.pEvents) ob.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
        if (FAILED(hr)) break;

        IMFSample* out = ob.pSample;
        if (!out) break;

        IMFMediaBuffer* b = nullptr;
        if (SUCCEEDED(out->ConvertToContiguousBuffer(&b)) && b) {
            BYTE* q = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(b->Lock(&q, nullptr, &len)) && q && len) {
                adts.assign(q, q + len);
                b->Unlock();
            }
            b->Release();
        }
        if (provides_) out->Release();
        if (!adts.empty()) break;
    }
    return !adts.empty();
}

void AacEncoder::close() {
    if (inSample_) { ((IMFSample*)inSample_)->Release(); inSample_ = nullptr; }
    inBuffer_ = nullptr;
    if (outSample_) { ((IMFSample*)outSample_)->Release(); outSample_ = nullptr; }
    if (mft_) { ((IMFTransform*)mft_)->Release(); mft_ = nullptr; }
    ts_ = 0;
}
