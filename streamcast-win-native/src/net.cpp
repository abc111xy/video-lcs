// WinHTTP 实现。
// 注意：WinHttpWebSocket* 系列接口从 Windows 8 才有，WinHttpOpen 的
// AUTOMATIC_PROXY 从 Win8.1 才有。这里一律运行时解析并逐级降级，
// 避免在 Win7 上启动即报「无法定位程序输入点」。
#include "net.h"
#include "common.h"
#include "ws_legacy.h"

#include <windows.h>
#include <winhttp.h>
#include <vector>

namespace {

using FnWsUpgrade = HINTERNET(WINAPI*)(HINTERNET, DWORD);
using FnWsSend = DWORD(WINAPI*)(HINTERNET, WINHTTP_WEB_SOCKET_BUFFER_TYPE, void*, DWORD);
using FnWsRecv = DWORD(WINAPI*)(HINTERNET, void*, DWORD, DWORD*, WINHTTP_WEB_SOCKET_BUFFER_TYPE*);
using FnWsClose = DWORD(WINAPI*)(HINTERNET, USHORT, void*, DWORD);

struct WsApi {
    bool ok = false;
    FnWsUpgrade upgrade = nullptr;
    FnWsSend send = nullptr;
    FnWsRecv recv = nullptr;
    FnWsClose close = nullptr;
};

WsApi& wsApi() {
    static WsApi a = [] {
        WsApi x;
        HMODULE m = ::GetModuleHandleW(L"winhttp.dll");
        if (!m) m = ::LoadLibraryW(L"winhttp.dll");
        if (m) {
            x.upgrade = (FnWsUpgrade)::GetProcAddress(m, "WinHttpWebSocketCompleteUpgrade");
            x.send = (FnWsSend)::GetProcAddress(m, "WinHttpWebSocketSend");
            x.recv = (FnWsRecv)::GetProcAddress(m, "WinHttpWebSocketReceive");
            x.close = (FnWsClose)::GetProcAddress(m, "WinHttpWebSocketClose");
        }
        x.ok = x.upgrade && x.send && x.recv && x.close;
        return x;
    }();
    return a;
}

bool envFlag(const wchar_t* name) {
    wchar_t v[8] = {};
    return ::GetEnvironmentVariableW(name, v, 7) > 0 && v[0] != L'0';
}

// Win8.1+ 才有 AUTOMATIC_PROXY，旧系统退回默认（IE）代理设置
HINTERNET openSession() {
    HINTERNET s = ::WinHttpOpen(L"StreamCast/2.1 (Windows)",
                                WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) {
        s = ::WinHttpOpen(L"StreamCast/2.1 (Windows)",
                          WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (s) {
        // 旧系统默认只开 TLS 1.0，显式放开 TLS 1.2/1.1/1.0；老系统不支持时该调用失败，忽略
        DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1 |
                       WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1 |
                       WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        ::WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
    }
    return s;
}

}  // namespace

WsClient::~WsClient() { close(); }

bool WsClient::connect(std::wstring& err) {
    close();
    closing_ = false;

    // 没有 WinHTTP WebSocket（Win7）或强制走回退通道时，用 Winsock + Schannel
    const bool hasWinHttp = wsApi().ok && !envFlag(L"STREAMCAST_WS_LEGACY");
    scLog("ws: winhttp_ws=%d legacy_flag=%d", wsApi().ok ? 1 : 0, envFlag(L"STREAMCAST_WS_LEGACY") ? 1 : 0);

    std::wstring winErr;
    if (hasWinHttp) {
        if (connectWinHttp(winErr)) return true;
        // WinHTTP 这条路不通（代理拦截升级、升级请求被拒等）时，
        // 自动改用直连的 Winsock + Schannel 通道再试一次
        scLog("ws: winhttp failed: %s", toUtf8(winErr).c_str());
        close();
        closing_ = false;
    }

    auto lg = std::make_shared<WsLegacy>();
    std::wstring legErr;
    if (lg->connect(legErr)) {
        std::lock_guard<std::mutex> lock(mu_);
        legacy_ = lg;
        open_ = true;
        return true;
    }
    scLog("ws: legacy failed: %s", toUtf8(legErr).c_str());
    err = (hasWinHttp && !winErr.empty()) ? winErr : legErr;
    if (err.empty()) err = L"连接服务器失败";
    return false;
}

bool WsClient::connectWinHttp(std::wstring& err) {
    HINTERNET session = openSession();
    if (!session) {
        err = L"无法初始化网络组件";
        return false;
    }
    // 接收超时必须关掉（0 = 不限时）：服务端 30 秒才发一次心跳，
    // 之前设 20 秒会导致直播 20 秒后必然读超时断线重连
    ::WinHttpSetTimeouts(session, 10000, 15000, 20000, 0);

    HINTERNET conn = ::WinHttpConnect(session, SITE_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) {
        ::WinHttpCloseHandle(session);
        err = L"无法连接服务器";
        return false;
    }

    HINTERNET req = ::WinHttpOpenRequest(conn, L"GET", WS_PATH, nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         WINHTTP_FLAG_SECURE);
    if (!req) {
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"无法创建请求";
        return false;
    }

    // 官方要求这个选项不带参数（lpBuffer=NULL, dwBufferLength=0）；
    // 传入非空缓冲区在真实 Windows 上会失败，请求将不会带 Upgrade 头
    if (!::WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
        DWORD e = ::GetLastError();
        scLog("ws: set upgrade option failed err=%lu", (unsigned long)e);
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"实时通道初始化失败";
        return false;
    }

    BOOL ok = ::WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (!ok) {
        DWORD e = ::GetLastError();
        scLog("ws: send request failed err=%lu", (unsigned long)e);
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"连接服务器失败，请检查网络";
        return false;
    }
    ok = ::WinHttpReceiveResponse(req, nullptr);
    if (!ok) {
        DWORD e = ::GetLastError();
        scLog("ws: receive response failed err=%lu", (unsigned long)e);
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"服务器未响应（访问码可能已失效）";
        return false;
    }

    DWORD status = 0, slen = sizeof(status);
    ::WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen, WINHTTP_NO_HEADER_INDEX);
    scLog("ws: upgrade http status=%lu", (unsigned long)status);
    if (status != 101) {
        wchar_t msg[96];
        swprintf_s(msg, L"服务器拒绝实时通道（HTTP %lu）", (unsigned long)status);
        err = msg;
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET ws = wsApi().upgrade(req, 0);
    if (!ws) {
        DWORD e = ::GetLastError();
        scLog("ws: upgrade failed err=%lu", (unsigned long)e);
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"建立实时通道失败";
        return false;
    }
    ::WinHttpCloseHandle(req);

    // 让 WinHTTP 自己发心跳（最小 15000 ms），及时发现半开连接
    DWORD keepAlive = 20000;
    ::WinHttpSetOption(ws, WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL, &keepAlive, sizeof(keepAlive));

    std::lock_guard<std::mutex> lock(mu_);
    session_ = session;
    conn_ = conn;
    ws_ = ws;
    open_ = true;
    return true;
}

bool WsClient::sendText(const std::string& s) {
    std::lock_guard<std::mutex> lock(mu_);
    if (legacy_) {
        bool ok = legacy_->sendText(s);
        scLog("ws7 sendText ok=%d: %.120s", ok ? 1 : 0, s.c_str());
        return ok;
    }
    if (!ws_) return false;
    DWORD r = wsApi().send((HINTERNET)ws_,
                           WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                           (void*)s.data(), (DWORD)s.size());
    return r == ERROR_SUCCESS;
}

bool WsClient::sendBinary(const uint8_t* p, size_t n) {
    std::lock_guard<std::mutex> lock(mu_);
    if (legacy_) return legacy_->sendBinary(p, n);
    if (!ws_ || !p || n == 0) return false;
    DWORD r = wsApi().send((HINTERNET)ws_,
                           WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                           (void*)p, (DWORD)n);
    return r == ERROR_SUCCESS;
}

void WsClient::loop() {
    HINTERNET ws = nullptr;
    std::shared_ptr<WsLegacy> lg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        ws = (HINTERNET)ws_;
        lg = legacy_;
    }

    if (lg) {
        std::string text;
        while (!closing_) {
            int r = lg->recv(text);
            if (r < 0) break;
            if (r > 0) {
                scLog("ws7 recv: %.160s", text.c_str());
                if (onText) onText(text);
                text.clear();
            }
        }
        scLog("ws7: loop end closing=%d", closing_ ? 1 : 0);
        open_ = false;
        if (onClose) onClose();
        return;
    }

    if (!ws) return;

    std::vector<char> buf(64 * 1024);
    std::string text;
    bool open = true;

    while (open && !closing_) {
        DWORD read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
        DWORD r = wsApi().recv(ws, buf.data(), (DWORD)buf.size(), &read, &type);
        if (r != ERROR_SUCCESS) {
            scLog("ws: recv ended err=%lu closing=%d", (unsigned long)r, closing_ ? 1 : 0);
            break;
        }

        if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
            type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) {
            text.append(buf.data(), read);
            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                if (onText) onText(text);
                text.clear();
            }
        } else if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            break;
        }
    }

    open_ = false;
    if (onClose) onClose();
}

void WsClient::close() {
    closing_ = true;
    open_ = false;
    HINTERNET ws = nullptr, conn = nullptr, session = nullptr;
    std::shared_ptr<WsLegacy> lg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        ws = (HINTERNET)ws_;
        conn = (HINTERNET)conn_;
        session = (HINTERNET)session_;
        ws_ = conn_ = session_ = nullptr;
        lg = legacy_;
        legacy_.reset();
    }
    if (lg) lg->close();
    if (ws) {
        wsApi().close(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        ::WinHttpCloseHandle(ws);
    }
    if (conn) ::WinHttpCloseHandle(conn);
    if (session) ::WinHttpCloseHandle(session);
}

// ---------------------------------------------------------------- 发送队列

void FrameSender::start(WsClient* ws) {
    stop();
    ws_ = ws;
    running_ = true;
    broken_ = false;
    sent_ = 0;
    bytes_ = 0;
    pending_ = 0;
    th_ = std::thread(&FrameSender::run, this);
}

void FrameSender::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        running_ = false;
    }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
    clear();
}

void FrameSender::clear() {
    std::lock_guard<std::mutex> lock(mu_);
    q_.clear();
    pending_ = 0;
}

bool FrameSender::pushVideo(std::vector<uint8_t>&& data) {
    if (data.empty()) return false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return false;
        // 只保留最近的 3 帧：积压对直播没有任何价值
        int videos = 0;
        for (auto& it : q_) if (it.video) ++videos;
        while (videos >= 3) {
            for (auto it2 = q_.begin(); it2 != q_.end(); ++it2) {
                if (it2->video) {
                    pending_ -= it2->data.size();
                    q_.erase(it2);
                    --videos;
                    break;
                }
            }
        }
        pending_ += data.size();
        q_.push_back(Item{std::move(data), true});
    }
    cv_.notify_one();
    return true;
}

bool FrameSender::pushCritical(std::vector<uint8_t>&& data, size_t maxPending) {
    if (data.empty()) return false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return false;
        if (q_.size() >= maxPending) return false;
        pending_ += data.size();
        q_.push_back(Item{std::move(data), false});
    }
    cv_.notify_one();
    return true;
}

void FrameSender::run() {
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        Item item;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&] { return !q_.empty() || !running_; });
            if (q_.empty()) {
                if (!running_) break;
                continue;
            }
            item = std::move(q_.front());
            q_.pop_front();
        }
        pending_ -= item.data.size();

        WsClient* ws = ws_;
        if (!ws) { broken_ = true; continue; }
        if (!ws->sendBinary(item.data.data(), item.data.size())) {
            broken_ = true;
            clear();
            continue;
        }
        sent_ += 1;
        bytes_ += (long long)item.data.size();
    }
}

// ---------------------------------------------------------------- HTTP

bool httpPostJson(const std::wstring& host, const std::wstring& path,
                  const std::string& body, int& status,
                  std::string& resp, std::wstring& err) {
    status = 0;
    resp.clear();

    HINTERNET session = openSession();
    if (!session) { err = L"无法初始化网络组件"; return false; }
    ::WinHttpSetTimeouts(session, 10000, 10000, 15000, 15000);

    HINTERNET conn = ::WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) {
        ::WinHttpCloseHandle(session);
        err = L"无法连接服务器";
        return false;
    }

    HINTERNET req = ::WinHttpOpenRequest(conn, L"POST", path.c_str(), nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         WINHTTP_FLAG_SECURE);
    if (!req) {
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"无法创建请求";
        return false;
    }

    const wchar_t* headers = L"Content-Type: application/json; charset=utf-8\r\n";
    BOOL ok = ::WinHttpSendRequest(req, headers, (DWORD)-1L,
                                   (LPVOID)body.data(), (DWORD)body.size(),
                                   (DWORD)body.size(), 0);
    if (ok) ok = ::WinHttpReceiveResponse(req, nullptr);
    if (!ok) {
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"网络请求失败，请检查网络";
        return false;
    }

    DWORD code = 0, size = sizeof(code);
    ::WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &code, &size, WINHTTP_NO_HEADER_INDEX);
    status = (int)code;

    char buf[4096];
    DWORD read = 0;
    while (::WinHttpReadData(req, buf, sizeof(buf), &read) && read > 0) {
        resp.append(buf, read);
        if (resp.size() > 64 * 1024) break;
    }

    ::WinHttpCloseHandle(req);
    ::WinHttpCloseHandle(conn);
    ::WinHttpCloseHandle(session);
    return true;
}
