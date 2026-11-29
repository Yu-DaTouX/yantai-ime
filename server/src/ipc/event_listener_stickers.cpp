// 表情面板的状态与按键处理：打开/关闭、页签与翻页、面板内搜索、选中上屏、右键菜单。
// 面板本身只负责画（window/sticker_panel_presenter.*），按键归哪边的判定在 ipc/sticker_panel_key_policy.h。
#include "ipc/event_listener_internal.h"

#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "config/ime_config.h"
#include "defines/globals.h"
#include "global/globals.h"
#include "ipc.h"
#include "ipc/sticker_panel_key_policy.h"
#include "stickers/sticker_library.h"
#include "stickers/sticker_paste_tsf.h"
#include "engine/core/data_path.h"
#include "utils/common_utils.h"
#include "window/sticker_panel_presenter.h"

using namespace event_listener_detail;

namespace
{
constexpr size_t kStickerPanelFetchLimit = 64;

struct StickerPanelState
{
    bool active = false;
    int tab = 0; // 0 匹配 / 1 最近 / 2 收藏 / 3 全部
    int page = 0;
    int selected = -1; // 本页第几张（0 起），-1 表示没有高亮
    std::string search;
    std::string term;
    std::vector<stickers::ScoredSticker> items;
};

StickerPanelState g_panel;

int PageCount()
{
    const size_t pageSize = FanyImeIpc::kStickerPanelPageSize;
    return static_cast<int>((g_panel.items.size() + pageSize - 1) / pageSize);
}

// 当前页的第一张在 items 里的下标。
size_t PageStart()
{
    return static_cast<size_t>(g_panel.page) * FanyImeIpc::kStickerPanelPageSize;
}

// 本页第 index 张（0 起）；越界或面板关着时返回 false。
bool ResolvePanelSticker(int index, stickers::Sticker &sticker)
{
    if (!g_panel.active || index < 0)
        return false;
    const size_t item = PageStart() + static_cast<size_t>(index);
    if (item >= g_panel.items.size() || item >= PageStart() + FanyImeIpc::kStickerPanelPageSize)
        return false;
    sticker = g_panel.items[item].sticker;
    return true;
}

// 「最近 / 收藏 / 全部」页签只排出图，没有打分：score 为 0，面板不显示召回理由。
void AppendSticker(stickers::Sticker sticker)
{
    stickers::ScoredSticker scored;
    scored.sticker = std::move(sticker);
    g_panel.items.push_back(std::move(scored));
}

void LoadPanelItems()
{
    g_panel.items.clear();
    if (g_panel.tab == 0)
    {
        // 面板内搜索优先：拼音、首字母与 look 标签都认（Search），没输入搜索词时按匹配词联想（Query）。
        if (!g_panel.search.empty())
            g_panel.items = stickers::StickerLibrary::Shared().Search(g_panel.search, kStickerPanelFetchLimit);
        else
            g_panel.items = stickers::StickerLibrary::Shared().Query(g_panel.term, kStickerPanelFetchLimit);
    }
    else if (g_panel.tab == 1)
    {
        g_panel.items = stickers::StickerLibrary::Shared().Recent(kStickerPanelFetchLimit);
    }
    else if (g_panel.tab == 2)
    {
        g_panel.items = stickers::StickerLibrary::Shared().Favorites(kStickerPanelFetchLimit);
    }
    else
    {
        for (auto &sticker :
             stickers::StickerLibrary::Shared().List(stickers::StickerLibrary::Filter::All, kStickerPanelFetchLimit))
            AppendSticker(std::move(sticker));
    }
    const int pageCount = PageCount();
    g_panel.page = FanyImeIpc::ClampStickerPanelPage(g_panel.page, pageCount);
}

void PushPanelView()
{
    stickers::StickerPanelView view;
    std::string term = g_panel.term;
    if (!g_panel.search.empty())
        term = g_panel.term + "  搜索：" + g_panel.search;
    view.term = string_to_wstring(term);
    view.tab = g_panel.tab;
    view.page = g_panel.page + 1;
    view.page_count = (std::max)(1, PageCount());
    view.selected = g_panel.selected;
    static const wchar_t *kHints[4] = {L"这个词还没有匹配的表情", L"还没有用过的表情", L"还没有收藏的表情",
                                       L"表情库是空的"};
    if (g_panel.items.empty())
        view.hint = kHints[std::clamp(g_panel.tab, 0, 3)];
    const size_t start = PageStart();
    for (size_t index = start; index < g_panel.items.size() && index < start + FanyImeIpc::kStickerPanelPageSize;
         ++index)
    {
        const stickers::Sticker &sticker = g_panel.items[index].sticker;
        stickers::StickerPanelEntry entry;
        entry.id = sticker.id;
        entry.path = string_to_wstring(sticker.path);
        entry.label = std::to_wstring(index - start + 1);
        entry.favorite = sticker.favorite;
        view.entries.push_back(std::move(entry));
    }
    StickerPanelPresenter::Instance().Show(view);
}

// 面板开关要同步给 TSF：开着时面板用到的键由 TSF 交给 Server，关掉后恢复本来的本地行为。
void NotifyStickerPanelChanged(bool active)
{
    const FanyImeIpc::CandidateUiOwner owner = SnapshotCandidateUiOwner();
    if (!owner || !IsPipeActivationCurrent(owner.client_id, owner.activation_epoch))
        return;
    SendToTsfWorkerThreadClientViaNamedpipe(owner.client_id, owner.activation_epoch,
                                            Global::DataFromServerMsgTypeToTsfWorkerThread::StickerPanelChanged,
                                            active ? L"1" : L"0");
}
} // namespace

namespace FanyNamedPipe
{
bool IsStickerPanelActive()
{
    return g_panel.active;
}

// 选中第 index（0 起）项：记一次使用、关面板、清掉 Server 侧组合状态，再让 TSF 发 Ctrl+V。
// ClearState 与取消组合走同一条路，DLL 与 Server 对「已无组合」的看法保持一致。
void CommitStickerPanelItem(int index)
{
    if (!g_panel.active)
        return;
    const size_t item = PageStart() + static_cast<size_t>(index);
    if (index < 0 || item >= g_panel.items.size() || item >= PageStart() + FanyImeIpc::kStickerPanelPageSize)
        return;
    const stickers::Sticker sticker = g_panel.items[item].sticker;
    std::vector<int64_t> shown;
    for (size_t offset = PageStart();
         offset < g_panel.items.size() && shown.size() < 3 && offset < PageStart() + FanyImeIpc::kStickerPanelPageSize;
         ++offset)
        shown.push_back(g_panel.items[offset].sticker.id);
    (void)stickers::StickerLibrary::Shared().RecordPick(g_panel.term, sticker.id, shown);
    CloseStickerPanel();
    ClearState();
    // 必须在 Server 的窗口线程（任务线程就是）上调用：剪贴板绑定调用线程。
    (void)stickers::PasteSticker(metasequoia::path_from_utf8(sticker.path.c_str()),
                                 GetConfiguredStickerRestoreClipboard());
}

// 快速回复：和面板里按 1 一样，取相关度第一张记一次使用、清空组合，再让 TSF 发 Ctrl+V。
// 这里按当前首选候选重新查一次，命中数和候选可能刚被别的按键换掉，不能拿旧面板的列表。
void SendFirstStickerForCurrentCandidate()
{
    if (!GetConfiguredStickersEnabled() || !stickers::StickerLibrary::Shared().IsOpen())
        return;
    // 候选窗上的笑脸亮着才发：没有命中时这颗键什么都不做，也不清组合。
    if (Global::sticker_candidate_match_count.load(std::memory_order_relaxed) <= 0 ||
        Global::candidate_ui.items.empty())
        return;
    const std::string term = FanyImeIpc::StickerMatchTerm(CandidateOutputText(Global::candidate_ui.items.front()));
    const auto matched = stickers::StickerLibrary::Shared().Query(term, 3);
    if (matched.empty())
        return;
    const stickers::Sticker sticker = matched.front().sticker;
    std::vector<int64_t> shown;
    shown.reserve(matched.size());
    for (const auto &entry : matched)
        shown.push_back(entry.sticker.id);
    (void)stickers::StickerLibrary::Shared().RecordPick(term, sticker.id, shown);
    CloseStickerPanel();
    ClearState();
    // 必须在 Server 的窗口线程（任务线程就是）上调用：剪贴板绑定调用线程。
    (void)stickers::PasteSticker(metasequoia::path_from_utf8(sticker.path.c_str()),
                                 GetConfiguredStickerRestoreClipboard());
}

void CloseStickerPanel()
{
    if (!g_panel.active)
        return;
    g_panel.active = false;
    g_panel.items.clear();
    NotifyStickerPanelChanged(false);
    StickerPanelPresenter::Instance().Hide();
}

// 有候选窗时打开面板；已打开时关闭。没有候选（没有组合）时什么都不做，快捷键留给宿主程序。
void ToggleStickerPanel()
{
    if (g_panel.active)
    {
        CloseStickerPanel();
        return;
    }
    if (!GetConfiguredStickersEnabled() || !stickers::StickerLibrary::Shared().IsOpen())
        return;
    if (Global::candidate_ui.items.empty())
        return;
    g_panel.term = FanyImeIpc::StickerMatchTerm(CandidateOutputText(Global::candidate_ui.items.front()));
    g_panel.tab = 0;
    g_panel.page = 0;
    g_panel.selected = -1;
    g_panel.search.clear();
    g_panel.active = true;
    LoadPanelItems();
    NotifyStickerPanelChanged(true);
    PushPanelView();
}

// 面板打开时的按键。返回 true 表示这颗键归面板、已经处理完（调用方回一条 NavigationIgnored）。
bool HandleStickerPanelKey(unsigned keycode, wchar_t wch)
{
    const bool candidateVisible = !Global::candidate_ui.items.empty();
    const bool composing = g_inputSession != nullptr && !g_inputSession->get_pinyin_sequence_with_cases().empty();
    const FanyImeIpc::StickerPanelKeyRoute route = FanyImeIpc::RouteStickerPanelKey(
        keycode, wch, Global::ModifiersDown, g_panel.active, candidateVisible, composing);
    if (route.key == FanyImeIpc::StickerPanelKey::None)
        return false;

    switch (route.key)
    {
    case FanyImeIpc::StickerPanelKey::SelectDigit:
        if (PageStart() + static_cast<size_t>(route.digit - 1) >= g_panel.items.size())
            return true; // 这一页没有这一张，吃掉但不做事
        CommitStickerPanelItem(route.digit - 1);
        return true;
    case FanyImeIpc::StickerPanelKey::PreviousPage:
        g_panel.page = FanyImeIpc::ClampStickerPanelPage(g_panel.page - 1, PageCount());
        g_panel.selected = -1;
        break;
    case FanyImeIpc::StickerPanelKey::NextPage:
        g_panel.page = FanyImeIpc::ClampStickerPanelPage(g_panel.page + 1, PageCount());
        g_panel.selected = -1;
        break;
    case FanyImeIpc::StickerPanelKey::NextTab:
        g_panel.tab = FanyImeIpc::NextStickerPanelTab(g_panel.tab);
        g_panel.page = 0;
        g_panel.selected = -1;
        LoadPanelItems();
        break;
    case FanyImeIpc::StickerPanelKey::Close:
        CloseStickerPanel();
        return true;
    case FanyImeIpc::StickerPanelKey::SearchChar:
        g_panel.tab = 0;
        g_panel.search.push_back(route.character);
        g_panel.page = 0;
        g_panel.selected = -1;
        LoadPanelItems();
        break;
    case FanyImeIpc::StickerPanelKey::SearchBackspace:
        if (g_panel.search.empty())
            return false; // 没有搜索词：这颗 Backspace 照旧删组合里的一个字母
        g_panel.search.pop_back();
        g_panel.page = 0;
        g_panel.selected = -1;
        LoadPanelItems();
        break;
    default:
        return false;
    }
    PushPanelView();
    return true;
}

// 右键菜单的两个动作。菜单本身由 StickerPanelPresenter 以 Direct2D popup 弹出；
// 点中后由面板窗口过程把本页第几张转回来，这里改库并刷新面板。
void BlockStickerPanelItem(int index)
{
    stickers::Sticker sticker;
    if (!ResolvePanelSticker(index, sticker))
        return;
    (void)stickers::StickerLibrary::Shared().Block(g_panel.term, sticker.id);
    LoadPanelItems();
    PushPanelView();
}

void ToggleStickerPanelFavorite(int index)
{
    stickers::Sticker sticker;
    if (!ResolvePanelSticker(index, sticker))
        return;
    (void)stickers::StickerLibrary::Shared().SetFavorite(sticker.id, !sticker.favorite);
    LoadPanelItems();
    PushPanelView();
}
} // namespace FanyNamedPipe
