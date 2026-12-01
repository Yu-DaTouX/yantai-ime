// 表情包配置：总开关、上屏后恢复剪贴板、铸币大头模式、自动打标签接口，以及面板 / 快速回复快捷键。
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

bool GetConfiguredStickerBigHeadMode()
{
    return g_sticker_big_head_mode;
}

bool SetConfiguredStickerBigHeadMode(bool enabled)
{
    if (!WriteConfiguredValue("stickers", "big_head_mode", enabled ? "true" : "false"))
        return false;
    g_sticker_big_head_mode = enabled;
    return true;
}

const std::string &GetConfiguredStickerAutoTagEndpoint()
{
    return g_sticker_auto_tag_endpoint;
}

bool SetConfiguredStickerAutoTagEndpoint(const std::string &endpoint)
{
    if (!WriteConfiguredValue("stickers", "auto_tag_endpoint", EscapeTomlBasicString(endpoint)))
        return false;
    g_sticker_auto_tag_endpoint = endpoint;
    return true;
}

const std::string &GetConfiguredStickerAutoTagModel()
{
    return g_sticker_auto_tag_model;
}

bool SetConfiguredStickerAutoTagModel(const std::string &model)
{
    if (!WriteConfiguredValue("stickers", "auto_tag_model", EscapeTomlBasicString(model)))
        return false;
    g_sticker_auto_tag_model = model;
    return true;
}

// 表情面板与快速回复快捷键是 engine 契约 InputStateShortcuts 里的两项（Action::StickerPanel /
// Action::StickerQuickSend），读写、校验与下发给 TSF 都走通用路径；这里只是按名字取它们，
// 方便表情代码不必关心下标。
namespace
{
std::size_t StickerShortcutIndex(FanyImeInputStateShortcuts::Action action)
{
    using namespace FanyImeInputStateShortcuts;
    for (std::size_t i = 0; i < Definitions.size(); ++i)
        if (Definitions[i].action == action)
            return i;
    return Definitions.size();
}
} // namespace

const std::string &GetConfiguredStickerPanelBinding()
{
    return GetConfiguredInputStateShortcuts()[StickerShortcutIndex(FanyImeInputStateShortcuts::Action::StickerPanel)];
}

bool SetConfiguredStickerPanelBinding(const std::string &binding)
{
    return SetConfiguredInputStateShortcut(StickerShortcutIndex(FanyImeInputStateShortcuts::Action::StickerPanel),
                                           binding);
}

const std::string &GetConfiguredStickerQuickSendBinding()
{
    return GetConfiguredInputStateShortcuts()[StickerShortcutIndex(
        FanyImeInputStateShortcuts::Action::StickerQuickSend)];
}

bool SetConfiguredStickerQuickSendBinding(const std::string &binding)
{
    return SetConfiguredInputStateShortcut(StickerShortcutIndex(FanyImeInputStateShortcuts::Action::StickerQuickSend),
                                           binding);
}
