/**
 * @file tests/unit/test_usb_stream_tunnel.cpp
 * @brief Verify Linux usbmuxd tunnel discovery, TCP/UDP relay, and direct USB video token binding.
 */

// test includes
#include "../tests_common.h"

#ifdef __linux__

  // standard includes
  #include <array>
  #include <atomic>
  #include <cerrno>
  #include <chrono>
  #include <condition_variable>
  #include <cstdint>
  #include <deque>
  #include <filesystem>
  #include <format>
  #include <functional>
  #include <future>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <sstream>
  #include <stop_token>
  #include <string>
  #include <string_view>
  #include <thread>
  #include <utility>
  #include <vector>

  // lib includes
  #include <arpa/inet.h>
  #include <boost/asio.hpp>
  #include <boost/property_tree/ptree.hpp>
  #include <boost/property_tree/xml_parser.hpp>
  #include <nlohmann/json.hpp>
  #include <poll.h>

  // local includes
  #include <src/config.h>
  #include <src/crypto.h>
  #include <src/nvhttp.h>
  #include <src/rtsp.h>
  #include <src/usb_stream_tunnel.h>
  #include <src/utility.h>
  #include <src/uuid.h>

namespace nvhttp {
  std::string_view loggable_header_value(std::string_view name, std::string_view value);
}  // namespace nvhttp

namespace {
  namespace asio = boost::asio;
  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;
  using asio::ip::tcp;
  using asio::ip::udp;
  using mux_protocol = asio::local::stream_protocol;
  using mux_socket = mux_protocol::socket;
  using namespace std::chrono_literals;
  using namespace std::literals;

  /**
   * @brief Decode a 32-bit little-endian integer from four bytes.
   *
   * @param bytes Pointer to at least four bytes.
   * @return Decoded integer value.
   */
  std::uint32_t read_u32_le(const char *bytes) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
      value |= std::uint32_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
    }
    return value;
  }

  /**
   * @brief Encode a 32-bit little-endian integer into a 16-byte usbmuxd header buffer.
   *
   * @param header Destination header buffer.
   * @param offset Byte offset within `header`.
   * @param value Value to encode.
   */
  void write_u32_le(std::array<char, 16> &header, unsigned offset, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
      header[offset + i] = static_cast<char>(value >> (8 * i));
    }
  }

  /**
   * @brief Look up a key's value element inside a parsed XML plist `<dict>`.
   *
   * @param dict Parsed plist `<dict>` tree.
   * @param name Key name to look up.
   * @return Value tree pointer, or `nullptr` if not found.
   */
  const pt::ptree *plist_value(const pt::ptree &dict, std::string_view name) {
    for (auto it = dict.begin(); it != dict.end(); ++it) {
      if (it->first == "key" && it->second.data() == name) {
        ++it;
        return it == dict.end() ? nullptr : &it->second;
      }
    }
    return nullptr;
  }

  /**
   * @brief Send one framed plist message over a usbmuxd Unix domain socket.
   *
   * @param socket Connected Unix domain socket.
   * @param tag Message tag (`0` for async events, echoed request tag for replies).
   * @param dict_contents XML entries inside `<dict>...</dict>`.
   * @return `true` when the entire message was written without error.
   */
  bool write_mux_plist(mux_socket &socket, std::uint32_t tag, std::string_view dict_contents) {
    const std::string body =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      "<plist version=\"1.0\">\n<dict>" +
      std::string {dict_contents} + "</dict>\n</plist>\n";
    std::array<char, 16> header {};
    write_u32_le(header, 0, static_cast<std::uint32_t>(header.size() + body.size()));
    write_u32_le(header, 4, 1);
    write_u32_le(header, 8, 8);
    write_u32_le(header, 12, tag);
    boost::system::error_code ec;
    asio::write(socket, std::array<asio::const_buffer, 2> {asio::buffer(header), asio::buffer(body)}, ec);
    return !ec;
  }

  /**
   * @brief Read one framed plist request from a usbmuxd Unix domain socket.
   *
   * @param socket Connected Unix domain socket.
   * @param tag_out Receives the request tag.
   * @param dict_out Receives the parsed plist `<dict>`.
   * @return `true` when a valid plist request was read.
   */
  bool read_mux_plist(mux_socket &socket, std::uint32_t &tag_out, pt::ptree &dict_out) {
    std::array<char, 16> header {};
    boost::system::error_code ec;
    asio::read(socket, asio::buffer(header), ec);
    if (ec) {
      return false;
    }
    const auto length = read_u32_le(header.data());
    const auto version = read_u32_le(header.data() + 4);
    const auto message_type = read_u32_le(header.data() + 8);
    tag_out = read_u32_le(header.data() + 12);
    if (version != 1 || message_type != 8 || length < header.size() || length > 256 * 1024) {
      return false;
    }
    std::string body(length - header.size(), '\0');
    asio::read(socket, asio::buffer(body), ec);
    if (ec) {
      return false;
    }
    std::istringstream input {body};
    pt::ptree parsed;
    pt::read_xml(input, parsed, pt::xml_parser::trim_whitespace);
    dict_out = parsed.get_child("plist.dict");
    return true;
  }

  /**
   * @brief Read a 2-byte big-endian length-prefixed JSON header from a raw VoidLink stream.
   *
   * @param socket Connected raw stream socket representing the iPad side.
   * @param out Receives the decoded JSON message.
   * @return `true` when a valid JSON header was received.
   */
  bool read_tunnel_json(mux_socket &socket, nlohmann::json &out) {
    std::array<unsigned char, 2> length_bytes {};
    boost::system::error_code ec;
    asio::read(socket, asio::buffer(length_bytes), ec);
    if (ec) {
      return false;
    }
    const auto size = (std::size_t(length_bytes[0]) << 8) | length_bytes[1];
    std::string payload(size, '\0');
    asio::read(socket, asio::buffer(payload), ec);
    if (ec) {
      return false;
    }
    out = nlohmann::json::parse(payload);
    return true;
  }

  /**
   * @brief Wait for a peer-initiated close or error on a Unix stream socket within a bounded timeout.
   *
   * @param socket Connected Unix stream socket to poll.
   * @param timeout Maximum duration to wait for close/EOF.
   * @return `true` when EOF or a socket error was observed before `timeout`; `false` on timeout or unexpected data.
   */
  bool wait_for_socket_close(mux_socket &socket, std::chrono::milliseconds timeout = 2s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        return false;
      }
      const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      pollfd pfd {};
      pfd.fd = socket.native_handle();
      pfd.events = POLLIN | POLLHUP | POLLERR;
      const auto ready = ::poll(&pfd, 1, static_cast<int>(std::max<long long>(remaining_ms, 1)));
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (ready == 0) {
        return false;
      }
      char byte {};
      boost::system::error_code ec;
      const auto count = socket.read_some(asio::buffer(&byte, 1), ec);
      return count == 0 && static_cast<bool>(ec);
    }
  }

  /**
   * @brief Minimal fake Linux `usbmuxd` daemon speaking the v1 XML plist protocol over a Unix socket.
   */
  class FakeUsbmuxd {
  public:
    /**
     * @brief Bind a temporary Unix domain socket and start accepting usbmuxd client connections.
     *
     * @param usb_device_id USB device ID reported in the initial `Attached` event.
     * @param network_device_id Optional non-USB device ID also reported to verify USB-only filtering.
     */
    explicit FakeUsbmuxd(unsigned usb_device_id = 42, unsigned network_device_id = 99):
        usb_device_id_ {usb_device_id},
        network_device_id_ {network_device_id},
        socket_dir_ {fs::temp_directory_path() / ("s-usb-" + uuid_util::uuid_t::generate().string().substr(0, 8))},
        socket_path_ {(socket_dir_ / "mux").string()},
        acceptor_ {io_} {
      fs::create_directories(socket_dir_);
      acceptor_.open(mux_protocol {});
      acceptor_.bind(mux_protocol::endpoint {socket_path_});
      acceptor_.listen();
      accept_next();
      worker_ = std::jthread {[this]() {
        io_.run();
      }};
    }

    /**
     * @brief Stop the fake daemon, close all sockets, and delete the temporary Unix socket directory.
     */
    ~FakeUsbmuxd() {
      stop();
      std::error_code ec;
      fs::remove_all(socket_dir_, ec);
    }

    /**
     * @brief Return the injectable Unix domain socket path for `usb_stream_tunnel::run`.
     *
     * @return Filesystem path of the fake usbmuxd socket.
     */
    const std::string &socket_path() const {
      return socket_path_;
    }

    /**
     * @brief Wait for the next raw stream socket accepted via a `Connect` request to port 41849.
     *
     * @param timeout Maximum duration to wait.
     * @return Connected socket representing the fake iPad endpoint, or null on timeout.
     */
    std::shared_ptr<mux_socket> wait_for_ipad_connection(std::chrono::milliseconds timeout = 5s) {
      std::unique_lock lock {mutex_};
      if (!cv_.wait_for(lock, timeout, [this]() {
            return !ipad_connections_.empty();
          })) {
        return {};
      }
      auto sock = std::move(ipad_connections_.front());
      ipad_connections_.pop_front();
      return sock;
    }

    /**
     * @brief Push a `Detached` plist event to every active `Listen` client.
     *
     * @param device_id Device identifier to detach.
     */
    void detach_device(unsigned device_id) {
      std::lock_guard lock {mutex_};
      for (const auto &sock : listen_sockets_) {
        write_mux_plist(
          *sock,
          0,
          "<key>MessageType</key><string>Detached</string>"
          "<key>DeviceID</key><integer>" +
            std::to_string(device_id) + "</integer>"
        );
      }
    }

    /**
     * @brief Report how many `Connect` requests targeted the non-USB network device.
     *
     * @return Number of unexpected connects to `network_device_id_`.
     */
    unsigned network_device_connect_attempts() const {
      return network_connect_attempts_.load();
    }

    /**
     * @brief Report how many `Connect` requests carried the expected big-endian port for 41849.
     *
     * @return Count of valid Connect requests handled.
     */
    unsigned valid_connect_count() const {
      return valid_connect_count_.load();
    }

    /**
     * @brief Pause the next valid `Connect` reply until `release_paused_connect()` or `stop()` is called.
     */
    void pause_next_connect() {
      std::lock_guard lock {mutex_};
      pause_next_connect_ = true;
      connect_paused_ = false;
    }

    /**
     * @brief Wait until a `Connect` request has reached the pause point.
     *
     * @param timeout Maximum duration to wait.
     * @return `true` when a `Connect` request is paused.
     */
    bool wait_for_paused_connect(std::chrono::milliseconds timeout = 5s) {
      std::unique_lock lock {mutex_};
      return cv_.wait_for(lock, timeout, [this]() {
        return connect_paused_ || stopped_.load();
      }) && connect_paused_;
    }

    /**
     * @brief Resume any `Connect` request paused by `pause_next_connect()`.
     */
    void release_paused_connect() {
      std::lock_guard lock {mutex_};
      pause_next_connect_ = false;
      connect_paused_ = false;
      ++connect_release_gen_;
      cv_.notify_all();
    }

    /**
     * @brief Close the acceptor and all open client sockets and join the daemon thread.
     */
    void stop() {
      if (stopped_.exchange(true)) {
        return;
      }
      {
        std::lock_guard lock {mutex_};
        pause_next_connect_ = false;
        connect_paused_ = false;
        ++connect_release_gen_;
        cv_.notify_all();
      }
      asio::post(io_, [this]() {
        boost::system::error_code ec;
        acceptor_.close(ec);
      });
      if (worker_.joinable()) {
        worker_.join();
      }
      boost::system::error_code ec;
      std::lock_guard lock {mutex_};
      for (const auto &sock : listen_sockets_) {
        sock->close(ec);
      }
      listen_sockets_.clear();
      for (const auto &sock : ipad_connections_) {
        sock->close(ec);
      }
      ipad_connections_.clear();
    }

  private:
    void accept_next() {
      auto client = std::make_shared<mux_socket>(io_);
      acceptor_.async_accept(*client, [this, client](boost::system::error_code ec) {
        if (ec) {
          return;
        }
        accept_next();
        handle_client(client);
      });
    }

    void handle_client(const std::shared_ptr<mux_socket> &client) {
      std::uint32_t tag = 0;
      pt::ptree dict;
      if (!read_mux_plist(*client, tag, dict)) {
        return;
      }
      const auto *msg_type = plist_value(dict, "MessageType");
      if (!msg_type) {
        return;
      }

      if (msg_type->data() == "Listen") {
        if (!write_mux_plist(*client, tag, "<key>MessageType</key><string>Result</string><key>Number</key><integer>0</integer>")) {
          return;
        }
        if (network_device_id_ != 0) {
          write_mux_plist(
            *client,
            0,
            "<key>MessageType</key><string>Attached</string>"
            "<key>DeviceID</key><integer>" +
              std::to_string(network_device_id_) +
              "</integer>"
              "<key>Properties</key><dict>"
              "<key>ConnectionType</key><string>Network</string>"
              "<key>DeviceID</key><integer>" +
              std::to_string(network_device_id_) + "</integer></dict>"
          );
        }
        write_mux_plist(
          *client,
          0,
          "<key>MessageType</key><string>Attached</string>"
          "<key>DeviceID</key><integer>" +
            std::to_string(usb_device_id_) +
            "</integer>"
            "<key>Properties</key><dict>"
            "<key>ConnectionType</key><string>USB</string>"
            "<key>DeviceID</key><integer>" +
            std::to_string(usb_device_id_) + "</integer></dict>"
        );
        std::lock_guard lock {mutex_};
        listen_sockets_.push_back(client);
      } else if (msg_type->data() == "Connect") {
        const auto *device_field = plist_value(dict, "DeviceID");
        const auto *port_field = plist_value(dict, "PortNumber");
        const auto device = device_field ? device_field->get_value<unsigned>(0) : 0;
        const auto wire_port = port_field ? port_field->get_value<unsigned>(0) : 0;
        if (device == network_device_id_) {
          network_connect_attempts_.fetch_add(1);
        }
        if (device == usb_device_id_ && wire_port == htons(usb_stream_tunnel::app_port)) {
          valid_connect_count_.fetch_add(1);
          {
            std::unique_lock lock {mutex_};
            if (pause_next_connect_) {
              pause_next_connect_ = false;
              connect_paused_ = true;
              const auto wait_gen = connect_release_gen_;
              cv_.notify_all();
              cv_.wait(lock, [this, wait_gen]() {
                return connect_release_gen_ != wait_gen || stopped_.load();
              });
            }
          }
          if (stopped_.load()) {
            return;
          }
          if (write_mux_plist(*client, tag, "<key>MessageType</key><string>Result</string><key>Number</key><integer>0</integer>")) {
            std::lock_guard lock {mutex_};
            ipad_connections_.push_back(client);
            cv_.notify_all();
          }
        } else {
          write_mux_plist(*client, tag, "<key>MessageType</key><string>Result</string><key>Number</key><integer>3</integer>");
        }
      }
    }

    unsigned usb_device_id_;
    unsigned network_device_id_;
    fs::path socket_dir_;
    std::string socket_path_;
    asio::io_context io_;
    mux_protocol::acceptor acceptor_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::shared_ptr<mux_socket>> listen_sockets_;
    std::deque<std::shared_ptr<mux_socket>> ipad_connections_;
    bool pause_next_connect_ = false;
    bool connect_paused_ = false;
    std::uint64_t connect_release_gen_ = 0;
    std::atomic_uint network_connect_attempts_ {0};
    std::atomic_uint valid_connect_count_ {0};
    std::atomic_bool stopped_ {false};
    std::jthread worker_;
  };

  /**
   * @brief Allocate seven distinct non-zero loopback ports avoiding VoidLink's listener and Sunshine's live ports.
   *
   * @param tcp_port Ephemeral port for service 0 (HTTP).
   * @param control_udp_port Ephemeral port for service 4 (ENet control UDP).
   * @param audio_udp_port Optional ephemeral port for service 5 (audio UDP); `0` picks a distinct unused port.
   * @return Seven-element port table satisfying VoidLink's offer validation constraints.
   */
  usb_stream_tunnel::ports_t make_test_ports(std::uint16_t tcp_port, std::uint16_t control_udp_port, std::uint16_t audio_udp_port = 0) {
    auto pick_distinct = [&](std::uint16_t start, const std::vector<std::uint16_t> &used) {
      std::uint16_t candidate = start;
      while (candidate == 0 || candidate == usb_stream_tunnel::app_port ||
             std::ranges::find(used, candidate) != used.end()) {
        ++candidate;
      }
      return candidate;
    };
    std::vector<std::uint16_t> used {tcp_port, control_udp_port};
    if (audio_udp_port != 0) {
      used.push_back(audio_udp_port);
    }
    const auto p1 = pick_distinct(31001, used);
    used.push_back(p1);
    const auto p2 = pick_distinct(31002, used);
    used.push_back(p2);
    const auto p3 = pick_distinct(31003, used);
    used.push_back(p3);
    const auto p5 = audio_udp_port != 0 ? audio_udp_port : pick_distinct(31005, used);
    if (audio_udp_port == 0) {
      used.push_back(p5);
    }
    const auto p6 = pick_distinct(31006, used);
    return {tcp_port, p1, p2, p3, control_udp_port, p5, p6};
  }

  /**
   * @brief Verify offer fields, USB-only filtering, TCP relay, and bidirectional length-framed UDP relay.
   */
  TEST(UsbStreamTunnelTest, OffersExpectedContractAndRelaysTcpAndUdpOnEphemeralPorts) {
    FakeUsbmuxd mux {42, 99};

    // Start ephemeral local TCP and UDP echo servers on loopback.
    asio::io_context local_io;
    tcp::acceptor tcp_server {local_io, {asio::ip::address_v4::loopback(), 0}};
    const auto tcp_port = tcp_server.local_endpoint().port();
    udp::socket udp_server {local_io, {asio::ip::address_v4::loopback(), 0}};
    const auto udp_port = udp_server.local_endpoint().port();

    std::jthread tcp_echo {[&tcp_server]() {
      boost::system::error_code ec;
      auto peer = tcp_server.accept(ec);
      if (ec) {
        return;
      }
      std::string received;
      asio::read(peer, asio::dynamic_buffer(received), ec);
      const std::string reply = "echo:" + received;
      asio::write(peer, asio::buffer(reply), ec);
      peer.shutdown(tcp::socket::shutdown_send, ec);
    }};

    std::jthread udp_echo {[&udp_server]() {
      for (int i = 0; i < 2; ++i) {
        std::array<char, 2048> buf {};
        udp::endpoint sender;
        boost::system::error_code ec;
        const auto n = udp_server.receive_from(asio::buffer(buf), sender, 0, ec);
        if (ec) {
          return;
        }
        std::string reply = "udp:" + std::string {buf.data(), n};
        udp_server.send_to(asio::buffer(reply), sender, 0, ec);
      }
    }};

    const auto host_id = uuid_util::uuid_t::generate().string();
    const std::string host_name = "LinuxTestHost";
    const auto ports = make_test_ports(tcp_port, udp_port);
    std::jthread tunnel_worker {
      usb_stream_tunnel::run,
      host_id,
      host_name,
      "127.0.0.1",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path(),
    };
    auto stop_all = util::fail_guard([&]() {
      tunnel_worker.request_stop();
      boost::system::error_code ignored;
      tcp_server.close(ignored);
      udp_server.close(ignored);
      mux.stop();
    });

    auto control = mux.wait_for_ipad_connection();
    ASSERT_TRUE(control) << "Timed out waiting for host control offer";

    nlohmann::json offer;
    ASSERT_TRUE(read_tunnel_json(*control, offer));
    EXPECT_EQ(offer.at("type"), "offer");
    EXPECT_EQ(offer.at("hostId"), host_id);
    EXPECT_EQ(offer.at("hostName"), host_name);
    EXPECT_EQ(offer.at("directVideo"), true);
    ASSERT_TRUE(offer.at("session").is_string());
    const std::string session_id = offer.at("session").get<std::string>();
    EXPECT_EQ(session_id.size(), 36U);
    ASSERT_TRUE(offer.at("ports").is_array());
    ASSERT_EQ(offer.at("ports").size(), 7U);
    EXPECT_EQ(offer.at("ports").get<usb_stream_tunnel::ports_t>(), ports);
    EXPECT_EQ(mux.network_device_connect_attempts(), 0U);

    // Open TCP service 0 and verify bidirectional relay with half-close.
    const std::string open_tcp = "OPEN 1 0\n";
    asio::write(*control, asio::buffer(open_tcp));
    auto tcp_channel = mux.wait_for_ipad_connection();
    ASSERT_TRUE(tcp_channel);

    nlohmann::json tcp_header;
    ASSERT_TRUE(read_tunnel_json(*tcp_channel, tcp_header));
    EXPECT_EQ(tcp_header.at("type"), "channel");
    EXPECT_EQ(tcp_header.at("session"), session_id);
    EXPECT_EQ(tcp_header.at("id"), 1U);

    const std::string tcp_payload = "GET /serverinfo HTTP/1.1\r\n\r\n";
    asio::write(*tcp_channel, asio::buffer(tcp_payload));
    tcp_channel->shutdown(mux_socket::shutdown_send);

    std::string tcp_reply;
    boost::system::error_code read_ec;
    asio::read(*tcp_channel, asio::dynamic_buffer(tcp_reply), read_ec);
    EXPECT_EQ(read_ec, asio::error::eof);
    EXPECT_EQ(tcp_reply, "echo:" + tcp_payload);

    // Open UDP service 4 while a stream owns the port and verify 2-byte big-endian length framing in both directions.
    auto stream_ports = usb_stream_tunnel::acquire_stream_ports();
    const std::string open_udp = "OPEN 2 4\n";
    asio::write(*control, asio::buffer(open_udp));
    auto udp_channel = mux.wait_for_ipad_connection();
    ASSERT_TRUE(udp_channel);

    nlohmann::json udp_header;
    ASSERT_TRUE(read_tunnel_json(*udp_channel, udp_header));
    EXPECT_EQ(udp_header.at("type"), "channel");
    EXPECT_EQ(udp_header.at("session"), session_id);
    EXPECT_EQ(udp_header.at("id"), 2U);

    const std::array<std::string, 2> datagrams {"ping-one", "second-longer-datagram"};
    std::vector<char> framed_out;
    for (const auto &dgram : datagrams) {
      framed_out.push_back(static_cast<char>(dgram.size() >> 8));
      framed_out.push_back(static_cast<char>(dgram.size() & 0xff));
      framed_out.insert(framed_out.end(), dgram.begin(), dgram.end());
    }
    // Send both datagrams in one stream write to prove framing preserves boundaries.
    asio::write(*udp_channel, asio::buffer(framed_out));

    for (const auto &dgram : datagrams) {
      std::array<unsigned char, 2> len_buf {};
      asio::read(*udp_channel, asio::buffer(len_buf));
      const auto len = (std::size_t(len_buf[0]) << 8) | len_buf[1];
      std::string body(len, '\0');
      asio::read(*udp_channel, asio::buffer(body));
      EXPECT_EQ(body, "udp:" + dgram);
    }

    EXPECT_GE(mux.valid_connect_count(), 3U);
  }

  /**
   * @brief Verify direct-video token claim policy, `'V'` ready handshake, and framed video delivery.
   */
  TEST(UsbStreamTunnelTest, DirectVideoTokenClaimHandshakeAndFraming) {
    const auto original_enabled = config::nvhttp.usb_wired_streaming_enabled;
    const auto original_fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
    config::sunshine.flags[config::flag::FRESH_STATE] = true;
    nvhttp::test_support::reset_client_state();
    auto restore = util::fail_guard([&]() {
      config::nvhttp.usb_wired_streaming_enabled = original_enabled;
      config::sunshine.flags[config::flag::FRESH_STATE] = original_fresh_state;
      nvhttp::test_support::reset_client_state();
    });

    const auto enabled_creds = crypto::gen_creds("USBEnabledClient", 2048);
    const auto disabled_creds = crypto::gen_creds("USBDisabledClient", 2048);
    const auto enabled_uuid = nvhttp::test_support::add_client("iPad", enabled_creds.x509, true);
    const auto disabled_uuid = nvhttp::test_support::add_client("DisablediPad", disabled_creds.x509, false);
    ASSERT_FALSE(enabled_uuid.empty());
    ASSERT_FALSE(disabled_uuid.empty());

    FakeUsbmuxd mux {42, 0};
    const auto host_id = uuid_util::uuid_t::generate().string();
    const auto ports = make_test_ports(31100, 31104);
    std::jthread tunnel_worker {
      usb_stream_tunnel::run,
      host_id,
      "DirectVideoHost",
      "127.0.0.1",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path(),
    };
    auto stop_all = util::fail_guard([&]() {
      tunnel_worker.request_stop();
      mux.stop();
    });

    auto control = mux.wait_for_ipad_connection();
    ASSERT_TRUE(control);
    nlohmann::json offer;
    ASSERT_TRUE(read_tunnel_json(*control, offer));
    const std::string session_id = offer.at("session").get<std::string>();

    // Open direct video service 7.
    const std::string open_video = "OPEN 7 7\n";
    asio::write(*control, asio::buffer(open_video));
    auto video_sock = mux.wait_for_ipad_connection();
    ASSERT_TRUE(video_sock);

    nlohmann::json video_header;
    ASSERT_TRUE(read_tunnel_json(*video_sock, video_header));
    EXPECT_EQ(video_header.at("type"), "video");
    EXPECT_EQ(video_header.at("session"), session_id);
    EXPECT_EQ(video_header.at("id"), 7U);
    ASSERT_TRUE(video_header.at("token").is_string());
    const std::string token = video_header.at("token").get<std::string>();
    EXPECT_EQ(token.size(), 36U);

    // Feature disabled: header is ignored and token stays unclaimed.
    {
      config::nvhttp.usb_wired_streaming_enabled = false;
      SimpleWeb::CaseInsensitiveMultimap headers {{std::string {usb_stream_tunnel::video_launch_header}, token}};
      rtsp_stream::launch_session_t session {};
      session.client_cert = enabled_creds.x509;
      pt::ptree tree;
      EXPECT_TRUE(nvhttp::test_support::bind_direct_usb_video(headers, session, tree));
      EXPECT_EQ(session.direct_usb_video, nullptr);
    }

    config::nvhttp.usb_wired_streaming_enabled = true;

    // Disabled paired client is rejected with 403 without consuming the token.
    {
      SimpleWeb::CaseInsensitiveMultimap headers {{std::string {usb_stream_tunnel::video_launch_header}, token}};
      rtsp_stream::launch_session_t session {};
      session.client_cert = disabled_creds.x509;
      pt::ptree tree;
      EXPECT_FALSE(nvhttp::test_support::bind_direct_usb_video(headers, session, tree));
      EXPECT_EQ(tree.get<int>("root.<xmlattr>.status_code"), 403);
      EXPECT_EQ(session.direct_usb_video, nullptr);
    }

    // Duplicate headers are rejected with 400 without consuming the token.
    {
      SimpleWeb::CaseInsensitiveMultimap headers {
        {std::string {usb_stream_tunnel::video_launch_header}, token},
        {std::string {usb_stream_tunnel::video_launch_header}, token},
      };
      rtsp_stream::launch_session_t session {};
      session.client_cert = enabled_creds.x509;
      pt::ptree tree;
      EXPECT_FALSE(nvhttp::test_support::bind_direct_usb_video(headers, session, tree));
      EXPECT_EQ(tree.get<int>("root.<xmlattr>.status_code"), 400);
      EXPECT_EQ(session.direct_usb_video, nullptr);
    }

    // Enabled paired client claims the token once.
    rtsp_stream::launch_session_t launch_session {};
    launch_session.client_cert = enabled_creds.x509;
    {
      SimpleWeb::CaseInsensitiveMultimap headers {{std::string {usb_stream_tunnel::video_launch_header}, token}};
      pt::ptree tree;
      ASSERT_TRUE(nvhttp::test_support::bind_direct_usb_video(headers, launch_session, tree));
      ASSERT_NE(launch_session.direct_usb_video, nullptr);
      EXPECT_TRUE(launch_session.direct_usb_video->active());
      EXPECT_TRUE(launch_session.direct_usb_video->claimed.load());
    }

    // Second attempt to claim the same token fails with 400 (single-use).
    {
      SimpleWeb::CaseInsensitiveMultimap headers {{std::string {usb_stream_tunnel::video_launch_header}, token}};
      rtsp_stream::launch_session_t replay_session {};
      replay_session.client_cert = enabled_creds.x509;
      pt::ptree tree;
      EXPECT_FALSE(nvhttp::test_support::bind_direct_usb_video(headers, replay_session, tree));
      EXPECT_EQ(tree.get<int>("root.<xmlattr>.status_code"), 400);
      EXPECT_EQ(replay_session.direct_usb_video, nullptr);
    }

    // Reader has not sent 'V' yet.
    EXPECT_FALSE(launch_session.direct_usb_video->wait_for_reader(50ms));

    // Client signals readiness with 'V' (0x56).
    const char ready_byte = 'V';
    asio::write(*video_sock, asio::buffer(&ready_byte, 1));
    ASSERT_TRUE(launch_session.direct_usb_video->wait_for_reader(2s));

    // Enqueue a batch containing one prefixed datagram and one unprefixed datagram.
    std::vector<char> batch;
    const std::string enc_prefix(32, 'P');
    const std::string shard_one = "encrypted-video-shard-1";
    const std::string shard_two = "plaintext-video-shard-2";
    ASSERT_TRUE(usb_stream_tunnel::append_video_datagram(batch, enc_prefix, shard_one));
    ASSERT_TRUE(usb_stream_tunnel::append_video_datagram(batch, {}, shard_two));
    ASSERT_TRUE(launch_session.direct_usb_video->enqueue(std::move(batch)));

    // Verify exact 2-byte big-endian framed datagrams arrive at the fake iPad.
    const std::array<std::string, 2> expected {enc_prefix + shard_one, shard_two};
    for (const auto &want : expected) {
      std::array<unsigned char, 2> len_buf {};
      asio::read(*video_sock, asio::buffer(len_buf));
      const auto len = (std::size_t(len_buf[0]) << 8) | len_buf[1];
      ASSERT_EQ(len, want.size());
      std::string got(len, '\0');
      asio::read(*video_sock, asio::buffer(got));
      EXPECT_EQ(got, want);
    }

    // Closing the iPad side ends the host writer and deactivates the channel without crashing.
    video_sock->close();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (launch_session.direct_usb_video->active() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(10ms);
    }
    EXPECT_FALSE(launch_session.direct_usb_video->active());
  }

  /**
   * @brief Verify that sending `'V'` before the token is claimed closes the direct video channel.
   */
  TEST(UsbStreamTunnelTest, UnclaimedVideoChannelRejectsPrematureReadyByte) {
    FakeUsbmuxd mux {42, 0};
    const auto host_id = uuid_util::uuid_t::generate().string();
    const auto ports = make_test_ports(31200, 31204);
    std::jthread tunnel_worker {
      usb_stream_tunnel::run,
      host_id,
      "PrematureReadyHost",
      "127.0.0.1",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path(),
    };
    auto stop_all = util::fail_guard([&]() {
      tunnel_worker.request_stop();
      mux.stop();
    });

    auto control = mux.wait_for_ipad_connection();
    ASSERT_TRUE(control);
    nlohmann::json offer;
    ASSERT_TRUE(read_tunnel_json(*control, offer));

    const std::string open_video = "OPEN 9 7\n";
    asio::write(*control, asio::buffer(open_video));
    auto video_sock = mux.wait_for_ipad_connection();
    ASSERT_TRUE(video_sock);

    nlohmann::json video_header;
    ASSERT_TRUE(read_tunnel_json(*video_sock, video_header));
    const std::string token = video_header.at("token").get<std::string>();

    const char ready_byte = 'V';
    asio::write(*video_sock, asio::buffer(&ready_byte, 1));

    char byte {};
    boost::system::error_code ec;
    const auto n = video_sock->read_some(asio::buffer(&byte, 1), ec);
    EXPECT_EQ(n, 0U);
    EXPECT_TRUE(ec);
    EXPECT_EQ(usb_stream_tunnel::claim_video(token), nullptr);
  }

  /**
   * @brief Verify that a `Detached` usbmuxd event closes the device's control connection promptly.
   */
  TEST(UsbStreamTunnelTest, DetachedDeviceClosesControlConnection) {
    FakeUsbmuxd mux {42, 0};
    const auto host_id = uuid_util::uuid_t::generate().string();
    const auto ports = make_test_ports(31300, 31304);
    std::jthread tunnel_worker {
      usb_stream_tunnel::run,
      host_id,
      "DetachHost",
      "127.0.0.1",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path(),
    };
    auto stop_all = util::fail_guard([&]() {
      tunnel_worker.request_stop();
      mux.stop();
    });

    auto control = mux.wait_for_ipad_connection();
    ASSERT_TRUE(control);
    nlohmann::json offer;
    ASSERT_TRUE(read_tunnel_json(*control, offer));

    mux.detach_device(42);

    char byte {};
    boost::system::error_code ec;
    const auto n = control->read_some(asio::buffer(&byte, 1), ec);
    EXPECT_EQ(n, 0U);
    EXPECT_TRUE(ec);
  }

  /**
   * @brief Verify datagram length bounds, queue overflow drops, and malformed token rejection.
   */
  TEST(UsbStreamTunnelTest, ValidatesVideoDatagramsQueueBudgetAndTokens) {
    std::vector<char> batch;
    EXPECT_FALSE(usb_stream_tunnel::append_video_datagram(batch, {}, {}));
    EXPECT_FALSE(usb_stream_tunnel::append_video_datagram(batch, "hdr", {}));
    EXPECT_FALSE(usb_stream_tunnel::append_video_datagram(batch, std::string(100, 'a'), std::string(65408, 'b')));
    EXPECT_TRUE(batch.empty());

    EXPECT_TRUE(usb_stream_tunnel::append_video_datagram(batch, "ab", "cde"));
    ASSERT_EQ(batch.size(), 7U);
    EXPECT_EQ(static_cast<unsigned char>(batch[0]), 0x00U);
    EXPECT_EQ(static_cast<unsigned char>(batch[1]), 0x05U);
    EXPECT_EQ((std::string_view {batch.data() + 2, 5}), "abcde");

    usb_stream_tunnel::video_channel channel;
    EXPECT_TRUE(channel.active());
    EXPECT_FALSE(channel.enqueue({}));
    EXPECT_TRUE(channel.enqueue(std::vector<char>(4 * 1024 * 1024, 'x')));
    EXPECT_TRUE(channel.enqueue(std::vector<char>(4 * 1024 * 1024, 'y')));
    // Next batch exceeds the 8 MiB budget: drops queued data and returns false.
    EXPECT_FALSE(channel.enqueue(std::vector<char>(1, 'z')));

    std::vector<char> popped;
    EXPECT_FALSE(channel.next_batch(popped));

    channel.close();
    EXPECT_FALSE(channel.active());
    EXPECT_FALSE(channel.enqueue(std::vector<char>(1, 'q')));

    EXPECT_EQ(usb_stream_tunnel::claim_video("too-short"), nullptr);
    EXPECT_EQ(usb_stream_tunnel::claim_video("00000000-0000-0000-0000-000000000000"), nullptr);
  }

  /**
   * @brief Verify malformed OPEN lines close the control stream and invalid local addresses abort startup.
   */
  TEST(UsbStreamTunnelTest, RejectsInvalidOpenCommandsAndInvalidLocalAddress) {
    FakeUsbmuxd mux {42, 0};
    const auto host_id = uuid_util::uuid_t::generate().string();
    const auto ports = make_test_ports(31400, 31404);

    // Invalid/unspecified local addresses must exit immediately without connecting to usbmuxd.
    std::stop_source unused_stop;
    usb_stream_tunnel::run(
      unused_stop.get_token(),
      host_id,
      "BadAddrHost",
      "0.0.0.0",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path()
    );
    EXPECT_EQ(mux.valid_connect_count(), 0U);

    // Malformed OPEN command closes the control connection.
    std::jthread tunnel_worker {
      usb_stream_tunnel::run,
      host_id,
      "BadOpenHost",
      "127.0.0.1",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path(),
    };
    auto stop_all = util::fail_guard([&]() {
      tunnel_worker.request_stop();
      mux.stop();
    });

    auto control = mux.wait_for_ipad_connection();
    ASSERT_TRUE(control);
    nlohmann::json offer;
    ASSERT_TRUE(read_tunnel_json(*control, offer));

    const std::string bad_open = "OPEN 1 99\n";
    asio::write(*control, asio::buffer(bad_open));

    char byte {};
    boost::system::error_code ec;
    const auto n = control->read_some(asio::buffer(&byte, 1), ec);
    EXPECT_EQ(n, 0U);
    EXPECT_TRUE(ec);
  }

  /**
   * @brief Verify OPEN for the unused legacy video and microphone slots relays nothing and leaves the control connection serving.
   */
  TEST(UsbStreamTunnelTest, IgnoresOpenForUnusedServices) {
    FakeUsbmuxd mux {42, 0};
    const auto host_id = uuid_util::uuid_t::generate().string();
    const auto ports = make_test_ports(31500, 31504);
    std::jthread tunnel_worker {
      usb_stream_tunnel::run,
      host_id,
      "MicHost",
      "127.0.0.1",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path(),
    };
    auto stop_all = util::fail_guard([&]() {
      tunnel_worker.request_stop();
      mux.stop();
    });

    auto control = mux.wait_for_ipad_connection();
    ASSERT_TRUE(control);
    nlohmann::json offer;
    ASSERT_TRUE(read_tunnel_json(*control, offer));
    EXPECT_NE(offer.at("ports").at(6).get<std::uint16_t>(), 0U);

    const std::string opens = "OPEN 4 3\nOPEN 5 6\nOPEN 7 7\n";
    asio::write(*control, asio::buffer(opens));

    // The first channel the host opens is the video one: the other two requests were skipped.
    auto channel = mux.wait_for_ipad_connection();
    ASSERT_TRUE(channel);
    nlohmann::json header;
    ASSERT_TRUE(read_tunnel_json(*channel, header));
    EXPECT_EQ(header.at("type"), "video");
    EXPECT_EQ(header.at("id"), 7U);
    EXPECT_FALSE(mux.wait_for_ipad_connection(300ms));
  }

  /**
   * @brief Verify a launch token past its deadline cannot be claimed even while its channel is still open.
   */
  TEST(UsbStreamTunnelTest, ExpiredVideoTokenIsNotClaimable) {
    auto channel = std::make_shared<usb_stream_tunnel::video_channel>();
    const auto expired = uuid_util::uuid_t::generate().string();
    const auto live = uuid_util::uuid_t::generate().string();
    usb_stream_tunnel::test_support::offer_video(expired, channel, std::chrono::steady_clock::now() - 1ms);
    usb_stream_tunnel::test_support::offer_video(live, channel, std::chrono::steady_clock::now() + 1min);

    EXPECT_EQ(usb_stream_tunnel::claim_video(expired), nullptr);
    EXPECT_TRUE(channel->active());
    EXPECT_EQ(usb_stream_tunnel::claim_video(live), channel);
  }

  /**
   * @brief Verify request logging never prints a USB launch token, whatever the header's case.
   */
  TEST(UsbStreamTunnelTest, RedactsLaunchTokenInRequestLogs) {
    const std::string token = "00000000-0000-4000-8000-000000000000";
    EXPECT_EQ(nvhttp::loggable_header_value(usb_stream_tunnel::video_launch_header, token), "<redacted>");
    EXPECT_EQ(nvhttp::loggable_header_value("x-ss-usb-direct-video", token), "<redacted>");
    EXPECT_EQ(nvhttp::loggable_header_value("Host", "example"), "example");
  }

  /**
   * @brief Verify a stop request interrupts a usbmuxd connect stuck on a full accept backlog.
   */
  TEST(UsbStreamTunnelTest, StopInterruptsStalledMuxConnect) {
    const auto socket_dir = fs::temp_directory_path() / ("s-usb-" + uuid_util::uuid_t::generate().string().substr(0, 8));
    fs::create_directories(socket_dir);
    const auto socket_path = (socket_dir / "mux").string();
    asio::io_context io;
    mux_protocol::acceptor stalled {io};
    stalled.open(mux_protocol {});
    stalled.bind(mux_protocol::endpoint {socket_path});
    stalled.listen(0);
    // Never accepted, so it fills the backlog and the next connect cannot complete.
    mux_socket filler {io};
    filler.connect(mux_protocol::endpoint {socket_path});

    std::promise<void> finished;
    auto done = finished.get_future();
    std::jthread tunnel_worker {[&](std::stop_token stop) {
      usb_stream_tunnel::run(
        stop,
        uuid_util::uuid_t::generate().string(),
        "StalledMuxHost",
        "127.0.0.1",
        make_test_ports(31600, 31604),
        []() {
          return uuid_util::uuid_t::generate().string();
        },
        socket_path
      );
      finished.set_value();
    }};
    // Declared after the worker so it runs first: closing the listener frees a connect that is still blocked.
    auto cleanup = util::fail_guard([&]() {
      boost::system::error_code ec;
      stalled.close(ec);
      std::error_code fs_ec;
      fs::remove_all(socket_dir, fs_ec);
    });

    std::this_thread::sleep_for(200ms);
    tunnel_worker.request_stop();
    EXPECT_EQ(done.wait_for(1s), std::future_status::ready);
  }

  /**
   * @brief Verify control (4) and audio (5) OPEN requests relay only while a stream owns those ports.
   */
  TEST(UsbStreamTunnelTest, RelaysControlAndAudioOnlyWhileStreamOwnsPorts) {
    ASSERT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());
    auto verify_inactive_exit = util::fail_guard([]() {
      EXPECT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());
    });

    FakeUsbmuxd mux {42, 0};

    asio::io_context local_io;
    tcp::acceptor tcp_server {local_io, {asio::ip::address_v4::loopback(), 0}};
    udp::socket control_udp {local_io, {asio::ip::address_v4::loopback(), 0}};
    udp::socket audio_udp {local_io, {asio::ip::address_v4::loopback(), 0}};
    tcp_server.non_blocking(true);
    control_udp.non_blocking(true);
    audio_udp.non_blocking(true);

    std::atomic_uint control_udp_packets {0};
    std::atomic_uint audio_udp_packets {0};
    std::atomic_bool stop_echo {false};

    auto run_udp_echo = [&stop_echo](udp::socket &sock, std::string prefix, std::atomic_uint &counter) {
      while (!stop_echo.load()) {
        pollfd pfd {};
        pfd.fd = sock.native_handle();
        pfd.events = POLLIN;
        const auto ready = ::poll(&pfd, 1, 50);
        if (ready < 0) {
          if (errno == EINTR) {
            continue;
          }
          return;
        }
        if (ready == 0) {
          continue;
        }
        std::array<char, 2048> buf {};
        udp::endpoint sender;
        boost::system::error_code ec;
        const auto n = sock.receive_from(asio::buffer(buf), sender, 0, ec);
        if (ec == asio::error::would_block || ec == asio::error::try_again) {
          continue;
        }
        if (ec) {
          return;
        }
        counter.fetch_add(1);
        const std::string reply = prefix + std::string {buf.data(), n};
        sock.send_to(asio::buffer(reply), sender, 0, ec);
      }
    };

    std::jthread control_echo {run_udp_echo, std::ref(control_udp), "ctrl:", std::ref(control_udp_packets)};
    std::jthread audio_echo {run_udp_echo, std::ref(audio_udp), "aud:", std::ref(audio_udp_packets)};

    std::jthread tcp_echo {[&tcp_server, &stop_echo]() {
      while (!stop_echo.load()) {
        pollfd accept_pfd {};
        accept_pfd.fd = tcp_server.native_handle();
        accept_pfd.events = POLLIN;
        const auto ready = ::poll(&accept_pfd, 1, 50);
        if (ready < 0) {
          if (errno == EINTR) {
            continue;
          }
          return;
        }
        if (ready == 0) {
          continue;
        }
        boost::system::error_code ec;
        auto peer = tcp_server.accept(ec);
        if (ec == asio::error::would_block || ec == asio::error::try_again) {
          continue;
        }
        if (ec) {
          return;
        }
        peer.non_blocking(true, ec);
        while (!stop_echo.load()) {
          pollfd peer_pfd {};
          peer_pfd.fd = peer.native_handle();
          peer_pfd.events = POLLIN;
          const auto peer_ready = ::poll(&peer_pfd, 1, 50);
          if (peer_ready < 0) {
            if (errno == EINTR) {
              continue;
            }
            return;
          }
          if (peer_ready == 0) {
            continue;
          }
          std::array<char, 128> buf {};
          const auto n = peer.read_some(asio::buffer(buf), ec);
          if (ec == asio::error::would_block || ec == asio::error::try_again) {
            continue;
          }
          if (ec || n == 0) {
            return;
          }
          peer.non_blocking(false, ec);
          asio::write(peer, asio::buffer(buf.data(), n), ec);
          peer.non_blocking(true, ec);
          if (ec) {
            return;
          }
        }
        return;
      }
    }};

    const auto host_id = uuid_util::uuid_t::generate().string();
    const auto ports = make_test_ports(
      tcp_server.local_endpoint().port(),
      control_udp.local_endpoint().port(),
      audio_udp.local_endpoint().port()
    );
    std::jthread tunnel_worker {
      usb_stream_tunnel::run,
      host_id,
      "StreamGateHost",
      "127.0.0.1",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path(),
    };
    auto stop_all = util::fail_guard([&]() {
      stop_echo.store(true);
      tunnel_worker.request_stop();
      mux.stop();
    });

    auto control = mux.wait_for_ipad_connection();
    ASSERT_TRUE(control);
    nlohmann::json offer;
    ASSERT_TRUE(read_tunnel_json(*control, offer));
    const std::string session_id = offer.at("session").get<std::string>();

    auto send_and_expect_framed_udp = [](mux_socket &sock, std::string_view payload, std::string_view expected_reply) {
      std::vector<char> framed;
      framed.push_back(static_cast<char>(payload.size() >> 8));
      framed.push_back(static_cast<char>(payload.size() & 0xff));
      framed.insert(framed.end(), payload.begin(), payload.end());
      asio::write(sock, asio::buffer(framed));

      std::array<unsigned char, 2> len_buf {};
      asio::read(sock, asio::buffer(len_buf));
      const auto len = (std::size_t(len_buf[0]) << 8) | len_buf[1];
      std::string reply(len, '\0');
      asio::read(sock, asio::buffer(reply));
      EXPECT_EQ(reply, expected_reply);
    };

    auto open_both_udp_channels = [&](std::uint32_t ctrl_id, std::uint32_t audio_id) {
      std::shared_ptr<mux_socket> ctrl_sock;
      std::shared_ptr<mux_socket> aud_sock;
      for (int i = 0; i < 2; ++i) {
        auto sock = mux.wait_for_ipad_connection();
        if (!sock) {
          break;
        }
        nlohmann::json hdr;
        if (!read_tunnel_json(*sock, hdr)) {
          break;
        }
        EXPECT_EQ(hdr.at("type"), "channel");
        EXPECT_EQ(hdr.at("session"), session_id);
        const auto id = hdr.at("id").get<std::uint32_t>();
        if (id == ctrl_id) {
          ctrl_sock = std::move(sock);
        } else if (id == audio_id) {
          aud_sock = std::move(sock);
        }
      }
      return std::pair {std::move(ctrl_sock), std::move(aud_sock)};
    };

    // Phase 1 (inactive): OPEN for services 4 and 5 must be ignored while leaving the control connection serving.
    const std::string inactive_opens = "OPEN 1 4\nOPEN 2 5\nOPEN 3 0\n";
    asio::write(*control, asio::buffer(inactive_opens));

    auto persistent_tcp = mux.wait_for_ipad_connection();
    ASSERT_TRUE(persistent_tcp);
    nlohmann::json tcp_header;
    ASSERT_TRUE(read_tunnel_json(*persistent_tcp, tcp_header));
    EXPECT_EQ(tcp_header.at("type"), "channel");
    EXPECT_EQ(tcp_header.at("id"), 3U);
    EXPECT_FALSE(mux.wait_for_ipad_connection(250ms));
    EXPECT_EQ(control_udp_packets.load(), 0U);
    EXPECT_EQ(audio_udp_packets.load(), 0U);

    // Phase 2 (active): acquiring a stream-ports lease allows services 4 and 5 (and still ignores unused 3 and 6).
    auto lease1 = usb_stream_tunnel::acquire_stream_ports();
    EXPECT_TRUE(usb_stream_tunnel::test_support::stream_ports_active());
    const std::string active_opens = "OPEN 4 3\nOPEN 5 6\nOPEN 1 4\nOPEN 2 5\n";
    asio::write(*control, asio::buffer(active_opens));

    auto [ctrl_ch1, aud_ch1] = open_both_udp_channels(1, 2);
    ASSERT_TRUE(ctrl_ch1);
    ASSERT_TRUE(aud_ch1);
    EXPECT_FALSE(mux.wait_for_ipad_connection(250ms));

    send_and_expect_framed_udp(*ctrl_ch1, "enet-hello", "ctrl:enet-hello");
    send_and_expect_framed_udp(*aud_ch1, "opus-frame", "aud:opus-frame");

    // Phase 3 (overlapping leases): releasing one lease while another remains keeps both relays open.
    auto lease2 = usb_stream_tunnel::acquire_stream_ports();
    lease1.reset();
    EXPECT_TRUE(usb_stream_tunnel::test_support::stream_ports_active());

    send_and_expect_framed_udp(*ctrl_ch1, "enet-overlap", "ctrl:enet-overlap");
    send_and_expect_framed_udp(*aud_ch1, "opus-overlap", "aud:opus-overlap");

    // Phase 4 (ended): releasing the last lease closes both active UDP relays without affecting the open TCP channel.
    const auto ctrl_count_before_end = control_udp_packets.load();
    const auto aud_count_before_end = audio_udp_packets.load();
    lease2.reset();
    EXPECT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());

    EXPECT_TRUE(wait_for_socket_close(*ctrl_ch1, 2s));
    EXPECT_TRUE(wait_for_socket_close(*aud_ch1, 2s));

    const std::array<char, 6> post_close_frame {0x00, 0x04, 'l', 'a', 't', 'e'};
    boost::system::error_code ignored_write;
    asio::write(*ctrl_ch1, asio::buffer(post_close_frame), ignored_write);
    asio::write(*aud_ch1, asio::buffer(post_close_frame), ignored_write);

    // Already-open TCP channel 3 must stay alive across stream-ports teardown.
    const std::string tcp_probe = "still-alive";
    asio::write(*persistent_tcp, asio::buffer(tcp_probe));
    std::string tcp_reply(tcp_probe.size(), '\0');
    asio::read(*persistent_tcp, asio::buffer(tcp_reply));
    EXPECT_EQ(tcp_reply, tcp_probe);

    // Subsequent OPEN for services 4 and 5 after the stream ended must again relay nothing.
    const std::string ended_opens = "OPEN 6 4\nOPEN 7 5\nOPEN 8 7\n";
    asio::write(*control, asio::buffer(ended_opens));

    auto video_barrier = mux.wait_for_ipad_connection();
    ASSERT_TRUE(video_barrier);
    nlohmann::json video_header;
    ASSERT_TRUE(read_tunnel_json(*video_barrier, video_header));
    EXPECT_EQ(video_header.at("type"), "video");
    EXPECT_EQ(video_header.at("id"), 8U);
    EXPECT_FALSE(mux.wait_for_ipad_connection(250ms));
    EXPECT_EQ(control_udp_packets.load(), ctrl_count_before_end);
    EXPECT_EQ(audio_udp_packets.load(), aud_count_before_end);

    // Phase 5 (re-activated): a new stream lease accepts OPEN for services 4 and 5 (including reusing prior IDs).
    auto lease3 = usb_stream_tunnel::acquire_stream_ports();
    EXPECT_TRUE(usb_stream_tunnel::test_support::stream_ports_active());
    const std::string reactivated_opens = "OPEN 1 4\nOPEN 2 5\n";
    asio::write(*control, asio::buffer(reactivated_opens));

    auto [ctrl_ch2, aud_ch2] = open_both_udp_channels(1, 2);
    ASSERT_TRUE(ctrl_ch2);
    ASSERT_TRUE(aud_ch2);

    send_and_expect_framed_udp(*ctrl_ch2, "enet-second", "ctrl:enet-second");
    send_and_expect_framed_udp(*aud_ch2, "opus-second", "aud:opus-second");

    lease3.reset();
    EXPECT_TRUE(wait_for_socket_close(*ctrl_ch2, 2s));
    EXPECT_TRUE(wait_for_socket_close(*aud_ch2, 2s));
  }

  /**
   * @brief Verify releasing the stream-ports lease cancels an in-flight service 4/5 usbmuxd Connect immediately.
   */
  TEST(UsbStreamTunnelTest, LeaseReleaseCancelsInFlightStreamChannelConnect) {
    ASSERT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());
    auto verify_inactive_exit = util::fail_guard([]() {
      EXPECT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());
    });

    FakeUsbmuxd mux {42, 0};
    asio::io_context local_io;
    udp::socket control_udp {local_io, {asio::ip::address_v4::loopback(), 0}};
    udp::socket audio_udp {local_io, {asio::ip::address_v4::loopback(), 0}};
    control_udp.non_blocking(true);
    audio_udp.non_blocking(true);

    const auto ports = make_test_ports(31750, control_udp.local_endpoint().port(), audio_udp.local_endpoint().port());
    std::jthread tunnel_worker {
      usb_stream_tunnel::run,
      uuid_util::uuid_t::generate().string(),
      "MidConnectHost",
      "127.0.0.1",
      ports,
      []() {
        return uuid_util::uuid_t::generate().string();
      },
      mux.socket_path(),
    };
    auto stop_all = util::fail_guard([&]() {
      mux.release_paused_connect();
      tunnel_worker.request_stop();
      boost::system::error_code ignored;
      control_udp.close(ignored);
      audio_udp.close(ignored);
      mux.stop();
    });

    auto control = mux.wait_for_ipad_connection();
    ASSERT_TRUE(control);
    nlohmann::json offer;
    ASSERT_TRUE(read_tunnel_json(*control, offer));

    for (const auto [channel_id, service] : std::array<std::pair<unsigned, unsigned>, 2> {{{10, 4}, {11, 5}}}) {
      auto lease = usb_stream_tunnel::acquire_stream_ports();
      mux.pause_next_connect();

      const auto open_cmd = std::format("OPEN {} {}\n", channel_id, service);
      asio::write(*control, asio::buffer(open_cmd));
      ASSERT_TRUE(mux.wait_for_paused_connect(2s));

      // Releasing the lease while usbmuxd Connect is stalled must abort the worker well before the 3s timeout.
      const auto release_started = std::chrono::steady_clock::now();
      lease.reset();
      const auto elapsed = std::chrono::steady_clock::now() - release_started;
      EXPECT_LT(elapsed, 1s);

      mux.release_paused_connect();
      if (auto leftover = mux.wait_for_ipad_connection(200ms)) {
        EXPECT_TRUE(wait_for_socket_close(*leftover, 1s));
      }
    }

    std::array<char, 64> stray {};
    udp::endpoint sender;
    boost::system::error_code ec;
    EXPECT_EQ(control_udp.receive_from(asio::buffer(stray), sender, 0, ec), 0U);
    EXPECT_EQ(ec, asio::error::would_block);
    ec.clear();
    EXPECT_EQ(audio_udp.receive_from(asio::buffer(stray), sender, 0, ec), 0U);
    EXPECT_EQ(ec, asio::error::would_block);
  }

  /**
   * @brief Verify stream_ports_lease move semantics, idempotent reset, and overlapping refcounting.
   */
  TEST(UsbStreamTunnelTest, StreamPortsLeaseValueSemanticsAndRefcounting) {
    ASSERT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());
    auto verify_inactive_exit = util::fail_guard([]() {
      EXPECT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());
    });

    // Default-constructed lease is inactive and safe to reset repeatedly.
    usb_stream_tunnel::stream_ports_lease empty;
    EXPECT_FALSE(static_cast<bool>(empty));
    empty.reset();
    EXPECT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());

    // Move construction transfers ownership without releasing.
    auto lease_a = usb_stream_tunnel::acquire_stream_ports();
    EXPECT_TRUE(static_cast<bool>(lease_a));
    EXPECT_TRUE(usb_stream_tunnel::test_support::stream_ports_active());

    usb_stream_tunnel::stream_ports_lease moved_ctor {std::move(lease_a)};
    EXPECT_FALSE(static_cast<bool>(lease_a));
    EXPECT_TRUE(static_cast<bool>(moved_ctor));
    EXPECT_TRUE(usb_stream_tunnel::test_support::stream_ports_active());

    // Move-assign active -> inactive transfers ownership.
    usb_stream_tunnel::stream_ports_lease target;
    target = std::move(moved_ctor);
    EXPECT_FALSE(static_cast<bool>(moved_ctor));
    EXPECT_TRUE(static_cast<bool>(target));
    EXPECT_TRUE(usb_stream_tunnel::test_support::stream_ports_active());

    // Self-move-assignment preserves ownership.
    auto &self_ref = target;
    target = std::move(self_ref);
    EXPECT_TRUE(static_cast<bool>(target));
    EXPECT_TRUE(usb_stream_tunnel::test_support::stream_ports_active());

    // Move-assign active -> active releases the overwritten lease (net refcount drops from 2 to 1).
    auto lease_b = usb_stream_tunnel::acquire_stream_ports();
    EXPECT_TRUE(static_cast<bool>(lease_b));
    target = std::move(lease_b);
    EXPECT_FALSE(static_cast<bool>(lease_b));
    EXPECT_TRUE(static_cast<bool>(target));
    EXPECT_TRUE(usb_stream_tunnel::test_support::stream_ports_active());

    // Move-assign inactive -> active releases the target lease (refcount drops from 1 to 0).
    target = usb_stream_tunnel::stream_ports_lease {};
    EXPECT_FALSE(static_cast<bool>(target));
    EXPECT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());

    // Resetting an already-released lease is a safe no-op.
    target.reset();
    EXPECT_FALSE(usb_stream_tunnel::test_support::stream_ports_active());
  }
}  // namespace

#endif
