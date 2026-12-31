/**
 * @file tests/unit/test_upnp.cpp
 * @brief Test src/upnp.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <string>

// local includes
#include <src/config.h>
#include <src/upnp.h>
#include <src/utility.h>

/**
 * @brief Forward exactly the configured range and keep the Web UI private unless WAN is explicit.
 */
TEST(UpnpPortTest, MapsEachVideoPortToTheSameExternalPort) {
  const auto original = config::sunshine;
  const auto origin = config::nvhttp.origin_web_ui_allowed;
  const auto restore = util::fail_guard([&] {
    config::sunshine = original;
    config::nvhttp.origin_web_ui_allowed = origin;
  });
  config::sunshine.port = 50007;
  for (const bool compact : {false, true}) {
    config::sunshine.port_profile = compact ? "compact" : "standard";
    for (const int count : {1, 2, 3, 8}) {
      config::sunshine.monitor_count = count;
      for (const bool wan : {false, true}) {
        config::nvhttp.origin_web_ui_allowed = wan ? "wan" : "lan";
        const auto mappings = upnp::port_mappings();
        ASSERT_EQ(mappings.size(), count + (wan ? 6 : 5));
        const auto check = [&](int index, int port, const char *protocol) {
          SCOPED_TRACE(index);
          EXPECT_EQ(mappings[index].port.wan, std::to_string(port));
          EXPECT_EQ(mappings[index].port.lan, mappings[index].port.wan);
          EXPECT_EQ(mappings[index].port.proto, protocol);
        };
        check(0, compact ? 50005 : 50028, "TCP");
        for (int index = 0; index < count; ++index) {
          check(1 + index, (compact ? 50002 : 50016) - index, "UDP");
        }
        check(count + 1, compact ? 50004 : 50018, "UDP");
        check(count + 2, compact ? 50003 : 50017, "UDP");
        check(count + 3, 50007, "TCP");
        check(count + 4, compact ? 50006 : 50002, "TCP");
        if (wan) {
          check(count + 5, 50008, "TCP");
        }
      }
    }
  }
}

TEST(UpnpIsValidIgdTest, RejectsNoIgd) {
  ASSERT_FALSE(upnp::is_valid_igd(upnp::igd_status_e::none));
}

TEST(UpnpIsValidIgdTest, AcceptsConnectedIgd) {
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::connected));
}

#if (MINIUPNPC_API_VERSION >= 18)
TEST(UpnpIsValidIgdTest, AcceptsPrivateIpIgd) {
  // MiniUPnPc 2.2.8+ reports a valid connected IGD with a private IP address as igd_status_e::private_ip.
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::private_ip));
}
#endif

TEST(UpnpIsValidIgdTest, AcceptsDisconnectedIgd) {
  // Regression test for #5462: MiniUPnPc 2.2.8+ reports a valid but disconnected IGD as
  // igd_status_e::disconnected. The old check (status == 1 || status == 2) rejected it, so UPnP port
  // mapping silently failed for routers advertising a valid IGD with NewConnectionStatus=Disconnected.
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::disconnected));
}

TEST(UpnpIsValidIgdTest, RejectsUnknownDevice) {
  ASSERT_FALSE(upnp::is_valid_igd(upnp::igd_status_e::unknown_device));
}

TEST(UpnpIsValidIgdTest, RejectsOutOfRange) {
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(-1)));
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(5)));
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(100)));
}
