#include "stickers/sticker_auto_tag.h"

#include "stickers/sticker_image.h"
#include "utils/common_utils.h"
#include "utils/network_proxy.h"

#include <Windows.h>
#include <objbase.h>
#include <wincred.h>
#include <wincodec.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "windowscodecs.lib")

using Microsoft::WRL::ComPtr;
using nlohmann::json;

namespace stickers::autotag
{
const char *const kTranscribePrompt = "只抄写图中出现的文字，原样输出，不翻译不解释；没有文字就只输出：无";
// 先让模型描述表情和动作，再从词表里挑一个：实测 2B 模型直接挑词时大半图片都答「害羞」「期待」，
// 先描述再下结论明显更贴图（しゅん→委屈、！→震惊）。
const char *const kEmotionPrompt =
    "先用一句话描述图中人物的表情和动作，然后另起一行写「情绪：」并从这些词里选一个最贴切的："
    "开心、感谢、喜欢、害羞、委屈、难过、生气、无语、尴尬、震惊、疑惑、期待、得意、困、饿、加油、晚安、"
    "早安、再见、好的、拒绝、道歉";

namespace
{
constexpr int kRequestTimeoutMs = 60000;
constexpr int kMaxImagePixels = 512;
constexpr int kMaxOcrTokens = 96;
constexpr int kMaxEmotionTokens = 160;
constexpr size_t kMaxResponseBytes = 8u * 1024u * 1024u;
constexpr size_t kMaxTagCodePoints = 40;
constexpr size_t kMaxSameCharacterRun = 6;
constexpr wchar_t kCredentialTarget[] = L"MetasequoiaIme/stickers-auto-tag";

// WIC 的工厂对象要靠 COM。设置进程在入口 CoInitialize 过，但任务线程没有，按需自己配平。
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

struct WinHttpHandle
{
    HINTERNET handle = nullptr;
    ~WinHttpHandle()
    {
        if (handle)
            WinHttpCloseHandle(handle);
    }
    WinHttpHandle() = default;
    WinHttpHandle(const WinHttpHandle &) = delete;
    WinHttpHandle &operator=(const WinHttpHandle &) = delete;
    explicit operator bool() const
    {
        return handle != nullptr;
    }
};

// 登记进 RequestAbort 的句柄：析构时先问 RequestAbort 这个句柄还归不归自己；
// Cancel 抢先取走并关闭时 Release 返回 false，这里就不能再关一次。
struct AbortableHandle
{
    HINTERNET handle = nullptr;
    RequestAbort *abort = nullptr;
    bool session = false;

    ~AbortableHandle()
    {
        if (!handle)
            return;
        const bool owned = !abort || (session ? abort->ReleaseSession(handle) : abort->ReleaseRequest(handle));
        if (owned)
            WinHttpCloseHandle(handle);
    }
    AbortableHandle(const AbortableHandle &) = delete;
    AbortableHandle &operator=(const AbortableHandle &) = delete;
};

// UTF-8 下一个码点，非法字节按 U+FFFD 走一个字节。纯逻辑要按字符数而不是字节数判断复读和长度。
size_t DecodeUtf8(const std::string &text, size_t offset, char32_t *code_point)
{
    const auto byte = [&text](size_t index) { return static_cast<unsigned char>(text[index]); };
    const unsigned char lead = byte(offset);
    if (lead < 0x80)
    {
        *code_point = lead;
        return 1;
    }
    size_t length = 0;
    char32_t value = 0;
    if ((lead & 0xE0) == 0xC0)
    {
        length = 2;
        value = lead & 0x1F;
    }
    else if ((lead & 0xF0) == 0xE0)
    {
        length = 3;
        value = lead & 0x0F;
    }
    else if ((lead & 0xF8) == 0xF0)
    {
        length = 4;
        value = lead & 0x07;
    }
    else
    {
        *code_point = 0xFFFD;
        return 1;
    }
    if (offset + length > text.size())
    {
        *code_point = 0xFFFD;
        return 1;
    }
    for (size_t i = 1; i < length; ++i)
    {
        const unsigned char continuation = byte(offset + i);
        if ((continuation & 0xC0) != 0x80)
        {
            *code_point = 0xFFFD;
            return 1;
        }
        value = (value << 6) | (continuation & 0x3F);
    }
    *code_point = value;
    return length;
}

void AppendUtf8(std::string *out, char32_t code_point)
{
    if (code_point <= 0x7F)
    {
        out->push_back(static_cast<char>(code_point));
    }
    else if (code_point <= 0x7FF)
    {
        out->push_back(static_cast<char>(0xC0 | (code_point >> 6)));
        out->push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
    else if (code_point <= 0xFFFF)
    {
        out->push_back(static_cast<char>(0xE0 | (code_point >> 12)));
        out->push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
    else
    {
        out->push_back(static_cast<char>(0xF0 | (code_point >> 18)));
        out->push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
}

bool IsSpace(char32_t code_point)
{
    return code_point == U' ' || code_point == U'\t' || code_point == U'\r' || code_point == U'\n' ||
           code_point == 0x00A0 || code_point == 0x3000;
}

bool IsQuote(char32_t code_point)
{
    switch (code_point)
    {
    case U'"':
    case U'\'':
    case 0x2018: // ‘
    case 0x2019: // ’
    case 0x201C: // “
    case 0x201D: // ”
    case 0x300C: // 「
    case 0x300D: // 」
    case 0x300E: // 『
    case 0x300F: // 』
    case 0xFF02: // ＂
    case 0xFF07: // ＇
        return true;
    default:
        return false;
    }
}

std::vector<char32_t> DecodeAll(const std::string &text)
{
    std::vector<char32_t> code_points;
    for (size_t offset = 0; offset < text.size();)
    {
        char32_t code_point = 0;
        offset += DecodeUtf8(text, offset, &code_point);
        code_points.push_back(code_point);
    }
    return code_points;
}

std::string EncodeAll(const std::vector<char32_t> &code_points)
{
    std::string text;
    for (const char32_t code_point : code_points)
        AppendUtf8(&text, code_point);
    return text;
}

std::string LowerAscii(const std::string &text)
{
    std::string lower = text;
    for (char &ch : lower)
    {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return lower;
}

bool IsSentenceEnd(char32_t code_point)
{
    return code_point == U'.' || code_point == U'!' || code_point == U'?' || code_point == 0x3002 || // 。
           code_point == 0xFF01 ||                                                                   // ！
           code_point == 0xFF1F;                                                                     // ？
}

// 情绪词之间可能夹的分隔符与句末标点。
bool IsEmotionSeparator(char32_t code_point)
{
    switch (code_point)
    {
    case U' ':
    case U'\t':
    case U'\r':
    case U'\n':
    case 0x3000:
    case U'、':
    case U'，':
    case U',':
    case U';':
    case U'；':
    case U'/':
    case U'|':
    case U'。':
    case U'.':
    case U'!':
    case U'！':
    case U'?':
    case U'？':
    case U':':
    case U'：':
    case 0x2026: // …
        return true;
    default:
        return false;
    }
}

std::wstring WidenPath(const std::filesystem::path &path)
{
    return path.wstring();
}

bool EncodePng(const std::vector<std::uint8_t> &pixels, UINT width, UINT height, std::vector<std::uint8_t> *png,
               std::string *error)
{
    Wic wic;
    if (!wic.ok)
    {
        *error = "WIC 初始化失败";
        return false;
    }
    ComPtr<IWICBitmap> bitmap;
    const UINT stride = width * 3;
    if (FAILED(wic.factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat24bppBGR, stride, stride * height,
                                                   const_cast<BYTE *>(pixels.data()), &bitmap)))
    {
        *error = "无法创建位图";
        return false;
    }

    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)))
    {
        *error = "无法创建内存流";
        return false;
    }
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic.factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)))
    {
        *error = "无法创建 PNG 编码器";
        return false;
    }
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)))
    {
        *error = "无法创建 PNG 帧";
        return false;
    }
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&format)) || FAILED(frame->WriteSource(bitmap.Get(), nullptr)) ||
        FAILED(frame->Commit()) || FAILED(encoder->Commit()))
    {
        *error = "PNG 编码失败";
        return false;
    }

    HGLOBAL memory = nullptr;
    if (FAILED(GetHGlobalFromStream(stream.Get(), &memory)) || !memory)
    {
        *error = "无法读取编码结果";
        return false;
    }
    const SIZE_T size = GlobalSize(memory);
    const void *data = GlobalLock(memory);
    if (!data || size == 0)
    {
        if (data)
            GlobalUnlock(memory);
        *error = "无法读取编码结果";
        return false;
    }
    png->assign(static_cast<const std::uint8_t *>(data), static_cast<const std::uint8_t *>(data) + size);
    GlobalUnlock(memory);
    return true;
}

void SetProgressError(Progress *progress, std::string error)
{
    progress->last_error = std::move(error);
}
} // namespace

const std::vector<std::string> &EmotionWords()
{
    static const std::vector<std::string> words = {"开心", "感谢", "喜欢", "害羞", "委屈", "难过", "生气", "无语",
                                                   "尴尬", "震惊", "疑惑", "期待", "得意", "困",   "饿",   "加油",
                                                   "晚安", "早安", "再见", "好的", "拒绝", "道歉"};
    return words;
}

std::string BuildChatRequestBody(const std::string &model, const std::string &prompt, const std::string &image_data_url,
                                 int max_tokens)
{
    json text_part = {{"type", "text"}, {"text", prompt}};
    json image_part = {{"type", "image_url"}, {"image_url", {{"url", image_data_url}}}};
    json message = {{"role", "user"}, {"content", json::array({text_part, image_part})}};
    json body;
    if (!model.empty())
        body["model"] = model;
    body["temperature"] = 0.2;
    body["max_tokens"] = max_tokens;
    body["messages"] = json::array({message});
    return body.dump();
}

bool ParseChatResponse(const std::string &body, std::string *content, std::string *error)
{
    json parsed;
    try
    {
        parsed = json::parse(body);
    }
    catch (const json::exception &)
    {
        *error = "接口返回的不是合法 JSON";
        return false;
    }
    if (parsed.contains("error"))
    {
        const json &value = parsed["error"];
        if (value.is_object() && value.contains("message") && value["message"].is_string())
            *error = value["message"].get<std::string>();
        else if (value.is_string())
            *error = value.get<std::string>();
        else
            *error = "接口返回错误";
        return false;
    }
    if (!parsed.contains("choices") || !parsed["choices"].is_array() || parsed["choices"].empty())
    {
        *error = "接口响应里没有 choices";
        return false;
    }
    const json &message = parsed["choices"][0];
    if (!message.contains("message") || !message["message"].contains("content"))
    {
        *error = "接口响应里没有 message.content";
        return false;
    }
    const json &value = message["message"]["content"];
    if (value.is_string())
    {
        *content = value.get<std::string>();
        return true;
    }
    // 有些实现把 content 给成分段数组，只拼文本段。
    if (value.is_array())
    {
        std::string joined;
        for (const json &part : value)
        {
            if (part.is_object() && part.value("type", std::string()) == "text" && part.contains("text") &&
                part["text"].is_string())
                joined += part["text"].get<std::string>();
        }
        *content = std::move(joined);
        return true;
    }
    *error = "接口返回的 content 不是文本";
    return false;
}

bool LooksRepeated(const std::string &text)
{
    const std::vector<char32_t> code_points = DecodeAll(text);
    if (code_points.size() > kMaxTagCodePoints)
        return true;
    size_t run = 1;
    for (size_t i = 1; i < code_points.size(); ++i)
    {
        if (code_points[i] == code_points[i - 1])
        {
            ++run;
            if (run > kMaxSameCharacterRun)
                return true;
        }
        else
        {
            run = 1;
        }
    }
    return false;
}

std::string CleanTranscribedText(const std::string &raw)
{
    std::vector<char32_t> code_points = DecodeAll(raw);
    size_t begin = 0;
    size_t end = code_points.size();
    while (begin < end && IsSpace(code_points[begin]))
        ++begin;
    while (end > begin && IsSpace(code_points[end - 1]))
        --end;
    while (begin < end && IsQuote(code_points[begin]))
        ++begin;
    while (end > begin && IsQuote(code_points[end - 1]))
        --end;

    std::string cleaned;
    bool pending_space = false;
    for (size_t i = begin; i < end; ++i)
    {
        const char32_t code_point = code_points[i];
        if (IsSpace(code_point))
        {
            pending_space = !cleaned.empty();
            continue;
        }
        if (code_point < 0x20 || code_point == 0x7F)
            continue;
        if (pending_space)
        {
            cleaned.push_back(' ');
            pending_space = false;
        }
        AppendUtf8(&cleaned, code_point);
    }

    // 判「没有文字」时忽略句末标点，模型常写成「无。」；正常文字里的标点仍原样保留。
    std::vector<char32_t> meaningful_points = DecodeAll(cleaned);
    while (!meaningful_points.empty() && IsSentenceEnd(meaningful_points.back()))
        meaningful_points.pop_back();
    const std::string meaningful = EncodeAll(meaningful_points);
    const std::string lower = LowerAscii(meaningful);
    if (cleaned.empty() || meaningful == "无" || meaningful == "無" || lower == "none" || lower == "no text" ||
        meaningful == "没有文字")
        return {};
    if (LooksRepeated(cleaned))
        return {};
    return cleaned;
}

std::vector<std::string> ParseEmotionWords(const std::string &answer)
{
    // 回答前半是描述，里面常出现词表里的词（「似乎在表达期待」）；有「情绪：」时只看它后面那段。
    std::string raw = answer;
    for (const char *marker : {"情绪：", "情绪:"})
    {
        const size_t at = raw.rfind(marker);
        if (at != std::string::npos)
        {
            raw = raw.substr(at + std::char_traits<char>::length(marker));
            break;
        }
    }
    std::vector<std::string> result;
    const std::vector<std::string> &allowed = EmotionWords();
    std::string token;
    const auto flush = [&]() {
        if (token.empty())
            return;
        for (const std::string &word : allowed)
        {
            if (token == word)
            {
                if (std::find(result.begin(), result.end(), word) == result.end() && result.size() < 2)
                    result.push_back(word);
                break;
            }
        }
        token.clear();
    };
    for (const char32_t code_point : DecodeAll(raw))
    {
        if (IsEmotionSeparator(code_point) || IsQuote(code_point))
        {
            flush();
            continue;
        }
        AppendUtf8(&token, code_point);
    }
    flush();
    return result;
}

std::string Base64Encode(const std::vector<std::uint8_t> &bytes)
{
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    encoded.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3)
    {
        const std::uint32_t a = bytes[i];
        const std::uint32_t b = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const std::uint32_t c = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const std::uint32_t value = (a << 16) | (b << 8) | c;
        encoded.push_back(alphabet[(value >> 18) & 0x3F]);
        encoded.push_back(alphabet[(value >> 12) & 0x3F]);
        encoded.push_back(i + 1 < bytes.size() ? alphabet[(value >> 6) & 0x3F] : '=');
        encoded.push_back(i + 2 < bytes.size() ? alphabet[value & 0x3F] : '=');
    }
    return encoded;
}

bool EncodeImageDataUrl(const std::filesystem::path &path, std::string *data_url, std::string *error)
{
    Wic wic;
    if (!wic.ok)
    {
        *error = "WIC 初始化失败";
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic.factory->CreateDecoderFromFilename(WidenPath(path).c_str(), nullptr, GENERIC_READ,
                                                      WICDecodeMetadataCacheOnDemand, &decoder)) ||
        !decoder)
    {
        *error = "无法打开图片";
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame)
    {
        *error = "无法读取图片帧";
        return false;
    }
    // 这批表情是带透明度的调色板 PNG，直接交出去会被当索引图/灰度图。先转预乘 BGRA，
    // 缩到 512 以内，再自己合成到白底——与 OCR 实测里的坑一致。
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic.factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeMedianCut)))
    {
        *error = "图片格式不支持";
        return false;
    }
    UINT width = 0;
    UINT height = 0;
    if (FAILED(converter->GetSize(&width, &height)) || width == 0 || height == 0)
    {
        *error = "图片尺寸无效";
        return false;
    }
    const double scale = (std::min)(1.0, static_cast<double>(kMaxImagePixels) / (std::max)(width, height));
    const UINT target_width = (std::max)(1u, static_cast<UINT>(std::lround(width * scale)));
    const UINT target_height = (std::max)(1u, static_cast<UINT>(std::lround(height * scale)));
    ComPtr<IWICBitmapSource> source = converter;
    ComPtr<IWICBitmapScaler> scaler;
    if (target_width != width || target_height != height)
    {
        if (FAILED(wic.factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(converter.Get(), target_width, target_height, WICBitmapInterpolationModeFant)))
        {
            *error = "图片缩放失败";
            return false;
        }
        source = scaler;
    }

    const UINT source_stride = target_width * 4;
    std::vector<std::uint8_t> source_pixels(static_cast<size_t>(source_stride) * target_height);
    if (FAILED(
            source->CopyPixels(nullptr, source_stride, static_cast<UINT>(source_pixels.size()), source_pixels.data())))
    {
        *error = "无法读取图片像素";
        return false;
    }
    // 发给模型的是副本，先裁掉手机截图的状态栏和纯色边框，免得 OCR 把「9:30」「返回」也认成图里的字。
    // 只裁这份副本：导入的图按原样存，用户看到的和贴出去的都不动。
    const image::CropBox box = image::ComputeCropBox(source_pixels, target_width, target_height);
    // 预乘 BGRA 叠到白底：out = src + (255 - alpha)，各通道截到 255。
    std::vector<std::uint8_t> rgb(static_cast<size_t>(box.width) * 3 * static_cast<size_t>(box.height));
    for (int y = 0; y < box.height; ++y)
    {
        const std::uint8_t *input =
            source_pixels.data() + static_cast<size_t>(box.y + y) * source_stride + static_cast<size_t>(box.x) * 4;
        std::uint8_t *output = rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(box.width) * 3;
        for (int x = 0; x < box.width; ++x)
        {
            const int alpha = input[x * 4 + 3];
            const int background = 255 - alpha;
            for (int channel = 0; channel < 3; ++channel)
            {
                const int value = input[x * 4 + channel] + background;
                output[x * 3 + channel] = static_cast<std::uint8_t>((std::min)(value, 255));
            }
        }
    }

    std::vector<std::uint8_t> png;
    std::string encode_error;
    if (!EncodePng(rgb, static_cast<UINT>(box.width), static_cast<UINT>(box.height), &png, &encode_error))
    {
        *error = encode_error;
        return false;
    }
    *data_url = "data:image/png;base64," + Base64Encode(png);
    return true;
}

bool NeedsAutoTag(const Sticker &sticker)
{
    return std::none_of(sticker.tags.begin(), sticker.tags.end(), [](const Tag &tag) {
        return tag.source == TagSource::Ocr || tag.source == TagSource::AiEmotion;
    });
}

RequestAbort::~RequestAbort()
{
    Cancel();
}

void RequestAbort::Cancel()
{
    std::lock_guard lock(mutex_);
    cancelled_ = true;
    // 先关请求再关会话；两个句柄都由这里关闭并置空，请求线程的 Release 会知道自己不该再关。
    if (request_)
    {
        WinHttpCloseHandle(static_cast<HINTERNET>(request_));
        request_ = nullptr;
    }
    if (session_)
    {
        WinHttpCloseHandle(static_cast<HINTERNET>(session_));
        session_ = nullptr;
    }
}

void RequestAbort::Reset()
{
    std::lock_guard lock(mutex_);
    cancelled_ = false;
    session_ = nullptr;
    request_ = nullptr;
}

bool RequestAbort::Cancelled() const
{
    std::lock_guard lock(mutex_);
    return cancelled_;
}

bool RequestAbort::AttachSession(void *session)
{
    std::lock_guard lock(mutex_);
    if (cancelled_ || session_)
        return false;
    session_ = session;
    return true;
}

bool RequestAbort::AttachRequest(void *request)
{
    std::lock_guard lock(mutex_);
    if (cancelled_ || request_)
        return false;
    request_ = request;
    return true;
}

bool RequestAbort::ReleaseSession(void *session)
{
    std::lock_guard lock(mutex_);
    if (session_ != session)
        return false;
    session_ = nullptr;
    return true;
}

bool RequestAbort::ReleaseRequest(void *request)
{
    std::lock_guard lock(mutex_);
    if (request_ != request)
        return false;
    request_ = nullptr;
    return true;
}

bool RequestChatCompletion(const Settings &settings, const std::string &prompt, const std::string &image_data_url,
                           int max_tokens, std::string *content, std::string *error, RequestAbort *abort)
{
    std::wstring endpoint = string_to_wstring(settings.endpoint);
    URL_COMPONENTS components{};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = static_cast<DWORD>(-1);
    components.dwHostNameLength = static_cast<DWORD>(-1);
    components.dwUrlPathLength = static_cast<DWORD>(-1);
    components.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (endpoint.empty() || !WinHttpCrackUrl(endpoint.data(), static_cast<DWORD>(endpoint.size()), 0, &components) ||
        components.dwHostNameLength == 0 ||
        (components.nScheme != INTERNET_SCHEME_HTTP && components.nScheme != INTERNET_SCHEME_HTTPS))
    {
        *error = "接口地址无效，请填写 http:// 或 https:// 开头的地址";
        return false;
    }
    std::wstring host(components.lpszHostName, components.dwHostNameLength);
    std::wstring path(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.lpszExtraInfo && components.dwExtraInfoLength > 0)
        path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    while (!path.empty() && path.back() == L'/')
        path.pop_back();
    path += L"/chat/completions";
    const unsigned short port = components.nPort;
    const DWORD flags = components.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;

    HINTERNET session = NetworkProxy::OpenWinHttpSession(L"MetasequoiaIME/stickers-auto-tag");
    if (!session)
    {
        *error = "无法初始化网络会话";
        return false;
    }
    if (abort && !abort->AttachSession(session))
    {
        WinHttpCloseHandle(session);
        *error = "请求已取消";
        return false;
    }
    AbortableHandle session_guard{session, abort, true};
    WinHttpSetTimeouts(session, kRequestTimeoutMs, kRequestTimeoutMs, kRequestTimeoutMs, kRequestTimeoutMs);
    WinHttpHandle connection;
    connection.handle = WinHttpConnect(session, host.c_str(), port, 0);
    if (!connection)
    {
        *error = abort && abort->Cancelled() ? "请求已取消" : "无法连接接口地址";
        return false;
    }
    HINTERNET request = WinHttpOpenRequest(connection.handle, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request)
    {
        *error = abort && abort->Cancelled() ? "请求已取消" : "无法创建 HTTP 请求";
        return false;
    }
    if (abort && !abort->AttachRequest(request))
    {
        WinHttpCloseHandle(request);
        *error = "请求已取消";
        return false;
    }
    AbortableHandle request_guard{request, abort, false};
    std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
    if (!settings.api_key.empty())
        headers += L"Authorization: Bearer " + string_to_wstring(settings.api_key) + L"\r\n";
    if (!WinHttpAddRequestHeaders(request, headers.c_str(), static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD))
    {
        *error = abort && abort->Cancelled() ? "请求已取消" : "无法设置请求头";
        return false;
    }

    const std::string body = BuildChatRequestBody(settings.model, prompt, image_data_url, max_tokens);
    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, const_cast<char *>(body.data()),
                            static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) ||
        !WinHttpReceiveResponse(request, nullptr))
    {
        *error = abort && abort->Cancelled() ? "请求已取消" : "请求接口失败，请检查服务是否在运行";
        return false;
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX))
    {
        *error = "无法读取接口响应状态";
        return false;
    }
    std::string response;
    DWORD available = 0;
    while (true)
    {
        if (!WinHttpQueryDataAvailable(request, &available))
        {
            *error = "读取接口响应失败";
            return false;
        }
        if (available == 0)
            break;
        if (response.size() + available > kMaxResponseBytes)
        {
            *error = "接口响应过大";
            return false;
        }
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0)
        {
            *error = "读取接口响应失败";
            return false;
        }
        response.append(chunk.data(), read);
    }
    if (status < 200 || status >= 300)
    {
        *error = "接口返回 HTTP " + std::to_string(status);
        return false;
    }
    return ParseChatResponse(response, content, error);
}

bool ReadApiKey(std::string *api_key)
{
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(kCredentialTarget, CRED_TYPE_GENERIC, 0, &credential) || !credential)
        return false;
    if (credential->CredentialBlob && credential->CredentialBlobSize > 0)
        api_key->assign(reinterpret_cast<const char *>(credential->CredentialBlob), credential->CredentialBlobSize);
    else
        api_key->clear();
    CredFree(credential);
    return true;
}

bool SaveApiKey(const std::string &api_key)
{
    if (api_key.empty())
    {
        if (CredDeleteW(kCredentialTarget, CRED_TYPE_GENERIC, 0))
            return true;
        return GetLastError() == ERROR_NOT_FOUND;
    }
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = const_cast<LPWSTR>(kCredentialTarget);
    credential.CredentialBlobSize = static_cast<DWORD>(api_key.size());
    credential.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char *>(api_key.data()));
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    credential.UserName = const_cast<LPWSTR>(L"MetasequoiaIme");
    return CredWriteW(&credential, 0) != FALSE;
}

Job &Job::Shared()
{
    // 先构造库：函数内 static 逆序析构，这样进程退出时 Job 的线程先 join，库的 sqlite 再关。
    (void)StickerLibrary::Shared();
    static Job job;
    return job;
}

Job::~Job()
{
    Cancel();
    if (thread_.joinable())
        thread_.join();
}

bool Job::Start(const Settings &settings, StickerLibrary &library)
{
    if (settings.endpoint.empty())
        return false;
    {
        std::lock_guard lock(mutex_);
        if (progress_.running)
            return false;
    }
    // 上一轮可能已经跑完但还没回收；先 join，顺便保证下面替换 thread_ 时没有并发访问。
    if (thread_.joinable())
        thread_.join();
    {
        std::lock_guard lock(mutex_);
        if (progress_.running)
            return false;
        progress_ = Progress{};
        progress_.running = true;
    }
    cancel_.store(false);
    abort_.Reset();
    // 不 detach：Job 析构时先 Cancel（会关掉正在阻塞的 WinHTTP 句柄）再 join。
    thread_ = std::thread([this, settings, &library]() { Run(settings, &library); });
    return true;
}

void Job::Cancel()
{
    cancel_.store(true);
    // 先关句柄：WinHttpSendRequest / ReceiveResponse / ReadData 会立即失败，线程才能及时退出。
    abort_.Cancel();
    std::lock_guard lock(mutex_);
    progress_.cancel_requested = true;
}

Progress Job::Snapshot() const
{
    std::lock_guard lock(mutex_);
    return progress_;
}

void Job::Run(Settings settings, StickerLibrary *library)
{
    try
    {
        std::vector<Sticker> pending;
        for (const Sticker &sticker : library->List(StickerLibrary::Filter::All, (std::numeric_limits<size_t>::max)()))
        {
            if (NeedsAutoTag(sticker))
                pending.push_back(sticker);
        }
        {
            std::lock_guard lock(mutex_);
            progress_.total = static_cast<int>(pending.size());
        }

        for (const Sticker &sticker : pending)
        {
            if (cancel_.load())
                break;
            // 已经有的标签（含手工标签）一律不动：同一个文本再写一次会改掉来源与确认状态。
            const auto has_tag = [&sticker](const std::string &text) {
                return std::any_of(sticker.tags.begin(), sticker.tags.end(),
                                   [&text](const Tag &tag) { return tag.text == text; });
            };
            bool failed = false;
            bool tagged = false;
            std::string error;
            std::string data_url;
            if (!EncodeImageDataUrl(std::filesystem::u8path(sticker.path), &data_url, &error))
            {
                failed = true;
                std::lock_guard lock(mutex_);
                SetProgressError(&progress_, error);
            }
            else
            {
                std::string ocr;
                if (cancel_.load())
                    break;
                if (!RequestChatCompletion(settings, kTranscribePrompt, data_url, kMaxOcrTokens, &ocr, &error, &abort_))
                {
                    failed = true;
                    std::lock_guard lock(mutex_);
                    SetProgressError(&progress_, error);
                }
                else
                {
                    const std::string text = CleanTranscribedText(ocr);
                    if (!text.empty() && !has_tag(text) && library->AddTag(sticker.id, text, TagSource::Ocr, false))
                        tagged = true;
                }

                if (cancel_.load())
                    break;
                std::string emotion;
                if (!RequestChatCompletion(settings, kEmotionPrompt, data_url, kMaxEmotionTokens, &emotion, &error,
                                           &abort_))
                {
                    failed = true;
                    std::lock_guard lock(mutex_);
                    SetProgressError(&progress_, error);
                }
                else
                {
                    for (const std::string &word : ParseEmotionWords(emotion))
                    {
                        if (!has_tag(word) && library->AddTag(sticker.id, word, TagSource::AiEmotion, false))
                            tagged = true;
                    }
                }
            }
            std::lock_guard lock(mutex_);
            ++progress_.done;
            if (tagged)
                ++progress_.tagged;
            if (failed)
                ++progress_.failed;
        }
    }
    catch (const std::exception &exception)
    {
        std::lock_guard lock(mutex_);
        SetProgressError(&progress_, exception.what());
    }
    catch (...)
    {
        std::lock_guard lock(mutex_);
        SetProgressError(&progress_, "自动标注失败");
    }
    std::lock_guard lock(mutex_);
    progress_.running = false;
}
} // namespace stickers::autotag
