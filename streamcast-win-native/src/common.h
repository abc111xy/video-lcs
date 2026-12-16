// StreamCast 原生版 —— 公共类型与工具
#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <mutex>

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

// 调试日志：仅在 STREAMCAST_LOG=1 时写文件（%TEMP%\streamcast.log），
// 线上默认不开销。用于排查老系统上的连接 / 编码问题。
inline void scLog(const char* fmt, ...) {
    static int on = -1;
    if (on < 0) {
        wchar_t v[8] = {};
        on = ::GetEnvironmentVariableW(L"STREAMCAST_LOG", v, 7) > 0 ? 1 : 0;
    }
    if (!on) return;
    static std::mutex mu;
    std::lock_guard<std::mutex> lock(mu);
    wchar_t path[MAX_PATH] = {};
    DWORD n = ::GetTempPathW(MAX_PATH, path);
    if (n == 0 || n >= MAX_PATH - 16) return;
    wcscat_s(path, L"streamcast.log");
    FILE* f = _wfopen(path, L"a");
    if (!f) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf) - 1, _TRUNCATE, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    SYSTEMTIME st;
    ::GetLocalTime(&st);
    std::fprintf(f, "[%02d:%02d:%02d.%03d] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
    std::fclose(f);
}
