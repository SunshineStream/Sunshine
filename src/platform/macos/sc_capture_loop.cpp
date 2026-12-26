/**
 * @file src/platform/macos/sc_capture_loop.cpp
 * @brief Definitions for the ScreenCaptureKit capture loop and backend fallback policy on macOS.
 */
// standard includes
#include <memory>
#include <utility>

// local includes
#include "src/platform/macos/sc_capture_loop.h"
#include "src/utility.h"

namespace platf::sckit {
  void backend_policy_t::note_stream_start_failure() {
    _stream_start_failed = true;
  }

  bool backend_policy_t::stream_start_failed() const {
    return _stream_start_failed;
  }

  bool backend_policy_t::take_stream_start_failure() {
    return _stream_start_failed.exchange(false);
  }

  void backend_policy_t::note_hdr_capture_failure() {
    _hdr_capture_failed = true;
  }

  bool backend_policy_t::hdr_capture_failed() const {
    return _hdr_capture_failed;
  }

  bool backend_policy_t::take_hdr_capture_failure() {
    return _hdr_capture_failed.exchange(false);
  }

  bool backend_policy_t::take_hdr_capture_failure_for(mem_type_e hwdevice_type, int dynamic_range) {
    if (hwdevice_type != mem_type_e::videotoolbox || dynamic_range <= 0) {
      return false;
    }
    return take_hdr_capture_failure();
  }

  backend_policy_t &backend_policy() {
    thread_local backend_policy_t policy;
    return policy;
  }

  capture_e run_capture_loop(
    frame_source_t &source,
    backend_policy_t &policy,
    const display_t::push_captured_image_cb_t &push_captured_image_cb,
    const display_t::pull_free_image_cb_t &pull_free_image_cb,
    const process_frame_fn_t &process_frame,
    std::chrono::nanoseconds poll_interval,
    const std::atomic<bool> &cursor
  ) {
    if (!source.start(cursor.load())) {
      if (source.hdr_start_failed()) {
        // The HDR stream could not start: keep ScreenCaptureKit, but steer the next rebuild to SDR.
        policy.note_hdr_capture_failure();
      } else {
        // The display was built for ScreenCaptureKit but the stream never came up: ask the
        // capture thread to rebuild the display, which the policy steers to AVFoundation once.
        policy.note_stream_start_failure();
      }
      return capture_e::reinit;
    }

    auto stop_source = util::fail_guard([&source]() {
      source.stop();
    });

    while (true) {
      // The stream pushes frames on its own; wait for the next one, waking periodically
      // to report a timeout and to notice interrupt requests.
      source.wait_frame(poll_interval);

      if (source.stopped()) {
        // Rebuild after an unexpected stop or rejected configuration update.
        return capture_e::reinit;
      }

      // The loop already wakes on every poll interval, so the toggle is applied here instead of
      // needing a separate notification path from the input thread.
      source.update_cursor_visibility(cursor.load());

      CMSampleBufferRef sample_buffer = source.copy_latest_sample_buffer();

      if (!sample_buffer) {
        // No new frame within the poll interval: report a timeout like the other backends
        // so the pipeline can repeat the previous frame.
        std::shared_ptr<img_t> img_out;
        if (!pull_free_image_cb(img_out) || !push_captured_image_cb(std::move(img_out), false)) {
          return capture_e::ok;
        }
        continue;
      }

      auto release_sample_buffer = util::fail_guard([sample_buffer]() {
        CFRelease(sample_buffer);
      });

      std::shared_ptr<img_t> img_out;
      if (!pull_free_image_cb(img_out)) {
        return capture_e::ok;
      }

      if (!process_frame(sample_buffer, img_out.get())) {
        continue;
      }

      if (!push_captured_image_cb(std::move(img_out), true)) {
        return capture_e::ok;
      }
    }
  }
}  // namespace platf::sckit
