// 网络：WinHTTP WebSocket + 账号接口
#pragma once

#include <string>
#include <functional>
#include <mutex>
#include <atomic>
#include <cstdint>

class WsClient {
public:
    ~WsClient();
    bool connect(std::wstring& err);
    bool sendText(const std::string& s);
    bool sendBinary(const uint8_t* p, size_t n);
    void loop();                 // 阻塞接收，直到关闭
    void close();

    std::function<void(const std::string&)> onText;
    std::function<void()> onClose;

private:
    std::mutex mu_;
    void* session_ = nullptr;
    void* conn_ = nullptr;
    void* ws_ = nullptr;
    std::atomic<bool> closing_{false};
};

// POST JSON；resp 为响应体（UTF-8）
bool httpPostJson(const std::wstring& host, const std::wstring& path,
                  const std::string& body, int& status,
                  std::string& resp, std::wstring& err);
