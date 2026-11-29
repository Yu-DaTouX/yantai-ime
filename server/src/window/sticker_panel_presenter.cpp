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
constexpr float kHeaderHeightDip = 24.0f;
constexpr float kHeaderGapDip = 6.0f;
constexpr float kCellGapDip = 6.0f;
// 缩略图格子是正方形，最大这么大；一行八格放不下这么大时改成两行四格。
constexpr float kMaxCellDip = 80.0f;
constexpr float kSingleRowMinCellDip = 64.0f;
constexpr float kHeaderFontSize = 13.0f;
constexpr float kNumberFontSize = 12.0f;
// 右键菜单宽度：九字菜单项「这个词别再出这张」能放下，不被省略。
constexpr float kContextMenuWidthDip = 156.0f;

const wchar_t *const kTabNames[] = {L"匹配", L"最近", L"收藏", L"全部"};

using StickerPanelGrid = stickers::StickerPanelGridPlan;

StickerPanelGrid PlanStickerPanelGrid(float contentWidth)
{
    return stickers::PlanStickerPanelGridFor(contentWidth, kCellGapDip, kMaxCellDip, kSingleRowMinCellDip);
}

D2D1_COLOR_F WithAlpha(D2D1_COLOR_F color, float alpha)
{
    color.a = alpha;
    return color;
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

    // 顶行：匹配词、四个页签（只有当前页签用正文色）、页码。
    std::wstring header = view.term;
    header += L"    ";
    for (int tab = 0; tab < static_cast<int>(FanyImeIpc::kStickerPanelTabCount); ++tab)
    {
        if (tab > 0)
            header += L"  ·  ";
        header += kTabNames[tab];
    }
    header += L"    ";
    header += std::to_wstring(view.page) + L"/" + std::to_wstring((std::max)(1, view.page_count));
    const float contentWidth = static_cast<float>(impl_->widthDip) - kPanelPaddingDip * 2.0f;
    auto headerBlock = std::make_shared<msimeui::TextBlock>(header, kHeaderFontSize, impl_->text);
    headerBlock->SetEllipsisEnabled(true);
    headerBlock->SetWidth(contentWidth);
    headerBlock->SetHeight(kHeaderHeightDip);
    content->AddChildAt(headerBlock, 0.0f, 0.0f);

    impl_->cells.clear();
    const float rowTop = kHeaderHeightDip + kHeaderGapDip;
    const StickerPanelGrid grid = PlanStickerPanelGrid(contentWidth);
    const float cell = grid.cell;
    float gridHeight = static_cast<float>(grid.rows) * cell + static_cast<float>(grid.rows - 1) * kCellGapDip;
    // 格子整体居中，左右留白一样。
    const float gridLeft = (std::max)(0.0f, (contentWidth - static_cast<float>(grid.columns) * cell -
                                             static_cast<float>(grid.columns - 1) * kCellGapDip) /
                                                2.0f);

    if (view.entries.empty())
    {
        gridHeight = kHeaderHeightDip;
        auto empty = std::make_shared<msimeui::TextBlock>(view.hint, kHeaderFontSize, WithAlpha(impl_->text, 0.55f));
        empty->SetEllipsisEnabled(true);
        empty->SetWidth(contentWidth);
        empty->SetHeight(gridHeight);
        content->AddChildAt(empty, 0.0f, rowTop);
    }
    for (size_t index = 0; index < view.entries.size() && index < FanyImeIpc::kStickerPanelPageSize; ++index)
    {
        const stickers::StickerPanelEntry &entry = view.entries[index];
        const int column = static_cast<int>(index) % grid.columns;
        const int row = static_cast<int>(index) / grid.columns;
        const float x = gridLeft + static_cast<float>(column) * (cell + kCellGapDip);
        const float y = rowTop + static_cast<float>(row) * (cell + kCellGapDip);
        msimeui::Brush cellBrush{};
        cellBrush.fill = view.selected == static_cast<int>(index) ? impl_->highlight : WithAlpha(impl_->text, 0.04f);
        cellBrush.radiusX = 6.0f;
        cellBrush.radiusY = 6.0f;
        auto background = std::make_shared<msimeui::Border>(cellBrush);
        background->SetWidth(cell);
        background->SetHeight(cell);
        content->AddChildAt(background, x, y);
        if (!entry.path.empty())
        {
            // msimeui::Image 用 WIC 解首帧（GIF 就是第一帧），按 Uniform 缩进正方形格子。
            auto image = std::make_shared<msimeui::Image>(entry.path);
            image->SetStretch(msimeui::ImageStretch::Uniform);
            image->SetWidth(cell - 8.0f);
            image->SetHeight(cell - 8.0f);
            content->AddChildAt(image, x + 4.0f, y + 4.0f);
        }
        // 序号放在左上角的小底块上，压在图上也看得清。
        msimeui::Brush badgeBrush{};
        badgeBrush.fill = WithAlpha(impl_->surface, 0.85f);
        badgeBrush.radiusX = 4.0f;
        badgeBrush.radiusY = 4.0f;
        auto badge = std::make_shared<msimeui::Border>(badgeBrush);
        badge->SetWidth(16.0f);
        badge->SetHeight(16.0f);
        content->AddChildAt(badge, x + 2.0f, y + 2.0f);
        auto number = std::make_shared<msimeui::TextBlock>(entry.label, kNumberFontSize, WithAlpha(impl_->text, 0.85f));
        number->SetHorizontalAlignment(msimeui::HorizontalAlignment::Center);
        number->SetWidth(16.0f);
        number->SetHeight(16.0f);
        content->AddChildAt(number, x + 2.0f, y + 2.0f);
        // 命中测试用窗口客户区坐标：内容区在外框内边距里面。
        impl_->cells.push_back({x + kPanelPaddingDip, y + kPanelPaddingDip, cell, cell, static_cast<int>(index)});
    }
    // 面板高度贴合内容，不留大片空白。
    impl_->heightDip = static_cast<int>(std::ceil(rowTop + gridHeight + kPanelPaddingDip * 2.0f));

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

void StickerPanelPresenter::Show(const stickers::StickerPanelView &view)
{
    if (!bound_ || !hwnd_)
        return;
    // 换一页会重建场景，旧菜单和它撑大的窗口先收回去。
    CloseContextMenu(true);
    impl_->view = view;
    // 宽度同候选窗（最小 360 DIP），高度约为候选窗的两倍（设计稿第 2.1 节）。
    RECT candidate{};
    const FLOAT dpi = impl_->window->GetDpi();
    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    if (CandidatePresenter::Instance().CardScreenRect(&candidate))
    {
        impl_->widthDip = (std::max)(stickers::kStickerPanelMinWidthDip,
                                     static_cast<int>(std::lround((candidate.right - candidate.left) / scale)));
    }
    // 高度由 RebuildScene 按格子排法算。
    visible_ = true;
    RebuildScene();
    PlaceAndShow();
}

void StickerPanelPresenter::Hide()
{
    CloseContextMenu(false);
    visible_ = false;
    impl_->cells.clear();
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
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        const float dpi = impl_->window->GetDpi();
        scene->EnsureLayout({msimeui::PixelsToDips(static_cast<float>(width), dpi),
                             msimeui::PixelsToDips(static_cast<float>(height), dpi)});
        scene->Render(resources);
    }
    if (resources.EndDraw() == D2DERR_RECREATE_TARGET)
    {
        resources.DiscardTarget();
        return;
    }
    resources.Present();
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
    case WM_MOUSEMOVE:
        // 菜单打开时鼠标消息归菜单，否则面板的点击是直接交给任务层处理的（见窗口过程）。
        if (!impl_->contextMenuOpen)
            return false;
        impl_->window->DispatchImportedMessage(message, wParam, lParam);
        Present();
        return true;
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
        if (!impl_->contextMenuOpen)
            return false;
        impl_->window->DispatchImportedMessage(message, wParam, lParam);
        Present();
        return true;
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
