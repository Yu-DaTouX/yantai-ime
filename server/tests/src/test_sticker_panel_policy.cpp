// 表情面板的纯策略：按键归属（面板开/关、有/没有组合）、匹配词提取、分组与页码、落点翻转、
// 分组栏可见范围。
#include "ipc/sticker_panel_key_policy.h"
#include "window/sticker_panel_group_bar.h"
#include "window/sticker_panel_placement.h"
#include "tests/includes/test_framework.h"

TEST_CASE(sticker_panel_keys_only_route_while_open_with_input)
{
    using FanyImeIpc::RouteStickerPanelKey;
    using FanyImeIpc::StickerPanelKey;

    // 面板没开：任何键都不归面板，宿主照常拿到。
    REQUIRE(RouteStickerPanelKey('1', L'1', 0, false, true, true).key == StickerPanelKey::None);
    // 面板开着但既没候选也没组合：也不拦。
    REQUIRE(RouteStickerPanelKey('1', L'1', 0, true, false, false).key == StickerPanelKey::None);
}

TEST_CASE(sticker_panel_key_actions)
{
    using FanyImeIpc::RouteStickerPanelKey;
    using FanyImeIpc::StickerPanelKey;

    const auto digit = RouteStickerPanelKey('3', L'3', 0, true, true, true);
    REQUIRE(digit.key == StickerPanelKey::SelectDigit);
    REQUIRE_EQ(digit.digit, 3);
    // 9 不是面板上的编号（1–8 之外没有图）。
    REQUIRE(RouteStickerPanelKey('9', L'9', 0, true, true, true).key == StickerPanelKey::None);

    REQUIRE(RouteStickerPanelKey(0x25, 0, 0, true, true, true).key == StickerPanelKey::PreviousPage);
    REQUIRE(RouteStickerPanelKey(0x21, 0, 0, true, true, true).key == StickerPanelKey::PreviousPage);
    REQUIRE(RouteStickerPanelKey(0x27, 0, 0, true, true, true).key == StickerPanelKey::NextPage);
    REQUIRE(RouteStickerPanelKey(0x22, 0, 0, true, true, true).key == StickerPanelKey::NextPage);
    REQUIRE(RouteStickerPanelKey(0x09, 0, 0, true, true, true).key == StickerPanelKey::NextGroup);
    // Shift+Tab 反向切分组。
    REQUIRE(RouteStickerPanelKey(0x09, 0, FanyImeKeyChord::Shift, true, true, true).key ==
            StickerPanelKey::PreviousGroup);
    REQUIRE(RouteStickerPanelKey(0x1B, 0, 0, true, true, true).key == StickerPanelKey::Close);
    REQUIRE(RouteStickerPanelKey(0x08, 0, 0, true, true, true).key == StickerPanelKey::SearchBackspace);

    const auto letter = RouteStickerPanelKey('M', L'm', 0, true, true, true);
    REQUIRE(letter.key == StickerPanelKey::SearchChar);
    REQUIRE_EQ(letter.character, 'm');
    // Shift 只影响大小写，仍然进搜索。
    const auto shifted = RouteStickerPanelKey('M', L'M', FanyImeKeyChord::Shift, true, true, true);
    REQUIRE(shifted.key == StickerPanelKey::SearchChar);
    REQUIRE_EQ(shifted.character, 'm');
    // Ctrl / Alt 组合键归宿主程序（例如 Ctrl+C 照常复制）。
    REQUIRE(RouteStickerPanelKey('C', L'c', FanyImeKeyChord::Control, true, true, true).key == StickerPanelKey::None);
    REQUIRE(RouteStickerPanelKey(0x25, 0, FanyImeKeyChord::Alt, true, true, true).key == StickerPanelKey::None);
}

TEST_CASE(sticker_panel_match_term_is_the_last_word)
{
    using FanyImeIpc::StickerMatchTerm;
    // 首选只有一个词时就是整串。
    REQUIRE_EQ(StickerMatchTerm("我的呢"), std::string("我的呢"));
    // 按空格与中英文标点切分，只取最后一个词（设计稿第 5 节）。
    REQUIRE_EQ(StickerMatchTerm("我也 我的呢"), std::string("我的呢"));
    REQUIRE_EQ(StickerMatchTerm("绝了，离谱"), std::string("离谱"));
    REQUIRE_EQ(StickerMatchTerm("今天 好开心！"), std::string("好开心"));
    REQUIRE_EQ(StickerMatchTerm("wocao 离谱."), std::string("离谱"));
    // 整串都是标点时没有可用的词，原样返回。
    REQUIRE_EQ(StickerMatchTerm("？！"), std::string("？！"));
    REQUIRE_EQ(StickerMatchTerm(""), std::string(""));
}

TEST_CASE(sticker_panel_group_and_page_wrap)
{
    using FanyImeIpc::ClampStickerPanelPage;
    using FanyImeIpc::NextStickerPanelGroup;
    using FanyImeIpc::PreviousStickerPanelGroup;
    // 分组：全部 → 收藏 → 各个包 → 回到全部。
    REQUIRE_EQ(NextStickerPanelGroup(0, 4), 1);
    REQUIRE_EQ(NextStickerPanelGroup(3, 4), 0);
    REQUIRE_EQ(PreviousStickerPanelGroup(0, 4), 3);
    REQUIRE_EQ(PreviousStickerPanelGroup(2, 4), 1);
    // 只有「全部」「收藏」时也能绕。
    REQUIRE_EQ(NextStickerPanelGroup(1, 2), 0);
    REQUIRE_EQ(PreviousStickerPanelGroup(0, 2), 1);
    // 没有分组（库没打开）时落在 0，不越界；负数也先夹回第一个。
    REQUIRE_EQ(NextStickerPanelGroup(0, 0), 0);
    REQUIRE_EQ(PreviousStickerPanelGroup(3, 0), 0);
    REQUIRE_EQ(NextStickerPanelGroup(-5, 4), 1);
    REQUIRE_EQ(PreviousStickerPanelGroup(-5, 4), 3);

    REQUIRE_EQ(ClampStickerPanelPage(-1, 3), 0);
    REQUIRE_EQ(ClampStickerPanelPage(2, 3), 2);
    REQUIRE_EQ(ClampStickerPanelPage(9, 3), 2);
    REQUIRE_EQ(ClampStickerPanelPage(5, 0), 0); // 空结果只有一页
}

TEST_CASE(sticker_panel_placement_below_or_flipped_above)
{
    using stickers::PlaceStickerPanel;
    RECT card{100, 100, 500, 180}; // 400 × 80
    RECT workArea{0, 0, 1920, 1080};

    // 空间足够：贴在候选窗正下方，宽度不小于 360 DIP。
    const auto below = PlaceStickerPanel(card, workArea, 1.0f, 400, 160);
    REQUIRE(!below.above);
    REQUIRE_EQ(below.rect.top, 180 + stickers::kStickerPanelGapDip);
    REQUIRE_EQ(below.rect.left, 100);
    REQUIRE_EQ(below.rect.right, 500);

    // 候选窗贴着屏幕底边：翻到上方。
    RECT bottomCard{100, 1000, 500, 1060};
    const auto above = PlaceStickerPanel(bottomCard, workArea, 1.0f, 400, 160);
    REQUIRE(above.above);
    REQUIRE_EQ(above.rect.bottom, 1000 - stickers::kStickerPanelGapDip);
    REQUIRE_EQ(above.rect.top, above.rect.bottom - 160);

    // 比候选窗窄时按最小宽度 360 DIP 撑开（高 DPI 下按物理像素换算）。
    const auto narrow = PlaceStickerPanel(RECT{0, 0, 200, 80}, workArea, 1.5f, 540, 160);
    REQUIRE_EQ(narrow.rect.right - narrow.rect.left, 540);

    // 右边缘的候选窗：整块推回工作区内。
    RECT rightCard{1800, 100, 1920, 180};
    const auto shifted = PlaceStickerPanel(rightCard, workArea, 1.0f, 400, 160);
    REQUIRE_EQ(shifted.rect.right, workArea.right);
}

// 缩略图格子是正方形：窄面板排成两行四格，宽面板一行八格；单格不超过上限。
TEST_CASE(sticker_panel_grid_prefers_square_cells)
{
    using stickers::PlanStickerPanelGridFor;
    // 最小宽度 360 减内边距：一行八格只有约 37 DIP，改两行四格。
    const auto narrow = PlanStickerPanelGridFor(336.0f, 6.0f, 80.0f, 64.0f);
    REQUIRE(narrow.columns == 4 && narrow.rows == 2);
    REQUIRE(narrow.cell > 70.0f && narrow.cell <= 80.0f);
    // 够宽时一行八格，并封顶。
    const auto wide = PlanStickerPanelGridFor(800.0f, 6.0f, 80.0f, 64.0f);
    REQUIRE(wide.columns == 8 && wide.rows == 1);
    REQUIRE(wide.cell == 80.0f);
    // 宽度不会让格子小到不可用。
    REQUIRE(PlanStickerPanelGridFor(0.0f, 6.0f, 80.0f, 64.0f).cell >= 16.0f);
}

// 圆形缩略图按面板实际用的参数排：最小宽度时一行八个小圆，宽面板封顶在 64 DIP。
TEST_CASE(sticker_panel_circle_row_plan)
{
    using stickers::PlanStickerPanelGridFor;
    const auto narrow = PlanStickerPanelGridFor(336.0f, 8.0f, 64.0f, 34.0f);
    REQUIRE(narrow.columns == 8 && narrow.rows == 1);
    REQUIRE(narrow.cell > 34.0f && narrow.cell < 36.0f);
    REQUIRE(8.0f * narrow.cell + 7.0f * 8.0f <= 336.0f);
    const auto wide = PlanStickerPanelGridFor(776.0f, 8.0f, 64.0f, 34.0f);
    REQUIRE(wide.columns == 8 && wide.rows == 1);
    REQUIRE_EQ(wide.cell, 64.0f);
}

// 分组栏：一行放得下就全显示，放不下时以当前分组为中心裁一段，当前分组一定在里面。
TEST_CASE(sticker_panel_group_strip_keeps_current_visible)
{
    using stickers::PlanStickerPanelGroupStrip;
    const std::vector<float> widths{50.0f, 50.0f, 32.0f, 32.0f};
    const auto all = PlanStickerPanelGroupStrip(widths, 6.0f, 200.0f, 1);
    REQUIRE_EQ(all.first, 0);
    REQUIRE_EQ(all.last, 4);
    REQUIRE(!all.clipped_before);
    REQUIRE(!all.clipped_after);

    // 只看三条的宽度：当前分组在中间，右边先填满，左边放不下就截断。
    const std::vector<float> many(6, 32.0f);
    const auto middle = PlanStickerPanelGroupStrip(many, 6.0f, 150.0f, 2);
    REQUIRE_EQ(middle.first, 2);
    REQUIRE_EQ(middle.last, 6);
    REQUIRE(middle.clipped_before);
    REQUIRE(!middle.clipped_after);
    REQUIRE(middle.first <= 2 && 2 < middle.last);

    // 当前分组靠右时向右没得填，回头向左补。
    const auto right = PlanStickerPanelGroupStrip(many, 6.0f, 150.0f, 5);
    REQUIRE_EQ(right.last, 6);
    REQUIRE(right.first < 5);
    REQUIRE(!right.clipped_after);

    // 当前分组比整条栏还宽时照样只放它自己。
    const auto narrow = PlanStickerPanelGroupStrip({100.0f, 32.0f}, 6.0f, 40.0f, 0);
    REQUIRE_EQ(narrow.first, 0);
    REQUIRE_EQ(narrow.last, 1);
    REQUIRE(narrow.clipped_after);

    // 没有分组（库没打开）时是空段。
    const auto empty = PlanStickerPanelGroupStrip({}, 6.0f, 100.0f, 0);
    REQUIRE_EQ(empty.first, 0);
    REQUIRE_EQ(empty.last, 0);
}
