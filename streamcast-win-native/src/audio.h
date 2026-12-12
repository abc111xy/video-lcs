// 系统声音采集（WASAPI loopback）+ AAC 编码
#pragma once

#include "aacenc.h"
#include "common.h"
#include "net.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/**
 * 共享系统声音：WASAPI loopback 抓默认播放设备，AAC(ADTS) 编码后按 0x02 前缀发送。
 * 与安卓端的屏幕内录一致，观众在网页/App 上能同时听到声音。
 *
 * 任何一步失败都只是"没有声音"，不影响视频推流。
 */
class AudioCapture {
public:
    ~AudioCapture() { stop(); }

    bool start(WsClient* ws, FrameSender* sender, int bitrateKbps = 128);
    void stop();
    bool active() const { return running_.load(); }
    std::wstring error() const;
    long long sentBytes() const { return bytes_.load(); }

private:
    void run();
    bool encodePcm(const int16_t* pcm, int frames);
    void fail(const std::wstring& msg);

    std::atomic<bool> running_{false};
    std::thread th_;
    WsClient* ws_ = nullptr;
    FrameSender* sender_ = nullptr;
    std::atomic<long long> bytes_{0};

    mutable std::mutex errMu_;
    std::wstring error_;

    void* enum_ = nullptr;     // IMMDeviceEnumerator*
    void* dev_ = nullptr;      // IMMDevice*
    void* client_ = nullptr;   // IAudioClient*
    void* capture_ = nullptr;  // IAudioCaptureClient*
    AacEncoder aac_;
    int rate_ = 48000;
    int channels_ = 2;
    int srcCh_ = 2;
    int bits_ = 32;
    bool isFloat_ = true;
    LONGLONG ts_ = 0;
    std::vector<int16_t> acc_;
};
