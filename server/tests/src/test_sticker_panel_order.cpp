// 表情面板一页内容的顺序：相关度 → 最近使用 → 其余，且只留当前分组里的图、去掉挡掉的图。
#include "stickers/sticker_panel_order.h"
#include "tests/includes/test_framework.h"

#include <cstdint>
#include <unordered_set>
#include <vector>

namespace
{
stickers::ScoredSticker Scored(std::int64_t id, std::int64_t pack, bool favorite, double score = 0.0)
{
    stickers::ScoredSticker item;
    item.sticker.id = id;
    item.sticker.pack_id = pack;
    item.sticker.favorite = favorite;
    item.score = score;
    return item;
}

std::vector<std::int64_t> Ids(const std::vector<stickers::ScoredSticker> &items)
{
    std::vector<std::int64_t> ids;
    for (const auto &item : items)
        ids.push_back(item.sticker.id);
    return ids;
}

std::vector<stickers::Sticker> Rest(std::vector<std::int64_t> ids, std::int64_t pack, bool favorite)
{
    std::vector<stickers::Sticker> stickers;
    for (const std::int64_t id : ids)
    {
        stickers::Sticker sticker;
        sticker.id = id;
        sticker.pack_id = pack;
        sticker.favorite = favorite;
        stickers.push_back(std::move(sticker));
    }
    return stickers;
}
} // namespace

TEST_CASE(sticker_panel_order_ranks_then_recent_then_rest)
{
    using stickers::OrderStickerPanelItems;
    const std::vector<stickers::ScoredSticker> ranked{Scored(7, 1, false, 9.0), Scored(2, 1, false, 5.0)};
    const std::vector<stickers::ScoredSticker> recent{Scored(3, 1, false), Scored(1, 1, false)};
    const std::vector<stickers::Sticker> rest = Rest({1, 2, 3, 4, 5}, 1, false);
    const auto items = OrderStickerPanelItems(ranked, recent, rest, {}, {}, 64);
    // 相关度里已有的 2、最近里已有的 1 和 3 不再重复，其余按 List 的顺序补在后面。
    REQUIRE(Ids(items) == std::vector<std::int64_t>({7, 2, 3, 1, 4, 5}));
}

TEST_CASE(sticker_panel_order_keeps_only_current_group)
{
    using stickers::OrderStickerPanelItems;
    const std::vector<stickers::ScoredSticker> ranked{Scored(7, 5, true, 4.0), Scored(2, 1, false, 3.0)};
    const std::vector<stickers::ScoredSticker> recent{Scored(3, 5, true), Scored(1, 1, false)};
    const std::vector<stickers::Sticker> rest_all = Rest({1, 2, 4}, 1, false);
    std::vector<stickers::Sticker> rest = rest_all;
    const auto favorites = Rest({9, 10}, 2, true);
    rest.insert(rest.end(), favorites.begin(), favorites.end());

    stickers::StickerPanelScope favorites_only;
    favorites_only.favorites_only = true;
    REQUIRE(Ids(OrderStickerPanelItems(ranked, recent, rest, favorites_only, {}, 64)) ==
            std::vector<std::int64_t>({7, 3, 9, 10}));

    stickers::StickerPanelScope pack;
    pack.pack_id = 5;
    REQUIRE(Ids(OrderStickerPanelItems(ranked, recent, rest, pack, {}, 64)) == std::vector<std::int64_t>({7, 3}));
}

TEST_CASE(sticker_panel_order_skips_blocked_items)
{
    using stickers::OrderStickerPanelItems;
    const std::vector<stickers::ScoredSticker> ranked{Scored(7, 1, false), Scored(2, 1, false)};
    const std::vector<stickers::ScoredSticker> recent{Scored(3, 1, false), Scored(1, 1, false)};
    const std::vector<stickers::Sticker> rest = Rest({1, 2, 3, 4}, 1, false);
    const std::unordered_set<std::int64_t> blocked{2, 3};
    REQUIRE(Ids(OrderStickerPanelItems(ranked, recent, rest, {}, blocked, 64)) == std::vector<std::int64_t>({7, 1, 4}));
}

TEST_CASE(sticker_panel_order_respects_page_limit)
{
    using stickers::OrderStickerPanelItems;
    const std::vector<stickers::ScoredSticker> ranked{Scored(7, 1, false), Scored(2, 1, false)};
    const std::vector<stickers::ScoredSticker> recent{Scored(3, 1, false)};
    const std::vector<stickers::Sticker> rest = Rest({1, 4, 5}, 1, false);
    REQUIRE(Ids(OrderStickerPanelItems(ranked, recent, rest, {}, {}, 4)) == std::vector<std::int64_t>({7, 2, 3, 1}));
    REQUIRE(OrderStickerPanelItems(ranked, recent, rest, {}, {}, 0).empty());
}
