/**
 * @file tests/unit/test_nvhttp_launch.cpp
 * @brief Test the controller mask in GameStream launch and resume requests.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <memory>
#include <optional>
#include <string>

// local includes
#include <src/nvhttp.h>
#include <src/rtsp.h>

namespace nvhttp {
  /**
   * @brief Build the session shared by the launch and resume handlers.
   * @param host_audio Whether the host plays audio locally.
   * @param args Parsed HTTP query parameters.
   * @return The session passed to the streaming and application layers.
   */
  std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(bool host_audio, const SimpleWeb::CaseInsensitiveMultimap &args);
}  // namespace nvhttp

namespace {
  /**
   * @brief Read the mask from a launch request with the supplied query parameters.
   * @param query Additional query parameters, or an empty string to omit the mask.
   * @return The client-provided number, or no value for a missing or invalid mask.
   */
  std::optional<int> launch_mask(const std::string &query) {
    const auto args = SimpleWeb::QueryString::parse("rikey=00112233445566778899aabbccddeeff&rikeyid=1&appid=1&" + query);
    return nvhttp::make_launch_session(false, args)->gcmap;
  }
}  // namespace

/**
 * @brief Preserve Moonlight Android's signed decimal mask for app commands.
 */
TEST(NvhttpLaunch, KeepsSignedControllerMasks) {
  EXPECT_EQ(launch_mask("gcmap=-1"), -1);
  EXPECT_EQ(launch_mask("gcmap=-32768"), -32768);
}

/**
 * @brief Explicit zero releases all inherited controllers and differs from an omitted mask.
 */
TEST(NvhttpLaunch, KeepsZeroAndUnsignedControllerMasks) {
  EXPECT_EQ(launch_mask("gcmap=0"), 0);
  EXPECT_EQ(launch_mask("gcmap=65535"), 65535);
  EXPECT_EQ(launch_mask(""), std::nullopt);
}

/**
 * @brief Reject incomplete and out-of-range values without clearing inherited controllers.
 */
TEST(NvhttpLaunch, IgnoresInvalidControllerMasks) {
  EXPECT_EQ(launch_mask("gcmap="), std::nullopt);
  EXPECT_EQ(launch_mask("gcmap=1x"), std::nullopt);
  EXPECT_EQ(launch_mask("gcmap=-32769"), std::nullopt);
  EXPECT_EQ(launch_mask("gcmap=65536"), std::nullopt);
}
