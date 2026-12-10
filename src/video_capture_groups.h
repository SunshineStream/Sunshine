/**
 * @file src/video_capture_groups.h
 * @brief Share capture workers only between streams using the same encoder backend and output.
 */
#pragma once

// standard includes
#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

// local includes
#include "thread_safe.h"

namespace video {
  struct encoder_t;

  /**
   * @brief Identity of one capture worker.
   * @details The explicit output is part of the identity so a group stopped for one KWin output
   *          can never be reused by a later stream fixed to another output. Streams without a
   *          selector keep the historical encoder-only identity and sharing.
   */
  struct capture_group_key_t {
    const encoder_t *encoder = nullptr;  ///< Encoder backend starting the capture worker.
    std::optional<std::string> display_output;  ///< Exact KWin output fixed for this group, or nullopt for legacy sharing.

    /**
     * @brief Order capture groups by encoder and explicit output.
     *
     * Encoder pointers are ordered with std::less to preserve the strict total order that
     * std::map requires even for pointers to unrelated objects.
     *
     * @param other Group identity to compare against.
     * @return Three-way ordering of encoder identity and explicit output.
     */
    std::strong_ordering operator<=>(const capture_group_key_t &other) const {
      const std::less<const encoder_t *> less;
      if (less(encoder, other.encoder)) {
        return std::strong_ordering::less;
      }
      if (less(other.encoder, encoder)) {
        return std::strong_ordering::greater;
      }
      return display_output <=> other.display_output;
    }
  };

  /**
   * @brief Broadcast the latest monitor request to every active capture group.
   */
  class display_switch_state_t {
  public:
    /**
     * @brief Monitor request observed by one capture worker.
     */
    struct request_t {
      std::uint64_t generation = 0;  ///< Changes whenever a monitor request is consumed.
      std::optional<int> index;  ///< Requested monitor index for the current stream epoch.

      /**
       * @brief Apply a switch once to this worker's refreshed display list.
       *
       * @param display_index Selected display, already kept by name across re-enumeration.
       * @param display_count Number of displays in the refreshed list.
       * @param applied_generation Last switch applied by this worker.
       */
      void apply(int &display_index, std::size_t display_count, std::uint64_t &applied_generation) const {
        if (generation == applied_generation || !index.has_value() || display_count == 0) {
          return;
        }
        display_index = std::clamp(*index, 0, static_cast<int>(display_count) - 1);
        applied_generation = generation;
      }
    };

    /**
     * @brief Start a capture group, resetting stale requests between streaming sessions.
     */
    void start_worker() {
      std::lock_guard lock {mutex_};
      if (workers_++ == 0) {
        request_ = {};
      }
    }

    /**
     * @brief Release a stopped capture group's participation in the stream epoch.
     */
    void stop_worker() {
      std::lock_guard lock {mutex_};
      --workers_;
    }

    /**
     * @brief Consume pending requests once and share their generation with every worker.
     *
     * @param event Shared monitor-switch event produced by input handling.
     * @return Most recent request, even when another worker consumed the raw event.
     */
    request_t poll(const safe::mail_raw_t::event_t<int> &event) {
      std::lock_guard lock {mutex_};
      if (const auto request = event->try_pop(); request.has_value()) {
        request_.index = *request;
        ++request_.generation;
      }
      return request_;
    }

  private:
    std::mutex mutex_;  ///< Serializes event consumption and capture group lifetimes.
    std::size_t workers_ = 0;  ///< Number of active backend capture groups.
    request_t request_;  ///< Latest request shared during this streaming epoch.
  };

  /**
   * @brief Maintain independent capture worker lifetimes for encoder/output pairs.
   * @details This isolates capture state; how many streams may run at once remains the
   *          host's existing single-stream policy.
   *
   * @tparam T Capture worker context managed by safe::shared_t.
   */
  template<class T>
  class capture_group_pool_t {
  public:
    using group_t = safe::shared_t<T>;  ///< Reference-counted capture worker storage.
    using ptr_t = typename group_t::ptr_t;  ///< Handle keeping one backend's worker alive.

    /**
     * @brief Configure the callbacks that start and stop each capture worker.
     *
     * @param construct Callback starting a newly referenced backend group.
     * @param destruct Callback stopping a group after its final stream leaves.
     */
    capture_group_pool_t(typename group_t::construct_f construct, typename group_t::destruct_f destruct):
        construct_ {std::move(construct)},
        destruct_ {std::move(destruct)} {
    }

    /**
     * @brief Acquire the capture worker belonging to a stream's encoder and fixed output.
     *
     * @param encoder Stable encoder identity; null does not acquire a group.
     * @param display_output Exact KWin output that the stream must capture; nullopt keeps legacy sharing.
     * @return Shared worker handle, or an empty handle when startup fails.
     */
    ptr_t ref(const encoder_t *encoder, std::optional<std::string> display_output = std::nullopt) {
      if (!encoder) {
        return {};
      }
      std::lock_guard lock {mutex_};
      auto &group = groups_[capture_group_key_t {encoder, std::move(display_output)}];
      if (!group) {
        group = std::make_unique<group_t>(construct_, destruct_);
      }
      return group->ref();
    }

  private:
    typename group_t::construct_f construct_;  ///< Worker startup callback.
    typename group_t::destruct_f destruct_;  ///< Worker shutdown callback.
    std::mutex mutex_;  ///< Protects stable group allocation.
    std::map<capture_group_key_t, std::unique_ptr<group_t>> groups_;  ///< One group per encoder/output pair.
  };
}  // namespace video
