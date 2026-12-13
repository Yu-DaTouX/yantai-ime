#include "recognition.h"
#include "activity.h"
#include <chrono>
#include <fstream>
#include <iostream>

// Manual integration probe. Only run against an isolated copy of the store.
int wmain(int argc, wchar_t **argv)
{
    const auto dir = _wgetenv(L"YAN_SPEECH_DIR");
    if (argc != 4 || !dir || !*dir)
        return 2;
    std::vector<float> samples(65 * speech::rate, 0.5f);
    std::fill(samples.begin() + 26 * speech::rate, samples.begin() + 27 * speech::rate, 0.f);
    auto cut = speech::SegmentEnd(samples, 0);
    if (cut < 26 * speech::rate || cut > 27 * speech::rate ||
        speech::SegmentEnd(samples, cut) > cut + 30 * speech::rate)
        return 3;
    std::ifstream file(std::filesystem::path(argv[2]), std::ios::binary);
    std::vector<float> pcm;
    float value;
    while (file.read(reinterpret_cast<char *>(&value), sizeof(value)))
        pcm.push_back(value);
    if (pcm.empty())
        return 4;
    speech::Activity activity;
    if (_wgetenv(L"SPEECH_PROBE_VAD"))
    {
        if (!activity.Start(argv[1]))
            return 5;
        std::vector<float> recorded;
        for (size_t i = 0; i < pcm.size(); i += 640)
        {
            recorded.insert(recorded.end(), pcm.begin() + i, pcm.begin() + (std::min)(i + 640, pcm.size()));
            if (!activity.Feed(recorded))
                return 6;
            if (activity.Stopped())
                break;
        }
        if (!activity.Feed(recorded, true))
            return 7;
        std::cout << "voice_ms=" << activity.LastVoice() / 16 << " stop_ms=" << recorded.size() / 16 << std::endl;
        pcm = activity.Snapshot(recorded);
        if (pcm.empty())
            return 8;
    }
    speech::Decoder decoder;
    const bool qwen = std::wstring(argv[3]) == L"qwen";
    if (_wgetenv(L"SPEECH_PROBE_PREVIEW"))
    {
        using namespace std::chrono;
        for (size_t n = speech::rate / 2; n < pcm.size(); n += speech::rate / 2)
        {
            const auto start = steady_clock::now();
            auto draft = decoder.Update({pcm.begin(), pcm.begin() + n}, qwen, argv[1], false);
            std::cout << n * 1000 / speech::rate << "ms +"
                      << duration_cast<milliseconds>(steady_clock::now() - start).count() << "ms "
                      << std::filesystem::path(draft.text).u8string() << std::endl;
        }
    }
    auto result = decoder.Update(pcm, qwen, argv[1], true);
    std::cout << std::filesystem::path(result.error.empty() ? result.text : result.error).u8string() << std::endl;
    return result.error.empty() ? 0 : 1;
}
