/**
 * @file src/platform/linux/portal_cancellation.h
 * @brief Tie portal requests to the lifetime of their capture worker.
 */
#pragma once

// standard includes
#include <functional>
#include <memory>
#include <stop_token>

// lib includes
#include <gio/gio.h>

namespace portal {
  /**
   * @brief Cancel only the current worker's portal calls when its last stream leaves.
   *
   * GIO keeps the current cancellable on a per-thread stack. Display discovery and
   * capture setup run on the same worker, while interactive token negotiation and
   * other encoder groups run on separate threads.
   */
  class capture_cancellation_t {
  public:
    /**
     * @brief Install a cancellable for this thread, including an already requested stop.
     * @param stop Stop token of the shared capture worker.
     */
    explicit capture_cancellation_t(std::stop_token stop):
        on_stop {stop, [cancel = cancellable.get()]() {
                   g_cancellable_cancel(cancel);
                 }} {
      g_cancellable_push_current(cancellable.get());
    }

    /**
     * @brief Restore the thread's previous cancellable before releasing this one.
     */
    ~capture_cancellation_t() {
      g_cancellable_pop_current(cancellable.get());
    }

  private:
    std::unique_ptr<GCancellable, decltype(&g_object_unref)> cancellable {g_cancellable_new(), &g_object_unref};  ///< Outlives the stop callback.
    std::stop_callback<std::function<void()>> on_stop;  ///< Interrupts blocking calls from the thread requesting shutdown.
  };
}  // namespace portal
