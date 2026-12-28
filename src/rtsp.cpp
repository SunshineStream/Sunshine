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
#include <cctype>
#include <chrono>
#include <format>
#include <functional>
#include <set>
#include <unordered_map>
#include <utility>

// lib includes
#include <boost/asio.hpp>
#include <boost/bind.hpp>

// local includes
#include "audio.h"
#include "config.h"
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
  using cmd_func_t = std::function<void(rtsp_server_t *server, tcp::socket &, launch_session_t &, const msg_t &)>;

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
  void cmd_not_found(tcp::socket &sock, launch_session_t &, const msg_t &req);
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
      if (begin == std::end(msg_buf) || (session->rtsp_cipher && begin + sizeof(encrypted_rtsp_header_t) >= std::end(msg_buf))) {
        BOOST_LOG(error) << "RTSP: read(): Exceeded maximum rtsp packet size: "sv << msg_buf.size();

        respond(sock, *session, nullptr, 400, "BAD REQUEST", 0, {});

        boost::system::error_code ec;
        sock.close(ec);

        return;
      }

      if (session->rtsp_cipher) {
        // For encrypted RTSP, we will read the entire header first
        boost::asio::async_read(sock, boost::asio::buffer(begin, sizeof(encrypted_rtsp_header_t)), boost::bind(&socket_t::handle_read_encrypted_header, shared_from_this(), boost::asio::placeholders::error, boost::asio::placeholders::bytes_transferred));
      } else {
        sock.async_read_some(
          boost::asio::buffer(begin, (std::size_t) (std::end(msg_buf) - begin)),
          boost::bind(
            &socket_t::handle_read_plaintext,
            shared_from_this(),
            boost::asio::placeholders::error,
            boost::asio::placeholders::bytes_transferred
          )
        );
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

      auto header = (encrypted_rtsp_header_t *) socket->begin;
      if (!header->is_encrypted()) {
        BOOST_LOG(error) << "RTSP: handle_read_encrypted_header(): Rejecting unencrypted RTSP message"sv;

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      auto payload_length = header->payload_length();

      // Check if we have enough space to read this message
      if (socket->begin + sizeof(*header) + payload_length >= std::end(socket->msg_buf)) {
        BOOST_LOG(error) << "RTSP: handle_read_encrypted_header(): Exceeded maximum rtsp packet size: "sv << socket->msg_buf.size();

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      sock_close.disable();

      // Read the remainder of the header and full encrypted payload
      boost::asio::async_read(socket->sock, boost::asio::buffer(socket->begin + bytes, payload_length), boost::bind(&socket_t::handle_read_encrypted_message, socket->shared_from_this(), boost::asio::placeholders::error, boost::asio::placeholders::bytes_transferred));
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

      auto header = (encrypted_rtsp_header_t *) socket->begin;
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

      msg_t req {new msg_t::element_type {}};
      if (auto status = parseRtspMessage(req.get(), (char *) plaintext.data(), (int) plaintext.size())) {
        BOOST_LOG(error) << "Malformed RTSP message: ["sv << status << ']';

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      sock_close.disable();

      print_msg(req.get());

      socket->handle_data(std::move(req));
    }

    /**
     * @brief Queue an asynchronous read of the payload portion of a plaintext message.
     */
    void read_plaintext_payload() {
      if (begin == std::end(msg_buf)) {
        BOOST_LOG(error) << "RTSP: read_plaintext_payload(): Exceeded maximum rtsp packet size: "sv << msg_buf.size();

        respond(sock, *session, nullptr, 400, "BAD REQUEST", 0, {});

        boost::system::error_code ec;
        sock.close(ec);

        return;
      }

      sock.async_read_some(
        boost::asio::buffer(begin, (std::size_t) (std::end(msg_buf) - begin)),
        boost::bind(
          &socket_t::handle_plaintext_payload,
          shared_from_this(),
          boost::asio::placeholders::error,
          boost::asio::placeholders::bytes_transferred
        )
      );
    }

    /**
     * @brief Read the plaintext RTSP payload after the header is parsed.
     * @param socket The socket the message was received on.
     * @param ec The error code of the read operation.
     * @param bytes The number of bytes read.
     */
    static void handle_plaintext_payload(std::shared_ptr<socket_t> &socket, const boost::system::error_code &ec, std::size_t bytes) {
      BOOST_LOG(debug) << "handle_plaintext_payload(): Handle read of size: "sv << bytes << " bytes"sv;

      auto sock_close = util::fail_guard([&socket]() {
        boost::system::error_code ec;
        socket->sock.close(ec);

        if (ec) {
          BOOST_LOG(error) << "RTSP: handle_plaintext_payload(): Couldn't close tcp socket: "sv << ec.message();
        }
      });

      if (ec) {
        BOOST_LOG(error) << "RTSP: handle_plaintext_payload(): Couldn't read from tcp socket: "sv << ec.message();

        return;
      }

      auto end = socket->begin + bytes;
      msg_t req {new msg_t::element_type {}};
      if (auto status = parseRtspMessage(req.get(), socket->msg_buf.data(), (int) (end - socket->msg_buf.data()))) {
        BOOST_LOG(error) << "Malformed RTSP message: ["sv << status << ']';

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      sock_close.disable();

      auto fg = util::fail_guard([&socket]() {
        socket->read_plaintext_payload();
      });

      auto content_length = 0;
      for (auto option = req->options; option != nullptr; option = option->next) {
        if ("Content-length"sv == option->option) {
          BOOST_LOG(debug) << "Found Content-Length: "sv << option->content << " bytes"sv;

          // If content_length > bytes read, then we need to store current data read,
          // to be appended by the next read.
          std::string_view content {option->content};
          auto begin = std::ranges::find_if(content, [](auto ch) {
            return (bool) std::isdigit(ch);
          });

          content_length = (int) util::from_chars(begin, std::end(content));
          break;
        }
      }

      if (end - socket->crlf >= content_length) {
        if (end - socket->crlf > content_length) {
          BOOST_LOG(warning) << "(end - socket->crlf) > content_length -- "sv << (std::size_t) (end - socket->crlf) << " > "sv << content_length;
        }

        fg.disable();
        print_msg(req.get());

        socket->handle_data(std::move(req));
      }

      socket->begin = end;
    }

    /**
     * @brief Read and parse the plaintext RTSP request header.
     * @param socket The socket the message was received on.
     * @param ec The error code of the read operation.
     * @param bytes The number of bytes read.
     */
    static void handle_read_plaintext(std::shared_ptr<socket_t> &socket, const boost::system::error_code &ec, std::size_t bytes) {
      BOOST_LOG(debug) << "handle_read_plaintext(): Handle read of size: "sv << bytes << " bytes"sv;

      if (ec) {
        BOOST_LOG(error) << "RTSP: handle_read_plaintext(): Couldn't read from tcp socket: "sv << ec.message();

        boost::system::error_code close_error;
        socket->sock.close(close_error);

        if (close_error) {
          BOOST_LOG(error) << "RTSP: handle_read_plaintext(): Couldn't close tcp socket: "sv << close_error.message();
        }

        return;
      }

      auto fg = util::fail_guard([&socket]() {
        socket->read();
      });

      auto begin = std::max(socket->begin - 4, socket->begin);
      auto buf_size = bytes + (begin - socket->begin);
      auto end = begin + buf_size;

      constexpr auto needle = "\r\n\r\n"sv;

      auto it = std::search(begin, begin + buf_size, std::begin(needle), std::end(needle));
      if (it == end) {
        socket->begin = end;

        return;
      }

      // Emulate read completion for payload data
      socket->begin = it + needle.size();
      socket->crlf = socket->begin;
      buf_size = end - socket->begin;

      fg.disable();
      handle_plaintext_payload(socket, ec, buf_size);
    }

    /**
     * @brief Dispatch a parsed RTSP request to the socket's command handler.
     *
     * @param req Parsed RTSP request being handled.
     */
    void handle_data(msg_t &&req) {
      handle_data_fn(sock, *session, std::move(req));
    }

    std::function<void(tcp::socket &sock, launch_session_t &, msg_t &&)> handle_data_fn;  ///< Command dispatcher installed by the RTSP server.

    tcp::socket sock;  ///< TCP socket connected to the RTSP client.

    std::array<char, 2048> msg_buf;  ///< Receive buffer for one RTSP request header and payload.

    char *crlf;  ///< Pointer to the next CRLF delimiter while parsing the receive buffer.
    char *begin = msg_buf.data();  ///< Start of the unparsed data currently in `msg_buf`.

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
    void handle_msg(tcp::socket &sock, launch_session_t &session, msg_t req) {
      if (auto func = _map_cmd_cb.find(req->message.request.command); func != std::end(_map_cmd_cb)) {
        func->second(this, sock, session, req);
      } else {
        cmd_not_found(sock, session, req);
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
      // If a launch event is still pending, don't overwrite it.
      if (launch_event.view(0s)) {
        return;
      }

      // Raise the new launch session to prepare for the RTSP handshake
      launch_event.raise(std::move(launch_session));

      // Arm the timer to expire this launch session if the client times out
      raised_timer.expires_after(config::stream.ping_timeout);
      raised_timer.async_wait([this](const boost::system::error_code &ec) {
        if (!ec) {
          auto discarded = launch_event.pop(0s);
          if (discarded) {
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
      // We currently only support a single pending RTSP session,
      // so the ID should always match the one for that session.
      auto launch_session = launch_event.view(0s);
      if (launch_session) {
        if (launch_session->id != launch_session_id) {
          BOOST_LOG(error) << "Attempted to clear unexpected session: "sv << launch_session_id << " vs "sv << launch_session->id;
        } else {
          raised_timer.cancel();
          launch_event.pop();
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
     * @brief Removes the provided session from the set of sessions.
     * @param session The session to remove.
     */
    void remove(const std::shared_ptr<stream::session_t> &session) {
      auto lg = _session_slots.lock();
      _session_slots->erase(session);
    }

    /**
     * @brief Inserts the provided session into the set of sessions.
     * @param session The session to insert.
     */
    void insert(const std::shared_ptr<stream::session_t> &session) {
      auto lg = _session_slots.lock();
      _session_slots->emplace(session);
      BOOST_LOG(info) << "New streaming session started [active sessions: "sv << _session_slots->size() << ']';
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
      acceptor.close();
      clear();
    }

  private:
#ifdef SUNSHINE_TESTS
    friend void test_accept_error(const boost::system::error_code &, const std::function<void(asio::io_context &, tcp::endpoint)> &);
    friend bool test_shutdown_during_retry();
#endif
    std::unordered_map<std::string_view, cmd_func_t> _map_cmd_cb;

    sync_util::sync_t<std::set<std::shared_ptr<stream::session_t>>> _session_slots;

    boost::asio::io_context io_context;
    tcp::acceptor acceptor {io_context};
    static constexpr auto initial_retry_delay = 100ms;  ///< First retry after an accept error.
    std::chrono::milliseconds retry_delay {initial_retry_delay};  ///< Backoff reset by a successful accept.
    asio::steady_timer retry_timer {io_context};  ///< Independent of the launch timeout.
    boost::asio::steady_timer raised_timer {io_context};

    std::shared_ptr<socket_t> next_socket;
  };

  rtsp_server_t server {};  ///< Singleton RTSP server used by GameStream launch sessions.

#ifdef SUNSHINE_TESTS
  /**
   * @brief Inject a failed accept on a loopback listener without touching the global server.
   * @param ec Error to deliver instead of the initial accept completion.
   * @param probe Check the resulting listener using its event loop and endpoint.
   */
  void test_accept_error(const boost::system::error_code &ec, const std::function<void(asio::io_context &, tcp::endpoint)> &probe) {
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
      send(sock, std::string_view {(char *) message.data(), message.size()});
    } else {
      std::string_view tmp_resp {raw_resp.get(), (size_t) serialized_len};

      // Send the plaintext RTSP message header
      if (send(sock, tmp_resp)) {
        return;
      }

      // Send the plaintext RTSP message payload (if present)
      send(sock, std::string_view {payload, (std::size_t) original_payload_length});
    }
  }

  /**
   * @brief Send the protocol response for the current request.
   */
  void respond(tcp::socket &sock, launch_session_t &session, POPTION_ITEM options, int statuscode, const char *status_msg, int seqn, const std::string_view &payload) {
    msg_t resp {new msg_t::element_type};
    std::string protocol {"RTSP/1.0"};
    std::string status {status_msg};
    std::string body {payload};
    createRtspResponse(resp.get(), nullptr, 0, protocol.data(), statuscode, status.data(), seqn, options, body.data(), (int) body.size());

    respond(sock, session, resp);
  }

  /**
   * @brief Handle an unsupported RTSP command.
   */
  /**
   * @brief Send the successful ANNOUNCE response, preserving legacy Opus headers.
   *
   * @param sock Socket used to write the response.
   * @param session Launch session associated with the request.
   * @param seqn ANNOUNCE request sequence number.
   * @param selected_audio_codec Codec accepted during negotiation.
   * @param high_quality_audio_selected Whether high-quality Dolby audio was selected by the host.
   */
  void respond_announce_success(tcp::socket &sock, launch_session_t &session, int seqn, audio::dolby_codec_e selected_audio_codec, bool high_quality_audio_selected) {
    OPTION_ITEM cseq_option {};
    std::string cseq_header {"CSeq"};
    auto seqn_str = std::to_string(seqn);
    cseq_option.option = cseq_header.data();
    cseq_option.content = seqn_str.data();

    OPTION_ITEM audio_codec_option {};
    std::string audio_codec_header {"X-SS-Audio-Codec"};
    std::string audio_codec_name {audio::dolby_codec_name(selected_audio_codec)};
    OPTION_ITEM audio_quality_option {};
    std::string audio_quality_header {"x-nv-audio.surround.AudioQuality"};
    std::string audio_quality_value {high_quality_audio_selected ? "1" : "0"};
    if (selected_audio_codec != audio::dolby_codec_e::opus) {
      audio_codec_option.option = audio_codec_header.data();
      audio_codec_option.content = audio_codec_name.data();
      cseq_option.next = &audio_codec_option;

      // Report the quality actually selected by the host. Moonlight uses this
      // RTSP response header to distinguish a host-confirmed HQ mode from
      // a quality level that was merely requested by the client.
      audio_quality_option.option = audio_quality_header.data();
      audio_quality_option.content = audio_quality_value.data();
      audio_codec_option.next = &audio_quality_option;
    }

    respond(sock, session, &cseq_option, 200, "OK", seqn, {});
  }

  void cmd_not_found(tcp::socket &sock, launch_session_t &session, const msg_t &req) {
    respond(sock, session, nullptr, 404, "NOT FOUND", req->sequenceNumber, {});
  }

  /**
   * @brief Handle RTSP OPTIONS requests.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_option(rtsp_server_t *, tcp::socket &sock, launch_session_t &session, const msg_t &req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    std::string cseq_header {"CSeq"};
    option.option = cseq_header.data();

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = seqn_str.data();

    respond(sock, session, &option, 200, "OK", req->sequenceNumber, {});
  }

  /**
   * @brief Build the RTSP DESCRIBE response, including any supported Dolby codec offer.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_describe(rtsp_server_t *, tcp::socket &sock, launch_session_t &session, const msg_t &req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    std::string cseq_header {"CSeq"};
    option.option = cseq_header.data();

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = seqn_str.data();

    std::stringstream ss;

    // Offer only the configured Dolby codec when its optional FFmpeg encoder is available.
    // Clients that do not explicitly accept the offer will continue to use Opus.
    session.audio_negotiation.codec_offered.clear();
    if (config::audio.format == "ac3"sv && audio::ac3_available()) {
      session.audio_negotiation.codec_offered = "AC3";
    } else if (config::audio.format == "eac3"sv && audio::eac3_available()) {
      session.audio_negotiation.codec_offered = "EAC3";
    }
    if (!session.audio_negotiation.codec_offered.empty()) {
      ss << "a=x-ss-audio-codec-offer:" << session.audio_negotiation.codec_offered << std::endl;
    }

    // Tell the client about our supported features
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
   * @brief Handle RTSP SETUP requests and prepare transport state.
   *
   * @param rtsp_server RTSP server instance handling the request.
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_setup(rtsp_server_t *rtsp_server, tcp::socket &sock, launch_session_t &session, const msg_t &req) {
    std::array<OPTION_ITEM, 4> options {};

    auto &seqn = options[0];
    auto &session_option = options[1];
    auto &port_option = options[2];
    auto &payload_option = options[3];

    std::string cseq_header {"CSeq"};
    seqn.option = cseq_header.data();

    auto seqn_str = std::to_string(req->sequenceNumber);
    seqn.content = seqn_str.data();

    std::string_view target {req->message.request.target};
    auto begin = std::ranges::find(target, '=') + 1;
    auto end = std::find(begin, std::end(target), '/');
    std::string_view type {begin, (size_t) std::distance(begin, end)};

    std::uint16_t port;
    if (type == "audio"sv) {
      port = net::map_port(stream::AUDIO_STREAM_PORT);
    } else if (type == "video"sv) {
      port = net::map_port(stream::VIDEO_STREAM_PORT);
    } else if (type == "control"sv) {
      port = net::map_port(stream::CONTROL_PORT);
    } else {
      cmd_not_found(sock, session, req);

      return;
    }

    seqn.next = &session_option;

    std::string session_header {"Session"};
    std::string session_value {"DEADBEEFCAFE;timeout = 90"};
    session_option.option = session_header.data();
    session_option.content = session_value.data();

    session_option.next = &port_option;

    // Moonlight merely requires 'server_port=<port>'
    auto port_value = std::format("server_port={}", static_cast<int>(port));

    std::string transport_header {"Transport"};
    port_option.option = transport_header.data();
    port_option.content = port_value.data();

    // Send identifiers that will be echoed in the other connections
    auto connect_data = std::to_string(session.control_connect_data);
    std::string connect_data_header {"X-SS-Connect-Data"};
    std::string ping_payload_header {"X-SS-Ping-Payload"};
    if (type == "control"sv) {
      payload_option.option = connect_data_header.data();
      payload_option.content = connect_data.data();
    } else {
      payload_option.option = ping_payload_header.data();
      payload_option.content = session.av_ping_payload.data();
    }

    port_option.next = &payload_option;

    respond(sock, session, &seqn, 200, "OK", req->sequenceNumber, {});
  }

  /**
   * @brief Parsed ANNOUNCE attributes, mapping each attribute name to its value.
   *
   * The string views refer to storage owned by the original ANNOUNCE payload.
   */
  using announce_args_t = std::unordered_map<std::string_view, std::string_view>;

  /**
   * @brief Parse attribute lines from an RTSP ANNOUNCE payload.
   * @param payload Raw ANNOUNCE payload containing SDP-style attribute lines.
   * @return Map of parsed attribute names and values, backed by the payload storage.
   */
  announce_args_t parse_announce_args(std::string_view payload) {
    std::vector<std::string_view> lines;
    auto whitespace = [](char ch) {
      return ch == '\n' || ch == '\r';
    };

    auto pos = std::begin(payload);
    auto begin = pos;
    while (pos != std::end(payload)) {
      if (whitespace(*pos++)) {
        lines.emplace_back(begin, pos - begin - 1);
        while (pos != std::end(payload) && whitespace(*pos)) {
          ++pos;
        }
        begin = pos;
      }
    }

    announce_args_t args;
    for (auto line : lines) {
      auto type = line.substr(0, 2);
      if (type == "a=") {
        auto separator = line.find(':');
        auto name = line.substr(2, separator - 2);
        auto value = line.substr(separator + 1);
        if (!value.empty() && value.back() == ' ') {
          value.remove_suffix(1);
        }
        args.try_emplace(name, value);
      }
    }
    return args;
  }

  /**
   * @brief Insert default values for optional ANNOUNCE attributes.
   * @param args Parsed ANNOUNCE attributes to populate; existing values are preserved.
   */
  void apply_announce_defaults(announce_args_t &args) {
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
  }

  /**
   * @brief Apply the configured packet-size ceiling to the negotiated stream.
   * @param config Stream configuration whose packet-size limit may be reduced.
   */
  void apply_announce_packet_size_limit(stream::config_t &config) {
    if (!config::stream.packetsize || config::stream.packetsize >= config.packetsize) {
      return;
    }
    if (config::stream.packetsize < config::PACKETSIZE_MIN || config::stream.packetsize > config::PACKETSIZE_MAX) {
      BOOST_LOG(warning) << "packetsize range: ["sv << config::PACKETSIZE_MIN << "-"sv << config::PACKETSIZE_MAX
                         << "] invalid value: "sv << config::stream.packetsize;
      return;
    }
    if (config::stream.packetsize < config::PACKETSIZE_SMALL) {
      BOOST_LOG(info) << "packetsize is small < "sv << config::PACKETSIZE_SMALL << " bytes, reduce bitrate if the stream breaks"sv;
    } else if (config::stream.packetsize > config::PACKETSIZE_LARGE) {
      BOOST_LOG(info) << "packetsize is large > "sv << config::PACKETSIZE_LARGE << " bytes, jumbo frames may be used"sv;
    }
    BOOST_LOG(info) << "packetsize limit: "sv << config.packetsize << " -> "sv << config::stream.packetsize << " bytes"sv;
    config.packetsize = config::stream.packetsize;
  }

  /**
   * @brief Populate stream settings from the parsed ANNOUNCE attributes.
   * @param args Parsed ANNOUNCE attributes, including defaults for optional fields.
   * @param session Launch session providing host-side audio and negotiation state.
   * @param config Stream configuration to populate.
   * @param configuredBitrateKbps Receives the client's configured video bitrate in kbit/s.
   * @return True when all required ANNOUNCE attributes are present and validly parsed;
   *         false when a required attribute is missing or cannot be parsed.
   */
  bool parse_announce_config(const announce_args_t &args, launch_session_t &session, stream::config_t &config, std::int64_t &configuredBitrateKbps) {
    config.audio.flags[audio::config_t::HOST_AUDIO] = session.host_audio;
    try {
      config.audio.channels = (int) util::from_view(args.at("x-nv-audio.surround.numChannels"sv));
      config.audio.mask = (int) util::from_view(args.at("x-nv-audio.surround.channelMask"sv));
      config.audio.packetDuration = (int) util::from_view(args.at("x-nv-aqos.packetDuration"sv));
      config.audio.flags[audio::config_t::HIGH_QUALITY] = util::from_view(args.at("x-nv-audio.surround.AudioQuality"sv));
      config.controlProtocolType = (int) util::from_view(args.at("x-nv-general.useReliableUdp"sv));
      config.packetsize = (int) util::from_view(args.at("x-nv-video[0].packetSize"sv));
      config.minRequiredFecPackets = (int) util::from_view(args.at("x-nv-vqos[0].fec.minRequiredFecPackets"sv));
      config.mlFeatureFlags = (int) util::from_view(args.at("x-ml-general.featureFlags"sv));
      config.audioQosType = (int) util::from_view(args.at("x-nv-aqos.qosTrafficType"sv));
      config.videoQosType = (int) util::from_view(args.at("x-nv-vqos[0].qosTrafficType"sv));
      config.encryptionFlagsEnabled = (uint32_t) util::from_view(args.at("x-ss-general.encryptionEnabled"sv));
      if (util::from_view(args.at("x-nv-general.featureFlags"sv)) & 0x20) {
        config.encryptionFlagsEnabled |= SS_ENC_AUDIO;
      }

      apply_announce_packet_size_limit(config);

      config.monitor.height = (int) util::from_view(args.at("x-nv-video[0].clientViewportHt"sv));
      config.monitor.width = (int) util::from_view(args.at("x-nv-video[0].clientViewportWd"sv));

      // Optionally cap the encode resolution below what the client requested: encoder latency
      // scales with pixel count, and the capture backend already scales to the encode resolution.
      config::cap_stream_resolution(config.monitor.width, config.monitor.height);
      config.monitor.framerate = (int) util::from_view(args.at("x-nv-video[0].maxFPS"sv));
      config.monitor.framerateX100 = (int) util::from_view(args.at("x-nv-video[0].clientRefreshRateX100"sv));
      if (config.monitor.framerateX100 > 0) {
        double fps_strict = config.monitor.framerateX100 / 100.0;
        double ratio = fps_strict / config.monitor.framerate;
        if (ratio < 0.99 || ratio > 1.01) {
          config.monitor.framerateX100 = 0;
        }
      }
      config.monitor.bitrate = (int) util::from_view(args.at("x-nv-vqos[0].bw.maximumBitrateKbps"sv));
      config.monitor.slicesPerFrame = (int) util::from_view(args.at("x-nv-video[0].videoEncoderSlicesPerFrame"sv));
      config.monitor.numRefFrames = (int) util::from_view(args.at("x-nv-video[0].maxNumReferenceFrames"sv));
      config.monitor.encoderCscMode = (int) util::from_view(args.at("x-nv-video[0].encoderCscMode"sv));
      config.monitor.videoFormat = (int) util::from_view(args.at("x-nv-vqos[0].bitStreamFormat"sv));
      config.monitor.dynamicRange = (int) util::from_view(args.at("x-nv-video[0].dynamicRangeMode"sv));
      config.monitor.chromaSamplingType = (int) util::from_view(args.at("x-ss-video[0].chromaSamplingType"sv));
      config.monitor.enableIntraRefresh = (int) util::from_view(args.at("x-ss-video[0].intraRefresh"sv));
      configuredBitrateKbps = util::from_view(args.at("x-ml-video.configuredBitrateKbps"sv));
    } catch (std::out_of_range &) {
      return false;
    }
    return true;
  }

  /**
   * @brief Select the audio codec accepted by the client for this ANNOUNCE.
   * @param config Stream configuration containing the client's audio settings.
   * @param session Launch session containing the offered codec and encoder state.
   * @param args Parsed ANNOUNCE attributes used to determine client acceptance.
   * @return Selected Dolby codec, or Opus when Dolby negotiation is not supported.
   */
  audio::dolby_codec_e negotiate_announce_audio(stream::config_t &config, launch_session_t &session, const announce_args_t &args) {
    const auto audio_accept = args.find("x-ss-audio-codec-accept"sv);
    const std::string_view accepted_audio_codec = audio_accept == args.end() ? std::string_view {} : audio_accept->second;
    const bool client_accepted_audio_codec =
      !session.audio_negotiation.codec_offered.empty() &&
      audio_accept != args.end() &&
      audio_accept->second == session.audio_negotiation.codec_offered;
    const bool ac3_encoder_available = session.audio_negotiation.codec_offered == "AC3"sv && audio::ac3_available();
    const bool eac3_encoder_available = session.audio_negotiation.codec_offered == "EAC3"sv && audio::eac3_available();
    const bool selected_encoder_available = ac3_encoder_available || eac3_encoder_available;
    const bool supported_dolby_channel_count = config.audio.channels == 2 || config.audio.channels == 6;
    const bool high_quality_audio_requested = config.audio.flags[audio::config_t::HIGH_QUALITY];
    const auto selected_audio_codec = audio::configure_dolby_audio(
      config.audio,
      session.audio_negotiation.codec_offered,
      accepted_audio_codec,
      ac3_encoder_available,
      eac3_encoder_available,
      high_quality_audio_requested
    );

    if (config::audio.format != "opus"sv && session.audio_negotiation.codec_offered.empty()) {
      BOOST_LOG(warning) << "Dolby audio format ["sv << config::audio.format
                         << "] was selected, but its compatible FFmpeg encoder is unavailable; using Opus"sv;
    } else if (!session.audio_negotiation.codec_offered.empty() && !client_accepted_audio_codec) {
      BOOST_LOG(info) << "Client did not accept "sv << session.audio_negotiation.codec_offered << "; falling back to Opus"sv;
    } else if (client_accepted_audio_codec && !selected_encoder_available) {
      BOOST_LOG(warning) << "The selected Dolby encoder is no longer available; falling back to Opus"sv;
    } else if (client_accepted_audio_codec && !supported_dolby_channel_count) {
      BOOST_LOG(info) << "The selected Dolby encoder does not support the requested channel count ["
                      << config.audio.channels << "]; falling back to Opus"sv;
    }

    if (selected_audio_codec != audio::dolby_codec_e::opus) {
      const auto codec_name = selected_audio_codec == audio::dolby_codec_e::eac3 ? "E-AC-3"sv : "AC-3"sv;
      const auto bitrate_kbps = audio::dolby_bitrate_kbps(
        config.audio.use_eac3,
        config.audio.high_quality_dolby,
        config.audio.channels
      );
      BOOST_LOG(info) << "Using "sv << codec_name << " audio: "sv << config.audio.channels
                      << " channels, 48 kHz, "sv << bitrate_kbps << " kbit/s"sv;
    }
    return selected_audio_codec;
  }

  /**
   * @brief Apply and validate the client's custom surround-channel mapping.
   * @param audio_config Audio configuration whose custom layout and enable flag are updated.
   * @param surround_params Client-provided channel, stream, coupling, and mapping values.
   */
  void apply_announce_surround_params(audio::config_t &audio_config, std::string_view surround_params) {
    if (surround_params.length() <= 3) {
      return;
    }
    const std::uint8_t channels = surround_params[0] - '0';
    const std::uint8_t streams = surround_params[1] - '0';
    const std::uint8_t coupled_streams = surround_params[2] - '0';
    bool valid = (channels == 6 || channels == 8) &&
                 channels == audio_config.channels &&
                 streams + coupled_streams == channels &&
                 surround_params.length() == channels + 3;
    if (valid) {
      audio_config.customStreamParams.channelCount = channels;
      audio_config.customStreamParams.streams = streams;
      audio_config.customStreamParams.coupledStreams = coupled_streams;
      for (std::uint8_t i = 0; i < channels; i++) {
        audio_config.customStreamParams.mapping[i] = surround_params[i + 3] - '0';
        if (audio_config.customStreamParams.mapping[i] >= channels) {
          valid = false;
          break;
        }
      }
    }
    audio_config.flags[audio::config_t::CUSTOM_SURROUND_PARAMS] = valid;
  }

  /**
   * @brief Apply ANNOUNCE audio options that depend on RTSP request headers.
   * @param config Stream configuration whose audio flags and layout are updated.
   * @param session Launch session providing surround and continuous-audio settings.
   * @param request_options Linked list of RTSP request options.
   */
  void configure_announce_audio(stream::config_t &config, const launch_session_t &session, POPTION_ITEM request_options) {
    if (config.audio.channels == 2) {
      for (auto request_option = request_options; request_option != nullptr; request_option = request_option->next) {
        if ("Host"sv == request_option->option) {
          std::string_view content {request_option->content};
          BOOST_LOG(debug) << "Found Host: "sv << content;
          config.audio.flags[audio::config_t::HIGH_QUALITY] = !content.contains("0.0.0.0"sv);
        }
      }
    } else {
      apply_announce_surround_params(config.audio, session.surround_params);
    }

    if (config.audio.use_ac3 || config.audio.use_eac3) {
      config.audio.flags[audio::config_t::CUSTOM_SURROUND_PARAMS] = false;
    }
    if (session.audio_negotiation.continuous_audio) {
      BOOST_LOG(info) << "Client requested continuous audio"sv;
      config.audio.flags[audio::config_t::CONTINUOUS_AUDIO] = true;
    }
  }

  /**
   * @brief Reserve bandwidth for audio and protocol overhead in the configured bitrate.
   * @param config Stream configuration whose video bitrate is adjusted.
   * @param configuredBitrateKbps Client-configured aggregate bitrate in kbit/s; zero leaves it unchanged.
   */
  void adjust_announce_bitrate(stream::config_t &config, std::int64_t configuredBitrateKbps) {
    if (!configuredBitrateKbps) {
      return;
    }
    BOOST_LOG(debug) << "Client configured bitrate is "sv << configuredBitrateKbps << " Kbps"sv;
    if (config::stream.fec_percentage <= 80) {
      configuredBitrateKbps /= 100.f / (100 - config::stream.fec_percentage);
    }
    int audioBitrateAdjustment {};
    if (config.audio.use_ac3 || config.audio.use_eac3) {
      audioBitrateAdjustment = audio::dolby_bitrate_kbps(
        config.audio.use_eac3,
        config.audio.high_quality_dolby,
        config.audio.channels
      );
    } else {
      audioBitrateAdjustment = (config.audio.flags[audio::config_t::HIGH_QUALITY] ? 256 : 96) * config.audio.channels;
    }
    configuredBitrateKbps -= std::min((std::int64_t) audioBitrateAdjustment, configuredBitrateKbps / 5);
    configuredBitrateKbps -= std::min((std::int64_t) 500, configuredBitrateKbps / 10);
    BOOST_LOG(debug) << "Final adjusted video encoding bitrate is "sv << configuredBitrateKbps << " Kbps"sv;
    config.monitor.bitrate = (int) configuredBitrateKbps;
  }

  /**
   * @brief Handle RTSP ANNOUNCE requests from the client.
   *
   * @param rtsp_server RTSP server instance handling the request.
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_announce(rtsp_server_t *rtsp_server, tcp::socket &sock, launch_session_t &session, const msg_t &req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    std::string cseq_header {"CSeq"};
    option.option = cseq_header.data();

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = seqn_str.data();

    std::string_view payload {req->payload, (size_t) req->payloadLength};
    auto args = parse_announce_args(payload);
    apply_announce_defaults(args);

    stream::config_t config;

    std::int64_t configuredBitrateKbps {};
    if (!parse_announce_config(args, session, config, configuredBitrateKbps)) {
      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    const auto selected_audio_codec = negotiate_announce_audio(config, session, args);

    configure_announce_audio(config, session, req->options);

    adjust_announce_bitrate(config, configuredBitrateKbps);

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

    auto stream_session = stream::session::alloc(config, session);
    rtsp_server->insert(stream_session);

    if (stream::session::start(*stream_session, sock.remote_endpoint().address().to_string())) {
      BOOST_LOG(error) << "Failed to start a streaming session"sv;

      rtsp_server->remove(stream_session);
      respond(sock, session, &option, 500, "Internal Server Error", req->sequenceNumber, {});
      return;
    }

    respond_announce_success(sock, session, req->sequenceNumber, selected_audio_codec, config.audio.high_quality_dolby);
  }

  /**
   * @brief Handle RTSP PLAY requests and start streaming.
   *
   * @param sock Socket used to read or write the protocol message.
   * @param session Active streaming or pairing session for the request.
   * @param req Parsed RTSP request being handled.
   */
  void cmd_play(rtsp_server_t *, tcp::socket &sock, launch_session_t &session, const msg_t &req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    std::string cseq_header {"CSeq"};
    option.option = cseq_header.data();

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = seqn_str.data();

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
