/**
 * @file src/video_pacer.h
 * @brief Shared transmission deadlines for multi-display video.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <mutex>

namespace stream {
  /** @brief Reserve small batches on the session's shared 800 Mbps pacing clock. */
  struct video_pacer_t {
    std::mutex mutex;  ///< Protects the next transmission deadline.
    std::chrono::steady_clock::time_point next {};  ///< Earliest start of the next batch.

    /** @brief Avoid sub-tick sleeps on Windows and keep encrypted batches below 64 KiB. */
    static constexpr std::size_t batch_size(std::size_t wire_size) {
      return std::clamp<std::size_t>(65535 / wire_size, 1, 32);
    }

    /** @brief Allocate a slot without holding the mutex while sleeping or transmitting. */
    auto reserve(std::size_t bytes, std::chrono::steady_clock::time_point now) {
      std::lock_guard lock(mutex);
      auto due = std::max(now, next);
      // Recover short timer overshoots without accumulating credits across idle frames.
      if (now > next + std::chrono::microseconds(250)) {
        next = now;
      }
      next += std::chrono::nanoseconds(bytes * 10);
      return due;
    }
  };
}  // namespace stream
