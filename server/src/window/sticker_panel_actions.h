#pragma once

// 表情面板的宿主只负责画，用户动作要回到 Server 的任务层处理（与候选窗的鼠标动作同一条约定）。
// 定义在 ipc/event_listener_stickers.cpp，实现在那里读写面板状态与表情库。

#include <windows.h>

namespace FanyNamedPipe
{
// 面板是否打开（候选窗移动时要跟着挪）。
bool IsStickerPanelActive();
// 面板打开时按 1–8：index 从 0 起，对应本页第几张。
void CommitStickerPanelItem(int index);
// 缩略图右键菜单（Direct2D）：面板只负责弹菜单，菜单项回到这里改库。菜单项「这个词别再出这张」
// 与收藏/取消收藏各走一个入口，后台不依赖菜单控件。
// index 从 0 起，对应本页第几张。
void BlockStickerPanelItem(int index);
void ToggleStickerPanelFavorite(int index);
// 分组切换：点击分组栏传分组序号（0 起），Ctrl+滚轮传 ±1。两者都会重建面板内容。
void SwitchStickerPanelGroup(int group);
void StepStickerPanelGroup(int delta);
// 翻页：点击页码两侧的箭头或滚轮传 ±1。8 张一页，翻到底会钳住不绕回。
void StepStickerPanelPage(int delta);
// 候选窗隐藏/关闭时面板一起收起，并通知 TSF 恢复面板键本来的去向。
void CloseStickerPanel();

// 窗口线程（面板与候选窗的窗口过程）不能直接调上面这些：面板状态和候选状态归任务线程，
// 按键也在那里改它们，两边同时动会读写冲突。窗口过程一律经这个入口排队。
enum class StickerPanelUiAction
{
    Commit,
    Block,
    Favorite,
    SwitchGroup,
    StepGroup,
    Page,
    Close,
};
void EnqueueStickerPanelUiAction(StickerPanelUiAction action, int arg = 0);
} // namespace FanyNamedPipe
