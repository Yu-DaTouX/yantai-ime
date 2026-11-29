#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <windows.h>

// 大写锁定提示卡的尺寸、位置与计时。纯函数，不碰窗口与配置，便于单测。
namespace FanyImeUi
{
// 卡片按逻辑像素（96 DPI）设计，落窗前统一按显示器 DPI 缩放。
inline constexpr int kCapsLockToastWidthDip = 232;
inline constexpr int kCapsLockToastHeightDip = 68;
// 卡片底边距离工作区底边（任务栏上沿）的距离。
inline constexpr int kCapsLockToastBottomMarginDip = 24;
// 进度条走完之后的淡出时长。
inline constexpr int kCapsLockToastFadeMs = 220;
inline constexpr int kCapsLockToastSecondsMin = 1;
inline constexpr int kCapsLockToastSecondsMax = 10;
inline constexpr int kCapsLockToastSecondsDefault = 3;

inline int CapsLockToastPixels(int dip, int dpi)
{
    if (dpi <= 0)
        dpi = 96;
    return (std::max)(1, static_cast<int>(std::lround(static_cast<double>(dip) * dpi / 96.0)));
}

// 工作区底部居中；卡片比工作区还宽时贴住左边缘，而不是跑到屏幕外。
inline RECT CapsLockToastRect(const RECT &work, int dpi)
{
    const int width = CapsLockToastPixels(kCapsLockToastWidthDip, dpi);
    const int height = CapsLockToastPixels(kCapsLockToastHeightDip, dpi);
    const int margin = CapsLockToastPixels(kCapsLockToastBottomMarginDip, dpi);
    const int work_width = static_cast<int>(work.right - work.left);
    int x = static_cast<int>(work.left) + (work_width - width) / 2;
    x = (std::max)(static_cast<int>(work.left), x);
    x = (std::min)(x, static_cast<int>(work.right) - width);
    x = (std::max)(static_cast<int>(work.left), x);
    int y = static_cast<int>(work.bottom) - margin - height;
    y = (std::max)(static_cast<int>(work.top), y);
    return {x, y, x + width, y + height};
}

inline int ClampCapsLockToastSeconds(int seconds)
{
    return (std::clamp)(seconds, kCapsLockToastSecondsMin, kCapsLockToastSecondsMax);
}

// 1 → 满，0 → 空；到时间后保持空，淡出期间不再回弹。
inline float CapsLockToastProgress(std::uint64_t elapsedMs, std::uint64_t durationMs)
{
    if (durationMs == 0 || elapsedMs >= durationMs)
        return 0.0f;
    return 1.0f - static_cast<float>(elapsedMs) / static_cast<float>(durationMs);
}

inline float CapsLockToastOpacity(std::uint64_t elapsedMs, std::uint64_t durationMs, std::uint64_t fadeMs)
{
    if (elapsedMs < durationMs)
        return 1.0f;
    const std::uint64_t fadeElapsed = elapsedMs - durationMs;
    if (fadeMs == 0 || fadeElapsed >= fadeMs)
        return 0.0f;
    return 1.0f - static_cast<float>(fadeElapsed) / static_cast<float>(fadeMs);
}

inline bool CapsLockToastExpired(std::uint64_t elapsedMs, std::uint64_t durationMs, std::uint64_t fadeMs)
{
    return elapsedMs >= durationMs + fadeMs;
}
} // namespace FanyImeUi
