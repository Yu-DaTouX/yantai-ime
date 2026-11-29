#pragma once

// 表情面板的宿主：贴在候选窗下方/上方的卡片，顶行是匹配词、页签与页码，主行是 1–8 的缩略图。
// 只管画与命中测试，按键判定在 ipc/sticker_panel_key_policy.h，状态在 ipc/event_listener_stickers.cpp。

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace stickers
{
struct StickerPanelEntry
{
    std::int64_t id = 0;
    std::wstring path;  // 图片绝对路径，WIC 解码；GIF 用首帧
    std::wstring label; // 缩略图上的编号，1–8
    bool favorite = false;
};

struct StickerPanelView
{
    std::wstring term; // 当前匹配词（如「我的呢」）
    int tab = 0;       // 0 匹配 / 1 最近 / 2 收藏 / 3 全部
    int page = 1;      // 从 1 开始
    int page_count = 1;
    int selected = 0; // 高亮的是本页第几张（0 起），-1 表示没有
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
    // 缩略图右键菜单（Direct2D）：贴点击处弹出，菜单项由宿主窗口过程转发给任务层。
    void ShowItemMenu(int index, POINT client_point);
    void Show(const stickers::StickerPanelView &view);
    void Hide();
    void Present();
    bool HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

  private:
    StickerPanelPresenter();
    ~StickerPanelPresenter();
    StickerPanelPresenter(const StickerPanelPresenter &) = delete;
    StickerPanelPresenter &operator=(const StickerPanelPresenter &) = delete;

    void RebuildScene();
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
