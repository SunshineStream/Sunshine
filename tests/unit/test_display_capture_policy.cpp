/**
 * @file tests/unit/test_display_capture_policy.cpp
 * @brief Tests for Windows capture output eligibility.
 */
// test includes
#include "../tests_common.h"

// local includes
#include "src/platform/windows/display_capture_policy.h"

TEST(DisplayCapturePolicy, ExplicitWgcSkipsDesktopDuplication) {
  auto probe = [] {
    ADD_FAILURE() << "Explicit WGC should skip the Desktop Duplication probe";
    return false;
  };

  EXPECT_TRUE(platf::dxgi::is_capture_output_eligible(true, "wgc", probe));
  EXPECT_FALSE(platf::dxgi::is_capture_output_eligible(false, "wgc", probe));
}

TEST(DisplayCapturePolicy, DesktopDuplicationAndAutoRequireSuccessfulProbe) {
  for (auto capture : {"ddx", ""}) {
    EXPECT_TRUE(platf::dxgi::is_capture_output_eligible(true, capture, [] {
      return true;
    }));
    EXPECT_FALSE(platf::dxgi::is_capture_output_eligible(true, capture, [] {
      return false;
    }));
    EXPECT_FALSE(platf::dxgi::is_capture_output_eligible(false, capture, [] {
      ADD_FAILURE() << "Detached outputs should skip the Desktop Duplication probe";
      return true;
    }));
  }
}
