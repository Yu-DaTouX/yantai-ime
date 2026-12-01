// 表情上屏的剪贴板一半：写入的三种格式、备份/恢复往返，以及「别人改过剪贴板就不恢复」。
// 注入 Ctrl+V 的那一半（sticker_paste_tsf.cpp / windows 侧）需要真实管道和宿主，无法单测。
#include "stickers/sticker_paste.h"
#include "tests/includes/test_framework.h"
#include "tests/includes/test_utf8_path.h"

#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

bool EnsureCom()
{
    static const HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE;
}

// 剪贴板是窗口站级共享资源。没有交互式窗口站的无人值守环境里 OpenClipboard 会一直失败，
// 那时这些用例没有意义，直接返回而不是把 CI 判成红的。
bool ClipboardAvailable()
{
    if (!EnsureCom())
        return false;
    if (OpenClipboard(nullptr))
    {
        CloseClipboard();
        return true;
    }
    return false;
}

// 活会话里别的进程（聊天软件、正在跑的输入法剪贴板历史）随时可能占着剪贴板，等一会儿再算失败。
bool OpenClipboardRetry()
{
    for (int attempt = 0; attempt < 10; ++attempt)
    {
        if (OpenClipboard(nullptr))
            return true;
        Sleep(5);
    }
    return false;
}

// 造一张 32 位 PNG，上半个像素半透明，用来验证 DIBV5 的 alpha 通道真的传下去了。
void WriteSyntheticPng(const fs::path &path, UINT width, UINT height)
{
    std::vector<std::uint8_t> bgra(static_cast<size_t>(width) * height * 4);
    for (UINT y = 0; y < height; ++y)
    {
        for (UINT x = 0; x < width; ++x)
        {
            std::uint8_t *pixel = &bgra[(static_cast<size_t>(y) * width + x) * 4];
            pixel[0] = 30;  // B
            pixel[1] = 60;  // G
            pixel[2] = 200; // R
            pixel[3] = y < height / 2 ? 255 : 128;
        }
    }

    ComPtr<IWICImagingFactory> factory;
    REQUIRE(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(factory.GetAddressOf()))));
    ComPtr<IWICStream> stream;
    REQUIRE(SUCCEEDED(factory->CreateStream(stream.GetAddressOf())));
    REQUIRE(SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)));
    ComPtr<IWICBitmapEncoder> encoder;
    REQUIRE(SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf())));
    REQUIRE(SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)));
    ComPtr<IWICBitmapFrameEncode> frame;
    REQUIRE(SUCCEEDED(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr)));
    REQUIRE(SUCCEEDED(frame->Initialize(nullptr)));
    REQUIRE(SUCCEEDED(frame->SetSize(width, height)));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    REQUIRE(SUCCEEDED(frame->SetPixelFormat(&format)));
    REQUIRE(SUCCEEDED(frame->WritePixels(height, width * 4, static_cast<UINT>(bgra.size()), bgra.data())));
    REQUIRE(SUCCEEDED(frame->Commit()));
    REQUIRE(SUCCEEDED(encoder->Commit()));
}

std::vector<std::uint8_t> ReadFileBytes(const fs::path &path)
{
    std::vector<std::uint8_t> bytes;
    const auto size = fs::file_size(path);
    bytes.resize(static_cast<size_t>(size));
    FILE *file = _wfopen(path.c_str(), L"rb");
    REQUIRE(file != nullptr);
    const size_t read = fread(bytes.data(), 1, bytes.size(), file);
    fclose(file);
    REQUIRE_EQ(read, bytes.size());
    return bytes;
}

// 一个用例会往真实剪贴板里写东西，开头备份、结束时写回，跑完不留下垃圾。
class ClipboardGuard
{
  public:
    ClipboardGuard()
    {
        stickers::CaptureClipboard(snapshot_);
        valid_ = !snapshot_.empty();
    }
    ~ClipboardGuard()
    {
        if (!valid_)
        {
            // 原来就是空的：把我们写进去的东西清掉。
            if (OpenClipboard(nullptr))
            {
                EmptyClipboard();
                CloseClipboard();
            }
            return;
        }
        // 恢复要求序号匹配，而我们自己的写入已经改过序号，所以直接把备份原样写回。
        if (OpenClipboard(nullptr))
        {
            EmptyClipboard();
            for (const stickers::ClipboardFormatData &entry : snapshot_.formats)
            {
                HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, entry.bytes.size());
                if (memory == nullptr)
                    continue;
                if (void *destination = GlobalLock(memory))
                {
                    memcpy(destination, entry.bytes.data(), entry.bytes.size());
                    GlobalUnlock(memory);
                    if (SetClipboardData(entry.format, memory) == nullptr)
                        GlobalFree(memory);
                }
                else
                {
                    GlobalFree(memory);
                }
            }
            CloseClipboard();
        }
    }

  private:
    stickers::ClipboardSnapshot snapshot_;
    bool valid_ = false;
};

// 读一种格式的全部字节。调用方已经打开了剪贴板。
std::vector<std::uint8_t> ReadFormat(UINT format)
{
    std::vector<std::uint8_t> bytes;
    HANDLE data = GetClipboardData(format);
    if (data == nullptr)
        return bytes;
    const SIZE_T size = GlobalSize(data);
    const void *locked = GlobalLock(data);
    if (locked == nullptr || size == 0)
    {
        if (locked)
            GlobalUnlock(data);
        return bytes;
    }
    bytes.assign(static_cast<const std::uint8_t *>(locked), static_cast<const std::uint8_t *>(locked) + size);
    GlobalUnlock(data);
    return bytes;
}

void SetClipboardTextFor(const std::wstring &text)
{
    REQUIRE(OpenClipboardRetry());
    REQUIRE(EmptyClipboard());
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    REQUIRE(memory != nullptr);
    void *destination = GlobalLock(memory);
    REQUIRE(destination != nullptr);
    memcpy(destination, text.c_str(), bytes);
    GlobalUnlock(memory);
    REQUIRE(SetClipboardData(CF_UNICODETEXT, memory) != nullptr);
    CloseClipboard();
}

std::wstring ReadClipboardText()
{
    std::wstring text;
    if (!OpenClipboardRetry())
        return text;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT))
    {
        if (const wchar_t *locked = static_cast<const wchar_t *>(GlobalLock(data)))
        {
            text = locked;
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return text;
}
} // namespace

TEST_CASE(sticker_paste_writes_file_png_and_dibv5_formats)
{
    if (!ClipboardAvailable())
        return;
    ClipboardGuard guard;

    const fs::path image = test::TempRoot() / "sticker_paste" / "one.png";
    std::error_code error;
    fs::create_directories(image.parent_path(), error);
    WriteSyntheticPng(image, 8, 4);

    DWORD written_sequence = 0;
    // 上限比 8×4 大：这张图不该被放大，也不该换成临时文件——走的就是「不缩」那条路。
    REQUIRE(stickers::WriteStickerImage(image, written_sequence, 64));
    REQUIRE(written_sequence != 0);

    REQUIRE(OpenClipboardRetry());
    // CF_HDROP：DROPFILES 头之后是宽字符路径，GIF 靠它保留动画。
    const std::vector<std::uint8_t> dropFiles = ReadFormat(CF_HDROP);
    REQUIRE(dropFiles.size() > sizeof(DROPFILES));
    DROPFILES header = {};
    memcpy(&header, dropFiles.data(), sizeof(header));
    REQUIRE_EQ(header.fWide, TRUE);
    const wchar_t *dropped = reinterpret_cast<const wchar_t *>(dropFiles.data() + header.pFiles);
    REQUIRE_EQ(fs::path(dropped), image);

    // 注册格式 "PNG"：PNG 源按原文件字节写，不做重编码。
    const UINT png_format = RegisterClipboardFormatW(L"PNG");
    REQUIRE(png_format != 0);
    REQUIRE(ReadFormat(png_format) == ReadFileBytes(image));

    // CF_DIBV5：32 位、带 alpha，高度为正（底到顶存行）。
    const std::vector<std::uint8_t> dib = ReadFormat(CF_DIBV5);
    REQUIRE(dib.size() >= sizeof(BITMAPV5HEADER));
    BITMAPV5HEADER dibHeader = {};
    memcpy(&dibHeader, dib.data(), sizeof(dibHeader));
    REQUIRE_EQ(dibHeader.bV5Size, static_cast<DWORD>(sizeof(BITMAPV5HEADER)));
    REQUIRE_EQ(dibHeader.bV5Width, 8L);
    REQUIRE_EQ(dibHeader.bV5Height, 4L);
    REQUIRE_EQ(dibHeader.bV5BitCount, 32u);
    REQUIRE_EQ(dibHeader.bV5AlphaMask, 0xFF000000u);
    REQUIRE_EQ(dib.size(), sizeof(BITMAPV5HEADER) + 8u * 4u * 4u);

    // 让 Windows 剪贴板历史忽略这一次。
    const UINT exclude_format = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    REQUIRE(exclude_format != 0);
    REQUIRE(IsClipboardFormatAvailable(exclude_format));
    CloseClipboard();
}

// 小图（默认）模式：三种格式都是同一张缩过的图，CF_HDROP 指向临时 PNG 而不是包目录里的原图——
// 否则认文件的应用（QQ / 微信）会把原图拿回去，缩了等于没缩。
TEST_CASE(sticker_paste_scales_to_short_side_limit)
{
    if (!ClipboardAvailable())
        return;
    ClipboardGuard guard;

    const fs::path image = test::TempRoot() / "sticker_paste" / "big.png";
    std::error_code error;
    fs::create_directories(image.parent_path(), error);
    WriteSyntheticPng(image, 400, 200);

    DWORD written_sequence = 0;
    REQUIRE(stickers::WriteStickerImage(image, written_sequence, 100));
    REQUIRE(written_sequence != 0);

    REQUIRE(OpenClipboardRetry());
    const std::vector<std::uint8_t> dib = ReadFormat(CF_DIBV5);
    REQUIRE(dib.size() >= sizeof(BITMAPV5HEADER));
    BITMAPV5HEADER dibHeader = {};
    memcpy(&dibHeader, dib.data(), sizeof(dibHeader));
    REQUIRE_EQ(dibHeader.bV5Width, 100L);
    REQUIRE_EQ(dibHeader.bV5Height, 50L);
    REQUIRE_EQ(dib.size(), sizeof(BITMAPV5HEADER) + 100u * 4u * 50u);

    const std::vector<std::uint8_t> dropFiles = ReadFormat(CF_HDROP);
    REQUIRE(dropFiles.size() > sizeof(DROPFILES));
    DROPFILES header = {};
    memcpy(&header, dropFiles.data(), sizeof(header));
    REQUIRE_EQ(header.fWide, TRUE);
    const fs::path dropped(reinterpret_cast<const wchar_t *>(dropFiles.data() + header.pFiles));
    REQUIRE(dropped != image);
    REQUIRE_EQ(dropped.filename().wstring().rfind(L"sticker-paste-", 0), static_cast<size_t>(0));

    // 临时文件就是剪贴板里那份 PNG；原图没被改。
    const UINT png_format = RegisterClipboardFormatW(L"PNG");
    REQUIRE(png_format != 0);
    const std::vector<std::uint8_t> clipboard_png = ReadFormat(png_format);
    REQUIRE(!clipboard_png.empty());
    REQUIRE(ReadFileBytes(dropped) == clipboard_png);
    REQUIRE(ReadFileBytes(image) != clipboard_png);
    CloseClipboard();

    // 同一张图再贴一次：临时文件名不变（按内容取名，不会积累垃圾，也不会每次换一份缓存）。
    DWORD again_sequence = 0;
    REQUIRE(stickers::WriteStickerImage(image, again_sequence, 100));
    REQUIRE(again_sequence != written_sequence);
    REQUIRE(OpenClipboardRetry());
    const std::vector<std::uint8_t> again_drop = ReadFormat(CF_HDROP);
    REQUIRE(again_drop.size() > sizeof(DROPFILES));
    DROPFILES again_header = {};
    memcpy(&again_header, again_drop.data(), sizeof(again_header));
    const fs::path again_dropped(reinterpret_cast<const wchar_t *>(again_drop.data() + again_header.pFiles));
    CloseClipboard();
    REQUIRE_EQ(again_dropped, dropped);
}

TEST_CASE(sticker_paste_restores_the_previous_clipboard)
{
    if (!ClipboardAvailable())
        return;
    ClipboardGuard guard;

    SetClipboardTextFor(L"before-sticker");
    stickers::ClipboardSnapshot snapshot;
    REQUIRE(stickers::CaptureClipboard(snapshot));
    REQUIRE(!snapshot.empty());

    const fs::path image = test::TempRoot() / "sticker_paste" / "two.png";
    std::error_code error;
    fs::create_directories(image.parent_path(), error);
    WriteSyntheticPng(image, 4, 4);
    DWORD written_sequence = 0;
    REQUIRE(stickers::WriteStickerImage(image, written_sequence, 0));
    REQUIRE(ReadClipboardText().empty());

    REQUIRE(stickers::RestoreClipboard(snapshot, written_sequence));
    REQUIRE(ReadClipboardText() == L"before-sticker");
    REQUIRE(snapshot.sequence != written_sequence);
}

TEST_CASE(sticker_paste_skips_restore_after_someone_else_changed_the_clipboard)
{
    if (!ClipboardAvailable())
        return;
    ClipboardGuard guard;

    SetClipboardTextFor(L"before-sticker");
    stickers::ClipboardSnapshot snapshot;
    REQUIRE(stickers::CaptureClipboard(snapshot));

    const fs::path image = test::TempRoot() / "sticker_paste" / "three.png";
    std::error_code error;
    fs::create_directories(image.parent_path(), error);
    WriteSyntheticPng(image, 4, 4);
    DWORD written_sequence = 0;
    REQUIRE(stickers::WriteStickerImage(image, written_sequence, 0));

    // 别人在这中间复制了东西：恢复会把他的内容盖掉，所以放弃。
    SetClipboardTextFor(L"user-copied-this");
    REQUIRE(!stickers::RestoreClipboard(snapshot, written_sequence));
    REQUIRE(ReadClipboardText() == L"user-copied-this");
}

TEST_CASE(sticker_paste_rejects_missing_and_non_image_files)
{
    DWORD written_sequence = 123;
    REQUIRE(
        !stickers::WriteStickerImage(test::TempRoot() / "sticker_paste" / "does-not-exist.png", written_sequence, 0));
    REQUIRE_EQ(written_sequence, 0u);

    if (!EnsureCom())
        return;
    const fs::path text = test::TempRoot() / "sticker_paste" / "not-an-image.png";
    std::error_code error;
    fs::create_directories(text.parent_path(), error);
    {
        FILE *file = _wfopen(text.c_str(), L"wb");
        REQUIRE(file != nullptr);
        fputs("not a png", file);
        fclose(file);
    }
    REQUIRE(!stickers::WriteStickerImage(text, written_sequence, 0));
    REQUIRE_EQ(written_sequence, 0u);
}
