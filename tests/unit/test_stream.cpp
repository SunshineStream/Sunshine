/**
 * @file tests/unit/test_stream.cpp
 * @brief Test src/stream.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio/ip/udp.hpp>
#include <rs.h>

// local includes
#include <src/config.h>
#include <src/network.h>
#include <src/stream.h>
#include <src/utility.h>
#include <src/video_pacer.h>

namespace stream {
  std::vector<uint8_t> concat_and_insert(uint64_t insert_size, uint64_t slice_size, const std::string_view &data1, const std::string_view &data2);
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet);
  bool test_video_senders(bool encrypted);
  bool test_video_control_routes();
  bool test_video_ping_routes();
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
}  // namespace stream

/** @brief Keep shared deadlines stable across timer jitter and idle gaps. */
TEST(StreamPacerTests, BoundsEncryptedBatchesAndRecoversShortOversleep) {
  using namespace std::chrono_literals;
  stream::video_pacer_t pacer;
  EXPECT_EQ(pacer.batch_size(1432), 32u);
  EXPECT_EQ(pacer.batch_size(2048), 31u);
  EXPECT_EQ(pacer.batch_size(65535), 1u);
  const auto start = std::chrono::steady_clock::time_point {} + 1s;
  EXPECT_EQ(pacer.reserve(40000, start), start);
  EXPECT_EQ(pacer.reserve(10000, start), start + 400us);
  EXPECT_EQ(pacer.reserve(40000, start + 600us), start + 600us);
  EXPECT_EQ(pacer.reserve(10000, start + 600us), start + 900us);
  EXPECT_EQ(pacer.reserve(40000, start + 10ms), start + 10ms);
  EXPECT_EQ(pacer.reserve(10000, start + 10ms), start + 10400us);
}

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

/**
 * @brief An occupied secondary port must neither move the sender nor disrupt the primary stream.
 */
TEST(VideoPortTest, RejectsBusySecondPortAndRetriesOnTheSamePort) {
  using boost::asio::ip::udp;
  const auto original = config::sunshine;
  const auto restore = util::fail_guard([&original] {
    config::sunshine = original;
  });
  config::sunshine.port_profile = "standard";
  config::sunshine.monitor_count = 2;
  boost::asio::io_context io;
  const auto loopback = boost::asio::ip::address_v4::loopback();
  udp::socket primary {io};
  udp::socket secondary {io};
  EXPECT_EQ(stream::bind_video_socket(secondary, loopback, 2), -1);
  EXPECT_FALSE(secondary.is_open());

  // Let the OS pick a free port and retry if its adjacent port is already in use.
  for (int attempt = 0; attempt < 16; ++attempt) {
    udp::socket blocker {io, {loopback, 0}};
    const auto port = blocker.local_endpoint().port();
    if (port < 1037 || port > 65522) {
      continue;
    }
    config::sunshine.port = port - 8;
    if (stream::bind_video_socket(primary, loopback, 0) != 0) {
      continue;
    }
    ASSERT_EQ(primary.local_endpoint().port(), port + 1);
    EXPECT_EQ(stream::bind_video_socket(primary, loopback, 1), -1);
    EXPECT_EQ(stream::bind_video_socket(secondary, loopback, 1), -1);
    EXPECT_FALSE(secondary.is_open());
    EXPECT_EQ(primary.local_endpoint().port(), port + 1);
    blocker.close();
    ASSERT_EQ(stream::bind_video_socket(secondary, loopback, 1), 0);
    EXPECT_EQ(secondary.local_endpoint().port(), port);
    EXPECT_EQ(primary.local_endpoint().port(), port + 1);
    return;
  }
  FAIL() << "Could not find adjacent UDP ports on loopback";
}

TEST(StreamPingTests, PacketizesIndependentFramesFromBothReservedPorts) {
  EXPECT_TRUE(stream::test_video_senders(false));
  EXPECT_TRUE(stream::test_video_senders(true));
}

TEST(StreamControlTests, RoutesRecoveryToOnlyTheRequestedVideo) {
  EXPECT_TRUE(stream::test_video_control_routes());
}

TEST(StreamPingTests, RoutesOnlyExactTokensOnTheirReservedSocket) {
  EXPECT_TRUE(stream::test_video_ping_routes());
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
