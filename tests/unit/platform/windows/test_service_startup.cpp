/**
 * @file tests/unit/platform/windows/test_service_startup.cpp
 * @brief Exercise the startup preference without accessing the installed service.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <expected>
  #include <utility>

  // local includes
  #include "src/platform/windows/service_startup.h"

namespace {
  using service_ctrl::edit_startup;
  using service_ctrl::startup_config_t;
  using service_ctrl::startup_label;
  using service_ctrl::startup_result;

  /**
   * @brief Stand-in for one service, with controllable read and write failures.
   */
  struct service_t {
    DWORD type = SERVICE_AUTO_START;  ///< Current service setting.
    bool delayed = false;  ///< Saved delayed automatic start preference.
    bool reset_delay = false;  ///< Simulate a change to the delayed setting during a write.
    DWORD read_error = ERROR_SUCCESS;  ///< Error for a selected read.
    int fail_read = 0;  ///< Ordinal of the failed read.
    DWORD write_error = ERROR_SUCCESS;  ///< Simulate denied access.
    bool ignore_write = false;  ///< Simulate a concurrent change after a write.
    int reads = 0;  ///< Query counter.
    int writes = 0;  ///< Write attempt counter.

    /**
     * @brief Return the simulated setting or error.
     * @return Start type or simulated query error.
     */
    std::expected<startup_config_t, DWORD> read_startup() {
      if (++reads == fail_read) {
        return std::unexpected(read_error);
      }
      return startup_config_t {type, delayed};
    }

    /**
     * @brief Change only the simulated start type.
     * @param value Requested type.
     * @return Success or simulated write error.
     */
    std::expected<void, DWORD> set_start_type(DWORD value) {
      ++writes;
      if (write_error) {
        return std::unexpected(write_error);
      }
      if (!ignore_write) {
        type = value;
        if (reset_delay) {
          delayed = false;
        }
      }
      return {};
    }
  };

  constexpr auto confirm_startup_change = [](startup_config_t, startup_config_t) {
    return true;
  };  ///< Approve the proposed change.
}  // namespace

/**
 * @brief Automatic and manual start are reversible, with one explicit confirmation per change.
 */
TEST(ServiceStartupTest, ChangesOnlyAfterConfirmation) {
  for (const auto &[initial, target] : {std::pair {SERVICE_AUTO_START, SERVICE_DEMAND_START}, std::pair {SERVICE_DEMAND_START, SERVICE_AUTO_START}}) {
    service_t service;
    service.type = initial;
    int prompts = 0;
    const auto result = edit_startup(service, [&](startup_config_t before, startup_config_t proposed) {
      ++prompts;
      EXPECT_EQ(service.writes, 0);
      EXPECT_EQ(before.type, initial);
      EXPECT_EQ(proposed.type, target);
      return true;
    });
    ASSERT_TRUE(result);
    EXPECT_EQ(*result, startup_result::changed);
    EXPECT_EQ(prompts, 1);
    EXPECT_EQ(service.writes, 1);
    EXPECT_EQ(service.reads, 3);
    EXPECT_EQ(service.type, target);
  }
}

/**
 * @brief Denied access and missing services must never appear as a disabled toggle.
 */
TEST(ServiceStartupTest, QueryErrorsAreNotSettings) {
  for (const DWORD error : {ERROR_ACCESS_DENIED, ERROR_SERVICE_DOES_NOT_EXIST}) {
    for (int stage = 1; stage <= 3; ++stage) {
      service_t service;
      service.fail_read = stage;
      service.read_error = error;
      int prompts = 0;
      const auto result = edit_startup(service, [&](startup_config_t, startup_config_t) {
        ++prompts;
        return true;
      });
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), error);
      EXPECT_EQ(service.writes, stage == 3 ? 1 : 0);
      EXPECT_EQ(prompts, stage == 1 ? 0 : 1);
    }
  }
}

/**
 * @brief Leave disabled or unexpected startup modes to Windows Services.
 */
TEST(ServiceStartupTest, RefusesDisabledAndUnknown) {
  for (const DWORD type : {SERVICE_DISABLED, SERVICE_BOOT_START, SERVICE_SYSTEM_START}) {
    service_t service;
    service.type = type;
    const auto result = edit_startup(service, [](startup_config_t, startup_config_t) {
      ADD_FAILURE() << "Unexpected prompt";
      return true;
    });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), type == SERVICE_DISABLED ? ERROR_SERVICE_DISABLED : ERROR_NOT_SUPPORTED);
    EXPECT_EQ(service.writes, 0);
  }
}

/**
 * @brief Leave a cancelled request alone.
 */
TEST(ServiceStartupTest, CancelDoesNotWrite) {
  service_t service;
  const auto result = edit_startup(service, [](startup_config_t, startup_config_t) {
    return false;
  });
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, startup_result::cancelled);
  EXPECT_EQ(service.writes, 0);
  EXPECT_EQ(service.reads, 1);
}

/**
 * @brief Never overwrite a service that another administrator has disabled or updated.
 */
TEST(ServiceStartupTest, RechecksAfterPrompt) {
  for (const DWORD type : {SERVICE_DISABLED, SERVICE_DEMAND_START}) {
    service_t service;
    const auto result = edit_startup(service, [&](startup_config_t, startup_config_t) {
      service.type = type;
      return true;
    });
    if (type == SERVICE_DISABLED) {
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), ERROR_RETRY);
    } else {
      ASSERT_TRUE(result);
      EXPECT_EQ(*result, startup_result::unchanged);
    }
    EXPECT_EQ(service.writes, 0);
    EXPECT_EQ(service.type, type);
  }
}

/**
 * @brief Reject a non-admin write without retry, fallback or elevation.
 */
TEST(ServiceStartupTest, DeniedChangeLeavesSettingIntact) {
  service_t service;
  service.write_error = ERROR_ACCESS_DENIED;
  const auto result = edit_startup(service, confirm_startup_change);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), ERROR_ACCESS_DENIED);
  EXPECT_EQ(service.type, SERVICE_AUTO_START);
  EXPECT_EQ(service.writes, 1);
}

/**
 * @brief Never report success until the new setting is verified.
 */
TEST(ServiceStartupTest, RequiresVerifiedReadback) {
  service_t service;
  service.ignore_write = true;
  const auto result = edit_startup(service, confirm_startup_change);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), ERROR_RETRY);
  EXPECT_EQ(service.writes, 1);
}

/**
 * @brief Delayed automatic startup remains visible and survives a manual startup cycle.
 */
TEST(ServiceStartupTest, PreservesDelayedStartup) {
  service_t service;
  service.delayed = true;
  for (const DWORD target : {SERVICE_DEMAND_START, SERVICE_AUTO_START}) {
    const auto result = edit_startup(service, [&](startup_config_t before, startup_config_t proposed) {
      EXPECT_STREQ(startup_label(before), target == SERVICE_DEMAND_START ? L"Automatic (Delayed Start)" : L"Manual");
      EXPECT_STREQ(startup_label(proposed), target == SERVICE_DEMAND_START ? L"Manual" : L"Automatic (Delayed Start)");
      return true;
    });
    ASSERT_TRUE(result);
    EXPECT_EQ(*result, startup_result::changed);
    EXPECT_EQ(service.type, target);
    EXPECT_TRUE(service.delayed);
  }
  EXPECT_STREQ(startup_label({SERVICE_AUTO_START, false}), L"Automatic");
}

/**
 * @brief A different delayed setting invalidates the prompt even when the base type is unchanged.
 */
TEST(ServiceStartupTest, RejectsChangedDelay) {
  service_t service;
  const auto result = edit_startup(service, [&](startup_config_t, startup_config_t) {
    service.delayed = true;
    return true;
  });
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), ERROR_RETRY);
  EXPECT_EQ(service.writes, 0);
}

/**
 * @brief Do not report success when the new start type lost the delayed preference.
 */
TEST(ServiceStartupTest, VerifiesDelayOnReadback) {
  service_t service;
  service.delayed = true;
  service.reset_delay = true;
  const auto result = edit_startup(service, confirm_startup_change);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), ERROR_RETRY);
  EXPECT_EQ(service.writes, 1);
}

/**
 * @brief Service status is separate from config file defaults and query errors.
 */
TEST(ServiceStartupTest, ReportsTheEffectiveStartupMode) {
  using service_ctrl::startup_key;
  EXPECT_EQ(startup_key(startup_config_t {SERVICE_AUTO_START, false}), "automatic");
  EXPECT_EQ(startup_key(startup_config_t {SERVICE_AUTO_START, true}), "delayed");
  EXPECT_EQ(startup_key(startup_config_t {SERVICE_DEMAND_START, true}), "manual");
  EXPECT_EQ(startup_key(startup_config_t {SERVICE_DISABLED, false}), "disabled");
  EXPECT_EQ(startup_key(startup_config_t {SERVICE_SYSTEM_START, false}), "unavailable");
  EXPECT_EQ(startup_key(std::unexpected(DWORD {ERROR_SERVICE_DOES_NOT_EXIST})), "missing");
  EXPECT_EQ(startup_key(std::unexpected(DWORD {ERROR_ACCESS_DENIED})), "unavailable");
}
#endif
