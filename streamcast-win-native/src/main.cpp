// StreamCast Windows 原生版 —— Win32 界面与推流流程
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>

#include "common.h"
#include "audio.h"
#include "capture.h"
#include "encoder.h"
#include "net.h"
#include "overlay.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")

// ---------------------------------------------------------------- 常量

enum : int {
    IDC_SRC_CAM = 1001, IDC_SRC_SCREEN,
    IDC_DEVICE, IDC_RES, IDC_FPS,
    IDC_QUALITY, IDC_MIRROR, IDC_AUDIO,
    IDC_ROOM, IDC_RAND, IDC_NICK,
    IDC_TOGGLE, IDC_COPY,
    IDC_STATUS, IDC_INFO, IDC_STAT, IDC_ACCOUNT, IDC_FLOAT,
    IDC_LOGIN_EMAIL, IDC_LOGIN_PASS, IDC_LOGIN_GO, IDC_LOGIN_ERR,
    IDC_LOGIN_L1, IDC_LOGIN_L2,
    IDM_TRAY_SHOW = 2001, IDM_TRAY_LIVE, IDM_TRAY_QUIT,
};

#define WM_APP_PREVIEW  (WM_APP + 1)
#define WM_APP_SERVER   (WM_APP + 2)
#define WM_APP_ERROR    (WM_APP + 3)
#define WM_APP_LOGGEDIN (WM_APP + 4)
#define WM_APP_LOGIN_END (WM_APP + 5)
#define WM_APP_CODEC     (WM_APP + 6)
#define WM_APP_TRAY      (WM_APP + 7)
#define WM_APP_OVERLAY   (WM_APP + 8)

// 深色配色
static const COLORREF C_BG      = RGB(0x12, 0x14, 0x1A);
static const COLORREF C_PANEL   = RGB(0x1B, 0x1F, 0x27);
static const COLORREF C_PANEL2  = RGB(0x23, 0x28, 0x33);
static const COLORREF C_LINE    = RGB(0x2C, 0x32, 0x3D);
static const COLORREF C_TEXT    = RGB(0xE8, 0xEA, 0xF0);
static const COLORREF C_MUTED   = RGB(0x8A, 0x93, 0xA6);
static const COLORREF C_PRIMARY = RGB(0x3B, 0x82, 0xF6);
static const COLORREF C_GREEN   = RGB(0x22, 0xC5, 0x5E);
static const COLORREF C_DANGER  = RGB(0xEF, 0x44, 0x44);

// ---------------------------------------------------------------- 全局

static HWND g_hwnd = nullptr;
static HINSTANCE g_inst = nullptr;
static HFONT g_fontUI = nullptr, g_fontTitle = nullptr, g_fontSmall = nullptr, g_fontMono = nullptr;
static const wchar_t* g_uiFont = L"Microsoft YaHei UI";
static HBRUSH g_brBg = nullptr, g_brPanel = nullptr;
static int g_dpi = 96;

static std::wstring g_email, g_token;
static std::wstring g_deviceName;
static std::vector<std::wstring> g_cams;
static int g_camIdx = 0;
static int g_source = 0;        // 0 摄像头 1 屏幕
static int g_resIdx = 1;        // 480/720/1080
static int g_fps = 15;
static int g_quality = 65;
static std::wstring g_room;
static bool g_mirror = true;
static bool g_audioOn = false;

static HWND g_login = nullptr;
static std::atomic<bool> g_loginOpen{false};
static std::atomic<bool> g_loginBusy{false};
static long long g_lastFrames = 0, g_lastBytes = 0;
static ULONGLONG g_lastTick = 0;
static std::wstring g_loginError;
static HWND g_loginEmail = nullptr, g_loginPass = nullptr, g_loginErr = nullptr;

static int S(int v) { return ::MulDiv(v, g_dpi, 96); }

// ---------------------------------------------------------------- 会话

struct Session {
    WsClient ws;
    FrameSender sender;
    VideoEncoder enc;
    AudioCapture audio;
    bool audioOn = false;
    std::wstring audioError;
    std::thread wsThread, capThread;

    std::atomic<bool> running{false};
    std::atomic<bool> joined{false};
    std::atomic<bool> rejoin{false};
    std::atomic<int> viewers{0};
    std::atomic<long long> frames{0};      // 已编码帧数
    std::atomic<long long> bytes{0};       // 已编码字节数
    std::atomic<int> encFps{0};            // 实际编码帧率
    std::atomic<int> sendFps{0};

    std::wstring room, nick;
    int quality = 65, fps = 15;
    bool camera = true, mirror = true;
    int deviceIndex = 0;
    int resIdx = 1;
    std::wstring codecName = L"JPEG";
    ULONGLONG startedAt = 0;

    // 自适应码率（AIMD）
    int maxBitrate = 2500;
    int curBitrate = 2500;
    int congested = 0, clear = 0;
    ULONGLONG lastBitrateChange = 0;
    bool degraded = false;

    // 拥塞跳帧
    bool dropping = false;
    bool resyncPending = false;

    std::mutex thumbMu;
    std::vector<uint8_t> thumb;
    int thumbW = 0, thumbH = 0;
    bool hasThumb = false;
    std::atomic<bool> thumbDirty{false};
};

static std::mutex g_sessMu;
static Session* g_session = nullptr;
static OverlayWindow g_overlay;
static bool g_overlayWanted = true;   // 用户是否希望显示悬浮窗
static int g_overlayX = -1, g_overlayY = -1;
static HBITMAP g_prevDib = nullptr;
static void* g_prevBits = nullptr;
static int g_prevW = 0, g_prevH = 0;
static ULONGLONG g_lastThumbPush = 0;
static NOTIFYICONDATAW g_nid{};
static bool g_trayAdded = false;

// ---------------------------------------------------------------- 工具

static std::wstring getIniPath() {
    wchar_t appdata[MAX_PATH] = {};
    DWORD n = ::GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    std::wstring base = n ? appdata : L".";
    base += L"\\StreamCast";
    ::CreateDirectoryW(base.c_str(), nullptr);
    return base + L"\\config.ini";
}

static void loadConfig() {
    std::wstring ini = getIniPath();
    wchar_t buf[512];
    auto read = [&](const wchar_t* key, const wchar_t* def) -> std::wstring {
        ::GetPrivateProfileStringW(L"user", key, def, buf, 512, ini.c_str());
        return buf;
    };
    g_email = read(L"email", L"");
    g_token = read(L"token", L"");
    g_deviceName = read(L"device", L"");
    g_room = read(L"room", L"");
    g_fps = _wtoi(read(L"fps", L"15").c_str());
    g_quality = _wtoi(read(L"quality", L"65").c_str());
    g_resIdx = _wtoi(read(L"res", L"1").c_str());
    g_source = _wtoi(read(L"source", L"0").c_str());
    g_mirror = read(L"mirror", L"1") == L"1";
    g_audioOn = read(L"audio", L"0") == L"1";
    g_overlayWanted = read(L"overlay", L"1") == L"1";
    g_overlayX = _wtoi(read(L"overlayX", L"-1").c_str());
    g_overlayY = _wtoi(read(L"overlayY", L"-1").c_str());
    if (g_fps <= 0) g_fps = 15;
    if (g_quality < 20) g_quality = 65;
}

static void saveConfig() {
    std::wstring ini = getIniPath();
    ::WritePrivateProfileStringW(L"user", L"email", g_email.c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"token", g_token.c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"device", g_deviceName.c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"room", g_room.c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"fps", std::to_wstring(g_fps).c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"quality", std::to_wstring(g_quality).c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"res", std::to_wstring(g_resIdx).c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"source", std::to_wstring(g_source).c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"mirror", g_mirror ? L"1" : L"0", ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"audio", g_audioOn ? L"1" : L"0", ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"overlay", g_overlayWanted ? L"1" : L"0", ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"overlayX", std::to_wstring(g_overlayX).c_str(), ini.c_str());
    ::WritePrivateProfileStringW(L"user", L"overlayY", std::to_wstring(g_overlayY).c_str(), ini.c_str());
}

static std::wstring jsonStr(const std::string& utf8, const char* key) {
    std::string pat = std::string("\"") + key + "\":\"";
    size_t p = utf8.find(pat);
    if (p == std::string::npos) return L"";
    p += pat.size();
    size_t e = utf8.find('"', p);
    if (e == std::string::npos) return L"";
    return fromUtf8(utf8.substr(p, e - p));
}

static int jsonInt(const std::string& utf8, const char* key, int def) {
    std::string pat = std::string("\"") + key + "\":";
    size_t p = utf8.find(pat);
    if (p == std::string::npos) return def;
    p += pat.size();
    while (p < utf8.size() && (utf8[p] == ' ' || utf8[p] == '"')) ++p;
    int v = 0;
    bool any = false;
    while (p < utf8.size() && utf8[p] >= '0' && utf8[p] <= '9') { v = v * 10 + (utf8[p] - '0'); ++p; any = true; }
    return any ? v : def;
}

static void setStat(const std::wstring& s) {
    ::SetWindowTextW(::GetDlgItem(g_hwnd, IDC_STAT), s.c_str());
}

static void setInfo(const std::wstring& s) {
    ::SetWindowTextW(::GetDlgItem(g_hwnd, IDC_INFO), s.c_str());
}

static void dbgLog(const char* line) {
    FILE* f = nullptr;
    if (fopen_s(&f, "C:\\sc-debug.txt", "a") == 0 && f) {
        fputs(line, f);
        fputc('\n', f);
        fclose(f);
    }
}

static COLORREF g_statusColor = C_MUTED;
static void setStatus(const std::wstring& s, COLORREF color) {
    g_statusColor = color;
    HWND w = ::GetDlgItem(g_hwnd, IDC_STATUS);
    if (w) { ::SetWindowTextW(w, s.c_str()); ::InvalidateRect(w, nullptr, TRUE); }
}

static void pickFromMenu(HWND h, int ctrl, const std::vector<std::wstring>& items,
                         int cur, std::function<void(int)> onPick) {
    HMENU menu = ::CreatePopupMenu();
    for (int i = 0; i < (int)items.size(); ++i) {
        UINT flags = MF_STRING | (i == cur ? MF_CHECKED : 0);
        ::AppendMenuW(menu, flags, (UINT_PTR)(i + 1), items[i].c_str());
    }
    RECT r;
    ::GetWindowRect(::GetDlgItem(h, ctrl), &r);
    int cmd = ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
                               r.left, r.bottom + S(4), 0, h, nullptr);
    ::DestroyMenu(menu);
    if (cmd > 0 && (cmd - 1) < (int)items.size()) onPick(cmd - 1);
}

static void copyToClipboard(const std::wstring& text) {
    if (!::OpenClipboard(g_hwnd)) return;
    ::EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (h) {
        void* p = ::GlobalLock(h);
        if (p) {
            memcpy(p, text.c_str(), bytes);
            ::GlobalUnlock(h);
            ::SetClipboardData(CF_UNICODETEXT, h);
        }
    }
    ::CloseClipboard();
}

static std::wstring inviteText(const std::wstring& room) {
    return L"我在直播｜网站 " SITE_HOST L" 分享码 " SITE_CODE L" 房间号 " + room;
}

// ---------------------------------------------------------------- 自绘

static void fillRound(HDC dc, const RECT& r, COLORREF color, int radius) {
    HBRUSH br = ::CreateSolidBrush(color);
    HRGN rgn = ::CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1,
                                    S(radius), S(radius));
    ::FillRgn(dc, rgn, br);
    ::DeleteObject(rgn);
    ::DeleteObject(br);
}

static void drawButton(const DRAWITEMSTRUCT* dis) {
    HDC dc = dis->hDC;
    RECT rc = dis->rcItem;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    int id = (int)dis->CtlID;

    bool primary = (id == IDC_TOGGLE || id == IDC_LOGIN_GO ||
                    id == IDC_SRC_CAM || id == IDC_SRC_SCREEN);
    bool isSourceOn = (id == IDC_SRC_CAM && g_source == 0) ||
                      (id == IDC_SRC_SCREEN && g_source == 1);
    if (id == IDC_SRC_CAM || id == IDC_SRC_SCREEN) primary = isSourceOn;

    COLORREF bg, fg, border;
    if (primary) {
        bg = disabled ? RGB(0x33, 0x38, 0x44) : (pressed ? RGB(0x2C, 0x6C, 0xD8) : C_PRIMARY);
        fg = disabled ? C_MUTED : RGB(0xFF, 0xFF, 0xFF);
        border = bg;
    } else {
        bg = pressed ? C_PANEL2 : C_PANEL;
        fg = disabled ? C_MUTED : C_TEXT;
        border = C_LINE;
    }

    fillRound(dc, rc, bg, 8);
    if (!primary) {
        HBRUSH br = ::CreateSolidBrush(border);
        HPEN pen = ::CreatePen(PS_SOLID, 1, border);
        HGDIOBJ ob = ::SelectObject(dc, br), op = ::SelectObject(dc, pen);
        ::SelectObject(dc, ::GetStockObject(NULL_BRUSH));
        ::RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, S(8), S(8));
        ::SelectObject(dc, ob); ::SelectObject(dc, op);
        ::DeleteObject(br); ::DeleteObject(pen);
    }

    wchar_t text[128] = {};
    ::GetWindowTextW(dis->hwndItem, text, 128);
    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, fg);
    HGDIOBJ oldFont = ::SelectObject(dc, g_fontUI);
    ::DrawTextW(dc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    ::SelectObject(dc, oldFont);
}

static void drawCheckbox(const DRAWITEMSTRUCT* dis) {
    HDC dc = dis->hDC;
    RECT rc = dis->rcItem;
    // BS_OWNERDRAW 会覆盖按钮类型，BM_GETCHECK 对它无效，状态直接读全局变量
    bool checked = (dis->CtlID == IDC_MIRROR) ? g_mirror : g_audioOn;
    ::FillRect(dc, &rc, g_brBg);

    RECT box = { rc.left, rc.top + (rc.bottom - rc.top - S(18)) / 2,
                 rc.left + S(18), rc.top + (rc.bottom - rc.top - S(18)) / 2 + S(18) };
    fillRound(dc, box, checked ? C_PRIMARY : C_PANEL2, 4);
    if (checked) {
        HPEN pen = ::CreatePen(PS_SOLID, S(2), RGB(255, 255, 255));
        HGDIOBJ old = ::SelectObject(dc, pen);
        ::MoveToEx(dc, box.left + S(5), box.top + S(9), nullptr);
        ::LineTo(dc, box.left + S(8), box.top + S(12));
        ::LineTo(dc, box.left + S(13), box.top + S(5));
        ::SelectObject(dc, old);
        ::DeleteObject(pen);
    } else {
        HPEN pen = ::CreatePen(PS_SOLID, 1, RGB(0x46, 0x4E, 0x5E));
        HGDIOBJ old = ::SelectObject(dc, pen);
        HGDIOBJ ob = ::SelectObject(dc, ::GetStockObject(NULL_BRUSH));
        ::RoundRect(dc, box.left, box.top, box.right, box.bottom, S(4), S(4));
        ::SelectObject(dc, ob);
        ::SelectObject(dc, ob); ::SelectObject(dc, old);
        ::DeleteObject(pen);
    }

    wchar_t text[64] = {};
    ::GetWindowTextW(dis->hwndItem, text, 64);
    RECT tr = rc;
    tr.left = box.right + S(8);
    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, C_TEXT);
    HGDIOBJ oldFont = ::SelectObject(dc, g_fontUI);
    ::DrawTextW(dc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    ::SelectObject(dc, oldFont);
}

// ---------------------------------------------------------------- 推流线程

static void postError(const std::wstring& msg) {
    auto* p = new std::wstring(msg);
    ::PostMessageW(g_hwnd, WM_APP_ERROR, 0, (LPARAM)p);
}

static std::string buildJoin(const Session& s) {
    std::string j = "{\"type\":\"join\",\"room\":\"" + toUtf8(s.room) + "\",\"role\":\"sender\"";
    std::string nick = toUtf8(s.nick.empty() ? L"桌面主播" : s.nick);
    j += ",\"name\":\"" + jsonEscape(nick) + "\"";
    j += ",\"title\":\"" + jsonEscape(nick) + "\"";
    if (!g_token.empty()) j += ",\"token\":\"" + jsonEscape(toUtf8(g_token)) + "\"";
    j += "}";
    return j;
}

static void capThreadProc(Session* s);

static int estimateBitrateKbps(int w, int h, int fps) {
    double px = (double)w * h;
    double base = 2200.0 * (px / (1280.0 * 720.0));
    base *= (fps / 30.0);
    base *= 0.8 + (g_quality - 30) / 60.0 * 0.4;
    int v = (int)(base + 0.5);
    return std::max(600, std::min(8000, v));
}

static void sendMeta(Session* s, int w, int h) {
    char meta[256];
    sprintf_s(meta, "{\"type\":\"meta\",\"width\":%d,\"height\":%d,\"fps\":%d,\"quality\":%d,\"codec\":\"%s\"}",
              w, h, s->fps, s->quality, s->enc.isH264() ? "h264" : "jpeg");
    s->ws.sendText(meta);
}

static void wsThreadProc(Session* s) {
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    int fails = 0;
    while (s->running) {
        std::wstring err;
        bool ok = s->ws.connect(err);
        if (ok) {
            fails = 0;
            s->ws.onText = [s](const std::string& t) {
                auto* copy = new std::string(t);
                ::PostMessageW(g_hwnd, WM_APP_SERVER, 0, (LPARAM)copy);
            };
            s->ws.onClose = [s]() {
                s->joined = false;
                s->sender.clear();
            };
            s->ws.sendText(buildJoin(*s));
            s->ws.loop();          // 阻塞到连接断开
            s->joined = false;
            if (!s->running) break;
            // 断线重连：采集线程继续跑，队列满了自然丢帧
            s->rejoin = true;
            for (int i = 0; i < 10 && s->running; ++i) ::Sleep(100);
            continue;
        }

        if (!s->running) break;
        ++fails;
        scLog("ws: connect failed #%d: %s", fails, toUtf8(err).c_str());
        if (fails > 5) {
            postError(err.empty() ? L"连接服务器失败" : err);
            s->running = false;
            break;
        }
        for (int i = 0; i < 10 && s->running; ++i) ::Sleep(100);
    }
}

static void capThreadProc(Session* s) {
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    for (int i = 0; i < 120 && s->running && !s->joined; ++i) ::Sleep(100);
    if (!s->running || !s->joined) return;

    const int shortSide = (s->resIdx <= 0) ? 480 : (s->resIdx == 1 ? 720 : 1080);
    int w = (shortSide * 16 / 9) & ~1;
    int h = shortSide & ~1;

    CaptureOptions opt;
    opt.targetW = w;
    opt.targetH = h;

    std::unique_ptr<Capture> cap;
    if (s->camera) {
        auto cam = std::make_unique<CameraCapture>();
        cam->setDeviceIndex(s->deviceIndex);
        std::wstring err;
        if (!cam->open(opt, err)) { postError(err); s->running = false; return; }
        cap = std::move(cam);
    } else {
        auto scr = std::make_unique<ScreenCapture>();
        std::wstring err;
        if (!scr->open(opt, err)) { postError(err); s->running = false; return; }
        cap = std::move(scr);
    }

    s->maxBitrate = estimateBitrateKbps(w, h, s->fps);
    s->curBitrate = s->maxBitrate;
    s->lastBitrateChange = ::GetTickCount64();

    std::wstring encErr;
    if (!s->enc.open(w, h, s->fps, s->curBitrate, s->quality, VideoEncoder::Auto, encErr)) {
        postError(encErr);
        s->running = false;
        return;
    }
    s->codecName = s->enc.codecLabel();
    ::PostMessageW(g_hwnd, WM_APP_CODEC, 0, 0);

    s->sender.start(&s->ws);
    sendMeta(s, w, h);
    s->startedAt = ::GetTickCount64();

    if (s->audioOn) {
        if (!s->audio.start(&s->ws, &s->sender, 128)) {
            s->audioError = s->audio.error();
            ::PostMessageW(g_hwnd, WM_APP_CODEC, 1, 0);
        }
    }

    const int interval = 1000 / (s->fps > 0 ? s->fps : 15);
    ULONGLONG next = ::GetTickCount64();
    int frameNo = 0;
    int encFails = 0;
    RawFrame raw;
    EncodeResult er;
    std::vector<uint8_t> thumb;

    while (s->running) {
        ULONGLONG now = ::GetTickCount64();
        if (now < next) {
            ULONGLONG wait = next - now;
            ::Sleep((DWORD)(wait > 20 ? 20 : wait));
            continue;
        }
        next += interval;
        // 落后超过一帧就不追：直播要的是"当前"，不是补帧
        if (next + interval < now) next = now + interval;

        if (s->rejoin.exchange(false)) {
            sendMeta(s, w, h);
            s->enc.forceKeyframe();
        }

        if (!cap->grab(raw)) {
            ::Sleep(4);        // 屏幕静止 / 摄像头暂时没给帧
            continue;
        }

        // ---- 拥塞跳帧：积压说明链路跟不上，直接丢到直播边缘
        size_t pend = s->sender.pendingBytes();
        if (!s->dropping && pend > 512 * 1024) {
            s->dropping = true;
            s->resyncPending = true;
        } else if (s->dropping && pend < 128 * 1024) {
            s->dropping = false;
        }
        if (s->resyncPending) {
            std::vector<uint8_t> resync(1, 0x05);
            s->sender.pushCritical(std::move(resync));
            s->enc.forceKeyframe();
            s->resyncPending = false;
        }

        // ---- 自适应码率：队列积压降档，长时间空闲回升
        if (pend > 384 * 1024) { ++s->congested; s->clear = 0; }
        else if (pend < 64 * 1024) { ++s->clear; s->congested = 0; }
        ULONGLONG now2 = ::GetTickCount64();
        if (now2 - s->lastBitrateChange > 1500) {
            int floorKbps = std::max(400, s->maxBitrate / 3);
            if (s->congested >= 2 && s->curBitrate > floorKbps) {
                s->curBitrate = std::max(floorKbps, s->curBitrate * 3 / 4);
                s->enc.setBitrateKbps(s->curBitrate);
                s->lastBitrateChange = now2;
                s->congested = 0;
                s->degraded = true;
            } else if (s->clear >= 6 && s->curBitrate < s->maxBitrate) {
                s->curBitrate = std::min(s->maxBitrate,
                                         s->curBitrate + std::max(80, s->maxBitrate / 8));
                s->enc.setBitrateKbps(s->curBitrate);
                s->lastBitrateChange = now2;
                s->clear = 0;
            }
        }

        if (!s->enc.encode(raw, er)) {
            // 硬件编码器中途失效时自动退回 JPEG，避免一直黑屏
            if (++encFails > 30 && s->enc.isH264()) {
                s->enc.close();
                std::wstring e2;
                s->enc.open(w, h, s->fps, s->curBitrate, s->quality, VideoEncoder::JpegOnly, e2);
                s->codecName = s->enc.codecLabel();
                sendMeta(s, w, h);
                ::PostMessageW(g_hwnd, WM_APP_CODEC, 0, 0);
                encFails = 0;
            }
            continue;
        }
        encFails = 0;

        const size_t frameBytes = er.frame.size();
        const bool key = er.keyframe;

        if (!er.config.empty()) s->sender.pushCritical(std::move(er.config));
        if (!er.frame.empty()) {
            // 拥塞期间只放关键帧，否则接收端等不到可解码的帧
            if (!s->dropping || key) {
                s->sender.pushVideo(std::move(er.frame));
                s->bytes += (long long)frameBytes;
                s->frames++;
            }
        }

        ++frameNo;
        if ((frameNo % 3) == 0) {
            makeThumb(raw, 320, 180, thumb);
            {
                std::lock_guard<std::mutex> lock(s->thumbMu);
                s->thumb = thumb;
                s->thumbW = 320;
                s->thumbH = 180;
                s->hasThumb = true;
            }
            s->thumbDirty = true;
            ::PostMessageW(g_hwnd, WM_APP_PREVIEW, 0, 0);
        }
    }

    s->audio.stop();
    s->sender.stop();
    s->enc.close();
    cap->close();
    s->running = false;
}

// ---------------------------------------------------------------- 登录

static void doLoginAsync(HWND wnd) {
    if (g_loginBusy.exchange(true)) return;
    wchar_t email[256] = {}, pass[256] = {};
    ::GetWindowTextW(::GetDlgItem(wnd, IDC_LOGIN_EMAIL), email, 256);
    ::GetWindowTextW(::GetDlgItem(wnd, IDC_LOGIN_PASS), pass, 256);
    ::SetWindowTextW(::GetDlgItem(wnd, IDC_LOGIN_ERR), L"");
    if (email[0] == 0 || pass[0] == 0) {
        ::SetWindowTextW(::GetDlgItem(wnd, IDC_LOGIN_ERR), L"请填写邮箱和密码");
        g_loginBusy = false;
        return;
    }

    std::wstring we = email, wp = pass;
    std::thread([we, wp] {
        std::string body = "{\"email\":\"" + jsonEscape(toUtf8(we)) +
                           "\",\"password\":\"" + jsonEscape(toUtf8(wp)) + "\"}";
        std::wstring path = L"/api/auth/login?sharecode=" SITE_CODE;
        int status = 0;
        std::string resp;
        std::wstring err;
        bool ok = httpPostJson(SITE_HOST, path, body, status, resp, err);
        std::wstring msg;
        std::wstring token;
        if (!ok) {
            msg = err;
        } else if (status == 200) {
            token = jsonStr(resp, "token");
            if (token.empty()) msg = L"登录返回异常，请稍后再试";
        } else {
            std::wstring e = jsonStr(resp, "error");
            msg = e.empty() ? L"邮箱或密码不正确" : e;
        }
        ::PostMessageW(g_hwnd, WM_APP_LOGGEDIN, (WPARAM)new std::wstring(msg),
                       (LPARAM)new std::wstring(token));
        g_loginBusy = false;
    }).detach();
}

static LRESULT CALLBACK LoginProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CREATE: {
            ::SetWindowTextW(h, L"登录 StreamCast");
            HINSTANCE inst = (HINSTANCE)::GetWindowLongPtrW(h, GWLP_HINSTANCE);

            auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                          int x, int y, int cw, int ch, int id) {
                HWND c = ::CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                           S(x), S(y), S(cw), S(ch), h, (HMENU)(INT_PTR)id, inst, nullptr);
                ::SendMessageW(c, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
                return c;
            };
            mk(L"STATIC", L"邮箱", SS_LEFT, 28, 30, 60, 22, IDC_LOGIN_L1);
            g_loginEmail = mk(L"EDIT", L"", ES_LEFT | ES_AUTOHSCROLL | WS_BORDER, 28, 56, 364, 32, IDC_LOGIN_EMAIL);
            mk(L"STATIC", L"密码", SS_LEFT, 28, 100, 60, 22, IDC_LOGIN_L2);
            g_loginPass = mk(L"EDIT", L"", ES_LEFT | ES_PASSWORD | ES_AUTOHSCROLL | WS_BORDER, 28, 126, 364, 32, IDC_LOGIN_PASS);
            g_loginErr = mk(L"STATIC", L"", SS_LEFT, 28, 168, 364, 22, IDC_LOGIN_ERR);
            HWND go = mk(L"BUTTON", L"登录", BS_OWNERDRAW, 28, 198, 364, 40, IDC_LOGIN_GO);
            (void)go;
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = (HDC)w;
            ::SetTextColor(dc, (HWND)l == g_loginErr ? C_DANGER : C_TEXT);
            ::SetBkColor(dc, C_PANEL);
            return (LRESULT)g_brPanel;
        }
        case WM_CTLCOLOREDIT: {
            HDC dc = (HDC)w;
            ::SetTextColor(dc, C_TEXT);
            ::SetBkColor(dc, C_PANEL2);
            static HBRUSH br = ::CreateSolidBrush(C_PANEL2);
            return (LRESULT)br;
        }
        case WM_DRAWITEM: drawButton((DRAWITEMSTRUCT*)l); return TRUE;
        case WM_COMMAND: {
            if (LOWORD(w) == IDC_LOGIN_GO) doLoginAsync(h);
            return 0;
        }
        case WM_CLOSE: ::DestroyWindow(h); return 0;
        case WM_DESTROY:
            g_login = nullptr;
            g_loginOpen = false;
            ::PostThreadMessageW(::GetCurrentThreadId(), WM_APP_LOGIN_END, 0, 0);
            return 0;
    }
    return ::DefWindowProcW(h, m, w, l);
}

static void showLogin(HWND parent) {
    if (g_login && ::IsWindow(g_login)) {
        ::SetForegroundWindow(g_login);
        return;
    }
    WNDCLASSW wc = {};
    wc.lpfnWndProc = LoginProc;
    wc.hInstance = g_inst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_brPanel;
    wc.lpszClassName = L"StreamCastLogin";
    ::RegisterClassW(&wc);

    RECT pr;
    ::GetWindowRect(parent, &pr);
    int w = S(420), h = S(280);
    int x = pr.left + ((pr.right - pr.left) - w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - h) / 2;

    g_login = ::CreateWindowExW(WS_EX_DLGMODALFRAME, L"StreamCastLogin", L"登录",
                                WS_POPUP | WS_CAPTION | WS_SYSMENU,
                                x, y, w, h, parent, nullptr, g_inst, nullptr);
    if (!g_login) return;

    // 深色标题栏
    BOOL dark = TRUE;
    ::DwmSetWindowAttribute(g_login, 20, &dark, sizeof(dark));

    ::EnableWindow(parent, FALSE);
    ::ShowWindow(g_login, SW_SHOW);
    ::SetForegroundWindow(g_login);
    ::SetFocus(::GetDlgItem(g_login, IDC_LOGIN_EMAIL));

    g_loginOpen = true;
    MSG msg;
    while (g_loginOpen && ::GetMessageW(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_APP_LOGIN_END) break;
        if (!::IsDialogMessageW(g_login, &msg)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }
    ::EnableWindow(parent, TRUE);
    ::SetForegroundWindow(parent);
}

// ---------------------------------------------------------------- 会话控制

static void updateUiForLive(bool live) {
    ::SetWindowTextW(::GetDlgItem(g_hwnd, IDC_TOGGLE), live ? L"停止直播" : L"开始直播");
    ::EnableWindow(::GetDlgItem(g_hwnd, IDC_SRC_CAM), !live);
    ::EnableWindow(::GetDlgItem(g_hwnd, IDC_SRC_SCREEN), !live);
    ::EnableWindow(::GetDlgItem(g_hwnd, IDC_RES), !live);
    ::EnableWindow(::GetDlgItem(g_hwnd, IDC_ROOM), !live);
    ::EnableWindow(::GetDlgItem(g_hwnd, IDC_NICK), !live);
    ::EnableWindow(::GetDlgItem(g_hwnd, IDC_DEVICE), !live);
    ::SetWindowTextW(::GetDlgItem(g_hwnd, IDC_FLOAT), L"悬浮窗");
    ::InvalidateRect(g_hwnd, nullptr, TRUE);
}

static void showOverlay(bool on) {
    g_overlayWanted = on;
    if (on) {
        if (g_overlayX >= 0 && g_overlayY >= 0) g_overlay.moveTo(g_overlayX, g_overlayY);
        g_overlay.show(true);
    } else {
        g_overlay.show(false);
    }
    saveConfig();
    ::InvalidateRect(g_hwnd, nullptr, TRUE);
}

static void stopLive() {
    Session* s = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_sessMu);
        s = g_session;
        g_session = nullptr;
    }
    if (!s) return;

    s->running = false;
    s->ws.close();
    if (s->wsThread.joinable()) s->wsThread.join();
    if (s->capThread.joinable()) s->capThread.join();
    delete s;

    ::KillTimer(g_hwnd, 1);
    updateUiForLive(false);
    g_overlay.show(false);
    setStatus(L"已停止", C_MUTED);
    setStat(L"观看 0 · 0 fps · 0.0 Mbps");
    InvalidateRect(g_hwnd, nullptr, TRUE);
}

static std::wstring currentRoom() {
    wchar_t buf[64] = {};
    ::GetWindowTextW(::GetDlgItem(g_hwnd, IDC_ROOM), buf, 64);
    return buf;
}

static void startLive() {
    if (g_token.empty()) {
        showLogin(g_hwnd);
        return;
    }
    std::wstring room = currentRoom();
    if (room.empty()) {
        room = std::to_wstring(1000 + (::GetTickCount() % 9000));
        ::SetWindowTextW(::GetDlgItem(g_hwnd, IDC_ROOM), room.c_str());
    }

    g_room = room;
    saveConfig();

    auto* s = new Session();
    s->room = room;
    wchar_t nick[128] = {};
    ::GetWindowTextW(::GetDlgItem(g_hwnd, IDC_NICK), nick, 128);
    s->nick = nick;
    s->camera = (g_source == 0);
    s->deviceIndex = g_camIdx;
    s->resIdx = g_resIdx;
    s->fps = g_fps;
    s->quality = g_quality;
    s->mirror = g_mirror;
    s->audioOn = g_audioOn;
    s->running = true;

    {
        std::lock_guard<std::mutex> lock(g_sessMu);
        g_session = s;
    }

    updateUiForLive(true);
    ::SetTimer(g_hwnd, 1, 1000, nullptr);
    setStatus(L"正在连接…", C_MUTED);
    setInfo(L"房间 " + room + L" · 分享码 " SITE_CODE);
    setStat(L"观看 0 · 0 fps · 0.0 Mbps");

    if (g_overlayWanted) showOverlay(true);

    s->wsThread = std::thread(wsThreadProc, s);
    s->capThread = std::thread(capThreadProc, s);
}

// ---------------------------------------------------------------- 主窗口

static void layout(HWND h) {
    auto move = [&](int id, int x, int y, int w, int hh) {
        HWND c = ::GetDlgItem(h, id);
        if (c) ::MoveWindow(c, S(x), S(y), S(w), S(hh), TRUE);
    };
    move(IDC_SRC_CAM, 76, 100, 88, 32);
    move(IDC_SRC_SCREEN, 168, 100, 72, 32);
    move(IDC_DEVICE, 300, 100, 200, 200);
    move(IDC_RES, 566, 100, 116, 200);
    move(IDC_FPS, 738, 100, 84, 200);
    move(IDC_QUALITY, 76, 148, 240, 30);
    move(IDC_MIRROR, 370, 148, 104, 28);
    move(IDC_AUDIO, 480, 148, 150, 28);
    move(IDC_ROOM, 76, 194, 120, 34);
    move(IDC_RAND, 204, 194, 64, 34);
    move(IDC_NICK, 348, 194, 180, 34);
    move(IDC_TOGGLE, 28, 248, 180, 46);
    move(IDC_COPY, 220, 248, 132, 46);
    move(IDC_FLOAT, 360, 248, 116, 46);
    move(IDC_STATUS, 488, 262, 384, 24);
    move(IDC_ACCOUNT, 760, 22, 112, 32);

    ::SetWindowPos(::GetDlgItem(h, IDC_DEVICE), nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
}

static void paintMain(HWND h, HDC dc) {
    RECT rc;
    ::GetClientRect(h, &rc);
    ::FillRect(dc, &rc, g_brBg);
    ::SetBkMode(dc, TRANSPARENT);

    // 标题
    ::SetTextColor(dc, C_TEXT);
    HGDIOBJ old = ::SelectObject(dc, g_fontTitle);
    RECT tr = { S(28), S(18), S(500), S(56) };
    ::DrawTextW(dc, L"StreamCast", -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    ::SelectObject(dc, old);

    ::SelectObject(dc, g_fontSmall);
    ::SetTextColor(dc, C_MUTED);
    RECT sr = { S(30), S(52), S(700), S(74) };
    ::DrawTextW(dc, L"Windows 原生版 · 低延迟推流", -1, &sr, DT_LEFT | DT_TOP | DT_SINGLELINE);
    ::SelectObject(dc, old);

    // 分隔线
    RECT line = { S(28), S(84), rc.right - S(28), S(85) };
    HBRUSH lb = ::CreateSolidBrush(C_LINE);
    ::FillRect(dc, &line, lb);
    ::DeleteObject(lb);

    // 字段标签
    ::SelectObject(dc, g_fontSmall);
    ::SetTextColor(dc, C_MUTED);
    auto label = [&](const wchar_t* t, int x, int y, int w) {
        RECT r = { S(x), S(y), S(x + w), S(y + 32) };
        ::DrawTextW(dc, t, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    };
    label(L"来源", 28, 100, 44);
    label(L"设备", 258, 100, 40);
    label(L"分辨率", 516, 100, 46);
    label(L"帧率", 686, 100, 36);
    label(L"画质", 28, 148, 44);
    label(L"房间号", 28, 194, 48);
    label(L"昵称", 300, 194, 44);
    label(L"屏幕直播可把系统声音一起推出去", 642, 148, 250);

    // 画质数值
    wchar_t q[8];
    swprintf_s(q, L"%d", g_quality);
    ::SetTextColor(dc, C_TEXT);
    RECT qr = { S(322), S(148), S(370), S(178) };
    ::DrawTextW(dc, q, -1, &qr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // 预览框
    RECT pv = { S(28), S(318), rc.right - S(28), S(758) };
    fillRound(dc, pv, RGB(0x0A, 0x0C, 0x10), 12);

    // 预览画面（缩略图 320×180，绘制时放大，避免每帧搬 2 MB）
    Session* s = nullptr;
    { std::lock_guard<std::mutex> lock(g_sessMu); s = g_session; }
    bool drew = false;
    if (s) {
        std::lock_guard<std::mutex> lock(s->thumbMu);
        if (s->hasThumb && !s->thumb.empty() && s->thumbW > 0) {
            const int aw = pv.right - pv.left - S(16);
            const int ah = pv.bottom - pv.top - S(16);
            double sc = (std::min)((double)aw / s->thumbW, (double)ah / s->thumbH);
            int w = (int)(s->thumbW * sc), hh = (int)(s->thumbH * sc);
            int x = pv.left + (pv.right - pv.left - w) / 2;
            int y = pv.top + (pv.bottom - pv.top - hh) / 2;

            if (g_prevW != s->thumbW || g_prevH != s->thumbH || !g_prevDib) {
                if (g_prevDib) { ::DeleteObject(g_prevDib); g_prevDib = nullptr; }
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = s->thumbW;
                bi.bmiHeader.biHeight = -s->thumbH;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                HDC tmp = ::CreateCompatibleDC(dc);
                g_prevDib = ::CreateDIBSection(tmp, &bi, DIB_RGB_COLORS, &g_prevBits, nullptr, 0);
                ::DeleteDC(tmp);
                g_prevW = s->thumbW;
                g_prevH = s->thumbH;
            }
            if (g_prevDib && g_prevBits) {
                memcpy(g_prevBits, s->thumb.data(),
                       (size_t)s->thumbW * s->thumbH * 4);
                HDC mem = ::CreateCompatibleDC(dc);
                HGDIOBJ oldBmp = ::SelectObject(mem, g_prevDib);
                ::SetStretchBltMode(dc, HALFTONE);
                ::SetBrushOrgEx(dc, 0, 0, nullptr);
                bool flip = (s->mirror && s->camera);
                ::StretchBlt(dc, flip ? x + w : x, y, flip ? -w : w, hh,
                             mem, 0, 0, s->thumbW, s->thumbH, SRCCOPY);
                ::SelectObject(mem, oldBmp);
                ::DeleteDC(mem);
                drew = true;
            }
        }
    }
    if (!drew) {
        ::SelectObject(dc, g_fontUI);
        ::SetTextColor(dc, RGB(0x4A, 0x51, 0x60));
        RECT pr2 = pv;
        ::DrawTextW(dc, g_source == 0 ? L"摄像头预览" : L"屏幕预览", -1, &pr2,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        ::SelectObject(dc, old);
    }

    // 底部信息
    ::SelectObject(dc, g_fontSmall);
    ::SetTextColor(dc, C_MUTED);
    RECT ir = { S(28), S(770), rc.right - S(28), S(794) };
    std::wstring info = L"网站 " SITE_HOST L" · 分享码 " SITE_CODE;
    std::wstring curRoom = currentRoom();
    if (!curRoom.empty()) info = L"房间 " + curRoom + L" · " + info;
    if (s && s->enc.width() > 0) {
        info = std::wstring(s->enc.codecLabel()) + L" " +
               std::to_wstring(s->enc.width()) + L"×" + std::to_wstring(s->enc.height()) +
               L" · " + info;
    }
    ::DrawTextW(dc, info.c_str(), -1, &ir, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    ::SelectObject(dc, old);
}

static void removeTray();

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CREATE: {
            g_hwnd = h;
            auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                          int x, int y, int cw, int ch, int id, DWORD ex = 0) {
                HWND c = ::CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style,
                                           S(x), S(y), S(cw), S(ch), h, (HMENU)(INT_PTR)id, g_inst, nullptr);
                ::SendMessageW(c, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
                return c;
            };

            mk(L"BUTTON", L"摄像头", BS_OWNERDRAW, 76, 100, 88, 32, IDC_SRC_CAM);
            mk(L"BUTTON", L"屏幕", BS_OWNERDRAW, 168, 100, 72, 32, IDC_SRC_SCREEN);

            HWND dev = mk(L"BUTTON", L"未检测到摄像头", BS_OWNERDRAW, 300, 100, 200, 32, IDC_DEVICE);

            HWND res = mk(L"BUTTON", L"720P", BS_OWNERDRAW, 566, 100, 116, 32, IDC_RES);
            (void)res;
            HWND fps = mk(L"BUTTON", L"15 fps", BS_OWNERDRAW, 738, 100, 84, 32, IDC_FPS);
            (void)fps;

            HWND track = mk(L"msctls_trackbar32", L"", TBS_HORZ | TBS_NOTICKS, 76, 148, 240, 30, IDC_QUALITY);
            ::SendMessageW(track, TBM_SETRANGE, TRUE, MAKELONG(30, 90));
            ::SendMessageW(track, TBM_SETPOS, TRUE, g_quality);

            mk(L"BUTTON", L"预览镜像", BS_OWNERDRAW, 370, 148, 104, 28, IDC_MIRROR);
            mk(L"BUTTON", L"共享系统声音", BS_OWNERDRAW, 480, 148, 150, 28, IDC_AUDIO);

            mk(L"EDIT", L"", ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER | WS_BORDER, 76, 194, 120, 34, IDC_ROOM);
            mk(L"BUTTON", L"随机", BS_OWNERDRAW, 204, 194, 64, 34, IDC_RAND);
            mk(L"EDIT", L"", ES_LEFT | ES_AUTOHSCROLL | WS_BORDER, 348, 194, 180, 34, IDC_NICK);

            mk(L"BUTTON", L"开始直播", BS_OWNERDRAW, 28, 248, 180, 46, IDC_TOGGLE);
            mk(L"BUTTON", L"复制邀请", BS_OWNERDRAW, 220, 248, 132, 46, IDC_COPY);
            mk(L"BUTTON", L"悬浮窗", BS_OWNERDRAW, 360, 248, 116, 46, IDC_FLOAT);
            mk(L"STATIC", L"准备就绪", SS_LEFT, 488, 262, 384, 24, IDC_STATUS);

            HWND acc = mk(L"BUTTON", L"登录", BS_OWNERDRAW, 760, 22, 112, 32, IDC_ACCOUNT);
            if (!g_token.empty()) ::SetWindowTextW(acc, L"退出账号");

            // 默认值
            if (!g_room.empty()) {
                ::SetWindowTextW(::GetDlgItem(h, IDC_ROOM), g_room.c_str());
            } else {
                wchar_t roomBuf[16];
                swprintf_s(roomBuf, L"%d", 1000 + (::GetTickCount() % 9000));
                ::SetWindowTextW(::GetDlgItem(h, IDC_ROOM), roomBuf);
            }

            g_cams = listCameras();
            if (g_cams.empty()) {
                ::SetWindowTextW(dev, L"未检测到摄像头");
            } else {
                g_camIdx = 0;
                ::SetWindowTextW(dev, g_cams[0].c_str());
            }
            {
                const wchar_t* resNames[] = { L"480P", L"720P", L"1080P" };
                ::SetWindowTextW(res, resNames[g_resIdx < 0 || g_resIdx > 2 ? 1 : g_resIdx]);
                wchar_t fb[24];
                swprintf_s(fb, L"%d fps", g_fps);
                ::SetWindowTextW(fps, fb);
            }

            if (g_source == 1) {
                ::SetWindowTextW(::GetDlgItem(h, IDC_SRC_CAM), L"摄像头");
            }
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = ::BeginPaint(h, &ps);
            paintMain(h, dc);
            ::EndPaint(h, &ps);
            return 0;
        }

        case WM_ERASEBKGND: return 1;

        case WM_CTLCOLORBTN:
            return (LRESULT)g_brBg;

        case WM_CTLCOLORSTATIC: {
            HDC dc = (HDC)w;
            ::SetTextColor(dc, ::GetDlgCtrlID((HWND)l) == IDC_STATUS ? g_statusColor : C_MUTED);
            ::SetBkColor(dc, C_BG);
            return (LRESULT)g_brBg;
        }

        case WM_CTLCOLOREDIT: {
            HDC dc = (HDC)w;
            ::SetTextColor(dc, C_TEXT);
            ::SetBkColor(dc, C_PANEL2);
            static HBRUSH br = ::CreateSolidBrush(C_PANEL2);
            return (LRESULT)br;
        }

        case WM_CTLCOLORLISTBOX: {
            HDC dc = (HDC)w;
            ::SetTextColor(dc, C_TEXT);
            ::SetBkColor(dc, C_PANEL2);
            static HBRUSH br = ::CreateSolidBrush(C_PANEL2);
            return (LRESULT)br;
        }

        case WM_DRAWITEM: {
            auto* dis = (DRAWITEMSTRUCT*)l;
            if (dis->CtlID == IDC_MIRROR || dis->CtlID == IDC_AUDIO) drawCheckbox(dis);
            else drawButton(dis);
            return TRUE;
        }

        case WM_TIMER: {
            if (w != 1) return 0;
            Session* s = nullptr;
            { std::lock_guard<std::mutex> lock(g_sessMu); s = g_session; }
            if (!s || !s->running) return 0;
            ULONGLONG now = ::GetTickCount64();
            long long f = s->sender.sentFrames(), b = s->sender.sentBytes();
            double dt = (now - g_lastTick) / 1000.0;
            if (dt < 0.8) return 0;

            int fps = (int)((f - g_lastFrames) / dt + 0.5);
            double mbps = (b - g_lastBytes) * 8.0 / dt / 1e6;
            g_lastFrames = f;
            g_lastBytes = b;
            g_lastTick = now;
            s->sendFps = fps;

            wchar_t buf[220];
            if (s->joined) {
                const wchar_t* audioTag = L"";
                if (s->audioOn && !s->audio.active()) audioTag = L" · 无系统声音";
                else if (s->audioOn) audioTag = L" · 有声";
                // 实际帧率长期低于设定值，说明编码或采集跟不上
                const wchar_t* loadTag =
                    (fps > 0 && fps * 10 < s->fps * 7) ? L" · 编码吃力，可降分辨率" : L"";
                swprintf_s(buf, L"%s · %d 人观看 · %d fps · %.1f Mbps%s%s%s",
                           s->enc.codecLabel(), s->viewers.load(), fps, mbps,
                           s->degraded ? L" · 已降码率" : L"", audioTag, loadTag);
                setStatus(buf, C_GREEN);
            } else {
                swprintf_s(buf, L"重连中… · %s · %d fps", s->enc.codecLabel(), fps);
                setStatus(buf, C_MUTED);
            }

            OverlayState st;
            st.live = s->joined;
            st.viewers = s->viewers.load();
            st.fps = fps;
            st.mbps = mbps;
            st.width = s->enc.width();
            st.height = s->enc.height();
            st.codec = s->enc.codecLabel();
            st.room = s->room;
            st.startedAt = s->startedAt;
            g_overlay.setState(st);
            return 0;
        }

        case WM_HSCROLL: {
            HWND track = (HWND)l;
            if (track && ::GetDlgCtrlID(track) == IDC_QUALITY) {
                g_quality = (int)::SendMessageW(track, TBM_GETPOS, 0, 0);
                RECT r = { S(322), S(148), S(380), S(178) };
                ::InvalidateRect(h, &r, TRUE);
            }
            return 0;
        }

        case WM_APP_PREVIEW: {
            RECT pv = { S(28), S(318), S(900 - 28), S(758) };
            ::InvalidateRect(h, &pv, FALSE);
            // 悬浮窗预览：节流到 5 fps，隐藏时也保持最新一帧
            {
                ULONGLONG now = ::GetTickCount64();
                if (now - g_lastThumbPush > 200) {
                    g_lastThumbPush = now;
                    Session* s = nullptr;
                    { std::lock_guard<std::mutex> lock(g_sessMu); s = g_session; }
                    if (s && s->thumbDirty.exchange(false)) {
                        std::lock_guard<std::mutex> lock(s->thumbMu);
                        g_overlay.setThumb(s->thumb, s->thumbW, s->thumbH);
                    }
                }
            }
            return 0;
        }

        case WM_APP_CODEC: {
            Session* s = nullptr;
            { std::lock_guard<std::mutex> lock(g_sessMu); s = g_session; }
            if (s) {
                if (w == 1 && !s->audioError.empty()) {
                    setStatus(std::wstring(L"视频已开播 · 系统声音不可用：") + s->audioError, C_MUTED);
                } else {
                    setStatus(std::wstring(L"已连接 · ") + s->enc.codecLabel(), C_GREEN);
                }
                setInfo(L"房间 " + s->room + L" · " SITE_CODE);
            }
            return 0;
        }

        case WM_APP_OVERLAY: {
            if (w == 1) stopLive();
            else if (w == 2) { ::ShowWindow(h, SW_RESTORE); ::SetForegroundWindow(h); }
            return 0;
        }

        case WM_APP_TRAY: {
            if (l == WM_LBUTTONDBLCLK) {
                ::ShowWindow(h, SW_RESTORE);
                ::SetForegroundWindow(h);
            } else if (l == WM_RBUTTONUP) {
                HMENU menu = ::CreatePopupMenu();
                ::AppendMenuW(menu, MF_STRING, IDM_TRAY_SHOW, L"显示主界面");
                ::AppendMenuW(menu, MF_STRING, IDM_TRAY_LIVE, g_session ? L"停止直播" : L"开始直播");
                ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                ::AppendMenuW(menu, MF_STRING, IDM_TRAY_QUIT, L"退出");
                POINT pt;
                ::GetCursorPos(&pt);
                ::SetForegroundWindow(h);
                int cmd = (int)::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
                                                pt.x, pt.y, 0, h, nullptr);
                ::DestroyMenu(menu);
                if (cmd == IDM_TRAY_SHOW) {
                    ::ShowWindow(h, SW_RESTORE);
                    ::SetForegroundWindow(h);
                } else if (cmd == IDM_TRAY_LIVE) {
                    if (g_session) stopLive(); else startLive();
                } else if (cmd == IDM_TRAY_QUIT) {
                    ::DestroyWindow(h);
                }
            }
            return 0;
        }

        case WM_APP_SERVER: {
            auto* txt = (std::string*)l;
            std::string t = *txt;
            delete txt;
            std::wstring type = jsonStr(t, "type");
            if (type == L"joined") {
                Session* s = nullptr;
                { std::lock_guard<std::mutex> lock(g_sessMu); s = g_session; }
                if (s) {
                    s->joined = true;
                    s->viewers = jsonInt(t, "receivers", 0);
                    setStatus(L"直播中 · 等待观看端", C_GREEN);
                    setInfo(L"房间 " + s->room + L" · 分享码 " SITE_CODE);
                }
            } else if (type == L"stats") {
                Session* s = nullptr;
                { std::lock_guard<std::mutex> lock(g_sessMu); s = g_session; }
                if (s) s->viewers = jsonInt(t, "receivers", 0);
            } else if (type == L"error") {
                std::wstring msg = jsonStr(t, "message");
                setStatus(msg.empty() ? L"服务器返回错误" : msg, C_DANGER);
            }
            return 0;
        }

        case WM_APP_ERROR: {
            auto* msg = (std::wstring*)l;
            std::wstring text = *msg;
            delete msg;
            // 先停掉再把错误写进状态栏：反过来会被 stopLive 的「已停止」盖掉，
            // 用户只能看到一行红字闪过去，根本不知道失败原因
            stopLive();
            setStatus(text, C_DANGER);
            return 0;
        }

        case WM_APP_LOGGEDIN: {
            auto* msg = (std::wstring*)w;
            auto* token = (std::wstring*)l;
            if (!token->empty()) {
                g_token = *token;
                wchar_t email[256] = {};
                ::GetWindowTextW(::GetDlgItem(g_login ? g_login : h, IDC_LOGIN_EMAIL), email, 256);
                if (email[0]) g_email = email;
                saveConfig();
                ::SetWindowTextW(::GetDlgItem(h, IDC_ACCOUNT), g_email.empty() ? L"退出账号" : L"退出账号");
                ::SetWindowTextW(::GetDlgItem(h, IDC_STATUS), L"登录成功");
                if (g_login) ::DestroyWindow(g_login);
                delete msg;
            } else {
                if (g_login) ::SetWindowTextW(::GetDlgItem(g_login, IDC_LOGIN_ERR), msg->c_str());
                delete msg;
            }
            delete token;
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(w);
            int code = HIWORD(w);
            if (id == IDC_TOGGLE) {
                if (g_session) stopLive();
                else startLive();
            } else if (id == IDC_SRC_CAM || id == IDC_SRC_SCREEN) {
                g_source = (id == IDC_SRC_CAM) ? 0 : 1;
                ::InvalidateRect(::GetDlgItem(h, IDC_SRC_CAM), nullptr, TRUE);
                ::InvalidateRect(::GetDlgItem(h, IDC_SRC_SCREEN), nullptr, TRUE);
                RECT pv = { S(28), S(318), S(900 - 28), S(758) };
                ::InvalidateRect(h, &pv, TRUE);
            } else if (id == IDC_RAND) {
                wchar_t b[16];
                swprintf_s(b, L"%d", 1000 + (::GetTickCount() % 9000));
                ::SetWindowTextW(::GetDlgItem(h, IDC_ROOM), b);
            } else if (id == IDC_FLOAT) {
                showOverlay(!g_overlay.visible());
            } else if (id == IDC_COPY) {
                std::wstring room = currentRoom();
                copyToClipboard(inviteText(room));
                setStatus(L"邀请已复制到剪贴板", C_GREEN);
            } else if (id == IDC_ACCOUNT) {
                if (g_token.empty()) {
                    showLogin(h);
                } else {
                    g_token.clear();
                    saveConfig();
                    ::SetWindowTextW(::GetDlgItem(h, IDC_ACCOUNT), L"登录");
                    setStatus(L"已退出账号", C_MUTED);
                }
            } else if (id == IDC_DEVICE) {
                if (g_cams.empty()) { setStatus(L"没有检测到摄像头，可切换到「屏幕」", C_DANGER); return 0; }
                pickFromMenu(h, IDC_DEVICE, g_cams, g_camIdx, [&](int idx) {
                    g_camIdx = idx;
                    ::SetWindowTextW(::GetDlgItem(h, IDC_DEVICE), g_cams[idx].c_str());
                    saveConfig();
                });
            } else if (id == IDC_RES) {
                std::vector<std::wstring> items = { L"480P", L"720P", L"1080P" };
                pickFromMenu(h, IDC_RES, items, g_resIdx, [&](int idx) {
                    g_resIdx = idx;
                    ::SetWindowTextW(::GetDlgItem(h, IDC_RES), items[idx].c_str());
                    saveConfig();
                });
            } else if (id == IDC_FPS) {
                std::vector<std::wstring> items = { L"10 fps", L"15 fps", L"20 fps", L"24 fps", L"30 fps" };
                const int vals[] = { 10, 15, 20, 24, 30 };
                int cur = 1;
                for (int i = 0; i < 5; ++i) if (vals[i] == g_fps) cur = i;
                pickFromMenu(h, IDC_FPS, items, cur, [&](int idx) {
                    g_fps = vals[idx];
                    ::SetWindowTextW(::GetDlgItem(h, IDC_FPS), items[idx].c_str());
                    saveConfig();
                });
            } else if (id == IDC_AUDIO) {
                g_audioOn = !g_audioOn;
                saveConfig();
                InvalidateRect(::GetDlgItem(h, IDC_AUDIO), nullptr, TRUE);
                setStatus(g_audioOn ? L"开播后将共享系统声音" : L"已关闭系统声音共享", C_MUTED);
            } else if (id == IDC_MIRROR) {
                g_mirror = !g_mirror;
                saveConfig();
                InvalidateRect(::GetDlgItem(h, IDC_MIRROR), nullptr, TRUE);
                RECT pv = { S(28), S(318), S(900 - 28), S(758) };
                ::InvalidateRect(h, &pv, TRUE);
            }
            return 0;
        }

        case WM_KEYDOWN: {
            if (w == VK_F9) {
                if (g_session) stopLive(); else startLive();
                return 0;
            }
            if (w == VK_F10) {
                showOverlay(!g_overlay.visible());
                return 0;
            }
            break;
        }

        case WM_DESTROY:
            stopLive();
            g_overlay.destroy();
            removeTray();
            ::PostQuitMessage(0);
            return 0;
    }
    return ::DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------- 托盘

static void addTray(HWND h) {
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = h;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_APP_TRAY;
    g_nid.hIcon = (HICON)::LoadIconW(g_inst, MAKEINTRESOURCEW(1));
    if (!g_nid.hIcon) g_nid.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g_nid.szTip, L"StreamCast · 直播推流");
    g_trayAdded = ::Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
}

static void removeTray() {
    if (g_trayAdded) {
        ::Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_trayAdded = false;
    }
}

// ---------------------------------------------------------------- 入口

// DPI 感知按系统版本逐级降级：Win10 1703+ 用 PerMonitorV2，Win8.1 用 shcore，
// Win7/8 退回 SetProcessDPIAware。这些入口在旧系统上不存在，必须运行时解析，
// 否则静态导入会在启动时直接报「无法定位程序输入点」。
static void enableDpiAwareness() {
    HMODULE u32 = ::GetModuleHandleW(L"user32.dll");
    if (u32) {
        using FnCtx = BOOL(WINAPI*)(HANDLE);
        FnCtx setCtx = (FnCtx)::GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (setCtx) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
            if (setCtx((HANDLE)(LONG_PTR)-4)) return;
        }
    }
    HMODULE shcore = ::LoadLibraryW(L"shcore.dll");
    if (shcore) {
        using FnAware = HRESULT(WINAPI*)(int);
        FnAware setAware = (FnAware)::GetProcAddress(shcore, "SetProcessDpiAwareness");
        if (setAware) {
            if (SUCCEEDED(setAware(2 /* PROCESS_PER_MONITOR_DPI_AWARE */))) return;
        }
    }
    ::SetProcessDPIAware();
}

static int CALLBACK fontEnumProc(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) {
    *(bool*)lp = true;
    return 0;
}
static bool fontExists(const wchar_t* face) {
    HDC dc = ::GetDC(nullptr);
    LOGFONTW lf = {};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
    bool found = false;
    ::EnumFontFamiliesExW(dc, &lf, fontEnumProc, (LPARAM)&found, 0);
    ::ReleaseDC(nullptr, dc);
    return found;
}

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    g_inst = inst;

    enableDpiAwareness();

    ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ::InitCommonControls();

    HDC screen = ::GetDC(nullptr);
    g_dpi = ::GetDeviceCaps(screen, LOGPIXELSX);
    ::ReleaseDC(nullptr, screen);
    if (g_dpi <= 0) g_dpi = 96;

    // Win8 起才有 Microsoft YaHei UI，Win7 用 Microsoft YaHei
    g_uiFont = fontExists(L"Microsoft YaHei UI") ? L"Microsoft YaHei UI"
             : fontExists(L"Microsoft YaHei") ? L"Microsoft YaHei" : L"Segoe UI";

    g_fontUI = ::CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH, g_uiFont);
    g_fontTitle = ::CreateFontW(-S(28), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                DEFAULT_PITCH, g_uiFont);
    g_fontSmall = ::CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                DEFAULT_PITCH, g_uiFont);
    g_brBg = ::CreateSolidBrush(C_BG);
    g_brPanel = ::CreateSolidBrush(C_PANEL);

    loadConfig();

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_brBg;
    wc.lpszClassName = L"StreamCastMain";
    wc.hIcon = ::LoadIconW(inst, MAKEINTRESOURCEW(1));
    ::RegisterClassW(&wc);

    int cw = S(900), ch = S(812);
    int sw = ::GetSystemMetrics(SM_CXSCREEN), sh = ::GetSystemMetrics(SM_CYSCREEN);
    RECT wr = { 0, 0, cw, ch };
    ::AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME, FALSE, 0);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;

    HWND h = ::CreateWindowExW(0, L"StreamCastMain", L"StreamCast",
                               WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                               (sw - ww) / 2, (sh - wh) / 2, ww, wh,
                               nullptr, nullptr, inst, nullptr);
    if (!h) return 0;

    BOOL dark = TRUE;
    ::DwmSetWindowAttribute(h, 20, &dark, sizeof(dark));

    // 悬浮窗 + 托盘
    g_overlay.onStop = [h] { ::PostMessageW(h, WM_APP_OVERLAY, 1, 0); };
    g_overlay.onShowMain = [h] { ::PostMessageW(h, WM_APP_OVERLAY, 2, 0); };
    g_overlay.onMoved = [](int x, int y) {
        g_overlayX = x;
        g_overlayY = y;
        saveConfig();
    };
    g_overlay.create(inst, g_fontUI);
    addTray(h);

    ::ShowWindow(h, SW_SHOW);
    ::UpdateWindow(h);

    MSG msg;
    while (::GetMessageW(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_APP_LOGIN_END) continue;
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    return 0;
}
