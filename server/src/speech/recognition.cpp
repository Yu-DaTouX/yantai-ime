#include "recognition.h"
#include <windows.h>
#include <bcrypt.h>
#include <transcribe.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <memory>

namespace speech
{
namespace fs = std::filesystem;
namespace
{
using Json = nlohmann::json;
struct Model
{
    const char *file;
    uintmax_t bytes;
    const char *sha;
};
constexpr Model catalog[] = {
    {"SenseVoiceSmall-Q8_0.gguf", 252684608, "6c759ee4c9748c9b3f7a5a60ca74f0f7e685fb9d45d1378fce7cfd62f59adf29"},
    {"Qwen3-ASR-0.6B-Q8_0.gguf", 850423456, "f081b2d5e23bd669d92cc331d722a8a0681943b8e6f34b48996fd5c319b5acd8"}};
Json Read(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return Json::parse(in);
}
void Write(const fs::path &p, const Json &data, bool replace)
{
    fs::create_directories(p.parent_path());
    unsigned long long nonce{};
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&nonce), sizeof(nonce), BCRYPT_USE_SYSTEM_PREFERRED_RNG))
        throw L"无法创建模型记录";
    auto tmp = p;
    tmp += L"." + std::to_wstring(nonce) + L".tmp";
    std::ofstream out(tmp, std::ios::binary);
    out << data.dump(2);
    out.close();
    if (!out || !MoveFileExW(tmp.c_str(), p.c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0))
    {
        DeleteFileW(tmp.c_str());
        if (replace || !fs::exists(p))
            throw L"无法保存模型记录";
    }
}
void CheckFormat(const fs::path &root)
{
    const auto index = root / L"speech-store.json";
    if (fs::exists(index) && Read(index).at("format") != 1)
        throw L"模型目录版本不兼容，请升级输入法";
}
void Claim(const fs::path &root, const Model &model)
{
    auto index = root / L"speech-store.json";
    if (!fs::exists(index))
        Write(index, {{"format", 1}}, false);
    CheckFormat(root);
    auto file = root / L"holders/yantai-ime.json";
    Json data = {{"format", 1}, {"app", "yantai-ime"}, {"models", Json::array()}};
    if (fs::exists(file))
        data = Read(file);
    if (data.at("format") != 1 || data.at("app") != "yantai-ime" || !data.at("models").is_array())
        throw L"输入法模型记录异常";
    auto &models = data.at("models");
    if (std::find(models.begin(), models.end(), model.file) == models.end())
    {
        models.push_back(model.file);
        Write(file, data, true);
    }
}
fs::path Validate(const fs::path &root, const Model &m)
{
    CheckFormat(root);
    auto path = root / L"models" / m.file;
    if (!fs::is_regular_file(path))
        throw L"请先在砚中下载本地语音模型";
    if (fs::file_size(path) != m.bytes)
        throw L"未找到完整模型，请检查 yan-speech";
    auto side = path;
    side += L".json";
    if (fs::exists(side))
    {
        const auto j = Read(side);
        if (j.at("file") != m.file || j.at("bytes") != m.bytes || j.at("sha256") != m.sha)
            throw L"模型说明与本机目录不匹配";
    }
    return path;
}
void Verify(const fs::path &path, const Model &model)
{
    BCRYPT_HASH_HANDLE raw{};
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &raw, nullptr, 0, nullptr, 0, 0))
        throw L"无法校验模型";
    std::unique_ptr<void, decltype(&BCryptDestroyHash)> hash(raw, BCryptDestroyHash);
    std::ifstream in(path, std::ios::binary);
    std::array<unsigned char, 65536> buf;
    while (in.read(reinterpret_cast<char *>(buf.data()), buf.size()) || in.gcount())
        if (BCryptHashData(raw, buf.data(), static_cast<ULONG>(in.gcount()), 0))
            throw L"读取模型失败";
    unsigned char bytes[32];
    if (!in.eof() || BCryptFinishHash(raw, bytes, sizeof(bytes), 0))
        throw L"无法校验模型";
    std::string digest;
    for (auto b : bytes)
    {
        constexpr char hex[] = "0123456789abcdef";
        digest += hex[b >> 4];
        digest += hex[b & 15];
    }
    if (digest != model.sha)
        throw L"模型校验失败，请重新获取";
}
} // namespace
fs::path Store()
{
    if (auto v = _wgetenv(L"YAN_SPEECH_DIR"); v && *v)
        return v;
    if (auto v = _wgetenv(L"LOCALAPPDATA"); v && *v)
        return fs::path(v) / L"yan-speech";
    throw L"找不到本地模型目录";
}
std::wstring ModelError(bool qwen)
{
    try
    {
        Validate(Store(), catalog[qwen]);
    }
    catch (const wchar_t *message)
    {
        return message;
    }
    catch (...)
    {
        return L"共享模型目录异常，请检查文件与权限";
    }
    return {};
}
// Prefer a quiet 200 ms window near the limit; never drop or overlap samples.
size_t SegmentEnd(const std::vector<float> &pcm, size_t start)
{
    if (pcm.size() - start <= 30 * rate)
        return pcm.size();
    size_t best = start + 30 * rate;
    double low = 1e100;
    for (size_t end = start + 30 * rate; end >= start + 23 * rate; end -= rate / 10)
    {
        double power = 0;
        for (size_t i = end - rate / 5; i < end; ++i)
            power += pcm[i] * pcm[i];
        if (power < low)
        {
            low = power;
            best = end - rate / 10;
        }
    }
    return best;
}
namespace
{
struct Slice
{
    size_t begin{}, end{}, next{};
    bool sentence{};
};
// Require sustained speech on both sides of a pause. A breath inside a word
// must not freeze a tentative recognition or cut off the next consonant.
Slice NextSlice(const std::vector<float> &pcm, size_t start)
{
    constexpr size_t frame = rate / 50;
    size_t first = pcm.size(), last = 0, quiet = 0, resumed = 0, active = 0;
    const auto limit = (std::min)(pcm.size(), start + 30 * rate);
    float noise = 0.0008f;
    for (size_t i = start; i + frame <= limit; i += frame)
    {
        float energy = 0;
        for (size_t j = i; j < i + frame; ++j)
            energy += pcm[j] * pcm[j];
        float level = std::sqrt(energy / frame);
        float threshold = std::clamp(noise * 2.6f, 0.0025f, 0.012f);
        if (level < threshold)
        {
            noise += 0.075f * (level - noise);
            if (!resumed)
                ++quiet;
            continue;
        }
        if (active >= 10 && (quiet >= 37 || (i - start >= 10 * rate && quiet >= 22)))
        {
            if (++resumed < 3)
                continue;
            return {first, last + rate / 5, last + quiet * frame - rate / 5, quiet >= 57};
        }
        if (!active)
            first = (std::max)(start, i - (std::min)(i, size_t(rate / 5)));
        last = i + frame;
        ++active;
        quiet = 0;
    }
    if (pcm.size() - start > 30 * rate)
    {
        auto end = SegmentEnd(pcm, start);
        return {active >= 3 ? (std::min)(first, end) : end, end, end, false};
    }
    if (active < 3)
        return {};
    return {first, (std::min)(pcm.size(), last + rate / 4), 0, false};
}
void Append(std::wstring &out, std::wstring part, bool sentence)
{
    auto begin = part.find_first_not_of(L" \t\r\n");
    if (begin == std::wstring::npos)
        return;
    // A noise-only decode can consist entirely of punctuation. Reject it
    // before joining so it cannot add a separator to real preceding speech.
    std::vector<WORD> types(part.size());
    if (!GetStringTypeW(CT_CTYPE1, part.data(), static_cast<int>(part.size()), types.data()) ||
        std::none_of(types.begin(), types.end(), [](WORD type) { return type & (C1_ALPHA | C1_DIGIT); }))
        return;
    part = part.substr(begin, part.find_last_not_of(L" \t\r\n") - begin + 1);
    if (!out.empty())
    {
        const std::wstring strong = L"！？!?…";
        const std::wstring weak = L"，,。.;；、";
        bool chinese = out.back() > 127 || part.front() > 127;
        if (strong.find(out.back()) == std::wstring::npos &&
            std::wstring(L"：:）”」").find(out.back()) == std::wstring::npos)
        {
            if (weak.find(out.back()) != std::wstring::npos)
                out.pop_back();
            out += chinese ? (sentence ? L"。" : L"，") : (sentence ? L"." : L",");
        }
        if (!chinese)
            out += L' ';
    }
    out += part;
}
} // namespace
struct Decoder::Session
{
    bool qwen;
    size_t offset{};
    std::wstring stable;
    bool sentence{};
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> module{nullptr, FreeLibrary};
    std::unique_ptr<transcribe_session, decltype(&transcribe_session_free)> handle{nullptr, nullptr};
    decltype(&transcribe_run) execute{};
    decltype(&transcribe_full_text) output{};
    Session(bool useQwen, const fs::path &runtime) : qwen(useQwen)
    {
        auto root = Store();
        const auto &model = catalog[qwen];
        auto path = Validate(root, model);
        Verify(path, model);
        auto dll = LoadLibraryExW((runtime / L"transcribe.dll").c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll)
            throw L"缺少语音运行库或 VC++ 14.40+";
        module.reset(dll);
#define BIND(fn)                                                                                                       \
    auto fn = reinterpret_cast<decltype(&::transcribe_##fn)>(GetProcAddress(dll, "transcribe_" #fn));                  \
    if (!fn)                                                                                                           \
    throw L"语音运行库版本错误"
        BIND(init_backends);
        BIND(model_load_params_init);
        BIND(open);
        BIND(session_free);
        BIND(run);
        BIND(full_text);
#undef BIND
        if (init_backends(runtime.u8string().c_str()))
            throw L"语音后端初始化失败";
        transcribe_model_load_params params;
        model_load_params_init(&params);
        params.backend = TRANSCRIBE_BACKEND_CPU;
        transcribe_session *raw = nullptr;
        if (open(path.u8string().c_str(), &params, nullptr, &raw))
            throw L"模型加载失败";
        handle = {raw, session_free};
        execute = run;
        output = full_text;
        Claim(root, model);
    }
    std::wstring Decode(const float *pcm, size_t count)
    {
        if (execute(handle.get(), pcm, static_cast<int>(count), nullptr))
            throw L"识别失败，请重试";
        const char *raw = output(handle.get());
        if (!raw)
            return {};
        std::string result(raw);
        int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, result.c_str(), -1, nullptr, 0);
        if (!length)
            throw L"无法读取识别结果";
        std::wstring text(length, L'\\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, result.c_str(), -1, text.data(), length);
        text.pop_back();
        return text;
    }
};
Decoder::Decoder() = default;
Decoder::~Decoder() = default;
Result Decoder::Update(const std::vector<float> &pcm, bool qwen, const fs::path &runtime, bool final)
{
    try
    {
        if (!session || session->qwen != qwen)
        {
            session.reset();
            session = std::make_unique<Session>(qwen, runtime);
        }
        auto &s = *session;
        std::wstring text = s.stable;
        while (s.offset < pcm.size())
        {
            auto slice = NextSlice(pcm, s.offset);
            if (slice.end > slice.begin)
            {
                auto part = s.Decode(pcm.data() + slice.begin, slice.end - slice.begin);
                if (!final && !slice.next && !part.empty() &&
                    std::wstring(L"。.,，").find(part.back()) != std::wstring::npos)
                    part.pop_back();
                Append(text, std::move(part), s.sentence);
            }
            if (!slice.next)
                break;
            s.offset = slice.next;
            s.stable = text;
            s.sentence = slice.sentence;
        }
        if (final && text.empty())
            throw L"没有听清，请重试";
        return {std::move(text), {}};
    }
    catch (const wchar_t *message)
    {
        return {{}, message};
    }
    catch (...)
    {
        return {{}, L"请检查共享模型文件和访问权限"};
    }
}
} // namespace speech
