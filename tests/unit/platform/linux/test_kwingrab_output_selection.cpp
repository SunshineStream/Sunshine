/**
 * @file tests/unit/platform/linux/test_kwingrab_output_selection.cpp
 * @brief Verify strict and legacy KWin screencast output selection.
 */

// test includes
#include "../../../tests_common.h"

// standard includes
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "src/platform/linux/kwingrab_output_selection.h"

namespace {
  /**
   * @brief Build the name list passed to the selection helper.
   * @param names Output names in KWin enumeration order.
   * @return Output names in the same order.
   */
  std::vector<std::string_view> output_names(const std::vector<std::string> &names) {
    std::vector<std::string_view> views;
    views.reserve(names.size());
    for (const auto &name : names) {
      views.emplace_back(name);
    }
    return views;
  }
}  // namespace

/**
 * @brief A required display_output must win even when the historical display_name names another output.
 */
TEST(KwinOutputSelectionTest, RequiredOutputWinsWhenLegacyNameDiffers) {
  const std::vector<std::string> outputs = {"HDMI-A-1", "DP-1"};

  const auto selection = kwin::select_output(output_names(outputs), std::optional<std::string> {"DP-1"}, "HDMI-A-1");

  ASSERT_EQ(selection.status, kwin::output_selection_status_e::selected);
  EXPECT_EQ(selection.index, 1U);
  EXPECT_FALSE(selection.used_fallback);
}

/**
 * @brief A missing required output must not fall back to the legacy name or the first output.
 */
TEST(KwinOutputSelectionTest, MissingRequiredOutputDoesNotFallBack) {
  const std::vector<std::string> outputs = {"HDMI-A-1", "DP-1"};

  const auto selection = kwin::select_output(output_names(outputs), std::optional<std::string> {"DP-2"}, "HDMI-A-1");

  EXPECT_EQ(selection.status, kwin::output_selection_status_e::required_output_missing);
  EXPECT_FALSE(selection.used_fallback);
}

/**
 * @brief An explicitly empty required value is still a strict name, not an absent selector.
 */
TEST(KwinOutputSelectionTest, EmptyRequiredOutputIsRejected) {
  const std::vector<std::string> outputs = {"", "HDMI-A-1"};

  const auto selection = kwin::select_output(output_names(outputs), std::optional<std::string> {""}, "HDMI-A-1");

  EXPECT_EQ(selection.status, kwin::output_selection_status_e::required_output_missing);
  EXPECT_FALSE(selection.used_fallback);
}

/**
 * @brief Required output matching is case-sensitive and does not accept shortcuts.
 */
TEST(KwinOutputSelectionTest, RequiredOutputMustMatchExactly) {
  const std::vector<std::string> outputs = {"DP-1"};

  const auto selection = kwin::select_output(output_names(outputs), std::optional<std::string> {"dp-1"}, "");

  EXPECT_EQ(selection.status, kwin::output_selection_status_e::required_output_missing);
}

/**
 * @brief Without display_output, an existing display_name keeps its historical selection.
 */
TEST(KwinOutputSelectionTest, LegacyNameKeepsHistoricalSelection) {
  const std::vector<std::string> outputs = {"HDMI-A-1", "DP-1"};

  const auto selection = kwin::select_output(output_names(outputs), std::nullopt, "DP-1");

  ASSERT_EQ(selection.status, kwin::output_selection_status_e::selected);
  EXPECT_EQ(selection.index, 1U);
  EXPECT_FALSE(selection.used_fallback);
}

/**
 * @brief Without display_output and an unknown display_name, the historical first-output fallback remains.
 */
TEST(KwinOutputSelectionTest, LegacyUnknownNameFallsBackToFirstOutput) {
  const std::vector<std::string> outputs = {"HDMI-A-1", "DP-1"};

  const auto selection = kwin::select_output(output_names(outputs), std::nullopt, "DP-9");

  ASSERT_EQ(selection.status, kwin::output_selection_status_e::selected);
  EXPECT_EQ(selection.index, 0U);
  EXPECT_TRUE(selection.used_fallback);
}

/**
 * @brief Without display_output or a display_name, the historical first-output fallback remains.
 */
TEST(KwinOutputSelectionTest, LegacyEmptyNameFallsBackToFirstOutput) {
  const std::vector<std::string> outputs = {"HDMI-A-1", "DP-1"};

  const auto selection = kwin::select_output(output_names(outputs), std::nullopt, "");

  ASSERT_EQ(selection.status, kwin::output_selection_status_e::selected);
  EXPECT_EQ(selection.index, 0U);
  EXPECT_TRUE(selection.used_fallback);
}

/**
 * @brief KWin reporting no outputs is distinct from a missing required output.
 */
TEST(KwinOutputSelectionTest, ReportsNoOutputs) {
  const std::vector<std::string> outputs;

  const auto selection = kwin::select_output(output_names(outputs), std::nullopt, "");

  EXPECT_EQ(selection.status, kwin::output_selection_status_e::no_outputs);
}
