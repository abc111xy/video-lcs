// 悬浮窗实现
#include "overlay.h"

#include <algorithm>
#include <cmath>
#include <cstring>

static const COLORREF O_BG      = RGB(0x15, 0x18, 0x20);
static const COLORREF O_PANEL   = RGB(0x1B, 0x1F, 0x27);
static const COLORREF O_LINE    = RGB(0x2C, 0x32, 0x3D);
static const COLORREF O_TEXT    = RGB(0xE8, 0xEA, 0xF0);
static const COLORREF O_MUTED   = RGB(0x8A, 0x93, 0xA6);
static const COLORREF O_GREEN   = RGB(0x22, 0xC5, 0x5E);
static const COLORREF O_DANGER  = RGB(0xEF, 0x44, 0x44);
static const COLORREF O_PRIMARY = RGB(0x3B, 0x82, 0xF6);

static const wchar_t* OVERLAY_CLASS = L"StreamCastOverlay";

static void roundFill(HDC dc, const RECT& r, COLORREF c, int radius) {
    HBRUSH br = ::CreateSolidBrush(c);
    HRGN rgn = ::CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1, radius, radius);
    ::FillRgn(dc, rgn, br);
    ::DeleteObject(rgn);
    ::DeleteObject(br);
}

static void textAt(HDC dc, const std::wstring& s, RECT r, COLORREF c, HFONT f, UINT fmt) {
    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, c);
    HGDIOBJ old = ::SelectObject(dc, f);
    ::DrawTextW(dc, s.c_str(), -1, &r, fmt);
    ::SelectObject(dc, old);
}

int OverlayWindow::S(int v) const {
    HDC dc = ::GetDC(nullptr);
    int dpi = ::GetDeviceCaps(dc, LOGPIXELSX);
    ::ReleaseDC(nullptr, dc);
    if (dpi <= 0) dpi = 96;
    return ::MulDiv(v, dpi, 96);
}

bool OverlayWindow::create(HINSTANCE inst, HFONT font) {
    if (hwnd_) return true;
    font_ = font;

    WNDCLASSW wc = {};
    wc.lpfnWndProc = Proc;
    wc.hInstance = inst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = OVERLAY_CLASS;
    wc.style = CS_DBLCLKS;
    ::RegisterClassW(&wc);

    int w = S(320), h = S(212);
    hwnd_ = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
                              OVERLAY_CLASS, L"StreamCast 直播中",
                              WS_POPUP, 0, 0, w, h, nullptr, nullptr, inst, this);
    if (!hwnd_) return false;

    ::SetLayeredWindowAttributes(hwnd_, 0, 246, LWA_ALPHA);
    applyRegion();
    layoutRects();
    ::SetTimer(hwnd_, 1, 500, nullptr);

    RECT screen{};
    ::GetClientRect(::GetDesktopWindow(), &screen);
    panelPos_.x = screen.right - w - S(24);
    panelPos_.y = S(24);
    pillPos_ = panelPos_;
    ::SetWindowPos(hwnd_, HWND_TOPMOST, panelPos_.x, panelPos_.y, w, h, SWP_NOACTIVATE);
    return true;
}

void OverlayWindow::destroy() {
    if (hwnd_) {
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void OverlayWindow::show(bool on) {
    if (!hwnd_) return;
    ::ShowWindow(hwnd_, on ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (on) {
        lastMouse_ = ::GetTickCount64();
        ::SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

void OverlayWindow::applyRegion() {
    if (!hwnd_) return;
    RECT rc;
    ::GetClientRect(hwnd_, &rc);
    int r = collapsed_ ? S(10) : S(14);
    HRGN rgn = ::CreateRoundRectRgn(0, 0, rc.right + 1, rc.bottom + 1, r * 2, r * 2);
    ::SetWindowRgn(hwnd_, rgn, TRUE);   // 系统接管 rgn
}

void OverlayWindow::layoutRects() {
    RECT rc;
    ::GetClientRect(hwnd_, &rc);
    const int pad = S(10);
    rcPreview_ = { 0, 0, rc.right, rc.bottom - S(34) };
    if (rcPreview_.bottom < S(40)) rcPreview_.bottom = rc.bottom;
    rcClose_ = { rc.right - S(24), S(6), rc.right - S(6), S(24) };
    rcStop_  = { rc.right - pad - S(50), rc.bottom - S(30), rc.right - pad, rc.bottom - S(6) };
    rcMain_  = { rcStop_.left - S(58), rc.bottom - S(30), rcStop_.left - S(6), rc.bottom - S(6) };
}

void OverlayWindow::setState(const OverlayState& st) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        state_ = st;
    }
    if (hwnd_ && ::IsWindowVisible(hwnd_)) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void OverlayWindow::setThumb(const std::vector<uint8_t>& bgra, int w, int h) {
    if (bgra.empty() || w <= 0 || h <= 0) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        thumb_ = bgra;
        thumbW_ = w;
        thumbH_ = h;
        thumbDirty_ = true;
    }
    if (hwnd_ && ::IsWindowVisible(hwnd_)) {
        RECT r = rcPreview_;
        ::InvalidateRect(hwnd_, &r, FALSE);
    }
}

void OverlayWindow::moveTo(int x, int y) {
    if (!hwnd_) return;
    panelPos_ = { x, y };
    pillPos_ = { x, y };
    ::SetWindowPos(hwnd_, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
}

POINT OverlayWindow::position() const {
    POINT p{};
    if (hwnd_) {
        RECT rc;
        ::GetWindowRect(hwnd_, &rc);
        p.x = rc.left;
        p.y = rc.top;
    }
    return p;
}

void OverlayWindow::setCollapsed(bool c, bool fromUser) {
    if (!hwnd_ || collapsed_ == c) return;
    collapsed_ = c;

    POINT anchor = collapsed_ ? pillPos_ : panelPos_;
    int w = c ? S(126) : S(320);
    int h = c ? S(38) : S(212);
    ::SetWindowPos(hwnd_, HWND_TOPMOST, anchor.x, anchor.y, w, h, SWP_NOACTIVATE);
    applyRegion();
    layoutRects();
    if (!c) thumbDirty_ = true;   // 展开时重画最近一帧
    ::InvalidateRect(hwnd_, nullptr, TRUE);
    if (fromUser) lastMouse_ = ::GetTickCount64();
}

// ---------------------------------------------------------------- 绘制

void OverlayWindow::paint(HDC dcTarget) {
    RECT rc;
    ::GetClientRect(hwnd_, &rc);
    const int W = rc.right, H = rc.bottom;

    // 双缓冲，避免拖动/刷新闪烁
    HDC dc = ::CreateCompatibleDC(dcTarget);
    HBITMAP bmp = ::CreateCompatibleBitmap(dcTarget, W, H);
    HGDIOBJ oldBmp = ::SelectObject(dc, bmp);

    OverlayState st;
    std::vector<uint8_t> thumb;
    int tw = 0, th = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        st = state_;
        tw = thumbW_;
        th = thumbH_;
        // 折叠态不画预览，也就不要把"有新缩略图"的标记消费掉
        if (!collapsed_ && thumbDirty_) {
            thumb = thumb_;
            thumbDirty_ = false;
        }
    }

    roundFill(dc, rc, O_PANEL, collapsed_ ? S(10) : S(14));

    ULONGLONG now = ::GetTickCount64();
    ULONGLONG elapsed = (st.startedAt && now > st.startedAt) ? (now - st.startedAt) / 1000 : 0;
    wchar_t dur[32];
    swprintf_s(dur, L"%02llu:%02llu:%02llu",
               (unsigned long long)(elapsed / 3600),
               (unsigned long long)((elapsed / 60) % 60),
               (unsigned long long)(elapsed % 60));

    if (collapsed_) {
        // 折叠态：状态点 + 时长
        HBRUSH dot = ::CreateSolidBrush(st.live ? O_GREEN : O_MUTED);
        HGDIOBJ ob = ::SelectObject(dc, dot);
        HGDIOBJ op = ::SelectObject(dc, ::GetStockObject(NULL_PEN));
        int cy = H / 2, cx = S(16), r = S(4);
        ::Ellipse(dc, cx - r, cy - r, cx + r, cy + r);
        ::SelectObject(dc, ob);
        ::SelectObject(dc, op);
        ::DeleteObject(dot);

        RECT tr = { S(28), 0, W - S(8), H };
        textAt(dc, dur, tr, O_TEXT, font_, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    } else {
        // 预览
        RECT pv = rcPreview_;
        roundFill(dc, pv, RGB(0x0A, 0x0C, 0x10), S(12));
        if (!thumb.empty() && tw > 0 && th > 0) {
            HRGN clip = ::CreateRoundRectRgn(pv.left, pv.top, pv.right + 1, pv.bottom + 1,
                                             S(12), S(12));
            ::SelectClipRgn(dc, clip);

            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = tw;
            bi.bmiHeader.biHeight = -th;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            ::SetStretchBltMode(dc, HALFTONE);
            ::SetBrushOrgEx(dc, 0, 0, nullptr);
            ::StretchDIBits(dc, pv.left, pv.top, pv.right - pv.left, pv.bottom - pv.top,
                            0, 0, tw, th, thumb.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            ::SelectClipRgn(dc, nullptr);
            ::DeleteObject(clip);
        } else {
            RECT pr = pv;
            textAt(dc, L"预览准备中", pr, RGB(0x4A, 0x51, 0x60), font_,
                   DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        // 左上角状态条（半透明黑底）
        RECT badge = { S(8), S(8), S(150), S(30) };
        roundFill(dc, badge, RGB(0x0A, 0x0C, 0x10), S(11));
        HBRUSH dot = ::CreateSolidBrush(st.live ? O_GREEN : O_MUTED);
        HGDIOBJ ob = ::SelectObject(dc, dot);
        HGDIOBJ op = ::SelectObject(dc, ::GetStockObject(NULL_PEN));
        int cy = (badge.top + badge.bottom) / 2, cx = badge.left + S(12), r = S(3);
        ::Ellipse(dc, cx - r, cy - r, cx + r, cy + r);
        ::SelectObject(dc, ob);
        ::SelectObject(dc, op);
        ::DeleteObject(dot);

        RECT tr = { badge.left + S(20), badge.top, badge.right - S(4), badge.bottom };
        textAt(dc, st.live ? (std::wstring(L"直播中 ") + dur) : std::wstring(L"已停止"),
               tr, st.live ? O_GREEN : O_MUTED, font_, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        // 关闭按钮
        RECT cr = rcClose_;
        roundFill(dc, cr, RGB(0x0A, 0x0C, 0x10), S(9));
        textAt(dc, L"×", cr, O_TEXT, font_, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        // 底部信息
        wchar_t line[128];
        swprintf_s(line, L"%.1f Mbps · %d fps · %d 人", st.mbps, st.fps, st.viewers);
        RECT ir = { S(12), H - S(34), rcMain_.left - S(6), H - S(6) };
        textAt(dc, line, ir, O_MUTED, font_, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        // 按钮
        auto smallBtn = [&](RECT r, const wchar_t* label, COLORREF bg, COLORREF fg) {
            roundFill(dc, r, bg, S(7));
            textAt(dc, label, r, fg, font_, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        };
        smallBtn(rcMain_, L"主界面", O_PANEL, O_TEXT);
        smallBtn(rcStop_, st.live ? L"停止" : L"关闭", st.live ? O_DANGER : O_PANEL,
                 st.live ? RGB(0xFF, 0xFF, 0xFF) : O_TEXT);
    }

    ::BitBlt(dcTarget, 0, 0, W, H, dc, 0, 0, SRCCOPY);
    ::SelectObject(dc, oldBmp);
    ::DeleteObject(bmp);
    ::DeleteDC(dc);
}

// ---------------------------------------------------------------- 消息

LRESULT CALLBACK OverlayWindow::Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CREATE) {
        auto* cs = (CREATESTRUCTW*)l;
        ::SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    auto* self = (OverlayWindow*)::GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!self) return ::DefWindowProcW(h, m, w, l);
    return self->handle(m, w, l);
}

LRESULT OverlayWindow::handle(UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = ::BeginPaint(hwnd_, &ps);
            paint(dc);
            ::EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_ERASEBKGND: return 1;

        case WM_TIMER: {
            if (w == 1) {
                if (!collapsed_ && !dragging_ && ::GetTickCount64() - lastMouse_ > 5000) {
                    setCollapsed(true, false);
                }
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            lastMouse_ = ::GetTickCount64();
            if (dragging_) {
                POINT cur;
                ::GetCursorPos(&cur);
                int nx = winFrom_.x + (cur.x - dragFrom_.x);
                int ny = winFrom_.y + (cur.y - dragFrom_.y);
                ::SetWindowPos(hwnd_, HWND_TOPMOST, nx, ny, 0, 0,
                               SWP_NOSIZE | SWP_NOACTIVATE);
                return 0;
            }
            if (collapsed_) setCollapsed(false, true);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            lastMouse_ = ::GetTickCount64();
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            if (!collapsed_) {
                if (::PtInRect(&rcClose_, pt)) { show(false); return 0; }
                if (::PtInRect(&rcStop_, pt)) {
                    if (state_.live && onStop) onStop();
                    else show(false);
                    return 0;
                }
                if (::PtInRect(&rcMain_, pt)) {
                    if (onShowMain) onShowMain();
                    return 0;
                }
            }
            dragging_ = true;
            ::SetCapture(hwnd_);
            ::GetCursorPos(&dragFrom_);
            RECT wr;
            ::GetWindowRect(hwnd_, &wr);
            winFrom_ = { wr.left, wr.top };
            return 0;
        }

        case WM_LBUTTONUP: {
            if (dragging_) {
                dragging_ = false;
                ::ReleaseCapture();
                RECT wr;
                ::GetWindowRect(hwnd_, &wr);
                if (collapsed_) pillPos_ = { wr.left, wr.top };
                else panelPos_ = { wr.left, wr.top };
                lastMouse_ = ::GetTickCount64();
                if (onMoved) onMoved(wr.left, wr.top);
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK:
            setCollapsed(!collapsed_, true);
            return 0;

        case WM_RBUTTONUP:
            show(false);
            return 0;

        case WM_DESTROY:
            ::KillTimer(hwnd_, 1);
            return 0;
    }
    return ::DefWindowProcW(hwnd_, m, w, l);
}
