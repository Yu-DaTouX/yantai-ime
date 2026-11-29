#pragma once

// 表情面板的落点：贴在候选窗正下方，宽度同候选窗（最小 360 DIP），高度由调用方按候选窗高度算。
// 靠近屏幕底边放不下时翻到候选窗上方。纯整数运算，测试直接给矩形验。

#include <windows.h>

#include <algorithm>

namespace stickers
{
inline constexpr int kStickerPanelMinWidthDip = 360;
// 面板与候选窗之间的缝，DIP。
inline constexpr int kStickerPanelGapDip = 2;
// 面板高度约为候选窗的两倍，但至少留出一行缩略图加顶行的空间。
inline constexpr int kStickerPanelMinHeightDip = 96;

// 一页八张缩略图的排法：正方形格子，一行八格时每格至少 single_row_min，否则两行四格；单格不超过 max_cell。
struct StickerPanelGridPlan
{
    int columns = 8;
    int rows = 1;
    float cell = 0.0f;
};

inline StickerPanelGridPlan PlanStickerPanelGridFor(float content_width, float gap, float max_cell,
                                                    float single_row_min)
{
    StickerPanelGridPlan plan;
    const float width = (std::max)(content_width, 0.0f);
    const float singleRow = (width - gap * 7.0f) / 8.0f;
    if (singleRow >= single_row_min)
    {
        plan.columns = 8;
        plan.rows = 1;
        plan.cell = (std::min)(singleRow, max_cell);
    }
    else
    {
        plan.columns = 4;
        plan.rows = 2;
        plan.cell = (std::max)(16.0f, (std::min)((width - gap * 3.0f) / 4.0f, max_cell));
    }
    return plan;
}

struct StickerPanelPlacement
{
    RECT rect{};        // 物理像素，屏幕坐标
    bool above = false; // 翻转到了候选窗上方
    int widthDip = 0;
    int heightDip = 0;
};

inline int StickerPanelWidthPx(int candidateWidthPx, float scale)
{
    const int minWidth = static_cast<int>(kStickerPanelMinWidthDip * (scale > 0.0f ? scale : 1.0f));
    return (std::max)(candidateWidthPx, minWidth);
}

inline int StickerPanelHeightPx(int candidateHeightPx, float scale)
{
    const int minimum = static_cast<int>(kStickerPanelMinHeightDip * (scale > 0.0f ? scale : 1.0f));
    return (std::max)(candidateHeightPx * 2, minimum);
}

// candidate_card：候选窗卡片（不是带阴影的宿主）在屏幕上的矩形；work_area：显示器工作区。
inline StickerPanelPlacement PlaceStickerPanel(const RECT &candidate_card, const RECT &work_area, float scale,
                                               int width_px, int height_px)
{
    StickerPanelPlacement placement;
    const int safeScale = scale > 0.0f ? static_cast<int>(scale * 100.0f) : 100;
    const float effectiveScale = static_cast<float>(safeScale) / 100.0f;
    const int gap = static_cast<int>(kStickerPanelGapDip * effectiveScale);

    placement.widthDip = static_cast<int>(width_px / effectiveScale);
    placement.heightDip = static_cast<int>(height_px / effectiveScale);
    placement.rect.left = candidate_card.left;
    placement.rect.right = candidate_card.left + width_px;
    placement.rect.top = candidate_card.bottom + gap;
    placement.rect.bottom = placement.rect.top + height_px;

    if (placement.rect.bottom > work_area.bottom)
    {
        // 底下放不下：翻到候选窗上方。上面也放不下时贴着工作区底边，至少整块可见。
        placement.rect.bottom = candidate_card.top - gap;
        placement.rect.top = placement.rect.bottom - height_px;
        placement.above = true;
        if (placement.rect.top < work_area.top)
        {
            placement.rect.top = work_area.top;
            placement.rect.bottom = placement.rect.top + height_px;
        }
    }
    if (placement.rect.right > work_area.right)
    {
        const int shift = placement.rect.right - work_area.right;
        placement.rect.left -= shift;
        placement.rect.right -= shift;
    }
    if (placement.rect.left < work_area.left)
    {
        const int shift = work_area.left - placement.rect.left;
        placement.rect.left += shift;
        placement.rect.right += shift;
    }
    return placement;
}
} // namespace stickers
