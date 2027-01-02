/**
 * @file src/video_capture_groups.h
 * @brief Share capture workers only between streams using the same encoder backend.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

// local includes
#include "platform/common.h"
#include "thread_safe.h"

namespace video {
  struct encoder_t;

  /**
   * @brief Broadcast the latest monitor request to every active capture group.
   */
  class display_switch_state_t {
  public:
    /**
     * @brief A capture selector shared by every running encoder backend.
     */
    struct display_t {
      std::string name;  ///< Client selector shared across capture backends.
      bool active;  ///< Whether every backend is currently capturing this display.
    };

    /**
     * @brief Monitor request observed by one capture worker.
     */
    struct request_t {
      std::uint64_t generation = 0;  ///< Changes whenever a monitor request is consumed.
      std::optional<int> index;  ///< Requested monitor index for the current stream epoch.
      std::shared_ptr<const std::string> name;  ///< Client selection, shared across frame polls without copying the name.

      /**
       * @brief Apply a switch once to this worker's refreshed display list.
       *
       * @param display_index Selected display, already kept by name across re-enumeration.
       * @param displays Capture selectors in this worker's current order.
       * @param applied_generation Last switch applied by this worker.
       */
      void apply(int &display_index, std::span<const std::string> displays, std::uint64_t &applied_generation) const {
        if (generation == applied_generation || displays.empty()) {
          return;
        }
        if (name) {
          // A disconnected output must not redirect the stream to the monitor now occupying its slot.
          if (std::ranges::count(displays, *name) == 1) {
            display_index = static_cast<int>(std::ranges::find(displays, *name) - displays.begin());
          }
        } else if (index.has_value()) {
          display_index = std::clamp(*index, 0, static_cast<int>(displays.size()) - 1);
        }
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
      if (--workers_ == 0) {
        outputs_.clear();
      }
    }

    /**
     * @brief Publish a worker's selectors only after its capture device opened.
     * @param encoder Backend owning the worker.
     * @param names Selectors in capture order.
     * @param active Index of the opened output.
     */
    void publish(const encoder_t &encoder, const std::vector<std::string> &names, int active) {
      std::lock_guard lock {mutex_};
      outputs_[&encoder] = {names, names.at(active)};
    }

    /**
     * @brief Withdraw a worker's selectors during reinitialization or shutdown.
     * @param encoder Backend releasing its device.
     */
    void withdraw(const encoder_t &encoder) {
      std::lock_guard lock {mutex_};
      outputs_.erase(&encoder);
    }

    /**
     * @brief List outputs that all capture workers can unambiguously select.
     * @return An empty list while capture is starting or being reconfigured.
     */
    std::vector<display_t> displays() const {
      std::lock_guard lock {mutex_};
      std::vector<display_t> result;
      if (outputs_.empty()) {
        return result;
      }
      for (const auto &name : outputs_.begin()->second.names) {
        if (selectable(name)) {
          const bool active = std::ranges::all_of(outputs_, [&name](const auto &entry) {
            return entry.second.active == name;
          });
          result.emplace_back(name, active);
        }
      }
      return result;
    }

    /**
     * @brief Queue a named display for every worker in the current stream.
     * @param name Exact selector returned by displays().
     * @return False when the selector is absent, ambiguous or no longer available.
     */
    bool select(const std::string &name) {
      std::lock_guard lock {mutex_};
      if (!selectable(name)) {
        return false;
      }
      request_.index.reset();
      request_.name = std::make_shared<const std::string>(name);
      ++request_.generation;
      return true;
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
        request_.name.reset();
        request_.index = *request;
        ++request_.generation;
      }
      return request_;
    }

  private:
    /**
     * @brief Capture state of one backend.
     */
    struct outputs_t {
      std::vector<std::string> names;  ///< Client selectors in native capture order.
      std::string active;  ///< Output successfully opened by this worker.
    };

    /**
     * @brief Check availability under the switch lock.
     * @param name Requested capture selector.
     * @return True if every worker published exactly one matching output.
     */
    bool selectable(const std::string &name) const {
      return !name.empty() && workers_ != 0 && outputs_.size() == workers_ &&
             std::ranges::all_of(outputs_, [&name](const auto &entry) {
               return std::ranges::count(entry.second.names, name) == 1;
             });
    }

    mutable std::mutex mutex_;  ///< Serializes event consumption and capture group lifetimes.
    std::map<const encoder_t *, outputs_t> outputs_;  ///< Open devices by encoder backend.
    std::size_t workers_ = 0;  ///< Number of active backend capture groups.
    request_t request_;  ///< Latest request shared during this streaming epoch.
  };

  /**
   * @brief Access the monitor switch requests shared by capture workers and GameStream clients.
   * @return Monitor switch state for active capture groups.
   */
  display_switch_state_t &capture_display_switches();

  /**
   * @brief Track one capture worker's output across device probes and switch requests.
   */
  struct capture_selection_t {
    platf::capture_outputs_t outputs;  ///< Native names and currently valid client selectors.
    int index = 0;  ///< Slot to open in the native list.
    std::uint64_t generation = 0;  ///< Last switch consumed by this worker.
    std::string identity;  ///< Expected client selector, retained across a failed probe.

    /**
     * @brief Keep a resolved hotkey target for retries and roll back a failed client switch.
     * @param probe Fresh outputs from the capture backend.
     * @param configured Native display name configured for startup.
     * @param request Latest switch observed by this worker.
     * @param open_display Opens the capture target with its expected selector.
     * @return The opened display, or an empty result to retry on the next probe.
     */
    auto try_open(platf::capture_outputs_t probe, const std::string &configured, const display_switch_state_t::request_t &request, const auto &open_display) {
      auto candidate = *this;
      candidate.refresh(std::move(probe), configured, request);
      auto display = open_display(candidate.outputs.target(candidate.index), candidate.identity);
      // Resolve a hotkey once. The same slot may belong to another monitor on the next probe.
      const bool new_hotkey = request.index.has_value() && candidate.generation != generation;
      if (display || new_hotkey) {
        *this = std::move(candidate);
      } else if (request.name) {
        generation = candidate.generation;
      }
      return display;
    }

    /**
     * @brief Find the last capture target even if its selector became ambiguous.
     * @param probe Fresh outputs from the capture backend.
     * @param configured Native display name configured for startup.
     * @return The matching slot or the first output when the previous one disappeared.
     */
    int previous_index(const platf::capture_outputs_t &probe, const std::string &configured) const {
      const auto find_slot = [](const auto &keys, const auto &wanted) {
        const auto match = std::ranges::find(keys, wanted);
        return match == keys.end() ? 0 : static_cast<int>(match - keys.begin());
      };
      if (!outputs.targets.empty() && !probe.targets.empty()) {
        return find_slot(probe.targets, outputs.targets[index]);
      }
      if (!identity.empty()) {
        // A numeric native name may now refer to a different connector.
        return find_slot(probe.selectors, identity);
      }
      const auto &native = outputs.names.empty() || outputs.names[index].empty() ? configured : outputs.names[index];
      return find_slot(probe.names, native);
    }

    /**
     * @brief Resolve a request while retaining native selection for ambiguous local outputs.
     * @param probe Fresh outputs from the capture backend.
     * @param configured Native display name configured for startup.
     * @param request Latest switch observed by this worker.
     */
    void refresh(platf::capture_outputs_t probe, const std::string &configured, const display_switch_state_t::request_t &request) {
      if (probe.names.empty()) {
        // Cached names may be needed to reopen the device. They cannot confirm a client request.
        if (outputs.names.empty()) {
          outputs.names.emplace_back(configured);
        }
        outputs.selectors.assign(outputs.names.size(), std::string {});
        const int previous = index;
        request.apply(index, outputs.selectors, generation);
        if (index != previous) {
          identity.clear();
        }
        return;
      }

      index = previous_index(probe, configured);
      outputs = std::move(probe);
      // Native startup and hotkeys can use a connector name shared by multiple cards.
      const bool native_selection = identity.empty() || (request.index.has_value() && request.generation != generation);
      request.apply(index, outputs.selectors, generation);
      const auto &selector = outputs.selectors[index];
      identity = native_selection && std::ranges::count(outputs.selectors, selector) > 1 ? std::string {} : selector;
    }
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
