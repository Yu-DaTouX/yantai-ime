#pragma once

#include <memory>
#include <windows.h>

// 屏幕底部居中的大写锁定提示卡（Windows 11 风格）。
// 由 Server 的全局键盘钩子触发；所有窗口操作都在宿主窗口的 UI 线程上完成。
class CapsLockToastPresenter
{
  public:
    static CapsLockToastPresenter &Instance();

    bool Bind(HWND hwnd);
    bool IsBound() const;
    // 可在钩子回调里调用：只投递消息，不在键盘钩子里建窗或绘制。
    void NotifyCapsLockToggled(bool enabled);
    // 重置计时并刷新文字；配置关闭时直接隐藏。
    void Show(bool enabled);
    void Hide();
    bool HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

  private:
    CapsLockToastPresenter();
    ~CapsLockToastPresenter();
    CapsLockToastPresenter(const CapsLockToastPresenter &) = delete;
    CapsLockToastPresenter &operator=(const CapsLockToastPresenter &) = delete;

    void PlaceWindow(bool show);
    void Present();
    void Advance();

    struct Impl;
    std::unique_ptr<Impl> impl_;
    HWND hwnd_ = nullptr;
    bool bound_ = false;
};
