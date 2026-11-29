#include "window/caps_lock_toast.h"

#include "config/ime_config.h"
#include "defines/defines.h"
#include "utils/window_utils.h"
#include "window/caps_lock_toast_layout.h"

#include "msimeui/DeviceResources.h"
#include "msimeui/Fonts.h"
#include "msimeui/Layout.h"
#include "msimeui/Scene.h"
#include "msimeui/Types.h"
#include "msimeui/Window.h"

#include <algorithm>
#include <cmath>
#include <d2d1.h>
#include <memory>
#include <string>

namespace
{
constexpr UINT_PTR kCapsLockToastTimerId = 1;
constexpr UINT kCapsLockToastFrameMs = 16;

constexpr float kCapsLockToastPadding = 20.0f;
constexpr float kCapsLockToastIconBox = 26.0f;
constexpr float kCapsLockToastIconGap = 12.0f;
constexpr float kCapsLockToastTextSize = 15.5f;
constexpr float kCapsLockToastProgressHeight = 3.0f;

class CapsLockToastVisual : public msimeui::Visual
{
  public:
    void SetText(std::wstring text)
    {
        text_ = std::move(text);
    }

    void SetProgress(float progress)
    {
        progress_ = std::clamp(progress, 0.0f, 1.0f);
    }

    void SetOpacity(float opacity)
    {
        opacity_ = std::clamp(opacity, 0.0f, 1.0f);
    }

    msimeui::SizeF Measure(const msimeui::SizeF &availableSize) override
    {
        (void)availableSize;
        return {static_cast<float>(FanyImeUi::kCapsLockToastWidthDip),
                static_cast<float>(FanyImeUi::kCapsLockToastHeightDip)};
    }

    void Arrange(const msimeui::RectF &finalRect) override
    {
        bounds_ = finalRect;
    }

    void Render(msimeui::DeviceResources &deviceResources) override
    {
        ID2D1RenderTarget *target = deviceResources.GetRenderTarget();
        if (!target || bounds_.width <= 0.0f || bounds_.height <= 0.0f || opacity_ <= 0.0f)
            return;

        const auto rounded = D2D1::RoundedRect(
            D2D1::RectF(bounds_.x, bounds_.y, bounds_.x + bounds_.width, bounds_.y + bounds_.height), 12.0f, 12.0f);
        if (ID2D1SolidColorBrush *fill =
                deviceResources.GetSolidColorBrush(D2D1::ColorF(0.086f, 0.086f, 0.086f, 0.92f * opacity_)))
        {
            target->FillRoundedRectangle(rounded, fill);
        }
        if (ID2D1SolidColorBrush *border =
                deviceResources.GetSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f * opacity_)))
        {
            target->DrawRoundedRectangle(rounded, border, 1.0f);
        }

        DrawLock(deviceResources, target);
        DrawLabel(deviceResources, target);
        DrawProgress(deviceResources, target);
    }

  private:
    void DrawLock(msimeui::DeviceResources &deviceResources, ID2D1RenderTarget *target)
    {
        const float centerX = bounds_.x + kCapsLockToastPadding + kCapsLockToastIconBox * 0.5f;
        const float centerY = bounds_.y + 30.0f;
        ID2D1SolidColorBrush *brush =
            deviceResources.GetSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * opacity_));
        if (!brush)
            return;

        // 锁梁是上半段可见的椭圆描边，锁体填充盖住它的下半段。
        const float shackleWidth = 12.0f;
        const float shackleHeight = 14.0f;
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(centerX, centerY - shackleHeight * 0.5f), shackleWidth * 0.5f,
                                          shackleHeight * 0.5f),
                            brush, 2.0f);
        const auto body = D2D1::RoundedRect(
            D2D1::RectF(centerX - 10.0f, centerY - 1.0f, centerX + 10.0f, centerY + 14.0f), 3.0f, 3.0f);
        target->FillRoundedRectangle(body, brush);
    }

    void DrawLabel(msimeui::DeviceResources &deviceResources, ID2D1RenderTarget *target)
    {
        if (text_.empty())
            return;
        IDWriteTextFormat *format = deviceResources.GetTextFormat(
            msimeui::UiFontFamily(), kCapsLockToastTextSize, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_WORD_WRAPPING_NO_WRAP);
        if (!format)
            return;

        const float textX = bounds_.x + kCapsLockToastPadding + kCapsLockToastIconBox + kCapsLockToastIconGap;
        const float textWidth = (std::max)(1.0f, bounds_.x + bounds_.width - kCapsLockToastPadding - textX);
        const float textY = bounds_.y + 8.0f;
        const float textHeight = (std::max)(1.0f, bounds_.y + 50.0f - textY);
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        if (FAILED(deviceResources.GetDWriteFactory()->CreateTextLayout(
                text_.c_str(), static_cast<UINT32>(text_.size()), format, textWidth, textHeight, &layout)))
            return;
        if (ID2D1SolidColorBrush *brush =
                deviceResources.GetSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.97f * opacity_)))
        {
            target->DrawTextLayout(D2D1::Point2F(textX, textY), layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    void DrawProgress(msimeui::DeviceResources &deviceResources, ID2D1RenderTarget *target)
    {
        const float trackX = bounds_.x + kCapsLockToastPadding;
        const float trackY = bounds_.y + bounds_.height - 15.0f;
        const float trackWidth = (std::max)(1.0f, bounds_.width - kCapsLockToastPadding * 2.0f);
        const float radius = kCapsLockToastProgressHeight * 0.5f;

        if (ID2D1SolidColorBrush *track =
                deviceResources.GetSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f * opacity_)))
        {
            target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackX, trackY, trackX + trackWidth,
                                                                       trackY + kCapsLockToastProgressHeight),
                                                           radius, radius),
                                         track);
        }
        const float fillWidth = trackWidth * progress_;
        if (fillWidth <= 0.5f)
            return;
        if (ID2D1SolidColorBrush *fill =
                deviceResources.GetSolidColorBrush(D2D1::ColorF(0.298f, 0.761f, 1.0f, opacity_)))
        {
            target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackX, trackY, trackX + fillWidth,
                                                                       trackY + kCapsLockToastProgressHeight),
                                                           radius, radius),
                                         fill);
        }
    }

    std::wstring text_;
    float progress_ = 1.0f;
    float opacity_ = 1.0f;
    msimeui::RectF bounds_{};
};
} // namespace

struct CapsLockToastPresenter::Impl
{
    msimeui::DeviceResources resources;
    std::unique_ptr<msimeui::Window> window;
    std::shared_ptr<CapsLockToastVisual> visual;
    bool visible = false;
    ULONGLONG startedAt = 0;
    UINT durationMs = 0;
};

CapsLockToastPresenter::CapsLockToastPresenter() = default;
CapsLockToastPresenter::~CapsLockToastPresenter() = default;

CapsLockToastPresenter &CapsLockToastPresenter::Instance()
{
    static CapsLockToastPresenter instance;
    return instance;
}

bool CapsLockToastPresenter::IsBound() const
{
    return bound_;
}

bool CapsLockToastPresenter::Bind(HWND hwnd)
{
    hwnd_ = hwnd;
    if (!hwnd)
    {
        bound_ = false;
        impl_.reset();
        return false;
    }
    if (!impl_)
        impl_ = std::make_unique<Impl>();
    impl_->window = std::make_unique<msimeui::Window>(L"metasequoiaime_windows", L"caps-toast", 1, 1);
    impl_->window->AdoptExistingHwnd(hwnd);
    impl_->window->SetStealFocusOnClick(false);
    impl_->visual = std::make_shared<CapsLockToastVisual>();
    auto scene = std::make_unique<msimeui::Scene>();
    scene->SetRoot(impl_->visual);
    impl_->window->SetScene(std::move(scene));
    bound_ = true;
    return true;
}

void CapsLockToastPresenter::NotifyCapsLockToggled(bool enabled)
{
    if (hwnd_ && IsWindow(hwnd_))
        PostMessageW(hwnd_, WM_SHOW_CAPS_LOCK_TOAST, enabled ? 1 : 0, 0);
}

void CapsLockToastPresenter::Show(bool enabled)
{
    if (!bound_ || !hwnd_ || !impl_ || !GetConfiguredCapsLockIndicatorEnabled())
    {
        Hide();
        return;
    }
    impl_->durationMs =
        static_cast<UINT>(FanyImeUi::ClampCapsLockToastSeconds(GetConfiguredCapsLockIndicatorSeconds()) * 1000);
    impl_->startedAt = GetTickCount64();
    impl_->visible = true;
    impl_->visual->SetText(enabled ? L"大写锁定 开启" : L"大写锁定 关闭");
    impl_->visual->SetProgress(1.0f);
    impl_->visual->SetOpacity(1.0f);
    PlaceWindow(true);
    SetTimer(hwnd_, kCapsLockToastTimerId, kCapsLockToastFrameMs, nullptr);
    Present();
}

void CapsLockToastPresenter::Hide()
{
    if (impl_)
        impl_->visible = false;
    if (!hwnd_)
        return;
    KillTimer(hwnd_, kCapsLockToastTimerId);
    ShowWindow(hwnd_, SW_HIDE);
}

void CapsLockToastPresenter::PlaceWindow(bool show)
{
    POINT cursor{};
    HWND foreground = GetForegroundWindow();
    HMONITOR monitor = foreground ? MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST) : nullptr;
    if (!monitor)
    {
        GetCursorPos(&cursor);
        monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    }

    RECT work{};
    MONITORINFO info{sizeof(info)};
    if (monitor && GetMonitorInfoW(monitor, &info))
        work = info.rcWork;
    else
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);

    // 以工作区中心取该显示器的有效 DPI，与随后落窗的显示器一致。
    const POINT center{work.left + (work.right - work.left) / 2, work.top + (work.bottom - work.top) / 2};
    const float scale = GetScaleForPoint(center);
    const int dpi = (std::max)(96, static_cast<int>(std::lround((scale > 0.0f ? scale : 1.0f) * 96.0f)));
    const RECT rect = FanyImeUi::CapsLockToastRect(work, dpi);

    // 场景按窗口 DPI 把 DIPs 换成像素；这里把 DPI 钉成算尺寸用的那一个，
    // 免得窗口刚跨屏、WM_DPICHANGED 还没到时用旧 DPI 画小一圈。
    impl_->window->SetDpiOverride(static_cast<FLOAT>(dpi));
    impl_->resources.SetDpiOverride(static_cast<FLOAT>(dpi));
    const UINT flags = SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : 0);
    SetWindowPos(hwnd_, HWND_TOPMOST, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, flags);
}

void CapsLockToastPresenter::Present()
{
    if (!bound_ || !hwnd_ || !impl_ || !impl_->window)
        return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const UINT width = static_cast<UINT>((std::max)(1L, rc.right));
    const UINT height = static_cast<UINT>((std::max)(1L, rc.bottom));
    if (!impl_->resources.EnsureForComposition(hwnd_))
        return;
    impl_->resources.Resize(width, height);
    ID2D1RenderTarget *target = impl_->resources.GetRenderTarget();
    if (!target)
        return;
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0, 0.0f));
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        const float dpi = impl_->window->GetDpi();
        scene->EnsureLayout({msimeui::PixelsToDips(static_cast<float>(width), dpi),
                             msimeui::PixelsToDips(static_cast<float>(height), dpi)});
        scene->Render(impl_->resources);
    }
    const HRESULT hr = target->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET)
    {
        impl_->resources.DiscardTarget();
        return;
    }
    impl_->resources.Present();
}

void CapsLockToastPresenter::Advance()
{
    if (!impl_ || !impl_->visible)
        return;
    const ULONGLONG elapsed = GetTickCount64() - impl_->startedAt;
    if (FanyImeUi::CapsLockToastExpired(elapsed, impl_->durationMs, FanyImeUi::kCapsLockToastFadeMs))
    {
        Hide();
        return;
    }
    impl_->visual->SetProgress(FanyImeUi::CapsLockToastProgress(elapsed, impl_->durationMs));
    impl_->visual->SetOpacity(
        FanyImeUi::CapsLockToastOpacity(elapsed, impl_->durationMs, FanyImeUi::kCapsLockToastFadeMs));
    Present();
}

bool CapsLockToastPresenter::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    (void)lParam;
    if (!bound_ || !impl_ || !impl_->window)
        return false;
    switch (message)
    {
    case WM_ERASEBKGND:
        return true;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd_, &ps);
        Present();
        EndPaint(hwnd_, &ps);
        return true;
    }
    case WM_TIMER:
        if (wParam != kCapsLockToastTimerId)
            return false;
        Advance();
        return true;
    case WM_DPICHANGED:
        if (impl_->visible)
        {
            PlaceWindow(false);
            Present();
        }
        return true;
    case WM_DISPLAYCHANGE:
        Hide();
        return true;
    }
    return false;
}
