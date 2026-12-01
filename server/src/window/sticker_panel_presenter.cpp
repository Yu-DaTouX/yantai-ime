// 表情面板宿主：自己一块 WS_POPUP 透明宿主，msimeui 画卡片。位置跟着候选窗走（见
// sticker_panel_placement.h），候选窗隐藏/关闭面板时由 event_listener_stickers.cpp 调 Hide。
#include "window/sticker_panel_presenter.h"

#include "config/ime_config.h"
#include "defines/defines.h"
#include "defines/globals.h"
#include "ipc/ipc.h"
#include "ipc/sticker_panel_key_policy.h"
#include "utils/window_utils.h"
#include "window/candidate_menu_placement.h"
#include "window/candidate_presenter.h"
#include "window/candidate_skin_palette.h"
#include "window/sticker_panel_group_bar.h"
#include "window/sticker_panel_placement.h"

#include "msimeui/Controls.h"
#include "msimeui/DeviceResources.h"
#include "msimeui/Layout.h"
#include "msimeui/Scene.h"
#include "msimeui/Types.h"
#include "msimeui/Window.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <windowsx.h>

namespace
{
constexpr float kPanelPaddingDip = 12.0f;
// 分组栏：胶囊高 32；「全部」「收藏」是等宽文字胶囊，包分组是 32 的圆角方形首图。
constexpr float kGroupBarHeightDip = 32.0f;
constexpr float kGroupChipGapDip = 6.0f;
constexpr float kGroupIconDip = 32.0f;
constexpr float kGroupIconInsetDip = 2.0f;
constexpr float kGroupIconRadiusDip = 7.0f;
constexpr float kGroupTextChipWidthDip = 50.0f;
// 文字胶囊与首图胶囊用同一套圆角：首图外面留 2 DIP 外圈，外层就是 7+2。两者同形才像一组。
constexpr float kGroupChipRadiusDip = kGroupIconRadiusDip + kGroupIconInsetDip;
constexpr float kGroupTextFontSize = 13.0f;
// 分组栏与右侧「匹配词 页码」小字之间。
constexpr float kGroupInfoGapDip = 10.0f;
constexpr float kInfoFontSize = 12.0f;
constexpr float kInfoHeightDip = 18.0f;
// 页码单独一块贴右端，匹配词放它左边，长词被省略时页码仍然看得见。
constexpr float kPageWidthDip = 30.0f;
// 页码两侧的翻页箭头：鼠标只能点到这里，不点就没法把 32 张翻完。
constexpr float kPageArrowWidthDip = 16.0f;
constexpr float kInfoGapDip = 6.0f;
constexpr float kContentGapDip = 8.0f;
constexpr float kCircleGapDip = 8.0f;
// 圆形缩略图：一行八张时每张至少这么大，否则两行四张；再宽也封顶。
constexpr float kMaxCircleDip = 64.0f;
constexpr float kSingleRowMinCircleDip = 34.0f;
// 悬浮时把那一张放大到这个倍数，盖在相邻格上面。64 DIP 的圆放到 140 DIP 左右，
// 大约占满面板内容区的一半宽，够看清表情又不至于把整行都盖住。
constexpr float kHoverPreviewScale = 2.2f;
// 圆下方的编号底块，宽度和圆圈一样按 DIP 算，水平以圆心对齐。
constexpr float kBadgeWidthDip = 18.0f;
constexpr float kBadgeHeightDip = 15.0f;
// 圆下方编号底块与圆间距。
constexpr float kBadgeGapDip = 2.0f;
constexpr float kNumberFontSize = 10.0f;
constexpr float kHintHeightDip = 24.0f;
// 右键菜单宽度：九字菜单项「这个词别再出这张」能放下，不被省略。
constexpr float kContextMenuWidthDip = 156.0f;

using StickerPanelGrid = stickers::StickerPanelGridPlan;

StickerPanelGrid PlanStickerPanelGrid(float contentWidth)
{
    return stickers::PlanStickerPanelGridFor(contentWidth, kCircleGapDip, kMaxCircleDip, kSingleRowMinCircleDip);
}

D2D1_COLOR_F WithAlpha(D2D1_COLOR_F color, float alpha)
{
    color.a = alpha;
    return color;
}

// 小字占的宽度：中文按一个字宽估、ASCII 按半字宽估，最多占上限，剩下的都给分组栏。
float InfoTextWidth(const std::wstring &text, float limit)
{
    float width = 0.0f;
    for (const wchar_t ch : text)
        width += ch < 0x80 ? kInfoFontSize * 0.55f : kInfoFontSize;
    return (std::min)(width + 2.0f, (std::max)(0.0f, limit));
}

// 包没有首图时用包名的前两个字当图标。
std::wstring LeadingGlyphs(const std::wstring &text, size_t count)
{
    return text.substr(0, (std::min)(count, text.size()));
}
} // namespace

struct StickerPanelPresenter::Impl
{
    std::unique_ptr<msimeui::Window> window;
    std::unique_ptr<msimeui::Scene> scene;
    std::shared_ptr<msimeui::OverlayPanel> root;
    stickers::StickerPanelView view;
    int widthDip = stickers::kStickerPanelMinWidthDip;
    int heightDip = stickers::kStickerPanelMinHeightDip;
    // 每一项缩略图在窗口客户区里的位置（DIP），命中测试用。
    struct CellRect
    {
        float x = 0.0f;
        float y = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
        int index = 0;
    };
    std::vector<CellRect> cells;
    // 翻页箭头在客户区里的位置（DIP）；只有多于一页时有效。
    CellRect pagePrev;
    CellRect pageNext;
    bool hasPageArrows = false;
    // 鼠标停在哪个缩略图上（进入将标号，-1 表示没有），只影响画法。
    int hovered = -1;
    // 悬浮放大用的那份 Image：挂在场景外面，Present 时单独画，所以不随悬停重建场景。
    std::shared_ptr<msimeui::Image> hoverPreview;
    // 分组栏每一格在客户区里的位置（DIP），命中测试用。
    std::vector<CellRect> groupChips;
    bool paletteValid = false;
    D2D1_COLOR_F surface = D2D1::ColorF(D2D1::ColorF::White);
    D2D1_COLOR_F border = D2D1::ColorF(0xDDDDDD);
    D2D1_COLOR_F text = D2D1::ColorF(0x222222);
    D2D1_COLOR_F highlight = D2D1::ColorF(0x000000, 0.08f);
    // 缩略图右键菜单。与候选窗右键菜单同一套 msimeui 控件与定位规划：菜单是场景里的 popup，
    // 宿主窗口临时向菜单方向长大，卡片用根偏移留在原地。
    std::shared_ptr<msimeui::Popup> contextMenu;
    bool contextMenuOpen = false;
    // 为弹菜单长大之前的窗口矩形，关菜单时原样还原。
    RECT hostRectBeforeMenu{};
    bool hostExpandedForMenu = false;
    POINT menuClient{};
    // 关掉菜单的那一下鼠标不要顺带选中缩略图。
    bool suppressClickUntilRelease = false;
};

StickerPanelPresenter &StickerPanelPresenter::Instance()
{
    static StickerPanelPresenter instance;
    return instance;
}

StickerPanelPresenter::StickerPanelPresenter() : impl_(std::make_unique<Impl>())
{
}

StickerPanelPresenter::~StickerPanelPresenter() = default;

bool StickerPanelPresenter::Bind(HWND hwnd)
{
    if (!hwnd)
        return false;
    hwnd_ = hwnd;
    impl_->window = std::make_unique<msimeui::Window>(L"metasequoiaime_windows", L"sticker-panel", 1, 1);
    if (!impl_->window->AdoptExistingHwnd(hwnd))
    {
        impl_->window.reset();
        hwnd_ = nullptr;
        return false;
    }
    impl_->window->SetStealFocusOnClick(false);
    bound_ = true;
    return true;
}

bool StickerPanelPresenter::IsBound() const
{
    return bound_;
}

bool StickerPanelPresenter::IsVisible() const
{
    return visible_;
}

// 候选皮肤的底色、描边、文字色；高亮色是文字色压低透明度的底，低调但不和普通项混淆。
void StickerPanelPresenter::ApplyPalette()
{
    const bool light = ResolveConfiguredTheme(GetConfiguredThemeCand()) == "light";
    const CandidateSkinPalette palette =
        ResolveCandidateSkinPalette(GetConfiguredCandidateSkin(), light, GetConfiguredCandidateTextColor());
    impl_->surface = palette.surface;
    impl_->border = palette.border;
    impl_->text = palette.text;
    impl_->highlight = WithAlpha(palette.text, 0.12f);
    impl_->paletteValid = true;
}

void StickerPanelPresenter::RebuildScene()
{
    if (!impl_->window)
        return;
    if (!impl_->paletteValid)
        ApplyPalette();

    const stickers::StickerPanelView &view = impl_->view;
    auto root = std::make_shared<msimeui::OverlayPanel>();
    auto content = std::make_shared<msimeui::OverlayPanel>();
    const float contentWidth = (std::max)(1.0f, static_cast<float>(impl_->widthDip) - kPanelPaddingDip * 2.0f);

    // 分组栏右端的小字：页码（带左右翻页箭头）贴右端，匹配词放它左边，都不单独占一行。
    const float infoTop = (kGroupBarHeightDip - kInfoHeightDip) * 0.5f;
    const float pageWidth = (std::min)(kPageWidthDip, contentWidth * 0.2f);
    const int pageCount = (std::max)(1, view.page_count);
    impl_->hasPageArrows = pageCount > 1;
    const float pageBlockWidth = pageWidth + (impl_->hasPageArrows ? kPageArrowWidthDip * 2.0f : 0.0f);
    const float pageLeft = contentWidth - pageBlockWidth;
    // 翻页箭头：只有一页时不画也不可点。
    const float arrowY = (kGroupBarHeightDip - kInfoHeightDip) * 0.5f;
    if (impl_->hasPageArrows)
    {
        const auto arrow = [&](const wchar_t *glyph, float x) {
            auto block = std::make_shared<msimeui::TextBlock>(glyph, kInfoFontSize, WithAlpha(impl_->text, 0.55f));
            block->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            block->SetTextLayoutPadding(msimeui::Thickness{0.0f, 0.0f, 0.0f, 0.0f});
            block->SetWidth(kPageArrowWidthDip);
            block->SetHeight(kInfoHeightDip);
            content->AddChildAt(block, x, arrowY);
        };
        arrow(L"‹", pageLeft);
        arrow(L"›", contentWidth - kPageArrowWidthDip);
        const float cellY = arrowY + kPanelPaddingDip;
        impl_->pagePrev = {pageLeft + kPanelPaddingDip, cellY, kPageArrowWidthDip, kInfoHeightDip, 0};
        impl_->pageNext = {contentWidth - kPageArrowWidthDip + kPanelPaddingDip, cellY, kPageArrowWidthDip,
                           kInfoHeightDip, 0};
    }
    else
    {
        impl_->pagePrev = {};
        impl_->pageNext = {};
    }
    const std::wstring page = std::to_wstring(view.page) + L"/" + std::to_wstring(pageCount);
    auto pageBlock = std::make_shared<msimeui::TextBlock>(page, kInfoFontSize, WithAlpha(impl_->text, 0.55f));
    pageBlock->SetEllipsisEnabled(true);
    // 居中而不是右对齐：右对齐会让数字贴着右箭头，左边空出一大块。
    pageBlock->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    pageBlock->SetTextLayoutPadding(msimeui::Thickness{0.0f, 0.0f, 0.0f, 0.0f});
    pageBlock->SetWidth(pageWidth);
    pageBlock->SetHeight(kInfoHeightDip);
    content->AddChildAt(pageBlock, contentWidth - pageWidth - (impl_->hasPageArrows ? kPageArrowWidthDip : 0.0f),
                        infoTop);
    float termWidth = 0.0f;
    if (!view.term.empty())
    {
        // 长词只吃分组栏剩下的部分，截断在词尾，页码不受影响。
        termWidth = InfoTextWidth(view.term, contentWidth * 0.45f - pageBlockWidth - kInfoGapDip);
        auto termBlock = std::make_shared<msimeui::TextBlock>(view.term, kInfoFontSize, WithAlpha(impl_->text, 0.55f));
        termBlock->SetEllipsisEnabled(true);
        termBlock->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        termBlock->SetTextLayoutPadding(msimeui::Thickness{0.0f, 0.0f, 0.0f, 0.0f});
        termBlock->SetWidth(termWidth);
        termBlock->SetHeight(kInfoHeightDip);
        content->AddChildAt(termBlock, contentWidth - pageBlockWidth - kInfoGapDip - termWidth, infoTop);
    }
    const float infoWidth = pageBlockWidth + (termWidth > 0.0f ? kInfoGapDip + termWidth : 0.0f);

    // 分组栏：全部 / 收藏画文字胶囊，包画首图（圆角方形）；放不下时只留当前分组周围的一段。
    impl_->groupChips.clear();
    std::vector<float> chipWidths;
    chipWidths.reserve(view.groups.size());
    for (const auto &group : view.groups)
        chipWidths.push_back(group.label.empty() ? kGroupIconDip : kGroupTextChipWidthDip);
    const float stripWidth = (std::max)(0.0f, contentWidth - infoWidth - kGroupInfoGapDip);
    const stickers::StickerPanelGroupStrip strip =
        stickers::PlanStickerPanelGroupStrip(chipWidths, kGroupChipGapDip, stripWidth, view.group);
    float chipX = 0.0f;
    for (int index = strip.first; index < strip.last && index < static_cast<int>(view.groups.size()); ++index)
    {
        const stickers::StickerPanelGroup &group = view.groups[static_cast<size_t>(index)];
        const bool current = index == (std::max)(0, view.group);
        const bool icon = group.label.empty();
        const float chipWidth = chipWidths[static_cast<size_t>(index)];
        msimeui::Brush chipBrush{};
        chipBrush.fill = current ? impl_->highlight : WithAlpha(impl_->text, 0.04f);
        chipBrush.strokeWidth = 0.0f;
        chipBrush.radiusX = kGroupChipRadiusDip;
        chipBrush.radiusY = chipBrush.radiusX;
        auto chip = std::make_shared<msimeui::Border>(chipBrush);
        chip->SetWidth(chipWidth);
        chip->SetHeight(kGroupBarHeightDip);
        content->AddChildAt(chip, chipX, 0.0f);

        if (icon && !group.cover_path.empty())
        {
            // UniformToFill 把首图裁进方正格子，圆角遮罩与胶囊底色同形，高亮时四周露一圈。
            auto cover = std::make_shared<msimeui::Image>(group.cover_path);
            cover->SetStretch(msimeui::ImageStretch::UniformToFill);
            cover->SetClipShape(msimeui::ImageClipShape::RoundedRect, kGroupIconRadiusDip);
            cover->SetWidth(chipWidth - kGroupIconInsetDip * 2.0f);
            cover->SetHeight(kGroupBarHeightDip - kGroupIconInsetDip * 2.0f);
            content->AddChildAt(cover, chipX + kGroupIconInsetDip, kGroupIconInsetDip);
        }
        else
        {
            const std::wstring text = icon ? LeadingGlyphs(group.name, 2) : group.label;
            auto textBlock = std::make_shared<msimeui::TextBlock>(
                text, kGroupTextFontSize, WithAlpha(impl_->text, current ? 0.95f : 0.62f), current);
            textBlock->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            textBlock->SetTextLayoutPadding(msimeui::Thickness{0.0f, 0.0f, 0.0f, 0.0f});
            textBlock->SetWidth(chipWidth);
            textBlock->SetHeight(kGroupTextFontSize + 6.0f);
            content->AddChildAt(textBlock, chipX, (kGroupBarHeightDip - kGroupTextFontSize - 6.0f) * 0.5f);
        }
        impl_->groupChips.push_back({chipX + kPanelPaddingDip, kPanelPaddingDip, chipWidth, kGroupBarHeightDip, index});
        chipX += chipWidth + kGroupChipGapDip;
    }

    // 内容区：圆形缩略图，一行八张（宽度不够时两行四张），图正下方居中贴编号。
    impl_->cells.clear();
    const float rowTop = kGroupBarHeightDip + kContentGapDip;
    const StickerPanelGrid grid = PlanStickerPanelGrid(contentWidth);
    const float circle = grid.cell;
    const float blockHeight = circle + kBadgeGapDip + kBadgeHeightDip;
    float contentHeight = rowTop;
    if (view.entries.empty())
    {
        auto empty = std::make_shared<msimeui::TextBlock>(view.hint, kGroupTextFontSize, WithAlpha(impl_->text, 0.55f));
        empty->SetEllipsisEnabled(true);
        empty->SetWidth(contentWidth);
        empty->SetHeight(kHintHeightDip);
        content->AddChildAt(empty, 0.0f, rowTop);
        contentHeight = rowTop + kHintHeightDip;
    }
    else
    {
        // 最后一页不满一行时按实际张数居中；两行排法里第一行总是满的。
        const int filledColumns = (std::min)(grid.columns, static_cast<int>(view.entries.size()));
        const float gridWidth =
            circle * static_cast<float>(filledColumns) + kCircleGapDip * static_cast<float>(filledColumns - 1);
        const float gridLeft = (std::max)(0.0f, (contentWidth - gridWidth) * 0.5f);
        for (size_t index = 0; index < view.entries.size() && index < FanyImeIpc::kStickerPanelPageSize; ++index)
        {
            const stickers::StickerPanelEntry &entry = view.entries[index];
            const int column = static_cast<int>(index) % grid.columns;
            const int row = static_cast<int>(index) / grid.columns;
            const float x = gridLeft + static_cast<float>(column) * (circle + kCircleGapDip);
            const float y = rowTop + static_cast<float>(row) * (blockHeight + kCircleGapDip);
            // 底衬圆：图还没解出来（坏文件）时也能看见格子。
            msimeui::Brush halo{};
            halo.fill = WithAlpha(impl_->text, 0.05f);
            halo.strokeWidth = 0.0f;
            halo.radiusX = circle * 0.5f;
            halo.radiusY = circle * 0.5f;
            auto background = std::make_shared<msimeui::Border>(halo);
            background->SetWidth(circle);
            background->SetHeight(circle);
            content->AddChildAt(background, x, y);
            if (!entry.path.empty())
            {
                // WIC 解首帧（GIF 就是第一帧）；UniformToFill 让图铺满圆，圆形遮罩裁掉四角。
                auto image = std::make_shared<msimeui::Image>(entry.path);
                image->SetStretch(msimeui::ImageStretch::UniformToFill);
                image->SetClipShape(msimeui::ImageClipShape::Circle);
                image->SetWidth(circle);
                image->SetHeight(circle);
                content->AddChildAt(image, x, y);
            }
            if (view.selected == static_cast<int>(index))
            {
                msimeui::Brush ring{};
                ring.fill = D2D1::ColorF(0, 0.0f);
                ring.stroke = WithAlpha(impl_->text, 0.8f);
                ring.strokeWidth = 2.0f;
                ring.radiusX = circle * 0.5f;
                ring.radiusY = circle * 0.5f;
                auto outline = std::make_shared<msimeui::Border>(ring);
                outline->SetWidth(circle);
                outline->SetHeight(circle);
                content->AddChildAt(outline, x, y);
            }
            // 编号底块贴着圆的下沿，横向以圆心对齐：底块和圆都用同一组 DIP 坐标，缩放时一起变。
            const float badgeX = x + (circle - kBadgeWidthDip) * 0.5f;
            const float badgeY = y + circle + kBadgeGapDip;
            msimeui::Brush badgeBrush{};
            badgeBrush.fill = WithAlpha(impl_->text, 0.06f);
            badgeBrush.strokeWidth = 0.0f;
            badgeBrush.radiusX = kBadgeHeightDip * 0.5f;
            badgeBrush.radiusY = kBadgeHeightDip * 0.5f;
            auto badge = std::make_shared<msimeui::Border>(badgeBrush);
            badge->SetWidth(kBadgeWidthDip);
            badge->SetHeight(kBadgeHeightDip);
            content->AddChildAt(badge, badgeX, badgeY);
            auto number =
                std::make_shared<msimeui::TextBlock>(entry.label, kNumberFontSize, WithAlpha(impl_->text, 0.75f));
            number->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            number->SetTextLayoutPadding(msimeui::Thickness{0.0f, 0.0f, 0.0f, 0.0f});
            number->SetWidth(kBadgeWidthDip);
            number->SetHeight(kBadgeHeightDip);
            content->AddChildAt(number, badgeX, badgeY);
            // 命中测试用窗口客户区坐标：内容区在外框内边距里面。
            impl_->cells.push_back(
                {x + kPanelPaddingDip, y + kPanelPaddingDip, circle, blockHeight, static_cast<int>(index)});
        }
        contentHeight =
            rowTop + static_cast<float>(grid.rows) * blockHeight + static_cast<float>(grid.rows - 1) * kCircleGapDip;
    }
    // 面板高度贴合内容，不留大片空白。
    impl_->heightDip = static_cast<int>(std::ceil(contentHeight + kPanelPaddingDip * 2.0f));

    msimeui::Brush card{};
    card.fill = impl_->surface;
    card.stroke = impl_->border;
    card.strokeWidth = 1.0f;
    card.radiusX = 8.0f;
    card.radiusY = 8.0f;
    auto frame = std::make_shared<msimeui::Border>(card);
    frame->SetChild(content);
    frame->SetWidth(static_cast<float>(impl_->widthDip));
    frame->SetHeight(static_cast<float>(impl_->heightDip));
    frame->SetPadding(msimeui::Thickness{kPanelPaddingDip, kPanelPaddingDip, kPanelPaddingDip, kPanelPaddingDip});
    root->AddChildAt(frame, 0.0f, 0.0f);
    impl_->root = root;
    impl_->scene = std::make_unique<msimeui::Scene>();
    impl_->scene->SetRoot(root);
    impl_->window->SetScene(std::move(impl_->scene));
}

RECT StickerPanelPresenter::PreferredRect(int width_px, int height_px) const
{
    RECT candidate{};
    // 贴着不透明卡片放，不是带阴影留白、按 64px 取整的宿主：用宿主矩形算会把面板推得太低而翻到上方。
    if (!CandidatePresenter::Instance().CardScreenRect(&candidate))
    {
        // 没有候选宿主时贴着光标放，至少不跑到屏幕外。
        candidate.left = Global::Point[0];
        candidate.top = Global::Point[1];
        candidate.right = candidate.left + width_px;
        candidate.bottom = candidate.top + 1;
    }
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const HMONITOR handle = MonitorFromRect(&candidate, MONITOR_DEFAULTTONEAREST);
    RECT workArea = candidate;
    if (handle && GetMonitorInfoW(handle, &monitor))
        workArea = monitor.rcWork;

    const FLOAT scale = impl_->window ? impl_->window->GetDpi() / 96.0f : 1.0f;
    return stickers::PlaceStickerPanel(candidate, workArea, scale, width_px, height_px).rect;
}

void StickerPanelPresenter::PlaceAndShow()
{
    if (!bound_ || !hwnd_ || !impl_->window)
        return;
    const FLOAT dpi = impl_->window->GetDpi();
    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    impl_->widthDip = (std::max)(stickers::kStickerPanelMinWidthDip, impl_->widthDip);
    impl_->heightDip = (std::max)(stickers::kStickerPanelMinHeightDip, impl_->heightDip);
    const int widthPx = static_cast<int>(std::lround(impl_->widthDip * scale));
    const int heightPx = static_cast<int>(std::lround(impl_->heightDip * scale));
    const RECT target = PreferredRect(widthPx, heightPx);
    SetWindowPos(hwnd_, HWND_TOPMOST, target.left, target.top, target.right - target.left, target.bottom - target.top,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    impl_->window->Invalidate();
    UpdateWindow(hwnd_);
}

// 任务线程只投递，不碰场景：场景与窗口都归窗口线程。之前在这里直接 RebuildScene + SetScene，
// 窗口线程可能正在 Present 里遍历旧场景，旧场景一释放就崩（dump 落在 ArrangeInLayout）。
void StickerPanelPresenter::Show(const stickers::StickerPanelView &view)
{
    if (!bound_ || !hwnd_)
        return;
    auto *payload = new stickers::StickerPanelView(view);
    if (!PostMessageW(hwnd_, WM_SET_STICKER_PANEL_VIEW, 0, reinterpret_cast<LPARAM>(payload)))
        delete payload;
}

void StickerPanelPresenter::Hide()
{
    if (!bound_ || !hwnd_)
        return;
    PostMessageW(hwnd_, WM_HIDE_STICKER_PANEL, 0, 0);
}

void StickerPanelPresenter::ApplyViewOnWindowThread(const stickers::StickerPanelView &view)
{
    if (!bound_ || !hwnd_ || !impl_->window)
        return;
    // 换一页会重建场景，旧菜单和它撑大的窗口先收回去。
    CloseContextMenu(true);
    impl_->view = view;
    // 换页后旧索引指向的是别的图，悬浮放大先收回去，等鼠标再动时重算。
    impl_->hovered = -1;
    // 宽度同候选窗（最小 360 DIP）；高度由 RebuildScene 按分组栏和缩略图排法算，贴合内容。
    RECT candidate{};
    const FLOAT dpi = impl_->window->GetDpi();
    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    if (CandidatePresenter::Instance().CardScreenRect(&candidate))
    {
        impl_->widthDip = (std::max)(stickers::kStickerPanelMinWidthDip,
                                     static_cast<int>(std::lround((candidate.right - candidate.left) / scale)));
    }
    visible_ = true;
    RebuildScene();
    PlaceAndShow();
}

void StickerPanelPresenter::HideOnWindowThread()
{
    CloseContextMenu(false);
    visible_ = false;
    impl_->hovered = -1;
    impl_->cells.clear();
    impl_->groupChips.clear();
    if (hwnd_)
        ShowWindow(hwnd_, SW_HIDE);
}

void StickerPanelPresenter::Present()
{
    if (!visible_ || !impl_->window || !hwnd_)
        return;
    msimeui::DeviceResources &resources = impl_->window->GetDeviceResources();
    RECT client{};
    GetClientRect(hwnd_, &client);
    const UINT width = static_cast<UINT>((std::max)(1L, client.right));
    const UINT height = static_cast<UINT>((std::max)(1L, client.bottom));
    if (!resources.EnsureForComposition(hwnd_))
        return;
    resources.Resize(width, height);
    resources.BeginFrame();
    if (!resources.BeginDraw())
        return;
    ID2D1RenderTarget *target = resources.GetRenderTarget();
    target->Clear(D2D1::ColorF(0, 0.0f));
    const float dpi = impl_->window->GetDpi();
    const float widthDip = msimeui::PixelsToDips(static_cast<float>(width), dpi);
    const float heightDip = msimeui::PixelsToDips(static_cast<float>(height), dpi);
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->EnsureLayout({widthDip, heightDip});
        scene->Render(resources);
    }
    // 悬浮放大画在场景之上：不进场景树，悬停就不用重建布局。
    DrawHoverPreview(resources, widthDip, heightDip);
    if (resources.EndDraw() == D2DERR_RECREATE_TARGET)
    {
        resources.DiscardTarget();
        return;
    }
    resources.Present();
}

void StickerPanelPresenter::DrawHoverPreview(msimeui::DeviceResources &resources, float panelWidthDip,
                                             float panelHeightDip)
{
    if (impl_->hovered < 0 || impl_->hovered >= static_cast<int>(impl_->cells.size()) ||
        impl_->hovered >= static_cast<int>(impl_->view.entries.size()))
        return;
    const Impl::CellRect &cell = impl_->cells[static_cast<size_t>(impl_->hovered)];
    // 面板放不下就按面板尺寸封顶（单行面板的高度刚好卡在这一档）。
    const float big = (std::min)(cell.width * kHoverPreviewScale, (std::min)(panelWidthDip, panelHeightDip));
    if (big <= 0.0f)
        return;
    // 贴边时把放大的圆往里推，别让面板窗口裁掉半边。
    const float left = (std::min)((std::max)(cell.x + (cell.width - big) * 0.5f, 0.0f), panelWidthDip - big);
    const float top = (std::min)((std::max)(cell.y + (cell.width - big) * 0.5f, 0.0f), panelHeightDip - big);
    ID2D1RenderTarget *target = resources.GetRenderTarget();
    if (target == nullptr)
        return;

    const D2D1_POINT_2F center = D2D1::Point2F(left + big * 0.5f, top + big * 0.5f);
    // 先垫一圈面板底色，图与图之间才有边界，不会和邻居糊成一团。
    if (ID2D1SolidColorBrush *fill = resources.GetSolidColorBrush(impl_->surface))
        target->FillEllipse(D2D1::Ellipse(center, big * 0.5f, big * 0.5f), fill);

    const std::wstring &path = impl_->view.entries[static_cast<size_t>(impl_->hovered)].path;
    if (!impl_->hoverPreview)
    {
        impl_->hoverPreview = std::make_shared<msimeui::Image>(path);
        impl_->hoverPreview->SetStretch(msimeui::ImageStretch::UniformToFill);
        impl_->hoverPreview->SetClipShape(msimeui::ImageClipShape::Circle);
    }
    else
    {
        impl_->hoverPreview->SetSource(path);
    }
    impl_->hoverPreview->SetWidth(big);
    impl_->hoverPreview->SetHeight(big);
    impl_->hoverPreview->Measure({big, big});
    impl_->hoverPreview->Arrange({left, top, big, big});
    impl_->hoverPreview->Render(resources);

    if (ID2D1SolidColorBrush *ring = resources.GetSolidColorBrush(impl_->border))
        target->DrawEllipse(D2D1::Ellipse(center, big * 0.5f, big * 0.5f), ring, 1.0f);
}

int StickerPanelPresenter::HitTestItem(POINT screen_point) const
{
    if (!visible_ || !hwnd_ || !impl_->window)
        return -1;
    POINT client = screen_point;
    ScreenToClient(hwnd_, &client);
    const msimeui::PointF dip = impl_->window->ClientPixelsToDips(client);
    for (const auto &cell : impl_->cells)
    {
        if (dip.x >= cell.x && dip.x <= cell.x + cell.width && dip.y >= cell.y && dip.y <= cell.y + cell.height)
            return cell.index;
    }
    return -1;
}

int StickerPanelPresenter::HitTestGroup(POINT screen_point) const
{
    if (!visible_ || !hwnd_ || !impl_->window)
        return -1;
    POINT client = screen_point;
    ScreenToClient(hwnd_, &client);
    const msimeui::PointF dip = impl_->window->ClientPixelsToDips(client);
    for (const auto &chip : impl_->groupChips)
    {
        if (dip.x >= chip.x && dip.x <= chip.x + chip.width && dip.y >= chip.y && dip.y <= chip.y + chip.height)
            return chip.index;
    }
    return -1;
}

int StickerPanelPresenter::HitTestPage(POINT screen_point) const
{
    if (!visible_ || !hwnd_ || !impl_->window || !impl_->hasPageArrows)
        return 0;
    POINT client = screen_point;
    ScreenToClient(hwnd_, &client);
    const msimeui::PointF dip = impl_->window->ClientPixelsToDips(client);
    const auto hits = [&dip](const Impl::CellRect &rect) {
        return dip.x >= rect.x && dip.x <= rect.x + rect.width && dip.y >= rect.y && dip.y <= rect.y + rect.height;
    };
    if (hits(impl_->pagePrev))
        return -1;
    if (hits(impl_->pageNext))
        return 1;
    return 0;
}

void StickerPanelPresenter::ShowItemMenu(int index, POINT client_point)
{
    if (!visible_ || !bound_ || !hwnd_ || !impl_->window || !impl_->scene)
        return;
    if (index < 0 || static_cast<size_t>(index) >= impl_->view.entries.size())
        return;
    POINT click_screen = client_point;
    ClientToScreen(hwnd_, &click_screen);
    CloseContextMenu(true);

    const stickers::StickerPanelEntry &entry = impl_->view.entries[static_cast<size_t>(index)];
    const WPARAM one_based = static_cast<WPARAM>(index + 1);
    const auto make_item = [this](std::wstring label, std::function<void()> on_click) {
        auto item = std::make_shared<msimeui::MenuFlyoutItem>(std::move(label), false);
        item->SetColors(impl_->text, impl_->highlight);
        item->SetOnClick(std::move(on_click));
        return item;
    };
    auto stack = std::make_shared<msimeui::StackPanel>(0.0f);
    stack->AddChild(make_item(L"这个词别再出这张", [this, one_based]() {
        CloseContextMenu(true);
        PostMessageW(hwnd_, WM_BLOCK_STICKER_ITEM, one_based, 0);
    }));
    stack->AddChild(make_item(entry.favorite ? L"取消收藏" : L"收藏", [this, one_based]() {
        CloseContextMenu(true);
        PostMessageW(hwnd_, WM_FAVORITE_STICKER_ITEM, one_based, 0);
    }));

    auto menu = std::make_shared<msimeui::Popup>(stack);
    menu->SetMatchAnchorWidth(false);
    menu->SetWidth(kContextMenuWidthDip);
    menu->SetPadding({2.0f, 2.0f, 2.0f, 2.0f});
    menu->SetBackgroundFill(impl_->surface);
    menu->SetBorderColor(impl_->border);
    menu->SetCornerRadius(6.0f);
    menu->SetShadowEnabled(true);
    menu->SetOffset(0.0f, 0.0f);
    menu->SetConstrainToViewport(true);
    const msimeui::SizeF menu_size = menu->MeasureInLayout({kContextMenuWidthDip, 4096.0f});
    menu->ArrangeInLayout({0.0f, 0.0f, menu_size.width, menu_size.height});

    // 与候选窗同一套定位规划：宿主窗口向菜单方向长大，卡片用根偏移留在屏幕上原来的位置。
    RECT window_rect{};
    GetWindowRect(hwnd_, &window_rect);
    impl_->hostRectBeforeMenu = window_rect;
    impl_->hostExpandedForMenu = true;
    FanyImeUi::CandidateMenuMetrics metrics{};
    metrics.menuWidthDip = menu_size.width;
    metrics.menuHeightDip = menu_size.height;
    const float dpi = impl_->window->GetDpi();
    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    const FanyImeUi::CandidateMenuPlacement plan = FanyImeUi::PlanCandidateMenuPlacement(
        window_rect, click_screen, GetMonitorCoordinatesFromPoint(click_screen), scale, metrics);
    impl_->menuClient = plan.menuClient;
    if (impl_->scene)
        impl_->scene->SetRootOffset({plan.contentOffsetXDip, plan.contentOffsetYDip});
    if (plan.host.left != window_rect.left || plan.host.top != window_rect.top ||
        plan.host.right != window_rect.right || plan.host.bottom != window_rect.bottom)
    {
        SetWindowPos(hwnd_, HWND_TOPMOST, plan.host.left, plan.host.top, plan.host.right - plan.host.left,
                     plan.host.bottom - plan.host.top, SWP_NOACTIVATE);
    }
    const msimeui::PointF origin = impl_->window->ClientPixelsToDips(impl_->menuClient);
    menu->SetAnchorRect({origin.x, origin.y, 1.0f, 0.0f});
    menu->SetPlacement(msimeui::PopupPlacement::BelowLeading);
    impl_->scene->AddPopup(menu, [this]() { CloseContextMenu(true); });
    impl_->contextMenu = std::move(menu);
    impl_->contextMenuOpen = true;
    Present();
    ValidateRect(hwnd_, nullptr);
}

void StickerPanelPresenter::CloseContextMenu(bool restore_host)
{
    if (!impl_ || !impl_->window)
        return;
    const bool had_popup = impl_->contextMenuOpen || impl_->contextMenu;
    if (had_popup)
    {
        // 窗口缓存着悬停的 Visual 裸指针，popup 销毁前先把它丢下。
        impl_->window->DispatchImportedMessage(WM_MOUSELEAVE, 0, 0);
        impl_->window->FocusVisual(nullptr);
    }
    if (impl_->scene && impl_->contextMenu)
        impl_->scene->RemovePopup(impl_->contextMenu.get(), false);
    impl_->contextMenuOpen = false;
    impl_->contextMenu.reset();
    const bool host_moved = restore_host && impl_->hostExpandedForMenu;
    if (host_moved && hwnd_)
    {
        const RECT &rc = impl_->hostRectBeforeMenu;
        SetWindowPos(hwnd_, nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
    }
    impl_->hostExpandedForMenu = false;
    if (impl_->scene)
        impl_->scene->SetRootOffset({0.0f, 0.0f});
    if (had_popup || host_moved)
    {
        Present();
        if (hwnd_)
            ValidateRect(hwnd_, nullptr);
    }
}

bool StickerPanelPresenter::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (!bound_ || !impl_->window)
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
    case WM_SIZE:
        return true;
    case WM_DPICHANGED:
        if (visible_)
        {
            CloseContextMenu(true);
            PlaceAndShow();
        }
        return true;
    case WM_MOUSEMOVE: {
        // 菜单打开时鼠标消息归菜单；否则只更新悬浮放大，点击仍然交给任务层（见窗口过程）。
        if (impl_->contextMenuOpen)
        {
            impl_->window->DispatchImportedMessage(message, wParam, lParam);
            Present();
            return true;
        }
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ClientToScreen(hwnd_, &point);
        // 鼠标真的停在面板上才要 WM_MOUSELEAVE，收到后把放大收回去。
        TRACKMOUSEEVENT track{};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = hwnd_;
        TrackMouseEvent(&track);
        const int hovered = HitTestItem(point);
        if (hovered != impl_->hovered)
        {
            // 只换叠加层，不重建场景：重建要重新量排几十个控件，鼠标每跨一格就卡一下。
            impl_->hovered = hovered;
            Present();
        }
        return true;
    }
    case WM_LBUTTONDOWN:
        if (!impl_->contextMenuOpen)
            return false;
        impl_->window->DispatchImportedMessage(message, wParam, lParam);
        // 点在菜单外时这一下只负责关菜单，松手不能再选中缩略图。
        if (!impl_->contextMenuOpen)
            impl_->suppressClickUntilRelease = true;
        else
            Present();
        return true;
    case WM_LBUTTONUP:
        if (impl_->suppressClickUntilRelease)
        {
            impl_->suppressClickUntilRelease = false;
            return true;
        }
        if (!impl_->contextMenuOpen)
            return false;
        impl_->window->DispatchImportedMessage(message, wParam, lParam);
        Present();
        return true;
    case WM_MOUSELEAVE:
        if (impl_->contextMenuOpen)
        {
            impl_->window->DispatchImportedMessage(message, wParam, lParam);
            Present();
            return true;
        }
        if (impl_->hovered >= 0)
        {
            impl_->hovered = -1;
            Present();
        }
        return true;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        // 菜单里记的是当前页第几张：切分组前先关菜单，别让滚轮把菜单项指向别的图。
        if (!impl_->contextMenuOpen)
            return false;
        CloseContextMenu(true);
        return false;
    case WM_RBUTTONUP:
        // 菜单开着时右键先关菜单；关着时交给窗口过程去打开它。
        if (!impl_->contextMenuOpen)
            return false;
        CloseContextMenu(true);
        return true;
    default:
        return false;
    }
}
