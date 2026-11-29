#include "stickers/sticker_image.h"

#include "engine/core/data_path.h"
#include "utils/common_utils.h"

#include <Windows.h>
#include <bcrypt.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <vector>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "windowscodecs.lib")

using Microsoft::WRL::ComPtr;

namespace stickers::image
{
namespace
{
constexpr int kCellTarget = 96;          // 降采样后网格长边大约的格子数
constexpr int kBackgroundTolerance = 48; // 与背景色每通道差超过它才算前景
constexpr int kMinimumCells = 4;         // 最大连通区域小于这么多格就当没找到主体
constexpr std::uint8_t kOpaqueAlpha = 200;

const wchar_t *Extension(const std::filesystem::path &path)
{
    const std::wstring ext = path.extension().wstring();
    if (ext == L".png")
        return L".png";
    if (ext == L".jpg" || ext == L".jpeg")
        return L".jpg";
    if (ext == L".gif")
        return L".gif";
    if (ext == L".webp")
        return L".webp";
    return L"";
}

// WIC 的工厂对象要靠 COM。Server 与设置进程在入口都 CoInitialize 过；导入可能跑在后台线程上，
// 那里没有 COM 时就自己初始化一次，并在析构时配平——不能让导入因为 COM 状态不同而失败。
struct Wic
{
    ComPtr<IWICImagingFactory> factory;
    bool ok = false;
    bool com_initialized = false;

    Wic()
    {
        HRESULT result =
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (result == CO_E_NOTINITIALIZED)
        {
            const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            com_initialized = SUCCEEDED(initialized);
            result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        }
        ok = SUCCEEDED(result) && factory;
    }

    ~Wic()
    {
        factory.Reset();
        if (com_initialized)
            CoUninitialize();
    }
    Wic(const Wic &) = delete;
    Wic &operator=(const Wic &) = delete;
};

std::uint8_t AverageChannel(const std::uint8_t *pixels, int width, int x0, int y0, int x1, int y1, int channel)
{
    std::uint64_t sum = 0;
    std::uint64_t count = 0;
    for (int y = y0; y < y1; ++y)
    {
        const std::uint8_t *row = pixels + static_cast<std::size_t>(y) * width * 4;
        for (int x = x0; x < x1; ++x)
        {
            sum += row[static_cast<std::size_t>(x) * 4 + channel];
            ++count;
        }
    }
    return count == 0 ? 0 : static_cast<std::uint8_t>(sum / count);
}

bool HasTransparency(const std::vector<std::uint8_t> &bgra)
{
    for (std::size_t index = 3; index < bgra.size(); index += 4)
    {
        if (bgra[index] < kOpaqueAlpha)
            return true;
    }
    return false;
}

// 边缘一圈像素的主色（每通道量化到 32 级后取众数）。手机截图的背景通常是连续的一块，
// 众数比平均值更能挡掉状态栏、按钮之类的小块异色。
std::uint8_t DominantEdgeColor(const std::vector<std::uint8_t> &bgra, int width, int height, int channel)
{
    std::map<std::uint8_t, std::size_t> histogram;
    const int ring = std::max(1, std::min(width, height) / 64);
    const auto sample = [&](int x, int y) {
        const std::uint8_t value = bgra[(static_cast<std::size_t>(y) * width + x) * 4 + channel];
        ++histogram[static_cast<std::uint8_t>(value & 0xF8)];
    };
    for (int y = 0; y < std::min(ring, height); ++y)
        for (int x = 0; x < width; ++x)
            sample(x, y);
    for (int y = std::max(0, height - ring); y < height; ++y)
        for (int x = 0; x < width; ++x)
            sample(x, y);
    for (int x = 0; x < std::min(ring, width); ++x)
        for (int y = 0; y < height; ++y)
            sample(x, y);
    for (int x = std::max(0, width - ring); x < width; ++x)
        for (int y = 0; y < height; ++y)
            sample(x, y);
    std::uint8_t best = 0;
    std::size_t best_count = 0;
    for (const auto &[value, count] : histogram)
    {
        if (count > best_count || (count == best_count && value > best))
        {
            best = value;
            best_count = count;
        }
    }
    return best;
}
} // namespace

bool IsSupportedFile(const std::filesystem::path &path)
{
    return Extension(path)[0] != L'\0';
}

bool Measure(const std::filesystem::path &path, int *width, int *height, bool *animated)
{
    Wic wic;
    if (!wic.ok)
        return false;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic.factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                      WICDecodeMetadataCacheOnDemand, &decoder)) ||
        !decoder)
    {
        return false;
    }
    UINT frames = 0;
    if (FAILED(decoder->GetFrameCount(&frames)) || frames == 0)
        return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame)
        return false;
    UINT size_x = 0;
    UINT size_y = 0;
    if (FAILED(frame->GetSize(&size_x, &size_y)))
        return false;
    if (width)
        *width = static_cast<int>(size_x);
    if (height)
        *height = static_cast<int>(size_y);
    if (animated)
        *animated = frames > 1;
    return true;
}

std::string Sha256File(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return {};
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return {};
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string hex;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0)
    {
        bool ok = true;
        std::vector<char> buffer(1 << 16);
        while (ok && input)
        {
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize read = input.gcount();
            if (read > 0)
                ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), static_cast<ULONG>(read), 0) == 0;
        }
        unsigned char digest[32] = {};
        if (ok && input.eof() && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0)
        {
            static constexpr char digits[] = "0123456789abcdef";
            for (const unsigned char byte : digest)
            {
                hex.push_back(digits[byte >> 4]);
                hex.push_back(digits[byte & 0x0f]);
            }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return hex;
}

CropBox ComputeCropBox(const std::vector<std::uint8_t> &bgra, int width, int height)
{
    CropBox full{0, 0, std::max(1, width), std::max(1, height)};
    if (width < 16 || height < 16 || bgra.size() < static_cast<std::size_t>(width) * height * 4)
        return full;
    // 带透明像素的图（用户自己抠过的表情）留白是刻意的，不裁。
    if (HasTransparency(bgra))
        return full;

    const std::uint8_t background[3] = {DominantEdgeColor(bgra, width, height, 0),
                                        DominantEdgeColor(bgra, width, height, 1),
                                        DominantEdgeColor(bgra, width, height, 2)};
    const int cell = std::max(1, std::max(width, height) / kCellTarget);
    const int columns = (width + cell - 1) / cell;
    const int rows = (height + cell - 1) / cell;
    std::vector<std::uint8_t> foreground(static_cast<std::size_t>(columns) * rows, 0);
    for (int row = 0; row < rows; ++row)
    {
        for (int column = 0; column < columns; ++column)
        {
            const int x0 = column * cell;
            const int y0 = row * cell;
            const int x1 = std::min(width, x0 + cell);
            const int y1 = std::min(height, y0 + cell);
            bool differs = false;
            for (int channel = 0; channel < 3 && !differs; ++channel)
            {
                const int average = AverageChannel(bgra.data(), width, x0, y0, x1, y1, channel);
                differs = std::abs(average - background[channel]) > kBackgroundTolerance;
            }
            foreground[static_cast<std::size_t>(row) * columns + column] = differs ? 1 : 0;
        }
    }

    // 4 连通找最大的前景区域。格子不多，逐个扫一遍就够了。
    std::vector<std::uint8_t> visited(foreground.size(), 0);
    std::vector<int> stack;
    int best_area = 0, best_left = 0, best_top = 0, best_right = 0, best_bottom = 0;
    for (int index = 0; index < static_cast<int>(foreground.size()); ++index)
    {
        if (!foreground[index] || visited[index])
            continue;
        visited[index] = 1;
        stack.assign(1, index);
        int area = 0, left = columns, top = rows, right = -1, bottom = -1;
        while (!stack.empty())
        {
            const int current = stack.back();
            stack.pop_back();
            const int row = current / columns;
            const int column = current % columns;
            ++area;
            left = std::min(left, column);
            right = std::max(right, column);
            top = std::min(top, row);
            bottom = std::max(bottom, row);
            const int neighbours[4] = {column > 0 ? current - 1 : -1, column + 1 < columns ? current + 1 : -1,
                                       row > 0 ? current - columns : -1, row + 1 < rows ? current + columns : -1};
            for (const int next : neighbours)
            {
                if (next >= 0 && foreground[next] && !visited[next])
                {
                    visited[next] = 1;
                    stack.push_back(next);
                }
            }
        }
        if (area > best_area)
        {
            best_area = area;
            best_left = left;
            best_top = top;
            best_right = right;
            best_bottom = bottom;
        }
    }

    if (best_area < kMinimumCells)
        return full;
    const int left = best_left * cell;
    const int top = best_top * cell;
    const int right = std::min(width, (best_right + 1) * cell);
    const int bottom = std::min(height, (best_bottom + 1) * cell);
    const int cropped_width = right - left;
    const int cropped_height = bottom - top;
    // 几乎整图都是主体时没有可裁的东西，反而是背景色判断偏了，保持原图。
    if (cropped_width * cropped_height >= static_cast<int>(static_cast<double>(width) * height * 0.95))
        return full;
    if (cropped_width < 16 || cropped_height < 16)
        return full;
    return {left, top, cropped_width, cropped_height};
}

bool SaveImport(const std::filesystem::path &source, const std::filesystem::path &destination_dir,
                const std::string &base_name, Saved *saved, std::string *error)
{
    const auto fail = [&](const char *message) {
        if (error)
            *error = message;
        return false;
    };
    std::error_code code;
    std::filesystem::create_directories(destination_dir, code);
    if (!std::filesystem::exists(source))
        return fail("找不到源文件");
    const std::wstring base = string_to_wstring(base_name);

    Wic wic;
    ComPtr<IWICBitmapDecoder> decoder;
    if (!wic.ok ||
        FAILED(wic.factory->CreateDecoderFromFilename(source.c_str(), nullptr, GENERIC_READ,
                                                      WICDecodeMetadataCacheOnDemand, &decoder)) ||
        !decoder)
    {
        // 解码不了的格式（比如没装 WebP 编解码器）仍按原字节收下，面板另有渲染路径。
        const std::filesystem::path target = destination_dir / (base + Extension(source));
        std::filesystem::copy_file(source, target, std::filesystem::copy_options::overwrite_existing, code);
        if (code)
            return fail("复制图片失败");
        if (saved)
            saved->file = metasequoia::path_to_utf8(target.filename());
        return true;
    }

    UINT frames = 0;
    decoder->GetFrameCount(&frames);
    UINT width = 0, height = 0;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame || FAILED(frame->GetSize(&width, &height)) || width < 1 ||
        height < 1)
    {
        return fail("图片尺寸无效");
    }

    if (frames > 1)
    {
        // 动图不能重新编码成单帧，原样复制。
        const std::filesystem::path target = destination_dir / (base + Extension(source));
        std::filesystem::copy_file(source, target, std::filesystem::copy_options::overwrite_existing, code);
        if (code)
            return fail("复制图片失败");
        if (saved)
        {
            saved->file = metasequoia::path_to_utf8(target.filename());
            saved->width = static_cast<int>(width);
            saved->height = static_cast<int>(height);
            saved->animated = true;
            saved->cropped = false;
        }
        return true;
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic.factory->CreateFormatConverter(&converter)) || !converter ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)))
    {
        return fail("图片解码失败");
    }
    const std::size_t stride = static_cast<std::size_t>(width) * 4;
    std::vector<std::uint8_t> pixels(stride * height);
    if (FAILED(
            converter->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(pixels.size()), pixels.data())))
    {
        return fail("图片解码失败");
    }

    const CropBox box = ComputeCropBox(pixels, static_cast<int>(width), static_cast<int>(height));
    const bool need_crop =
        box.width != static_cast<int>(width) || box.height != static_cast<int>(height) || box.x != 0 || box.y != 0;

    const std::filesystem::path target = destination_dir / (base + L".png");
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> encode_frame;
    ComPtr<IPropertyBag2> properties;
    if (FAILED(wic.factory->CreateStream(&stream)) || !stream ||
        FAILED(stream->InitializeFromFilename(target.c_str(), GENERIC_WRITE)) ||
        FAILED(wic.factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || !encoder ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&encode_frame, &properties)) || !encode_frame ||
        FAILED(encode_frame->Initialize(properties.Get())))
    {
        return fail("保存 PNG 失败");
    }
    const UINT out_width = static_cast<UINT>(box.width);
    const UINT out_height = static_cast<UINT>(box.height);
    if (FAILED(encode_frame->SetSize(out_width, out_height)))
        return fail("保存 PNG 失败");
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppPBGRA;
    if (FAILED(encode_frame->SetPixelFormat(&format)))
        return fail("保存 PNG 失败");
    // 裁边后的像素直接给编码器：复制一份出来，免得 WritePixels 的步长要和原图对齐。
    std::vector<std::uint8_t> cropped_pixels;
    if (need_crop)
    {
        const std::size_t out_stride = static_cast<std::size_t>(out_width) * 4;
        cropped_pixels.resize(out_stride * out_height);
        for (UINT row = 0; row < out_height; ++row)
        {
            const std::size_t source_offset =
                (static_cast<std::size_t>(box.y + static_cast<int>(row)) * width + box.x) * 4;
            std::copy_n(pixels.begin() + static_cast<std::ptrdiff_t>(source_offset), out_stride,
                        cropped_pixels.begin() + static_cast<std::ptrdiff_t>(row * out_stride));
        }
        if (FAILED(encode_frame->WritePixels(out_height, static_cast<UINT>(out_stride),
                                             static_cast<UINT>(cropped_pixels.size()), cropped_pixels.data())))
            return fail("保存 PNG 失败");
    }
    else if (FAILED(encode_frame->WritePixels(out_height, static_cast<UINT>(stride), static_cast<UINT>(pixels.size()),
                                              pixels.data())))
    {
        return fail("保存 PNG 失败");
    }
    if (FAILED(encode_frame->Commit()) || FAILED(encoder->Commit()))
        return fail("保存 PNG 失败");

    if (saved)
    {
        saved->file = metasequoia::path_to_utf8(target.filename());
        saved->width = box.width;
        saved->height = box.height;
        saved->animated = false;
        saved->cropped = need_crop;
    }
    return true;
}
} // namespace stickers::image
