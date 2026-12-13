#pragma once
#include <filesystem>
#include <memory>
#include <vector>

namespace speech
{
// Per-recording streaming speech detector. Sample positions stay relative to
// the original audio, including gaps, so the decoder can keep its stable prefix.
class Activity
{
  public:
    Activity();
    ~Activity();
    bool Start(const std::filesystem::path &runtime, const std::string &sensitivity = "normal");
    bool Feed(const std::vector<float> &pcm, bool flush = false);
    bool Stopped(int pauseMs = 1600) const;
    size_t LastVoice() const;
    std::vector<float> Snapshot(const std::vector<float> &pcm) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace speech
