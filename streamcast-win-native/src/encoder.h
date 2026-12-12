// 视频编码：Media Foundation H.264（硬件优先）+ WIC JPEG 回退
#pragma once

#include "common.h"
#include <string>
#include <vector>

struct EncodeResult {
    std::vector<uint8_t> config;   // 0x04 + 宽 + 高 + SPS/PPS（仅 H.264，可能为空）
    std::vector<uint8_t> frame;    // 0x03 + Annex-B（H.264）或裸 JPEG
    bool keyframe = false;
    bool empty() const { return config.empty() && frame.empty(); }
};

/**
 * 编码器：一次遍历完成「等比缩放 + BGRA→NV12 + 编码」，不产生中间大图。
 *
 * H.264 走 Media Foundation MFT：优先硬件编码器（Intel/NVIDIA/AMD），
 * 拿不到再用系统自带的软件 H.264 编码器；两者都不行时回退 JPEG，
 * 保证任何 Windows 10/11 机器都能开播。
 */
class VideoEncoder {
public:
    ~VideoEncoder();

    enum Codec { Auto = 0, H264Only = 1, JpegOnly = 2 };

    bool open(int width, int height, int fps, int bitrateKbps, int jpegQuality,
              int codecPref, std::wstring& err);
    bool encode(const RawFrame& src, EncodeResult& out);

    void close();
    void setBitrateKbps(int kbps);   // 直播中动态调整（自适应码率）
    void forceKeyframe();            // 拥塞恢复 / 重连后请求关键帧

    bool isH264() const { return mft_ != nullptr; }
    bool isHardware() const { return hardware_; }
    const wchar_t* codecLabel() const;
    int bitrateKbps() const { return bitrate_; }
    int width() const { return w_; }
    int height() const { return h_; }

private:
    bool openH264(int width, int height, int fps, int bitrateKbps);
    bool encodeH264(const RawFrame& src, EncodeResult& out);
    bool encodeJpegFrame(const RawFrame& src, EncodeResult& out);
    bool drainOutput(EncodeResult& out);

    /** 等比缩放 + BGRA→NV12（contain 黑边），直接写进编码器输入缓冲 */
    void scaleToNv12(const RawFrame& src, uint8_t* dst);
    void buildAxisMaps(int sw, int sh);
    void appendAnnexB(const uint8_t* p, size_t n);
    void extractCsdFromNal();

    void* mft_ = nullptr;          // IMFTransform*
    void* outSample_ = nullptr;    // IMFSample*
    void* inSample_ = nullptr;     // IMFSample*
    void* inBuffer_ = nullptr;     // IMFMediaBuffer*（sample 持引用）
    bool mftProvides_ = false;
    bool hardware_ = false;
    DWORD nv12Size_ = 0;

    int w_ = 0, h_ = 0, fps_ = 15;
    int bitrate_ = 1500;
    int jpegQuality_ = 65;
    bool needKey_ = true;
    bool needConfig_ = true;

    std::vector<uint8_t> csd_;
    std::vector<uint8_t> annexb_;
    LONGLONG ts_ = 0;
    int frameIndex_ = 0;

    // 缩放映射缓存（源尺寸不变时复用）
    int mapSw_ = 0, mapSh_ = 0;
    int fitW_ = 0, fitH_ = 0, offX_ = 0, offY_ = 0;
    std::vector<int> xIdx0_, xIdx1_, xFrac_;
    std::vector<int> yIdx0_, yIdx1_, yFrac_;
};
