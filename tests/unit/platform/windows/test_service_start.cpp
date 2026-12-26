/**
 * @file tests/unit/platform/windows/test_service_start.cpp
 * @brief Verify the Windows service launch delay for automatic and manual starts.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <limits>

  // local includes
  #include <src/platform/windows/service_start.h>

/**
 * @brief Accept both automatic start modes and both ends of the supported interval.
 */
TEST(ServiceStartTest, UsesConfiguredDelayOnlyForAutomaticStarts) {
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_AUTO, 180), 180000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_DELAYEDAUTO, 4), 4000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_AUTO | SERVICE_START_REASON_DELAYEDAUTO, 300), 300000U);
}

/**
 * @brief Ignore the setting unless the service was started automatically at boot.
 */
TEST(ServiceStartTest, PreservesManualAndRecoveryTiming) {
  EXPECT_EQ(service_start::initial_delay_ms(0, 180), 3000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_DEMAND, 180), 3000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_TRIGGER, 180), 3000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_RESTART_ON_FAILURE, 180), 3000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_AUTO | SERVICE_START_REASON_RESTART_ON_FAILURE, 180), 3000U);
}

/**
 * @brief Keep the normal wait when the value is missing, too small or large enough to overflow.
 */
TEST(ServiceStartTest, RejectsInvalidSecondsBeforeConversion) {
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_AUTO, 0), 3000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_AUTO, 2), 3000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_AUTO, 3), 3000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_AUTO, 301), 3000U);
  EXPECT_EQ(service_start::initial_delay_ms(SERVICE_START_REASON_AUTO, (std::numeric_limits<DWORD>::max)()), 3000U);
}
#endif
