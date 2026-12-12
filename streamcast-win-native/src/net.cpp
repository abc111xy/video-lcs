// WinHTTP 实现
#include "net.h"
#include "common.h"

#include <windows.h>
#include <winhttp.h>
#include <vector>

#pragma comment(lib, "winhttp.lib")

WsClient::~WsClient() { close(); }

bool WsClient::connect(std::wstring& err) {
    close();
    closing_ = false;

    HINTERNET session = ::WinHttpOpen(L"StreamCast/2.0 (Windows)",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        err = L"无法初始化网络组件";
        return false;
    }
    ::WinHttpSetTimeouts(session, 10000, 10000, 20000, 20000);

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

    DWORD upgrade = 1;
    ::WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, &upgrade, sizeof(upgrade));

    BOOL ok = ::WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (!ok) {
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"连接服务器失败，请检查网络";
        return false;
    }
    ok = ::WinHttpReceiveResponse(req, nullptr);
    if (!ok) {
        ::WinHttpCloseHandle(req);
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"服务器未响应（访问码可能已失效）";
        return false;
    }

    HINTERNET ws = ::WinHttpWebSocketCompleteUpgrade(req, 0);
    ::WinHttpCloseHandle(req);
    if (!ws) {
        ::WinHttpCloseHandle(conn);
        ::WinHttpCloseHandle(session);
        err = L"建立实时通道失败";
        return false;
    }

    std::lock_guard<std::mutex> lock(mu_);
    session_ = session;
    conn_ = conn;
    ws_ = ws;
    return true;
}

bool WsClient::sendText(const std::string& s) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!ws_) return false;
    DWORD r = ::WinHttpWebSocketSend((HINTERNET)ws_,
                                     WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                     (void*)s.data(), (DWORD)s.size());
    return r == ERROR_SUCCESS;
}

bool WsClient::sendBinary(const uint8_t* p, size_t n) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!ws_ || !p || n == 0) return false;
    DWORD r = ::WinHttpWebSocketSend((HINTERNET)ws_,
                                     WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                     (void*)p, (DWORD)n);
    return r == ERROR_SUCCESS;
}

void WsClient::loop() {
    HINTERNET ws = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        ws = (HINTERNET)ws_;
    }
    if (!ws) return;

    std::vector<char> buf(64 * 1024);
    std::string text;
    bool open = true;

    while (open && !closing_) {
        DWORD read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
        DWORD r = ::WinHttpWebSocketReceive(ws, buf.data(), (DWORD)buf.size(), &read, &type);
        if (r != ERROR_SUCCESS) break;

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

    if (onClose) onClose();
}

void WsClient::close() {
    closing_ = true;
    HINTERNET ws = nullptr, conn = nullptr, session = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        ws = (HINTERNET)ws_;
        conn = (HINTERNET)conn_;
        session = (HINTERNET)session_;
        ws_ = conn_ = session_ = nullptr;
    }
    if (ws) {
        ::WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        ::WinHttpCloseHandle(ws);
    }
    if (conn) ::WinHttpCloseHandle(conn);
    if (session) ::WinHttpCloseHandle(session);
}

// ---------------------------------------------------------------- HTTP

bool httpPostJson(const std::wstring& host, const std::wstring& path,
                  const std::string& body, int& status,
                  std::string& resp, std::wstring& err) {
    status = 0;
    resp.clear();

    HINTERNET session = ::WinHttpOpen(L"StreamCast/2.0 (Windows)",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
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
