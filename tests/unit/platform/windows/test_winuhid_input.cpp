/**
 * @file tests/unit/platform/windows/test_winuhid_input.cpp
 * @brief Tests for the WinUHid keyboard and relative mouse report builders.
 */

// test includes
#include "../../../tests_common.h"

// standard includes
#include <array>
#include <cstdint>

#if defined(_WIN32) && defined(SUNSHINE_ENABLE_WINUHID) && SUNSHINE_ENABLE_WINUHID
  // platform includes
  #include <Windows.h>

  // local includes
  #include <src/platform/windows/winuhid_input.h>
#endif

#if defined(_WIN32) && defined(SUNSHINE_ENABLE_WINUHID) && SUNSHINE_ENABLE_WINUHID
namespace {

  /**
   * @brief Verify the public descriptor sizes and their report formats.
   */
  TEST(WinUHidDescriptorTest, UsesExpectedBootKeyboardAndRelativeMouseReports) {
    const auto keyboard = platf::winuhid::keyboard_report_descriptor();
    ASSERT_EQ(keyboard.size(), 45U);
    EXPECT_EQ(keyboard.front(), 0x05U);
    EXPECT_EQ(keyboard[1], 0x01U);
    EXPECT_EQ(keyboard[3], 0x06U);
    EXPECT_EQ(keyboard.back(), 0xC0U);
    EXPECT_EQ(platf::winuhid::keyboard_report_size, 8U);

    const auto mouse = platf::winuhid::mouse_report_descriptor();
    ASSERT_EQ(mouse.size(), 77U);
    EXPECT_EQ(mouse.front(), 0x05U);
    EXPECT_EQ(mouse[1], 0x01U);
    EXPECT_EQ(mouse[3], 0x02U);
    EXPECT_EQ(mouse.back(), 0xC0U);
    EXPECT_EQ(platf::winuhid::mouse_report_size, 9U);
  }

  /**
   * @brief Verify the common US keyboard virtual-key mappings.
   */
  TEST(WinUHidKeyboardMappingTest, MapsLettersNumbersFunctionAndNavigationKeys) {
    EXPECT_EQ(platf::winuhid::keyboard_usage('A', 0), 0x04U);
    EXPECT_EQ(platf::winuhid::keyboard_usage('Z', 0), 0x1DU);
    EXPECT_EQ(platf::winuhid::keyboard_usage('1', 0), 0x1EU);
    EXPECT_EQ(platf::winuhid::keyboard_usage('0', 0), 0x27U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_F1, 0), 0x3AU);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_F12, 0), 0x45U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_ESCAPE, 0), 0x29U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_RETURN, 0), 0x28U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_RETURN, 0, true), 0x58U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_SPACE, 0), 0x2CU);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_UP, 0), 0x52U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_DOWN, 0), 0x51U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_LEFT, 0), 0x50U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_RIGHT, 0), 0x4FU);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_NUMPAD0, 0), 0x62U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(VK_DECIMAL, 0), 0x63U);
    EXPECT_EQ(platf::winuhid::keyboard_usage(static_cast<std::uint16_t>(0x0141), 0), 0x04U);
    EXPECT_FALSE(platf::winuhid::keyboard_usage(0xFFU, 0).has_value());
  }

  /**
   * @brief Verify the side-specific modifier bits in the boot report.
   */
  TEST(WinUHidKeyboardMappingTest, MapsModifierVirtualKeysToHidBits) {
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_CONTROL), 0U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_LCONTROL), 0U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_SHIFT), 1U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_LSHIFT), 1U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_MENU), 2U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_LMENU), 2U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_LWIN), 3U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_RCONTROL), 4U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_RSHIFT), 5U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_RMENU), 6U);
    EXPECT_EQ(platf::winuhid::keyboard_modifier_bit(VK_RWIN), 7U);
    EXPECT_FALSE(platf::winuhid::keyboard_modifier_bit(VK_SPACE).has_value());
  }

  /**
   * @brief Verify that ordinary key transitions preserve complete state.
   */
  TEST(WinUHidKeyboardStateTest, TracksModifiersAndOrdinaryKeys) {
    platf::winuhid::keyboard_state_t state;
    EXPECT_EQ(state.report(), (platf::winuhid::keyboard_report_t {}));

    EXPECT_EQ(state.update(VK_LSHIFT, false, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.update('W', false, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[0], 0x02U);
    EXPECT_EQ(state.report()[2], 0x1AU);

    // Duplicate key-downs must not consume another slot.
    EXPECT_EQ(state.update('W', false, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[2], 0x1AU);
    EXPECT_EQ(state.report()[3], 0U);

    EXPECT_EQ(state.update('W', true, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[0], 0x02U);
    EXPECT_EQ(state.report()[2], 0U);
    EXPECT_EQ(state.update(VK_LSHIFT, true, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report(), (platf::winuhid::keyboard_report_t {}));
  }

  /**
   * @brief Keep a shared modifier bit set until every alias is released.
   */
  TEST(WinUHidKeyboardStateTest, KeepsModifierPressedAcrossGenericAndSideAliases) {
    platf::winuhid::keyboard_state_t state;
    EXPECT_EQ(state.update(VK_SHIFT, false, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.update(VK_LSHIFT, false, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[0], 0x02U);

    EXPECT_EQ(state.update(VK_SHIFT, true, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[0], 0x02U);
    EXPECT_EQ(state.update(VK_LSHIFT, true, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[0], 0U);
  }

  /**
   * @brief Verify slot compaction after releasing a key in the middle.
   */
  TEST(WinUHidKeyboardStateTest, CompactsSixKeySlotsAfterRelease) {
    platf::winuhid::keyboard_state_t state;
    for (const auto key : std::array {static_cast<std::uint16_t>('A'), static_cast<std::uint16_t>('B'), static_cast<std::uint16_t>('C')}) {
      EXPECT_EQ(state.update(key, false, 0), platf::winuhid::key_update_result_t::handled);
    }
    ASSERT_EQ(state.report()[2], 0x04U);
    ASSERT_EQ(state.report()[3], 0x05U);
    ASSERT_EQ(state.report()[4], 0x06U);

    EXPECT_EQ(state.update('B', true, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[2], 0x04U);
    EXPECT_EQ(state.report()[3], 0x06U);
    EXPECT_EQ(state.report()[4], 0U);
    EXPECT_EQ(state.update('D', false, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[4], 0x07U);
  }

  /**
   * @brief Verify that a seventh ordinary key is reported as fallback-needed.
   */
  TEST(WinUHidKeyboardStateTest, ReportsSixKeyRolloverOverflowAsUnsupported) {
    platf::winuhid::keyboard_state_t state;
    for (std::uint16_t key = 'A'; key <= 'F'; ++key) {
      EXPECT_EQ(state.update(key, false, 0), platf::winuhid::key_update_result_t::handled);
    }
    const auto before_overflow = state.report();
    EXPECT_EQ(state.update('G', false, 0), platf::winuhid::key_update_result_t::unsupported);
    EXPECT_EQ(state.report(), before_overflow);
    // A repeated key-down remains on the same fallback path even after a
    // HID slot becomes available.
    EXPECT_EQ(state.update('A', true, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.update('G', false, 0), platf::winuhid::key_update_result_t::unsupported);
    EXPECT_EQ(state.update('G', true, 0), platf::winuhid::key_update_result_t::unsupported);
  }

  /**
   * @brief Verify that clear releases every modifier and ordinary key.
   */
  TEST(WinUHidKeyboardStateTest, ClearResetsAllState) {
    platf::winuhid::keyboard_state_t state;
    state.update(VK_RCONTROL, false, 0);
    state.update('A', false, 0);
    state.clear();
    EXPECT_EQ(state.report(), (platf::winuhid::keyboard_report_t {}));
    EXPECT_EQ(state.update('A', false, 0), platf::winuhid::key_update_result_t::handled);
    EXPECT_EQ(state.report()[2], 0x04U);
  }

  /**
   * @brief Verify the five-button mapping and invalid-button handling.
   */
  TEST(WinUHidMouseStateTest, TracksFiveButtons) {
    platf::winuhid::mouse_state_t state;
    constexpr std::array buttons {BUTTON_LEFT, BUTTON_RIGHT, BUTTON_MIDDLE, BUTTON_X1, BUTTON_X2};
    for (std::size_t index = 0; index < buttons.size(); ++index) {
      EXPECT_TRUE(state.update_button(buttons[index], false));
      EXPECT_EQ(state.buttons(), static_cast<std::uint8_t>((1U << (index + 1U)) - 1U));
    }
    EXPECT_FALSE(state.update_button(0, false));
    EXPECT_EQ(state.buttons(), 0x1FU);
    EXPECT_TRUE(state.update_button(BUTTON_MIDDLE, true));
    EXPECT_EQ(state.buttons(), 0x1BU);
    EXPECT_FALSE(state.update_button(999, true));
  }

  /**
   * @brief Verify little-endian signed report serialization.
   */
  TEST(WinUHidMouseStateTest, PacksRelativeAxesAndWheels) {
    platf::winuhid::mouse_state_t state;
    state.update_button(BUTTON_LEFT, false);
    const auto report = state.report(0x1234, -2, -3, 4);
    EXPECT_EQ(report, (platf::winuhid::mouse_report_t {0x01, 0x34, 0x12, 0xFE, 0xFF, 0xFD, 0xFF, 0x04, 0x00}));
  }

  /**
   * @brief Verify high-resolution wheel remainder accumulation in both directions.
   */
  TEST(WinUHidMouseStateTest, AccumulatesSubdetentWheelInput) {
    platf::winuhid::mouse_state_t state;
    EXPECT_EQ(state.take_vertical_detents(60), 0);
    EXPECT_EQ(state.take_vertical_detents(60), 1);
    EXPECT_EQ(state.take_vertical_detents(-60), 0);
    EXPECT_EQ(state.take_vertical_detents(-60), -1);

    EXPECT_EQ(state.take_horizontal_detents(-60), 0);
    EXPECT_EQ(state.take_horizontal_detents(-60), -1);
    EXPECT_EQ(state.take_horizontal_detents(60), 0);
    EXPECT_EQ(state.take_horizontal_detents(60), 1);
  }

  /**
   * @brief Verify that clear resets button and wheel state.
   */
  TEST(WinUHidMouseStateTest, ClearResetsButtonsAndWheelRemainders) {
    platf::winuhid::mouse_state_t state;
    state.update_button(BUTTON_X2, false);
    state.take_vertical_detents(60);
    state.take_horizontal_detents(-60);
    state.clear();
    EXPECT_EQ(state.buttons(), 0U);
    EXPECT_EQ(state.take_vertical_detents(60), 0);
    EXPECT_EQ(state.take_horizontal_detents(60), 0);
    EXPECT_EQ(state.take_horizontal_detents(60), 1);
  }

}  // namespace
#else
/**
 * @brief Keep the test target valid on platforms without the Windows backend.
 */
TEST(WinUHidInputTest, BackendIsWindowsOnly) {
  GTEST_SKIP() << "WinUHid input tests require Windows and SUNSHINE_ENABLE_WINUHID";
}
#endif
