// Winsock + Schannel 实现的 WebSocket 客户端（Windows 7 回退路径）
#define SECURITY_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "ws_legacy.h"
#include "common.h"

#include <sspi.h>
#include <schannel.h>
#include <cstdio>
#include <cstring>
#include <algorithm>

namespace {

bool ensureWsa() {
    static const bool ok = [] {
        WSADATA d;
        return ::WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    return ok;
}

bool sendAll(SOCKET s, const uint8_t* p, size_t n) {
    while (n > 0) {
        int chunk = (int)(n > (1u << 20) ? (1u << 20) : n);
        int k = ::send(s, (const char*)p, chunk, 0);
        if (k <= 0) return false;
        p += k;
        n -= (size_t)k;
    }
    return true;
}

std::string b64(const uint8_t* p, size_t n) {
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve(((n + 2) / 3) * 4);
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)p[i] << 16;
        if (i + 1 < n) v |= (unsigned)p[i + 1] << 8;
        if (i + 2 < n) v |= p[i + 2];
        o += tbl[(v >> 18) & 63];
        o += tbl[(v >> 12) & 63];
        o += (i + 1 < n) ? tbl[(v >> 6) & 63] : '=';
        o += (i + 2 < n) ? tbl[v & 63] : '=';
    }
    return o;
}

uint8_t rnd8() {
    static uint32_t s = 0;
    if (!s) s = (uint32_t)(::GetTickCount() * 2654435761u) ^ 0x9E3779B9u;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return (uint8_t)(s & 0xFF);
}

}  // namespace

WsLegacy::~WsLegacy() { close(); }

void WsLegacy::close() {
    if (sock_) {
        SOCKET s = (SOCKET)sock_;
        sock_ = nullptr;
        ::shutdown(s, SD_BOTH);
        ::closesocket(s);
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (ctxOk_ && ctx_) {
        ::DeleteSecurityContext((PCtxtHandle)ctx_);
        ctxOk_ = false;
    }
    if (credOk_ && cred_) {
        ::FreeCredentialsHandle((PCredHandle)cred_);
        credOk_ = false;
    }
}

bool WsLegacy::connect(std::wstring& err) {
    const char* host = "spl.app.workbuddy.host";
    int port = 443;
    bool tls = true;
    useTls_ = tls;
    scLog("ws7: connect %s:%d tls=%d", host, port, (int)tls);

    if (!ensureWsa()) {
        scLog("ws7: WSAStartup failed");
        err = L"无法初始化网络组件";
        return false;
    }

    addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    char portStr[16];
    std::snprintf(portStr, sizeof(portStr), "%d", port);

    addrinfo* res = nullptr;
    int gai = ::getaddrinfo(host, portStr, &hints, &res);
    if (gai != 0 || !res) {
        scLog("ws7: getaddrinfo failed %d", gai);
        err = L"无法解析服务器地址";
        return false;
    }
    SOCKET s = INVALID_SOCKET;
    for (addrinfo* a = res; a; a = a->ai_next) {
        s = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        // 非阻塞 connect + 10 秒超时，避免目标不可达时界面卡死
        u_long nb = 1;
        ::ioctlsocket(s, FIONBIO, &nb);
        int cr = ::connect(s, a->ai_addr, (int)a->ai_addrlen);
        bool connected = (cr == 0);
        if (!connected && ::WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set wf, ef;
            FD_ZERO(&wf); FD_SET(s, &wf);
            FD_ZERO(&ef); FD_SET(s, &ef);
            timeval tv = { 10, 0 };
            int sel = ::select(0, nullptr, &wf, &ef, &tv);
            if (sel > 0 && !FD_ISSET(s, &ef)) {
                int soerr = 0, sl = sizeof(soerr);
                ::getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soerr, &sl);
                connected = (soerr == 0);
            }
        }
        if (connected) { nb = 0; ::ioctlsocket(s, FIONBIO, &nb); break; }
        ::closesocket(s);
        s = INVALID_SOCKET;
    }
    ::freeaddrinfo(res);
    if (s == INVALID_SOCKET) {
        scLog("ws7: tcp connect failed err=%d", ::WSAGetLastError());
        err = L"连接服务器失败，请检查网络";
        return false;
    }
    int one = 1;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
    sock_ = (void*)(uintptr_t)s;

    if (tls) {
        if (!tlsHandshake(host)) {
            close();
            scLog("ws7: tls handshake failed accErr=%d", accErr_ ? 1 : 0);
            err = accErr_ ? L"系统缺少 TLS 加密支持，请安装 Windows 更新补丁"
                          : L"安全连接失败（TLS 握手未完成）";
            return false;
        }
    }
    if (!wsHandshake(host)) {
        close();
        scLog("ws7: ws handshake failed");
        err = L"建立实时通道失败";
        return false;
    }
    scLog("ws7: connected");
    return true;
}

// ---------------------------------------------------------------- TLS

bool WsLegacy::tlsHandshake(const char* host) {
    // 旧系统（Win7）默认只开 SSL3/TLS1.0，而服务端可能只收 TLS1.2；
    // 依次尝试 TLS1.2 → TLS1.0/1.1/1.2 → 系统默认，谁可用就用谁。
    const DWORD kTls12 = 0x00000800;
    const DWORD kTls11 = 0x00000200;
    const DWORD kTls10 = 0x00000080;
    const DWORD trials[] = { kTls12, kTls12 | kTls11 | kTls10, 0 };

    CredHandle* ch = nullptr;
    for (DWORD protos : trials) {
        SCHANNEL_CRED cred = {};
        cred.dwVersion = SCHANNEL_CRED_VERSION;
        // 老系统根证书库常年不更新，这里不做证书链校验（只用于推流通道）
        cred.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_MANUAL_CRED_VALIDATION;
        cred.grbitEnabledProtocols = protos;

        CredHandle* cand = new CredHandle();
        TimeStamp ts = {};
        SECURITY_STATUS st = ::AcquireCredentialsHandleW(
            nullptr, (LPWSTR)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, nullptr, &cred,
            nullptr, nullptr, cand, &ts);
        if (st == SEC_E_OK) {
            scLog("ws7: tls protocols=%08lx", (unsigned long)protos);
            ch = cand;
            break;
        }
        scLog("ws7: AcquireCredentials proto=%08lx failed %08lx", (unsigned long)protos, (unsigned long)st);
        delete cand;
    }
    if (!ch) {
        accErr_ = true;
        return false;
    }
    cred_ = ch;
    credOk_ = true;

    CtxtHandle* xh = new CtxtHandle();
    ctx_ = xh;

    std::wstring target = fromUtf8(host);
    DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                  ISC_REQ_EXTENDED_ERROR | ISC_REQ_STREAM |
                  ISC_REQ_MANUAL_CRED_VALIDATION;
    std::vector<uint8_t> out(16384);

    SECURITY_STATUS st = SEC_E_OK;
    for (int guard = 0; guard < 16; ++guard) {
        SecBuffer inBuf[2] = {};
        if (!inbuf_.empty()) {
            inBuf[0].BufferType = SECBUFFER_TOKEN;
            inBuf[0].pvBuffer = inbuf_.data();
            inBuf[0].cbBuffer = (ULONG)inbuf_.size();
        } else {
            inBuf[0].BufferType = SECBUFFER_EMPTY;
        }
        inBuf[1].BufferType = SECBUFFER_EMPTY;

        SecBuffer outBuf[2] = {};
        outBuf[0].BufferType = SECBUFFER_TOKEN;
        outBuf[0].pvBuffer = out.data();
        outBuf[0].cbBuffer = (ULONG)out.size();
        outBuf[1].BufferType = SECBUFFER_EMPTY;

        SecBufferDesc inDesc = { SECBUFFER_VERSION, 2, inBuf };
        SecBufferDesc outDesc = { SECBUFFER_VERSION, 2, outBuf };
        DWORD outFlags = 0;
        TimeStamp expiry = {};

        st = ::InitializeSecurityContextW(
            (PCredHandle)cred_, ctxOk_ ? (PCtxtHandle)xh : nullptr, (SEC_WCHAR*)target.c_str(),
            flags, 0, 0, inbuf_.empty() ? nullptr : &inDesc, 0,
            ctxOk_ ? nullptr : xh, &outDesc, &outFlags, &expiry);
        if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) ctxOk_ = true;
        scLog("ws7: isc round=%d st=%08lx in=%d out=%lu ctxOk=%d", guard, (unsigned long)st,
              (int)inbuf_.size(), (unsigned long)outBuf[0].cbBuffer, (int)ctxOk_);

        // 只有成功或需继续时输出缓冲区才有有效 token；
        // INCOMPLETE_MESSAGE 时 cbBuffer 不会被改写，发给服务器会扰乱握手
        if ((st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) && outBuf[0].cbBuffer > 0) {
            if (!sendAll((SOCKET)(uintptr_t)sock_, (const uint8_t*)outBuf[0].pvBuffer, outBuf[0].cbBuffer))
                return false;
        }

        auto consumeExtra = [&](ULONG extra) {
            if (extra > 0 && extra <= inbuf_.size()) {
                ::memmove(inbuf_.data(), inbuf_.data() + (inbuf_.size() - extra), extra);
                inbuf_.resize(extra);
            } else {
                inbuf_.clear();
            }
        };

        if (st == SEC_E_OK) {
            consumeExtra(inBuf[1].cbBuffer);
            break;
        }
        if (st == SEC_I_CONTINUE_NEEDED) {
            consumeExtra(inBuf[1].cbBuffer);
            if (inbuf_.empty()) {
                char tmp[8192];
                int n = ::recv((SOCKET)(uintptr_t)sock_, tmp, sizeof(tmp), 0);
                if (n <= 0) return false;
                inbuf_.insert(inbuf_.end(), tmp, tmp + n);
            }
            continue;
        }
        if (st == SEC_E_INCOMPLETE_MESSAGE) {
            char tmp[8192];
            int n = ::recv((SOCKET)(uintptr_t)sock_, tmp, sizeof(tmp), 0);
            if (n <= 0) { scLog("ws7: tls recv fail n=%d err=%d", n, ::WSAGetLastError()); return false; }
            inbuf_.insert(inbuf_.end(), tmp, tmp + n);
            continue;
        }
        scLog("ws7: InitializeSecurityContext st=%08lx", (unsigned long)st);
        return false;
    }

    SecPkgContext_StreamSizes ss = {};
    SECURITY_STATUS qs = ::QueryContextAttributesW((PCtxtHandle)ctx_, SECPKG_ATTR_STREAM_SIZES, &ss);
    if (qs != SEC_E_OK) {
        scLog("ws7: QueryContextAttributes sizes failed %08lx", (unsigned long)qs);
        return false;
    }
    cbHeader_ = ss.cbHeader;
    cbTrailer_ = ss.cbTrailer;
    cbMaxMsg_ = ss.cbMaximumMessage ? ss.cbMaximumMessage : 16384;
    return true;
}

bool WsLegacy::tlsSend(const uint8_t* p, size_t n) {
    if (!ctxOk_) return false;
    while (n > 0) {
        size_t chunk = n < cbMaxMsg_ ? n : (size_t)cbMaxMsg_;
        std::vector<uint8_t> buf((size_t)cbHeader_ + chunk + (size_t)cbTrailer_);
        SecBuffer bufs[3] = {};
        bufs[0].BufferType = SECBUFFER_STREAM_HEADER;
        bufs[0].pvBuffer = buf.data();
        bufs[0].cbBuffer = (ULONG)cbHeader_;
        bufs[1].BufferType = SECBUFFER_DATA;
        bufs[1].pvBuffer = buf.data() + cbHeader_;
        bufs[1].cbBuffer = (ULONG)chunk;
        bufs[2].BufferType = SECBUFFER_STREAM_TRAILER;
        bufs[2].pvBuffer = buf.data() + cbHeader_ + chunk;
        bufs[2].cbBuffer = (ULONG)cbTrailer_;
        ::memcpy(bufs[1].pvBuffer, p, chunk);
        SecBufferDesc desc = { SECBUFFER_VERSION, 3, bufs };
        {
            SECURITY_STATUS es;
            {
                std::lock_guard<std::mutex> lock(mu_);
                es = ::EncryptMessage((PCtxtHandle)ctx_, 0, &desc, 0);
            }
            if (es != SEC_E_OK) {
                scLog("ws7: EncryptMessage failed %08lx hdr=%lu trailer=%lu chunk=%d", (unsigned long)es,
                      (unsigned long)cbHeader_, (unsigned long)cbTrailer_, (int)chunk);
                return false;
            }
        }
        size_t total = (size_t)bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
        if (!sendAll((SOCKET)(uintptr_t)sock_, buf.data(), total)) return false;
        p += chunk;
        n -= chunk;
    }
    return true;
}

int WsLegacy::decryptSome() {
    if (inbuf_.empty()) return 0;
    SecBuffer buf[4] = {};
    buf[0].BufferType = SECBUFFER_DATA;
    buf[0].pvBuffer = inbuf_.data();
    buf[0].cbBuffer = (ULONG)inbuf_.size();
    for (int i = 1; i < 4; ++i) buf[i].BufferType = SECBUFFER_EMPTY;
    SecBufferDesc desc = { SECBUFFER_VERSION, 4, buf };

    SECURITY_STATUS st;
    {
        std::lock_guard<std::mutex> lock(mu_);
        st = ::DecryptMessage((PCtxtHandle)ctx_, &desc, 0, nullptr);
    }
    if (st == SEC_E_OK) {
        ULONG extra = 0;
        for (int i = 0; i < 4; ++i) {
            if (buf[i].BufferType == SECBUFFER_DATA && buf[i].cbBuffer > 0) {
                plain_.append((const char*)buf[i].pvBuffer, buf[i].cbBuffer);
            } else if (buf[i].BufferType == SECBUFFER_EXTRA) {
                extra = buf[i].cbBuffer;
            }
        }
        if (extra > 0 && extra <= inbuf_.size()) {
            ::memmove(inbuf_.data(), inbuf_.data() + (inbuf_.size() - extra), extra);
            inbuf_.resize(extra);
        } else {
            inbuf_.clear();
        }
        return 1;
    }
    if (st == SEC_E_INCOMPLETE_MESSAGE) return 0;
    return -1;
}

bool WsLegacy::pump() {
    if (!sock_) return false;
    for (;;) {
        if (useTls_ && !inbuf_.empty()) {
            int r = decryptSome();
            if (r > 0) return true;
            if (r < 0) return false;
        }
        char tmp[16384];
        int n = ::recv((SOCKET)(uintptr_t)sock_, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        if (!useTls_) {
            plain_.append(tmp, (size_t)n);
            return true;
        }
        inbuf_.insert(inbuf_.end(), tmp, tmp + n);
    }
}

// ---------------------------------------------------------------- WebSocket

bool WsLegacy::wsHandshake(const char* host) {
    uint8_t key[16];
    for (int i = 0; i < 16; ++i) key[i] = rnd8();

    std::string req = "GET ";
    req += toUtf8(WS_PATH);
    req += " HTTP/1.1\r\nHost: ";
    req += host;
    req += "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ";
    req += b64(key, 16);
    req += "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: StreamCast/2.1\r\n\r\n";

    if (!tx((const uint8_t*)req.data(), req.size())) return false;

    for (;;) {
        size_t end = plain_.find("\r\n\r\n");
        if (end != std::string::npos) {
            std::string head = plain_.substr(0, end);
            plain_.erase(0, end + 4);
            // 状态行：HTTP/1.1 101 Switching Protocols
            size_t sp = head.find(' ');
            if (sp == std::string::npos) return false;
            int code = 0;
            for (size_t i = sp + 1; i < head.size() && head[i] >= '0' && head[i] <= '9'; ++i)
                code = code * 10 + (head[i] - '0');
            scLog("ws7: http upgrade status=%d", code);
            if (code != 101) scLog("ws7: resp=%s", head.substr(0, 200).c_str());
            return code == 101;
        }
        if (plain_.size() > 8192) return false;
        if (!pump()) { scLog("ws7: pump failed during handshake plain=%d inbuf=%d", (int)plain_.size(), (int)inbuf_.size()); return false; }
    }
}

bool WsLegacy::tx(const uint8_t* p, size_t n) {
    if (!sock_) return false;
    std::lock_guard<std::mutex> lock(txMu_);
    if (useTls_) return tlsSend(p, n);
    return sendAll((SOCKET)(uintptr_t)sock_, p, n);
}

bool WsLegacy::wsSendFrame(uint8_t opcode, const uint8_t* p, size_t n) {
    std::string f;
    f.reserve(n + 14);
    f += (char)(0x80 | opcode);
    uint8_t mask[4] = { rnd8(), rnd8(), rnd8(), rnd8() };
    if (n < 126) {
        f += (char)(0x80 | (int)n);
    } else if (n <= 0xFFFF) {
        f += (char)(0x80 | 126);
        f += (char)((n >> 8) & 0xFF);
        f += (char)(n & 0xFF);
    } else {
        f += (char)(0x80 | 127);
        for (int i = 7; i >= 0; --i) f += (char)((n >> (i * 8)) & 0xFF);
    }
    for (int i = 0; i < 4; ++i) f += (char)mask[i];
    size_t base = f.size();
    f.resize(base + n);
    for (size_t i = 0; i < n; ++i) f[base + i] = (char)(p[i] ^ mask[i & 3]);
    return tx((const uint8_t*)f.data(), f.size());
}

bool WsLegacy::sendText(const std::string& s) {
    return wsSendFrame(0x1, (const uint8_t*)s.data(), s.size());
}

bool WsLegacy::sendBinary(const uint8_t* p, size_t n) {
    if (!p || n == 0) return false;
    return wsSendFrame(0x2, p, n);
}

int WsLegacy::recv(std::string& out) {
    for (;;) {
        // 解析 plain_ 里的完整帧
        for (;;) {
            if (plain_.size() < 2) break;
            const uint8_t* p = (const uint8_t*)plain_.data();
            bool fin = (p[0] & 0x80) != 0;
            uint8_t op = p[0] & 0x0F;
            bool masked = (p[1] & 0x80) != 0;
            uint64_t len = p[1] & 0x7F;
            size_t off = 2;
            if (len == 126) {
                if (plain_.size() < 4) break;
                len = ((uint64_t)p[2] << 8) | p[3];
                off = 4;
            } else if (len == 127) {
                if (plain_.size() < 10) break;
                len = 0;
                for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
                off = 10;
            }
            size_t maskOff = off;
            if (masked) {
                if (plain_.size() < off + 4) break;
                off += 4;
            }
            if (len > 16u * 1024 * 1024) return -1;
            if (plain_.size() < off + len) break;

            std::string payload(plain_.data() + off, (size_t)len);
            if (masked) {
                for (size_t i = 0; i < payload.size(); ++i)
                    payload[i] = (char)(payload[i] ^ plain_[maskOff + (i & 3)]);
            }
            plain_.erase(0, off + (size_t)len);

            if (op == 0x8) {  // close
                wsSendFrame(0x8, nullptr, 0);
                return -1;
            }
            if (op == 0x9) {  // ping -> pong
                if (!wsSendFrame(0xA, (const uint8_t*)payload.data(), payload.size())) return -1;
                continue;
            }
            if (op == 0xA) continue;  // pong
            if (op == 0x1 || op == 0x2 || op == 0x0) {
                if (op != 0x0) {
                    frag_.clear();
                    fragOp_ = op;
                }
                frag_.append(payload);
                if (fin) {
                    if (fragOp_ == 0x1) {
                        out.swap(frag_);
                        frag_.clear();
                        return 1;
                    }
                    frag_.clear();  // 二进制帧：主播端用不到
                }
            }
        }
        if (!pump()) return -1;
    }
}
