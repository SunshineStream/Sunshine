/**
 * @file src/platform/linux/capture_loop.h
 * @brief Paced capture loop shared by the KMS and X11 backends.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <memory>
#include <utility>

// local includes
#include "src/platform/common.h"
#include "src/platform/linux/misc.h"

namespace platf {
  /**
   * @brief Take snapshots paced by the given callable and deliver frames or timeouts until capture stops.
   *
   * @tparam Pace Callable taking the next frame time, which it waits for and advances.
   * @tparam Snapshot Callable taking an output image reference and the cursor visibility.
   * @param push_image Receives the image and whether a frame was captured.
   * @param cursor Shared cursor visibility, sampled before each snapshot.
   * @param pace Waits until the next snapshot should be taken.
   * @param snapshot Backend operation that fills the output image.
   * @return Success when the receiver stops capture, otherwise the terminal snapshot status.
   */
  template<class Pace, class Snapshot>
  capture_e run_paced_capture_loop(
    const display_t::push_captured_image_cb_t &push_image,
    const std::atomic<bool> &cursor,
    Pace &&pace,
    Snapshot &&snapshot
  ) {
    using enum capture_e;

    auto next_frame = std::chrono::steady_clock::now();

    while (true) {
      pace(next_frame);

      std::shared_ptr<img_t> image;
      auto status = snapshot(image, cursor.load());
      switch (status) {
        case reinit:
        case capture_error:
        case interrupted:
          return status;
        case timeout:
        case ok:
          if (!push_image(std::move(image), status == ok)) {
            return ok;
          }
          break;
        default:
          BOOST_LOG(error) << "Unrecognized capture status [" << std::to_underlying(status) << ']';
          return status;
      }
    }
  }

  /**
   * @brief Take snapshots paced on a timer and deliver frames or timeouts until capture stops.
   *
   * @tparam Snapshot Callable taking an output image reference and the cursor visibility.
   * @param push_image Receives the image and whether a frame was captured.
   * @param cursor Shared cursor visibility, sampled before each snapshot.
   * @param delay Target interval between frames.
   * @param logger Records sleep overshoot.
   * @param snapshot Backend operation that fills the output image.
   * @return Success when the receiver stops capture, otherwise the terminal snapshot status.
   */
  template<class Snapshot>
  capture_e run_paced_capture_loop(
    const display_t::push_captured_image_cb_t &push_image,
    const std::atomic<bool> &cursor,
    std::chrono::nanoseconds delay,
    logging::time_delta_periodic_logger &logger,
    Snapshot &&snapshot
  ) {
    logger.reset();
    return run_paced_capture_loop(
      push_image,
      cursor,
      [delay, &logger](std::chrono::steady_clock::time_point &next_frame) {
        handle_pacing(next_frame, delay, logger);
      },
      std::forward<Snapshot>(snapshot)
    );
  }
}  // namespace platf
