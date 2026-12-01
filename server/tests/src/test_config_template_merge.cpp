#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "config/ime_config.h"
#include "tests/includes/test_framework.h"
#include <type_traits>
#include <fstream>
#include <iterator>

TEST_CASE(font_fallback_upgrade_preserves_legacy_fonts_and_order)
{
    const std::string next = "[appearance]\nfallback_fonts = [\"Noto Sans SC\", \"Microsoft YaHei\"]\n";
    const std::string old = "[appearance]\nfont = \"SimSun\"\ndefault_font = \"DengXian\"\n";
    const auto migrated = MergeConfigIntoTemplate(next, old, old);
    REQUIRE(migrated.find("[\"SimSun\", \"DengXian\"]") != std::string::npos);
    const std::string custom = "[appearance]\nfallback_fonts = [\n \"Font#1\", # comment\n \"Font]2\"\n]\n";
    REQUIRE(MergeConfigIntoTemplate(next, custom, next).find("Font]2") != std::string::npos);
    REQUIRE(MergeConfigIntoTemplate(next, "[appearance]\nfallback_fonts = []\n", next).find("fallback_fonts = []") !=
            std::string::npos);
}

TEST_CASE(radical_mode_upgrade_inherits_renamed_unicode_mode_switch)
{
    const std::string next = "[utility]\nradical_mode = true\n";
    const std::string old_template = "[utility]\nunicode_mode = true\n";
    // 关掉过旧开关的用户，升级后新开关也是关的；改名不能把 Shift+U 悄悄重新打开。
    REQUIRE(
        MergeConfigIntoTemplate(next, "[utility]\nunicode_mode = false\n", old_template).find("radical_mode = false") !=
        std::string::npos);
    REQUIRE(MergeConfigIntoTemplate(next, old_template, old_template).find("radical_mode = true") != std::string::npos);
    // 已经有新键时以新键为准，残留的旧键不再起作用。
    REQUIRE(MergeConfigIntoTemplate(next, "[utility]\nunicode_mode = false\nradical_mode = true\n", next)
                .find("radical_mode = true") != std::string::npos);
}

TEST_CASE(enumeration_comma_slash_defaults_on_only_for_new_installs)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    // 新装：没有旧配置，出厂模板里 \ 和 / 都开。
    const auto fresh = toml::parse(MergeConfigIntoTemplate(installed, "", ""));
    REQUIRE(fresh["input"]["enumeration_comma_backslash"].value_or(false));
    REQUIRE(fresh["input"]["enumeration_comma_slash"].value_or(false));
    // 升级：旧配置没有这两个键，保持原来只有 \ 出顿号。
    const std::string legacy = "[input]\npaired_punctuation = true\n";
    const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, legacy, legacy));
    REQUIRE(upgraded["input"]["enumeration_comma_backslash"].value_or(false));
    REQUIRE(!upgraded["input"]["enumeration_comma_slash"].value_or(true));
    // 已经有这个键（新装后的下一次升级，或用户在设置页改过）时以用户的值为准。
    const std::string chosen = legacy + "enumeration_comma_slash = true\n";
    REQUIRE(
        toml::parse(MergeConfigIntoTemplate(installed, chosen, installed))["input"]["enumeration_comma_slash"].value_or(
            false));
    const auto again = MergeConfigIntoTemplate(installed, installed, installed);
    REQUIRE(toml::parse(again)["input"]["enumeration_comma_slash"].value_or(false));
}

TEST_CASE(shortcut_config_upgrade_preserves_word_selection_and_adds_defaults)
{
    const std::string old_config =
        "[input]\nword_to_character = true\n\n[keybindings]\nswitch_language_shift = false\n";
    const std::string new_template =
        "[input]\nword_to_character = false\nword_to_character_keys = \"brackets\"\n\n"
        "[keybindings]\nswitch_language_shift = true\ntoggle_character_set_ctrl_shift_f = true\n";
    const auto merged = MergeConfigIntoTemplate(new_template, old_config, "");
    REQUIRE(merged.find("word_to_character = true") != std::string::npos);
    REQUIRE(merged.find("word_to_character_keys = \"brackets\"") != std::string::npos);
    REQUIRE(merged.find("switch_language_shift = false") != std::string::npos);
    REQUIRE(merged.find("toggle_character_set_ctrl_shift_f = true") != std::string::npos);
}

TEST_CASE(commit_pinyin_shortcut_upgrade_adds_default_and_preserves_choice)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const std::string legacy = "[keybindings]\nswitch_language_shift = true\n";
    // 升级：旧配置没有这个键，出厂模板补上默认值，否则模板缺键会让它每次升级都被丢掉。
    const auto added = toml::parse(MergeConfigIntoTemplate(installed, legacy, legacy));
    REQUIRE(added["keybindings"]["commit_pinyin_shift_enter"].value_or(false));
    // 用户在设置页关掉过，升级后必须还是关的。
    const std::string disabled = legacy + "commit_pinyin_shift_enter = false\n";
    const auto merged = toml::parse(MergeConfigIntoTemplate(installed, disabled, legacy));
    REQUIRE(!merged["keybindings"]["commit_pinyin_shift_enter"].value_or(true));
    REQUIRE(merged["keybindings"]["switch_language_shift"].value_or(false));
}

TEST_CASE(input_state_shortcut_upgrade_preserves_custom_and_disabled_bindings)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const std::string legacy = "[keybindings]\nswitch_language_shift = true\n";
    const auto added = toml::parse(MergeConfigIntoTemplate(installed, legacy, legacy));
    for (const auto &definition : FanyImeInputStateShortcuts::Definitions)
    {
        REQUIRE_EQ(added["keybindings"][definition.key].value_or(std::string()),
                   std::string(definition.defaultBinding));
        for (const std::string binding : {"Ctrl+Shift+KeyG", ""})
        {
            const std::string configured = legacy + std::string(definition.key) + " = \"" + binding + "\"\n";
            const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, legacy));
            REQUIRE_EQ(merged["keybindings"][definition.key].value_or(std::string("missing")), binding);
            REQUIRE(merged["keybindings"]["switch_language_shift"].value_or(false));
        }
    }
}

TEST_CASE(config_merge_adds_default_caret_state_indicator)
{
    const std::string template_text = "[general]\nfloating_toolbar = true\ncaret_state_indicator = "
                                      "false\ncaret_state_indicator_position = \"top-left\"\n";
    const std::string old_config = "[general]\nfloating_toolbar = false\n";
    const std::string baseline = "[general]\nfloating_toolbar = true\n";
    const auto merged = MergeConfigIntoTemplate(template_text, old_config, baseline);
    REQUIRE(merged.find("floating_toolbar = false") != std::string::npos);
    REQUIRE(merged.find("caret_state_indicator = false") != std::string::npos);
    REQUIRE(merged.find("caret_state_indicator_position = \"top-left\"") != std::string::npos);
}

TEST_CASE(shipped_caret_indicator_defaults_and_upgrade_behavior)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto working_path =
        std::filesystem::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path() /
        "server/assets/config/config.toml";
    std::ifstream development(working_path, std::ios::binary);
    REQUIRE(static_cast<bool>(development));
    const std::string working((std::istreambuf_iterator<char>(development)), {});
    REQUIRE(!toml::parse(installed)["general"]["caret_state_indicator"].value_or(true));
    REQUIRE(!toml::parse(working)["general"]["caret_state_indicator"].value_or(true));
    // value_or(true) also fails when a template omits the key: an upgrade
    // would then drop a user's choice (MergeConfigIntoTemplate keeps only
    // keys the shipped template has).
    REQUIRE(!toml::parse(installed)["general"]["caret_state_indicator_on_focus"].value_or(true));
    REQUIRE(!toml::parse(working)["general"]["caret_state_indicator_on_focus"].value_or(true));
    const std::string focus_opt_in = "[general]\nfloating_toolbar = true\ncaret_state_indicator_on_focus = true\n";
    const std::string focus_baseline = "[general]\nfloating_toolbar = true\ncaret_state_indicator_on_focus = false\n";
    REQUIRE(toml::parse(MergeConfigIntoTemplate(installed, focus_opt_in,
                                                focus_baseline))["general"]["caret_state_indicator_on_focus"]
                .value_or(false));

    const std::string old_template = "[general]\nfloating_toolbar = true\n";
    const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, old_template, old_template));
    REQUIRE(!upgraded["general"]["caret_state_indicator"].value_or(true));

    const std::string enabled = "[general]\nfloating_toolbar = true\ncaret_state_indicator = true\n";
    const auto preserved = toml::parse(MergeConfigIntoTemplate(installed, enabled, old_template));
    REQUIRE(preserved["general"]["caret_state_indicator"].value_or(false));

    // A value identical to the previous baseline is indistinguishable from an untouched default.
    const auto changed = toml::parse(MergeConfigIntoTemplate(installed, enabled, enabled));
    REQUIRE(!changed["general"]["caret_state_indicator"].value_or(true));
    const std::string previous_off = "[general]\nfloating_toolbar = true\ncaret_state_indicator = false\n";
    const auto opted_in = toml::parse(MergeConfigIntoTemplate(installed, enabled, previous_off));
    REQUIRE(opted_in["general"]["caret_state_indicator"].value_or(false));
}

// 候选词翻译（candidate_translations 及其两个子项）与 Ctrl+T 的 translate_mode 已删除：
// 出厂模板里不再有这些键，升级时用户配置里的旧值随之被丢弃；英文行开关 english_line 照常保留用户的选择。
TEST_CASE(removed_translation_settings_are_dropped_on_upgrade_and_english_line_is_kept)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto working_path =
        std::filesystem::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path() /
        "server/assets/config/config.toml";
    std::ifstream development(working_path, std::ios::binary);
    REQUIRE(static_cast<bool>(development));
    const std::string working((std::istreambuf_iterator<char>(development)), {});
    for (const std::string &shipped : {installed, working})
    {
        const auto parsed = toml::parse(shipped);
        REQUIRE(!parsed["general"]["candidate_translations"]);
        REQUIRE(!parsed["general"]["candidate_translation_show_pos"]);
        REQUIRE(!parsed["general"]["candidate_translation_single_sense"]);
        REQUIRE(!parsed["keybindings"]["translate_mode"]);
        REQUIRE(parsed["general"]["english_line"].value_or(false));
    }

    const std::string old_config = "[general]\ncandidate_translations = true\ncandidate_translation_show_pos = false\n"
                                   "candidate_translation_single_sense = true\nenglish_line = false\n"
                                   "[keybindings]\ntranslate_mode = \"Ctrl+T\"\n";
    for (const auto &baseline : {std::string(), old_config})
    {
        const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, old_config, baseline));
        REQUIRE(!upgraded["general"]["candidate_translations"]);
        REQUIRE(!upgraded["general"]["candidate_translation_show_pos"]);
        REQUIRE(!upgraded["general"]["candidate_translation_single_sense"]);
        REQUIRE(!upgraded["keybindings"]["translate_mode"]);
        // 用户值与基线相同视为没动过、跟随新默认；基线为空时才是用户亲手关掉的，必须保留。
        if (baseline.empty())
            REQUIRE(!upgraded["general"]["english_line"].value_or(true));
    }
}

// 悬浮工具栏的「译」按钮（选中文字翻译）已删除：出厂配置里不再有 general.floating_toolbar_translate，
// 升级时用户配置里的旧值随之被丢弃；其余工具栏组件开关照常保留。
TEST_CASE(removed_floating_toolbar_translate_is_dropped_on_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto working_path =
        std::filesystem::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path() /
        "server/assets/config/config.toml";
    std::ifstream development(working_path, std::ios::binary);
    REQUIRE(static_cast<bool>(development));
    const std::string working((std::istreambuf_iterator<char>(development)), {});
    for (const std::string &shipped : {installed, working})
    {
        const auto parsed = toml::parse(shipped);
        REQUIRE(!parsed["general"]["floating_toolbar_translate"]);
        REQUIRE(parsed["general"]["floating_toolbar_settings"].value_or(false));
    }

    const std::string old_config =
        "[general]\nfloating_toolbar = true\nfloating_toolbar_translate = false\nfloating_toolbar_settings = true\n";
    for (const auto &baseline : {std::string(), old_config})
    {
        const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, old_config, baseline));
        REQUIRE(!upgraded["general"]["floating_toolbar_translate"]);
        REQUIRE(upgraded["general"]["floating_toolbar_settings"].value_or(false));
    }
}

TEST_CASE(shipped_english_first_page_count_defaults_and_upgrade_preserve_user_choice)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto working_path =
        std::filesystem::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path() /
        "server/assets/config/config.toml";
    std::ifstream development(working_path, std::ios::binary);
    REQUIRE(static_cast<bool>(development));
    const std::string working((std::istreambuf_iterator<char>(development)), {});
    REQUIRE_EQ(toml::parse(installed)["general"]["cn_en_mixed_input_first_page_count"].value_or(0), 1);
    REQUIRE_EQ(toml::parse(working)["general"]["cn_en_mixed_input_first_page_count"].value_or(0), 1);

    const std::string old_template = "[general]\ncn_en_mixed_input = true\n";
    const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, old_template, old_template));
    REQUIRE_EQ(upgraded["general"]["cn_en_mixed_input_first_page_count"].value_or(0), 1);
    for (const int count : {1, 2, 3})
    {
        const auto configured = old_template + "cn_en_mixed_input_first_page_count = " + std::to_string(count) + "\n";
        for (const auto &baseline : {std::string(), old_template, installed})
        {
            const auto preserved = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
            REQUIRE_EQ(preserved["general"]["cn_en_mixed_input_first_page_count"].value_or(0), count);
        }
    }
}

TEST_CASE(shipped_tsf_diagnostic_log_survives_template_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const std::string configured = "[general]\ntsf_diagnostic_log = true\n";
    const std::string legacy_template = "[general]\ndiagnostic_log = false\n";

    for (const auto &baseline : {std::string(), legacy_template, installed})
    {
        const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
        REQUIRE(merged["general"]["tsf_diagnostic_log"].value_or(false));
    }
    REQUIRE(!toml::parse(installed)["general"]["tsf_diagnostic_log"].value_or(true));
}

TEST_CASE(shipped_vim_mode_apps_survive_template_upgrade)
{
    // Only the TSF DLL reads this list; the template is what keeps it across upgrades.
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto shipped_config = toml::parse(installed);
    const auto *shipped = shipped_config["input"]["vim_mode_apps"].as_array();
    REQUIRE(shipped != nullptr && shipped->empty());

    const std::string configured = "[input]\nvim_mode_apps = [\n  \"Code.exe\", # VS Code\n  \"gvim.exe\",\n]\n";
    for (const auto &baseline : {std::string(), installed})
    {
        const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
        const auto *apps = merged["input"]["vim_mode_apps"].as_array();
        REQUIRE(apps != nullptr && apps->size() == 2);
        REQUIRE((*apps)[0].value_or(std::string()) == "Code.exe");
        REQUIRE((*apps)[1].value_or(std::string()) == "gvim.exe");
    }
}

// 表情包配置（[stickers] 段、keybindings.sticker_panel / sticker_quick_send、general.floating_toolbar_stickers）：
// 出厂模板必须有这几个键，否则升级并入旧配置时用户改过的值会被 MergeConfigIntoTemplate 丢掉。
TEST_CASE(shipped_sticker_settings_survive_template_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto working_path =
        std::filesystem::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path() /
        "server/assets/config/config.toml";
    std::ifstream development(working_path, std::ios::binary);
    REQUIRE(static_cast<bool>(development));
    const std::string working((std::istreambuf_iterator<char>(development)), {});
    for (const std::string &shipped : {installed, working})
    {
        const auto parsed = toml::parse(shipped);
        REQUIRE(parsed["stickers"]["enabled"].value_or(false));
        // 候选窗角标已去掉，模板里不再有这个键（升级时会把旧值丢掉）。
        REQUIRE(!parsed["stickers"]["candidate_hint"]);
        REQUIRE(parsed["stickers"]["restore_clipboard"].value_or(false));
        // 铸币大头模式必须在模板里，否则用户打开的开关会在升级时被丢掉。
        REQUIRE(!parsed["stickers"]["big_head_mode"].value_or(true));
        REQUIRE_EQ(parsed["keybindings"]["sticker_panel"].value_or(std::string()), std::string("Ctrl+Shift+KeyB"));
        REQUIRE_EQ(parsed["keybindings"]["sticker_quick_send"].value_or(std::string()), std::string("Ctrl+Shift+KeyQ"));
        REQUIRE(parsed["general"]["floating_toolbar_stickers"].value_or(false));
    }

    // 升级：旧配置里没有这些键 -> 跟随模板默认值（全开）。
    const std::string legacy = "[general]\nfloating_toolbar = true\n";
    for (const auto &baseline : {std::string(), legacy})
    {
        const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, legacy, baseline));
        REQUIRE(upgraded["stickers"]["enabled"].value_or(false));
        REQUIRE(!upgraded["stickers"]["candidate_hint"]);
        REQUIRE(upgraded["stickers"]["restore_clipboard"].value_or(false));
        REQUIRE(!upgraded["stickers"]["big_head_mode"].value_or(true));
        REQUIRE(upgraded["general"]["floating_toolbar_stickers"].value_or(false));
        REQUIRE_EQ(upgraded["keybindings"]["sticker_panel"].value_or(std::string()), std::string("Ctrl+Shift+KeyB"));
        REQUIRE_EQ(upgraded["keybindings"]["sticker_quick_send"].value_or(std::string()),
                   std::string("Ctrl+Shift+KeyQ"));
    }

    // 用户改过 -> 升级后必须保留。没用过表情包的老用户把这些都关掉也一样。
    const std::string configured =
        legacy + "floating_toolbar_stickers = false\n"
                 "[stickers]\nenabled = false\ncandidate_hint = false\nrestore_clipboard = false\n"
                 "big_head_mode = true\n"
                 "[keybindings]\nsticker_panel = \"Ctrl+Alt+KeyS\"\nsticker_quick_send = \"Ctrl+Alt+KeyK\"\n";
    for (const auto &baseline : {std::string(), legacy, installed})
    {
        const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
        REQUIRE(!merged["stickers"]["enabled"].value_or(true));
        REQUIRE(!merged["stickers"]["candidate_hint"]);
        REQUIRE(!merged["stickers"]["restore_clipboard"].value_or(true));
        REQUIRE(merged["stickers"]["big_head_mode"].value_or(false));
        REQUIRE(!merged["general"]["floating_toolbar_stickers"].value_or(true));
        REQUIRE_EQ(merged["keybindings"]["sticker_panel"].value_or(std::string()), std::string("Ctrl+Alt+KeyS"));
        REQUIRE_EQ(merged["keybindings"]["sticker_quick_send"].value_or(std::string()), std::string("Ctrl+Alt+KeyK"));
    }
}

TEST_CASE(candidate_key_config_rejects_invalid_groups_without_changing_state)
{
    const auto keys = GetConfiguredWordToCharacterKeys();
    const bool enabled = GetConfiguredWordToCharacterEnabled();
    const bool brackets = GetConfiguredPagingBracketsEnabled();
    const bool minus = GetConfiguredPagingMinusEqualEnabled();
    REQUIRE(!SetConfiguredWordToCharacterKeys("unsupported"));
    REQUIRE_EQ(GetConfiguredWordToCharacterKeys(), keys);
    REQUIRE_EQ(GetConfiguredWordToCharacterEnabled(), enabled);
    REQUIRE_EQ(GetConfiguredPagingBracketsEnabled(), brackets);
    REQUIRE_EQ(GetConfiguredPagingMinusEqualEnabled(), minus);
}

TEST_CASE(config_merge_keeps_customized_values_and_adds_new_keys)
{
    const std::string template_text = "[general]\n"
                                      "# 悬浮工具栏\n"
                                      "floating_toolbar = true\n"
                                      "example_flag = true\n"
                                      "\n"
                                      "[input]\n"
                                      "schema = \"quanpin\" # 可选：quanpin\n";
    const std::string user_text = "[general]\n"
                                  "floating_toolbar = false\n"
                                  "\n"
                                  "[input]\n"
                                  "schema = \"quanpin\"\n";
    const std::string baseline_text = "[general]\n"
                                      "floating_toolbar = true\n"
                                      "\n"
                                      "[input]\n"
                                      "schema = \"quanpin\"\n";

    const std::string expected = "[general]\n"
                                 "# 悬浮工具栏\n"
                                 "floating_toolbar = false\n"
                                 "example_flag = true\n"
                                 "\n"
                                 "[input]\n"
                                 "schema = \"quanpin\" # 可选：quanpin\n";
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, baseline_text), expected);
}

TEST_CASE(config_merge_lets_new_defaults_win_for_untouched_keys)
{
    const std::string template_text = "[appearance]\npage_size = 9\nfont_size = 18\n";
    const std::string user_text = "[appearance]\npage_size = 8\nfont_size = 20\n";
    const std::string baseline_text = "[appearance]\npage_size = 8\nfont_size = 16\n";

    // page_size 仍是旧默认值 -> 跟随新默认值；font_size 被用户改过 -> 保留。
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, baseline_text),
               "[appearance]\npage_size = 9\nfont_size = 20\n");
}

// 0.10.0 把这些键的出厂值改成了新装用户的默认。从 0.9.5 升级上来、一直用着旧默认值的用户，升级后
// 必须还是原来的行为：横竖排和皮肤不能被换掉。
TEST_CASE(shipped_fresh_install_defaults_do_not_flip_upgraded_users)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const std::string previous_defaults = "[general]\nemoji_mixed_input = true\n"
                                          "floating_toolbar_font_size = 24\n"
                                          "[association]\nsentence_wordlattice = true\n"
                                          "[input]\ndefault_ime_mode = \"english\"\n"
                                          "[appearance]\ncandidate_window_layout = \"vertical\"\n"
                                          "candidate_skin = \"acrylic\"\n"
                                          "[helpcode]\nquanpin_helpcode = true\n"
                                          "[utility]\nemoji_mode = true # Shift+E\nkaomoji_mode = true\n"
                                          "[voice_input]\nvoice_input = true\ndoubao_enable_ddc = true\n";

    const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, previous_defaults, previous_defaults));
    REQUIRE(upgraded["general"]["emoji_mixed_input"].value_or(false));
    REQUIRE_EQ(upgraded["general"]["floating_toolbar_font_size"].value_or(0), 24);
    // 0.12.0 起 sc.lm 改为按需下载，新装默认关；升级用户的模型由安装器挪进 models\language-model\，开关保持原样。
    REQUIRE(upgraded["association"]["sentence_wordlattice"].value_or(false));
    REQUIRE_EQ(upgraded["input"]["default_ime_mode"].value_or(std::string()), std::string("english"));
    REQUIRE(upgraded["appearance"]["candidate_window_layout"].value_or(std::string()) == "vertical");
    REQUIRE_EQ(upgraded["appearance"]["candidate_skin"].value_or(std::string()), std::string("acrylic"));
    // 辅助码已删除：老配置里的 [helpcode] 段静默丢弃，不报错也不留在升级后的配置里。
    REQUIRE(!upgraded.contains("helpcode"));
    REQUIRE(upgraded["utility"]["emoji_mode"].value_or(false));
    REQUIRE(upgraded["utility"]["kaomoji_mode"].value_or(false));
    REQUIRE(!upgraded.contains("voice_input"));

    // 新装用户拿到的是模板本身。
    const auto fresh = toml::parse(installed);
    REQUIRE_EQ(fresh["appearance"]["candidate_window_layout"].value_or(std::string()), std::string("horizontal"));
    REQUIRE(!fresh["association"]["sentence_wordlattice"].value_or(true));
    // 新装不把任何输入内容发出去。
    REQUIRE(!fresh.contains("example_flag"));
}

TEST_CASE(config_merge_drops_keys_and_sections_absent_from_template)
{
    const std::string template_text = "[general]\nkept = true\n";
    const std::string user_text = "[general]\nkept = false\nretired = 1\n\n[gone]\nvalue = \"x\"\n";

    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()), "[general]\nkept = false\n");
}

TEST_CASE(config_merge_keeps_all_user_values_without_a_baseline)
{
    // 从没有 config.base.toml 的旧版本升级时，无法区分「用户改的」和「旧默认值」。
    const std::string template_text = "[voice_input]\nasr_token = \"<YOUR_OWN_ASR_TOKEN>\"\nlanguage = \"zh-cn\"\n";
    const std::string user_text = "[voice_input]\nasr_token = \"sk-real-token\"\nlanguage = \"en\"\n";

    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()),
               "[voice_input]\nasr_token = \"sk-real-token\"\nlanguage = \"en\"\n");
}

TEST_CASE(config_merge_handles_multiline_string_values)
{
    const std::string template_text = "[test_service]\n"
                                      "prompt = \"\"\"new\ndefault prompt\"\"\"\n"
                                      "model = \"v2\"\n";
    const std::string user_text = "[test_service]\n"
                                  "prompt = \"\"\"my\nown prompt\"\"\"\n"
                                  "model = \"v1\"\n";
    const std::string baseline_text = "[test_service]\n"
                                      "prompt = \"\"\"old\ndefault prompt\"\"\"\n"
                                      "model = \"v1\"\n";

    const std::string expected = "[test_service]\n"
                                 "prompt = \"\"\"my\nown prompt\"\"\"\n"
                                 "model = \"v2\"\n";
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, baseline_text), expected);
}

TEST_CASE(config_merge_ignores_assignments_inside_multiline_strings)
{
    const std::string template_text = "[test_service]\n"
                                      "prompt = \"\"\"say hi\"\"\"\n"
                                      "model = \"v2\"\n";
    // prompt 正文里的 model = ... 只是提示词内容，不能被当成一个键。
    const std::string user_text = "[test_service]\n"
                                  "prompt = \"\"\"say hi\nmodel = \"hijacked\"\n\"\"\"\n";

    const std::string expected = "[test_service]\n"
                                 "prompt = \"\"\"say hi\nmodel = \"hijacked\"\n\"\"\"\n"
                                 "model = \"v2\"\n";
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()), expected);
}

TEST_CASE(config_merge_ignores_commented_out_keys)
{
    const std::string template_text = "[input]\n# schema = \"wubi\"\nschema = \"quanpin\"\n";
    const std::string user_text = "[input]\n# schema = \"quanpin\"\nschema = \"quanpin\"\n";

    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()),
               "[input]\n# schema = \"wubi\"\nschema = \"quanpin\"\n");
}

// 已删除的方案在升级时静默回退全拼，不把用户留在不存在的方案上。
TEST_CASE(config_merge_falls_back_from_retired_schemes_to_quanpin)
{
    const std::string template_text = "[input]\nschema = \"quanpin\"\n";
    for (const char *retired : {"wubi", "shuangpin", "japanese", "romaji"})
        REQUIRE_EQ(MergeConfigIntoTemplate(template_text, std::string("[input]\nschema = \"") + retired + "\"\n",
                                           std::string()),
                   "[input]\nschema = \"quanpin\"\n");
}

TEST_CASE(retired_voice_config_is_ignored_during_template_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto merged = toml::parse(MergeConfigIntoTemplate(
        installed, "[voice_input]\nvoice_input = true\nasr_token = \"old-token\"\n", std::string()));
    REQUIRE(!merged.contains("voice_input"));
    REQUIRE(merged.contains("input"));
}

// 模板漂移：新模板意外漏掉了某个 token 键。用户填过的真 token 不能因此被丢弃，
// 必须被重新写回它所属的分节。
TEST_CASE(config_merge_reappends_real_credentials_absent_from_template)
{
    const std::string template_text = "[test_service]\nprovider = \"deepseek\"\nmodel = \"v2\"\n";
    const std::string user_text =
        "[test_service]\nprovider = \"deepseek\"\ntoken = \"sk-real-secret\"\ntoken_openai = \"sk-openai-real\"\n";
    const auto merged = toml::parse(MergeConfigIntoTemplate(template_text, user_text, std::string()));
    REQUIRE_EQ(merged["test_service"]["token"].value_or(std::string()), std::string("sk-real-secret"));
    REQUIRE_EQ(merged["test_service"]["token_openai"].value_or(std::string()), std::string("sk-openai-real"));
}

// 用户从没填过这个 token（还是占位符）：升级不该把旧占位符粘住，让新模板的默认占位符生效即可。
TEST_CASE(config_merge_keeps_new_placeholder_for_untouched_credential)
{
    const std::string template_text = "[test_service]\ntoken = \"<YOUR_AI_TOKEN_DEEPSEEK>\"\n";
    const std::string user_text = "[test_service]\ntoken = \"<YOUR_OLD_TOKEN>\"\n";
    const std::string baseline_text = "[test_service]\ntoken = \"<YOUR_OLD_TOKEN>\"\n";
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, baseline_text),
               "[test_service]\ntoken = \"<YOUR_AI_TOKEN_DEEPSEEK>\"\n");
}

// 抢救路径的核心：一份解析不过的 config.toml（这里结尾留了半行）仍能逐行捞回前面的真 token，
// 重放到新模板上。SyncConfigWithInstalledTemplate 的 unparseable 分支走的正是这条 Merge。
TEST_CASE(config_salvage_recovers_credentials_from_unparseable_config)
{
    const std::string corrupt = "[test_service]\ntoken = \"sk-real-secret\"\nmodel = \"v1\"\nbroken = \n";
    bool corrupt_parses = true;
    try
    {
        (void)toml::parse(corrupt);
    }
    catch (const toml::parse_error &)
    {
        corrupt_parses = false;
    }
    REQUIRE(!corrupt_parses);

    const std::string template_text = "[test_service]\ntoken = \"<YOUR_AI_TOKEN_DEEPSEEK>\"\nmodel = \"v2\"\n";
    const auto salvaged = toml::parse(MergeConfigIntoTemplate(template_text, corrupt, std::string()));
    REQUIRE_EQ(salvaged["test_service"]["token"].value_or(std::string()), std::string("sk-real-secret"));
}

// 读取安装器真正分发的模板，逐个分节确认所有凭证类键都能挺过升级——无论有没有基线。
TEST_CASE(shipped_credentials_survive_template_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});

    const std::string configured = "[voice_input]\nasr_token = \"real-asr\"\nasr_token_doubao = \"real-doubao\"\n"
                                   "polish_token_deepseek = \"real-polish\"\n";

    for (const auto &baseline : {std::string(), installed})
    {
        const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
        REQUIRE(!merged.contains("voice_input"));
    }
}

// 大写锁定提示的两个键必须留在出厂模板里：模板缺键时 MergeConfigIntoTemplate
// 会把用户改过的值丢掉，升级后设置页看起来又回到了默认。
TEST_CASE(caps_lock_indicator_survives_template_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto fresh = toml::parse(installed);
    REQUIRE(fresh["general"]["caps_lock_indicator"].value_or(false));
    REQUIRE_EQ(fresh["general"]["caps_lock_indicator_seconds"].value_or(0), 3);

    const std::string configured = "[general]\ncaps_lock_indicator = false\ncaps_lock_indicator_seconds = 7\n";
    const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, installed));
    REQUIRE(!merged["general"]["caps_lock_indicator"].value_or(true));
    REQUIRE_EQ(merged["general"]["caps_lock_indicator_seconds"].value_or(0), 7);
}
