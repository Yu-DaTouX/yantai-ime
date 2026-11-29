#include <winsock2.h>
#include <ws2tcpip.h>

#include "stickers/sticker_auto_tag.h"
#include "tests/includes/test_framework.h"
#include "tests/includes/test_utf8_path.h"

#include <nlohmann/json.hpp>
#include <wincodec.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <thread>
#include <string>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using nlohmann::json;

bool EnsureCom()
{
    static const HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE;
}

std::vector<std::uint8_t> Base64Decode(const std::string &text)
{
    const auto value = [](char ch) -> int {
        if (ch >= 'A' && ch <= 'Z')
            return ch - 'A';
        if (ch >= 'a' && ch <= 'z')
            return ch - 'a' + 26;
        if (ch >= '0' && ch <= '9')
            return ch - '0' + 52;
        if (ch == '+')
            return 62;
        if (ch == '/')
            return 63;
        return -1;
    };
    std::vector<std::uint8_t> bytes;
    int buffer = 0;
    int bits = 0;
    for (const char ch : text)
    {
        if (ch == '=')
            break;
        const int digit = value(ch);
        if (digit < 0)
            continue;
        buffer = (buffer << 6) | digit;
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            bytes.push_back(static_cast<std::uint8_t>((buffer >> bits) & 0xFF));
        }
    }
    return bytes;
}

// 写一张 32bppBGRA PNG，alpha 由调用方决定。
void WritePng(const fs::path &path, int width, int height, std::uint8_t blue, std::uint8_t green, std::uint8_t red,
              std::uint8_t alpha)
{
    REQUIRE(EnsureCom());
    ComPtr<IWICImagingFactory> factory;
    REQUIRE(
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))));
    ComPtr<IWICStream> stream;
    REQUIRE(SUCCEEDED(factory->CreateStream(&stream)));
    REQUIRE(SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)));
    ComPtr<IWICBitmapEncoder> encoder;
    REQUIRE(SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)));
    REQUIRE(SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)));
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    REQUIRE(SUCCEEDED(encoder->CreateNewFrame(&frame, &properties)));
    REQUIRE(SUCCEEDED(frame->Initialize(properties.Get())));
    REQUIRE(SUCCEEDED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height))));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    REQUIRE(SUCCEEDED(frame->SetPixelFormat(&format)));
    std::vector<std::uint8_t> bgra(static_cast<size_t>(width) * height * 4);
    for (size_t i = 0; i < bgra.size(); i += 4)
    {
        bgra[i] = blue;
        bgra[i + 1] = green;
        bgra[i + 2] = red;
        bgra[i + 3] = alpha;
    }
    REQUIRE(SUCCEEDED(frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(width) * 4,
                                         static_cast<UINT>(bgra.size()), bgra.data())));
    REQUIRE(SUCCEEDED(frame->Commit()));
    REQUIRE(SUCCEEDED(encoder->Commit()));
}

struct Workspace
{
    fs::path root;
    Workspace()
    {
        root = test::TempRoot() / "sticker_auto_tag";
        std::error_code error;
        fs::remove_all(root, error);
        fs::create_directories(root, error);
    }
    ~Workspace()
    {
        std::error_code error;
        fs::remove_all(root, error);
    }
};
} // namespace

TEST_CASE(auto_tag_parse_chat_response_reads_message_content)
{
    const std::string response = R"({"choices":[{"message":{"content":"ありがとう"}}]})";
    std::string content;
    std::string error;
    REQUIRE(stickers::autotag::ParseChatResponse(response, &content, &error));
    REQUIRE_EQ(content, "ありがとう");

    // 分段 content：只拼文本段。
    const std::string parts =
        R"({"choices":[{"message":{"content":[{"type":"text","text":"おはよう"},{"type":"image_url"}]}}]})";
    REQUIRE(stickers::autotag::ParseChatResponse(parts, &content, &error));
    REQUIRE_EQ(content, "おはよう");
}

TEST_CASE(auto_tag_parse_chat_response_reports_errors)
{
    std::string content;
    std::string error;
    REQUIRE(!stickers::autotag::ParseChatResponse("not json", &content, &error));
    REQUIRE(!error.empty());
    REQUIRE(!stickers::autotag::ParseChatResponse(R"({"error":{"message":"model not found"}})", &content, &error));
    REQUIRE_EQ(error, "model not found");
    REQUIRE(!stickers::autotag::ParseChatResponse(R"({"choices":[]})", &content, &error));
    REQUIRE(!error.empty());
}

TEST_CASE(auto_tag_clean_transcribed_text_trims_quotes_and_spaces)
{
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText("  「おはよう」\n"), "おはよう");
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText("ありがとう\nございます"), "ありがとう ございます");
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText("  "), "");
}

TEST_CASE(auto_tag_clean_transcribed_text_rejects_no_text_and_repetition)
{
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText("无"), "");
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText("无。"), "");
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText("あああああああ"), ""); // 连续 7 个
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText("ああああああ"), "ああああああ");
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText(std::string(41, 'a')), "");
    std::string forty;
    for (int i = 0; i < 40; ++i)
        forty.push_back(i % 2 == 0 ? 'a' : 'b');
    REQUIRE_EQ(stickers::autotag::CleanTranscribedText(forty), forty);
}

TEST_CASE(auto_tag_emotion_words_are_filtered_to_the_list)
{
    const auto words = stickers::autotag::ParseEmotionWords("开心、害羞、喜欢");
    REQUIRE_EQ(words.size(), 2u); // 小模型爱多给词，只留前两个
    REQUIRE_EQ(words[0], "开心");
    REQUIRE_EQ(words[1], "害羞");

    const auto punctuated = stickers::autotag::ParseEmotionWords("「生气」，无语。");
    REQUIRE_EQ(punctuated.size(), 2u);
    REQUIRE_EQ(punctuated[0], "生气");
    REQUIRE_EQ(punctuated[1], "无语");

    const auto filtered = stickers::autotag::ParseEmotionWords("开心、胡说、可爱、难过、震惊");
    REQUIRE_EQ(filtered.size(), 2u); // 只留词表内、最多两个；「可爱」是外观不是情绪，不在词表里
    REQUIRE_EQ(filtered[0], "开心");
    REQUIRE_EQ(filtered[1], "难过");

    REQUIRE(stickers::autotag::ParseEmotionWords("这不是一个情绪词").empty());

    // 先描述后下结论：描述里出现的词不算，只认「情绪：」后面的。
    const auto described = stickers::autotag::ParseEmotionWords("图中人物低着头，似乎在表达期待或害羞。\n\n情绪：委屈");
    REQUIRE_EQ(described.size(), 1u);
    REQUIRE_EQ(described[0], "委屈");
}

TEST_CASE(auto_tag_request_body_is_openai_compatible)
{
    const std::string body =
        stickers::autotag::BuildChatRequestBody("qwen3-vl", "只抄写", "data:image/png;base64,AAAA", 96);
    const json parsed = json::parse(body);
    REQUIRE_EQ(parsed["model"].get<std::string>(), "qwen3-vl");
    REQUIRE_EQ(parsed["temperature"].get<double>(), 0.2);
    REQUIRE_EQ(parsed["max_tokens"].get<int>(), 96);
    const json &content = parsed["messages"][0]["content"];
    REQUIRE_EQ(content.size(), 2u);
    REQUIRE_EQ(content[0]["text"].get<std::string>(), "只抄写");
    REQUIRE_EQ(content[1]["image_url"]["url"].get<std::string>(), "data:image/png;base64,AAAA");

    // llama-server 不看模型名：留空时不要发一个空 model 字段。
    const json without_model = json::parse(stickers::autotag::BuildChatRequestBody("", "判情绪", "data:,", 32));
    REQUIRE(!without_model.contains("model"));
}

TEST_CASE(auto_tag_base64_round_trips)
{
    const std::vector<std::uint8_t> bytes = {0, 1, 2, 250, 251, 252, 253};
    const std::string encoded = stickers::autotag::Base64Encode(bytes);
    REQUIRE_EQ(encoded, "AAEC+vv8/Q==");
    REQUIRE(Base64Decode(encoded) == bytes);
}

TEST_CASE(auto_tag_image_data_url_composites_transparency_on_white)
{
    Workspace workspace;
    const fs::path source = workspace.root / L"transparent.png";
    WritePng(source, 8, 8, 255, 0, 0, 0); // 全透明
    std::string data_url;
    std::string error;
    REQUIRE(stickers::autotag::EncodeImageDataUrl(source, &data_url, &error));
    constexpr char prefix[] = "data:image/png;base64,";
    REQUIRE(data_url.rfind(prefix, 0) == 0);
    const std::vector<std::uint8_t> png = Base64Decode(data_url.substr(sizeof(prefix) - 1));
    REQUIRE(!png.empty());
    const fs::path encoded_path = workspace.root / L"encoded.png";
    {
        std::ofstream out(encoded_path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(png.data()), static_cast<std::streamsize>(png.size()));
    }

    REQUIRE(EnsureCom());
    ComPtr<IWICImagingFactory> factory;
    REQUIRE(
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))));
    ComPtr<IWICBitmapDecoder> decoder;
    REQUIRE(SUCCEEDED(factory->CreateDecoderFromFilename(encoded_path.c_str(), nullptr, GENERIC_READ,
                                                         WICDecodeMetadataCacheOnDemand, &decoder)));
    ComPtr<IWICBitmapFrameDecode> frame;
    REQUIRE(SUCCEEDED(decoder->GetFrame(0, &frame)));
    ComPtr<IWICFormatConverter> converter;
    REQUIRE(SUCCEEDED(factory->CreateFormatConverter(&converter)));
    REQUIRE(SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr,
                                            0.0, WICBitmapPaletteTypeMedianCut)));
    UINT width = 0;
    UINT height = 0;
    REQUIRE(SUCCEEDED(converter->GetSize(&width, &height)));
    REQUIRE_EQ(width, 8u);
    REQUIRE_EQ(height, 8u);
    std::vector<std::uint8_t> bgr(static_cast<size_t>(width) * height * 3);
    REQUIRE(SUCCEEDED(converter->CopyPixels(nullptr, width * 3, static_cast<UINT>(bgr.size()), bgr.data())));
    // 白底：三个通道都是 255。
    REQUIRE_EQ(static_cast<int>(bgr[0]), 255);
    REQUIRE_EQ(static_cast<int>(bgr[1]), 255);
    REQUIRE_EQ(static_cast<int>(bgr[2]), 255);
}

TEST_CASE(auto_tag_image_data_url_scales_longest_edge)
{
    Workspace workspace;
    const fs::path source = workspace.root / L"wide.png";
    WritePng(source, 1024, 300, 10, 20, 30, 255);
    std::string data_url;
    std::string error;
    REQUIRE(stickers::autotag::EncodeImageDataUrl(source, &data_url, &error));
    const std::vector<std::uint8_t> png = Base64Decode(data_url.substr(22));
    const fs::path encoded_path = workspace.root / L"wide-encoded.png";
    {
        std::ofstream out(encoded_path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(png.data()), static_cast<std::streamsize>(png.size()));
    }
    REQUIRE(EnsureCom());
    ComPtr<IWICImagingFactory> factory;
    REQUIRE(
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))));
    ComPtr<IWICBitmapDecoder> decoder;
    REQUIRE(SUCCEEDED(factory->CreateDecoderFromFilename(encoded_path.c_str(), nullptr, GENERIC_READ,
                                                         WICDecodeMetadataCacheOnDemand, &decoder)));
    ComPtr<IWICBitmapFrameDecode> frame;
    REQUIRE(SUCCEEDED(decoder->GetFrame(0, &frame)));
    UINT width = 0;
    UINT height = 0;
    REQUIRE(SUCCEEDED(frame->GetSize(&width, &height)));
    REQUIRE_EQ(width, 512u);
    REQUIRE_EQ(height, 150u);
}

TEST_CASE(auto_tag_needs_auto_tag_skips_existing_ocr_and_emotion)
{
    stickers::Sticker sticker;
    REQUIRE(stickers::autotag::NeedsAutoTag(sticker));
    sticker.tags.push_back({"手工", "", "", stickers::TagSource::Manual, true, 1.0});
    REQUIRE(stickers::autotag::NeedsAutoTag(sticker));
    sticker.tags.push_back({"ありがとう", "", "", stickers::TagSource::Ocr, false, 0.8});
    REQUIRE(!stickers::autotag::NeedsAutoTag(sticker));

    stickers::Sticker emotion;
    emotion.tags.push_back({"害羞", "", "", stickers::TagSource::AiEmotion, false, 0.25});
    REQUIRE(!stickers::autotag::NeedsAutoTag(emotion));
}

// 本地端口只 listen、不 accept 也不回包，WinHTTP 会停在等响应上；Cancel 必须关掉句柄让线程在 2 秒内退出。
TEST_CASE(auto_tag_cancel_aborts_blocked_http_request)
{
    WSADATA winsock{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &winsock) == 0);
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(listener != INVALID_SOCKET);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    REQUIRE(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    int length = sizeof(address);
    REQUIRE(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);
    REQUIRE(listen(listener, SOMAXCONN) == 0);

    Workspace workspace;
    const fs::path image = workspace.root / L"blocked.png";
    WritePng(image, 8, 8, 10, 20, 30, 255);
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root, workspace.root / L"others.db"));
    REQUIRE_EQ(library.ImportFiles({image}, "cancel").imported, 1);

    stickers::autotag::Settings settings;
    settings.endpoint = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/v1";
    stickers::autotag::Job &job = stickers::autotag::Job::Shared();
    REQUIRE(job.Start(settings, library));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    REQUIRE(job.Snapshot().running);
    const auto started = std::chrono::steady_clock::now();
    job.Cancel();
    bool stopped = false;
    while (std::chrono::steady_clock::now() - started < std::chrono::seconds(2))
    {
        if (!job.Snapshot().running)
        {
            stopped = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(stopped);
    REQUIRE(job.Snapshot().cancel_requested);

    closesocket(listener);
    WSACleanup();
    library.Close();
}
