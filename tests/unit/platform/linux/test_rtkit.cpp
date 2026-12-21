/**
 * @file tests/unit/platform/linux/test_rtkit.cpp
 * @brief Tests for RealtimeKit priority limits on Linux.
 */
#ifdef __linux__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <vector>

  // lib includes
  #include <gio/gio.h>

  // local includes
  #include "src/platform/linux/rtkit.h"

namespace {
  /**
   * @brief Record RealtimeKit requests without changing the test runner's priority or contacting the system bus.
   */
  class LinuxRealtimeKit: public BaseTest {
  protected:
    /**
     * @brief Simulate the service response after an unsuccessful priority request.
     * @param requested Original nice level.
     * @param failure Error returned by the service, or null if no connection was available.
     * @param minimum Floating MinNiceLevel value, or null if the property could not be read.
     * @return True if the service granted a smaller boost.
     */
    bool retry(gint32 requested, const GError *failure, GVariant *minimum) {
      g_autoptr(GVariant) reply = minimum ? g_variant_ref_sink(g_variant_new("(v)", minimum)) : nullptr;
      const auto read_minimum = [&] {
        ++reads;
        return reply ? g_variant_ref(reply) : nullptr;
      };
      const auto apply = [&](gint32 nice) {
        requests.push_back(nice);
        return granted;
      };
      return platf::rtkit::retry_high_priority(requested, failure, read_minimum, apply);
    }

    int reads = 0;  ///< Number of MinNiceLevel lookups.
    std::vector<gint32> requests;  ///< Nice levels requested after the original failure.
    bool granted = true;  ///< Whether the service accepts a second request.
  };
}  // namespace

TEST_F(LinuxRealtimeKit, RetriesDeniedCriticalRequestAtPermittedLevel) {
  g_autoptr(GError) denied = g_error_new_literal(G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED, "Denied");
  EXPECT_TRUE(retry(-15, denied, g_variant_new_int32(-10)));
  EXPECT_EQ(reads, 1);
  EXPECT_EQ(requests, std::vector<gint32> {-10});
}

TEST_F(LinuxRealtimeKit, LeavesUnavailableServicesAndOrdinaryPrioritiesAlone) {
  g_autoptr(GError) missing = g_error_new_literal(G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN, "Unavailable");
  g_autoptr(GError) denied = g_error_new_literal(G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED, "Denied");
  EXPECT_FALSE(retry(-15, nullptr, nullptr));
  EXPECT_FALSE(retry(-15, missing, nullptr));
  EXPECT_FALSE(retry(0, denied, nullptr));
  EXPECT_FALSE(retry(10, denied, nullptr));
  EXPECT_EQ(reads, 0);
  EXPECT_TRUE(requests.empty());
}

TEST_F(LinuxRealtimeKit, RequiresAUsableSmallerBoost) {
  g_autoptr(GError) denied = g_error_new_literal(G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED, "Denied");
  for (const auto limit : {-20, -15, 0, 10}) {
    EXPECT_FALSE(retry(-15, denied, g_variant_new_int32(limit)));
  }
  EXPECT_FALSE(retry(-15, denied, nullptr));
  EXPECT_FALSE(retry(-15, denied, g_variant_new_string("-10")));
  EXPECT_TRUE(requests.empty());
}

TEST_F(LinuxRealtimeKit, ReportsFailureWhenThePermittedRequestIsAlsoDenied) {
  g_autoptr(GError) denied = g_error_new_literal(G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED, "Denied");
  granted = false;
  EXPECT_FALSE(retry(-10, denied, g_variant_new_int32(-5)));
  EXPECT_EQ(requests, std::vector<gint32> {-5});
}

#endif
