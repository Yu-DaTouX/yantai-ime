#pragma once
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace speech
{
constexpr int rate = 16000;
struct Result
{
    std::wstring text;
    std::wstring error;
};
std::filesystem::path Store();
std::wstring ModelError(bool qwen);
size_t SegmentEnd(const std::vector<float> &pcm, size_t start);

// Single consumer. Each snapshot must extend the same recording, never a previous transcript.
class Decoder
{
  public:
    Decoder();
    ~Decoder();
    Result Update(const std::vector<float> &pcm, bool qwen, const std::filesystem::path &runtime, bool final);

  private:
    struct Session;
    std::unique_ptr<Session> session;
};
} // namespace speech
