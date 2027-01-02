/**
 * @file tests/unit/test_nvhttp_https.cpp
 * @brief Exercise the GameStream HTTPS server, display controls and application asset endpoint.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <boost/property_tree/xml_parser.hpp>
#include <display_device/types.h>
#include <Simple-Web-Server/client_https.hpp>

#ifdef _WIN32
  // lib includes
  #include <Windows.h>
#endif

// local includes
#include <src/config.h>
#include <src/crypto.h>
#include <src/nvhttp.h>
#include <src/process.h>
#include <src/utility.h>
#include <src/uuid.h>
#include <src/video.h>
#include <src/video_capture_groups.h>

namespace {
  using namespace std::chrono_literals;
  using boost::asio::ip::tcp;
  namespace fs = std::filesystem;

  /**
   * @brief Run real HTTPS callbacks against an isolated loopback listener.
   */
  struct NvhttpHttpsTest: BaseTest {
    /**
     * @brief Create credentials and start the production HTTPS accept handler.
     */
    void SetUp() override {
      BaseTest::SetUp();
      const auto credentials = crypto::gen_creds("Sunshine HTTPS test", 2048);
      const auto prefix = "https-" + uuid_util::uuid_t::generate().string();
      certificate_file = fs::path {SUNSHINE_TEST_BIN_DIR} / (prefix + "-cert.pem");
      private_key_file = fs::path {SUNSHINE_TEST_BIN_DIR} / (prefix + "-key.pem");
      std::ofstream {certificate_file} << credentials.x509;
      std::ofstream {private_key_file} << credentials.pkey;

      server = nvhttp::test_support::make_https_server(certificate_file.string(), private_key_file.string(), handler_scope, verify_clients);
      server->io_service = std::make_shared<boost::asio::io_context>();
      server->config.address = "127.0.0.1";
      server->config.port = 0;
      server->start([this](unsigned short assigned_port) {
        port = assigned_port;
      });
      server->io_service->poll();
      ASSERT_NE(port, 0);
    }

    /**
     * @brief Drain canceled callbacks and remove the generated credentials.
     */
    void TearDown() override {
      if (server) {
        server->stop();
        server->io_service->restart();
        server->io_service->poll();
        server.reset();
      }
      std::error_code cleanup_error;
      std::filesystem::remove(certificate_file, cleanup_error);
      std::filesystem::remove(private_key_file, cleanup_error);
      BaseTest::TearDown();
    }

    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;  ///< Server running production accept and handshake callbacks.
    std::shared_ptr<SimpleWeb::ScopeRunner> handler_scope;  ///< Guard used by the server destructor.
    unsigned short port = 0;  ///< Assigned loopback port.
    bool verify_clients = false;  ///< Require mutual TLS for session ownership tests.
    std::filesystem::path certificate_file;  ///< Generated server certificate.
    std::filesystem::path private_key_file;  ///< Generated server private key.
  };

  /**
   * @brief A client that keeps its socket open after a response must not delay the next client.
   */
  TEST_F(NvhttpHttpsTest, ServesNextClientWhileFirstHasNotRepliedToTlsShutdown) {
    server->resource["^/ping$"]["GET"] = [](auto response, auto) {
      response->write("ok");
    };
    std::jthread server_thread {[this]() {
      server->io_service->run();
    }};
    auto stop_io = util::fail_guard([this]() {
      server->io_service->stop();
    });

    // Keep both clients alive until the second response arrives. Each requests a server-side
    // close, then stops processing TLS as soon as it has read the complete HTTP response.
    const auto address = std::format("127.0.0.1:{}", port);
    SimpleWeb::Client<SimpleWeb::HTTPS> first {address, false};
    SimpleWeb::Client<SimpleWeb::HTTPS> second {address, false};
    for (auto *client : {&first, &second}) {
      client->io_service = std::make_shared<boost::asio::io_context>();
      std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>::Response> response;
      SimpleWeb::error_code request_error;
      client->request("GET", "/ping", "", {{"Connection", "close"}}, [&](auto result, const auto &ec) {
        response = std::move(result);
        request_error = ec;
        client->io_service->stop();
      });
      client->io_service->run_for(5s);

      ASSERT_TRUE(response) << "Timed out waiting for the " << (client == &first ? "first" : "second") << " client";
      ASSERT_FALSE(request_error) << request_error.message();
      EXPECT_EQ(response->content.string(), "ok");
    }
  }

  /**
   * @brief Check that HTTPS callbacks retain the server's lifetime guard.
   */
  struct HttpsHandlerLifetimeTest: NvhttpHttpsTest {
    /**
     * @brief Stop the server and join the thread waiting for its callback guard.
     */
    void TearDown() override {
      NvhttpHttpsTest::TearDown();
      if (stop_thread.joinable()) {
        stop_thread.join();
      }
    }

    /**
     * @brief Check that stopping the scope runner waits until the error callback exits.
     *
     * @param callback_error Error delivered by the real accept or TLS handshake operation.
     */
    void check_handler_guard(const boost::system::error_code &callback_error) {
      EXPECT_TRUE(callback_error);
      ++error_callbacks;
      std::promise<void> stopping;
      auto stopping_future = stopping.get_future();
      std::promise<void> stopped;
      stopped_future = stopped.get_future();
      stop_thread = std::jthread([this, stopping = std::move(stopping), stopped = std::move(stopped)]() mutable {
        stopping.set_value();
        handler_scope->stop();
        stopped.set_value();
      });
      stopping_future.wait();
      EXPECT_EQ(stopped_future.wait_for(50ms), std::future_status::timeout);
    }

    std::jthread stop_thread;  ///< Concurrent attempt to stop the handler scope.
    std::future<void> stopped_future;  ///< Signals that all callback guards have been released.
    int error_callbacks = 0;  ///< Number of errors delivered while testing a handler.
  };

  /**
   * @brief Canceling a pending accept holds the server guard through its error callback.
   */
  TEST_F(HttpsHandlerLifetimeTest, AcceptErrorRetainsGuardUntilCallbackReturns) {
    server->on_error = [this](auto, const auto &callback_error) {
      check_handler_guard(callback_error);
    };
    server->stop();
    server->io_service->run_for(2s);
    ASSERT_EQ(error_callbacks, 1);
    ASSERT_TRUE(stopped_future.valid());
    EXPECT_EQ(stopped_future.wait_for(2s), std::future_status::ready);
  }

  /**
   * @brief A failed TLS handshake holds the server guard through its error callback.
   */
  TEST_F(HttpsHandlerLifetimeTest, HandshakeErrorRetainsGuardUntilCallbackReturns) {
    server->on_error = [this](auto, const auto &callback_error) {
      check_handler_guard(callback_error);
    };
    boost::asio::io_context client_io;
    tcp::socket client {client_io};
    client.connect({boost::asio::ip::address_v4::loopback(), port});
    client.close();
    server->io_service->run_for(2s);
    ASSERT_EQ(error_callbacks, 1);
    ASSERT_TRUE(stopped_future.valid());
    EXPECT_EQ(stopped_future.wait_for(2s), std::future_status::ready);
  }

  /**
   * @brief A stopped server scope prevents a canceled accept from dispatching an error.
   */
  TEST_F(HttpsHandlerLifetimeTest, StoppedScopeSkipsAcceptCallback) {
    server->on_error = [this](auto, const auto &) {
      ++error_callbacks;
    };
    handler_scope->stop();
    server->stop();
    server->io_service->run_for(2s);
    EXPECT_EQ(error_callbacks, 0);
  }

  /**
   * @brief A stopped server scope prevents an outstanding handshake from dispatching an error.
   */
  TEST_F(HttpsHandlerLifetimeTest, StoppedScopeSkipsHandshakeCallback) {
    server->on_error = [this](auto, const auto &) {
      ++error_callbacks;
    };
    boost::asio::io_context client_io;
    tcp::socket client {client_io};
    client.connect({boost::asio::ip::address_v4::loopback(), port});
    server->io_service->poll();
    handler_scope->stop();
    client.close();
    server->io_service->run_for(2s);
    EXPECT_EQ(error_callbacks, 0);
  }

  /**
   * @brief Require client certificates on the loopback listener.
   */
  struct PairedDisplayTest: NvhttpHttpsTest {
    void SetUp() override {
      verify_clients = true;
      NvhttpHttpsTest::SetUp();
    }
  };

  /**
   * @brief Keep session ownership tied to the requesting connection after a second client connects.
   */
  TEST_F(PairedDisplayTest, InterleavedClientsKeepTheirOwnIdentityAndNeedAnActiveStream) {
    const bool fresh = config::sunshine.flags[config::flag::FRESH_STATE];
    config::sunshine.flags[config::flag::FRESH_STATE] = true;
    nvhttp::test_support::reset_client_state();
    auto reset = util::fail_guard([fresh]() {
      nvhttp::test_support::reset_client_state();
      config::sunshine.flags[config::flag::FRESH_STATE] = fresh;
    });
    const auto address = std::format("127.0.0.1:{}", port);
    const auto client = [this, &address](const std::string &name) {
      const auto credentials = crypto::gen_creds(name, 2048);
      const auto cert = certificate_file.string() + name;
      const auto key = private_key_file.string() + name;
      auto cleanup = util::fail_guard([&cert, &key]() {
        std::error_code ec;
        fs::remove(cert, ec);
        fs::remove(key, ec);
      });
      std::ofstream {cert} << credentials.x509;
      std::ofstream {key} << credentials.pkey;
      EXPECT_FALSE(nvhttp::test_support::add_client(name, credentials.x509, true).empty());
      auto peer = std::make_unique<SimpleWeb::Client<SimpleWeb::HTTPS>>(address, false, cert, key);
      peer->config.timeout = 5;
      peer->config.timeout_connect = 5;
      return peer;
    };
    const auto first = client("first");
    const auto second = client("second");
    std::jthread server_thread {[this]() {
      server->io_service->run();
    }};
    auto stop_io = util::fail_guard([this, &first, &second]() {
      first->stop();
      second->stop();
      server->io_service->stop();
    });
    const std::string path = "/session-owner?appid=1&rikeyid=1&rikey=00112233445566778899AABBCCDDEEFF";
    EXPECT_EQ(first->request("GET", path)->content.string(), "first");
    EXPECT_EQ(second->request("GET", path)->content.string(), "second");
    EXPECT_EQ(first->request("GET", path)->content.string(), "first");
    const auto denied = second->request("GET", "/displaylist")->content.string();
    EXPECT_NE(denied.find("status_code=\"403\""), std::string::npos);
  }

  /**
   * @brief The listener must never disclose or switch displays for a request without a streaming peer.
   */
  TEST_F(NvhttpHttpsTest, RejectsDisplayRequestsWithoutAClientCertificate) {
    std::jthread server_thread {[this]() {
      server->io_service->run();
    }};
    auto stop_io = util::fail_guard([this]() {
      server->io_service->stop();
    });
    for (const auto &[method, path] : std::vector<std::pair<std::string, std::string>> {
           {"GET", "/displaylist"},
           {"POST", "/switchdisplay?name=Internal"}
         }) {
      SimpleWeb::Client<SimpleWeb::HTTPS> client {std::format("127.0.0.1:{}", port), false};
      client.config.timeout_connect = 5;
      client.config.timeout = 5;
      std::istringstream body {client.request(method, path)->content.string()};
      boost::property_tree::ptree reply;
      boost::property_tree::read_xml(body, reply);
      EXPECT_EQ(reply.get<int>("root.<xmlattr>.status_code"), 403);
      EXPECT_FALSE(reply.get_child_optional("root.Display"));
      EXPECT_FALSE(reply.get_child_optional("root.Queued"));
    }
  }

  /**
   * @brief Capture names, not library enumeration order or hardware identifiers, define the list.
   */
  TEST(GameStreamDisplayTest, MatchesGeometryBySelectorAndEscapesLabels) {
    video::display_switch_state_t switches;
    video::encoder_t encoder {};
    EXPECT_EQ(nvhttp::display_list(switches, {}).get<int>("root.<xmlattr>.status_code"), 503);
    switches.start_worker();
    switches.publish(encoder, {"Left", "Other"}, 0);
    display_device::EnumeratedDevice device;
    device.m_device_id = "private-id";
    device.m_display_name = "Left";
    device.m_friendly_name = "Work & Play";
    auto &info = device.m_info.emplace();
    info.m_origin_point = {-1920, 0};
    info.m_resolution = {1920, 1080};
    info.m_primary = true;
    const auto tree = nvhttp::display_list(switches, {{}, device});
    std::ostringstream xml;
    boost::property_tree::write_xml(xml, tree);
    EXPECT_EQ(xml.str().find("private-id"), std::string::npos);
    EXPECT_NE(xml.str().find("Work &amp; Play"), std::string::npos);
    const auto &root = tree.get_child("root");
    EXPECT_EQ(root.get<int>("<xmlattr>.status_code"), 200);
    ASSERT_EQ(root.count("Display"), 2);
    const auto &left = root.get_child("Display");
    EXPECT_EQ(left.get<std::string>("Name"), "Left");
    EXPECT_EQ(left.get<int>("Active"), 1);
    EXPECT_EQ(left.get<int>("X"), -1920);
    EXPECT_EQ(left.get<int>("Y"), 0);
    EXPECT_EQ(left.get<int>("Width"), 1920);
    EXPECT_EQ(left.get<int>("Height"), 1080);
    EXPECT_EQ(left.get<int>("Primary"), 1);
    const auto &other = root.back().second;
    EXPECT_EQ(other.get<std::string>("Name"), "Other");
    EXPECT_EQ(other.get<int>("Active"), 0);
    EXPECT_FALSE(other.get_optional<int>("Width"));
    switches.withdraw(encoder);
    switches.stop_worker();
  }

  /**
   * @brief A request needs exactly one nonempty selector from the live capture list.
   */
  TEST(GameStreamDisplayTest, ValidatesSwitchRequestsBeforeQueueing) {
    video::display_switch_state_t switches;
    video::encoder_t encoder {};
    switches.start_worker();
    switches.publish(encoder, {"Internal", "HDMI & DP"}, 0);
    for (const auto *query : {"", "name=", "name=Internal&name=Internal"}) {
      const auto reply = nvhttp::switch_display(switches, SimpleWeb::QueryString::parse(query));
      EXPECT_EQ(reply.get<int>("root.<xmlattr>.status_code"), 400);
    }
    const auto missing = nvhttp::switch_display(switches, {{"name", "gone"}});
    EXPECT_EQ(missing.get<int>("root.<xmlattr>.status_code"), 404);
    EXPECT_EQ(missing.get<int>("root.Queued"), 0);
    auto mailbox = std::make_shared<safe::mail_raw_t>();
    const auto event = mailbox->event<int>("monitor");
    EXPECT_EQ(switches.poll(event).generation, 0);
    const auto accepted = nvhttp::switch_display(switches, SimpleWeb::QueryString::parse("name=HDMI%20%26%20DP"));
    EXPECT_EQ(accepted.get<int>("root.<xmlattr>.status_code"), 200);
    EXPECT_EQ(accepted.get<int>("root.Queued"), 1);
    const auto pending = switches.poll(event);
    ASSERT_TRUE(pending.name);
    EXPECT_EQ(*pending.name, "HDMI & DP");
    switches.withdraw(encoder);
    switches.stop_worker();
  }

  /**
   * @brief Serve test images through the production HTTPS handler, preserving any existing fallback image.
   */
  struct AppAssetTest: NvhttpHttpsTest {
    /**
     * @brief Start the server and isolate the app registry and fallback image.
     */
    void SetUp() override {
      ASSERT_NO_FATAL_FAILURE(NvhttpHttpsTest::SetUp());
      original_apps.swap(proc::proc.get_apps());
      apps_saved = true;

      const auto fixture_dir = fs::path {SUNSHINE_TEST_BIN_DIR} / ("appasset-" + uuid_util::uuid_t::generate().string());
      ASSERT_TRUE(fs::create_directory(fixture_dir));
      scratch = fixture_dir;
      fs::create_directories(fallback.parent_path());
      if (fs::exists(fs::symlink_status(fallback))) {
        fs::rename(fallback, scratch / "original.png");
        fallback_saved = true;
      }
      fallback_isolated = true;
    }

    /**
     * @brief Restore the original fallback and app registry and remove test files.
     */
    void TearDown() override {
      if (apps_saved) {
        original_apps.swap(proc::proc.get_apps());
      }
      std::error_code ec;
      if (fallback_isolated) {
        fs::remove(fallback, ec);
        EXPECT_FALSE(ec) << ec.message();
      }
      if (fallback_saved) {
        fs::rename(scratch / "original.png", fallback, ec);
        EXPECT_FALSE(ec) << ec.message();
      }
      if (!scratch.empty() && !ec) {
        fs::remove_all(scratch, ec);
        EXPECT_FALSE(ec) << ec.message();
      }
      NvhttpHttpsTest::TearDown();
    }

    /**
     * @brief Configure an application with the given cover image.
     * @param path Path to the configured PNG.
     */
    void configure_image(const fs::path &path) {
      proc::ctx_t app;
      app.id = "1";
      app.image_path = path.string();
      proc::proc.get_apps().push_back(std::move(app));
    }

    /**
     * @brief Check the response status, framing and payload over HTTPS.
     * @param status Expected HTTP status line after the version.
     * @param body Expected response bytes.
     */
    void expect_asset(std::string_view status, std::string_view body = {}) {
      std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>::Response> response;
      SimpleWeb::error_code request_error;
      SimpleWeb::Client<SimpleWeb::HTTPS> client {std::format("127.0.0.1:{}", port), false};
      client.io_service = std::make_shared<boost::asio::io_context>();
      client.config.timeout_connect = 5;
      client.config.timeout = 5;
      std::jthread server_thread {[this]() {
        server->io_service->run();
      }};
      auto stop_io = util::fail_guard([&]() {
        client.stop();
        server->io_service->stop();
      });
      client.request("GET", "/appasset?appid=1", {}, [&](auto result, const auto &ec) {
        response = std::move(result);
        request_error = ec;
        client.io_service->stop();
      });
      client.io_service->run_for(6s);

      ASSERT_TRUE(response) << "Timed out waiting for an app asset response";
      ASSERT_FALSE(request_error) << request_error.message();
      EXPECT_EQ(response->status_code, status);
      const auto length = response->header.find("Content-Length");
      ASSERT_NE(length, response->header.end());
      EXPECT_EQ(length->second, std::to_string(body.size()));
      EXPECT_EQ(response->content.string(), body);
      if (!body.empty()) {
        const auto type = response->header.find("Content-Type");
        ASSERT_NE(type, response->header.end());
        EXPECT_EQ(type->second, "image/png");
      }
    }

    static constexpr std::string_view png {"\x{89}PNG\r\n\x{1a}\n\x{00}image", 14};  ///< PNG signature followed by binary fixture bytes.
    const fs::path fallback {DEFAULT_APP_IMAGE_PATH};  ///< Default image in the test asset directory.
    fs::path scratch;  ///< Private fixture directory.
    std::vector<proc::ctx_t> original_apps;  ///< App registry before setup.
    bool apps_saved = false;  ///< Whether setup swapped out the app registry.
    bool fallback_saved = false;  ///< Whether setup moved an existing fallback into the fixture directory.
    bool fallback_isolated = false;  ///< Whether setup is free to use the fallback path.
  };

  /**
   * @brief Return a framed 404 when the configured and fallback images are missing.
   */
  TEST_F(AppAssetTest, MissingFallbackReturnsNotFound) {
    configure_image(scratch / "missing.png");
    expect_asset("404 Not Found");
  }

  /**
   * @brief Preserve a valid custom cover's content type, length and bytes.
   */
  TEST_F(AppAssetTest, ServesReadableCustomImage) {
    const auto image = scratch / "cover.png";
    ASSERT_TRUE((std::ofstream {image, std::ios::binary} << png));
    configure_image(image);
    expect_asset("200 OK", png);
  }

  /**
   * @brief Return a framed 500 when the fallback path names a directory.
   */
  TEST_F(AppAssetTest, RejectsNonRegularFallback) {
    ASSERT_TRUE(fs::create_directory(fallback));
    expect_asset("500 Internal Server Error");
  }

  /**
   * @brief Return a framed 500 when the fallback exists but cannot be opened.
   */
  TEST_F(AppAssetTest, RejectsUnreadableFallback) {
    ASSERT_TRUE((std::ofstream {fallback, std::ios::binary} << png));
#ifdef _WIN32
    const auto lock = CreateFileW(fallback.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    auto release_lock = util::fail_guard([lock]() {
      CloseHandle(lock);
    });
#else
    fs::permissions(fallback, fs::perms::none);
    if (std::ifstream {fallback, std::ios::binary}) {
      GTEST_SKIP() << "The test process can read files with no permissions";
    }
#endif
    expect_asset("500 Internal Server Error");
  }

#ifndef _WIN32
  /**
   * @brief Use the default cover when the configured path cannot be resolved.
   */
  TEST_F(AppAssetTest, UsesFallbackWhenCustomLookupFails) {
    const auto image = scratch / "loop.png";
    fs::create_symlink(image.filename(), image);
    ASSERT_TRUE((std::ofstream {fallback, std::ios::binary} << png));
    configure_image(image);
    expect_asset("200 OK", png);
  }

  /**
   * @brief Return 500 when looking up the fallback fails with a filesystem error.
   */
  TEST_F(AppAssetTest, ReportsFallbackLookupError) {
    fs::create_symlink(fallback.filename(), fallback);
    expect_asset("500 Internal Server Error");
  }
#endif
}  // namespace
