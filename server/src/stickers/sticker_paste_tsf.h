#pragma once

// 表情上屏的通知一半：剪贴板写好后让活动 TSF 客户端在宿主里发 Ctrl+V。剪贴板本身在
// sticker_paste.h，这里只依赖 IPC，单独一个文件是为了让剪贴板测试不必链接整条管道。
#include <filesystem>

namespace stickers
{
// 把图片写进剪贴板，然后请活动 TSF 客户端执行粘贴。restore_clipboard 为真时约 500 ms 后恢复原剪贴板；
// 为假时图片留在剪贴板里（宿主不支持粘贴图片的场景，用户可以自己 Ctrl+V）。max_pixels 是上屏的最长边
// 像素上限，<= 0 按原图写（铸币大头模式），见 sticker_paste.h 的 kStickerPasteMaxDip。
//
// 必须在 Server 的窗口线程上调用：OpenClipboard 绑定调用线程，延迟恢复也要回到同一个消息循环。
bool PasteSticker(const std::filesystem::path &image, bool restore_clipboard, int max_pixels);
} // namespace stickers
