// AAC 编码器（Media Foundation，输出 ADTS 帧）
#pragma once

#include <cstdint>
#include <vector>

class AacEncoder {
public:
    ~AacEncoder() { close(); }
    bool open(int rate, int channels, int bitrateKbps);
    /** 输入 1024 帧 16bit 交织 PCM，输出一帧 ADTS */
    bool encode(const int16_t* pcm, int frames, std::vector<uint8_t>& adts);
    void close();
    bool ok() const { return mft_ != nullptr; }

private:
    void* mft_ = nullptr;         // IMFTransform*
    void* inSample_ = nullptr;
    void* inBuffer_ = nullptr;
    void* outSample_ = nullptr;
    bool provides_ = false;
    int rate_ = 48000;
    int channels_ = 2;
    long long ts_ = 0;
};
