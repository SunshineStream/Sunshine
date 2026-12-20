/**
 * @file tests/unit/test_stream.cpp
 * @brief Test src/stream.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <rs.h>

// local includes
#include <src/config.h>
#include <src/network.h>
#include <src/utility.h>

namespace stream {
  std::vector<uint8_t> concat_and_insert(uint64_t insert_size, uint64_t slice_size, const std::string_view &data1, const std::string_view &data2);
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet);
  bool test_receive_ping_endpoints(bool session_id_pings);
  std::optional<std::pair<std::uint32_t, std::uint32_t>> test_accepted_peer_timeout();

  namespace fec {
    /**
     * @brief Return the production video FEC data-shard limit.
     *
     * @param percentage Recovery-shard percentage between 0 and 100.
     * @return Maximum data shards in one 8-bit Reed-Solomon block.
     */
    int max_data_shards(int percentage);
  }  // namespace fec

  namespace session {
    /**
     * @brief Actions the host must perform when the last streaming session ends.
     */
    struct last_session_actions_t {
      bool revert_display_config;  ///< True when the display configuration must be reverted.
      bool terminate_gamepads;  ///< True when virtual gamepads must be terminated.
    };

    /**
     * @brief Decide what the host must do when the last streaming session ends.
     *
     * @param was_input_only True when only the synthetic Input Only placeholder ran.
     * @param app_running True when a real application is still running.
     * @param revert_on_disconnect Value of the display device config_revert_on_disconnect setting.
     * @return The actions to perform for the last session.
     */
    last_session_actions_t last_session_actions(bool was_input_only, bool app_running, bool revert_on_disconnect);

    /**
     * @brief Plan for the tracked app process exiting while sessions remain.
     */
    struct app_exit_plan_t {
      std::vector<std::size_t> stop;  ///< Indices of the sessions that must be stopped.
      bool keep_running;  ///< True when the broadcast must keep running for the Input Only sessions.
      bool restore_placeholder;  ///< True when the Input Only placeholder must be restored for the survivors.
    };

    /**
     * @brief Decide how to handle the tracked app exiting while sessions remain.
     *
     * @param session_is_input_only Input-only flag of each tracked session, in session order.
     * @return The sessions to stop, whether the broadcast survives, and whether the placeholder must be restored.
     */
    app_exit_plan_t plan_app_exit(const std::vector<bool> &session_is_input_only);

    /**
     * @brief Collect the client identities whose virtual gamepads must be released after sessions stop.
     *
     * @param stopped_ids Client identities of the sessions that were stopped.
     * @param kept_ids Client identities of the sessions that remain active.
     * @return Non-empty stopped identities absent from kept_ids, each returned once in first-seen order.
     */
    std::vector<std::string> gamepads_to_release(const std::vector<std::string> &stopped_ids, const std::vector<std::string> &kept_ids);
  }  // namespace session
}  // namespace stream

/**
 * @brief Preserve the 8-bit shard limits for disabled, default, and maximum FEC.
 */
TEST(StreamFecTests, PreservesVideoShardLimits) {
  EXPECT_EQ(stream::fec::max_data_shards(0), 255);
  EXPECT_EQ(stream::fec::max_data_shards(20), 212);
  EXPECT_EQ(stream::fec::max_data_shards(100), 127);
}

/**
 * @brief Every supported FEC percentage fills the encoder without exceeding its shard limit.
 */
TEST(StreamFecTests, FitsDataAndRoundedParityWithinEncoderLimit) {
  for (int percentage = 1; percentage <= 100; ++percentage) {
    SCOPED_TRACE(percentage);
    const auto data_shards = stream::fec::max_data_shards(percentage);
    const auto parity_shards = (data_shards * percentage + 99) / 100;
    auto encoder = reed_solomon_new(data_shards, parity_shards);
    ASSERT_NE(encoder, nullptr);
    reed_solomon_release(encoder);

    const auto next_data_shards = data_shards + 1;
    const auto next_parity_shards = (next_data_shards * percentage + 99) / 100;
    EXPECT_GT(next_data_shards + next_parity_shards, RS8_DATA_SHARDS_MAX);
  }
}

TEST(StreamPingTests, KeepsLegacyAudioAndVideoSenderEndpointsSeparate) {
  for (int attempt = 0; attempt < 20; ++attempt) {
    ASSERT_TRUE(stream::test_receive_ping_endpoints(false)) << "Attempt " << attempt;
  }
}

TEST(StreamPingTests, KeepsSessionIdAudioAndVideoSenderEndpointsSeparate) {
  for (int attempt = 0; attempt < 20; ++attempt) {
    ASSERT_TRUE(stream::test_receive_ping_endpoints(true)) << "Attempt " << attempt;
  }
}

/**
 * @brief The accepted control peer's ENet retry window is extended to ping_timeout but never shortened below
 * ENet's default minimum and maximum.
 */
TEST(StreamControlTests, ConfiguresPeerTimeoutOnConnect) {
  using namespace std::chrono_literals;
  const auto original = config::stream.ping_timeout;
  auto restore = util::fail_guard([original] {
    config::stream.ping_timeout = original;
  });

  struct expected_t {
    std::chrono::milliseconds ping_timeout;
    std::uint32_t minimum;
    std::uint32_t maximum;
  };

  for (const auto &[ping_timeout, minimum, maximum] : {
         expected_t {1000ms, 5000, 30000},
         expected_t {10000ms, 10000, 30000},
         expected_t {45000ms, 45000, 45000},
       }) {
    SCOPED_TRACE(ping_timeout.count());
    config::stream.ping_timeout = ping_timeout;
    const auto timeout = stream::test_accepted_peer_timeout();
    config::stream.ping_timeout = original;
    ASSERT_TRUE(timeout.has_value());
    EXPECT_EQ(timeout->first, minimum);
    EXPECT_EQ(timeout->second, maximum);
  }
}

TEST(ConcatAndInsertTests, ConcatNoInsertionTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(0, 2, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {'a', 'b', 'c', 'd', 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ConcatAndInsertTests, ConcatLargeStrideTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(1, b1.size() + b2.size() + 1, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {0, 'a', 'b', 'c', 'd', 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ConcatAndInsertTests, ConcatSmallStrideTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(1, 1, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {0, 'a', 0, 'b', 0, 'c', 0, 'd', 0, 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ControlPacketTests, RejectsZeroLengthPacket) {
  net::packet_t packet {enet_packet_create(nullptr, 0, 0)};

  ASSERT_NE(packet, nullptr);
  EXPECT_EQ(packet->data, nullptr);
  EXPECT_EQ(stream::parse_control_packet(*packet), std::nullopt);
}

TEST(ControlPacketTests, RejectsOneBytePacket) {
  const std::uint8_t data {0x06};
  net::packet_t packet {enet_packet_create(&data, sizeof(data), 0)};

  ASSERT_NE(packet, nullptr);
  EXPECT_EQ(stream::parse_control_packet(*packet), std::nullopt);
}

TEST(ControlPacketTests, AcceptsTypeWithoutPayload) {
  const std::array<std::uint8_t, 2> data {0x06, 0x02};
  net::packet_t packet {enet_packet_create(data.data(), data.size(), 0)};

  ASSERT_NE(packet, nullptr);
  auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x0206);
  EXPECT_TRUE(message->second.empty());
}

TEST(ControlPacketTests, AcceptsTypeAndPayload) {
  const std::array<std::uint8_t, 5> data {0x06, 0x02, 'a', 'b', 'c'};
  net::packet_t packet {enet_packet_create(data.data(), data.size(), 0)};

  ASSERT_NE(packet, nullptr);
  auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x0206);
  EXPECT_EQ(message->second, "abc");
}

/**
 * @brief A running app keeps the configured revert behavior and keeps the gamepads alive.
 */
TEST(StreamLastSessionTests, AppRunningFollowsSettingAndKeepsGamepads) {
  const auto on = stream::session::last_session_actions(false, true, true);
  EXPECT_TRUE(on.revert_display_config);
  EXPECT_FALSE(on.terminate_gamepads);

  const auto off = stream::session::last_session_actions(false, true, false);
  EXPECT_FALSE(off.revert_display_config);
  EXPECT_FALSE(off.terminate_gamepads);
}

/**
 * @brief A normal last session with no app running always reverts and terminates gamepads.
 */
TEST(StreamLastSessionTests, NothingRunningRevertsAndTerminatesGamepads) {
  const auto actions = stream::session::last_session_actions(false, false, false);
  EXPECT_TRUE(actions.revert_display_config);
  EXPECT_TRUE(actions.terminate_gamepads);
}

/**
 * @brief An Input Only last session terminates gamepads without a display revert.
 */
TEST(StreamLastSessionTests, InputOnlyTerminatesGamepadsWithoutRevert) {
  const auto actions = stream::session::last_session_actions(true, false, false);
  EXPECT_FALSE(actions.revert_display_config);
  EXPECT_TRUE(actions.terminate_gamepads);
}

/**
 * @brief An Input Only last session never starts a display revert even when revert-on-disconnect is enabled.
 */
TEST(StreamLastSessionTests, InputOnlyWithRevertOnDisconnectSkipsDisplayRevert) {
  const auto actions = stream::session::last_session_actions(true, false, true);
  EXPECT_FALSE(actions.revert_display_config);
  EXPECT_TRUE(actions.terminate_gamepads);
}

/**
 * @brief A mixed session set stops only the video sessions while the Input Only client keeps the broadcast alive.
 */
TEST(StreamAppExitTests, KeepsInputOnlySessionsWhenTrackedAppExits) {
  const auto plan = stream::session::plan_app_exit({false, true, false});

  EXPECT_EQ(plan.stop, (std::vector<std::size_t> {0, 2}));
  EXPECT_TRUE(plan.keep_running);
  EXPECT_TRUE(plan.restore_placeholder);
}

/**
 * @brief A session set without Input Only clients keeps today's shutdown behavior.
 */
TEST(StreamAppExitTests, StopsEverySessionWhenNoInputOnlyRemains) {
  const auto plan = stream::session::plan_app_exit({false, false});

  EXPECT_EQ(plan.stop, (std::vector<std::size_t> {0, 1}));
  EXPECT_FALSE(plan.keep_running);
  EXPECT_FALSE(plan.restore_placeholder);
}

/**
 * @brief A session set of only Input Only clients stops nothing and keeps the broadcast alive.
 */
TEST(StreamAppExitTests, KeepsAllSessionsWhenOnlyInputOnlyRemains) {
  const auto plan = stream::session::plan_app_exit({true, true});

  EXPECT_TRUE(plan.stop.empty());
  EXPECT_TRUE(plan.keep_running);
  EXPECT_TRUE(plan.restore_placeholder);
}

/**
 * @brief A stopped client with no surviving session releases its gamepads.
 */
TEST(StreamGamepadReleaseTests, ReleasesStoppedClientWithoutKeptSession) {
  const auto released = stream::session::gamepads_to_release({"client-a"}, {});

  EXPECT_EQ(released, (std::vector<std::string> {"client-a"}));
}

/**
 * @brief A stopped client that still has a kept Input Only session keeps its gamepads.
 */
TEST(StreamGamepadReleaseTests, KeepsGamepadsWhenClientStillHasKeptSession) {
  const auto released = stream::session::gamepads_to_release({"client-a"}, {"client-a"});

  EXPECT_TRUE(released.empty());
}

/**
 * @brief An empty client identity never releases gamepads.
 */
TEST(StreamGamepadReleaseTests, IgnoresEmptyClientId) {
  const auto released = stream::session::gamepads_to_release({""}, {});

  EXPECT_TRUE(released.empty());
}

/**
 * @brief Duplicate stopped client identities release their gamepads only once.
 */
TEST(StreamGamepadReleaseTests, ReleasesDuplicateClientOnce) {
  const auto released = stream::session::gamepads_to_release({"client-a", "client-a"}, {});

  EXPECT_EQ(released, (std::vector<std::string> {"client-a"}));
}

/**
 * @brief A kept client keeps its gamepads while the other stopped client releases them.
 */
TEST(StreamGamepadReleaseTests, ReleasesOnlyStoppedClientNotInKeptIds) {
  const auto released = stream::session::gamepads_to_release({"client-a", "client-b"}, {"client-a"});

  EXPECT_EQ(released, (std::vector<std::string> {"client-b"}));
}
