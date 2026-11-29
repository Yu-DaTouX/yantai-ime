#pragma once

// 表情面板一页内容的顺序：与当前词的相关度 → 最近使用 → 其余（设计稿第 2.1 节）。
// 纯函数：不查库、不碰窗口，三路来源由调用方查好，测试直接给列表验。

#include "stickers/sticker_library.h"

#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace stickers
{
// 当前分组：全部（两个字段都不限）、收藏、或者某一个包。
struct StickerPanelScope
{
    bool favorites_only = false;
    std::int64_t pack_id = 0; // 0 表示不限包
};

inline bool InStickerPanelScope(const StickerPanelScope &scope, const Sticker &sticker)
{
    if (scope.favorites_only && !sticker.favorite)
        return false;
    return scope.pack_id == 0 || sticker.pack_id == scope.pack_id;
}

// ranked：Query 的结果，已按得分降序；recent：Recent 的结果，已按最近使用降序；
// rest：该分组的其余图，通常是 List / ListByPack 的稳定顺序。同一张图只出现一次。
// blocked：当前词下被「这个词别再出这张」挡掉的图 id。Query 已经不返回它们，但最近使用和
// 其余两路是通用列表，这里再剔一遍，改了收藏或切分组也不会让挡掉的图冒出来。
inline std::vector<ScoredSticker> OrderStickerPanelItems(const std::vector<ScoredSticker> &ranked,
                                                         const std::vector<ScoredSticker> &recent,
                                                         const std::vector<Sticker> &rest,
                                                         const StickerPanelScope &scope,
                                                         const std::unordered_set<std::int64_t> &blocked,
                                                         std::size_t limit)
{
    std::vector<ScoredSticker> items;
    if (limit == 0)
        return items;
    std::unordered_set<std::int64_t> seen;
    const auto append = [&](const ScoredSticker &item) {
        if (items.size() >= limit)
            return;
        if (!InStickerPanelScope(scope, item.sticker))
            return;
        if (blocked.find(item.sticker.id) != blocked.end())
            return;
        if (!seen.insert(item.sticker.id).second)
            return;
        items.push_back(item);
    };
    for (const auto &item : ranked)
        append(item);
    for (const auto &item : recent)
        append(item);
    for (const auto &sticker : rest)
    {
        ScoredSticker item;
        item.sticker = sticker;
        append(item);
    }
    return items;
}
} // namespace stickers
