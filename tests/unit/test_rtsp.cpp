/**
 * @file tests/unit/test_rtsp.cpp
 * @brief Verify RTSP response handlers through their common dispatcher signature.
 */

// local includes
// Include before test helpers so transitive atomic includes cannot hide C++ templates inside C linkage.
#include <src/compat/moonlight.h>

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>
#include <boost/property_tree/ptree.hpp>
extern "C" {
#include <moonlight-common-c/src/Rtsp.h>
}

// local includes
#include <src/audio.h>
#include <src/config.h>
#include <src/display_device.h>
#include <src/rtsp.h>
#include <src/stream.h>
#include <src/video.h>

/**
 * @brief The Moonlight compatibility header can be included first before using the C RTSP parser.
 */
TEST(RtspHeaderTest, MoonlightCompatibilityHeaderCanPrecedeRtspParser) {
  char request[] = "OPTIONS rtsp://localhost RTSP/1.0\r\nCSeq: 42\r\n\r\n";
  RTSP_MESSAGE message {};
  ASSERT_EQ(parseRtspMessage(&message, request, sizeof(request) - 1), RTSP_ERROR_SUCCESS);
  const auto cleanup = util::fail_guard([&message]() {
    freeMessage(&message);
  });

  EXPECT_EQ(message.type, TYPE_REQUEST);
  EXPECT_EQ(message.sequenceNumber, 42);
  EXPECT_STREQ(message.message.request.command, "OPTIONS");
}

/**
 * @brief Const RTSP wire headers decode network-order lengths independently of encryption flags.
 */
TEST(RtspHeaderTest, ConstAccessorsPreserveTheSerializedHeader) {
  using rtsp_stream::encrypted_rtsp_header_t;
  for (const auto length : {0U, 1U, 0x7fffffffU}) {
    for (const bool encrypted : {false, true}) {
      const auto flags = encrypted ? encrypted_rtsp_header_t::ENCRYPTED_MESSAGE_TYPE_BIT : 0U;
      const encrypted_rtsp_header_t header {util::endian::big(length | flags), 0, {}};
      EXPECT_EQ(header.payload_length(), length);
      EXPECT_EQ(header.is_encrypted(), encrypted);
      EXPECT_EQ(header.typeAndLength, util::endian::big(length | flags));
    }
  }
}

namespace nvhttp {
  void add_monitor_capabilities(boost::property_tree::ptree &tree);
}

namespace rtsp_stream {
  class rtsp_server_t;

  /**
   * @brief Run the pending handshake timeout with a retained session.
   * @param launch Pending launch.
   */
  void test_expire_setup(const std::shared_ptr<launch_session_t> &launch);

  /**
   * @brief Drive the listener after a simulated accept failure.
   * @param ec Completion error to inject.
   * @param probe Client check run on a private loopback listener.
   */
  void test_accept_error(const boost::system::error_code &ec, void (*probe)(boost::asio::io_context &, boost::asio::ip::tcp::endpoint));

  /**
   * @brief Check shutdown with a pending retry.
   * @return True if the listener closes without another accept.
   */
  bool test_shutdown_during_retry();

  /**
   * @brief Release a parsed RTSP message and its allocation.
   * @param message Message to release.
   */
  void free_msg(PRTSP_MESSAGE message);

  /**
   * @brief Owning RTSP message type used by the dispatcher.
   */
  using msg_t = util::safe_ptr<RTSP_MESSAGE, &free_msg>;
  void test_announce(boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req, stream::config_t &result);

  /**
   * @brief Feed a connected loopback socket into the production RTSP request reader.
   * @param io Connection event loop.
   * @param peer Accepted server socket.
   * @param session Current launch settings.
   * @param handler Callback for the parsed request.
   */
  void test_read_request(boost::asio::io_context &io, boost::asio::ip::tcp::socket peer, std::shared_ptr<launch_session_t> session, std::function<void(boost::asio::ip::tcp::socket &, launch_session_t &, msg_t &&)> handler);

  /**
   * @brief Respond to OPTIONS through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_option(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to DESCRIBE through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_describe(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Handle a SETUP on the current RTSP connection.
   * @param sock Connected server socket.
   * @param session Pending launch session.
   * @param req Parsed SETUP request.
   */
  void cmd_setup(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Validate ANNOUNCE input before creating a stream.
   *
   * @param server RTSP server, unused when validation rejects the request.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Parsed ANNOUNCE request.
   */
  void cmd_announce(rtsp_server_t *server, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to PLAY through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_play(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);
}  // namespace rtsp_stream

namespace {
  /**
   * @brief Write a complete or fragmented ANNOUNCE to a loopback reader and verify dispatch or rejection.
   * @param request Plaintext RTSP request.
   * @param encrypted Use the normal client encryption envelope.
   * @param accepted Whether the reader should dispatch this request.
   * @param split Offset at which to interrupt the wire message before resuming the read.
   */
  void check_rtsp_read(const std::string &request, bool encrypted, bool accepted, std::size_t split = 0) {
    using boost::asio::ip::tcp;
    using rtsp_stream::encrypted_rtsp_header_t;
    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto session = std::make_shared<rtsp_stream::launch_session_t>();
    crypto::aes_t key(16, 0x42);
    std::string wire = request;
    if (encrypted) {
      session->rtsp_cipher.emplace(key, false);
      crypto::cipher::gcm_t sender {key, false};
      encrypted_rtsp_header_t header {};
      header.typeAndLength = util::endian::big(encrypted_rtsp_header_t::ENCRYPTED_MESSAGE_TYPE_BIT | static_cast<std::uint32_t>(request.size()));
      header.sequenceNumber = util::endian::big<std::uint32_t>(1);
      crypto::aes_t iv(12);
      iv[0] = 1;
      iv[10] = 'C';
      iv[11] = 'R';
      wire.resize(sizeof(header) + request.size());
      ASSERT_EQ(sender.encrypt(request, header.tag.data(), reinterpret_cast<std::uint8_t *>(wire.data() + sizeof(header)), &iv), request.size());
      std::memcpy(wire.data(), &header, sizeof(header));
      // An oversize frame is rejected immediately from its header, before consuming any payload.
      if (wire.size() > 16384) {
        wire.resize(sizeof(header));
      }
    }

    int dispatches = 0;
    rtsp_stream::test_read_request(io, acceptor.accept(), session, [&](auto &, auto &, rtsp_stream::msg_t &&req) {
      ++dispatches;
      EXPECT_STREQ(req->message.request.command, "ANNOUNCE");
      EXPECT_EQ(req->sequenceNumber, 42);
      const std::string_view body = req->payload ? std::string_view(req->payload, req->payloadLength) : std::string_view {};
      EXPECT_EQ(body, request.substr(request.find("\r\n\r\n") + 4));
    });
    if (split) {
      ASSERT_LT(split, wire.size());
      boost::asio::write(client, boost::asio::buffer(wire.data(), split));
      ASSERT_EQ(io.run_one_for(std::chrono::seconds(2)), 1u);
      EXPECT_EQ(dispatches, 0);
    }
    boost::asio::write(client, boost::asio::buffer(wire.data() + split, wire.size() - split));
    client.shutdown(tcp::socket::shutdown_send);
    io.run_for(std::chrono::seconds(2));
    ASSERT_TRUE(io.stopped());
    ASSERT_EQ(dispatches, accepted ? 1 : 0);
    if (accepted) {
      return;
    }

    std::string response;
    boost::system::error_code ec;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), ec);
    ASSERT_EQ(ec, boost::asio::error::eof);
    if (encrypted) {
      ASSERT_GT(response.size(), sizeof(encrypted_rtsp_header_t));
      crypto::cipher::gcm_t receiver {key, false};
      crypto::aes_t iv(12);
      iv[0] = 1;
      iv[10] = 'H';
      iv[11] = 'R';
      std::vector<std::uint8_t> plaintext;
      ASSERT_EQ(receiver.decrypt(std::string_view(response).substr(offsetof(encrypted_rtsp_header_t, tag)), plaintext, &iv), 0);
      response.assign(plaintext.begin(), plaintext.end());
    }
    EXPECT_TRUE(response.starts_with("RTSP/1.0 400 BAD REQUEST\r\n"));
  }
}  // namespace

/**
 * @brief The 16 KiB boundary includes the header and, if negotiated, the encrypted frame.
 */
TEST(RtspReadTest, EnforcesWireLimitBeforeReadingTheBody) {
  for (const bool encrypted : {false, true}) {
    SCOPED_TRACE(encrypted);
    for (const auto limit : {16384u, 16385u}) {
      SCOPED_TRACE(limit);
      const auto size = limit - (encrypted ? sizeof(rtsp_stream::encrypted_rtsp_header_t) : 0);
      const std::string prefix = "ANNOUNCE rtsp://localhost RTSP/1.0\r\nCSeq: 42\r\nContent-length: ";
      const auto body = size - prefix.size() - 5 - 4;
      const auto header = std::format("{}{}\r\n\r\n", prefix, body);
      ASSERT_EQ(header.size() + body, size);
      const auto request = header + std::string(body, 'a');
      if (limit == 16384) {
        check_rtsp_read(request, encrypted, true, encrypted ? 7 : header.size() - 1);
        check_rtsp_read(request, encrypted, true, 8000);
      } else {
        check_rtsp_read(encrypted ? request : header, encrypted, false);
      }
    }
  }
}

/**
 * @brief Reject malformed, truncated, ambiguous or overflowing lengths in both receive paths.
 */
TEST(RtspReadTest, ValidatesContentLengthAcrossFragments) {
  const std::string prefix = "ANNOUNCE rtsp://localhost RTSP/1.0\r\nCSeq: 42\r\n";
  for (const bool encrypted : {false, true}) {
    SCOPED_TRACE(encrypted);
    check_rtsp_read(prefix + "\r\n", encrypted, true);
    check_rtsp_read(prefix + "Content-Length: 3\r\n\r\nabc", encrypted, true);
    check_rtsp_read(prefix + "Content-Length: 4\r\n\r\nabc", encrypted, false);
    for (const auto *length : {"", "-1", "3x", "18446744073709551616", "3\r\ncontent-length: 3"}) {
      SCOPED_TRACE(length);
      check_rtsp_read(prefix + "Content-Length: " + length + "\r\n\r\nabc", encrypted, false);
    }
  }
  check_rtsp_read(std::string(16384, 'x'), false, false);
  check_rtsp_read(prefix + "X-ML-MultiVideo: 1\r\nx-ml-multivideo: 1\r\n\r\n", false, false);
  check_rtsp_read(prefix + "X-ML-Monitor-Id: 0\r\nx-ml-monitor-id: 1\r\n\r\n", true, false);
  check_rtsp_read(prefix + "Session: a\r\nsession: b\r\n\r\n", false, false);
  check_rtsp_read("RTSP/1.0 200 OK\r\n\r\n", false, false);
}

namespace {
  /**
   * @brief Run one handshake command on a new TCP connection using the same pending launch.
   * @param session State persisted across requests.
   * @param command RTSP method and target.
   * @param headers Additional header lines including their final CRLF.
   * @param payload Optional ANNOUNCE body for testing rejected submissions.
   * @return Serialized RTSP response.
   */
  std::string handshake(rtsp_stream::launch_session_t &session, std::string_view command, std::string_view headers = "", std::string_view payload = "", stream::config_t *result = nullptr) {
    using boost::asio::ip::tcp;
    boost::asio::io_context io;
    tcp::acceptor listener {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(listener.local_endpoint());
    auto server = listener.accept();
    auto text = std::format("{} RTSP/1.0\r\nCSeq: 42\r\n{}Content-Length: {}\r\n\r\n{}", command, headers, payload.size(), payload);
    rtsp_stream::msg_t message {new RTSP_MESSAGE {}};
    if (parseRtspMessage(message.get(), text.data(), static_cast<int>(text.size()))) {
      ADD_FAILURE() << command;
      return std::string {};
    }
    auto handler = rtsp_stream::cmd_describe;
    if (command.starts_with("SETUP")) {
      handler = rtsp_stream::cmd_setup;
    } else if (command.starts_with("ANNOUNCE")) {
      handler = rtsp_stream::cmd_announce;
    } else if (command.starts_with("PLAY")) {
      handler = rtsp_stream::cmd_play;
    }
    if (result) {
      rtsp_stream::test_announce(server, session, std::move(message), *result);
    } else {
      handler(nullptr, server, session, std::move(message));
    }
    server.shutdown(tcp::socket::shutdown_send);
    std::string response;
    boost::system::error_code ec;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), ec);
    EXPECT_EQ(ec, boost::asio::error::eof);
    return response;
  }
}  // namespace

/**
 * @brief Repeated DESCRIBE keeps a stable layout and unnegotiated streams cannot reuse video zero.
 */
TEST(RtspResponseTest, PreservesTheLegacyPortAndFreezesMonitorOrder) {
  const auto original = config::sunshine;
  const auto original_video = config::video;
  const auto restore = util::fail_guard([&] {
    config::sunshine = original;
    config::video = original_video;
    display_device::set_capture_outputs({});
  });
  config::sunshine.port = 47989;
  config::sunshine.port_profile = "standard";
  config::sunshine.monitor_count = 3;
  config::video.output_name = "panel";
  config::video.monitor_outputs = {"middle", "last"};
  display_device::set_capture_outputs({"panel", "last"});
  rtsp_stream::launch_session_t session {};
  session.av_ping_payload = "1234567890ABCDEF";
  auto exchange = [&](std::string_view command, std::string_view headers = "") {
    return handshake(session, command, headers);
  };
  boost::property_tree::ptree tree;
  config::sunshine.monitor_count = 1;
  nvhttp::add_monitor_capabilities(tree);
  EXPECT_TRUE(tree.empty());
  rtsp_stream::launch_session_t legacy {};
  EXPECT_FALSE(handshake(legacy, "DESCRIBE /").contains("x-ss-multivideo"));
  config::sunshine.monitor_count = 3;
  nvhttp::add_monitor_capabilities(tree);
  EXPECT_EQ(tree.get<int>("root.MultiVideoVersion"), 1);
  EXPECT_EQ(tree.get<int>("root.MonitorCount"), 3);
  EXPECT_EQ(tree.get<int>("root.MonitorMask"), 5);
  const auto description = exchange("DESCRIBE /");
  EXPECT_TRUE(description.starts_with("RTSP/1.0 200"));
  EXPECT_TRUE(description.contains("a=x-ss-multivideo.version:1\n"));
  EXPECT_TRUE(description.contains("a=x-ss-multivideo.monitorMask:5\n"));
  ASSERT_TRUE(session.monitors);
  EXPECT_EQ(session.monitors->mask, 5u);
  display_device::set_capture_outputs({"panel", "middle", "last"});
  nvhttp::add_monitor_capabilities(tree);
  EXPECT_EQ(tree.get<int>("root.MonitorMask"), 7);
  EXPECT_TRUE(exchange("DESCRIBE /").contains("a=x-ss-multivideo.monitorMask:5\n"));
  EXPECT_EQ(session.monitors->mask, 5u);
  const auto response = exchange("SETUP streamid=video/0/0");
  EXPECT_TRUE(response.contains("Transport: server_port=47998\r\n"));
  EXPECT_TRUE(response.contains("X-SS-Ping-Payload: 1234567890ABCDEF\r\n"));
  config::sunshine.port_profile = "compact";
  EXPECT_TRUE(exchange("SETUP streamid=video").contains("Transport: server_port=47984\r\n"));
  EXPECT_TRUE(exchange("SETUP /").starts_with("RTSP/1.0 400"));
  EXPECT_TRUE(exchange("SETUP streamid=video/1/0").starts_with("RTSP/1.0 400"));
  EXPECT_TRUE(exchange("SETUP streamid=video/0/0", "X-ML-MultiVideo: 1\r\n").starts_with("RTSP/1.0 455"));
  EXPECT_TRUE(exchange("SETUP streamid=video/0/0", "x-ml-monitor-id: 2\r\n").starts_with("RTSP/1.0 455"));
  config::sunshine.monitor_count = 0;
  EXPECT_TRUE(exchange("SETUP streamid=video/0/0").starts_with("RTSP/1.0 500"));
}

/**
 * @brief Invalid extensions and out-of-order requests cannot silently become a legacy launch.
 */
TEST(RtspVideoSetupTest, RejectsMalformedSelectionAndMixedRequests) {
  const auto original = config::sunshine;
  const auto restore = util::fail_guard([&] {
    config::sunshine = original;
  });
  config::sunshine.monitor_count = 3;
  rtsp_stream::launch_session_t session {};
  ASSERT_TRUE(handshake(session, "DESCRIBE /").starts_with("RTSP/1.0 200"));
  const std::string headers = "Session: DEADBEEFCAFE\r\nX-ML-MultiVideo: 1\r\nX-ML-Monitor-Id: 2\r\n";
  const std::string target = "SETUP streamid=video/0/0";
  EXPECT_TRUE(handshake(session, target, headers).starts_with("RTSP/1.0 455"));
  for (const auto *path : {"0/1", "0/0/0", "-1/0", "1x/0", "3/0", "4294967296/0", "/0"}) {
    SCOPED_TRACE(path);
    ASSERT_TRUE(handshake(session, "SETUP streamid=audio/0/0").starts_with("RTSP/1.0 200"));
    EXPECT_TRUE(handshake(session, std::string("SETUP streamid=video/") + path, headers).starts_with("RTSP/1.0 400"));
    EXPECT_TRUE(handshake(session, "ANNOUNCE /").starts_with("RTSP/1.0 455"));
    EXPECT_TRUE(handshake(session, "PLAY /").starts_with("RTSP/1.0 455"));
  }
  for (const auto *fields : {"X-ML-MultiVideo: 1\r\n", "X-ML-Monitor-Id: 2\r\n", "X-ML-MultiVideo: 2\r\nX-ML-Monitor-Id: 2\r\n", "X-ML-MultiVideo: 1\r\nX-ML-Monitor-Id: 3\r\n", "X-ML-MultiVideo: 1\r\nX-ML-Monitor-Id: 2x\r\n"}) {
    SCOPED_TRACE(fields);
    ASSERT_TRUE(handshake(session, "SETUP streamid=audio/0/0").starts_with("RTSP/1.0 200"));
    EXPECT_TRUE(handshake(session, target, std::string("Session: DEADBEEFCAFE\r\n") + fields).starts_with("RTSP/1.0 400"));
  }
  ASSERT_TRUE(handshake(session, "SETUP streamid=audio/0/0").starts_with("RTSP/1.0 200"));
  EXPECT_TRUE(handshake(session, target, "Session: other\r\nX-ML-MultiVideo: 1\r\nX-ML-Monitor-Id: 0\r\n").starts_with("RTSP/1.0 455"));
}

/**
 * @brief Exercise real loopback reservations, retry, sharing, and rollback for both port layouts.
 */
TEST(RtspVideoSetupTest, ReservesInSelectionOrderAndRollsBackOnlyTheFailedLaunch) {
  using boost::asio::ip::udp;
  const auto original = config::sunshine;
  const auto original_video = config::video;
  const auto restore = util::fail_guard([&] {
    config::sunshine = original;
    config::video = original_video;
    display_device::set_capture_outputs({});
  });
  config::sunshine.bind_address = "127.0.0.1";
  config::sunshine.address_family = "ipv4";
  config::sunshine.monitor_count = 3;
  config::video.output_name = "panel";
  config::video.monitor_outputs = {"middle", "last"};
  display_device::set_capture_outputs({"panel", "last"});
  boost::asio::io_context io;
  const auto loopback = boost::asio::ip::address_v4::loopback();
  const auto available = [&](std::uint16_t port) {
    udp::socket probe {io, udp::v4()};
    boost::system::error_code error;
    probe.bind({loopback, port}, error);
    return !error;
  };
  const auto begin = [] {
    auto session = std::make_shared<rtsp_stream::launch_session_t>();
    session->av_ping_payload = "0123456789ABCDEF";
    EXPECT_TRUE(handshake(*session, "DESCRIBE /").starts_with("RTSP/1.0 200"));
    EXPECT_TRUE(handshake(*session, "SETUP streamid=audio/0/0").contains("Session: DEADBEEFCAFE"));
    return session;
  };
  const auto video = [](auto &session, int index, int monitor) {
    return handshake(*session, std::format("SETUP streamid=video/{}/0", index), std::format("Session: DEADBEEFCAFE\r\nX-ML-MultiVideo: 1\r\nX-ML-Monitor-Id: {}\r\n", monitor));
  };
  const auto token = [](const std::string &response) {
    constexpr std::string_view key = "X-SS-Ping-Payload: ";
    const auto offset = response.find(key);
    if (offset == std::string::npos) {
      ADD_FAILURE() << response;
      return std::string {};
    }
    const auto start = offset + key.size();
    const auto value = response.substr(start, response.find("\r\n", start) - start);
    EXPECT_EQ(value.size(), 16);
    EXPECT_EQ(value.find_first_not_of("0123456789abcdefABCDEF"), std::string::npos);
    return value;
  };
  for (const bool compact : {false, true}) {
    SCOPED_TRACE(compact);
    config::sunshine.port_profile = compact ? "compact" : "standard";
    udp::socket blocker {io};
    int second = 0;
    for (int attempt = 0; attempt < 32; ++attempt) {
      blocker = udp::socket {io, {loopback, 0}};
      const auto port = blocker.local_endpoint().port();
      if (port >= 1037 && port <= 65522 && available(port + 1)) {
        second = port;
        break;
      }
    }
    ASSERT_NE(second, 0);
    const int first = second + 1;
    config::sunshine.port = compact ? second + 6 : second - 8;
    auto session = begin();
    const auto response = video(session, 0, 2);
    ASSERT_TRUE(response.starts_with("RTSP/1.0 200")) << response;
    EXPECT_TRUE(response.contains(std::format("Transport: server_port={}\r\n", first)));
    EXPECT_TRUE(response.contains("X-SS-MultiVideo: 1\r\n"));
    EXPECT_TRUE(response.contains("X-SS-Stream-Id: 0\r\n"));
    EXPECT_TRUE(response.contains("X-SS-Monitor-Id: 2\r\n"));
    EXPECT_EQ(video(session, 0, 2), response);
    EXPECT_NE(token(response), session->av_ping_payload);
    EXPECT_FALSE(available(first));
    EXPECT_TRUE(video(session, 1, 0).starts_with("RTSP/1.0 500 Internal Server Error"));
    EXPECT_TRUE(available(first));

    // A preexisting primary broadcast must survive the next failed handshake.
    auto retained = stream::acquire_video_listener(0);
    ASSERT_TRUE(retained);
    session = begin();
    EXPECT_TRUE(video(session, 0, 2).starts_with("RTSP/1.0 200"));
    EXPECT_TRUE(video(session, 1, 0).starts_with("RTSP/1.0 500"));
    EXPECT_FALSE(available(first));
    retained.reset();
    EXPECT_TRUE(available(first));
    blocker.close();

    session = begin();
    const auto a = video(session, 0, 2);
    const auto b = video(session, 1, 0);
    EXPECT_NE(token(a), token(response));
    EXPECT_NE(token(a), token(b));
    EXPECT_TRUE(b.contains(std::format("Transport: server_port={}\r\n", second)));
    EXPECT_TRUE(b.contains("X-SS-Stream-Id: 1\r\n"));
    EXPECT_TRUE(b.contains("X-SS-Monitor-Id: 0\r\n"));
    EXPECT_FALSE(available(second));
    auto parallel = begin();
    EXPECT_NE(token(video(parallel, 0, 0)), token(a));
    EXPECT_NE(token(video(parallel, 1, 2)), token(b));
    EXPECT_TRUE(video(parallel, 1, 0).starts_with("RTSP/1.0 455"));
    EXPECT_FALSE(available(second));
    rtsp_stream::test_expire_setup(session);
    EXPECT_TRUE(available(first));
    EXPECT_TRUE(available(second));

    session = begin();
    EXPECT_TRUE(video(session, 0, 1).starts_with("RTSP/1.0 404"));
    session = begin();
    EXPECT_TRUE(video(session, 1, 0).starts_with("RTSP/1.0 455"));
    session = begin();
    EXPECT_TRUE(video(session, 0, 2).starts_with("RTSP/1.0 200"));
    EXPECT_TRUE(video(session, 1, 2).starts_with("RTSP/1.0 455"));
    EXPECT_TRUE(available(first));
    session = begin();
    EXPECT_TRUE(video(session, 0, 2).starts_with("RTSP/1.0 200"));
    EXPECT_TRUE(handshake(*session, "SETUP streamid=video/0/0").starts_with("RTSP/1.0 455"));
    EXPECT_TRUE(available(first));
    session = begin();
    EXPECT_TRUE(video(session, 0, 2).starts_with("RTSP/1.0 200"));
    EXPECT_TRUE(handshake(*session, "SETUP streamid=control/13/0", "Session: DEADBEEFCAFE\r\n").contains("X-SS-Connect-Data:"));
    EXPECT_TRUE(handshake(*session, "ANNOUNCE /", "", "a=x-ml-multivideo.version:1\r\n").starts_with("RTSP/1.0 400"));
    EXPECT_TRUE(available(first));

    const auto stage = [&] {
      session = begin();
      EXPECT_TRUE(video(session, 0, 2).starts_with("RTSP/1.0 200"));
      EXPECT_TRUE(video(session, 1, 0).starts_with("RTSP/1.0 200"));
      EXPECT_TRUE(handshake(*session, "SETUP streamid=control/13/0", "Session: DEADBEEFCAFE\r\n").starts_with("RTSP/1.0 200"));
    };
    const std::string valid =
      "a=x-ml-multivideo.version:1\r\na=x-ml-multivideo.streamCount:2\r\n"
      "a=x-ml-general.featureFlags:2 \r\na=x-nv-video[0].packetSize:1392\r\n"
      "a=x-nv-audio.surround.numChannels:2\r\na=x-nv-audio.surround.channelMask:3\r\na=x-nv-audio.surround.AudioQuality:0\r\n"
      "a=x-nv-video[0].videoEncoderSlicesPerFrame:1\r\na=x-nv-video[0].maxNumReferenceFrames:0\r\n"
      "a=x-nv-video[0].clientViewportWd:1280\r\na=x-nv-video[0].clientViewportHt:720\r\na=x-nv-video[0].maxFPS:60\r\n"
      "a=x-nv-video[0].clientRefreshRateX100:5994\r\na=x-nv-vqos[0].bw.maximumBitrateKbps:30000\r\n"
      "a=x-nv-video[1].clientViewportWd:640\r\na=x-nv-video[1].clientViewportHt:480\r\na=x-nv-video[1].maxFPS:30\r\n"
      "a=x-nv-video[1].clientRefreshRateX100:6000\r\na=x-nv-vqos[1].bw.maximumBitrateKbps:10000";
    stream::config_t result {};
    for (auto suffix : {"\r\na=x-nv-video[1].maxFPS:60", "\r\na=x-nv-video[2].maxFPS:1", "\r\na=x-nv-video[1].packetSize:500", "x", "0000000"}) {
      stage();
      EXPECT_TRUE(handshake(*session, "ANNOUNCE /", "", valid + suffix, &result).starts_with("RTSP/1.0 400"));
      EXPECT_TRUE(available(first) && available(second));
    }
    for (auto field : {"streamCount:2", "featureFlags:2", "maxFPS:30", "maximumBitrateKbps:10000"}) {
      stage();
      auto invalid = valid;
      invalid[invalid.find(field) + std::string_view(field).find(':') + 1] = '0';
      EXPECT_TRUE(handshake(*session, "ANNOUNCE /", "", invalid, &result).starts_with("RTSP/1.0 400")) << field;
      EXPECT_TRUE(available(first) && available(second));
    }
    stage();
    display_device::set_capture_outputs({"panel"});
    EXPECT_TRUE(handshake(*session, "ANNOUNCE /", "", valid, &result).starts_with("RTSP/1.0 404"));
    EXPECT_TRUE(available(first) && available(second));
    display_device::set_capture_outputs({"panel", "last"});
    stage();
    auto fec = config::stream.fec_percentage;
    auto restore_fec = util::fail_guard([&] {
      config::stream.fec_percentage = fec;
    });
    config::stream.fec_percentage = 0;
    const auto accepted = handshake(*session, "ANNOUNCE /", "", valid + "\r\na=x-ml-video.configuredBitrateKbps:20692", &result);
    ASSERT_TRUE(accepted.starts_with("RTSP/1.0 200")) << accepted;
    ASSERT_EQ(result.tracks.size(), 2u);
    EXPECT_EQ(result.tracks[0].config.device_id, "last");
    EXPECT_EQ(result.tracks[1].config.device_id, "panel");
    EXPECT_EQ(result.tracks[0].config.framerateX100, 5994);
    EXPECT_EQ(result.tracks[1].config.framerateX100, 0);
    EXPECT_EQ(result.tracks[0].config.bitrate, 15000);
    EXPECT_EQ(result.tracks[1].config.bitrate, 5000);
    EXPECT_EQ(result.tracks[1].config.width, 640);
    EXPECT_TRUE(handshake(*session, "PLAY /").starts_with("RTSP/1.0 200"));
    EXPECT_TRUE(handshake(*session, "ANNOUNCE /", "", valid).starts_with("RTSP/1.0 455"));
    EXPECT_FALSE(available(first) || available(second));
    result.tracks.clear();
    EXPECT_TRUE(available(first) && available(second));

    config::stream.fec_percentage = 20;
    const auto independent = valid + "\r\na=x-ml-multivideo.independentBitrate:1\r\na=x-ml-video.configuredBitrateKbps:";
    stage();
    EXPECT_TRUE(handshake(*session, "ANNOUNCE /", "", independent + "25000", &result).starts_with("RTSP/1.0 400"));
    stage();
    ASSERT_TRUE(handshake(*session, "ANNOUNCE /", "", independent + "40000", &result).starts_with("RTSP/1.0 200"));
    ASSERT_EQ(result.tracks.size(), 2u);
    EXPECT_EQ(result.tracks[0].config.bitrate, 23308);
    EXPECT_EQ(result.tracks[1].config.bitrate, 7500);
    result.tracks.clear();

    auto high_rate = independent + "550000";
    high_rate.replace(high_rate.find(":30000"), 6, ":500000");
    high_rate.replace(high_rate.find(":10000"), 6, ":50000");
    stage();
    ASSERT_TRUE(handshake(*session, "ANNOUNCE /", "", high_rate, &result).starts_with("RTSP/1.0 200"));
    ASSERT_EQ(result.tracks.size(), 2u);
    EXPECT_EQ(result.tracks[0].config.bitrate, 399308);
    EXPECT_EQ(result.tracks[1].config.bitrate, 39500);
    result.tracks.clear();
  }
}

/** @brief Exercise a full reverse-order selection with the real SETUP sockets and SDP parser. */
TEST(RtspVideoSetupTest, AcceptsEightTracksAndAnIndividualNonDefaultDisplay) {
  using boost::asio::ip::udp;
  const auto original = config::sunshine;
  const auto original_video = config::video;
  const auto restore = util::fail_guard([&] {
    config::sunshine = original;
    config::video = original_video;
    display_device::set_capture_outputs({});
  });
  config::sunshine.bind_address = "127.0.0.1";
  config::sunshine.address_family = "ipv4";
  config::sunshine.port_profile = "standard";
  config::sunshine.monitor_count = 8;
  config::video.output_name = "A";
  config::video.monitor_outputs = {"B", "C", "D", "E", "F", "G", "H"};
  display_device::set_capture_outputs({"A", "B", "C", "D", "E", "F", "G", "H"});
  boost::asio::io_context io;
  const auto host = boost::asio::ip::address_v4::loopback();
  int top = 0;
  for (int attempt = 0; attempt < 64 && !top; ++attempt) {
    std::vector<udp::socket> probes;
    probes.emplace_back(io, udp::endpoint {host, 0});
    const int candidate = probes.front().local_endpoint().port();
    if (candidate < 1040 || candidate > 65523) {
      continue;
    }
    boost::system::error_code ec;
    for (int i = 1; i < 8 && !ec; ++i) {
      probes.emplace_back(io, udp::v4()).bind({host, static_cast<unsigned short>(candidate - i)}, ec);
    }
    if (!ec) {
      top = candidate;
    }
  }
  ASSERT_NE(top, 0);
  config::sunshine.port = top - 9;
  for (int count : {8, 1}) {
    rtsp_stream::launch_session_t session {};
    ASSERT_TRUE(handshake(session, "DESCRIBE /").contains("a=x-ss-multivideo.monitorMask:255"));
    ASSERT_TRUE(handshake(session, "SETUP streamid=audio/0/0").starts_with("RTSP/1.0 200"));
    auto sdp = std::format("a=x-ml-multivideo.version:1\r\na=x-ml-multivideo.streamCount:{}\r\n", count);
    sdp +=
      "a=x-ml-general.featureFlags:2\r\na=x-nv-video[0].packetSize:1392\r\n"
      "a=x-nv-audio.surround.numChannels:2\r\na=x-nv-audio.surround.channelMask:3\r\na=x-nv-audio.surround.AudioQuality:0\r\n"
      "a=x-nv-video[0].videoEncoderSlicesPerFrame:1\r\na=x-nv-video[0].maxNumReferenceFrames:0\r\n";
    for (int i = 0; i < count; ++i) {
      const auto response = handshake(session, std::format("SETUP streamid=video/{}/0", i), std::format("Session: DEADBEEFCAFE\r\nX-ML-MultiVideo: 1\r\nX-ML-Monitor-Id: {}\r\n", 7 - i));
      ASSERT_TRUE(response.contains(std::format("server_port={}\r\n", top - i))) << response;
      sdp += std::format(
        "a=x-nv-video[{0}].clientViewportWd:1280\r\na=x-nv-video[{0}].clientViewportHt:720\r\n"
        "a=x-nv-video[{0}].maxFPS:60\r\na=x-nv-vqos[{0}].bw.maximumBitrateKbps:3000\r\n",
        i
      );
    }
    ASSERT_TRUE(handshake(session, "SETUP streamid=control/13/0", "Session: DEADBEEFCAFE\r\n").starts_with("RTSP/1.0 200"));
    stream::config_t result {};
    const auto wire = std::format("ANNOUNCE / RTSP/1.0\r\nCSeq: 42\r\nContent-Length: {}\r\n\r\n{}", sdp.size(), sdp);
    for (const bool encrypted : {false, true}) {
      check_rtsp_read(wire, encrypted, true, wire.size() / 2);
    }
    ASSERT_TRUE(handshake(session, "ANNOUNCE /", "", sdp, &result).starts_with("RTSP/1.0 200"));
    ASSERT_EQ(result.tracks.size(), count);
    for (int i = 0; i < count; ++i) {
      EXPECT_EQ(result.tracks[i].config.device_id, std::string(1, 'H' - i));
      EXPECT_EQ(result.tracks[i].config.bitrate, 3000);
    }
  }
}

/**
 * @brief After an accept failure the idle server must accept and close successive clients.
 */
TEST(RtspAcceptTest, ResumesAcceptingAfterInvalidArgument) {
  using namespace std::chrono_literals;
  using boost::asio::ip::tcp;
  rtsp_stream::test_accept_error(boost::asio::error::invalid_argument, [](boost::asio::io_context &io, tcp::endpoint endpoint) {
    ASSERT_FALSE(io.stopped());
    for (int i = 0; i < 2; ++i) {
      tcp::socket client {io};
      client.connect(endpoint);
      char byte {};
      std::optional<boost::system::error_code> result;
      client.async_read_some(boost::asio::buffer(&byte, 1), [&result](auto ec, auto) {
        result = ec;
      });
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      while (!result) {
        ASSERT_EQ(io.run_one_until(deadline), 1u);
      }
      EXPECT_EQ(*result, boost::asio::error::eof);
    }
  });
}

/**
 * @brief Cancelling an accept during shutdown must not schedule a retry.
 */
TEST(RtspAcceptTest, DoesNotRetryCancelledAccept) {
  rtsp_stream::test_accept_error(boost::asio::error::operation_aborted, [](boost::asio::io_context &io, boost::asio::ip::tcp::endpoint) {
    EXPECT_EQ(io.run_one_for(std::chrono::seconds(1)), 0u);
    EXPECT_TRUE(io.stopped());
  });
}

/**
 * @brief Shutdown must cancel a pending retry and close the acceptor on the handler side.
 */
TEST(RtspAcceptTest, ShutdownCancelsPendingRetry) {
  EXPECT_TRUE(rtsp_stream::test_shutdown_during_retry());
}

/**
 * @brief All three handlers respond with the request's sequence even without a server instance.
 */
TEST(RtspResponseTest, CommonDispatcherPreservesResponsesWithoutServerContext) {
  using boost::asio::ip::tcp;
  const std::array handlers {
    &rtsp_stream::cmd_option,
    &rtsp_stream::cmd_describe,
    &rtsp_stream::cmd_play,
  };

  for (const auto handler : handlers) {
    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();

    rtsp_stream::launch_session_t session {};
    rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
    request->sequenceNumber = 42;
    handler(nullptr, server_socket, session, std::move(request));
    server_socket.shutdown(tcp::socket::shutdown_send);

    std::string response;
    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    ASSERT_EQ(read_error, boost::asio::error::eof);
    EXPECT_TRUE(response.starts_with("RTSP/1.0 200 OK\r\n"));
    EXPECT_NE(response.find("CSeq: 42\r\n"), std::string::npos);

    if (handler == &rtsp_stream::cmd_describe) {
      constexpr std::string_view feature_attribute = "a=x-ss-general.featureFlags:";
      const auto feature_offset = response.find(feature_attribute);
      ASSERT_NE(feature_offset, std::string::npos);
      const auto features = std::stoul(response.substr(feature_offset + feature_attribute.size()));
      EXPECT_NE(features & platf::platform_caps::controller_model, 0U);
      EXPECT_NE(response.find("a=x-ss-general.encryptionSupported:"), std::string::npos);
      EXPECT_NE(response.find("a=fmtp:97 surround-params="), std::string::npos);
    } else {
      EXPECT_TRUE(response.ends_with("\r\n\r\n"));
    }
  }
}

/**
 * @brief Surround mappings compensate for the client swap over the channels of each layout, so every
 * speaker lands on its own position once the client applies its rotation.
 */
TEST(RtspDescribeTest, SurroundParamsCompensateClientRotationForEveryStreamConfig) {
  using boost::asio::ip::tcp;

  boost::asio::io_context io;
  tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
  tcp::socket client {io};
  client.connect(acceptor.local_endpoint());
  auto server_socket = acceptor.accept();

  rtsp_stream::launch_session_t session {};
  rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
  rtsp_stream::cmd_describe(nullptr, server_socket, session, std::move(request));
  server_socket.shutdown(tcp::socket::shutdown_send);

  std::string response;
  boost::system::error_code read_error;
  boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
  ASSERT_EQ(read_error, boost::asio::error::eof);

  const std::string params_prefix = "a=fmtp:97 surround-params=";
  std::vector<std::string> advertised;
  for (auto start = response.find(params_prefix); start != std::string::npos;
       start = response.find(params_prefix, start + params_prefix.size())) {
    const auto end = response.find('\n', start);
    advertised.push_back(response.substr(start + params_prefix.size(), end - start - params_prefix.size()));
  }

  // moonlight-common-c moves the last speaker of a surround layout to index 3 and shifts the rest up,
  // so the compensation must cover the channels of the layout being advertised rather than a fixed range.
  const std::vector<std::pair<int, std::string>> expected {
    {audio::STEREO, "21101"},
    {audio::HIGH_STEREO, "21101"},
    {audio::SURROUND51, "642012453"},
    {audio::HIGH_SURROUND51, "660012345"},
    {audio::SURROUND71, "85301245673"},
    {audio::HIGH_SURROUND71, "88001234567"},
  };

  ASSERT_EQ(advertised.size(), expected.size());
  for (std::size_t x = 0; x < expected.size(); ++x) {
    EXPECT_EQ(advertised[x], expected[x].second) << "stream config " << expected[x].first;
  }
}

/**
 * @brief Reject invalid H.263+ resolutions before negotiating stream encryption.
 */
TEST(RtspAnnounceTest, ValidatesH263PlusDimensionsAfterApplyingResolutionCap) {
  using boost::asio::ip::tcp;

  auto &h263p = video::probed_codec_modes().h263p;
  auto &lan_encryption = config::stream.lan_encryption_mode;
  auto &max_width = config::video.max_stream_width;
  auto &max_height = config::video.max_stream_height;
  auto restore = util::fail_guard([old_h263p = h263p, old_encryption = lan_encryption, old_width = max_width, old_height = max_height] {
    video::probed_codec_modes().h263p = old_h263p;
    config::stream.lan_encryption_mode = old_encryption;
    config::video.max_stream_width = old_width;
    config::video.max_stream_height = old_height;
  });
  h263p = 2;
  // Valid resolutions reach the encryption gate without starting a stream.
  lan_encryption = config::ENCRYPTION_MODE_MANDATORY;

  /**
   * @brief One ANNOUNCE request and the expected validation response.
   */
  struct announce_case_t {
    int format;  ///< Requested video codec.
    int width;  ///< Requested width in pixels.
    int height;  ///< Requested height in pixels.
    int cap_width;  ///< Maximum width in pixels, or zero to disable capping.
    int cap_height;  ///< Maximum height in pixels, or zero to disable capping.
    int status;  ///< Expected RTSP status code.
  };

  const std::array cases {
    announce_case_t {video::format_h263p, 640, 480, 0, 0, 403},
    announce_case_t {video::format_h263p, 1366, 768, 0, 0, 400},
    announce_case_t {video::format_h263p, 640, 478, 0, 0, 400},
    announce_case_t {video::format_h263p, 0, 480, 0, 0, 400},
    announce_case_t {video::format_h263p, 640, -4, 0, 0, 400},
    announce_case_t {video::format_h263p, 1920, 1080, 1366, 800, 400},
    announce_case_t {video::format_h263p, 1920, 1080, 1280, 720, 403},
    announce_case_t {video::format_h264, 1366, 768, 0, 0, 403},
  };

  for (const auto &test_case : cases) {
    SCOPED_TRACE(std::format("{}x{} (cap {}x{}, codec {})", test_case.width, test_case.height, test_case.cap_width, test_case.cap_height, test_case.format));
    max_width = test_case.cap_width;
    max_height = test_case.cap_height;

    const auto sdp = std::format(
      "a=x-nv-audio.surround.numChannels:2\r\n"
      "a=x-nv-audio.surround.channelMask:3\r\n"
      "a=x-nv-audio.surround.AudioQuality:0\r\n"
      "a=x-nv-video[0].packetSize:1024\r\n"
      "a=x-nv-video[0].clientViewportWd:{}\r\n"
      "a=x-nv-video[0].clientViewportHt:{}\r\n"
      "a=x-nv-video[0].maxFPS:60\r\n"
      "a=x-nv-vqos[0].bw.maximumBitrateKbps:3000\r\n"
      "a=x-nv-video[0].videoEncoderSlicesPerFrame:1\r\n"
      "a=x-nv-video[0].maxNumReferenceFrames:1\r\n"
      "a=x-nv-vqos[0].bitStreamFormat:{}\r\n",
      test_case.width,
      test_case.height,
      test_case.format
    );
    auto message = std::format("ANNOUNCE rtsp://localhost RTSP/1.0\r\nCSeq: 42\r\nContent-Length: {}\r\n\r\n{}", sdp.size(), sdp);
    rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
    ASSERT_EQ(parseRtspMessage(request.get(), message.data(), message.size()), RTSP_ERROR_SUCCESS);

    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();
    rtsp_stream::launch_session_t session {};
    rtsp_stream::cmd_announce(nullptr, server_socket, session, std::move(request));
    server_socket.shutdown(tcp::socket::shutdown_send);

    std::string response;
    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    ASSERT_EQ(read_error, boost::asio::error::eof);
    EXPECT_TRUE(response.starts_with(std::format("RTSP/1.0 {} ", test_case.status))) << response;
  }
}
