// 表情包配置：总开关、候选窗角标、上屏后恢复剪贴板，以及面板快捷键。
#include "config/ime_config_internal.h"
#include "engine/contracts/input_state_shortcuts.h"
#include "engine/contracts/key_chord.h"
#include <string>

using namespace ime_config_detail;

bool GetConfiguredStickersEnabled()
{
    return g_stickers_enabled;
}

bool SetConfiguredStickersEnabled(bool enabled)
{
    if (!WriteConfiguredValue("stickers", "enabled", enabled ? "true" : "false"))
        return false;
    g_stickers_enabled = enabled;
    return true;
}

bool GetConfiguredStickerCandidateHint()
{
    return g_sticker_candidate_hint;
}

bool SetConfiguredStickerCandidateHint(bool enabled)
{
    if (!WriteConfiguredValue("stickers", "candidate_hint", enabled ? "true" : "false"))
        return false;
    g_sticker_candidate_hint = enabled;
    return true;
}

bool GetConfiguredStickerRestoreClipboard()
{
    return g_sticker_restore_clipboard;
}

bool SetConfiguredStickerRestoreClipboard(bool enabled)
{
    if (!WriteConfiguredValue("stickers", "restore_clipboard", enabled ? "true" : "false"))
        return false;
    g_sticker_restore_clipboard = enabled;
    return true;
}

// 表情面板快捷键是 engine 契约 InputStateShortcuts 里的一项（Action::StickerPanel），读写、校验与
// 下发给 TSF 都走通用路径；这里只是按名字取它，方便表情代码不必关心下标。
namespace
{
std::size_t StickerPanelShortcutIndex()
{
    using namespace FanyImeInputStateShortcuts;
    for (std::size_t i = 0; i < Definitions.size(); ++i)
        if (Definitions[i].action == Action::StickerPanel)
            return i;
    return Definitions.size();
}
} // namespace

const std::string &GetConfiguredStickerPanelBinding()
{
    return GetConfiguredInputStateShortcuts()[StickerPanelShortcutIndex()];
}

bool SetConfiguredStickerPanelBinding(const std::string &binding)
{
    return SetConfiguredInputStateShortcut(StickerPanelShortcutIndex(), binding);
}
