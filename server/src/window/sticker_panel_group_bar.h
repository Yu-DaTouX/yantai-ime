#pragma once

// 分组栏的可见范围。栏里从左到右是「全部」「收藏」和每个已启用的包，宽度各不相同；
// 一行放不下时以当前分组为中心向两侧填，当前分组一定可见，滚轮/翻页键换分组时栏跟着挪。
// 纯函数，测试直接给宽度列表验。

#include <algorithm>
#include <cstddef>
#include <vector>

namespace stickers
{
struct StickerPanelGroupStrip
{
    int first = 0; // 第一个可见分组（含）
    int last = 0;  // 最后一个可见分组（不含）
    bool clipped_before = false;
    bool clipped_after = false;
};

inline StickerPanelGroupStrip PlanStickerPanelGroupStrip(const std::vector<float> &widths, float gap, float available,
                                                         int current)
{
    StickerPanelGroupStrip strip;
    const int count = static_cast<int>(widths.size());
    if (count == 0)
        return strip;
    current = std::clamp(current, 0, count - 1);
    strip.first = current;
    strip.last = current + 1;
    float used = (std::max)(widths[static_cast<std::size_t>(current)], 0.0f);
    const float spacing = (std::max)(gap, 0.0f);
    // 当前分组比整条栏还宽时也照样放下它，宁可截断也不显示一条空栏。
    const float limit = (std::max)(available, used);
    while (strip.last < count && used + spacing + widths[static_cast<std::size_t>(strip.last)] <= limit)
    {
        used += spacing + widths[static_cast<std::size_t>(strip.last)];
        ++strip.last;
    }
    while (strip.first > 0 && used + spacing + widths[static_cast<std::size_t>(strip.first - 1)] <= limit)
    {
        used += spacing + widths[static_cast<std::size_t>(strip.first - 1)];
        --strip.first;
    }
    strip.clipped_before = strip.first > 0;
    strip.clipped_after = strip.last < count;
    return strip;
}
} // namespace stickers
