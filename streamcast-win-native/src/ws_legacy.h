// Windows 7 兼容的 WebSocket 客户端：Winsock + Schannel
//
// WinHTTP 的 WebSocket 接口（WinHttpWebSocketCompleteUpgrade 等）从 Windows 8
// 才开始提供，静态链接会导致 Win7 启动时报「无法定位程序输入点」。这里用老系统
// 都自带的 Winsock + Schannel 实现同样的握手与帧格式，协议行为与 WinHTTP 版本一致。
#pragma once

#include <string>
#include <vector>
#include <mutex>
#include <cstdint>

class WsLegacy {
public:
    ~WsLegacy();

    bool connect(std::wstring& err);
    bool sendText(const std::string& s);
    bool sendBinary(const uint8_t* p, size_t n);
    // 1 = 收到完整文本消息（写入 out）；0 = 仅处理了控制帧，继续读；-1 = 连接关闭/出错
    int recv(std::string& out);
    void close();

private:
    bool tlsHandshake(const char* host);
    bool wsHandshake(const char* host);
    bool pump();                       // 从 socket 读数据并解密到 plain_
    int  decryptSome();                // 1=解出明文 0=不完整 -1=出错
    bool tx(const uint8_t* p, size_t n);
    bool tlsSend(const uint8_t* p, size_t n);
    bool wsSendFrame(uint8_t opcode, const uint8_t* p, size_t n);

    void* sock_ = nullptr;             // SOCKET（避免头文件引入 winsock）
    void* cred_ = nullptr;             // CredHandle*
    void* ctx_ = nullptr;              // CtxtHandle*
    bool credOk_ = false;
    bool ctxOk_ = false;
    bool accErr_ = false;              // 连 TLS 凭据都创建不了：系统不支持任何可用协议
    bool useTls_ = true;
    unsigned long long cbHeader_ = 0, cbTrailer_ = 0, cbMaxMsg_ = 0;

    std::vector<uint8_t> inbuf_;       // 收到的密文
    std::string plain_;                // 已解密待解析
    std::string frag_;
    int fragOp_ = 0;
    std::mutex mu_;                    // 保护 Schannel 上下文
    std::mutex txMu_;                  // 串行化发送，避免帧交错
};
