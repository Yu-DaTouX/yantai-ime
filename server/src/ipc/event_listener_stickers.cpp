// 表情面板的状态与按键处理：打开/关闭、分组与翻页、面板内搜索、选中上屏、右键菜单。
// 面板本身只负责画（window/sticker_panel_presenter.*），按键归哪边的判定在 ipc/sticker_panel_key_policy.h。
#include "ipc/event_listener_internal.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "config/ime_config.h"
#include "defines/globals.h"
#include "global/globals.h"
#include "ipc.h"
#include "ipc/sticker_panel_key_policy.h"
#include "stickers/sticker_library.h"
#include "stickers/sticker_panel_order.h"
#include "stickers/sticker_paste.h"
#include "stickers/sticker_paste_tsf.h"
#include "engine/core/data_path.h"
#include "utils/common_utils.h"
#include "utils/window_utils.h"
#include "window/sticker_panel_presenter.h"

using namespace event_listener_detail;

namespace
{
// 面板内搜索一次取多少条结果（搜索结果按得分排序，本来就是有限的一小撮）。
constexpr size_t kStickerPanelSearchLimit = 512;
// 「相关度」「最近使用」这两路只影响前几页的顺序，取够八页就够用；后面的页全是「其余」。
constexpr size_t kStickerPanelHeadLimit = 64;
// 「其余」一次往后取多少张。库有几千上万张时，面板只按页取自己要看的那一段，
// 不把整库复制一遍——否则开关一次面板就要拷几万张图记录，翻页会卡。
constexpr size_t kStickerPanelRestChunk = 64;

struct StickerPanelState
{
    bool active = false;
    int group = 0; // 0 全部 / 1 收藏 / 2 起是已启用包里的序号（按包的 sort）
    int page = 0;
    int selected = -1; // 本页第几张（0 起），-1 表示没有高亮
    std::string search;
    std::string term;
    std::vector<stickers::PackCover> packs; // 已启用的包，按 sort
    // items 只装浏览过的这一部分：「相关度」「最近使用」的头部 + 按页往后取的「其余」。
    std::vector<stickers::ScoredSticker> items;
    std::unordered_set<int64_t> seen_ids;    // 已装进 items 的图，取「其余」时去重用
    std::unordered_set<int64_t> blocked_ids; // 当前词下被「别再出这张」挡掉的图
    size_t next_rest_offset = 0;             // 「其余」下一次从库里哪个位置往后取
    size_t total = 0;                        // 当前分组一共多少张（含还没加载的），页码按它算
};

StickerPanelState g_panel;

// 上屏尺寸上限（像素）：铸币大头模式按原图像素，否则缩到表情大小，再按目标窗口的 DPI 换算。
// 0 表示不缩。
int StickerPasteMaxPixels()
{
    if (GetConfiguredStickerBigHeadMode())
        return 0;
    const FLOAT scale = GetForegroundWindowScale();
    return static_cast<int>(std::lround(static_cast<FLOAT>(stickers::kStickerPasteMaxDip) * scale));
}

// 分组栏的格数：全部、收藏，再加每个已启用的包。
int GroupCount()
{
    return 2 + static_cast<int>(g_panel.packs.size());
}

int PageCount()
{
    const size_t pageSize = FanyImeIpc::kStickerPanelPageSize;
    // 还没加载的页也要算进去：total 是库里当前分组的实际张数。
    const size_t count = (std::max)(g_panel.items.size(), g_panel.total);
    return count == 0 ? 0 : static_cast<int>((count + pageSize - 1) / pageSize);
}

// 当前页的第一张在 items 里的下标。
size_t PageStart()
{
    return static_cast<size_t>(g_panel.page) * FanyImeIpc::kStickerPanelPageSize;
}

// 当前分组对应的范围；全部分组两个字段都不限。
stickers::StickerPanelScope CurrentScope()
{
    stickers::StickerPanelScope scope;
    const int pack_index = g_panel.group - 2;
    if (g_panel.group == 1)
        scope.favorites_only = true;
    else if (pack_index >= 0 && pack_index < static_cast<int>(g_panel.packs.size()))
        scope.pack_id = g_panel.packs[static_cast<size_t>(pack_index)].pack_id;
    return scope;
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

// 重新读分组栏：只显示启用的包；当前分组越界时落回全部。
void LoadPanelGroups()
{
    g_panel.packs.clear();
    for (auto &cover : stickers::StickerLibrary::Shared().PackCovers())
    {
        if (cover.enabled)
            g_panel.packs.push_back(std::move(cover));
    }
    const int count = GroupCount();
    g_panel.group = (std::min)((std::max)(g_panel.group, 0), count - 1);
}

// 把 items 补到当前页够用为止：只从库里取需要的那一段。
void ExtendPanelItems()
{
    if (!g_panel.search.empty())
        return;
    if (g_panel.items.size() >= g_panel.total)
        return;
    const size_t need = (static_cast<size_t>(g_panel.page) + 1) * FanyImeIpc::kStickerPanelPageSize;
    stickers::StickerLibrary &library = stickers::StickerLibrary::Shared();
    const stickers::StickerPanelScope scope = CurrentScope();
    const auto filter =
        scope.favorites_only ? stickers::StickerLibrary::Filter::Favorites : stickers::StickerLibrary::Filter::All;
    while (g_panel.items.size() < need && g_panel.next_rest_offset < g_panel.total)
    {
        std::vector<stickers::Sticker> chunk =
            library.Page(filter, scope.pack_id, g_panel.next_rest_offset, kStickerPanelRestChunk);
        if (chunk.empty())
            break;
        g_panel.next_rest_offset += chunk.size();
        for (auto &sticker : chunk)
        {
            if (g_panel.blocked_ids.count(sticker.id) != 0)
                continue;
            if (!g_panel.seen_ids.insert(sticker.id).second)
                continue;
            stickers::ScoredSticker item;
            item.sticker = std::move(sticker);
            g_panel.items.push_back(std::move(item));
        }
    }
}

// 一页内容：相关度（Query 已按得分排好）→ 最近使用 → 其余，三路都只留当前分组里的图。
// 前两路只取头部，剩下的按页从库里续；面板内搜索时不看匹配词，直接按搜索得分排。
void LoadPanelItems()
{
    g_panel.items.clear();
    g_panel.seen_ids.clear();
    g_panel.next_rest_offset = 0;
    g_panel.total = 0;
    stickers::StickerLibrary &library = stickers::StickerLibrary::Shared();
    const stickers::StickerPanelScope scope = CurrentScope();
    const std::vector<int64_t> blocked_ids = library.BlockedForTerm(g_panel.term);
    g_panel.blocked_ids = std::unordered_set<int64_t>(blocked_ids.begin(), blocked_ids.end());
    if (!g_panel.search.empty())
    {
        for (auto &item : library.Search(g_panel.search, kStickerPanelSearchLimit))
        {
            if (!stickers::InStickerPanelScope(scope, item.sticker))
                continue;
            if (g_panel.blocked_ids.count(item.sticker.id) != 0)
                continue;
            if (!g_panel.seen_ids.insert(item.sticker.id).second)
                continue;
            g_panel.items.push_back(std::move(item));
        }
        g_panel.total = g_panel.items.size();
    }
    else
    {
        const std::vector<stickers::ScoredSticker> ranked = library.Query(g_panel.term, kStickerPanelHeadLimit);
        const std::vector<stickers::ScoredSticker> recent = library.Recent(kStickerPanelHeadLimit);
        g_panel.items =
            stickers::OrderStickerPanelItems(ranked, recent, {}, scope, g_panel.blocked_ids, kStickerPanelHeadLimit);
        for (const auto &item : g_panel.items)
            g_panel.seen_ids.insert(item.sticker.id);
        const auto filter =
            scope.favorites_only ? stickers::StickerLibrary::Filter::Favorites : stickers::StickerLibrary::Filter::All;
        g_panel.total = library.Count(filter, scope.pack_id);
    }
    g_panel.page = FanyImeIpc::ClampStickerPanelPage(g_panel.page, PageCount());
    ExtendPanelItems();
}

void PushPanelView()
{
    stickers::StickerPanelView view;
    std::string term = g_panel.term;
    if (!g_panel.search.empty())
        term = g_panel.term + "  搜索：" + g_panel.search;
    view.term = string_to_wstring(term);
    view.group = g_panel.group;
    view.page = g_panel.page + 1;
    view.page_count = (std::max)(1, PageCount());
    view.selected = g_panel.selected;

    // 分组栏：全部、收藏用文字，每个已启用的包用首图。
    stickers::StickerPanelGroup all;
    all.label = L"全部";
    all.name = L"全部";
    view.groups.push_back(std::move(all));
    stickers::StickerPanelGroup favorites;
    favorites.label = L"收藏";
    favorites.name = L"收藏";
    view.groups.push_back(std::move(favorites));
    for (const auto &pack : g_panel.packs)
    {
        stickers::StickerPanelGroup group;
        group.name = string_to_wstring(pack.name);
        group.cover_path = string_to_wstring(pack.cover_path);
        view.groups.push_back(std::move(group));
    }

    if (g_panel.items.empty())
    {
        if (!g_panel.search.empty())
            view.hint = L"没有找到匹配的表情";
        else if (g_panel.group == 1)
            view.hint = L"还没有收藏的表情";
        else if (g_panel.group >= 2)
            view.hint = L"这个包里还没有表情";
        else
            view.hint = L"表情库是空的";
    }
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
                                 GetConfiguredStickerRestoreClipboard(), StickerPasteMaxPixels());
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
                                 GetConfiguredStickerRestoreClipboard(), StickerPasteMaxPixels());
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
    g_panel.group = 0;
    g_panel.page = 0;
    g_panel.selected = -1;
    g_panel.search.clear();
    g_panel.active = true;
    LoadPanelGroups();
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
    case FanyImeIpc::StickerPanelKey::NextGroup:
        g_panel.group = FanyImeIpc::NextStickerPanelGroup(g_panel.group, GroupCount());
        g_panel.page = 0;
        g_panel.selected = -1;
        LoadPanelItems();
        break;
    case FanyImeIpc::StickerPanelKey::PreviousGroup:
        g_panel.group = FanyImeIpc::PreviousStickerPanelGroup(g_panel.group, GroupCount());
        g_panel.page = 0;
        g_panel.selected = -1;
        LoadPanelItems();
        break;
    case FanyImeIpc::StickerPanelKey::Close:
        CloseStickerPanel();
        return true;
    case FanyImeIpc::StickerPanelKey::SearchChar:
        // 搜索是全库的（和原来的「匹配」页签一样），一开始打字就回到「全部」分组。
        g_panel.group = 0;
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
    // 翻到还没加载过的页时才真的去库里取，已经装好的页什么都不做。
    ExtendPanelItems();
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

// ---- 分组切换：点击分组栏、鼠标滚轮都走这里 ------------------------------------------
// 切到第 group 个分组（0 起，越界夹回），换页清空；同一个分组再点一次不重建。
void SwitchStickerPanelGroup(int group)
{
    if (!g_panel.active)
        return;
    const int count = GroupCount();
    if (count <= 0)
        return;
    const int target = (std::min)((std::max)(group, 0), count - 1);
    if (target == g_panel.group)
        return;
    g_panel.group = target;
    g_panel.page = 0;
    g_panel.selected = -1;
    LoadPanelItems();
    PushPanelView();
}

// 滚轮：delta > 0 往左一格，否则往右一格，到头绕回另一端。
void StepStickerPanelGroup(int delta)
{
    if (!g_panel.active || delta == 0)
        return;
    const int count = GroupCount();
    if (count <= 0)
        return;
    SwitchStickerPanelGroup(delta > 0 ? FanyImeIpc::PreviousStickerPanelGroup(g_panel.group, count)
                                      : FanyImeIpc::NextStickerPanelGroup(g_panel.group, count));
}

// 翻页：delta > 0 上一页，否则下一页；到头钳住，不绕回（跟键盘 ←/→ 一致）。
void StepStickerPanelPage(int delta)
{
    if (!g_panel.active || delta == 0)
        return;
    const int page = FanyImeIpc::ClampStickerPanelPage(g_panel.page + (delta > 0 ? -1 : 1), PageCount());
    if (page == g_panel.page)
        return;
    g_panel.page = page;
    g_panel.selected = -1;
    ExtendPanelItems();
    PushPanelView();
}
} // namespace FanyNamedPipe
