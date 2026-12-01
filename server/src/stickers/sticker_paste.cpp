#include "stickers/sticker_paste.h"

#include "clipboard/clipboard_history.h"
#include "defines/globals.h"

#include <objidl.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace stickers
{
namespace
{
// 这些格式的剪贴板数据是 GDI/图元句柄，不是 HGLOBAL 内存块，GlobalLock 读不出东西，备份时跳过。
bool IsHandleBackedFormat(UINT format)
{
    switch (format)
    {
    case CF_BITMAP:
    case CF_PALETTE:
    case CF_METAFILEPICT:
    case CF_ENHMETAFILE:
    case CF_OWNERDISPLAY:
        return true;
    default:
        return false;
    }
}

bool OpenClipboardWithRetry(HWND owner)
{
    for (int attempt = 0; attempt < kOpenClipboardAttempts; ++attempt)
    {
        if (OpenClipboard(owner))
            return true;
        Sleep(5);
    }
    return false;
}

void *GlobalLockBytes(HANDLE data, SIZE_T &size)
{
    size = GlobalSize(data);
    if (size == 0)
        return nullptr;
    return GlobalLock(data);
}

bool SetClipboardBytes(UINT format, const void *bytes, SIZE_T size)
{
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (memory == nullptr)
        return false;
    void *destination = GlobalLock(memory);
    if (destination == nullptr)
    {
        GlobalFree(memory);
        return false;
    }
    std::memcpy(destination, bytes, size);
    GlobalUnlock(memory);
    if (SetClipboardData(format, memory) == nullptr)
    {
        // 失败时所有权仍在本进程，必须自己释放，否则每次粘贴都漏一块。
        GlobalFree(memory);
        return false;
    }
    return true;
}

// CF_HDROP 的载荷：DROPFILES 头 + 路径 + 两个 '\0'。
std::vector<std::uint8_t> BuildDropFiles(const std::filesystem::path &image)
{
    const std::wstring path = image.wstring();
    const SIZE_T headerSize = sizeof(DROPFILES);
    const SIZE_T textBytes = (path.size() + 2) * sizeof(wchar_t);
    std::vector<std::uint8_t> payload(headerSize + textBytes, 0);
    DROPFILES dropFiles = {};
    dropFiles.pFiles = headerSize;
    dropFiles.fWide = TRUE;
    std::memcpy(payload.data(), &dropFiles, headerSize);
    std::memcpy(payload.data() + headerSize, path.c_str(), path.size() * sizeof(wchar_t));
    return payload;
}

// 从 BGRA 像素拼 CF_DIBV5：DIB 是底到顶存行，标题里的高度为正、像素按最后一行在前。
std::vector<std::uint8_t> BuildDibV5(const std::vector<std::uint8_t> &bgra, UINT width, UINT height)
{
    BITMAPV5HEADER header = {};
    header.bV5Size = sizeof(BITMAPV5HEADER);
    header.bV5Width = static_cast<LONG>(width);
    header.bV5Height = static_cast<LONG>(height);
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00FF0000u;
    header.bV5GreenMask = 0x0000FF00u;
    header.bV5BlueMask = 0x000000FFu;
    header.bV5AlphaMask = 0xFF000000u;
    header.bV5CSType = LCS_WINDOWS_COLOR_SPACE;
    header.bV5Intent = LCS_GM_IMAGES;

    const SIZE_T stride = static_cast<SIZE_T>(width) * 4;
    std::vector<std::uint8_t> dib(sizeof(BITMAPV5HEADER) + stride * height);
    std::memcpy(dib.data(), &header, sizeof(header));
    for (UINT row = 0; row < height; ++row)
    {
        const std::uint8_t *source = bgra.data() + static_cast<SIZE_T>(height - 1 - row) * stride;
        std::memcpy(dib.data() + sizeof(BITMAPV5HEADER) + static_cast<SIZE_T>(row) * stride, source, stride);
    }
    return dib;
}

bool ReadWholeFile(const std::filesystem::path &path, std::vector<std::uint8_t> &bytes)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < 64 * 1024 * 1024;
    if (ok)
    {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) && read == bytes.size();
    }
    CloseHandle(file);
    return ok;
}

bool EndsWithPng(const std::filesystem::path &path)
{
    std::wstring extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t ch) { return static_cast<wchar_t>(towlower(ch)); });
    return extension == L".png";
}

// 用 WIC 解码出 32 位 BGRA 像素，GitHub 的 JPEG/GIF/WebP 源都走这里。
// max_pixels 是长边像素上限（<= 0 不缩）；动图不缩，缩了只剩首帧会丢动画。
// 真的缩过时把 scaled 置为 true，调用方据此决定 PNG 和 CF_HDROP 怎么走。
bool DecodeToBgra(const std::filesystem::path &path, std::vector<std::uint8_t> &bgra, UINT &width, UINT &height,
                  int max_pixels, bool &scaled)
{
    scaled = false;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.GetAddressOf()))))
        return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                                  decoder.GetAddressOf())))
        return false;
    UINT frames = 0;
    if (FAILED(decoder->GetFrameCount(&frames)))
        return false;
    if (frames > 1)
        max_pixels = 0;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.GetAddressOf())))
        return false;
    UINT frameWidth = 0;
    UINT frameHeight = 0;
    if (FAILED(frame->GetSize(&frameWidth, &frameHeight)) || frameWidth == 0 || frameHeight == 0)
        return false;

    const UINT longest = (std::max)(frameWidth, frameHeight);
    const bool needs_scale = max_pixels > 0 && longest > static_cast<UINT>(max_pixels);
    // 缩放时按预乘 alpha 解：直接插值非预乘的 32bppBGRA 会把透明像素里的黑色一起混进边缘，
    // 缩小后线条发灰、发脏。缩完再转回非预乘给 PNG / DIB。
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(converter.GetAddressOf())) ||
        FAILED(converter->Initialize(frame.Get(),
                                     needs_scale ? GUID_WICPixelFormat32bppPBGRA : GUID_WICPixelFormat32bppBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    ComPtr<IWICBitmapSource> source = converter;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> straight;
    if (needs_scale)
    {
        const double ratio = static_cast<double>(max_pixels) / static_cast<double>(longest);
        const UINT targetWidth = (std::max)(1u, static_cast<UINT>(std::lround(frameWidth * ratio)));
        const UINT targetHeight = (std::max)(1u, static_cast<UINT>(std::lround(frameHeight * ratio)));
        if (FAILED(factory->CreateBitmapScaler(scaler.GetAddressOf())) ||
            FAILED(scaler->Initialize(converter.Get(), targetWidth, targetHeight, WICBitmapInterpolationModeFant)))
            return false;
        if (FAILED(factory->CreateFormatConverter(straight.GetAddressOf())) ||
            FAILED(straight->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr,
                                        0.0, WICBitmapPaletteTypeCustom)))
            return false;
        source = straight;
        frameWidth = targetWidth;
        frameHeight = targetHeight;
        scaled = true;
    }

    const SIZE_T stride = static_cast<SIZE_T>(frameWidth) * 4;
    bgra.resize(stride * frameHeight);
    if (FAILED(source->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(bgra.size()), bgra.data())))
        return false;
    width = frameWidth;
    height = frameHeight;
    return true;
}

// BGRA 像素编码成 PNG 字节（非 PNG 源、以及缩放过的图都走这里）。
bool EncodePngBytes(const std::vector<std::uint8_t> &bgra, UINT width, UINT height, std::vector<std::uint8_t> &png)
{
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.GetAddressOf()))))
        return false;
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf())))
        return false;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf())) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)))
        return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(width, height)))
        return false;
    // SetPixelFormat 是 in/out：编码器会把实际用的格式写回来。传 &GUID_WICPixelFormat32bppBGRA
    // （只读数据）会在写回时访问违例，所以必须过一份自己的变量。
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&format)) || IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA) == FALSE)
        return false;
    const UINT stride = width * 4;
    if (FAILED(frame->WritePixels(height, stride, static_cast<UINT>(bgra.size()), const_cast<BYTE *>(bgra.data()))))
        return false;
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit()))
        return false;

    HGLOBAL memory = nullptr;
    if (FAILED(GetHGlobalFromStream(stream.Get(), &memory)) || memory == nullptr)
        return false;
    const SIZE_T size = GlobalSize(memory);
    const void *bytes = GlobalLock(memory);
    if (bytes == nullptr || size == 0)
    {
        GlobalUnlock(memory);
        return false;
    }
    png.assign(static_cast<const std::uint8_t *>(bytes), static_cast<const std::uint8_t *>(bytes) + size);
    GlobalUnlock(memory);
    return true;
}

// 交给剪贴板的 PNG 字节：PNG 源直接读文件，省一次重编码，字节也与原文件逐位相同。
bool BuildPngBytes(const std::filesystem::path &path, const std::vector<std::uint8_t> &bgra, UINT width, UINT height,
                   std::vector<std::uint8_t> &png)
{
    return (EndsWithPng(path) && ReadWholeFile(path, png)) || EncodePngBytes(bgra, width, height, png);
}

// 缩小后的图要落成一份临时文件当 CF_HDROP 的载荷：认文件的应用（QQ、微信）拿到的就是缩过的图，
// 而不是包目录里那张原图。文件名取 PNG 字节的摘要，同一张图重复粘贴写到同一个文件，
// 不同的图不会互相覆盖（剪贴板里的旧路径被晚读时也就不会拿到另一张表情）。
std::filesystem::path ScaledPngPath(const std::vector<std::uint8_t> &png)
{
    std::uint64_t hash = 1469598103934665603ull;
    for (const std::uint8_t byte : png)
    {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    // 14（前缀）+ 16（摘要）+ 4（扩展名）+ 结尾，缓冲区要按实际长度开。
    wchar_t name[64] = {};
    swprintf_s(name, L"sticker-paste-%016llx.png", static_cast<unsigned long long>(hash));

    wchar_t buffer[MAX_PATH + 1] = {};
    const DWORD length = GetTempPathW(MAX_PATH, buffer);
    std::error_code error;
    const std::filesystem::path directory = std::filesystem::path(std::wstring(buffer, length)) / L"MetasequoiaIme";
    std::filesystem::create_directories(directory, error);
    return directory / name;
}

bool WriteBytesToFile(const std::filesystem::path &path, const std::vector<std::uint8_t> &bytes)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const bool ok =
        WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    return ok;
}

// 延迟恢复只保存一份：连续粘贴同一张图时后一次覆盖前一次即可，头一次的备份同样有效。
std::mutex g_pending_restore_mutex;
ClipboardSnapshot g_pending_snapshot;
DWORD g_pending_sequence = 0;
bool g_pending_restore = false;

void ClearPendingRestoreLocked()
{
    g_pending_restore = false;
    g_pending_snapshot = {};
    g_pending_sequence = 0;
}
} // namespace

bool CaptureClipboard(ClipboardSnapshot &snapshot)
{
    snapshot = {};
    if (!OpenClipboardWithRetry(::global_hwnd))
        return false;

    std::vector<ClipboardFormatData> formats;
    for (UINT format = EnumClipboardFormats(0); format != 0; format = EnumClipboardFormats(format))
    {
        if (IsHandleBackedFormat(format))
            continue;
        HANDLE data = GetClipboardData(format);
        if (data == nullptr)
            continue; // 延迟渲染（WM_RENDERFORMAT）的格式此刻没有数据可取
        SIZE_T size = 0;
        const void *bytes = GlobalLockBytes(data, size);
        if (bytes == nullptr || size == 0)
        {
            if (bytes)
                GlobalUnlock(data);
            continue;
        }
        ClipboardFormatData entry;
        entry.format = format;
        entry.bytes.assign(static_cast<const std::uint8_t *>(bytes), static_cast<const std::uint8_t *>(bytes) + size);
        GlobalUnlock(data);
        formats.push_back(std::move(entry));
    }
    snapshot.sequence = GetClipboardSequenceNumber();
    snapshot.formats = std::move(formats);
    CloseClipboard();
    return true;
}

bool RestoreClipboard(const ClipboardSnapshot &snapshot, DWORD expected_sequence)
{
    if (snapshot.empty())
        return false;
    if (!OpenClipboardWithRetry(::global_hwnd))
        return false;

    // 剪贴板已经被别人改过：这里的恢复会把那个内容盖掉，宁可不恢复。
    if (GetClipboardSequenceNumber() != expected_sequence)
    {
        CloseClipboard();
        return false;
    }
    if (!EmptyClipboard())
    {
        CloseClipboard();
        return false;
    }
    bool restored = true;
    for (const ClipboardFormatData &entry : snapshot.formats)
    {
        if (!SetClipboardBytes(entry.format, entry.bytes.data(), entry.bytes.size()))
            restored = false;
    }
    CloseClipboard();
    return restored;
}

bool WriteStickerImage(const std::filesystem::path &image, DWORD &written_sequence, int max_pixels)
{
    written_sequence = 0;
    std::error_code error;
    if (!std::filesystem::is_regular_file(image, error))
        return false;

    std::vector<std::uint8_t> bgra;
    UINT width = 0;
    UINT height = 0;
    bool scaled = false;
    if (!DecodeToBgra(image, bgra, width, height, max_pixels, scaled))
        return false;
    std::vector<std::uint8_t> png;
    // 缩过的图必须重编码；CF_HDROP 跟着改成那份临时 PNG，三种格式才是同一张图。
    std::filesystem::path dropped = image;
    if (scaled)
    {
        if (!EncodePngBytes(bgra, width, height, png))
            return false;
        dropped = ScaledPngPath(png);
        if (!WriteBytesToFile(dropped, png))
            dropped.clear(); // 临时文件写不出去：PNG 和 DIB 仍是缩过的，至少能贴，只是认文件的应用拿不到
    }
    else if (!BuildPngBytes(image, bgra, width, height, png))
    {
        return false;
    }

    if (!OpenClipboardWithRetry(::global_hwnd))
        return false;
    if (!EmptyClipboard())
    {
        CloseClipboard();
        return false;
    }

    // 顺序与设计稿一致：文件（GIF 保留动画）、PNG（浏览器/聊天软件认这个）、DIBV5（传统 GDI 应用）。
    bool ok = true;
    if (!dropped.empty())
    {
        const std::vector<std::uint8_t> dropFiles = BuildDropFiles(dropped);
        ok = SetClipboardBytes(CF_HDROP, dropFiles.data(), dropFiles.size()) && ok;
    }
    const UINT pngFormat = RegisterClipboardFormatW(L"PNG");
    if (pngFormat != 0)
        ok = SetClipboardBytes(pngFormat, png.data(), png.size()) && ok;
    const std::vector<std::uint8_t> dib = BuildDibV5(bgra, width, height);
    ok = SetClipboardBytes(CF_DIBV5, dib.data(), dib.size()) && ok;
    // 空载荷的标记格式：Windows 剪贴板历史看到它就不留这次内容。
    const UINT excludeFormat = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    if (excludeFormat != 0)
        SetClipboardBytes(excludeFormat, "", 1);

    CloseClipboard();
    // 序号要关掉剪贴板之后再读：CloseClipboard 会把本次延迟渲染的格式落地，序号随之再涨一次。
    // 之前读到的值恢复时一定对不上，等于永远不会恢复。
    written_sequence = GetClipboardSequenceNumber();
    return ok;
}

void IgnoreSequenceInClipboardHistory(DWORD sequence)
{
    if (sequence != 0)
        ClipboardHistory::IgnoreSequence(sequence);
}

void ScheduleClipboardRestore(ClipboardSnapshot snapshot, DWORD expected_sequence)
{
    if (snapshot.empty() || expected_sequence == 0)
        return;
    const HWND window = ::global_hwnd;
    if (window == nullptr || !IsWindow(window))
        return;
    {
        std::lock_guard<std::mutex> lock(g_pending_restore_mutex);
        g_pending_snapshot = std::move(snapshot);
        g_pending_sequence = expected_sequence;
        g_pending_restore = true;
    }
    SetTimer(window, kClipboardRestoreTimerId, kClipboardRestoreDelayMs, nullptr);
}

void RunPendingClipboardRestore()
{
    ClipboardSnapshot snapshot;
    DWORD expected_sequence = 0;
    {
        std::lock_guard<std::mutex> lock(g_pending_restore_mutex);
        if (!g_pending_restore)
            return;
        snapshot = std::move(g_pending_snapshot);
        expected_sequence = g_pending_sequence;
        ClearPendingRestoreLocked();
    }
    RestoreClipboard(snapshot, expected_sequence);
}
} // namespace stickers
