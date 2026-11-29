#include "window/candidate_view_model.h"
#include "tests/includes/test_framework.h"

TEST_CASE(fuzzy_pinyin_hint_uses_canonical_quanpin_instead_of_the_typed_code)
{
    WordItem quanpin("qin'dian", "亲电", 100, CandidateSource::Database, "qing'dian");
    CandidateViewItem quanpin_view;
    quanpin_view.text = quanpin.word;
    REQUIRE_EQ(FuzzyPinyinDisplayReading(quanpin), std::string("qing'dian"));
    REQUIRE(ApplyFuzzyPinyinHint(quanpin_view, true, {"qin", "dian"}, {"qing", "dian"}));
    REQUIRE_EQ(quanpin_view.text, std::string("亲(qing)电"));

    // 缺规范字段的旧数据才回退到匹配码。
    WordItem legacy("qin'dian", "亲电", 100, CandidateSource::Database);
    REQUIRE_EQ(FuzzyPinyinDisplayReading(legacy), std::string("qin'dian"));
}

TEST_CASE(fuzzy_pinyin_hint_marks_only_the_characters_with_changed_readings)
{
    CandidateViewItem item;
    item.text = "亲电";
    REQUIRE(ApplyFuzzyPinyinHint(item, true, {"qin", "dian"}, {"qing", "dian"}));
    REQUIRE_EQ(item.text, std::string("亲(qing)电"));
    REQUIRE_EQ(CandidateViewHtml(item), std::string("亲(qing)电"));

    CandidateViewItem both;
    both.text = "中心";
    REQUIRE(ApplyFuzzyPinyinHint(both, true, {"zong", "xin"}, {"zhong", "xing"}));
    REQUIRE_EQ(both.text, std::string("中(zhong)心(xing)"));

    CandidateViewItem hidden;
    hidden.text = "亲电";
    REQUIRE(!ApplyFuzzyPinyinHint(hidden, false, {"qin", "dian"}, {"qing", "dian"}));
    REQUIRE_EQ(hidden.text, std::string("亲电"));

    CandidateViewItem no_difference;
    no_difference.text = "亲电";
    REQUIRE(!ApplyFuzzyPinyinHint(no_difference, true, {"qing", "dian"}, {"qing", "dian"}));
    REQUIRE_EQ(no_difference.text, std::string("亲电"));

    CandidateViewItem mismatched;
    mismatched.text = "亲";
    REQUIRE(!ApplyFuzzyPinyinHint(mismatched, true, {"qin", "dian"}, {"qing", "dian"}));
    REQUIRE_EQ(mismatched.text, std::string("亲"));
}

TEST_CASE(candidate_view_escapes_text_without_turning_it_into_markup)
{
    CandidateViewItem item;
    item.text = "<&,\"";
    item.annotation = " AB";
    item.badge = " cloud";
    item.fixed_position = true;
    REQUIRE_EQ(CandidateViewHtml(item), std::string("<span style=\"color:#379AD3\">&lt;&amp;,&quot; AB cloud</span>"));
    REQUIRE_EQ(item.text, std::string("<&,\""));
}

TEST_CASE(candidate_view_keeps_commas_and_private_use_characters)
{
    CandidateViewItem item;
    item.text = "a,\xEF\x80\x80";
    REQUIRE_EQ(CandidateViewHtml(item), std::string("a,\xEF\x80\x80"));
}

TEST_CASE(candidate_page_signature_distinguishes_comma_split_between_items)
{
    CandidateViewItem ab, c, a, bc;
    ab.text = "a,b";
    c.text = "c";
    a.text = "a";
    bc.text = "b,c";
    REQUIRE(CandidatePageSignature({ab, c}) != CandidatePageSignature({a, bc}));
    REQUIRE_EQ(CandidatePageSignature({ab, c}), CandidatePageSignature({ab, c}));
}

TEST_CASE(candidate_frame_signature_includes_page_state)
{
    CandidateViewItem item;
    item.text = "candidate";
    const std::vector<CandidateViewItem> views{item};
    const CandidateFramePageState page{0, 1, false, true};
    const std::wstring original = CandidateFrameSignature(L"preedit", views, 10, 20, page);

    REQUIRE_EQ(original, CandidateFrameSignature(L"preedit", views, 10, 20, page));
    CandidateFramePageState changed = page;
    changed.page_index = 2;
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 20, changed));
    changed = page;
    changed.has_previous_page = true;
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 20, changed));
    changed = page;
    changed.has_next_page = false;
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 20, changed));
}

TEST_CASE(candidate_frame_signature_keeps_preedit_selection_and_caret)
{
    CandidateViewItem first, second;
    first.text = "first";
    second.text = "second";
    const std::vector<CandidateViewItem> views{first, second};
    const CandidateFramePageState page{0, 1, false, true};
    const std::wstring original = CandidateFrameSignature(L"preedit", views, 10, 20, page);

    CandidateFramePageState changed = page;
    changed.selected_index = 1;
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 20, changed));
    REQUIRE(original != CandidateFrameSignature(L"edited", views, 10, 20, page));
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 11, 20, page));
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 21, page));
}

TEST_CASE(candidate_frame_signature_keeps_length_prefixed_candidate_identity)
{
    CandidateViewItem ab, c, a, bc;
    ab.text = "a,b";
    c.text = "c";
    a.text = "a";
    bc.text = "b,c";

    const CandidateFramePageState page{0, 0, false, true};
    REQUIRE(CandidateFrameSignature(L"", {ab, c}, 10, 20, page) != CandidateFrameSignature(L"", {a, bc}, 10, 20, page));
}

TEST_CASE(fixed_position_candidates_get_pin_badge_visible_in_both_backends)
{
    CandidateViewItem item;
    item.text = "你好";
    item.badge = " cloud";
    item.fixed_position = true;
    ApplyFixedPositionBadge(item, true, "paperclip");
    // 追加而非覆盖：徽标并存时顺序稳定；候选串里固定词条整体落在蓝色 span 内。
    REQUIRE_EQ(item.badge, std::string(" cloud \xF0\x9F\x93\x8E"));
    REQUIRE_EQ(CandidateViewHtml(item),
               std::string("<span style=\"color:#379AD3\">你好 cloud \xF0\x9F\x93\x8E</span>"));

    // 样式枚举逐个映射，存储的是名字而不是字面 emoji
    CandidateViewItem pinned;
    pinned.text = "钉";
    pinned.fixed_position = true;
    ApplyFixedPositionBadge(pinned, true, "pushpin");
    REQUIRE_EQ(pinned.badge, std::string(" \xF0\x9F\x93\x8C"));
    CandidateViewItem dotted;
    dotted.text = "点";
    dotted.fixed_position = true;
    ApplyFixedPositionBadge(dotted, true, "dot");
    REQUIRE_EQ(dotted.badge, std::string(" \xC2\xB7"));

    // 开关关闭：不加徽标，但整条仍走蓝色 span（固定状态本身还有颜色提示）
    CandidateViewItem hidden;
    hidden.text = "你好";
    hidden.fixed_position = true;
    ApplyFixedPositionBadge(hidden, false, "paperclip");
    REQUIRE(hidden.badge.empty());
    REQUIRE_EQ(CandidateViewHtml(hidden), std::string("<span style=\"color:#379AD3\">你好</span>"));

    // 未列入白名单的样式不加徽标，手改 TOML 写错也不会渲染出畸形标记
    CandidateViewItem bogus;
    bogus.text = "你好";
    bogus.fixed_position = true;
    ApplyFixedPositionBadge(bogus, true, "smiley");
    REQUIRE(bogus.badge.empty());

    // 未固定的词条不加徽标。
    CandidateViewItem plain;
    plain.text = "世界";
    ApplyFixedPositionBadge(plain, true, "paperclip");
    REQUIRE(plain.badge.empty());
    REQUIRE_EQ(CandidateViewHtml(plain), std::string("世界"));
}

TEST_CASE(sticker_candidate_hint_shows_only_when_enabled_and_matched)
{
    // 两个开关、命中数三样都成立才显示；任一关闭或 0 命中都不画角标。
    REQUIRE_EQ(StickerCandidateHintCount(true, true, 3), 3);
    REQUIRE_EQ(StickerCandidateHintCount(true, false, 3), 0);
    REQUIRE_EQ(StickerCandidateHintCount(false, true, 3), 0);
    REQUIRE_EQ(StickerCandidateHintCount(true, true, 0), 0);
    REQUIRE_EQ(StickerCandidateHintCount(true, true, -2), 0);
}

TEST_CASE(sticker_candidate_hint_text_puts_count_after_the_label)
{
    REQUIRE_EQ(StickerCandidateHintText(1), std::wstring(L"表情 1"));
    REQUIRE_EQ(StickerCandidateHintText(12), std::wstring(L"表情 12"));
    REQUIRE_EQ(StickerCandidateHintText(0), std::wstring());
}
