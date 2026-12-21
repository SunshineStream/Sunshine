/**
 * @file tests/unit/platform/linux/test_rtkit.cpp
 * @brief Tests for RealtimeKit priority limits on Linux.
 */
#ifdef __linux__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <cerrno>
  #include <string_view>
  #include <utility>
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

namespace {
  /**
   * @brief Exercise the priority request sequence without touching the system bus or scheduler.
   */
  class LinuxThreadPriority: public BaseTest {
  protected:
    std::vector<gint32> requests;  ///< Nice levels requested over D-Bus.
    std::vector<int> direct;  ///< Nice levels passed to the kernel.
    int reads = 0;  ///< MinNiceLevel queries.
    int current = 0;  ///< Inherited nice level.
    int query_error = 0;  ///< Error reported by getpriority.
    bool grant_full = false;  ///< Allow the original RealtimeKit request.
    bool grant_retry = true;  ///< Allow the smaller boost.
    bool grant_direct = false;  ///< Allow the full boost via setpriority.
    GVariant *limit = nullptr;  ///< Floating property value consumed by the next read.

    platf::rtkit::priority_ops_t ops {
      .call = [this](const char *iface, const char *method, GVariant *args, const GVariantType *type, int timeout, GError **err) -> GVariant * {
        g_autoptr(GVariant) params = g_variant_ref_sink(args);
        if (std::string_view(method) == "Get") {
          ++reads;
          EXPECT_STREQ(iface, "org.freedesktop.DBus.Properties");
          EXPECT_TRUE(g_variant_type_equal(type, G_VARIANT_TYPE("(v)")));
          EXPECT_EQ(timeout, 250);
          const char *name = nullptr;
          const char *property = nullptr;
          g_variant_get(params, "(&s&s)", &name, &property);
          EXPECT_STREQ(name, "org.freedesktop.RealtimeKit1");
          EXPECT_STREQ(property, "MinNiceLevel");
          return limit ? g_variant_ref_sink(g_variant_new("(v)", std::exchange(limit, nullptr))) : nullptr;
        }

        EXPECT_STREQ(iface, "org.freedesktop.RealtimeKit1");
        EXPECT_STREQ(method, "MakeThreadHighPriority");
        EXPECT_TRUE(g_variant_type_equal(type, G_VARIANT_TYPE_UNIT));
        guint64 tid = 0;
        gint32 nice = 0;
        g_variant_get(params, "(ti)", &tid, &nice);
        EXPECT_EQ(tid, 42U);
        const bool first = requests.empty();
        EXPECT_EQ(timeout, first ? -1 : 250);
        requests.push_back(nice);
        if (first ? grant_full : grant_retry) {
          return g_variant_ref_sink(g_variant_new("()"));
        }
        g_set_error_literal(err, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED, "Denied");
        return nullptr;
      },
      .set_nice = [this](int nice) {
        direct.push_back(nice);
        if (grant_direct) {
          return 0;
        }
        errno = EACCES;
        return -1;
      },
      .get_nice = [this] {
        EXPECT_EQ(errno, 0);
        errno = query_error;
        return current;
      },
    };  ///< Simulated service and kernel operations.
  };
}  // namespace

TEST_F(LinuxThreadPriority, AcceptsInitialGrantWithoutCallingKernel) {
  grant_full = true;
  EXPECT_EQ(platf::rtkit::set_priority(42, -15, ops), 0);
  EXPECT_EQ(requests, std::vector<gint32> {-15});
  EXPECT_TRUE(direct.empty());
  EXPECT_EQ(reads, 0);
}

TEST_F(LinuxThreadPriority, PrefersDirectFullBoostToSmallerGrant) {
  grant_direct = true;
  EXPECT_EQ(platf::rtkit::set_priority(42, -15, ops), 0);
  EXPECT_EQ(requests, std::vector<gint32> {-15});
  EXPECT_EQ(direct, std::vector<int> {-15});
  EXPECT_EQ(reads, 0);
}

TEST_F(LinuxThreadPriority, MissingBusStillTriesTheKernel) {
  ops.call = {};
  EXPECT_EQ(platf::rtkit::set_priority(42, -15, ops), EACCES);
  EXPECT_EQ(direct, std::vector<int> {-15});
  EXPECT_EQ(reads, 0);
}

TEST_F(LinuxThreadPriority, RetriesOnceAfterBothFullRequestsFail) {
  current = -1;  // A valid nice level when errno is zero.
  limit = g_variant_new_int32(-10);
  EXPECT_EQ(platf::rtkit::set_priority(42, -15, ops), 0);
  EXPECT_EQ(requests, (std::vector<gint32> {-15, -10}));
  EXPECT_EQ(direct, std::vector<int> {-15});
  EXPECT_EQ(reads, 1);
}

TEST_F(LinuxThreadPriority, DoesNotLowerAnInheritedBoostOrGuessAfterQueryFailure) {
  for (const int inherited : {-15, -10, -1}) {
    current = inherited;
    query_error = inherited == -1 ? ESRCH : 0;
    limit = g_variant_new_int32(-10);
    requests.clear();
    EXPECT_EQ(platf::rtkit::set_priority(42, -15, ops), EACCES);
    EXPECT_EQ(requests, std::vector<gint32> {-15});
  }
}

TEST_F(LinuxThreadPriority, PreservesKernelErrorOnMissingMalformedOrDeniedFallback) {
  grant_retry = false;
  EXPECT_EQ(platf::rtkit::set_priority(42, -15, ops), EACCES);
  EXPECT_EQ(requests, std::vector<gint32> {-15});
  requests.clear();
  limit = g_variant_new_string("-10");
  EXPECT_EQ(platf::rtkit::set_priority(42, -15, ops), EACCES);
  EXPECT_EQ(requests, std::vector<gint32> {-15});
  requests.clear();
  limit = g_variant_new_int32(-10);
  EXPECT_EQ(platf::rtkit::set_priority(42, -15, ops), EACCES);
  EXPECT_EQ(requests, (std::vector<gint32> {-15, -10}));
}

#endif
