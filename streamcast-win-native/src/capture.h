// 采集（摄像头 / 屏幕）+ JPEG 编码
#pragma once

#include "common.h"
#include <functional>

struct CaptureOptions {
    int targetW = 1280;
    int targetH = 720;
};

class Capture {
public:
    virtual ~Capture() {}
    virtual bool open(const CaptureOptions& opt, std::wstring& err) = 0;
    virtual bool grab(Frame& out) = 0;
    virtual void close() = 0;
};

// 屏幕：GDI BitBlt 抓主屏，再等比缩放（保持画面比例，必要时加黑边）
class ScreenCapture : public Capture {
public:
    bool open(const CaptureOptions& opt, std::wstring& err) override;
    bool grab(Frame& out) override;
    void close() override;
private:
    CaptureOptions opt_;
    int sw_ = 0, sh_ = 0;
    HDC srcDc_ = nullptr;
    HBITMAP srcBmp_ = nullptr, oldSrc_ = nullptr;
    uint8_t* srcBits_ = nullptr;
    HDC dstDc_ = nullptr;
    HBITMAP dstBmp_ = nullptr, oldDst_ = nullptr;
    uint8_t* dstBits_ = nullptr;
};

// 摄像头：Media Foundation Source Reader，输出 RGB32
class CameraCapture : public Capture {
public:
    bool open(const CaptureOptions& opt, std::wstring& err) override;
    bool grab(Frame& out) override;
    void close() override;
private:
    bool ensureScaler(int sw, int sh);
    CaptureOptions opt_;
    int deviceIndex_ = 0;
    void* reader_ = nullptr;   // IMFSourceReader*
    void* source_ = nullptr;   // IMFMediaSource*
    int srcW_ = 0, srcH_ = 0;
    HDC dstDc_ = nullptr;
    HBITMAP dstBmp_ = nullptr, oldDst_ = nullptr;
    uint8_t* dstBits_ = nullptr;
    int scaledW_ = 0, scaledH_ = 0;
public:
    void setDeviceIndex(int i) { deviceIndex_ = i; }
};

// 枚举摄像头名称（顺序与索引一致）
std::vector<std::wstring> listCameras();

// WIC 编码 JPEG；失败返回 false
bool encodeJpeg(const Frame& f, int quality, std::vector<uint8_t>& out);

// 通用缩放：把 sw×sh 的 BGRA 等比放进 dw×dh（黑边填充）
void blitFit(uint8_t* dst, int dw, int dh,
             const uint8_t* src, int sw, int sh);
