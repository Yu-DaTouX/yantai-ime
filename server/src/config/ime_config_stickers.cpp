// 表情包配置：总开关、候选窗角标、上屏后恢复剪贴板，以及面板快捷键。
#include "config/ime_config_internal.h"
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

const std::string &GetConfiguredStickerPanelBinding()
{
    return g_sticker_panel_binding;
}
