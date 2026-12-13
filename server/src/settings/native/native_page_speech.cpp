#include "settings/native/native_settings_pages.h"
#include "speech/recognition.h"

namespace native_settings
{
VisualPtr BuildSpeechPage(PageContext &context)
{
    PageBuilder page(L"语音输入");
    Dropdown::Options field;
    field.fixedWidth = 182.0f;
    field.matchToggleWidth = true;
    const bool sense = speech::ModelError(false).empty();
    const bool qwen = speech::ModelError(true).empty();
    auto models = Options({{"sensevoice-small", L"SenseVoice Small"}, {"qwen3-asr-0.6b", L"Qwen3-ASR 0.6B"}});
    models[0].disabled = !sense;
    models[1].disabled = !qwen;
    if (!sense)
        models[0].label += L" · 不可用";
    if (!qwen)
        models[1].label += L" · 不可用";
    const auto status = sense && qwen ? L"SenseVoice 响应更快，Qwen3 适合精细转写"
                        : sense       ? L"当前可用：SenseVoice Small"
                        : qwen        ? L"当前可用：Qwen3-ASR 0.6B"
                                      : L"未找到可用模型，请先在砚中下载";
    page.AddSection(
        MakeRows({MakeRow(L"默认模型", status, BindDropdown(context, "speech.model", std::move(models), field)),
                  MakeRow(L"实时预览", L"边说边显示文字，结束时校正最后一句", BindToggle(context, "speech.preview"))}));

    auto automatic = BindToggle(context, "speech.auto_commit");
    auto pause = BindDropdown(
        context, "speech.pause_ms",
        Options(
            {{"1000", L"1 秒"}, {"1600", L"1.6 秒"}, {"2400", L"2.4 秒"}, {"3500", L"3.5 秒"}, {"0", L"仅手动结束"}}),
        field, ValueKind::Integer, [automatic](const std::string &value) { automatic->SetDisabled(value == "0"); });
    context.OnConfig(
        [&context, automatic]() { automatic->SetDisabled(context.model.GetInt("speech.pause_ms", 1600) == 0); });
    page.AddSection(MakeRows(
        {MakeRow(L"人声检测", L"轻声模式更灵敏，嘈杂模式更严格地过滤杂音",
                 BindDropdown(context, "speech.sensitivity",
                              Options({{"quiet", L"轻声"}, {"normal", L"标准"}, {"strict", L"嘈杂环境"}}), field)),
         MakeRow(L"停说后结束", L"口述时常停顿，可以选更长的等待时间", pause),
         MakeRow(L"停说后直接输入", L"自动结束时跳过确认，写入原输入框", automatic)}));
    page.AddSection(
        MakeRows({MakeRow(L"回车直接输入", L"听写时按回车结束并输入，预览时按回车确认",
                          BindToggle(context, "speech.enter_commit")),
                  MakeRow(L"去掉末尾句号", L"保留句中标点、问号和感叹号", BindToggle(context, "speech.trim_period"))}));
    page.AddSection(
        MakeRow(L"Ctrl + Alt + V  开始或结束听写", L"Esc 取消。仅在本机识别，设置从下次听写起生效。", nullptr));
    return page.Build();
}
} // namespace native_settings
