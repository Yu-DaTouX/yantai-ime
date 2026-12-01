#pragma once

// 表情面板的宿主：贴在候选窗下方/上方的卡片。顶部是分组栏（全部、收藏和每个已启用表情包
// 的首图），下面是 1–8 的圆形缩略图，匹配词与页码是分组栏右端的小字。
// 只管画与命中测试，按键判定在 ipc/sticker_panel_key_policy.h，状态在 ipc/event_listener_stickers.cpp。

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace msimeui
{
class DeviceResources;
} // namespace msimeui

namespace stickers
{
// 分组栏上的一格：全部 / 收藏画文字，包分组画首图（圆角方形）。
struct StickerPanelGroup
{
    std::wstring label;      // 文字分组（全部 / 收藏）；包分组为空
    std::wstring cover_path; // 包首图的绝对路径；空时退回画 name 的第一个字
    std::wstring name;       // 分组名，包分组没有封面时用
};

struct StickerPanelEntry
{
    std::int64_t id = 0;
    std::wstring path;  // 图片绝对路径，WIC 解码；GIF 用首帧
    std::wstring label; // 圆下方的编号，1–8
    bool favorite = false;
};

struct StickerPanelView
{
    std::wstring term; // 当前匹配词（如「我的呢」）
    int group = 0;     // 当前分组：0 全部 / 1 收藏 / 2 起是各个包
    int page = 1;      // 从 1 开始
    int page_count = 1;
    int selected = -1; // 高亮的是本页第几张（0 起），-1 表示没有
    std::vector<StickerPanelGroup> groups;
    std::vector<StickerPanelEntry> entries;
    std::wstring hint; // 无结果/搜索为空时的灰字提示
};
} // namespace stickers

class StickerPanelPresenter
{
  public:
    static StickerPanelPresenter &Instance();

    bool Bind(HWND hwnd);
    bool IsBound() const;
    bool IsVisible() const;
    // 按下鼠标的那一项（0 起），没有时返回 -1；仅在面板显示期间有效。
    int HitTestItem(POINT screen_point) const;
    // 分组栏上按下的是哪一格（0 起），不在分组栏上时返回 -1。
    int HitTestGroup(POINT screen_point) const;
    // 页码两侧的箭头：上/下一页返回 -1 / +1，没点到（或只有一页）返回 0。
    int HitTestPage(POINT screen_point) const;
    // 缩略图右键菜单（Direct2D）：贴点击处弹出，菜单项由宿主窗口过程转发给任务层。
    void ShowItemMenu(int index, POINT client_point);
    // 任务线程调用：把这一页投递给面板窗口，真正建场景、摆窗口在窗口线程上做。
    void Show(const stickers::StickerPanelView &view);
    void Hide();
    // 面板窗口过程在窗口线程上调这两个：接管队列里那一页，或收起面板。
    void ApplyViewOnWindowThread(const stickers::StickerPanelView &view);
    void HideOnWindowThread();
    void Present();
    bool HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

  private:
    StickerPanelPresenter();
    ~StickerPanelPresenter();
    StickerPanelPresenter(const StickerPanelPresenter &) = delete;
    StickerPanelPresenter &operator=(const StickerPanelPresenter &) = delete;

    void RebuildScene();
    // 悬浮放大：直接画在场景之上，不进场景树（进树就得重建，鼠标一动就卡）。
    void DrawHoverPreview(msimeui::DeviceResources &resources, float panelWidthDip, float panelHeightDip);
    void ApplyPalette();
    void PlaceAndShow();
    void CloseContextMenu(bool restore_host);
    RECT PreferredRect(int width_px, int height_px) const;

    struct Impl;
    std::unique_ptr<Impl> impl_;
    HWND hwnd_ = nullptr;
    bool bound_ = false;
    bool visible_ = false;
};
