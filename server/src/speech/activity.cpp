#define NOMINMAX
#include "activity.h"
#include "recognition.h"
#include <windows.h>
#include <vad.h>
#include <algorithm>

namespace speech
{
struct Activity::Impl
{
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> library{nullptr, FreeLibrary};
    std::unique_ptr<transcribe_model, decltype(&transcribe_model_free)> model{nullptr, nullptr};
    std::unique_ptr<transcribe_vad_session, decltype(&transcribe_vad_session_free)> session{nullptr, nullptr};
    decltype(&transcribe_vad_stream_feed) feed{};
    decltype(&transcribe_vad_stream_flush) flush{};
    decltype(&transcribe_vad_result_init) init{};
    decltype(&transcribe_vad_get_result) result{};
    decltype(&transcribe_vad_probs) probs{};
    size_t consumed{}, run{};
    float attack = 0.58f, release = 0.34f;
    size_t frames = 3;
    struct Span
    {
        size_t start, end;
    };
    std::vector<Span> voice;
    bool Load(const std::filesystem::path &runtime)
    {
        library.reset(LoadLibraryExW((runtime / L"transcribe.dll").c_str(), nullptr,
                                     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (!library)
            return false;
#define LOAD(fn)                                                                                                       \
    auto fn = reinterpret_cast<decltype(&::transcribe_##fn)>(GetProcAddress(library.get(), "transcribe_" #fn));        \
    if (!fn)                                                                                                           \
    return false
        LOAD(init_backends);
        LOAD(model_load_params_init);
        LOAD(model_load_file);
        LOAD(model_free);
        LOAD(vad_session_init);
        LOAD(vad_session_params_init);
        LOAD(vad_session_free);
        LOAD(vad_stream_feed);
        LOAD(vad_stream_flush);
        LOAD(vad_result_init);
        LOAD(vad_get_result);
        LOAD(vad_probs);
#undef LOAD
        if (init_backends(runtime.u8string().c_str()))
            return false;
        transcribe_model_load_params params;
        model_load_params_init(&params);
        params.backend = TRANSCRIBE_BACKEND_CPU;
        transcribe_model *raw = nullptr;
        if (model_load_file((runtime / L"silero-vad-v6.2-F32.gguf").u8string().c_str(), &params, &raw))
            return false;
        model = {raw, model_free};
        transcribe_vad_session_params options;
        vad_session_params_init(&options);
        options.n_threads = 1;
        transcribe_vad_session *handle = nullptr;
        if (vad_session_init(raw, &options, &handle))
            return false;
        session = {handle, vad_session_free};
        feed = vad_stream_feed;
        flush = vad_stream_flush;
        init = vad_result_init;
        result = vad_get_result;
        probs = vad_probs;
        return true;
    }
    bool Scores()
    {
        transcribe_vad_result r;
        init(&r);
        if (result(session.get(), &r))
            return false;
        auto p = probs(session.get());
        if (r.n_probs && !p)
            return false;
        // Silero v6.2 scores 512 samples per frame. Three consecutive frames
        // reject isolated clicks; a lower release threshold keeps quiet syllables.
        constexpr size_t frame = 512;
        for (int i = 0; i < r.n_probs; ++i)
        {
            if (p[i] < (run ? release : attack))
            {
                run = 0;
                continue;
            }
            if (++run < frames)
                continue;
            size_t end = std::min(consumed, static_cast<size_t>(r.first_frame + i + 1) * frame);
            size_t start = end - std::min(end, frames * frame);
            if (voice.empty() || start > voice.back().end + rate / 4)
                voice.push_back({start, end});
            else
                voice.back().end = end;
        }
        return true;
    }
};
Activity::Activity() : impl(std::make_unique<Impl>())
{
}
Activity::~Activity() = default;
bool Activity::Start(const std::filesystem::path &runtime, const std::string &sensitivity)
{
    if (sensitivity == "quiet")
    {
        impl->attack = 0.38f;
        impl->release = 0.22f;
    }
    else if (sensitivity == "strict")
    {
        impl->attack = 0.78f;
        impl->release = 0.50f;
        impl->frames = 5;
    }
    return impl->Load(runtime);
}
bool Activity::Feed(const std::vector<float> &pcm, bool flush)
{
    auto &s = *impl;
    if (pcm.size() > s.consumed)
    {
        if (s.feed(s.session.get(), pcm.data() + s.consumed, static_cast<int>(pcm.size() - s.consumed)))
            return false;
        s.consumed = pcm.size();
        if (!s.Scores())
            return false;
    }
    return !flush || (!s.flush(s.session.get()) && s.Scores());
}
size_t Activity::LastVoice() const
{
    return impl->voice.empty() ? 0 : impl->voice.back().end;
}
bool Activity::Stopped(int pauseMs) const
{
    return pauseMs > 0 && LastVoice() && !impl->run &&
           impl->consumed - LastVoice() >= static_cast<size_t>(pauseMs) * rate / 1000;
}
std::vector<float> Activity::Snapshot(const std::vector<float> &pcm) const
{
    if (!LastVoice())
        return {};
    constexpr size_t pad = rate / 5;
    std::vector<float> audio(std::min(pcm.size(), LastVoice() + pad), 0.f);
    for (auto span : impl->voice)
    {
        auto begin = span.start - std::min(span.start, pad);
        std::copy(pcm.begin() + begin, pcm.begin() + std::min(audio.size(), span.end + pad), audio.begin() + begin);
    }
    return audio;
}
} // namespace speech
