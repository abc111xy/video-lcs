// 直播状态悬浮窗：置顶、可拖动、可折叠，带迷你预览
#pragma once

#include <windows.h>
#include <windowsx.h>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct OverlayState {
    bool live = false;
    int viewers = 0;
    int fps = 0;
    double mbps = 0;
    int width = 0, height = 0;
    std::wstring codec;
    std::wstring room;
    ULONGLONG startedAt = 0;   // GetTickCount64
};

/**
 * 悬浮窗（对应安卓端的 FloatingWindow）：
 *  - 展开态：迷你预览 + 时长 / 码率 / 观众数 + 「主界面」「停止」按钮；
 *  - 折叠态：缩成一个小胶囊，只留状态点与时长，鼠标移上去自动展开；
 *  - 无操作 5 秒自动折叠，位置会记住。
 */
class OverlayWindow {
public:
    ~OverlayWindow() { destroy(); }

    bool create(HINSTANCE inst, HFONT font);
    void destroy();
    void show(bool on);
    bool visible() const { return hwnd_ != nullptr && ::IsWindowVisible(hwnd_); }

    void setState(const OverlayState& st);
    void setThumb(const std::vector<uint8_t>& bgra, int w, int h);
    void moveTo(int x, int y);
    POINT position() const;
    bool folded() const { return collapsed_; }

    std::function<void()> onStop;
    std::function<void()> onShowMain;
    std::function<void(int, int)> onMoved;

private:
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT, WPARAM, LPARAM);
    void paint(HDC dc);
    void setCollapsed(bool c, bool fromUser);
    void applyRegion();
    void layoutRects();
    int S(int v) const;

    HWND hwnd_ = nullptr;
    HFONT font_ = nullptr;
    bool collapsed_ = false;
    bool dragging_ = false;
    POINT dragFrom_{};
    POINT winFrom_{};
    POINT panelPos_{0, 0};
    POINT pillPos_{0, 0};
    ULONGLONG lastMouse_ = 0;

    mutable std::mutex mu_;
    OverlayState state_;
    std::vector<uint8_t> thumb_;
    int thumbW_ = 0, thumbH_ = 0;
    bool thumbDirty_ = false;

    RECT rcClose_{}, rcStop_{}, rcMain_{}, rcPreview_{};
};
