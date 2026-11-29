#pragma once

#include <algorithm>
#include <cmath>

// 候选窗笑脸的几何：纯计算，不碰 D2D、控件或配置，场景与测试共用。
// 笑脸有两种落脚点：英文行存在时贴着「Ctrl+↵」的右边一列；没有英文行时放在候选行最右边，
// 放不下就整颗不画——加高卡片或压住候选文字都不允许。
namespace candidate_sticker_smiley
{
// 图标与相邻文字的间距（DIP）。
inline constexpr float kGapDip = 4.0f;

// 图标直径比英文行提示（hint）的字高略大，小了眼睛和嘴糊成一团、也不好点。
inline float IconSize(float hintFontSize)
{
    return std::round((std::max)(12.0f, hintFontSize * 1.4f));
}

// 点击判定比图标四周各宽出这么多（DIP）：图标只有十几像素，按画出来的大小判定很容易点空。
inline constexpr float kHitSlopDip = 4.0f;

// 英文行里为图标让出的宽度：图标本身加一个间距，hint 相应左移。
inline float EnglishLineReserve(float iconSize, bool visible)
{
    return visible ? iconSize + kGapDip : 0.0f;
}

struct Placement
{
    bool visible = false;
    float x = 0.0f;
    float y = 0.0f;
    float size = 0.0f;
};

// 没有英文行时：放在候选行右端，竖直居中。contentRight 是这一行文字内容的右边界，
// 它加一个间距必须落在图标左边；否则返回不可见，宁可不出也不压字。
inline Placement OnCandidateRow(float rowX, float rowY, float rowWidth, float rowHeight, float contentRight,
                                float padRight, float iconSize)
{
    Placement placement;
    if (rowWidth <= 1.0f || rowHeight <= 1.0f || iconSize <= 0.0f)
        return placement;
    const float right = rowX + rowWidth - padRight;
    const float left = right - iconSize;
    if (left < rowX || contentRight + kGapDip > left)
        return placement;
    placement.visible = true;
    placement.x = left;
    placement.y = rowY + (rowHeight - iconSize) * 0.5f;
    placement.size = iconSize;
    return placement;
}
} // namespace candidate_sticker_smiley
