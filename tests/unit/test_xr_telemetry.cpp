/**
 * @file tests/unit/test_xr_telemetry.cpp
 * @brief Tests for the host-side XR telemetry receiver.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <bit>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// lib includes
#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

// local includes
#include <src/xr_telemetry.h>

namespace {
  constexpr std::uint32_t k_magic = 0x41585231;  ///< AXR1 header magic.
  using udp = boost::asio::ip::udp;  ///< Short alias for the test client sockets.

  /**
   * @brief Append a big-endian 16-bit integer.
   *
   * @param out Destination bytes.
   * @param value Value to append.
   */
  void put_u16(std::vector<std::uint8_t> &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
  }

  /**
   * @brief Append a big-endian 32-bit integer.
   *
   * @param out Destination bytes.
   * @param value Value to append.
   */
  void put_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    for (int i = 3; i >= 0; --i) {
      out.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
    }
  }

  /**
   * @brief Append a big-endian 64-bit integer.
   *
   * @param out Destination bytes.
   * @param value Value to append.
   */
  void put_u64(std::vector<std::uint8_t> &out, std::uint64_t value) {
    for (int i = 7; i >= 0; --i) {
      out.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
    }
  }

  /**
   * @brief Append a big-endian IEEE-754 float.
   *
   * @param out Destination bytes.
   * @param value Value to append.
   */
  void put_f32(std::vector<std::uint8_t> &out, float value) {
    std::uint32_t bits = 0;
    bits = std::bit_cast<std::uint32_t>(value);
    put_u32(out, bits);
  }

  /**
   * @brief Read a big-endian 32-bit integer from a test buffer.
   *
   * @param p Source bytes.
   * @return Decoded value.
   */
  std::uint32_t read_u32(const std::uint8_t *p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
  }

  /**
   * @brief Read a big-endian 64-bit integer from a test buffer.
   *
   * @param p Source bytes.
   * @return Decoded value.
   */
  std::uint64_t read_u64(const std::uint8_t *p) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
      value = (value << 8) | p[i];
    }
    return value;
  }

  /**
   * @brief Build an AXR1 packet with the standard header.
   *
   * @param type Packet type byte.
   * @param sequence Packet sequence number.
   * @param payload Payload bytes.
   * @return Complete datagram bytes.
   */
  std::vector<std::uint8_t> make_packet(std::uint8_t type, std::uint32_t sequence, const std::vector<std::uint8_t> &payload) {
    std::vector<std::uint8_t> out;
    put_u32(out, k_magic);
    out.push_back(1);
    out.push_back(type);
    put_u32(out, sequence);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
  }

  /**
   * @brief Build an IMU-style payload (timestamp plus three floats).
   *
   * @param time_ns Device timestamp.
   * @param values Three values.
   * @return Payload bytes.
   */
  std::vector<std::uint8_t> vector_payload(std::uint64_t time_ns, float x, float y, float z) {
    std::vector<std::uint8_t> payload;
    put_u64(payload, time_ns);
    put_f32(payload, x);
    put_f32(payload, y);
    put_f32(payload, z);
    return payload;
  }

  /**
   * @brief Build the shared type-11 input prefix.
   *
   * @param time_ns Device timestamp.
   * @param kind Input kind.
   * @param flags Wire flags.
   * @param source Android input source bits.
   * @param device_id Android input device id.
   * @return Prefix bytes.
   */
  std::vector<std::uint8_t> input_prefix(std::uint64_t time_ns, std::uint8_t kind, std::uint8_t flags, std::uint32_t source, std::int32_t device_id) {
    std::vector<std::uint8_t> payload;
    put_u64(payload, time_ns);
    payload.push_back(kind);
    payload.push_back(flags);
    put_u32(payload, source);
    put_u32(payload, static_cast<std::uint32_t>(device_id));
    return payload;
  }

  /**
   * @brief Send one datagram to a loopback receiver.
   *
   * @param port Receiver UDP port.
   * @param bytes Datagram bytes.
   */
  void send_datagram(std::uint16_t port, const std::vector<std::uint8_t> &bytes) {
    boost::asio::io_context io;
    udp::socket sock(io);
    sock.open(udp::v4());
    sock.send_to(boost::asio::buffer(bytes), udp::endpoint(boost::asio::ip::address_v4::loopback(), port));
  }

  /**
   * @brief Poll a receiver's JSON status until a predicate holds or the timeout expires.
   *
   * @tparam Predicate Callable taking the status JSON.
   * @param receiver Receiver to poll.
   * @param predicate Condition that ends the wait.
   * @return The latest status JSON, or the last one read on timeout.
   */
  template<typename Predicate>
  nlohmann::json wait_for_status(const xr_telemetry::receiver &receiver, Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    nlohmann::json status;
    do {
      status = receiver.status_json();
      if (predicate(status)) {
        return status;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);
    return status;
  }
}  // namespace

TEST(XRTelemetryReceiverTests, IdleStatusHasCompleteShape) {
  xr_telemetry::receiver receiver;
  const auto status = receiver.status_json();
  EXPECT_FALSE(status["listening"].get<bool>());
  EXPECT_EQ(status["port"].get<int>(), 0);
  EXPECT_EQ(status["malformed_packets"].get<std::uint64_t>(), 0);
  EXPECT_TRUE(status["gyro"].is_null());
  EXPECT_TRUE(status["head_pose"].is_null());
  EXPECT_TRUE(status["display"].is_null());
  EXPECT_TRUE(status["client_stats"].is_null());
  ASSERT_EQ(status["hands"].size(), 2);
  EXPECT_EQ(status["hands"][0]["hand"].get<std::string>(), "left");
  EXPECT_EQ(status["hands"][1]["hand"].get<std::string>(), "right");
  ASSERT_EQ(status["depth"].size(), 4);
  EXPECT_EQ(status["depth"][0]["view"].get<std::string>(), "mono");
  EXPECT_EQ(status["depth"][1]["view"].get<std::string>(), "left");
  EXPECT_EQ(status["depth"][2]["view"].get<std::string>(), "right");
  EXPECT_EQ(status["depth"][3]["view"].get<std::string>(), "camera2");
  EXPECT_EQ(status["packets"]["head_pose"].get<std::uint64_t>(), 0);
  EXPECT_EQ(status["packets"]["input"].get<std::uint64_t>(), 0);
  EXPECT_EQ(status["input"]["packets"].get<std::uint64_t>(), 0);
  EXPECT_TRUE(status["input"]["key"].is_null());
  EXPECT_TRUE(status["input"]["motion"].is_null());
  EXPECT_TRUE(status["input"]["controller"].is_null());
}

TEST(XRTelemetryReceiverTests, StartBindsEphemeralPortAndStops) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  EXPECT_TRUE(receiver.is_running());
  const auto port = receiver.port();
  ASSERT_GT(port, 0);
  const auto status = receiver.status_json();
  EXPECT_TRUE(status["listening"].get<bool>());
  EXPECT_EQ(status["port"].get<int>(), port);
  receiver.stop();
  EXPECT_FALSE(receiver.is_running());
}

TEST(XRTelemetryReceiverTests, ImuHeadPoseDisplayAndStatsUpdateLatest) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  send_datagram(port, make_packet(1, 1, vector_payload(111, 0.25F, -0.5F, 1.25F)));
  send_datagram(port, make_packet(2, 2, vector_payload(222, 0.125F, 0.5F, -1.0F)));

  std::vector<std::uint8_t> rotation;
  put_u64(rotation, 333);
  put_f32(rotation, 0.0F);
  put_f32(rotation, 0.0F);
  put_f32(rotation, 0.0F);
  put_f32(rotation, 1.0F);
  send_datagram(port, make_packet(3, 3, rotation));

  std::vector<std::uint8_t> head;
  put_u64(head, 444);
  put_f32(head, 1.5F);
  put_f32(head, -0.5F);
  put_f32(head, 2.0F);
  put_f32(head, 0.0F);
  put_f32(head, 0.0F);
  put_f32(head, 0.0F);
  put_f32(head, 1.0F);
  send_datagram(port, make_packet(7, 4, head));

  std::vector<std::uint8_t> display;
  put_f32(display, 72.5F);
  put_u32(display, 3840);
  put_u32(display, 2160);
  put_u32(display, 420);
  send_datagram(port, make_packet(8, 5, display));

  std::vector<std::uint8_t> stats;
  put_u64(stats, 10);
  put_u64(stats, 2);
  put_u64(stats, static_cast<std::uint64_t>(static_cast<std::int64_t>(-500)));
  put_u64(stats, 1000);
  send_datagram(port, make_packet(6, 6, stats));

  const auto status = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["packets"]["gyro"].get<std::uint64_t>() == 1 &&
           j["packets"]["accel"].get<std::uint64_t>() == 1 &&
           j["packets"]["rotation"].get<std::uint64_t>() == 1 &&
           j["packets"]["head_pose"].get<std::uint64_t>() == 1 &&
           j["packets"]["display"].get<std::uint64_t>() == 1 &&
           j["packets"]["stats"].get<std::uint64_t>() == 1;
  });

  EXPECT_EQ(status["packets"]["stats"].get<std::uint64_t>(), 1);
  EXPECT_GT(status["bytes_received"].get<std::uint64_t>(), 0);
  EXPECT_EQ(status["gyro"]["time_ns"].get<std::uint64_t>(), 111);
  EXPECT_NEAR(status["gyro"]["value"][0].get<float>(), 0.25F, 0.0001F);
  EXPECT_NEAR(status["gyro"]["value"][1].get<float>(), -0.5F, 0.0001F);
  EXPECT_NEAR(status["gyro"]["value"][2].get<float>(), 1.25F, 0.0001F);
  EXPECT_EQ(status["accel"]["time_ns"].get<std::uint64_t>(), 222);
  EXPECT_NEAR(status["accel"]["value"][0].get<float>(), 0.125F, 0.0001F);
  EXPECT_EQ(status["rotation"]["time_ns"].get<std::uint64_t>(), 333);
  EXPECT_NEAR(status["rotation"]["value"][3].get<float>(), 1.0F, 0.0001F);
  EXPECT_EQ(status["head_pose"]["time_ns"].get<std::uint64_t>(), 444);
  EXPECT_NEAR(status["head_pose"]["position"][0].get<float>(), 1.5F, 0.0001F);
  EXPECT_NEAR(status["head_pose"]["position"][1].get<float>(), -0.5F, 0.0001F);
  EXPECT_NEAR(status["head_pose"]["position"][2].get<float>(), 2.0F, 0.0001F);
  EXPECT_NEAR(status["head_pose"]["rotation"][3].get<float>(), 1.0F, 0.0001F);
  EXPECT_NEAR(status["display"]["refresh_hz"].get<float>(), 72.5F, 0.0001F);
  EXPECT_EQ(status["display"]["width"].get<std::uint32_t>(), 3840U);
  EXPECT_EQ(status["display"]["height"].get<std::uint32_t>(), 2160U);
  EXPECT_EQ(status["display"]["density_dpi"].get<std::uint32_t>(), 420U);
  EXPECT_EQ(status["client_stats"]["sent"].get<std::uint64_t>(), 10U);
  EXPECT_EQ(status["client_stats"]["dropped"].get<std::uint64_t>(), 2U);
  EXPECT_EQ(status["client_stats"]["clock_offset_ns"].get<std::int64_t>(), -500);
  EXPECT_EQ(status["client_stats"]["rtt_ns"].get<std::uint64_t>(), 1000U);
}

TEST(XRTelemetryReceiverTests, HandPacketsKeepLatestJointsPerHand) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  std::vector<std::uint8_t> left;
  put_u64(left, 500);
  left.push_back(0);
  left.push_back(1);
  put_u16(left, 0);
  left.push_back(3);
  put_f32(left, 1.0F);
  put_f32(left, 2.0F);
  put_f32(left, 3.0F);
  put_f32(left, 0.0F);
  put_f32(left, 0.0F);
  put_f32(left, 0.0F);
  put_f32(left, 1.0F);
  send_datagram(port, make_packet(9, 1, left));

  std::vector<std::uint8_t> right;
  put_u64(right, 600);
  right.push_back(1);
  right.push_back(2);
  put_u16(right, 0);
  for (std::uint8_t joint = 4; joint <= 5; ++joint) {
    right.push_back(joint);
    put_f32(right, static_cast<float>(joint));
    put_f32(right, -1.0F);
    put_f32(right, 0.5F);
    put_f32(right, 0.0F);
    put_f32(right, 0.0F);
    put_f32(right, 0.0F);
    put_f32(right, 1.0F);
  }
  send_datagram(port, make_packet(9, 2, right));

  const auto status = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["hands"][0]["active"].get<bool>() && j["hands"][1]["active"].get<bool>();
  });
  ASSERT_TRUE(status["hands"][0]["active"].get<bool>());
  ASSERT_TRUE(status["hands"][1]["active"].get<bool>());
  EXPECT_EQ(status["hands"][0]["time_ns"].get<std::uint64_t>(), 500);
  EXPECT_EQ(status["hands"][0]["joint_count"].get<std::uint64_t>(), 1);
  EXPECT_EQ(status["hands"][0]["joints"][0]["joint"].get<int>(), 3);
  EXPECT_NEAR(status["hands"][0]["joints"][0]["position"][0].get<float>(), 1.0F, 0.0001F);
  EXPECT_EQ(status["hands"][1]["time_ns"].get<std::uint64_t>(), 600);
  EXPECT_EQ(status["hands"][1]["joint_count"].get<std::uint64_t>(), 2);
  EXPECT_EQ(status["hands"][1]["joints"][1]["joint"].get<int>(), 5);
  EXPECT_NEAR(status["hands"][1]["joints"][1]["position"][1].get<float>(), -1.0F, 0.0001F);
}

TEST(XRTelemetryReceiverTests, DepthChunksAssemblePerView) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  const auto chunk = [](std::uint32_t frame_id, std::uint16_t index, std::uint16_t count, std::uint8_t view) {
    std::vector<std::uint8_t> payload;
    put_u32(payload, frame_id);
    put_u16(payload, index);
    put_u16(payload, count);
    put_u16(payload, 320);
    put_u16(payload, 320);
    payload.push_back(view);
    payload.push_back(3);
    put_u64(payload, 900);
    payload.push_back('d');
    payload.push_back('a');
    payload.push_back('t');
    payload.push_back('a');
    return payload;
  };

  send_datagram(port, make_packet(10, 1, chunk(100, 1, 2, 1)));
  send_datagram(port, make_packet(10, 2, chunk(100, 0, 2, 1)));
  send_datagram(port, make_packet(10, 3, chunk(100, 0, 1, 2)));

  const auto status = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["depth"][1]["frames_complete"].get<std::uint64_t>() == 1 &&
           j["depth"][2]["frames_complete"].get<std::uint64_t>() == 1;
  });
  EXPECT_EQ(status["packets"]["depth_chunk"].get<std::uint64_t>(), 3);
  EXPECT_EQ(status["depth"][1]["chunks"].get<std::uint64_t>(), 2);
  EXPECT_EQ(status["depth"][1]["frames_started"].get<std::uint64_t>(), 1);
  EXPECT_EQ(status["depth"][1]["frames_complete"].get<std::uint64_t>(), 1);
  EXPECT_EQ(status["depth"][1]["last_frame_id"].get<std::uint32_t>(), 100U);
  EXPECT_EQ(status["depth"][1]["last_width"].get<int>(), 320);
  EXPECT_EQ(status["depth"][1]["last_height"].get<int>(), 320);
  EXPECT_EQ(status["depth"][1]["last_flags"].get<int>(), 3);
  EXPECT_EQ(status["depth"][1]["last_time_ns"].get<std::uint64_t>(), 900);
  EXPECT_EQ(status["depth"][2]["chunks"].get<std::uint64_t>(), 1);
  EXPECT_EQ(status["depth"][2]["frames_complete"].get<std::uint64_t>(), 1);
  EXPECT_EQ(status["depth"][0]["chunks"].get<std::uint64_t>(), 0);
}

TEST(XRTelemetryReceiverTests, ClockPingGetsPongWithEchoedTimestamp) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  boost::asio::io_context io;
  udp::socket sock(io, udp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
  std::vector<std::uint8_t> payload;
  put_u64(payload, 123456789ULL);
  const auto ping = make_packet(4, 4242, payload);
  sock.send_to(boost::asio::buffer(ping), udp::endpoint(boost::asio::ip::address_v4::loopback(), port));

  std::array<std::uint8_t, 64> reply {};
  udp::endpoint from;
  std::size_t received = 0;
  bool got_reply = false;
  sock.async_receive_from(boost::asio::buffer(reply), from, [&reply, &from, &received, &got_reply](const boost::system::error_code &ec, std::size_t length) {
    if (!ec) {
      received = length;
      got_reply = true;
    }
  });
  io.run_for(std::chrono::milliseconds(1500));

  ASSERT_TRUE(got_reply);
  ASSERT_EQ(received, 34U);
  EXPECT_EQ(read_u32(reply.data()), k_magic);
  EXPECT_EQ(reply[4], 1);  // version
  EXPECT_EQ(reply[5], 5);  // CLOCK_PONG
  EXPECT_EQ(read_u32(reply.data() + 6), 4242U);
  EXPECT_EQ(read_u64(reply.data() + 10), 123456789ULL);
  const auto t2 = read_u64(reply.data() + 18);
  const auto t3 = read_u64(reply.data() + 26);
  EXPECT_GT(t2, 0U);
  EXPECT_GE(t3, t2);
  const auto status = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["clock"]["pongs_sent"].get<std::uint64_t>() == 1;
  });
  EXPECT_EQ(status["clock"]["pings"].get<std::uint64_t>(), 1U);
  EXPECT_EQ(status["clock"]["pongs_sent"].get<std::uint64_t>(), 1U);
}

TEST(XRTelemetryReceiverTests, KeyInputPacketUpdatesLatestKey) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  auto payload = input_prefix(777, 0, 1, 0x401, 5);
  payload.push_back(0);  // KEY down
  put_u16(payload, 2);  // repeat
  put_u32(payload, 96);  // key code
  put_u32(payload, 3);  // meta state
  put_u32(payload, 30);  // scan code
  send_datagram(port, make_packet(11, 1, payload));

  const auto status = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["input"]["packets"].get<std::uint64_t>() == 1;
  });
  EXPECT_EQ(status["packets"]["input"].get<std::uint64_t>(), 1U);
  EXPECT_EQ(status["input"]["counts"]["key"].get<std::uint64_t>(), 1U);
  ASSERT_FALSE(status["input"]["key"].is_null());
  EXPECT_TRUE(status["input"]["motion"].is_null());
  EXPECT_EQ(status["input"]["key"]["time_ns"].get<std::uint64_t>(), 777U);
  EXPECT_EQ(status["input"]["key"]["flags"].get<int>(), 1);
  EXPECT_EQ(status["input"]["key"]["source"].get<std::uint32_t>(), 0x401U);
  EXPECT_EQ(status["input"]["key"]["device_id"].get<int>(), 5);
  EXPECT_EQ(status["input"]["key"]["action"].get<int>(), 0);
  EXPECT_EQ(status["input"]["key"]["repeat"].get<int>(), 2);
  EXPECT_EQ(status["input"]["key"]["key_code"].get<int>(), 96);
  EXPECT_EQ(status["input"]["key"]["meta_state"].get<std::uint32_t>(), 3U);
  EXPECT_EQ(status["input"]["key"]["scan_code"].get<int>(), 30);
}

TEST(XRTelemetryReceiverTests, MotionInputPacketKeepsPointersAndAxes) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  auto payload = input_prefix(888, 1, 1, 0x01000010, 7);
  put_u32(payload, 2);  // action
  put_u32(payload, 0);  // meta state
  put_u32(payload, 1);  // button state
  payload.push_back(1);  // pointer count
  payload.push_back(2);  // axis count
  put_u32(payload, 3);  // pointer id
  payload.push_back(1);  // tool type
  put_f32(payload, 0.5F);  // normalized x
  put_f32(payload, 0.25F);  // normalized y
  put_f32(payload, 0.75F);  // pressure
  put_u16(payload, 0);
  put_f32(payload, 0.5F);
  put_u16(payload, 11);
  put_f32(payload, 1.0F);
  send_datagram(port, make_packet(11, 2, payload));

  const auto status = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["input"]["counts"]["motion"].get<std::uint64_t>() == 1;
  });
  EXPECT_EQ(status["input"]["packets"].get<std::uint64_t>(), 1U);
  ASSERT_FALSE(status["input"]["motion"].is_null());
  EXPECT_EQ(status["input"]["motion"]["time_ns"].get<std::uint64_t>(), 888U);
  EXPECT_EQ(status["input"]["motion"]["source"].get<std::uint32_t>(), 0x01000010U);
  EXPECT_EQ(status["input"]["motion"]["device_id"].get<int>(), 7);
  EXPECT_EQ(status["input"]["motion"]["action"].get<int>(), 2);
  EXPECT_EQ(status["input"]["motion"]["button_state"].get<std::uint32_t>(), 1U);
  ASSERT_EQ(status["input"]["motion"]["pointers"].size(), 1);
  EXPECT_EQ(status["input"]["motion"]["pointers"][0]["pointer_id"].get<int>(), 3);
  EXPECT_EQ(status["input"]["motion"]["pointers"][0]["tool_type"].get<int>(), 1);
  EXPECT_NEAR(status["input"]["motion"]["pointers"][0]["x"].get<float>(), 0.5F, 0.0001F);
  EXPECT_NEAR(status["input"]["motion"]["pointers"][0]["y"].get<float>(), 0.25F, 0.0001F);
  EXPECT_NEAR(status["input"]["motion"]["pointers"][0]["pressure"].get<float>(), 0.75F, 0.0001F);
  ASSERT_EQ(status["input"]["motion"]["axes"].size(), 2);
  EXPECT_EQ(status["input"]["motion"]["axes"][1]["axis"].get<int>(), 11);
  EXPECT_NEAR(status["input"]["motion"]["axes"][1]["value"].get<float>(), 1.0F, 0.0001F);
}

TEST(XRTelemetryReceiverTests, ControllerPosePacketIsDecoded) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  auto payload = input_prefix(999, 2, 0, 0, 4);
  payload.push_back(1);  // controller id
  payload.push_back(0x7F);  // validity
  for (const float value : {1.5F, -2.0F, 3.0F, 0.0F, 0.5F, 0.0F, 0.866F, 0.1F, 0.2F, 0.3F, 0.4F, 0.5F, 0.6F, 0.7F, 0.8F}) {
    put_f32(payload, value);
  }
  put_u32(payload, 0x10203);
  put_f32(payload, 0.25F);
  put_f32(payload, 0.75F);
  payload.push_back(1);
  send_datagram(port, make_packet(11, 3, payload));

  const auto status = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["input"]["counts"]["controller"].get<std::uint64_t>() == 1;
  });
  EXPECT_EQ(status["input"]["packets"].get<std::uint64_t>(), 1U);
  ASSERT_FALSE(status["input"]["controller"].is_null());
  EXPECT_EQ(status["input"]["controller"]["time_ns"].get<std::uint64_t>(), 999U);
  EXPECT_EQ(status["input"]["controller"]["controller_id"].get<int>(), 1);
  EXPECT_EQ(status["input"]["controller"]["validity"].get<int>(), 0x7F);
  EXPECT_NEAR(status["input"]["controller"]["position"][0].get<float>(), 1.5F, 0.0001F);
  EXPECT_NEAR(status["input"]["controller"]["position"][2].get<float>(), 3.0F, 0.0001F);
  EXPECT_NEAR(status["input"]["controller"]["rotation"][3].get<float>(), 0.866F, 0.0001F);
  EXPECT_NEAR(status["input"]["controller"]["angular_velocity"][0].get<float>(), 0.1F, 0.0001F);
  EXPECT_NEAR(status["input"]["controller"]["linear_velocity"][2].get<float>(), 0.6F, 0.0001F);
  EXPECT_NEAR(status["input"]["controller"]["grip"].get<float>(), 0.7F, 0.0001F);
  EXPECT_NEAR(status["input"]["controller"]["trigger"].get<float>(), 0.8F, 0.0001F);
  EXPECT_EQ(status["input"]["controller"]["buttons"].get<std::uint32_t>(), 0x10203U);
  EXPECT_NEAR(status["input"]["controller"]["touchpad"][0].get<float>(), 0.25F, 0.0001F);
  EXPECT_NEAR(status["input"]["controller"]["touchpad"][1].get<float>(), 0.75F, 0.0001F);
  EXPECT_TRUE(status["input"]["controller"]["touchpad_pressed"].get<bool>());
}

TEST(XRTelemetryReceiverTests, MalformedInputPacketsAreCounted) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  send_datagram(port, make_packet(11, 1, input_prefix(1, 3, 0, 0, 0)));

  auto truncated_motion = input_prefix(2, 1, 0, 0, 0);
  put_u32(truncated_motion, 0);  // action
  put_u32(truncated_motion, 0);  // meta state
  put_u32(truncated_motion, 0);  // button state
  truncated_motion.push_back(1);  // pointer count, but no pointer record follows
  truncated_motion.push_back(0);  // axis count
  send_datagram(port, make_packet(11, 2, truncated_motion));

  const auto status = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["malformed_packets"].get<std::uint64_t>() == 2;
  });
  EXPECT_EQ(status["malformed_packets"].get<std::uint64_t>(), 2U);
  EXPECT_EQ(status["input"]["packets"].get<std::uint64_t>(), 0U);
  EXPECT_EQ(status["packets"]["input"].get<std::uint64_t>(), 0U);
  EXPECT_TRUE(status["input"]["key"].is_null());
  EXPECT_TRUE(status["input"]["motion"].is_null());
}

TEST(XRTelemetryReceiverTests, MalformedDatagramsAreCountedAndReceiverContinues) {
  xr_telemetry::receiver receiver;
  ASSERT_TRUE(receiver.start("127.0.0.1", 0));
  const auto port = receiver.port();

  send_datagram(port, std::vector<std::uint8_t> {1, 2, 3});

  auto wrong_magic = make_packet(1, 1, vector_payload(1, 0.0F, 0.0F, 0.0F));
  wrong_magic[0] = 0;
  send_datagram(port, wrong_magic);

  auto wrong_version = make_packet(1, 2, vector_payload(2, 0.0F, 0.0F, 0.0F));
  wrong_version[4] = 2;
  send_datagram(port, wrong_version);

  send_datagram(port, make_packet(11, 3, {}));
  send_datagram(port, make_packet(1, 4, {1, 2, 3}));

  auto bad_hand = make_packet(9, 5, std::vector<std::uint8_t> {0, 0, 0, 0, 0, 0, 0, 0, 0, 2});
  send_datagram(port, bad_hand);

  auto bad_depth = make_packet(10, 6, [] {
    std::vector<std::uint8_t> payload;
    put_u32(payload, 1);
    put_u16(payload, 0);
    put_u16(payload, 0);
    put_u16(payload, 1);
    put_u16(payload, 1);
    payload.push_back(0);
    payload.push_back(0);
    put_u64(payload, 0);
    return payload;
  }());
  send_datagram(port, bad_depth);

  auto after = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["malformed_packets"].get<std::uint64_t>() == 7;
  });
  EXPECT_EQ(after["malformed_packets"].get<std::uint64_t>(), 7U);

  send_datagram(port, make_packet(2, 7, vector_payload(999, 1.0F, 2.0F, 3.0F)));
  const auto valid = wait_for_status(receiver, [](const nlohmann::json &j) {
    return j["packets"]["accel"].get<std::uint64_t>() == 1;
  });
  EXPECT_EQ(valid["packets"]["accel"].get<std::uint64_t>(), 1U);
  EXPECT_EQ(valid["accel"]["time_ns"].get<std::uint64_t>(), 999U);
  EXPECT_TRUE(valid["listening"].get<bool>());
}
