#pragma once

#include "stickers/sticker_library.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 看图模型自动打标签（OpenAI 兼容接口）。设计稿第 4 节与第 8 节：图片只在本机解码，用户显式
// 打开后才发到配置的接口；每张图问两次（先抄写图中文字、再判情绪），结果一律写 confirmed=false，
// 由用户在设置页「待确认」里过目。已实测 OCR 对手写日系表情图无效，所以这里不做 OCR 组件。
//
// 打字热路径上不跑任何模型：任务只在设置页里手动启动，顺序处理，可取消，进度就地查询。
namespace stickers::autotag
{
// 接口配置。API Key 不进 config.toml，单独存 Windows 凭据管理器。
struct Settings
{
    std::string endpoint; // OpenAI 兼容地址，如 http://127.0.0.1:8080/v1；空串，Start 会直接拒绝
    std::string model;    // 模型名，可空（llama-server 不看）
    std::string api_key;  // 空串表示不带 Authorization
};

struct Progress
{
    bool running = false;
    bool cancel_requested = false;
    int total = 0;  // 本次要处理的图数
    int done = 0;   // 已处理完（无论成功失败）
    int tagged = 0; // 至少写进一个标签的图数
    int failed = 0; // 至少有一次请求失败的图数
    std::string last_error;
};

// 两步提示词（任务 A 的 a、b 两步），测试与请求都用这一份。
extern const char *const kTranscribePrompt;
extern const char *const kEmotionPrompt;
const std::vector<std::string> &EmotionWords();

// ---- 纯逻辑：不碰网络、不碰磁盘，单测直接验 ----
// OpenAI chat/completions 请求体；model 为空时不带 "model" 字段。
std::string BuildChatRequestBody(const std::string &model, const std::string &prompt, const std::string &image_data_url,
                                 int max_tokens);
// 从响应 JSON 里取 choices[0].message.content（字符串，或 [{"type":"text","text":...}] 数组）。
bool ParseChatResponse(const std::string &body, std::string *content, std::string *error);
// 抄写结果清洗：去空白与首尾引号；「无」、复读、超长一律返回空串（当作这张图没有文字）。
std::string CleanTranscribedText(const std::string &raw);
bool LooksRepeated(const std::string &text); // 同一字符连续超过 6 次，或超过 40 个字符
// 只留下情绪词表里的词；按出现顺序去重，最多 2 个。
std::vector<std::string> ParseEmotionWords(const std::string &answer);
std::string Base64Encode(const std::vector<std::uint8_t> &bytes);
// 解码文件、合成到白底、最长边缩到 512 像素以内，再编码成 PNG data URL。
bool EncodeImageDataUrl(const std::filesystem::path &path, std::string *data_url, std::string *error);
// 是否需要自动标注：没有任何 ocr / ai_emotion 标签。
bool NeedsAutoTag(const Sticker &sticker);

// ---- 网络与凭据 ----
// 让 Job::Cancel 能从另一个线程中止阻塞中的 WinHTTP 调用。请求线程创建句柄后登记；
// 句柄从槽里被谁取走就由谁关闭：Cancel 取走并关闭，请求线程在 Release 返回 false 时不要再碰它。
// 句柄用 void* 是为了不把 winhttp.h 带进这个头文件，实际类型是 HINTERNET。
class RequestAbort
{
  public:
    RequestAbort() = default;
    ~RequestAbort();
    RequestAbort(const RequestAbort &) = delete;
    RequestAbort &operator=(const RequestAbort &) = delete;

    void Cancel();
    // 上一轮线程已经 join 后，重新开始前清掉取消状态。
    void Reset();
    bool Cancelled() const;

    bool AttachSession(void *session);
    bool AttachRequest(void *request);
    bool ReleaseSession(void *session);
    bool ReleaseRequest(void *request);

  private:
    mutable std::mutex mutex_;
    void *session_ = nullptr;
    void *request_ = nullptr;
    bool cancelled_ = false;
};

// POST {endpoint}/chat/completions；超时 60 秒；代理走 [network] 配置。abort 非空时把句柄登记进去，
// 供 Job::Cancel 中止。
bool RequestChatCompletion(const Settings &settings, const std::string &prompt, const std::string &image_data_url,
                           int max_tokens, std::string *content, std::string *error, RequestAbort *abort = nullptr);
// 凭据管理器目标名固定为 "MetasequoiaIme/stickers-auto-tag"。SaveApiKey("") 删除。
bool ReadApiKey(std::string *api_key);
bool SaveApiKey(const std::string &api_key);

// 后台任务：只处理「还没有任何 ocr / ai_emotion 标签」的图，单线程顺序跑，已有标签不覆盖。
// 一个进程里只有一个任务；Job 持有线程，析构时先 Cancel（关掉阻塞中的 WinHTTP 句柄）再 join，
// 所以 Job::Shared() 会先构造 StickerLibrary::Shared()，保证库的 static 在 Job 之后析构。
class Job
{
  public:
    static Job &Shared();

    bool Start(const Settings &settings, StickerLibrary &library);
    void Cancel();
    Progress Snapshot() const;

    Job(const Job &) = delete;
    Job &operator=(const Job &) = delete;
    ~Job();

  private:
    Job() = default;
    void Run(Settings settings, StickerLibrary *library);

    mutable std::mutex mutex_;
    Progress progress_;
    std::atomic<bool> cancel_{false};
    RequestAbort abort_;
    std::thread thread_;
};
} // namespace stickers::autotag
