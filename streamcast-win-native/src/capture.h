// 采集（屏幕 / 摄像头）+ JPEG 编码
#pragma once

#include "common.h"

struct CaptureOptions {
    int targetW = 1280;
    int targetH = 720;
};

class Capture {
public:
    virtual ~Capture() {}
    virtual bool open(const CaptureOptions& opt, std::wstring& err) = 0;
    /** 抓到一帧返回 true；out 指向采集器内部缓冲，下次 grab 前有效 */
    virtual bool grab(RawFrame& out) = 0;
    virtual void close() = 0;
    /** 屏幕采集可能没有新画面（桌面完全静止），此时 grab 返回 false */
    virtual bool isScreen() const { return false; }
};

/**
 * 屏幕采集：优先 DXGI Desktop Duplication（GPU 侧拿帧，1080p 也几乎不占 CPU），
 * 不可用时回退 GDI BitBlt（老系统 / 远程桌面 / 虚拟机）。
 */
class ScreenCapture : public Capture {
public:
    bool open(const CaptureOptions& opt, std::wstring& err) override;
    bool grab(RawFrame& out) override;
    void close() override;
    bool isScreen() const override { return true; }
    bool usesDxgi() const { return dup_ != nullptr; }
private:
    bool openDxgi();
    bool openGdi(std::wstring& err);
    bool grabDxgi(RawFrame& out);
    bool grabGdi(RawFrame& out);

    CaptureOptions opt_;
    int sw_ = 0, sh_ = 0;

    // DXGI
    void* dev_ = nullptr;         // ID3D11Device*
    void* ctx_ = nullptr;         // ID3D11DeviceContext*
    void* dup_ = nullptr;         // IDXGIOutputDuplication*
    void* staging_ = nullptr;     // ID3D11Texture2D*
    bool mapped_ = false;

    // GDI
    HDC srcDc_ = nullptr;
    HBITMAP srcBmp_ = nullptr, oldSrc_ = nullptr;
    uint8_t* srcBits_ = nullptr;
};

/** 摄像头：Media Foundation Source Reader，强制 RGB32，拷到内部缓冲（处理负 stride） */
class CameraCapture : public Capture {
public:
    bool open(const CaptureOptions& opt, std::wstring& err) override;
    bool grab(RawFrame& out) override;
    void close() override;
    void setDeviceIndex(int i) { deviceIndex_ = i; }
    int srcWidth() const { return srcW_; }
private:
    CaptureOptions opt_;
    int deviceIndex_ = 0;
    void* reader_ = nullptr;   // IMFSourceReader*
    void* source_ = nullptr;   // IMFMediaSource*
    int srcW_ = 0, srcH_ = 0;
    std::vector<uint8_t> buf_;
};

// 枚举摄像头名称（顺序与索引一致）
std::vector<std::wstring> listCameras();

// WIC 编码 JPEG；失败返回 false
bool encodeJpeg(const Frame& f, int quality, std::vector<uint8_t>& out);

// 通用缩放：把 sw×sh 的 BGRA 等比放进 dw×dh（黑边填充）
void blitFit(uint8_t* dst, int dw, int dh,
             const uint8_t* src, int sw, int sh);

// 生成缩略图（等比 cover 到 dstW×dstH，用于界面预览）
void makeThumb(const RawFrame& src, int dstW, int dstH, std::vector<uint8_t>& out);
