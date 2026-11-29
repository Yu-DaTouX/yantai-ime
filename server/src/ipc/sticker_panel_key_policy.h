#pragma once

// 表情面板的按键路由与匹配词提取。纯函数：不读配置、不碰窗口、不查库，测试直接调用。
// TSF 侧的同一套吃键判断见 windows/src/Key/KeyRoutingPolicy.h（IsStickerPanelKey），两边改必须一起改。

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>
#include "engine/contracts/key_chord.h"

namespace FanyImeIpc
{
// 面板上的一颗键最后做什么。None 表示不归面板，照常走候选/组合的普通处理。
enum class StickerPanelKey
{
    None,
    SelectDigit,     // 1–8 选中本页对应的图
    PreviousPage,    // ← / PageUp
    NextPage,        // → / PageDown
    NextGroup,       // Tab 切分组：全部 → 收藏 → 各个包
    PreviousGroup,   // Shift+Tab 反向切分组
    Close,           // Esc
    SearchChar,      // 字母：进入面板内搜索并追加一个字
    SearchBackspace, // 回退搜索词；搜索词已经为空时不再吃这颗键
};

struct StickerPanelKeyRoute
{
    StickerPanelKey key = StickerPanelKey::None;
    int digit = 0;      // SelectDigit 时是 1–8
    char character = 0; // SearchChar 时是要追加的小写字母
};

// 虚拟键码照抄 Windows.h，本头文件保持不依赖它（测试在非 Windows 侧也能编）。
namespace sticker_panel_keys
{
constexpr unsigned kBack = 0x08;
constexpr unsigned kTab = 0x09;
constexpr unsigned kEscape = 0x1B;
constexpr unsigned kPageUp = 0x21;
constexpr unsigned kPageDown = 0x22;
constexpr unsigned kLeft = 0x25;
constexpr unsigned kRight = 0x27;
} // namespace sticker_panel_keys

// panel_open：面板已经打开。candidate_visible：候选窗还显示着（面板只在有候选时存在）。
// composing：还有组合没上屏。面板没开、或者既没有候选也没有组合时不路由任何键——这颗键属于宿主程序。
inline StickerPanelKeyRoute RouteStickerPanelKey(unsigned keycode, wchar_t wch, unsigned modifiers, bool panel_open,
                                                 bool candidate_visible, bool composing)
{
    StickerPanelKeyRoute route;
    if (!panel_open || (!candidate_visible && !composing))
        return route;
    // 带 Ctrl / Alt / Win 的组合键归宿主程序；Shift 允许（字母大小写不影响搜索）。
    if ((modifiers & (FanyImeKeyChord::Control | FanyImeKeyChord::Alt | FanyImeKeyChord::Win)) != 0)
        return route;

    using namespace sticker_panel_keys;
    switch (keycode)
    {
    case kLeft:
    case kPageUp:
        route.key = StickerPanelKey::PreviousPage;
        return route;
    case kRight:
    case kPageDown:
        route.key = StickerPanelKey::NextPage;
        return route;
    case kTab:
        // Shift+Tab 反向切分组（与很多列表/表单的习惯一致）。
        route.key =
            (modifiers & FanyImeKeyChord::Shift) != 0 ? StickerPanelKey::PreviousGroup : StickerPanelKey::NextGroup;
        return route;
    case kEscape:
        route.key = StickerPanelKey::Close;
        return route;
    case kBack:
        route.key = StickerPanelKey::SearchBackspace;
        return route;
    default:
        break;
    }
    if (keycode >= '1' && keycode <= '8')
    {
        route.key = StickerPanelKey::SelectDigit;
        route.digit = static_cast<int>(keycode - '0');
        return route;
    }
    char character = 0;
    if (keycode >= 'A' && keycode <= 'Z')
        character = static_cast<char>('a' + (keycode - 'A'));
    else if (wch >= L'a' && wch <= L'z')
        character = static_cast<char>(wch);
    if (character != 0)
    {
        route.key = StickerPanelKey::SearchChar;
        route.character = character;
    }
    return route;
}

namespace sticker_panel_term_detail
{
// UTF-8 里一个字符的长度；坏字节按 1 处理，不吞掉后面的内容。
inline size_t Utf8CharLength(unsigned char lead)
{
    if (lead < 0x80)
        return 1;
    if ((lead >> 5) == 0x6)
        return 2;
    if ((lead >> 4) == 0xE)
        return 3;
    if ((lead >> 3) == 0x1E)
        return 4;
    return 1;
}

// 分隔符：空白、ASCII 标点，以及设计稿里「我的呢？」那种句末标点。中文标点按 UTF-8 序列比较。
inline bool IsSeparator(std::string_view piece)
{
    if (piece.size() == 1)
    {
        const char ch = piece[0];
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == ',' || ch == '.' || ch == '!' ||
               ch == '?' || ch == ';' || ch == ':' || ch == '"' || ch == '\'' || ch == '-' || ch == '/' || ch == '\\' ||
               ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == '<' || ch == '>' || ch == '~' || ch == '|';
    }
    static constexpr std::string_view kSeparators[] = {
        "\xEF\xBC\x8C", // ，
        "\xE3\x80\x82", // 。
        "\xEF\xBC\x81", // ！
        "\xEF\xBC\x9F", // ？
        "\xE3\x80\x81", // 、
        "\xEF\xBC\x9B", // ；
        "\xEF\xBC\x9A", // ：
        "\xE3\x80\x8C", // 「
        "\xE3\x80\x8D", // 」
        "\xEF\xBC\x88", // （
        "\xEF\xBC\x89", // ）
        "\xE2\x80\xA6", // …
        "\xEF\xBD\x9E", // ～
    };
    for (const auto separator : kSeparators)
        if (piece == separator)
            return true;
    return false;
}
} // namespace sticker_panel_term_detail

// 打字联想的匹配词：首选候选的最后一个词（设计稿第 5 节）。按空白与中英文标点切分，取最后一段；
// 只有一段时就是整串。切完什么都没有（整串都标点）时返回整串。
inline std::string StickerMatchTerm(std::string_view text)
{
    using namespace sticker_panel_term_detail;
    std::vector<std::string> pieces;
    std::string current;
    size_t index = 0;
    while (index < text.size())
    {
        const size_t length = (std::min)(Utf8CharLength(static_cast<unsigned char>(text[index])), text.size() - index);
        const std::string_view piece = text.substr(index, length);
        if (IsSeparator(piece))
        {
            if (!current.empty())
            {
                pieces.push_back(current);
                current.clear();
            }
        }
        else
        {
            current.append(piece);
        }
        index += length;
    }
    if (!current.empty())
        pieces.push_back(current);
    return pieces.empty() ? std::string(text) : pieces.back();
}

// 面板上一个分组页最多显示几张图（编号 1–8）。
inline constexpr size_t kStickerPanelPageSize = 8;

// 分组顺序：全部 → 收藏 → 各个包（按包的 sort），到头绕回。
inline int NextStickerPanelGroup(int group, int group_count)
{
    if (group_count <= 0)
        return 0;
    const int current = group < 0 ? 0 : group % group_count;
    return (current + 1) % group_count;
}

inline int PreviousStickerPanelGroup(int group, int group_count)
{
    if (group_count <= 0)
        return 0;
    const int current = group < 0 ? 0 : group % group_count;
    return (current + group_count - 1) % group_count;
}

// 页码夹在 [0, page_count-1]；空结果时页码为 0。
inline int ClampStickerPanelPage(int page, int page_count)
{
    if (page_count <= 0)
        return 0;
    if (page < 0)
        return 0;
    return page >= page_count ? page_count - 1 : page;
}
} // namespace FanyImeIpc
