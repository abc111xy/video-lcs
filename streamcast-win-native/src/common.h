// StreamCast 原生版 —— 公共类型与工具
#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>

// 平台部署地址与访问码（与网页、安卓、iOS 保持一致）
#define SITE_HOST L"spl.app.workbuddy.host"
#define SITE_CODE L"QCSF2IFMSA"
#define WS_PATH   L"/ws?sharecode=" SITE_CODE

struct Frame {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> bgra;   // 32bpp BGRA，自上而下
};

/**
 * 采集出来的原始帧：直接指向采集缓冲区，不拷贝。
 * stride 可为负（摄像头常见自下而上），表示每行字节数的绝对值。
 * 指针只在采集器下一次 grab 之前有效。
 */
struct RawFrame {
    const uint8_t* bgra = nullptr;
    int w = 0;
    int h = 0;
    int stride = 0;
};

inline std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

inline std::wstring fromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

// JSON 字符串转义（只处理字符串值里的必要字符；中文按 UTF-8 原样保留）
inline std::string jsonEscape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n";  break;
            case '\r': o += "\\r";  break;
            case '\t': o += "\\t";  break;
            default:
                if ((unsigned char)c < 0x20) break;
                o += c;
        }
    }
    return o;
}
