#pragma once

#include "settings/native/native_settings_pages.h"

#include "stickers/sticker_library.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// 「表情包」设置页：开关、包管理、网格浏览与单张详情。列表筛选、导入结果文案这些纯逻辑单拎出来，
// SettingsUiTests 直接验，不用去驱动窗口。
namespace native_settings
{
namespace stickers_page
{
// 网格页签：全部 / 收藏 / 最近 / 待确认，与 StickerLibrary::Filter 一一对应。
enum class GridFilter
{
    All,
    Favorites,
    Recent,
    Unconfirmed,
};

// 页签的顺序与文案，按钮和状态栏都按这个顺序排。
const std::vector<std::pair<GridFilter, std::wstring>> &Filters();

// 网格内容。query 非空时走 StickerLibrary::Search（含 look 标签与拼音），否则按页签取；
// pack_id 大于 0 时只留那个包里的图。结果最多 limit 张。
std::vector<stickers::Sticker> Collect(const stickers::StickerLibrary &library, GridFilter filter, int64_t pack_id,
                                       const std::string &query, size_t limit = 300);

// 导入结果的一句话：「导入 3 张，跳过 1 张（已存在），失败 0 张」。
std::wstring ImportResultText(const stickers::StickerLibrary::ImportResult &result);

// 标签来源的中文名，药丸上的说明用。
std::wstring TagSourceLabel(stickers::TagSource source);
} // namespace stickers_page

VisualPtr BuildStickersPage(PageContext &context);
} // namespace native_settings
