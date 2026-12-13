#pragma once
#include <toml++/toml.h>
#include <string>

namespace speech
{
struct Options
{
    std::string model = "sensevoice-small";
    std::string sensitivity = "normal";
    int pauseMs = 1600;
    bool preview = true;
    bool enterCommit = true;
    bool autoCommit = false;
    bool trimPeriod = false;

    static bool ValidPause(int ms)
    {
        return ms == 0 || ms == 1000 || ms == 1600 || ms == 2400 || ms == 3500;
    }
    static bool ValidModel(const std::string &value)
    {
        return value == "sensevoice-small" || value == "qwen3-asr-0.6b";
    }
    static bool ValidSensitivity(const std::string &value)
    {
        return value == "normal" || value == "quiet" || value == "strict";
    }
    static Options Read(const toml::table &table)
    {
        Options result;
        const auto section = table["speech"];
        auto model = section["model"].value<std::string>();
        if (model && ValidModel(*model))
            result.model = *model;
        auto mode = section["sensitivity"].value<std::string>();
        if (mode && ValidSensitivity(*mode))
            result.sensitivity = *mode;
        int ms = section["pause_ms"].value_or(result.pauseMs);
        if (ValidPause(ms))
            result.pauseMs = ms;
        result.preview = section["preview"].value_or(result.preview);
        result.enterCommit = section["enter_commit"].value_or(result.enterCommit);
        result.autoCommit = section["auto_commit"].value_or(result.autoCommit);
        result.trimPeriod = section["trim_period"].value_or(result.trimPeriod);
        return result;
    }
};
} // namespace speech
