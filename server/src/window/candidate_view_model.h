#pragma once

#include <string>
#include <utility>
#include <vector>

#include "engine/core/word_item.h"

// Built once on the candidate worker. Renderers only adapt this presentation data;
// they do not query dictionaries or decide which source gets a badge.
struct CandidateViewItem
{
    std::string text;
    std::string annotation;
    // 来源/状态徽标（☁️/🤖、固定排位 📎）。纯展示字段：D2D 候选窗把 text+badge 拼起来画。
    // page_words 与上屏内容不含徽标。
    std::string badge;
    bool fixed_position = false;
    // 这个候选的中译英释义原文（只有中→英方向才填）；候选窗的英文行和 Ctrl+Enter 都从这里取。
    // 放在 fixed_position 之后：已有的 5 字段聚合初始化（测试里的 CandidateViewItem{...}）保持不变。
    std::string english_gloss;
    // 覆盖表标了「-」：这个词高亮时不显示英文行。
    bool english_hidden = false;
    // 英文词义清单页上这一项的词性（"n." / "adj."），右对齐小号灰字，不上屏。
    std::string english_pos;
};

// 模糊音查询的 pinyin 保留用户实际匹配码；规范全拼只在 canonical_pinyin。
// 旧数据缺规范字段时才回退，绝不能拿匹配码当纠正提示。
inline const std::string &FuzzyPinyinDisplayReading(const WordItem &item)
{
    return item.canonical_pinyin.empty() ? item.pinyin : item.canonical_pinyin;
}

// 模糊音候选逐字对比原始读音与实际读音，只在读音变化的字后反显规范音节。原始输入仍由
// 预编辑区保留；每页只给首个能标出差异的模糊音候选加提示。提示只是展示，不进入上屏文本。
inline bool ApplyFuzzyPinyinHint(CandidateViewItem &view, bool show, const std::vector<std::string> &typed,
                                 const std::vector<std::string> &actual)
{
    if (!show || typed.size() < actual.size() || actual.empty())
        return false;

    std::vector<std::pair<std::size_t, std::size_t>> characters;
    std::size_t begin = 0;
    while (begin < view.text.size())
    {
        std::size_t end = begin + 1;
        while (end < view.text.size() && (static_cast<unsigned char>(view.text[end]) & 0xC0) == 0x80)
            ++end;
        characters.emplace_back(begin, end);
        begin = end;
    }
    if (characters.size() != actual.size())
        return false;

    std::string annotated;
    annotated.reserve(view.text.size() + actual.size() * 5);
    bool changed = false;
    for (std::size_t i = 0; i < actual.size(); ++i)
    {
        const auto &[start, end] = characters[i];
        annotated.append(view.text, start, end - start);
        if (typed[i] != actual[i])
        {
            annotated += "(" + actual[i] + ")";
            changed = true;
        }
    }
    if (changed)
        view.text = std::move(annotated);
    return changed;
}

inline std::string EscapeCandidateViewHtml(const std::string &text)
{
    std::string result;
    for (char ch : text)
    {
        switch (ch)
        {
        case '&':
            result += "&amp;";
            break;
        case '<':
            result += "&lt;";
            break;
        case '>':
            result += "&gt;";
            break;
        case '"':
            result += "&quot;";
            break;
        default:
            result += ch;
            break;
        }
    }
    return result;
}

// 固定排位的词条补固定徽标：D2D 候选窗原本不显示任何固定标记。复用 badge 的既有展示
// 路径而非新增字段——D2D 拼 text+badge，CandidateViewHtml 生成的候选串同样带上它。
// show/style 由调用方从配置求值后传入：本头是纯展示层，不读配置。样式默认 📎 而非 📌——
// 实心红钉在蓝底词条上像贴了张贴纸，回形针同样是「固定」语义但安静得多。
// 未列出的样式不加徽标，与配置层白名单同宽，手改 TOML 写错也不会渲染出畸形标记。
inline void ApplyFixedPositionBadge(CandidateViewItem &view, bool show, const std::string &style)
{
    if (!view.fixed_position || !show)
        return;
    if (style == "pushpin")
        view.badge += " \xF0\x9F\x93\x8C"; // 📌
    else if (style == "dot")
        view.badge += " \xC2\xB7"; // ·
    else if (style == "paperclip")
        view.badge += " \xF0\x9F\x93\x8E"; // 📎
}

// 候选窗角标「表情 N」：当前输入命中表情时提示可以按快捷键打开面板。只做展示计算，
// 两个开关与命中数由调用方求值后传进来；关掉任一开关或没有命中时返回 0（不显示）。
inline int StickerCandidateHintCount(bool stickers_enabled, bool hint_enabled, int count)
{
    return stickers_enabled && hint_enabled && count > 0 ? count : 0;
}

inline std::wstring StickerCandidateHintText(int count)
{
    return count > 0 ? L"表情 " + std::to_wstring(count) : std::wstring{};
}

inline std::string CandidateViewHtml(const CandidateViewItem &item)
{
    std::string html = EscapeCandidateViewHtml(item.text + item.annotation + item.badge);
    if (item.fixed_position)
        html = "<span style=\"color:#379AD3\">" + html + "</span>";
    return html;
}

// Identity of a rendered page, used to drop duplicate repaints. Items keep raw commas, so a ',' join cannot tell
// ["a,b", "c"] from ["a", "b,c"]; length-prefix each item instead.
inline std::string CandidatePageSignature(const std::vector<CandidateViewItem> &views)
{
    std::string signature;
    for (const CandidateViewItem &view : views)
    {
        const std::string html = CandidateViewHtml(view);
        signature += std::to_string(html.size());
        signature += ':';
        signature += html;
    }
    return signature;
}

struct CandidateFramePageState
{
    int selected_index = 0;
    int page_index = 0;
    bool has_previous_page = false;
    bool has_next_page = false;
};

inline std::wstring CandidateFrameSignature(const std::wstring &preedit, const std::vector<CandidateViewItem> &views,
                                            int caretX, int caretY, const CandidateFramePageState &pageState)
{
    const std::string candidateSignature = CandidatePageSignature(views);
    std::wstring signature = std::to_wstring(preedit.size()) + L":" + preedit;
    signature += L'|';
    signature += std::to_wstring(candidateSignature.size());
    signature += L':';
    // Preserve each signature byte as one wchar_t value.
    // This identity key compares bytes. It does not decode UTF-8 text.
    for (unsigned char byte : candidateSignature)
    {
        signature += static_cast<wchar_t>(byte);
    }
    signature += L'|';
    signature += std::to_wstring(caretX) + L"," + std::to_wstring(caretY);
    signature += L'|';
    signature += std::to_wstring(pageState.selected_index) + L"," + std::to_wstring(pageState.page_index);
    signature += L',';
    signature += pageState.has_previous_page ? L'1' : L'0';
    signature += L',';
    signature += pageState.has_next_page ? L'1' : L'0';
    return signature;
}
