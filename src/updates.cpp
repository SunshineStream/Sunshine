/**
 * @file src/updates.cpp
 * @brief Check the configured update source and GitHub away from the tray thread.
 */

// standard includes
#include <array>
#include <bit>
#include <cstdio>
#include <format>
#include <memory>
#include <mutex>
#include <utility>

// lib includes
#include <curl/curl.h>
#ifdef _WIN32
  #include <fcntl.h>
  #include <io.h>
  #include <Windows.h>
#endif

// local includes
#include "compat/boost_process.h"
#include "config.h"
#include "logging.h"
#include "platform/common.h"
#include "rtsp.h"
#include "sunshine/update_defaults.h"
#include "updates.h"
#include "utility.h"

using namespace std::chrono_literals;

namespace updates {
  namespace {
    /**
     * @brief Access the update monitor shared by the tray and the single worker.
     * @return Monitor for this Sunshine session.
     */
    monitor_t &session_monitor() {
      static monitor_t monitor;
      return monitor;
    }

    /**
     * @brief Limit memory used by release and package metadata.
     * @param data Response bytes from libcurl.
     * @param size Size of each element.
     * @param count Number of elements in the chunk.
     * @param context Destination string.
     * @return Number of bytes consumed or zero to abort the request.
     */
    constexpr curl_write_callback append_response = [](auto data, size_t size, size_t count, auto context) noexcept -> size_t {
      auto &body = *static_cast<std::string *>(context);
      constexpr size_t limit = 2 * 1024 * 1024;
      const auto bytes = size * count;
      if (bytes > limit - body.size()) {
        return 0;
      }
      try {
        body.append(data, bytes);
        return bytes;
      } catch (const std::bad_alloc &) {
        return 0;
      }
    };

    /**
     * @brief Read a bounded release response without following redirects.
     * @param url Fixed metadata endpoint.
     * @return Response body, or an empty string on transport or HTTP failure.
     */
    std::string fetch(const char *url) {
      std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl {curl_easy_init(), &curl_easy_cleanup};
      std::string body;
      if (!curl) {
        return {};
      }
      curl_easy_setopt(curl.get(), CURLOPT_URL, url);
      curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "Sunshine");
      curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 4L);
      curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
      curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, append_response);
      curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &body);
      if (curl_easy_perform(curl.get()) != CURLE_OK) {
        return {};
      }
      long status = 0;
      curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
      if (status != 200) {
        return {};
      }
      return body;
    }

    /**
     * @brief Pass validated release metadata separately from the user's command line.
     * @param command Enabled action for the selected package source.
     * @param tag New Sunshine release tag.
     */
    void run_command(const std::string &command, const std::string &tag) {
      auto env = platf::command_environment();
      env["SUNSHINE_UPDATE_VERSION"] = tag;
      env["SUNSHINE_UPDATE_URL"] = std::format("https://github.com/SunshineStream/Sunshine/releases/tag/{}", tag);
      std::error_code ec;
      auto child = platf::run_command(command, {}, env, nullptr, ec, {.redact_command = true});
      if (ec) {
        BOOST_LOG(warning) << "Could not start update command: " << ec.message();
      } else {
        child.detach();
      }
    }

    /**
     * @brief Wait briefly for a local version probe, interrupting it on shutdown.
     * @param child Non-interactive checker process.
     * @param stop Worker cancellation token.
     * @return True only for a successful exit before the deadline.
     */
    bool probe_succeeded(boost::process::v1::child &child, std::stop_token stop) {
      const auto deadline = std::chrono::steady_clock::now() + 10s;
      std::error_code ec;
      while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
        if (!child.running(ec)) {
          return !ec && child.exit_code() == 0;
        }
        std::this_thread::sleep_for(50ms);
      }
      child.terminate(ec);
      return false;
    }

    /**
     * @brief Check the selected package source alongside GitHub releases.
     * @param stop Cancellation token for shutdown between requests.
     * @return Decision for the current release information.
     */
    result_t check(std::stop_token stop) {
      const auto preview = config::sunshine.notify_pre_releases;
      const auto &source = config::sunshine.updates.source;
      const auto stable = fetch("https://api.github.com/repos/SunshineStream/Sunshine/releases/latest");
      std::optional<std::string> releases;
      if (!stable.empty() && preview && !stop.stop_requested()) {
        releases = fetch("https://api.github.com/repos/SunshineStream/Sunshine/releases?per_page=10");
      }
      std::optional<std::string> package;
      if (source != "github" && !stop.stop_requested()) {
        package = source == "custom" ? custom_version(config::sunshine.updates.check_command, preview, stop) : package_version(source, preview, &fetch, config::update_defaults::cloudsmith_target);
      }
      return session_monitor().evaluate(PROJECT_VERSION, stable, releases, package);
    }

    /**
     * @brief Deliver one check without letting a failed request or callback terminate the worker.
     * @param stop Cancellation token for shutdown.
     * @param manual Whether the user requested feedback even if no new release is available.
     * @param notify Optional tray callback.
     * @param command Enabled update action, or empty to only notify.
     */
    void check_and_notify(std::stop_token stop, bool manual, const notification_cb_t &notify, const std::string &command) noexcept {
      using enum status_e;
      try {
        const auto result = check(stop);
        if (stop.stop_requested()) {
          return;
        }
        if (result.status == failed) {
          BOOST_LOG(warning) << "Could not check for Sunshine updates";
        }
        if (!result.upstream.empty()) {
          BOOST_LOG(info) << "Sunshine " << result.upstream << " is on GitHub. " << (result.status == failed ? "Package check failed." : "Waiting for the selected package source.");
        }
        if (notify && (manual || result.status == available || !result.upstream.empty())) {
          notify(result);
        }
        if (command.empty() || result.tag.empty()) {
          return;
        }
        if (const auto action = session_monitor().take_action(result, command, rtsp_stream::session_count() > 0); !action.empty() && !stop.stop_requested()) {
          run_command(action, result.tag);
        }
      } catch (const std::exception &ex) {
        BOOST_LOG(warning) << "Update check failed: " << ex.what();
      }
    }
  }  // namespace

  std::string custom_version(const std::string &command, bool preview, std::stop_token stop) {
    if (command.empty() || stop.stop_requested()) {
      return {};
    }
    auto env = platf::command_environment();
    env["SUNSHINE_UPDATE_CHANNEL"] = preview ? "beta" : "stable";
    env["SUNSHINE_CURRENT_VERSION"] = PROJECT_VERSION;
    std::error_code ec;
    std::array<char, 64> buffer {};
    constexpr auto close_file = [](std::FILE *file) {
      std::fclose(file);
    };
#ifdef _WIN32
    // A short version string fits in an anonymous pipe. No temporary pathname is needed.
    std::array<int, 2> descriptors {};
    if (_pipe(descriptors.data(), 4096, _O_BINARY) != 0) {
      return {};
    }
    const auto close_reader = util::fail_guard([reader = descriptors[0]]() {
      _close(reader);
    });
    std::unique_ptr<std::FILE, decltype(close_file)> output {_fdopen(descriptors[1], "wb"), close_file};
    if (!output) {
      _close(descriptors[1]);
      return {};
    }
    auto child = platf::run_command(command, {}, env, output.get(), ec, {.redact_command = true, .inherit_job = true});
    if (ec || !probe_succeeded(child, stop)) {
      return {};
    }
    // Peek once after exit. A descendant keeping the pipe open must not block shutdown.
    DWORD count = 0;
    if (!PeekNamedPipe(std::bit_cast<HANDLE>(_get_osfhandle(descriptors[0])), buffer.data(), buffer.size(), &count, nullptr, nullptr) || count == buffer.size()) {
      return {};
    }
#else
    std::unique_ptr<std::FILE, decltype(close_file)> output {std::tmpfile(), close_file};
    if (!output) {
      return {};
    }
    // waitpid(-1) must not collect this child before Boost.Process reads its status.
    const std::scoped_lock lock(platf::child_reaper_mutex());
    auto child = platf::run_command(command, {}, env, output.get(), ec, {.redact_command = true});
    if (ec || !probe_succeeded(child, stop) || std::fseek(output.get(), 0, SEEK_SET) != 0) {
      return {};
    }
    const auto count = std::fread(buffer.data(), 1, buffer.size(), output.get());
    if (count == buffer.size() || std::ferror(output.get())) {
      return {};
    }
#endif
    std::string version(buffer.data(), count);
    version.erase(version.find_last_not_of("\r\n") + 1);
    return version;
  }

  void monitor_t::request() {
    {
      const std::scoped_lock lock(mutex);
      pending = true;
    }
    wake.notify_one();
  }

  bool monitor_t::wait(std::stop_token stop, std::chrono::milliseconds delay) {
    // Register before locking because a prior stop request invokes the callback immediately.
    const std::stop_callback on_stop(stop, [this]() {
      // Synchronize with the predicate so a stop between the check and the wait cannot be lost.
      const std::scoped_lock lock(mutex);
      wake.notify_one();
    });
    std::unique_lock lock(mutex);
    const auto ready = [this, &stop]() {
      return pending || stop.stop_requested();
    };
    if (delay == 0ms) {
      wake.wait(lock, ready);
    } else {
      wake.wait_for(lock, delay, ready);
    }
    const bool manual = std::exchange(pending, false);
    return manual && !stop.stop_requested();
  }

  void request_check() {
    session_monitor().request();
  }

  std::jthread start(notification_cb_t notify) {
    const auto interval = std::chrono::hours(config::sunshine.updates.interval);
    auto command = config::sunshine.updates.enabled_command();
    if (!notify && (interval == 0h || command.empty())) {
      return {};
    }

    return std::jthread([interval, notify = std::move(notify), command = std::move(command)](std::stop_token stop) {
      platf::set_thread_name("update_checker");
      auto delay = interval == 0h ? 0min : 1min;
      while (!stop.stop_requested()) {
        const bool manual = session_monitor().wait(stop, delay);
        if (stop.stop_requested()) {
          return;
        }
        check_and_notify(stop, manual, notify, command);
        delay = interval;
      }
    });
  }
}  // namespace updates
