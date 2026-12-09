/**
 * @file tests/unit/test_nvhttp_https.cpp
 * @brief Exercise the GameStream HTTPS server and its application asset endpoint.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <boost/process/v1.hpp>
#include <Simple-Web-Server/client_https.hpp>

#ifdef _WIN32
  // lib includes
  #include <Windows.h>
#endif

// local includes
#include <src/crypto.h>
#include <src/nvhttp.h>
#include <src/process.h>
#include <src/rtsp.h>
#include <src/utility.h>
#include <src/uuid.h>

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

      server = nvhttp::test_support::make_https_server(certificate_file.string(), private_key_file.string(), handler_scope);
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

    /**
     * @brief Send one HTTPS GET request to the production handler.
     *
     * @param target Request target including any query string.
     * @param request_error Error reported by the client.
     * @return Response, or an empty pointer when the request failed.
     */
    std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>::Response> request(std::string_view target, SimpleWeb::error_code &request_error) {
      std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>::Response> response;
      SimpleWeb::Client<SimpleWeb::HTTPS> client {std::format("127.0.0.1:{}", port), false};
      client.io_service = std::make_shared<boost::asio::io_context>();
      client.config.timeout_connect = 5;
      client.config.timeout = 5;
      std::jthread server_thread {[this]() {
        server->io_service->run();
      }};
      auto stop_io = util::fail_guard([&]() {
        // The server waits for its peer during TLS shutdown. Close the client before joining.
        client.stop();
        server->io_service->stop();
      });
      client.request("GET", std::string {target}, {}, [&](auto result, const auto &ec) {
        response = std::move(result);
        request_error = ec;
        client.io_service->stop();
      });
      client.io_service->run_for(6s);

      return response;
    }

    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;  ///< Server running production accept and handshake callbacks.
    std::shared_ptr<SimpleWeb::ScopeRunner> handler_scope;  ///< Guard used by the server destructor.
    unsigned short port = 0;  ///< Assigned loopback port.
    std::filesystem::path certificate_file;  ///< Generated server certificate.
    std::filesystem::path private_key_file;  ///< Generated server private key.
  };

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
   * @brief Serve test images through the production HTTPS handler, preserving any existing fallback image.
   */
  struct AppAssetTest: NvhttpHttpsTest {
    /**
     * @brief Start the server and isolate the app registry and fallback image.
     */
    void SetUp() override {
      ASSERT_NO_FATAL_FAILURE(NvhttpHttpsTest::SetUp());
      original_apps = proc::proc.get_apps();
      proc::proc.update_apps_and_env(proc::proc_t(boost::this_process::environment(), std::vector<proc::ctx_t> {}));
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
        proc::proc.update_apps_and_env(proc::proc_t(boost::this_process::environment(), std::move(original_apps)));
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
      auto apps = proc::proc.get_apps();
      proc::ctx_t app;
      app.id = "1";
      app.image_path = path.string();
      apps.push_back(std::move(app));
      proc::proc.update_apps_and_env(proc::proc_t(boost::this_process::environment(), std::move(apps)));
    }

    /**
     * @brief Check the response status, framing and payload over HTTPS.
     * @param status Expected HTTP status line after the version.
     * @param body Expected response bytes.
     */
    void expect_asset(std::string_view status, std::string_view body = {}) {
      SimpleWeb::error_code request_error;
      const auto response = request("/appasset?appid=1", request_error);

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

#ifndef _WIN32
  /**
   * @brief Exercise fixed-output GameStream admission against the real HTTPS handlers.
   *
   * The pending RTSP slot is occupied for every test so the fixed preflight must reject before
   * display preparation, encoder probing, or application execution.
   */
  struct LaunchPreflightTest: NvhttpHttpsTest {
    /**
     * @brief Install a fixed-output app and occupy the pending RTSP slot.
     */
    void SetUp() override {
      ASSERT_NO_FATAL_FAILURE(NvhttpHttpsTest::SetUp());

      saved_proc = std::move(proc::proc);
      proc_saved = true;

      marker = fs::path {SUNSHINE_TEST_BIN_DIR} / ("launch-preflight-" + uuid_util::uuid_t::generate().string());

      std::vector<proc::ctx_t> apps;
      proc::ctx_t fixed;
      fixed.name = "Fixed";
      fixed.id = "42";
      fixed.display_output = "Virtual-TCV";
      fixed.elevated = false;
      fixed.auto_detach = true;
      fixed.wait_all = true;
      fixed.exit_timeout = 5s;
      fixed.working_dir = marker.parent_path().string();
      fixed.prep_cmds.emplace_back(std::format("touch {}", marker.filename().string()), std::string {}, false);
      apps.push_back(std::move(fixed));
      proc::proc = proc::proc_t(boost::this_process::environment(), std::move(apps));

      pending = std::make_shared<rtsp_stream::launch_session_t>();
      pending->id = 0x51a7;
      pending->unique_id = "launch-preflight-test";
      ASSERT_FALSE(rtsp_stream::launch_pending()) << "A previous test left the RTSP opening occupied";
      rtsp_stream::launch_session_raise(pending);
      ASSERT_TRUE(rtsp_stream::launch_pending());

      server->resource["^/launch$"]["GET"] = nvhttp::test_support::launch_https;
      server->resource["^/resume$"]["GET"] = nvhttp::test_support::resume_https;
    }

    /**
     * @brief Release the pending session and restore the process registry.
     */
    void TearDown() override {
      if (pending) {
        rtsp_stream::launch_session_clear(pending->id);
      }
      if (proc_saved) {
        proc::proc.terminate();
        proc::proc = std::move(saved_proc);
      }
      std::error_code cleanup_error;
      std::filesystem::remove(marker, cleanup_error);
      NvhttpHttpsTest::TearDown();
    }

    /**
     * @brief Send one GET request to the production handler and return its response body.
     * @param target Request target including any query string.
     * @return Response body, or an empty string when the request failed.
     */
    std::string get(std::string_view target) {
      SimpleWeb::error_code request_error;
      const auto response = request(target, request_error);

      EXPECT_TRUE(response) << "Timed out waiting for a GameStream response";
      EXPECT_FALSE(request_error) << request_error.message();
      if (!response) {
        return {};
      }

      EXPECT_EQ(response->status_code, "200 OK");
      return response->content.string();
    }

    proc::proc_t saved_proc;  ///< Process registry before the fixture installed its catalog.
    std::shared_ptr<rtsp_stream::launch_session_t> pending;  ///< Session occupying the pending slot.
    fs::path marker;  ///< File created only if execute() runs the fixture app.
    bool proc_saved = false;  ///< Whether saved_proc must be restored.
  };

  /**
   * @brief A busy fixed launch returns Host is busy without reaching application execution.
   *
   * The marker is written by execute()'s prep command, so its absence also proves the rejection
   * preceded the process effects. configure_display() runs earlier than execute() in the handler.
   */
  TEST_F(LaunchPreflightTest, FixedLaunchPreflightPrecedesApplicationExecution) {
    const auto body = get(
      "/launch?appid=42&rikey=00112233445566778899aabbccddeeff&rikeyid=0"
      "&localAudioPlayMode=0&mode=1920x1080x60&corever=1&uniqueid=launch-preflight"
    );

    EXPECT_NE(body.find("status_code=\"503\""), std::string::npos) << body;
    EXPECT_NE(body.find("Host is busy"), std::string::npos) << body;
    EXPECT_FALSE(fs::exists(marker)) << "The busy rejection must happen before any prep command runs";
    EXPECT_EQ(proc::proc.running(), 0);
  }

  /**
   * @brief A busy fixed resume keeps using the executed snapshot after a catalog replacement.
   *
   * The replacement removes the selector from the catalog, so the 503 Host is busy answer proves
   * resume read the active snapshot before deciding whether the single RTSP opening was occupied.
   */
  TEST_F(LaunchPreflightTest, FixedResumeBusyPreflightUsesExecutedSnapshot) {
    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();
    launch_session->width = 1920;
    launch_session->height = 1080;
    launch_session->fps = 60;
    launch_session->gcmap = 0;
    launch_session->surround_info = 2;
    ASSERT_EQ(proc::proc.execute(42, proc::proc.prepare_launch(42), launch_session), 0);
    ASSERT_TRUE(fs::exists(marker)) << "The fixture prep command must create the same marker checked by the launch test";
    ASSERT_EQ(proc::proc.running(), 42);

    std::vector<proc::ctx_t> replaced_apps;
    proc::ctx_t replaced;
    replaced.name = "Replaced";
    replaced.id = "42";
    replaced.elevated = false;
    replaced.auto_detach = true;
    replaced.wait_all = true;
    replaced.exit_timeout = 5s;
    replaced_apps.push_back(std::move(replaced));
    proc::proc.update_apps_and_env(proc::proc_t(boost::this_process::environment(), std::move(replaced_apps)));
    auto replaced_launch = proc::proc.prepare_launch(42);
    ASSERT_TRUE(replaced_launch);
    ASSERT_FALSE(replaced_launch->app.display_output.has_value()) << "The catalog no longer declares a selector";
    ASSERT_EQ(proc::proc.active_display_output(), std::optional<std::string> {"Virtual-TCV"});

    const auto body = get(
      "/resume?rikey=00112233445566778899aabbccddeeff&rikeyid=0"
      "&mode=1920x1080x60&corever=1&uniqueid=resume-preflight"
    );

    EXPECT_NE(body.find("status_code=\"503\""), std::string::npos) << body;
    EXPECT_NE(body.find("Host is busy"), std::string::npos) << body;
    EXPECT_EQ(proc::proc.running(), 42) << "A busy resume must not terminate the running app";
  }
#endif
}  // namespace
