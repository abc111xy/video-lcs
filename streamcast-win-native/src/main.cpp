// StreamCast Windows 原生版 —— Win32 界面与推流流程
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>

#include "common.h"
#include "capture.h"
#include "net.h"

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

// ---------------------------------------------------------------- 常量

enum : int {
    IDC_SRC_CAM = 1001, IDC_SRC_SCREEN,
    IDC_DEVICE, IDC_RES, IDC_FPS,
    IDC_QUALITY, IDC_MIRROR,
    IDC_ROOM, IDC_RAND, IDC_NICK,
    IDC_TOGGLE, IDC_COPY,
    IDC_STATUS, IDC_INFO, IDC_STAT, IDC_ACCOUNT,
    IDC_LOGIN_EMAIL, IDC_LOGIN_PASS, IDC_LOGIN_GO, IDC_LOGIN_ERR,
    IDC_LOGIN_L1, IDC_LOGIN_L2,
};

#define WM_APP_PREVIEW  (WM_APP + 1)
#define WM_APP_SERVER   (WM_APP + 2)
#define WM_APP_ERROR    (WM_APP + 3)
#define WM_APP_LOGGEDIN (WM_APP + 4)
#define WM_APP_LOGIN_END (WM_APP + 5)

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
    std::thread wsThread, capThread;
    std::atomic<bool> running{false};
    std::atomic<bool> joined{false};
    std::atomic<int> viewers{0};
    std::atomic<long long> frames{0};
    std::atomic<long long> bytes{0};
    std::wstring room, nick;
    int quality = 65, fps = 15;
    bool camera = true, mirror = true;
    int deviceIndex = 0;

    std::mutex prevMu;
    Frame preview;
    bool hasPreview = false;
};

static std::mutex g_sessMu;
static Session* g_session = nullptr;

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
    bool checked = ::SendMessageW(dis->hwndItem, BM_GETCHECK, 0, 0) == BST_CHECKED;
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

static void wsThreadProc(Session* s) {
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring err;
    if (!s->ws.connect(err)) {
        postError(err);
        s->running = false;
        return;
    }
    s->ws.onText = [s](const std::string& t) {
        auto* copy = new std::string(t);
        ::PostMessageW(g_hwnd, WM_APP_SERVER, 0, (LPARAM)copy);
    };
    s->ws.onClose = [s]() {
        if (s->running) {
            s->running = false;
            postError(L"与服务器断开，直播已停止");
        }
    };
    s->ws.sendText(buildJoin(*s));
    s->ws.loop();
}

static void capThreadProc(Session* s) {
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    for (int i = 0; i < 120 && s->running && !s->joined; ++i) ::Sleep(100);
    if (!s->running || !s->joined) return;

    std::unique_ptr<Capture> cap;
    int shortSide = (s->camera ? (g_resIdx == 0 ? 720 : (g_resIdx == 1 ? 720 : 1080)) : 720);
    if (s->camera) shortSide = (g_resIdx <= 0 ? 480 : (g_resIdx == 1 ? 720 : 1080));
    int w = shortSide * 16 / 9, h = shortSide;
    // 横屏 16:9：短边是高
    w = (shortSide * 16 / 9) & ~1;
    h = shortSide & ~1;

    CaptureOptions opt;
    opt.targetW = w;
    opt.targetH = h;

    if (s->camera) {
        auto cam = std::make_unique<CameraCapture>();
        cam->setDeviceIndex(s->deviceIndex);
        std::wstring err;
        if (!cam->open(opt, err)) {
            postError(err);
            s->running = false;
            return;
        }
        cap = std::move(cam);
    } else {
        auto scr = std::make_unique<ScreenCapture>();
        std::wstring err;
        if (!scr->open(opt, err)) {
            postError(err);
            s->running = false;
            return;
        }
        cap = std::move(scr);
    }

    // 通知服务端画面参数
    char meta[256];
    sprintf_s(meta, "{\"type\":\"meta\",\"width\":%d,\"height\":%d,\"fps\":%d,\"quality\":%d,\"codec\":\"jpeg\"}",
              w, h, s->fps, s->quality);
    s->ws.sendText(meta);

    int interval = 1000 / (s->fps > 0 ? s->fps : 15);
    Frame frame;
    std::vector<uint8_t> jpg;

    while (s->running) {
        ULONGLONG t0 = ::GetTickCount64();
        if (cap->grab(frame)) {
            if (encodeJpeg(frame, s->quality, jpg) && !jpg.empty()) {
                if (!s->ws.sendBinary(jpg.data(), jpg.size())) break;
                s->bytes += (long long)jpg.size();
                s->frames++;
                {
                    std::lock_guard<std::mutex> lock(s->prevMu);
                    s->preview = frame;
                    s->hasPreview = true;
                }
                ::PostMessageW(g_hwnd, WM_APP_PREVIEW, 0, 0);
            }
        }
        int used = (int)(::GetTickCount64() - t0);
        int wait = interval - used;
        if (wait > 0) ::Sleep(wait);
    }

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
    s->fps = g_fps;
    s->quality = g_quality;
    s->mirror = g_mirror;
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

    g_lastFrames = 0; g_lastBytes = 0; g_lastTick = ::GetTickCount64();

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
    move(IDC_MIRROR, 380, 148, 120, 28);
    move(IDC_ROOM, 76, 194, 120, 34);
    move(IDC_RAND, 204, 194, 64, 34);
    move(IDC_NICK, 348, 194, 180, 34);
    move(IDC_TOGGLE, 28, 248, 180, 46);
    move(IDC_COPY, 220, 248, 140, 46);
    move(IDC_STATUS, 376, 262, 496, 24);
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
    label(L"推流不镜像，仅预览翻转", 510, 148, 220);

    // 画质数值
    wchar_t q[8];
    swprintf_s(q, L"%d", g_quality);
    ::SetTextColor(dc, C_TEXT);
    RECT qr = { S(322), S(148), S(370), S(178) };
    ::DrawTextW(dc, q, -1, &qr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // 预览框
    RECT pv = { S(28), S(318), rc.right - S(28), S(758) };
    fillRound(dc, pv, RGB(0x0A, 0x0C, 0x10), 12);

    // 预览画面
    Session* s = nullptr;
    { std::lock_guard<std::mutex> lock(g_sessMu); s = g_session; }
    bool drew = false;
    if (s) {
        std::lock_guard<std::mutex> lock(s->prevMu);
        if (s->hasPreview && !s->preview.bgra.empty()) {
            int aw = pv.right - pv.left - S(16);
            int ah = pv.bottom - pv.top - S(16);
            double sc = (std::min)((double)aw / s->preview.w, (double)ah / s->preview.h);
            int w = (int)(s->preview.w * sc), hh = (int)(s->preview.h * sc);
            int x = pv.left + (pv.right - pv.left - w) / 2;
            int y = pv.top + (pv.bottom - pv.top - hh) / 2;

            HDC mem = ::CreateCompatibleDC(dc);
            BITMAPINFO bi = {};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = s->preview.w;
            bi.bmiHeader.biHeight = -s->preview.h;   // 自上而下
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP bmp = ::CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (bmp && bits) {
                memcpy(bits, s->preview.bgra.data(), (size_t)s->preview.w * s->preview.h * 4);
                HGDIOBJ oldBmp = ::SelectObject(mem, bmp);
                ::SetStretchBltMode(dc, HALFTONE);
                ::SetBrushOrgEx(dc, 0, 0, nullptr);
                bool flip = s->mirror && s->camera;   // 仅摄像头预览镜像
                ::StretchBlt(dc, flip ? x + w : x, y, flip ? -w : w, hh,
                             mem, 0, 0, s->preview.w, s->preview.h, SRCCOPY);
                ::SelectObject(mem, oldBmp);
            }
            if (bmp) ::DeleteObject(bmp);
            ::DeleteDC(mem);
            drew = true;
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
    if (!currentRoom().empty()) info = L"房间 " + currentRoom() + L" · " + info;
    ::DrawTextW(dc, info.c_str(), -1, &ir, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    ::SelectObject(dc, old);
}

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

            HWND mir = mk(L"BUTTON", L"预览镜像", BS_OWNERDRAW | BS_AUTOCHECKBOX, 380, 148, 120, 28, IDC_MIRROR);
            ::SendMessageW(mir, BM_SETCHECK, g_mirror ? BST_CHECKED : BST_UNCHECKED, 0);

            mk(L"EDIT", L"", ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER | WS_BORDER, 76, 194, 120, 34, IDC_ROOM);
            mk(L"BUTTON", L"随机", BS_OWNERDRAW, 204, 194, 64, 34, IDC_RAND);
            mk(L"EDIT", L"", ES_LEFT | ES_AUTOHSCROLL | WS_BORDER, 348, 194, 180, 34, IDC_NICK);

            mk(L"BUTTON", L"开始直播", BS_OWNERDRAW, 28, 248, 180, 46, IDC_TOGGLE);
            mk(L"BUTTON", L"复制邀请", BS_OWNERDRAW, 220, 248, 140, 46, IDC_COPY);
            mk(L"STATIC", L"准备就绪", SS_LEFT, 376, 262, 496, 24, IDC_STATUS);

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
            if (dis->CtlID == IDC_MIRROR) drawCheckbox(dis);
            else drawButton(dis);
            return TRUE;
        }

        case WM_TIMER: {
            if (w != 1) return 0;
            Session* s = nullptr;
            { std::lock_guard<std::mutex> lock(g_sessMu); s = g_session; }
            if (!s || !s->running) return 0;
            ULONGLONG now = ::GetTickCount64();
            long long f = s->frames.load(), b = s->bytes.load();
            double dt = (now - g_lastTick) / 1000.0;
            if (dt >= 0.5) {
                int fps = (int)((f - g_lastFrames) / dt + 0.5);
                double mbps = (b - g_lastBytes) * 8.0 / dt / 1e6;
                wchar_t buf[160];
                swprintf_s(buf, L"直播中 · %d 人观看 · %d fps · %.1f Mbps",
                           s->viewers.load(), fps, mbps);
                setStatus(buf, C_GREEN);
                g_lastFrames = f; g_lastBytes = b; g_lastTick = now;
            }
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
            setStatus(*msg, C_DANGER);
            delete msg;
            stopLive();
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
            } else if (id == IDC_MIRROR) {
                bool cur = ::SendMessageW(::GetDlgItem(h, IDC_MIRROR), BM_GETCHECK, 0, 0) == BST_CHECKED;
                ::SendMessageW(::GetDlgItem(h, IDC_MIRROR), BM_SETCHECK, cur ? BST_UNCHECKED : BST_CHECKED, 0);
                g_mirror = !cur;
                saveConfig();
                InvalidateRect(::GetDlgItem(h, IDC_MIRROR), nullptr, TRUE);
                RECT pv = { S(28), S(318), S(900 - 28), S(758) };
                ::InvalidateRect(h, &pv, TRUE);
            }
            return 0;
        }

        case WM_DESTROY:
            stopLive();
            ::PostQuitMessage(0);
            return 0;
    }
    return ::DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------- 入口

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    g_inst = inst;

    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ::InitCommonControls();

    HDC screen = ::GetDC(nullptr);
    g_dpi = ::GetDeviceCaps(screen, LOGPIXELSX);
    ::ReleaseDC(nullptr, screen);
    if (g_dpi <= 0) g_dpi = 96;

    g_fontUI = ::CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH, L"Microsoft YaHei UI");
    g_fontTitle = ::CreateFontW(-S(28), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                DEFAULT_PITCH, L"Microsoft YaHei UI");
    g_fontSmall = ::CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                DEFAULT_PITCH, L"Microsoft YaHei UI");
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
