// 网络：WinHTTP WebSocket + 发送队列 + 账号接口
#pragma once

#include <string>
#include <functional>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <vector>
#include <thread>
#include <cstdint>
#include <memory>

class WsLegacy;

class WsClient {
public:
    ~WsClient();
    bool connect(std::wstring& err);
    bool sendText(const std::string& s);
    bool sendBinary(const uint8_t* p, size_t n);
    void loop();                 // 阻塞接收，直到关闭
    void close();
    bool isOpen() const { return open_.load(); }

    std::function<void(const std::string&)> onText;
    std::function<void()> onClose;

private:
    bool connectWinHttp(std::wstring& err);

    std::mutex mu_;
    void* session_ = nullptr;
    void* conn_ = nullptr;
    void* ws_ = nullptr;
    std::atomic<bool> closing_{false};
    std::atomic<bool> open_{false};
    std::shared_ptr<WsLegacy> legacy_;   // Win7 回退通道
};

/**
 * 发送队列：采集线程只管把编码结果塞进来，真正的网络写由独立线程做。
 *
 * 这样做有两个好处：
 *  - WebSocket 写阻塞时不会把采集线程拖住（否则帧率会随网络抖动掉）；
 *  - 队列积压字节数可以直接当作链路拥塞信号，喂给自适应码率。
 *
 * 视频帧最多积压 3 帧：直播场景积压只会让延迟越来越长，多出来的直接丢。
 */
class FrameSender {
public:
    ~FrameSender() { stop(); }

    void start(WsClient* ws);
    void stop();
    bool pushVideo(std::vector<uint8_t>&& data);
    bool pushCritical(std::vector<uint8_t>&& data, size_t maxPending = 32);
    void clear();

    size_t pendingBytes() const { return pending_.load(); }
    long long sentFrames() const { return sent_.load(); }
    long long sentBytes() const { return bytes_.load(); }
    bool broken() const { return broken_.load(); }

private:
    struct Item {
        std::vector<uint8_t> data;
        bool video = false;
    };
    void run();

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Item> q_;
    std::atomic<size_t> pending_{0};
    std::atomic<long long> sent_{0};
    std::atomic<long long> bytes_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> broken_{false};
    WsClient* ws_ = nullptr;
    std::thread th_;
};

// POST JSON；resp 为响应体（UTF-8）
bool httpPostJson(const std::wstring& host, const std::wstring& path,
                  const std::string& body, int& status,
                  std::string& resp, std::wstring& err);
