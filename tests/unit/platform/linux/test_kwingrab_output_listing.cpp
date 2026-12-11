/**
 * @file tests/unit/platform/linux/test_kwingrab_output_listing.cpp
 * @brief Verify that listing KWin outputs for the web UI has no capture-side effects.
 */

#ifdef SUNSHINE_BUILD_KWIN
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <cstdlib>
  #include <optional>
  #include <string>

  // local includes
  #include "src/platform/linux/misc.h"

namespace {
  /**
   * @brief Set or unset an environment variable while the object lives.
   */
  class scoped_env_t {
  public:
    /**
     * @brief Install a temporary value.
     * @param name Environment variable to override.
     * @param value Temporary value used while this guard exists.
     */
    scoped_env_t(const char *name, const std::string &value):
        name_ {name} {
      if (const char *previous = std::getenv(name)) {  // NOSONAR(cpp:S1874): `_dupenv_s` not available
        previous_ = previous;
      }
      setenv(name, value.c_str(), 1);
    }

    /**
     * @brief Restore the saved value or remove a variable that was originally absent.
     */
    ~scoped_env_t() {
      if (previous_) {
        setenv(name_, previous_->c_str(), 1);
      } else {
        unsetenv(name_);
      }
    }

    scoped_env_t(const scoped_env_t &) = delete;
    scoped_env_t &operator=(const scoped_env_t &) = delete;

  private:
    const char *name_;  ///< Environment variable restored when the guard is destroyed.
    std::optional<std::string> previous_;  ///< Previous value, or no value when the variable was absent.
  };
}  // namespace

/**
 * @brief A read-only listing must not enter the KWin permission setup.
 *
 * The KWin permission helper writes a .desktop file and waits three seconds for KDE
 * to notice it. That belongs to capture setup, never to GET /api/display-outputs.
 * The missing Wayland socket keeps the test independent of a running compositor:
 * the setup counter is checked before any connection attempt could hide the effect.
 */
TEST(KwinOutputListingTest, DoesNotPrepareScreencastPermissions) {
  const scoped_env_t wayland_display {"WAYLAND_DISPLAY", "sunshine-test-missing-wayland"};

  const auto setup_calls_before = platf::kwin_permission_setup_calls_for_testing();
  const auto outputs = platf::kwin_output_names();

  EXPECT_EQ(platf::kwin_permission_setup_calls_for_testing(), setup_calls_before)
    << "listing KWin outputs entered the screencast permission helper";
  EXPECT_TRUE(outputs.empty()) << "outputs were listed without a Wayland session";
}
#endif
