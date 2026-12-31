/**
 * @file src/rtsp.cpp
 * @brief Definitions for RTSP streaming.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

#include "compat/moonlight.h"

extern "C" {
#include <moonlight-common-c/src/Rtsp.h>
}

// standard includes
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

// lib includes
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio.hpp>
#include <boost/bind.hpp>
#include <openssl/rand.h>

// local includes
#include "config.h"
#include "display_device.h"
#include "globals.h"
#include "input.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "rtsp.h"
#include "stream.h"
#include "sync.h"
#include "video.h"

namespace asio = boost::asio;

using asio::ip::tcp;
using asio::ip::udp;

using namespace std::literals;

namespace rtsp_stream {
  std::string describe_video_codecs(uint32_t codec_modes) {
    std::string result;
    if (codec_modes & SCM_MASK_HEVC) {
      result += "sprop-parameter-sets=AAAAAU\r\n";
    }
    if (codec_modes & SCM_MASK_AV1) {
      result += "a=rtpmap:98 AV1/90000\r\n";
    }
    if (codec_modes & SCM_MPEG2) {
      result += "a=rtpmap:98 MPV/90000\r\n";
    }
    if (codec_modes & SCM_H263P) {
      result += "a=rtpmap:98 H263-1998/90000\r\n";
    }
    return result;
  }

  /**
   * @brief Release msg resources.
   *
   * @param msg Raw RTSP message buffer being parsed or encrypted.
   */
  void free_msg(PRTSP_MESSAGE msg) {
    freeMessage(msg);

    delete msg;
  }

  class rtsp_server_t;

  /**
   * @brief Owning pointer for an RTSP message allocated by moonlight-common-c.
   */
  using msg_t = util::safe_ptr<RTSP_MESSAGE, &free_msg>;
  /**
   * @brief RTSP command handler signature used by the server dispatch table.
   */
  using cmd_func_t = std::function<void(rtsp_server_t *server, tcp::socket &, launch_session_t &, msg_t &&)>;

  /**
   * @brief Write msg details to the log.
   *
   * @param msg Raw RTSP message buffer being parsed or encrypted.
   */
  void print_msg(PRTSP_MESSAGE msg);
  /**
   * @brief Send the RTSP response used for unsupported commands.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_not_found(tcp::socket &sock, launch_session_t &, msg_t &&req);
  /**
   * @brief Send the protocol response for the current request.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param options Request options or socket options to apply.
   * @param statuscode RTSP status code to send in the response.
   * @param status_msg Status msg.
   * @param seqn RTSP CSeq value associated with the request.
   * @param payload Optional payload body to include in the response.
   */
  void respond(tcp::socket &sock, launch_session_t &session, POPTION_ITEM options, int statuscode, const char *status_msg, int seqn, const std::string_view &payload);

  constexpr std::size_t max_request_size = 16 * 1024;  ///< Wire limit including any encrypted RTSP header.

  using stream::video_setup_t;

  /**
   * @brief Negotiation state owned by the launch across individual RTSP connections.
   */
  struct setup_state_t {
    bool audio {};  ///< Audio SETUP returned the session identifier.
    bool legacy {};  ///< Video was negotiated without stream selection.
    bool extended {};  ///< A video request explicitly entered multi-video negotiation.
    bool control {};  ///< Control SETUP completed.
    bool committed {};  ///< Runtime workers now own the reservations.
    bool failed {};  ///< A failed extension handshake cannot fall back to legacy ANNOUNCE.
    std::vector<std::shared_ptr<video_setup_t>> videos;  ///< Contiguous stream registrations.
  };

  /**
   * @brief Roll back just this launch, even when a pending TCP read retains the launch object.
   * @param session Pending RTSP launch.
   */
  static void abort_setup(launch_session_t &session) {
    if (session.setup && session.setup->extended && !session.setup->committed) {
      session.setup->videos.clear();
      session.setup->failed = true;
    }
  }

  /**
   * @brief Determine the complete RTSP request length before reading the remaining SDP.
   * @param message Header and any body bytes already received.
   * @param limit Maximum plaintext size after accounting for framing.
   * @return Total plaintext length, or no value for invalid or conflicting lengths.
   */
  static std::optional<std::size_t> request_size(std::string_view message, std::size_t limit) {
    const auto separator = message.find("\r\n\r\n"sv);
    if (separator == std::string_view::npos || separator + 4 > limit) {
      return std::nullopt;
    }
    const auto header_size = separator + 4;
    auto headers = message.substr(0, separator + 2);
    const auto trim = [](std::string_view value) {
      const auto first = value.find_first_not_of(" \t"sv);
      return first == std::string_view::npos ? ""sv : value.substr(first, value.find_last_not_of(" \t"sv) - first + 1);
    };
    std::optional<std::size_t> body_size;
    bool version_seen = false;
    bool monitor_seen = false;
    bool session_seen = false;
    // The common RTSP parser merges duplicate options, so check Content-Length before parsing.
    while (!headers.empty()) {
      const auto eol = headers.find("\r\n"sv);
      const auto line = headers.substr(0, eol);
      headers.remove_prefix(eol + 2);
      const auto colon = line.find(':');
      if (colon == std::string_view::npos) {
        continue;
      }
      const auto name = trim(line.substr(0, colon));
      if ((boost::iequals(name, "X-ML-MultiVideo"sv) && std::exchange(version_seen, true)) || (boost::iequals(name, "X-ML-Monitor-Id"sv) && std::exchange(monitor_seen, true)) || (boost::iequals(name, "Session"sv) && std::exchange(session_seen, true))) {
        return std::nullopt;
      }
      if (!boost::iequals(name, "Content-Length"sv)) {
        continue;
      }
      const auto value = trim(line.substr(colon + 1));
      if (body_size || value.empty()) {
        return std::nullopt;
      }
      const auto end = value.data() + value.size();
      std::size_t size = 0;
      const auto [ptr, ec] = std::from_chars(value.data(), end, size);
      if (ec != std::errc {} || ptr != end || size > limit - header_size) {
        return std::nullopt;
      }
      body_size = size;
    }
    return header_size + body_size.value_or(0);
  }

  /**
   * @brief RTSP client socket state and receive buffer parser.
   */
  class socket_t: public std::enable_shared_from_this<socket_t> {
  public:
    /**
     * @brief Construct an RTSP socket wrapper around an accepted TCP connection.
     *
     * @param io_context Io context.
     * @param handle_data_fn Handle data.
     */
    socket_t(boost::asio::io_context &io_context, std::function<void(tcp::socket &sock, launch_session_t &, msg_t &&)> &&handle_data_fn):
        handle_data_fn {std::move(handle_data_fn)},
        sock {io_context} {
    }

    /**
     * @brief Queue an asynchronous read to begin the next message.
     */
    void read() {
      if (session->rtsp_cipher) {
        msg_buf.resize(sizeof(encrypted_rtsp_header_t));
        asio::async_read(sock, asio::buffer(msg_buf), boost::bind(&socket_t::handle_read_encrypted_header, shared_from_this(), asio::placeholders::error, asio::placeholders::bytes_transferred));
      } else {
        // The delimiter can be split across TCP segments.
        asio::async_read_until(sock, asio::dynamic_buffer(msg_buf, max_request_size), "\r\n\r\n", [self = shared_from_this()](const boost::system::error_code &ec, std::size_t) {
          self->read_plaintext_payload(ec);
        });
      }
    }

    /**
     * @brief Read the encrypted RTSP header before receiving the encrypted payload.
     * @param socket The socket the message was received on.
     * @param ec The error code of the read operation.
     * @param bytes The number of bytes read.
     */
    static void handle_read_encrypted_header(std::shared_ptr<socket_t> &socket, const boost::system::error_code &ec, std::size_t bytes) {
      BOOST_LOG(debug) << "handle_read_encrypted_header(): Handle read of size: "sv << bytes << " bytes"sv;

      auto sock_close = util::fail_guard([&socket]() {
        boost::system::error_code ec;
        socket->sock.close(ec);

        if (ec) {
          BOOST_LOG(error) << "RTSP: handle_read_encrypted_header(): Couldn't close tcp socket: "sv << ec.message();
        }
      });

      if (ec || bytes < sizeof(encrypted_rtsp_header_t)) {
        BOOST_LOG(error) << "RTSP: handle_read_encrypted_header(): Couldn't read from tcp socket: "sv << ec.message();

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      const auto *header = reinterpret_cast<const encrypted_rtsp_header_t *>(socket->msg_buf.data());
      const auto payload_length = header->payload_length();
      if (!header->is_encrypted() || !payload_length || payload_length > max_request_size - sizeof(*header)) {
        BOOST_LOG(error) << "Invalid encrypted RTSP request header or length: "sv << payload_length;
        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      sock_close.disable();
      socket->msg_buf.resize(bytes + payload_length);
      asio::async_read(socket->sock, asio::buffer(socket->msg_buf.data() + bytes, payload_length), boost::bind(&socket_t::handle_read_encrypted_message, socket->shared_from_this(), asio::placeholders::error, asio::placeholders::bytes_transferred));
    }

    /**
     * @brief Read and decrypt the encrypted RTSP payload.
     * @param socket The socket the message was received on.
     * @param ec The error code of the read operation.
     * @param bytes The number of bytes read.
     */
    static void handle_read_encrypted_message(std::shared_ptr<socket_t> &socket, const boost::system::error_code &ec, std::size_t bytes) {
      BOOST_LOG(debug) << "handle_read_encrypted(): Handle read of size: "sv << bytes << " bytes"sv;

      auto sock_close = util::fail_guard([&socket]() {
        boost::system::error_code ec;
        socket->sock.close(ec);

        if (ec) {
          BOOST_LOG(error) << "RTSP: handle_read_encrypted_message(): Couldn't close tcp socket: "sv << ec.message();
        }
      });

      const auto *header = reinterpret_cast<const encrypted_rtsp_header_t *>(socket->msg_buf.data());
      auto payload_length = header->payload_length();
      auto seq = util::endian::big<std::uint32_t>(header->sequenceNumber);

      if (ec || bytes < payload_length) {
        BOOST_LOG(error) << "RTSP: handle_read_encrypted(): Couldn't read from tcp socket: "sv << ec.message();

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
      // Section 8.2.1. The sequence number is our "invocation" field and the 'RC' in the
      // high bytes is the "fixed" field. Because each client provides their own unique
      // key, our values in the fixed field need only uniquely identify each independent
      // use of the client's key with AES-GCM in our code.
      //
      // The sequence number is 32 bits long which allows for 2^32 RTSP messages to be
      // received from each client before the IV repeats.
      crypto::aes_t iv(12);
      std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
      iv[10] = 'C';  // Client originated
      iv[11] = 'R';  // RTSP

      std::vector<uint8_t> plaintext;
      if (socket->session->rtsp_cipher->decrypt(std::string_view {(const char *) header->tag.data(), sizeof(header->tag) + bytes}, plaintext, &iv)) {
        BOOST_LOG(error) << "Failed to verify RTSP message tag"sv;

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      auto *data = reinterpret_cast<char *>(plaintext.data());
      if (request_size({data, plaintext.size()}, max_request_size - sizeof(*header)) != plaintext.size()) {
        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      sock_close.disable();
      socket->handle_data(data, plaintext.size());
    }

    /**
     * @brief Reject incomplete or oversized requests and close the one-request connection.
     */
    void bad_request() {
      respond(sock, *session, nullptr, 400, "BAD REQUEST", 0, {});
      boost::system::error_code ec;
      sock.close(ec);
    }

    /**
     * @brief Read only the bytes still missing after the plaintext header.
     * @param ec Header read completion status.
     */
    void read_plaintext_payload(const boost::system::error_code &ec) {
      if (ec) {
        if (ec == asio::error::not_found) {
          bad_request();
        }
        return;
      }

      const auto size = request_size(msg_buf, max_request_size);
      const auto received = msg_buf.size();
      if (!size || received > *size) {
        bad_request();
        return;
      }
      if (received == *size) {
        handle_data(msg_buf.data(), received);
        return;
      }

      msg_buf.resize(*size);
      asio::async_read(sock, asio::buffer(msg_buf.data() + received, *size - received), [self = shared_from_this()](const boost::system::error_code &error, std::size_t) {
        if (error) {
          self->bad_request();
          return;
        }
        self->handle_data(self->msg_buf.data(), self->msg_buf.size());
      });
    }

    /**
     * @brief Parse and dispatch one complete RTSP request.
     * @param data Plaintext message buffer.
     * @param size Valid bytes including the header and SDP body.
     */
    void handle_data(char *data, std::size_t size) {
      msg_t req {new msg_t::element_type {}};
      if (parseRtspMessage(req.get(), data, static_cast<int>(size)) || req->type != TYPE_REQUEST) {
        bad_request();
        return;
      }

      print_msg(req.get());
      handle_data_fn(sock, *session, std::move(req));
    }

    std::function<void(tcp::socket &sock, launch_session_t &, msg_t &&)> handle_data_fn;  ///< Command dispatcher installed by the RTSP server.
    tcp::socket sock;  ///< TCP socket connected to the RTSP client.
    std::string msg_buf;  ///< Header and body of one bounded RTSP request.
    std::shared_ptr<launch_session_t> session;  ///< Launch session claimed by this RTSP socket.
  };

  /**
   * @brief RTSP listener that matches incoming clients to pending launch sessions.
   */
  class rtsp_server_t {
  public:
    ~rtsp_server_t() {
      clear();
    }

    /**
     * @brief Bind the underlying socket or graphics resource to its target.
     *
     * @param af Address family used for socket creation or binding.
     * @param port TCP or UDP port number.
     * @param ec Error code returned by the asynchronous operation.
     * @return Network operation status.
     */
    int bind(net::af_e af, std::uint16_t port, boost::system::error_code &ec) {
      af = net::get_effective_address_family(af);
      acceptor.open(af == net::IPV4 ? tcp::v4() : tcp::v6(), ec);
      if (ec) {
        return -1;
      }

      acceptor.set_option(boost::asio::socket_base::reuse_address {true});

      auto bind_addr_str = net::get_bind_address(af);
      const auto bind_addr = boost::asio::ip::make_address(bind_addr_str, ec);
      if (ec) {
        BOOST_LOG(error) << "Invalid bind address: "sv << bind_addr_str << " - " << ec.message();
        return -1;
      }

      acceptor.bind(tcp::endpoint(bind_addr, port), ec);
      if (ec) {
        return -1;
      }

      acceptor.listen(4096, ec);
      if (ec) {
        return -1;
      }

      accept_next();
      return 0;
    }

    /**
     * @brief Dispatch a parsed RTSP request to its handler.
     *
     * @param sock Socket used to read or write the protocol message.
     * @param session Active streaming or pairing session for the request.
     * @param req Parsed RTSP request being handled.
     */
    void handle_msg(tcp::socket &sock, launch_session_t &session, msg_t &&req) {
      if (session.monitors && launch_event.view(0s).get() != &session && "SETUP"sv == req->message.request.command) {
        respond(sock, session, nullptr, 455, "Method Not Valid in This State", req->sequenceNumber, {});
      } else if (auto func = _map_cmd_cb.find(req->message.request.command); func != std::end(_map_cmd_cb)) {
        func->second(this, sock, session, std::move(req));
      } else {
        cmd_not_found(sock, session, std::move(req));
      }

      boost::system::error_code ec;
      sock.shutdown(boost::asio::socket_base::shutdown_type::shutdown_both, ec);
    }

    /**
     * @brief Accept a pending connection and arm the server for the next client.
     *
     * @param ec Error code returned by the asynchronous operation.
     */
    void handle_accept(const boost::system::error_code &ec) {
      if (ec == asio::error::operation_aborted || io_context.stopped()) {
        return;
      }
      if (ec) {
        // Keep the event loop alive without spinning on persistent errors or stopping active streams.
        next_socket.reset();
        BOOST_LOG(warning) << "RTSP accept failed ("sv << ec.message() << "), retrying in "sv << retry_delay.count() << " ms"sv;
        retry_timer.expires_after(retry_delay);
        retry_delay = std::min(retry_delay * 2, 2000ms);
        retry_timer.async_wait([this](const boost::system::error_code &timer_error) {
          if (!timer_error && !io_context.stopped()) {
            accept_next();
          }
        });
        return;
      }

      retry_delay = initial_retry_delay;
      auto socket = std::move(next_socket);

      auto launch_session {launch_event.view(0s)};
      if (launch_session) {
        // Associate the current RTSP session with this socket and start reading
        socket->session = launch_session;
        socket->read();
      } else {
        // This can happen due to normal things like port scanning, so let's not make these visible by default
        BOOST_LOG(debug) << "No pending session for incoming RTSP connection"sv;

        // If there is no session pending, close the connection immediately
        boost::system::error_code close_error;
        socket->sock.close(close_error);
      }

      accept_next();
    }

    /**
     * @brief Arm the next RTSP accept with a fresh client socket.
     */
    void accept_next() {
      next_socket = std::make_shared<socket_t>(io_context, [this](tcp::socket &sock, launch_session_t &session, msg_t &&msg) {
        handle_msg(sock, session, std::move(msg));
      });
      acceptor.async_accept(next_socket->sock, [this](const auto &ec) {
        handle_accept(ec);
      });
    }

    /**
     * @brief Register or visit handlers stored in the map.
     *
     * @param type Protocol, message, or resource type selector.
     * @param cb Callback invoked for each matching message or session.
     */
    void map(const std::string_view &type, cmd_func_t cb) {
      _map_cmd_cb.try_emplace(type, std::move(cb));
    }

    /**
     * @brief Launch a new streaming session.
     * @note If the client does not begin streaming within the ping_timeout,
     *       the session will be discarded.
     * @param launch_session Streaming session information.
     */
    void session_raise(std::shared_ptr<launch_session_t> launch_session) {
      std::lock_guard lock {launch_mutex};
      // If a launch event is still pending, don't overwrite it.
      if (launch_event.view(0s)) {
        return;
      }

      // Raise the new launch session to prepare for the RTSP handshake
      const std::weak_ptr<launch_session_t> pending = launch_session;
      launch_event.raise(std::move(launch_session));

      // Arm the timer to expire this launch session if the client times out
      raised_timer.expires_after(config::stream.ping_timeout);
      raised_timer.async_wait([this, pending](const boost::system::error_code &ec) {
        std::lock_guard lock {launch_mutex};
        // A completed timer may already be queued when a new launch replaces the old one.
        if (!ec && pending.lock() == launch_event.view(0s)) {
          auto discarded = launch_event.pop(0s);
          if (discarded) {
            abort_setup(*discarded);
            BOOST_LOG(debug) << "Event timeout: "sv << discarded->unique_id;
          }
        }
      });
    }

    /**
     * @brief Clear state for the oldest launch session.
     * @param launch_session_id The ID of the session to clear.
     */
    void session_clear(uint32_t launch_session_id) {
      std::lock_guard lock {launch_mutex};
      // We currently only support a single pending RTSP session,
      // so the ID should always match the one for that session.
      auto launch_session = launch_event.view(0s);
      if (launch_session) {
        if (launch_session->id != launch_session_id) {
          BOOST_LOG(error) << "Attempted to clear unexpected session: "sv << launch_session_id << " vs "sv << launch_session->id;
        } else {
          raised_timer.cancel();
          launch_event.pop();
          // The control worker clears the launch. Only the RTSP thread mutates SETUP state.
          asio::post(io_context, [launch_session] {
            abort_setup(*launch_session);
          });
        }
      }
    }

    /**
     * @brief Get the number of active sessions.
     * @return Count of active sessions.
     */
    int session_count() {
      auto lg = _session_slots.lock();
      return (int) _session_slots->size();
    }

    safe::event_t<std::shared_ptr<launch_session_t>> launch_event;  ///< Launch event.

    /**
     * @brief Clear launch sessions.
     * @param all If true, clear all sessions. Otherwise, only clear timed out and stopped sessions.
     * @examples
     * clear(false);
     * @examples_end
     */
    void clear(bool all = true) {
      auto lg = _session_slots.lock();

      for (auto i = _session_slots->begin(); i != _session_slots->end();) {
        auto &slot = *(*i);
        if (all || stream::session::state(slot) == stream::session::state_e::STOPPING) {
          stream::session::stop(slot);
          stream::session::join(slot);

          i = _session_slots->erase(i);
        } else {
          i++;
        }
      }
    }

    /**
     * @brief Clear by cert state.
     *
     * @param cert Certificate data or object used by the operation.
     */
    void clear_by_cert(std::string_view cert) {
      auto lg = _session_slots.lock();
      for (auto i = _session_slots->begin(); i != _session_slots->end();) {
        auto &slot = *(*i);
        if (stream::session::client_cert(slot) == cert) {
          stream::session::stop(slot);
          stream::session::join(slot);
          i = _session_slots->erase(i);
        } else {
          i++;
        }
      }
    }

    /**
     * @brief Publish only initialized workers so cancellation cannot join unstarted threads.
     */
    bool start_session(const std::shared_ptr<stream::session_t> &session, const std::string &address) {
      auto lg = _session_slots.lock();
      if (stream::session::start(*session, address)) {
        return false;
      }
      _session_slots->emplace(session);
      BOOST_LOG(info) << "New streaming session started [active sessions: "sv << _session_slots->size() << ']';
      return true;
    }

    /**
     * @brief Runs an iteration of the RTSP server loop
     */
    void iterate() {
      // If we have a session, we will return to the server loop every
      // 500ms to allow session cleanup to happen.
      if (session_count() > 0) {
        io_context.run_one_for(500ms);
      } else {
        io_context.run_one();
      }
    }

    /**
     * @brief Wake the RTSP handler so it can release the listener on its own thread.
     */
    void stop() {
      io_context.stop();
    }

    /**
     * @brief Close the listener on the handler thread to avoid racing a retry.
     */
    void close() {
      retry_timer.cancel();
      {
        std::lock_guard lock {launch_mutex};
        raised_timer.cancel();
        if (auto discarded = launch_event.pop(0s)) {
          abort_setup(*discarded);
        }
      }
      acceptor.close();
      clear();
    }

  private:
#ifdef SUNSHINE_TESTS
    friend void test_accept_error(const boost::system::error_code &, void (*)(asio::io_context &, tcp::endpoint));
    friend bool test_shutdown_during_retry();
#endif
    std::unordered_map<std::string_view, cmd_func_t> _map_cmd_cb;

    sync_util::sync_t<std::set<std::shared_ptr<stream::session_t>>> _session_slots;

    boost::asio::io_context io_context;
    tcp::acceptor acceptor {io_context};
    static constexpr auto initial_retry_delay = 100ms;  ///< First retry after an accept error.
    std::chrono::milliseconds retry_delay {initial_retry_delay};  ///< Backoff reset by a successful accept.
    asio::steady_timer retry_timer {io_context};  ///< Independent of the launch timeout.
    std::mutex launch_mutex;  ///< Serializes replacing the pending launch and its timer.
    boost::asio::steady_timer raised_timer {io_context};

    std::shared_ptr<socket_t> next_socket;
  };

  rtsp_server_t server {};  ///< Singleton RTSP server used by GameStream launch sessions.

#ifdef SUNSHINE_TESTS
  /**
   * @brief Expire a retained pending launch via the production timeout handler.
   * @param launch Launch kept alive by the test client.
   */
  void test_expire_setup(const std::shared_ptr<launch_session_t> &launch) {
    rtsp_server_t listener;
    const auto timeout = config::stream.ping_timeout;
    config::stream.ping_timeout = 0ms;
    listener.session_raise(launch);
    config::stream.ping_timeout = timeout;
    listener.iterate();
  }

  /**
   * @brief Run the production request reader on a connected test socket.
   * @param io Event loop used for the connection.
   * @param peer Server end of a loopback connection.
   * @param session Test launch session with the negotiated encryption settings.
   * @param handler Callback for a successfully parsed request.
   */
  void test_read_request(asio::io_context &io, tcp::socket peer, std::shared_ptr<launch_session_t> session, std::function<void(tcp::socket &, launch_session_t &, msg_t &&)> handler) {
    auto socket = std::make_shared<socket_t>(io, std::move(handler));
    socket->sock = std::move(peer);
    socket->session = std::move(session);
    socket->read();
  }

  /**
   * @brief Inject a failed accept on a loopback listener without touching the global server.
   * @param ec Error to deliver instead of the initial accept completion.
   * @param probe Check the resulting listener using its event loop and endpoint.
   */
  void test_accept_error(const boost::system::error_code &ec, void (*probe)(asio::io_context &, tcp::endpoint)) {
    rtsp_server_t listener;
    listener.acceptor.open(tcp::v4());
    listener.acceptor.bind({asio::ip::address_v4::loopback(), 0});
    listener.acceptor.listen();
    listener.handle_accept(ec);
    probe(listener.io_context, listener.acceptor.local_endpoint());
  }

  /**
   * @brief Stop the listener while an accept retry is pending.
   * @return True if the handler closes the listener and the cancelled wait cannot rearm it.
   */
  bool test_shutdown_during_retry() {
    rtsp_server_t listener;
    listener.acceptor.open(tcp::v4());
    listener.handle_accept(asio::error::invalid_argument);
    listener.stop();
    if (!listener.io_context.stopped() || !listener.acceptor.is_open()) {
      return false;
    }

    listener.close();
    // Drain the cancelled wait so a retry that incorrectly rearms the listener is observable.
    listener.io_context.restart();
    return !listener.acceptor.is_open() && listener.io_context.run_one_for(1s) == 1 && !listener.next_socket;
  }
#endif

  /**
   * @brief Queue a launch session until the RTSP client connects.
   */
  void launch_session_raise(std::shared_ptr<launch_session_t> launch_session) {
    server.session_raise(std::move(launch_session));
  }

  void launch_session_clear(uint32_t launch_session_id) {
    server.session_clear(launch_session_id);
  }

  int session_count() {
    // Ensure session_count is up-to-date
    server.clear(false);

    return server.session_count();
  }

  void terminate_sessions() {
    server.clear(true);
    input::terminate_gamepads();
  }

  /**
   * @brief Terminate active sessions associated with a client certificate.
   */
  void terminate_sessions_by_cert(std::string_view cert) {
    server.clear_by_cert(cert);
    input::terminate_gamepads(cert);
  }

  /**
   * @brief Send the serialized response over the active socket.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param sv String view containing the text to inspect.
   * @return Network operation status.
   */
  int send(tcp::socket &sock, const std::string_view &sv) {
    std::size_t bytes_send = 0;

    while (bytes_send != sv.size()) {
      boost::system::error_code ec;
      bytes_send += sock.send(boost::asio::buffer(sv.substr(bytes_send)), 0, ec);

      if (ec) {
        BOOST_LOG(error) << "RTSP: Couldn't send data over tcp socket: "sv << ec.message();
        return -1;
      }
    }

    return 0;
  }

  /**
   * @brief Send the protocol response for the current request.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param resp RTSP response string to send to the client.
   */
  void respond(tcp::socket &sock, launch_session_t &session, msg_t &resp) {
    auto [payload, original_payload_length] = std::make_pair(resp->payload, resp->payloadLength);

    // Restore response message for proper destruction
    auto lg = util::fail_guard([&resp, &payload, &original_payload_length]() {
      resp->payload = payload;
      resp->payloadLength = original_payload_length;
    });

    resp->payload = nullptr;
    resp->payloadLength = 0;

    int serialized_len;
    util::c_ptr<char> raw_resp {serializeRtspMessage(resp.get(), &serialized_len)};
    BOOST_LOG(debug)
      << "---Begin Response---"sv << std::endl
      << std::string_view {raw_resp.get(), (std::size_t) serialized_len} << std::endl
      << std::string_view {payload, (std::size_t) original_payload_length} << std::endl
      << "---End Response---"sv << std::endl;

    // Encrypt the RTSP message if encryption is enabled
    if (session.rtsp_cipher) {
      // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
      // Section 8.2.1. The sequence number is our "invocation" field and the 'RH' in the
      // high bytes is the "fixed" field. Because each client provides their own unique
      // key, our values in the fixed field need only uniquely identify each independent
      // use of the client's key with AES-GCM in our code.
      //
      // The sequence number is 32 bits long which allows for 2^32 RTSP messages to be
      // sent to each client before the IV repeats.
      crypto::aes_t iv(12);
      session.rtsp_iv_counter++;
      std::copy_n((uint8_t *) &session.rtsp_iv_counter, sizeof(session.rtsp_iv_counter), std::begin(iv));
      iv[10] = 'H';  // Host originated
      iv[11] = 'R';  // RTSP

      // Allocate the message with an empty header and reserved space for the payload
      auto message_length = serialized_len + original_payload_length;
      std::vector<uint8_t> message(sizeof(encrypted_rtsp_header_t));
      message.reserve(message.size() + message_length);

      // Copy the complete plaintext into the message
      std::copy_n(raw_resp.get(), serialized_len, std::back_inserter(message));
      std::copy_n(payload, original_payload_length, std::back_inserter(message));

      // Initialize the message header
      auto header = (encrypted_rtsp_header_t *) message.data();
      header->typeAndLength = util::endian::big<std::uint32_t>(encrypted_rtsp_header_t::ENCRYPTED_MESSAGE_TYPE_BIT + message_length);
      header->sequenceNumber = util::endian::big<std::uint32_t>(session.rtsp_iv_counter);

      // Encrypt the RTSP message in place
      session.rtsp_cipher->encrypt(std::string_view {(const char *) header->payload(), (std::size_t) message_length}, header->tag.data(), &iv);

      // Send the full encrypted message
      if (send(sock, std::string_view {(char *) message.data(), message.size()})) {
        abort_setup(session);
      }
    } else {
      std::string_view tmp_resp {raw_resp.get(), (size_t) serialized_len};

      // Send the plaintext RTSP message header
      if (send(sock, tmp_resp)) {
        abort_setup(session);
        return;
      }

      // Send the plaintext RTSP message payload (if present)
      if (send(sock, std::string_view {payload, (std::size_t) original_payload_length})) {
        abort_setup(session);
      }
    }
  }

  /**
   * @brief Send the protocol response for the current request.
   */
  void respond(tcp::socket &sock, launch_session_t &session, POPTION_ITEM options, int statuscode, const char *status_msg, int seqn, const std::string_view &payload) {
    if (statuscode >= 400) {
      abort_setup(session);
    }
    msg_t resp {new msg_t::element_type};
    createRtspResponse(resp.get(), nullptr, 0, const_cast<char *>("RTSP/1.0"), statuscode, const_cast<char *>(status_msg), seqn, options, const_cast<char *>(payload.data()), (int) payload.size());

    respond(sock, session, resp);
  }

  /**
   * @brief Handle an unsupported RTSP command.
   */
  void cmd_not_found(tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    respond(sock, session, nullptr, 404, "NOT FOUND", req->sequenceNumber, {});
  }

  /**
   * @brief Handle RTSP OPTIONS requests.
   * @details The common command signature supplies a server pointer that this handler does not need.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_option(rtsp_server_t *, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    option.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = const_cast<char *>(seqn_str.c_str());

    respond(sock, session, &option, 200, "OK", req->sequenceNumber, {});
  }

  /**
   * @brief Handle RTSP DESCRIBE requests.
   * @details The common command signature supplies a server pointer that this handler does not need.
   *
   * @param sock Client socket.
   * @param session Launch session.
   * @param req RTSP request message.
   */
  void cmd_describe(rtsp_server_t *, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    option.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = const_cast<char *>(seqn_str.c_str());

    std::stringstream ss;

    // Freeze monitor numbering across all the connections in this launch.
    if (config::sunshine.monitor_count > 1 && !session.monitors) {
      const auto catalog = display_device::output_catalog();
      session.monitors = std::make_shared<display_device::monitor_layout_t>(catalog.layout(config::video, config::sunshine.monitor_count));
      session.setup = std::make_shared<setup_state_t>();
    }
    if (session.monitors) {
      ss << "a=x-ss-multivideo.version:1\n"
         << "a=x-ss-multivideo.monitorMask:" << session.monitors->mask << '\n';
    }

    ss << "a=x-ss-general.featureFlags:" << (platf::get_capabilities() | platf::platform_caps::controller_model) << std::endl;

    // Always request new control stream encryption if the client supports it
    uint32_t encryption_flags_supported = SS_ENC_CONTROL_V2 | SS_ENC_AUDIO;
    uint32_t encryption_flags_requested = SS_ENC_CONTROL_V2;

    // Determine the encryption desired for this remote endpoint
    if (auto encryption_mode = net::encryption_mode_for_address(sock.remote_endpoint().address()); encryption_mode != config::ENCRYPTION_MODE_NEVER) {
      // Advertise support for video encryption if it's not disabled
      encryption_flags_supported |= SS_ENC_VIDEO;

      // If it's mandatory, also request it to enable use if the client
      // didn't explicitly opt in, but it otherwise has support.
      if (encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
        encryption_flags_requested |= SS_ENC_VIDEO | SS_ENC_AUDIO;
      }
    }

    // Report supported and required encryption flags
    ss << "a=x-ss-general.encryptionSupported:" << encryption_flags_supported << std::endl;
    ss << "a=x-ss-general.encryptionRequested:" << encryption_flags_requested << std::endl;

    if (video::last_encoder_probe_supported_ref_frames_invalidation) {
      ss << "a=x-nv-video[0].refPicInvalidation:1"sv << std::endl;
    }

    ss << describe_video_codecs(nvhttp::get_codec_mode_flags());

    if (!session.surround_params.empty()) {
      // If we have our own surround parameters, advertise them twice first
      ss << "a=fmtp:97 surround-params="sv << session.surround_params << std::endl;
      ss << "a=fmtp:97 surround-params="sv << session.surround_params << std::endl;
    }

    for (int x = 0; x < audio::MAX_STREAM_CONFIG; ++x) {
      auto &stream_config = audio::stream_configs[x];
      std::array<std::uint8_t, platf::speaker::MAX_SPEAKERS> mapping;

      auto mapping_p = stream_config.mapping;

      /**
       * GFE advertises incorrect mapping for normal quality configurations,
       * as a result, Moonlight rotates all channels from index '3' to the right
       * To work around this, rotate channels to the left from index '3'
       */
      if (x == audio::SURROUND51 || x == audio::SURROUND71) {
        std::copy_n(mapping_p, stream_config.channelCount, mapping.begin());
        std::rotate(mapping.begin() + 3, mapping.begin() + 4, mapping.begin() + stream_config.channelCount);

        mapping_p = mapping.data();
      }

      ss << "a=fmtp:97 surround-params="sv << stream_config.channelCount << stream_config.streams << stream_config.coupledStreams;

      std::for_each_n(mapping_p, stream_config.channelCount, [&ss](std::uint8_t digit) {
        ss << (char) (digit + '0');
      });

      ss << std::endl;
    }

    respond(sock, session, &option, 200, "OK", req->sequenceNumber, ss.str());
  }

  /**
   * @brief Parse an unsigned decimal index without accepting suffixes or signs.
   * @param text Entire field to parse.
   * @return Index or an empty value for malformed or overflowing input.
   */
  static std::optional<int> video_index(std::string_view text) {
    if (text.empty() || text.front() < '0' || text.front() > '9') {
      return std::nullopt;
    }
    int value {};
    const auto end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc {} || ptr != end) {
      return std::nullopt;
    }
    return value;
  }

  /**
   * @brief Reserve a listener and an independent PING identity on the RTSP dispatcher thread.
   * @param session Launch retaining the reservation until submission or rollback.
   * @param index Stream position in the selected list.
   * @param monitor Frozen display number.
   * @return RTSP status for the reservation.
   */
  static int reserve_video(launch_session_t &session, int index, int monitor) {
    auto &videos = session.setup->videos;
    if (index < videos.size()) {
      return videos[index]->monitor == monitor ? 200 : 455;
    }
    if (index != videos.size() || session.setup->control || std::ranges::any_of(videos, [monitor](const auto &video) {
          return video->monitor == monitor;
        })) {
      return 455;
    }
    if (!(session.monitors->mask & (1u << monitor))) {
      return 404;
    }
    auto listener = stream::acquire_video_listener(index);
    if (!listener) {
      return 500;
    }
    // Only the dispatcher creates registrations. Weak references never keep a socket bound.
    static std::vector<std::weak_ptr<video_setup_t>> active;
    std::erase_if(active, [](const auto &entry) {
      return entry.expired();
    });
    for (int attempt = 0; attempt < 8; ++attempt) {
      std::array<unsigned char, 8> bytes {};
      if (RAND_bytes(bytes.data(), bytes.size()) != 1) {
        return 500;
      }
      const std::string token = util::hex_vec(bytes);
      if (token == session.av_ping_payload || std::ranges::any_of(active, [&token](const auto &entry) {
            const auto other = entry.lock();
            return other && other->token == token;
          })) {
        continue;
      }
      videos.push_back(std::make_shared<video_setup_t>(video_setup_t {monitor, std::move(listener), token}));
      active.emplace_back(videos.back());
      return 200;
    }
    return 500;
  }

  /**
   * @brief Handle RTSP SETUP requests and prepare transport state.
   *
   * @param rtsp_server RTSP server instance handling the request.
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_setup(rtsp_server_t *rtsp_server, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    std::array<OPTION_ITEM, 7> options {};

    auto &seqn = options[0];
    auto &session_option = options[1];
    auto &port_option = options[2];
    auto &payload_option = options[3];

    seqn.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    seqn.content = const_cast<char *>(seqn_str.c_str());

    const std::string_view target {req->message.request.target};
    const auto separator = target.find('=');
    if (separator == std::string_view::npos) {
      respond(sock, session, &seqn, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }
    const auto stream_id = target.substr(separator + 1);
    const auto type = stream_id.substr(0, stream_id.find('/'));

    std::optional<std::string_view> version;
    std::optional<std::string_view> monitor_id;
    std::string_view session_id;
    for (auto header = req->options; header; header = header->next) {
      if (boost::iequals(header->option, "X-ML-MultiVideo")) {
        version = header->content;
      } else if (boost::iequals(header->option, "X-ML-Monitor-Id")) {
        monitor_id = header->content;
      } else if (boost::iequals(header->option, "Session")) {
        session_id = header->content;
      }
    }
    auto reject = [&](int status) {
      const char *message = status == 500 ? "Internal Server Error" : status == 455 ? "Method Not Valid in This State" :
                                                                    status == 404   ? "Not Found" :
                                                                                      "Bad Request";
      respond(sock, session, &seqn, status, message, req->sequenceNumber, {});
    };
    auto *setup = session.setup.get();
    if (setup && setup->committed) {
      return reject(455);
    }
    const bool extended = version || monitor_id;
    if (extended && setup) {
      setup->extended = true;
    }
    if (extended && (!setup || !setup->audio || setup->legacy || setup->failed || type != "video"sv || session_id != "DEADBEEFCAFE"sv)) {
      return reject(455);
    }
    const bool pending = setup && !setup->videos.empty();
    std::string stream_text;
    std::string monitor_text;
    std::string *ping = &session.av_ping_payload;
    std::uint16_t port;
    if (type == "audio"sv) {
      if (pending) {
        return reject(455);
      }
      if (setup) {
        if (setup->failed) {
          *setup = {};
        }
        setup->audio = true;
      }
      port = net::map_port(stream::AUDIO_STREAM_PORT);
    } else if (extended) {
      constexpr auto prefix = "streamid=video/"sv;
      if (version != "1"sv || !monitor_id || !target.starts_with(prefix) || !target.ends_with("/0"sv) || target.size() <= prefix.size() + 2) {
        return reject(400);
      }
      const auto index = video_index(target.substr(prefix.size(), target.size() - prefix.size() - 2));
      const auto monitor = video_index(*monitor_id);
      if (!index || !monitor || *monitor >= session.monitors->device_ids.size() || *monitor >= net::MAX_VIDEO_STREAMS) {
        return reject(400);
      }
      const auto selected_port = net::map_port_video(*index);
      if (!selected_port) {
        return reject(400);
      }
      if (const auto status = reserve_video(session, *index, *monitor); status != 200) {
        return reject(status);
      }
      port = *selected_port;
      ping = &setup->videos[*index]->token;
      stream_text = std::to_string(*index);
      monitor_text = std::to_string(*monitor);
      payload_option.next = &options[4];
      options[4].option = const_cast<char *>("X-SS-MultiVideo");
      options[4].content = const_cast<char *>("1");
      options[4].next = &options[5];
      options[5].option = const_cast<char *>("X-SS-Stream-Id");
      options[5].content = stream_text.data();
      options[5].next = &options[6];
      options[6].option = const_cast<char *>("X-SS-Monitor-Id");
      options[6].content = monitor_text.data();
    } else if (type == "video"sv) {
      if (pending) {
        return reject(455);
      }
      if (setup) {
        setup->legacy = true;
      }
      if (stream_id != "video"sv && stream_id != "video/0/0"sv) {
        respond(sock, session, &seqn, 400, "BAD REQUEST", req->sequenceNumber, {});
        return;
      }
      const auto video_port = net::map_port_video(0);
      if (!video_port) {
        respond(sock, session, &seqn, 500, "Internal Server Error", req->sequenceNumber, {});
        return;
      }
      port = *video_port;
    } else if (type == "control"sv) {
      if (pending && session_id != "DEADBEEFCAFE"sv) {
        return reject(455);
      }
      if (setup) {
        setup->control = true;
      }
      port = net::map_port(stream::CONTROL_PORT);
    } else {
      cmd_not_found(sock, session, std::move(req));

      return;
    }

    seqn.next = &session_option;

    session_option.option = const_cast<char *>("Session");
    session_option.content = const_cast<char *>("DEADBEEFCAFE;timeout = 90");

    session_option.next = &port_option;

    // Moonlight merely requires 'server_port=<port>'
    auto port_value = std::format("server_port={}", static_cast<int>(port));

    port_option.option = const_cast<char *>("Transport");
    port_option.content = port_value.data();

    // Send identifiers that will be echoed in the other connections
    auto connect_data = std::to_string(session.control_connect_data);
    if (type == "control"sv) {
      payload_option.option = const_cast<char *>("X-SS-Connect-Data");
      payload_option.content = connect_data.data();
    } else {
      payload_option.option = const_cast<char *>("X-SS-Ping-Payload");
      payload_option.content = ping->data();
    }

    port_option.next = &payload_option;

    respond(sock, session, &seqn, 200, "OK", req->sequenceNumber, {});
  }

  using attributes_t = std::unordered_map<std::string_view, std::string_view>;

  /** @brief Check v1 attributes before the shared single-stream parser consumes them. */
  static bool valid_attributes(const attributes_t &args, size_t count) {
    if (!args.contains("x-ml-multivideo.version") || args.at("x-ml-multivideo.version") != "1" || !args.contains("x-ml-multivideo.streamCount") || video_index(args.at("x-ml-multivideo.streamCount")) != static_cast<int>(count)) {
      return false;
    }
    for (const auto &[key, value] : args) {
      if (value.size() > 10 || !video_index(value)) {
        return false;
      }
      if (!key.starts_with("x-nv-video["sv) && !key.starts_with("x-nv-vqos["sv) && !key.starts_with("x-ss-video["sv)) {
        continue;
      }
      const auto start = key.find('[') + 1;
      const auto end = key.find("]."sv, start);
      const auto index = video_index(key.substr(start, end - start));
      if (!index || *index >= count || end != start + 1) {
        return false;
      }
      const auto field = key.substr(end + 2);
      if (*index && !(key.starts_with("x-nv-video["sv) && (field == "clientViewportWd" || field == "clientViewportHt" || field == "maxFPS" || field == "clientRefreshRateX100")) && !(key.starts_with("x-nv-vqos["sv) && field == "bw.maximumBitrateKbps")) {
        return false;
      }
    }
    return true;
  }

  /** @brief Reserve FEC and packet overhead per stream, and audio once per session. */
  static std::int64_t encoding_rate(const stream::config_t &config, std::int64_t rate, bool include_audio) {
    // If the FEC percentage isn't too high, adjust the configured bitrate to ensure video
    // traffic doesn't exceed the user's selected bitrate when the FEC shards are included.
    if (config::stream.fec_percentage <= 80) {
      rate /= 100.f / (100 - config::stream.fec_percentage);
    }

    // Adjust the bitrate to account for audio traffic bandwidth usage (capped at 20% reduction).
    // The bitrate per channel is 256 Kbps for high quality mode and 96 Kbps for normal quality.
    auto audioBitrateAdjustment = include_audio ? (config.audio.flags[audio::config_t::HIGH_QUALITY] ? 256 : 96) * config.audio.channels : 0;
    rate -= std::min((std::int64_t) audioBitrateAdjustment, rate / 5);

    // Reduce it by another 500Kbps to account for A/V packet overhead and control data
    // traffic (capped at 10% reduction).
    rate -= std::min((std::int64_t) 500, rate / 10);
    return rate;
  }

  /** @brief Resolve independent track budgets or apportion a legacy session budget. */
  static int prepare_tracks(stream::config_t &config, const launch_session_t &session, const attributes_t &args, std::int64_t budget) {
    // A single data shard can represent at most two parity shards in the 8-bit FEC percentage.
    if (!(config.mlFeatureFlags & ML_FF_SESSION_ID_V1) || config.packetsize < config::PACKETSIZE_MIN || config.packetsize > 65507 - 64 || config.minRequiredFecPackets > 2) {
      return 400;
    }
    const auto &common = config.monitor;
    if (common.videoFormat >= video::VIDEO_FORMAT_COUNT || common.dynamicRange > 1 || common.chromaSamplingType > 1 || common.enableIntraRefresh > 1) {
      return 400;
    }
    const auto current = display_device::output_catalog().layout(config::video, config::sunshine.monitor_count);
    std::int64_t sum = 0;
    for (const auto &setup : session.setup->videos) {
      const auto d = setup->monitor;
      if (d >= current.device_ids.size() || !(current.mask & (1u << d)) || current.device_ids[d] != session.monitors->device_ids[d]) {
        return 404;
      }
      auto &track = config.tracks.emplace_back(setup, config.monitor).config;
      track.device_id = current.device_ids[d];
      const auto index = config.tracks.size() - 1;
      const auto read = [&](const std::string &key) {
        auto it = args.find(key);
        return it == args.end() ? 0 : *video_index(it->second);
      };
      track.width = read(std::format("x-nv-video[{}].clientViewportWd", index));
      track.height = read(std::format("x-nv-video[{}].clientViewportHt", index));
      track.framerate = read(std::format("x-nv-video[{}].maxFPS", index));
      track.framerateX100 = read(std::format("x-nv-video[{}].clientRefreshRateX100", index));
      track.bitrate = read(std::format("x-nv-vqos[{}].bw.maximumBitrateKbps", index));
      if (!track.width || !track.height || track.width > 32767 || track.height > 32767 || !track.framerate || track.framerate > 10000 || !track.bitrate || track.bitrate > INT_MAX / 1000) {
        return 400;
      }
      config::cap_stream_resolution(track.width, track.height);
      if (track.videoFormat == video::format_h263p && (track.width % 4 || track.height % 4)) {
        return 400;
      }
      const auto ratio = track.framerateX100 / (100.0 * track.framerate);
      if (ratio < 0.99 || ratio > 1.01) {
        track.framerateX100 = 0;
      }
      sum += track.bitrate;
    }
    if (auto mode = args.find("x-ml-multivideo.independentBitrate"); mode != args.end()) {
      if (mode->second != "1" || sum != video_index(args.at("x-ml-video.configuredBitrateKbps")).value_or(0)) {
        return 400;
      }
      for (auto &track : config.tracks) {
        track.config.bitrate = static_cast<int>(encoding_rate(config, track.config.bitrate, &track == &config.tracks.front()));
        if (track.config.bitrate <= 0) {
          return 400;
        }
      }
    } else if (budget < sum && video_index(args.at("x-ml-video.configuredBitrateKbps")).value_or(0) > 0) {
      if (budget < static_cast<std::int64_t>(config.tracks.size())) {
        return 400;
      }
      // Retain a positive allocation for each remaining stream, including very small caps.
      auto remaining = static_cast<std::int64_t>(config.tracks.size());
      for (auto &track : config.tracks) {
        const auto cap = track.config.bitrate;
        --remaining;
        const auto share = std::clamp(budget * cap / sum, std::max<std::int64_t>(1, budget - (sum - cap)), budget - remaining);
        track.config.bitrate = static_cast<int>(share);
        budget -= share;
        sum -= cap;
      }
    }
    config.monitor = config.tracks.front().config;
    return 200;
  }

  /** @brief Validate and submit one ANNOUNCE transaction before responding to the client. */
  template<class Start>
  static void announce(tcp::socket &sock, launch_session_t &session, msg_t &&req, Start start) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    option.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = const_cast<char *>(seqn_str.c_str());

    std::string_view payload {req->payload, (size_t) req->payloadLength};

    const bool extended = payload.contains("a=x-ml-multivideo."sv);
    const auto &setup = session.setup;
    if ((setup && (setup->failed || setup->committed || setup->extended != extended)) || (extended && (!setup || !setup->control || setup->videos.empty()))) {
      respond(sock, session, &option, 455, "Method Not Valid in This State", req->sequenceNumber, {});
      return;
    }

    attributes_t args;
    auto bad_request = [&] {
      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
    };
    while (!payload.empty()) {
      const auto line = payload.substr(0, payload.find_first_of("\r\n"));
      payload.remove_prefix(std::min(payload.size(), line.size() + 1));
      if (!line.starts_with("a="sv)) {
        continue;
      }
      const auto pos = line.find(':');
      if (pos == std::string_view::npos || pos == 2) {
        if (extended) {
          return bad_request();
        }
        continue;
      }
      auto value = line.substr(pos + 1);
      if (value.ends_with(' ')) {
        value.remove_suffix(1);
      }
      if (!args.try_emplace(line.substr(2, pos - 2), value).second && extended) {
        return bad_request();
      }
    }
    if (extended && !valid_attributes(args, setup->videos.size())) {
      return bad_request();
    }

    // Initialize any omitted parameters to defaults
    args.try_emplace("x-nv-video[0].encoderCscMode"sv, "0"sv);
    args.try_emplace("x-nv-vqos[0].bitStreamFormat"sv, "0"sv);
    args.try_emplace("x-nv-video[0].dynamicRangeMode"sv, "0"sv);
    args.try_emplace("x-nv-aqos.packetDuration"sv, "5"sv);
    args.try_emplace("x-nv-general.useReliableUdp"sv, "1"sv);
    args.try_emplace("x-nv-vqos[0].fec.minRequiredFecPackets"sv, "0"sv);
    args.try_emplace("x-nv-general.featureFlags"sv, "135"sv);
    args.try_emplace("x-ml-general.featureFlags"sv, "0"sv);
    args.try_emplace("x-nv-vqos[0].qosTrafficType"sv, "5"sv);
    args.try_emplace("x-nv-aqos.qosTrafficType"sv, "4"sv);
    args.try_emplace("x-ml-video.configuredBitrateKbps"sv, "0"sv);
    args.try_emplace("x-ss-general.encryptionEnabled"sv, "0"sv);
    args.try_emplace("x-ss-video[0].chromaSamplingType"sv, "0"sv);
    args.try_emplace("x-ss-video[0].intraRefresh"sv, "0"sv);
    args.try_emplace("x-nv-video[0].clientRefreshRateX100"sv, "0"sv);

    stream::config_t config {};

    std::int64_t configuredBitrateKbps;
    config.audio.flags[audio::config_t::HOST_AUDIO] = session.host_audio;
    try {
      config.audio.channels = (int) util::from_view(args.at("x-nv-audio.surround.numChannels"sv));
      config.audio.mask = (int) util::from_view(args.at("x-nv-audio.surround.channelMask"sv));
      config.audio.packetDuration = (int) util::from_view(args.at("x-nv-aqos.packetDuration"sv));

      config.audio.flags[audio::config_t::HIGH_QUALITY] =
        util::from_view(args.at("x-nv-audio.surround.AudioQuality"sv));

      config.controlProtocolType = (int) util::from_view(args.at("x-nv-general.useReliableUdp"sv));
      config.packetsize = (int) util::from_view(args.at("x-nv-video[0].packetSize"sv));
      config.minRequiredFecPackets = (int) util::from_view(args.at("x-nv-vqos[0].fec.minRequiredFecPackets"sv));
      config.mlFeatureFlags = (int) util::from_view(args.at("x-ml-general.featureFlags"sv));
      config.audioQosType = (int) util::from_view(args.at("x-nv-aqos.qosTrafficType"sv));
      config.videoQosType = (int) util::from_view(args.at("x-nv-vqos[0].qosTrafficType"sv));
      config.encryptionFlagsEnabled = (uint32_t) util::from_view(args.at("x-ss-general.encryptionEnabled"sv));

      // Legacy clients use nvFeatureFlags to indicate support for audio encryption
      if (util::from_view(args.at("x-nv-general.featureFlags"sv)) & 0x20) {
        config.encryptionFlagsEnabled |= SS_ENC_AUDIO;
      }

      // Limit the packetsize to avoid fragmentation with clients that cannot configure this value
      if (config::stream.packetsize && config::stream.packetsize < config.packetsize) {
        if (config::stream.packetsize < config::PACKETSIZE_MIN || config::stream.packetsize > config::PACKETSIZE_MAX) {
          BOOST_LOG(warning) << "packetsize range: ["sv << config::PACKETSIZE_MIN << "-"sv << config::PACKETSIZE_MAX
                             << "] invalid value: "sv << config::stream.packetsize;
        } else {
          if (config::stream.packetsize < config::PACKETSIZE_SMALL) {
            BOOST_LOG(info) << "packetsize is small < "sv << config::PACKETSIZE_SMALL << " bytes, reduce bitrate if the stream breaks"sv;
          } else if (config::stream.packetsize > config::PACKETSIZE_LARGE) {
            BOOST_LOG(info) << "packetsize is large > "sv << config::PACKETSIZE_LARGE << " bytes, jumbo frames may be used"sv;
          }

          BOOST_LOG(info) << "packetsize limit: "sv << config.packetsize << " -> "sv << config::stream.packetsize << " bytes"sv;
          config.packetsize = config::stream.packetsize;
        }
      }

      if (!extended) {
        config.monitor.height = (int) util::from_view(args.at("x-nv-video[0].clientViewportHt"sv));
        config.monitor.width = (int) util::from_view(args.at("x-nv-video[0].clientViewportWd"sv));

        // Optionally cap the encode resolution below what the client requested: encoder latency
        // scales with pixel count, and the capture backend already scales to the encode resolution.
        config::cap_stream_resolution(config.monitor.width, config.monitor.height);
        config.monitor.framerate = (int) util::from_view(args.at("x-nv-video[0].maxFPS"sv));
        config.monitor.framerateX100 = (int) util::from_view(args.at("x-nv-video[0].clientRefreshRateX100"sv));
        // Validate framerateX100 against framerate. Some clients (e.g. Moonlight Android) send the
        // client display's refresh rate as clientRefreshRateX100, which may differ from the requested
        // streaming framerate. Discard framerateX100 if the derived fps is not within 1% of framerate.
        if (config.monitor.framerateX100 > 0) {
          double fps_strict = config.monitor.framerateX100 / 100.0;
          double ratio = fps_strict / config.monitor.framerate;
          if (ratio < 0.99 || ratio > 1.01) {
            config.monitor.framerateX100 = 0;
          }
        }
        config.monitor.bitrate = (int) util::from_view(args.at("x-nv-vqos[0].bw.maximumBitrateKbps"sv));
      }
      config.monitor.slicesPerFrame = (int) util::from_view(args.at("x-nv-video[0].videoEncoderSlicesPerFrame"sv));
      config.monitor.numRefFrames = (int) util::from_view(args.at("x-nv-video[0].maxNumReferenceFrames"sv));
      config.monitor.encoderCscMode = (int) util::from_view(args.at("x-nv-video[0].encoderCscMode"sv));
      config.monitor.videoFormat = (int) util::from_view(args.at("x-nv-vqos[0].bitStreamFormat"sv));
      config.monitor.dynamicRange = (int) util::from_view(args.at("x-nv-video[0].dynamicRangeMode"sv));
      config.monitor.chromaSamplingType = (int) util::from_view(args.at("x-ss-video[0].chromaSamplingType"sv));
      config.monitor.enableIntraRefresh = (int) util::from_view(args.at("x-ss-video[0].intraRefresh"sv));

      configuredBitrateKbps = util::from_view(args.at("x-ml-video.configuredBitrateKbps"sv));
    } catch (std::out_of_range &) {
      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    if (extended) {
      const auto channels = config.audio.channels;
      const auto duration = config.audio.packetDuration;
      if ((channels != 2 && channels != 6 && channels != 8) || (duration != 5 && duration != 10 && duration != 20 && duration != 40 && duration != 60)) {
        return bad_request();
      }
    }

    // When using stereo audio, the audio quality is (strangely) indicated by whether the Host field
    // in the RTSP message matches a local interface's IP address. Fortunately, Moonlight always sends
    // 0.0.0.0 when it wants low quality, so it is easy to check without enumerating interfaces.
    if (config.audio.channels == 2) {
      for (auto request_option = req->options; request_option != nullptr; request_option = request_option->next) {
        if ("Host"sv == request_option->option) {
          std::string_view content {request_option->content};
          BOOST_LOG(debug) << "Found Host: "sv << content;
          config.audio.flags[audio::config_t::HIGH_QUALITY] = !content.contains("0.0.0.0"sv);
        }
      }
    } else if (session.surround_params.length() > 3) {
      // Channels
      std::uint8_t c = session.surround_params[0] - '0';
      // Streams
      std::uint8_t n = session.surround_params[1] - '0';
      // Coupled streams
      std::uint8_t m = session.surround_params[2] - '0';
      auto valid = false;
      if ((c == 6 || c == 8) && c == config.audio.channels && n + m == c && session.surround_params.length() == c + 3) {
        config.audio.customStreamParams.channelCount = c;
        config.audio.customStreamParams.streams = n;
        config.audio.customStreamParams.coupledStreams = m;
        valid = true;
        for (std::uint8_t i = 0; i < c; i++) {
          config.audio.customStreamParams.mapping[i] = session.surround_params[i + 3] - '0';
          if (config.audio.customStreamParams.mapping[i] >= c) {
            valid = false;
            break;
          }
        }
      }
      config.audio.flags[audio::config_t::CUSTOM_SURROUND_PARAMS] = valid;
    }
    if (session.continuous_audio) {
      BOOST_LOG(info) << "Client requested continuous audio"sv;
      config.audio.flags[audio::config_t::CONTINUOUS_AUDIO] = true;
    }

    // If the client sent a configured bitrate, we will choose the actual bitrate ourselves
    // by using FEC percentage and audio quality settings. If the calculated bitrate ends up
    // too low, we'll allow it to exceed the limits rather than reducing the encoding bitrate
    // down to nearly nothing.
    if (configuredBitrateKbps && !(extended && args.contains("x-ml-multivideo.independentBitrate"))) {
      BOOST_LOG(debug) << "Client configured bitrate is "sv << configuredBitrateKbps << " Kbps"sv;

      configuredBitrateKbps = encoding_rate(config, configuredBitrateKbps, true);
      BOOST_LOG(debug) << "Final adjusted video encoding bitrate is "sv << configuredBitrateKbps << " Kbps"sv;
      if (!extended) {
        config.monitor.bitrate = (int) configuredBitrateKbps;
      }
    }
    if (extended) {
      const auto status = prepare_tracks(config, session, args, configuredBitrateKbps);
      if (status != 200) {
        respond(sock, session, &option, status, status == 404 ? "Not Found" : "Bad Request", req->sequenceNumber, {});
        return;
      }
    }

    if (config.monitor.videoFormat == video::format_hevc && video::active_hevc_mode == 1) {
      BOOST_LOG(warning) << "HEVC is disabled, yet the client requested HEVC"sv;

      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    if (config.monitor.videoFormat == video::format_av1 && video::active_av1_mode == 1) {
      BOOST_LOG(warning) << "AV1 is disabled, yet the client requested AV1"sv;

      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    if (config.monitor.videoFormat == video::format_mpeg2 && video::probed_codec_modes().mpeg2 < 2) {
      BOOST_LOG(warning) << "MPEG-2 is disabled, yet the client requested MPEG-2"sv;

      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    if (config.monitor.videoFormat == video::format_h263p && video::probed_codec_modes().h263p != 2) {
      BOOST_LOG(warning) << "H.263+ is disabled, yet the client requested H.263+"sv;

      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    if (config.monitor.videoFormat == video::format_h263p && (config.monitor.width <= 0 || config.monitor.height <= 0 || config.monitor.width % 4 != 0 || config.monitor.height % 4 != 0)) {
      BOOST_LOG(warning) << "H.263+ requires a positive width and height divisible by four"sv;
      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    // Check that any required encryption is enabled
    auto encryption_mode = net::encryption_mode_for_address(sock.remote_endpoint().address());
    if (encryption_mode == config::ENCRYPTION_MODE_MANDATORY && (config.encryptionFlagsEnabled & (SS_ENC_VIDEO | SS_ENC_AUDIO)) != (SS_ENC_VIDEO | SS_ENC_AUDIO)) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      respond(sock, session, &option, 403, "Forbidden", req->sequenceNumber, {});
      return;
    }

    if (!start(config)) {
      respond(sock, session, &option, 500, "Internal Server Error", req->sequenceNumber, {});
      return;
    }
    if (setup) {
      setup->committed = true;
      setup->videos.clear();
    }
    respond(sock, session, &option, 200, "OK", req->sequenceNumber, {});
  }

  /** @brief Start all negotiated workers without waiting for the client's UDP PINGs. */
  void cmd_announce(rtsp_server_t *server, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    announce(sock, session, std::move(req), [&](stream::config_t &config) {
      if (!server) {
        return false;
      }
      auto runtime = stream::session::alloc(config, session);
      if (!server->start_session(runtime, sock.remote_endpoint().address().to_string())) {
        BOOST_LOG(error) << "Failed to start a streaming session"sv;
        return false;
      }
      return true;
    });
  }

#ifdef SUNSHINE_TESTS
  /** @brief Capture a validated transaction without starting GPU or input device workers. */
  void test_announce(tcp::socket &sock, launch_session_t &session, msg_t &&req, stream::config_t &result) {
    announce(sock, session, std::move(req), [&](stream::config_t &config) {
      result = config;
      return true;
    });
  }
#endif

  /**
   * @brief Handle RTSP PLAY requests and start streaming.
   * @details The common command signature supplies a server pointer that this handler does not need.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_play(rtsp_server_t *, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    option.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = const_cast<char *>(seqn_str.c_str());

    if (session.setup && session.setup->extended && !session.setup->committed) {
      respond(sock, session, &option, 455, "Method Not Valid in This State", req->sequenceNumber, {});
      return;
    }
    respond(sock, session, &option, 200, "OK", req->sequenceNumber, {});
  }

  void start() {
    platf::set_thread_name("rtsp");
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    server.map("OPTIONS"sv, &cmd_option);
    server.map("DESCRIBE"sv, &cmd_describe);
    server.map("SETUP"sv, &cmd_setup);
    server.map("ANNOUNCE"sv, &cmd_announce);
    server.map("PLAY"sv, &cmd_play);

    boost::system::error_code ec;
    if (server.bind(net::af_from_enum_string(config::sunshine.address_family), net::map_port(rtsp_stream::RTSP_SETUP_PORT), ec)) {
      BOOST_LOG(fatal) << "Couldn't bind RTSP server to port ["sv << net::map_port(rtsp_stream::RTSP_SETUP_PORT) << "], " << ec.message();
      shutdown_event->raise(true);

      return;
    }

    std::jthread rtsp_thread {[&shutdown_event] {
      platf::set_thread_name("rtsp::handler");
      auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

      while (!shutdown_event->peek()) {
        server.iterate();

        if (broadcast_shutdown_event->peek()) {
          server.clear();
        } else {
          // cleanup all stopped sessions
          server.clear(false);
        }
      }

      server.close();
    }};

    // Wait for shutdown
    shutdown_event->view();

    // Stop the server and join the server thread
    server.stop();
    rtsp_thread.join();
  }

  /**
   * @brief Write msg details to the log.
   */
  void print_msg(PRTSP_MESSAGE msg) {
    std::string_view type = msg->type == TYPE_RESPONSE ? "RESPONSE"sv : "REQUEST"sv;

    std::string_view payload {msg->payload, (size_t) msg->payloadLength};
    std::string_view protocol {msg->protocol};
    auto seqnm = msg->sequenceNumber;
    std::string_view messageBuffer {msg->messageBuffer};

    BOOST_LOG(debug) << "type ["sv << type << ']';
    BOOST_LOG(debug) << "sequence number ["sv << seqnm << ']';
    BOOST_LOG(debug) << "protocol :: "sv << protocol;
    BOOST_LOG(debug) << "payload :: "sv << payload;

    if (msg->type == TYPE_RESPONSE) {
      auto &resp = msg->message.response;

      auto statuscode = resp.statusCode;
      std::string_view status {resp.statusString};

      BOOST_LOG(debug) << "statuscode :: "sv << statuscode;
      BOOST_LOG(debug) << "status :: "sv << status;
    } else {
      auto &req = msg->message.request;

      std::string_view command {req.command};
      std::string_view target {req.target};

      BOOST_LOG(debug) << "command :: "sv << command;
      BOOST_LOG(debug) << "target :: "sv << target;
    }

    for (auto option = msg->options; option != nullptr; option = option->next) {
      std::string_view content {option->content};
      std::string_view name {option->option};

      BOOST_LOG(debug) << name << " :: "sv << content;
    }

    BOOST_LOG(debug) << "---Begin MessageBuffer---"sv << std::endl
                     << messageBuffer << std::endl
                     << "---End MessageBuffer---"sv << std::endl;
  }
}  // namespace rtsp_stream
