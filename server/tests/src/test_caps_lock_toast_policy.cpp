#include "tests/includes/test_framework.h"
#include "window/caps_lock_toast_layout.h"

TEST_CASE(caps_lock_toast_sits_bottom_centred_in_the_work_area)
{
    const RECT work{0, 0, 1920, 1040};
    const RECT rect = FanyImeUi::CapsLockToastRect(work, 96);
    REQUIRE_EQ(rect.right - rect.left, FanyImeUi::kCapsLockToastWidthDip);
    REQUIRE_EQ(rect.bottom - rect.top, FanyImeUi::kCapsLockToastHeightDip);
    REQUIRE_EQ(rect.left, (1920 - FanyImeUi::kCapsLockToastWidthDip) / 2);
    REQUIRE_EQ(rect.right, rect.left + FanyImeUi::kCapsLockToastWidthDip);
    REQUIRE_EQ(rect.bottom, 1040 - FanyImeUi::kCapsLockToastBottomMarginDip);
    REQUIRE_EQ(rect.top, rect.bottom - FanyImeUi::kCapsLockToastHeightDip);
}

TEST_CASE(caps_lock_toast_scales_with_display_dpi)
{
    const RECT work{0, 0, 1920, 1040};
    const RECT at150 = FanyImeUi::CapsLockToastRect(work, 144);
    REQUIRE_EQ(at150.right - at150.left, 348);
    REQUIRE_EQ(at150.bottom - at150.top, 102);
    REQUIRE_EQ(at150.left, (1920 - 348) / 2);
    REQUIRE_EQ(work.bottom - at150.bottom, 36);

    const RECT at200 = FanyImeUi::CapsLockToastRect(work, 192);
    REQUIRE_EQ(at200.right - at200.left, 464);
    REQUIRE_EQ(at200.bottom - at200.top, 136);
    REQUIRE_EQ(at200.left, (1920 - 464) / 2);
    REQUIRE_EQ(work.bottom - at200.bottom, 48);
}

TEST_CASE(caps_lock_toast_centres_on_a_secondary_monitor_left_of_primary)
{
    const RECT work{-1280, 200, 0, 1224};
    const RECT rect = FanyImeUi::CapsLockToastRect(work, 96);
    REQUIRE_EQ(rect.left, -1280 + (1280 - FanyImeUi::kCapsLockToastWidthDip) / 2);
    REQUIRE_EQ(rect.right, rect.left + FanyImeUi::kCapsLockToastWidthDip);
    REQUIRE_EQ(rect.bottom, 1224 - FanyImeUi::kCapsLockToastBottomMarginDip);
}

TEST_CASE(caps_lock_toast_stays_inside_a_work_area_narrower_than_the_card)
{
    const RECT work{100, 50, 260, 200};
    const RECT rect = FanyImeUi::CapsLockToastRect(work, 192);
    REQUIRE_EQ(rect.left, 100);
    REQUIRE_EQ(rect.right, 100 + 464);
    REQUIRE(rect.top >= 50);
}

TEST_CASE(caps_lock_toast_progress_drains_from_full_to_empty)
{
    REQUIRE_EQ(FanyImeUi::CapsLockToastProgress(0, 3000), 1.0f);
    REQUIRE_EQ(FanyImeUi::CapsLockToastProgress(1500, 3000), 0.5f);
    REQUIRE_EQ(FanyImeUi::CapsLockToastProgress(3000, 3000), 0.0f);
    REQUIRE_EQ(FanyImeUi::CapsLockToastProgress(5000, 3000), 0.0f);
    REQUIRE_EQ(FanyImeUi::CapsLockToastProgress(10, 0), 0.0f);
}

TEST_CASE(caps_lock_toast_fades_only_after_the_progress_bar_empties)
{
    constexpr std::uint64_t duration = 3000;
    constexpr std::uint64_t fade = FanyImeUi::kCapsLockToastFadeMs;
    REQUIRE_EQ(FanyImeUi::CapsLockToastOpacity(0, duration, fade), 1.0f);
    REQUIRE_EQ(FanyImeUi::CapsLockToastOpacity(duration - 1, duration, fade), 1.0f);
    REQUIRE_EQ(FanyImeUi::CapsLockToastOpacity(duration, duration, fade), 1.0f);
    REQUIRE(FanyImeUi::CapsLockToastOpacity(duration + fade / 2, duration, fade) < 0.51f);
    REQUIRE_EQ(FanyImeUi::CapsLockToastOpacity(duration + fade, duration, fade), 0.0f);
    REQUIRE_EQ(FanyImeUi::CapsLockToastOpacity(duration + fade + 100, duration, fade), 0.0f);
    REQUIRE(!FanyImeUi::CapsLockToastExpired(duration + fade - 1, duration, fade));
    REQUIRE(FanyImeUi::CapsLockToastExpired(duration + fade, duration, fade));
}

TEST_CASE(caps_lock_toast_seconds_are_clamped_to_the_supported_range)
{
    REQUIRE_EQ(FanyImeUi::kCapsLockToastSecondsMin, 1);
    REQUIRE_EQ(FanyImeUi::kCapsLockToastSecondsMax, 10);
    REQUIRE_EQ(FanyImeUi::kCapsLockToastSecondsDefault, 3);
    REQUIRE_EQ(FanyImeUi::ClampCapsLockToastSeconds(0), 1);
    REQUIRE_EQ(FanyImeUi::ClampCapsLockToastSeconds(1), 1);
    REQUIRE_EQ(FanyImeUi::ClampCapsLockToastSeconds(7), 7);
    REQUIRE_EQ(FanyImeUi::ClampCapsLockToastSeconds(11), 10);
}
