/**
 * @file src/video_capture_groups.h
 * @brief Share capture workers only between streams using the same encoder backend.
 */
#pragma once

// standard includes
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

// local includes
#include "thread_safe.h"

namespace video {
  struct encoder_t;

  /**
   * @brief Keep encoder probes and idle cleanup exclusive with capture workers.
   */
  class capture_resource_gate_t {
  public:
    using idle_callback_t = std::function<void()>;  ///< Cleanup to run before admitting new users of capture resources.

    /**
     * @brief Hold exclusive probe access until explicitly released or the guard leaves scope.
     */
    class probe_guard {
    public:
      /**
       * @brief Transfer ownership of the probe slot.
       * @param other Guard giving up its slot.
       */
      probe_guard(probe_guard &&other) noexcept:
          gate_ {std::exchange(other.gate_, nullptr)} {
      }

      /**
       * @brief Release an unused probe slot without cleanup.
       */
      ~probe_guard() {
        if (auto *gate = std::exchange(gate_, nullptr)) {
          gate->cancel_probe();
        }
      }

      /**
       * @brief Release the probe slot, running cleanup before new users enter if a probe ran.
       * @param ran_probe True if the holder actually probed encoders, even if the probe failed.
       * @param on_idle Optional cleanup callback, run without the gate mutex held.
       */
      void release(bool ran_probe, const idle_callback_t &on_idle = {}) {
        if (auto *gate = std::exchange(gate_, nullptr)) {
          gate->release_probe(ran_probe, on_idle);
        }
      }

    private:
      friend class capture_resource_gate_t;

      /**
       * @brief Adopt a probe slot already reserved by the gate.
       * @param gate Gate that reserved the slot and must outlive this guard.
       */
      explicit probe_guard(capture_resource_gate_t &gate):
          gate_ {&gate} {
      }

      capture_resource_gate_t *gate_;  ///< Null after releasing or transferring the slot.
    };

    /**
     * @brief Wait for probes and cleanup before reserving a worker slot.
     */
    void acquire_worker() {
      std::unique_lock lock {mutex_};
      ready_.wait(lock, [this] {
        return !probing_ && !releasing_;
      });
      ++workers_;
    }

    /**
     * @brief Release a stopped worker or roll back a failed start.
     * @param on_idle Optional cleanup callback, run if this is the last worker.
     */
    void release_worker(const idle_callback_t &on_idle = {}) {
      bool run_cleanup = false;
      {
        std::lock_guard lock {mutex_};
        if (--workers_ == 0) {
          if (on_idle) {
            releasing_ = true;
            run_cleanup = true;
          } else {
            ready_.notify_all();
          }
        }
      }
      if (run_cleanup) {
        run_idle_cleanup(on_idle);
      }
    }

    /**
     * @brief Reserve a probe slot without waiting for active workers, probing, or cleanup.
     * @return Probe guard if resources are idle; otherwise an empty optional.
     */
    std::optional<probe_guard> try_acquire_probe() {
      std::lock_guard lock {mutex_};
      if (!can_probe()) {
        return std::nullopt;
      }
      probing_ = true;
      return probe_guard {*this};
    }

    /**
     * @brief Wait for exclusive access before reserving a probe slot.
     * @return Guard holding exclusive probe access.
     */
    probe_guard acquire_probe() {
      std::unique_lock lock {mutex_};
      ready_.wait(lock, [this] {
        return can_probe();
      });
      probing_ = true;
      return probe_guard {*this};
    }

  private:
    /**
     * @brief Check whether a probe can enter, with the gate mutex held.
     * @return True when there are no capture workers, probes, or cleanup in progress.
     */
    bool can_probe() const {
      return workers_ == 0 && !probing_ && !releasing_;
    }

    /**
     * @brief Release an unused probe slot without running cleanup.
     */
    void cancel_probe() {
      std::lock_guard lock {mutex_};
      probing_ = false;
      ready_.notify_all();
    }

    /**
     * @brief Release a probe slot and optionally clean up its resources.
     * @param ran_probe True if the probe used capture resources.
     * @param on_idle Optional cleanup callback.
     */
    void release_probe(bool ran_probe, const idle_callback_t &on_idle) {
      bool run_cleanup = false;
      {
        std::lock_guard lock {mutex_};
        probing_ = false;
        if (ran_probe && workers_ == 0 && on_idle) {
          releasing_ = true;
          run_cleanup = true;
        } else {
          ready_.notify_all();
        }
      }
      if (run_cleanup) {
        run_idle_cleanup(on_idle);
      }
    }

    /**
     * @brief Run idle cleanup with the gate mutex unlocked and notify waiters afterward.
     * @tparam Callback Callable invoked with no arguments to release idle resources.
     * @param on_idle Cleanup callback. Must not acquire a worker or probe slot on this gate.
     */
    template<typename Callback>
    void run_idle_cleanup(const Callback &on_idle) {
      auto done = util::fail_guard([this] {
        std::lock_guard lock {mutex_};
        releasing_ = false;
        ready_.notify_all();
      });
      on_idle();
    }

    std::mutex mutex_;  ///< Protects admission to the gate, independently of monitor switches.
    std::condition_variable ready_;  ///< Signals that a probe or worker can enter.
    std::size_t workers_ = 0;  ///< Worker slots held from before start until after join.
    bool probing_ = false;  ///< An encoder probe holds the gate exclusively.
    bool releasing_ = false;  ///< Cleanup is running with the gate mutex unlocked.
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
   * @brief Maintain independent capture worker lifetimes for encoder backends.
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
     * @brief Acquire the capture worker belonging to a stream's encoder backend.
     *
     * @param encoder Stable encoder identity; null does not acquire a group.
     * @return Shared worker handle, or an empty handle when startup fails.
     */
    ptr_t ref(const encoder_t *encoder) {
      if (!encoder) {
        return {};
      }
      std::lock_guard lock {mutex_};
      auto &group = groups_[encoder];
      if (!group) {
        group = std::make_unique<group_t>(construct_, destruct_);
      }
      return group->ref();
    }

  private:
    typename group_t::construct_f construct_;  ///< Worker startup callback.
    typename group_t::destruct_f destruct_;  ///< Worker shutdown callback.
    std::mutex mutex_;  ///< Protects stable group allocation.
    std::map<const encoder_t *, std::unique_ptr<group_t>> groups_;  ///< One group per encoder backend.
  };
}  // namespace video
