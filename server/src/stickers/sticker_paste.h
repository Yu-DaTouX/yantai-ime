#pragma once

// 表情上屏的剪贴板一半：把一张图片写进剪贴板（CF_HDROP + PNG + CF_DIBV5），必要时备份并稍后恢复
// 原来的剪贴板。TSF 只能插文本，所以图片要借宿主自己的 Ctrl+V 贴进去；这条链路分两段：
//
//   sticker_paste.cpp      只碰剪贴板。写、备份、恢复都在这里，不依赖 IPC，测试直接链接它。
//   sticker_paste_tsf.cpp  把「已写入」之后的通知发给活动 TSF 客户端，并串起 PasteSticker 的时序。
//
// 剪贴板是窗口站级的共享状态，OpenClipboard 只认可调用线程与窗口的关联：所有写/读/恢复都必须在
// Server 有消息循环的窗口线程上跑。本文件里的函数因此只应被窗口线程调用，延迟恢复也走
// ::global_hwnd 的定时器回到同一个线程（见 ScheduleClipboardRestore）。
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace stickers
{
// 写入剪贴板之后等这么久再恢复原来的内容：宿主处理 Ctrl+V 通常在第一帧内完成，500 ms 足够宽裕，
// 又不至于让用户想自己粘贴时发现剪贴板已经被换回去。
inline constexpr UINT kClipboardRestoreDelayMs = 500;
// 恢复挂在 ::global_hwnd 的 WM_TIMER 上；调用方（server/src/window/ime_windows_candidate.cpp）
// 用这个 id 转交给 RunPendingClipboardRestore。
inline constexpr UINT_PTR kClipboardRestoreTimerId = 18;
// OpenClipboard 被别的进程占着时重试，总共不超过这个次数（每次间隔 5 ms）。
inline constexpr int kOpenClipboardAttempts = 10;

// 写进剪贴板时最长边的上限，单位 DIP：聊天里的表情大约就是这个尺寸，再大就成图片、会把气泡撑开，
// 再小则细节糊成一团（96 DIP 实测看不清）。调用方按当前窗口 DPI 换成像素（见 event_listener_stickers.cpp）。
inline constexpr int kStickerPasteMaxDip = 128;

// 备份里的一种格式：注册格式的编号和它的原始字节。
struct ClipboardFormatData
{
    UINT format = 0;
    std::vector<std::uint8_t> bytes;
};

// 备份下来的整个剪贴板。只收 HGLOBAL 承载的格式：CF_BITMAP / CF_PALETTE / CF_METAFILEPICT /
// CF_ENHMETAFILE 这类返回的是句柄而非内存块，原样复制回去没有意义，跳过即可（丢失的只是那些
// 应用自己也不指望能粘贴回来的旧格式）。
struct ClipboardSnapshot
{
    std::vector<ClipboardFormatData> formats;
    // 备份时的剪贴板序号。恢复前和当前序号比对：不相等说明这中间别人改过剪贴板，
    // 此时恢复等于把别人的内容盖掉，直接放弃。
    DWORD sequence = 0;

    bool empty() const
    {
        return formats.empty();
    }
};

// 备份当前剪贴板的全部可复制格式。OpenClipboard 失败时返回 false，调用方照旧可以写入图片，
// 只是之后没有东西可恢复。
bool CaptureClipboard(ClipboardSnapshot &snapshot);

// 把备份原样写回。expected_sequence 是图片写完之后记下的序号：当前序号对不上就不恢复并返回 false。
bool RestoreClipboard(const ClipboardSnapshot &snapshot, DWORD expected_sequence);

// 把图片写进剪贴板：CF_HDROP（文件路径，GIF 因此保留动画）、注册格式 "PNG"（字节）、CF_DIBV5
// （带 alpha 的 32 位底到顶 DIB），并附上 "ExcludeClipboardContentFromMonitorProcessing"，
// 让 Windows 剪贴板历史不记录这一次。writable_sequence 收到写入完成后的剪贴板序号，恢复时用它
// 判断剪贴板有没有被别人动过。
//
// max_pixels 是上屏的最长边像素上限：<= 0 按原图像素写（铸币大头模式）；否则把图缩到上限以内
// （不放大），三种格式都用缩放后的同一张图 —— CF_HDROP 因此指向一份临时 PNG，否则认文件的应用
// 会拿回原尺寸的原图。动图不缩：重编码成单帧会丢动画，宁可按原文件写。
//
// 源文件不是 PNG 时（JPEG、GIF、WebP…）用 WIC 转码出 PNG 字节和 DIB。
bool WriteStickerImage(const std::filesystem::path &image, DWORD &written_sequence, int max_pixels);

// 安排 kClipboardRestoreDelayMs 之后在窗口线程上恢复 snapshot。图片写入的序号由 expected_sequence
// 带进来，恢复时比对。::global_hwnd 不存在时什么也不做（此时也没有窗口线程可回）。
void ScheduleClipboardRestore(ClipboardSnapshot snapshot, DWORD expected_sequence);

// 由 ::global_hwnd 的 WM_TIMER 调用：有排队的恢复就执行它。
void RunPendingClipboardRestore();

// 让本进程的剪贴板历史跳过这一次写入：传入写入完成后的序号，监听线程遇到同一个序号就不记录。
// Windows 剪贴板历史由 WriteStickerImage 写进去的 ExcludeClipboardContentFromMonitorProcessing
// 标记格式挡住，不需要这一条。
void IgnoreSequenceInClipboardHistory(DWORD sequence);
} // namespace stickers
