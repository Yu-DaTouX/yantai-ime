#include "stickers/sticker_paste_tsf.h"

#include "ipc/ipc.h"
#include "stickers/sticker_paste.h"

namespace stickers
{
bool PasteSticker(const std::filesystem::path &image, bool restore_clipboard, int max_pixels)
{
    // 先备份再写入。备份失败（剪贴板被别的进程长时间占着）不影响上屏：只是之后没有东西可恢复，
    // 用户的旧剪贴板内容会丢，这比粘贴不出图片好接受。
    ClipboardSnapshot snapshot;
    if (restore_clipboard)
        CaptureClipboard(snapshot);

    DWORD written_sequence = 0;
    if (!WriteStickerImage(image, written_sequence, max_pixels))
        return false;
    // 这张图是用户刚选的表情，记进本进程的剪贴板历史没有意义。
    IgnoreSequenceInClipboardHistory(written_sequence);

    // 通知活动 TSF 客户端执行 Ctrl+V。旧 DLL 在 MaxKnown 处丢掉这一帧，什么也不会粘贴；那时剪贴板里
    // 已经是这张图，用户自己按 Ctrl+V 仍然可用，所以发送失败不算这次上屏失败。
    SendToTsfWorkerThreadViaNamedpipe(Global::DataFromServerMsgTypeToTsfWorkerThread::PasteClipboard, L"");

    if (restore_clipboard)
        ScheduleClipboardRestore(std::move(snapshot), written_sequence);
    return true;
}
} // namespace stickers
