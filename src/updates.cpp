/**
 * @file src/updates.cpp
 * @brief Check GitHub releases off the tray thread and notify once per version.
 */

// standard includes
#include <charconv>
#include <memory>
#include <utility>

// lib includes
#include <curl/curl.h>
#include <nlohmann/json.hpp>

// local includes
#include "compat/boost_process.h"
#include "config.h"
#include "logging.h"
#include "platform/common.h"
#include "updates.h"

using namespace std::chrono_literals;

namespace updates {
  namespace {
    using version_t = std::array<unsigned, 3>;  ///< Numeric components of a Sunshine release.

    /**
     * @brief Access the update monitor shared by the tray and the single worker.
     * @return Monitor for this Sunshine session.
     */
    monitor_t &session_monitor() {
      static monitor_t monitor;
      return monitor;
    }

    /**
     * @brief Accept only three numeric version components and an optional v prefix.
     * @param text Local build version or remote release tag.
     * @return Parsed version or no value for development builds and invalid tags.
     */
    std::optional<version_t> parse_version(std::string_view text) {
      if (text.starts_with('v')) {
        text.remove_prefix(1);
      }
      version_t version {};
      for (size_t i = 0; i < version.size(); ++i) {
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), version[i]);
        if (ec != std::errc {}) {
          return std::nullopt;
        }
        text.remove_prefix(end - text.data());
        if (i + 1 < version.size()) {
          if (!text.starts_with('.')) {
            return std::nullopt;
          }
          text.remove_prefix(1);
        }
      }
      return text.empty() ? std::optional {version} : std::nullopt;
    }

    /**
     * @brief Read a published release tag from the requested channel.
     * @param entry GitHub release object.
     * @param preview Whether the entry must be a pre-release.
     * @return Tag string, or an empty string for an unrelated or malformed entry.
     */
    std::string release_tag(const nlohmann::json &entry, bool preview) {
      const auto tag = entry.find("tag_name");
      if (tag == entry.end() || !tag->is_string() || entry.value("draft", nlohmann::json(false)) != false || entry.value("prerelease", nlohmann::json(false)) != preview) {
        return {};
      }
      return tag->get<std::string>();
    }

    /**
     * @brief Limit memory used by GitHub metadata, including release notes.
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
     * @param url Fixed GitHub releases endpoint.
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
     * @param tag New Sunshine release tag.
     */
    void run_command(const std::string &tag) {
      boost::process::v1::environment env = boost::this_process::environment();
      env["SUNSHINE_UPDATE_VERSION"] = tag;
      env["SUNSHINE_UPDATE_URL"] = "https://github.com/SunshineStream/Sunshine/releases/tag/" + tag;
      boost::filesystem::path working_dir;
      std::error_code ec;
      auto child = platf::run_command(false, false, config::sunshine.update_command, working_dir, env, nullptr, ec, nullptr);
      if (ec) {
        BOOST_LOG(warning) << "Could not start update notification command: " << ec.message();
      } else {
        child.detach();
      }
    }

    /**
     * @brief Check the stable channel and optionally include recent pre-releases.
     * @param stop Cancellation token for shutdown between requests.
     * @return Decision for the current release information.
     */
    result_t check(std::stop_token stop) {
      const auto stable = fetch("https://api.github.com/repos/SunshineStream/Sunshine/releases/latest");
      if (!stable.empty() && config::sunshine.notify_pre_releases && !stop.stop_requested()) {
        const auto releases = fetch("https://api.github.com/repos/SunshineStream/Sunshine/releases?per_page=10");
        return session_monitor().evaluate(PROJECT_VERSION, stable, releases);
      }
      return session_monitor().evaluate(PROJECT_VERSION, stable);
    }

    /**
     * @brief Deliver one check without letting a failed request or callback terminate the worker.
     * @param stop Cancellation token for shutdown.
     * @param manual Whether the user requested feedback even if no new release is available.
     * @param notify Optional tray callback.
     */
    void check_and_notify(std::stop_token stop, bool manual, const notification_cb_t &notify) noexcept {
      using enum status_e;
      try {
        const auto result = check(stop);
        if (stop.stop_requested()) {
          return;
        }
        if (result.status == failed) {
          BOOST_LOG(warning) << "Could not check for Sunshine updates";
        }
        if (notify && (manual || result.status == available)) {
          notify(result);
        }
        if (result.status == available && !config::sunshine.update_command.empty()) {
          run_command(result.tag);
        }
      } catch (const std::exception &ex) {
        BOOST_LOG(warning) << "Update check failed: " << ex.what();
      }
    }
  }  // namespace

  result_t monitor_t::evaluate(std::string_view installed, std::string_view stable, std::optional<std::string_view> releases) {
    const auto current = parse_version(installed);
    auto tag = release_tag(nlohmann::json::parse(stable, nullptr, false), false);
    auto version = parse_version(tag);
    if (!current || !version) {
      return {status_e::failed, {}};
    }

    if (releases) {
      const auto entries = nlohmann::json::parse(*releases, nullptr, false);
      if (!entries.is_array()) {
        return {status_e::failed, {}};
      }
      for (const auto &entry : entries) {
        const auto candidate = release_tag(entry, true);
        if (const auto parsed = parse_version(candidate); parsed && *parsed > *version) {
          tag = candidate;
          version = parsed;
        }
      }
    }

    if (*version <= *current) {
      return {status_e::current, {}};
    }
    if (*version <= announced) {
      return {status_e::reported, tag};
    }
    announced = *version;
    return {status_e::available, tag};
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
    const auto interval = std::chrono::hours(config::sunshine.update_check_interval);
    if (!notify && (interval == 0h || config::sunshine.update_command.empty())) {
      return {};
    }

    return std::jthread([interval, notify = std::move(notify)](std::stop_token stop) {
      platf::set_thread_name("update_checker");
      auto delay = interval == 0h ? 0min : 1min;
      while (!stop.stop_requested()) {
        const bool manual = session_monitor().wait(stop, delay);
        if (stop.stop_requested()) {
          return;
        }
        check_and_notify(stop, manual, notify);
        delay = interval;
      }
    });
  }
}  // namespace updates
