/**
 * @file tests/unit/platform/linux/test_kwingrab_output_selection.cpp
 * @brief Test src/platform/linux/kwingrab_output_selection.h.
 */

// test includes
#include "../../../tests_common.h"

// standard includes
#include <map>
#include <memory>
#include <string>

// local includes
#include <src/platform/linux/kwingrab_output_selection.h>

namespace {
  struct output_t {
    std::string name;
  };

  using outputs_t = std::map<int, std::shared_ptr<output_t>>;

  const outputs_t outputs {
    {1, std::make_shared<output_t>("DP-1")},
    {2, std::make_shared<output_t>("Virtual-1")},
  };
}  // namespace

TEST(KwinOutputSelectionTest, FindsTheWantedOutput) {
  EXPECT_EQ(kwin::find_output(outputs, "Virtual-1", true)->first, 2);
  EXPECT_EQ(kwin::find_output(outputs, "Virtual-1", false)->first, 2);
}

TEST(KwinOutputSelectionTest, ReplacesAMissingOutputOnlyIfAllowed) {
  EXPECT_EQ(kwin::find_output(outputs, "Virtual-2", false)->first, 1);
  EXPECT_EQ(kwin::find_output(outputs, "Virtual-2", true), outputs.end());
}

TEST(KwinOutputSelectionTest, AnyOutputFitsWithoutAName) {
  EXPECT_EQ(kwin::find_output(outputs, "", true)->first, 1);
  const outputs_t none;
  EXPECT_EQ(kwin::find_output(none, "", true), none.end());
}
