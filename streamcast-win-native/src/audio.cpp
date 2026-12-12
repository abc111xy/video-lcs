// 系统声音采集（WASAPI loopback）+ AAC(ADTS) 编码
#include "audio.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <algorithm>
#include <cstring>

static const CLSID CLSID_MMDE_ = {0xBCDE0395, 0xE52F, 0x467C,
                                  {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const IID IID_MMDE_ = {0xA95664D2, 0x9614, 0x4F35,
                              {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const IID IID_ACLIENT_ = {0x1CB9AD4C, 0xDBFA, 0x4C32,
                                 {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const IID IID_ACCAPTURE_ = {0xC8ADBD64, 0xE71E, 0x48A0,
                                   {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};

/** 把任意设备格式（float32 / int16 / int32）混成 16bit 立体声 */
static void appendS16(std::vector<int16_t>& out, const BYTE* src, UINT32 frames,
                      int srcCh, int bits, bool isFloat) {
    if (!src || !frames || srcCh <= 0) return;
    const size_t base = out.size();
    out.resize(base + (size_t)frames * 2);
    int16_t* d = out.data() + base;

    auto sampleAt = [&](UINT32 i, int c) -> float {
        size_t k = (size_t)i * srcCh + c;
        if (isFloat) return ((const float*)src)[k];
        if (bits == 16) return ((const int16_t*)src)[k] / 32768.0f;
        if (bits == 32) return (float)(((const int32_t*)src)[k] / 2147483648.0);
        return 0.0f;
    };

    for (UINT32 i = 0; i < frames; ++i) {
        float l = sampleAt(i, 0);
        float r = srcCh > 1 ? sampleAt(i, 1) : l;
        l = std::max(-1.0f, std::min(1.0f, l));
        r = std::max(-1.0f, std::min(1.0f, r));
        d[(size_t)i * 2] = (int16_t)(l * 32767.0f);
        d[(size_t)i * 2 + 1] = (int16_t)(r * 32767.0f);
    }
}

void AudioCapture::fail(const std::wstring& msg) {
    {
        std::lock_guard<std::mutex> lock(errMu_);
        error_ = msg;
    }
    running_ = false;
}

std::wstring AudioCapture::error() const {
    std::lock_guard<std::mutex> lock(errMu_);
    return error_;
}

bool AudioCapture::encodePcm(const int16_t* pcm, int frames) {
    std::vector<uint8_t> adts;
    if (!aac_.encode(pcm, frames, adts) || adts.empty()) return false;
    std::vector<uint8_t> frameOut;
    frameOut.reserve(adts.size() + 1);
    frameOut.push_back(0x02);            // 音频帧标记
    frameOut.insert(frameOut.end(), adts.begin(), adts.end());
    if (sender_) sender_->pushCritical(std::move(frameOut), 256);
    bytes_ += (long long)adts.size();
    return true;
}

void AudioCapture::run() {
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_MMDE_, nullptr, CLSCTX_ALL, IID_MMDE_, (void**)&en)) || !en) {
        fail(L"无法访问音频设备");
        return;
    }
    enum_ = en;

    IMMDevice* dev = nullptr;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev) {
        fail(L"没有可用的播放设备");
        return;
    }
    dev_ = dev;

    IAudioClient* ac = nullptr;
    if (FAILED(dev->Activate(IID_ACLIENT_, CLSCTX_ALL, nullptr, (void**)&ac)) || !ac) {
        fail(L"无法打开音频引擎");
        return;
    }
    client_ = ac;

    WAVEFORMATEX* wf = nullptr;
    if (FAILED(ac->GetMixFormat(&wf)) || !wf) {
        fail(L"无法获取音频格式");
        return;
    }

    srcCh_ = wf->nChannels;
    const int rate = wf->nSamplesPerSec;
    bits_ = wf->wBitsPerSample;
    isFloat_ = (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* ext = (WAVEFORMATEXTENSIBLE*)wf;
        static const GUID subtypeFloat =
            {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
        isFloat_ = ::IsEqualGUID(ext->SubFormat, subtypeFloat) != FALSE;
    }

    HRESULT hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                10000000, 0, wf, nullptr);
    const int channels = std::min(srcCh_, 2);
    ::CoTaskMemFree(wf);
    if (FAILED(hr)) {
        fail(L"音频引擎初始化失败（可能没有播放设备）");
        return;
    }

    IAudioCaptureClient* cc = nullptr;
    if (FAILED(ac->GetService(IID_ACCAPTURE_, (void**)&cc)) || !cc) {
        fail(L"无法读取音频数据");
        return;
    }
    capture_ = cc;

    if (!aac_.open(rate, channels < 1 ? 1 : channels, 128)) {
        fail(L"音频编码器不可用");
        return;
    }

    if (FAILED(ac->Start())) {
        fail(L"无法开始采集系统声音");
        return;
    }

    acc_.reserve((size_t)rate * 2);

    while (running_) {
        UINT32 packet = 0;
        if (FAILED(cc->GetNextPacketSize(&packet))) break;

        while (packet > 0 && running_) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(cc->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
            if (frames) {
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    const size_t base = acc_.size();
                    acc_.resize(base + (size_t)frames * 2, 0);
                } else {
                    appendS16(acc_, data, frames, srcCh_, bits_, isFloat_);
                }
            }
            cc->ReleaseBuffer(frames);
            if (FAILED(cc->GetNextPacketSize(&packet))) break;
        }

        // 攒够一个 AAC 帧就编码；积压过多直接丢，保证声音跟着画面走
        const size_t frameBytes = (size_t)1024 * channels_;
        while (acc_.size() >= frameBytes) {
            if (!encodePcm(acc_.data(), 1024)) break;
            acc_.erase(acc_.begin(), acc_.begin() + frameBytes);
        }
        if (acc_.size() > (size_t)rate * 2) acc_.clear();

        ::Sleep(5);
    }

    if (client_) ((IAudioClient*)client_)->Stop();

    aac_.close();
    if (capture_) { ((IAudioCaptureClient*)capture_)->Release(); capture_ = nullptr; }
    if (client_) { ((IAudioClient*)client_)->Release(); client_ = nullptr; }
    if (dev_) { ((IMMDevice*)dev_)->Release(); dev_ = nullptr; }
    if (enum_) { ((IMMDeviceEnumerator*)enum_)->Release(); enum_ = nullptr; }
    running_ = false;
}

bool AudioCapture::start(WsClient* ws, FrameSender* sender, int bitrateKbps) {
    stop();
    ws_ = ws;
    sender_ = sender;
    {
        std::lock_guard<std::mutex> lock(errMu_);
        error_.clear();
    }
    running_ = true;
    th_ = std::thread(&AudioCapture::run, this);

    // 等初始化结果（最多 2 秒），让界面能立刻给出"有声音/没声音"的反馈
    for (int i = 0; i < 40 && running_; ++i) {
        if (capture_ && aac_.ok()) return true;
        ::Sleep(50);
    }
    return capture_ != nullptr && running_;
}

void AudioCapture::stop() {
    running_ = false;
    if (th_.joinable()) th_.join();
    acc_.clear();
}
