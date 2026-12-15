/**
 * @file src/platform/macos/sc_capture_loop.h
 * @brief Declarations for the ScreenCaptureKit capture loop and backend fallback policy on macOS.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <functional>

// platform includes
#include <CoreMedia/CoreMedia.h>

// local includes
#include "src/platform/common.h"

namespace platf::sckit {
  /**
   * @brief Per-capture-thread policy deciding whether the next display may use ScreenCaptureKit.
   *
   * ScreenCaptureKit is selected when a display is created, but its stream can only be started once
   * capture begins. A stream that fails to start is recorded here on the calling capture thread so
   * only that capture group's rebuild consumes it (either falling back to AVFoundation or retrying
   * ScreenCaptureKit in SDR). Start failures are often transient (the session locking, a display
   * being added), and AVFoundation can't capture those cases either, so subsequent displays try
   * ScreenCaptureKit again.
   */
  class backend_policy_t {
  public:
    /**
     * @brief Record that an SCStream could not be started.
     */
    void note_stream_start_failure();

    /**
     * @brief Check, without consuming it, whether a stream start failure is pending.
     *
     * @return `true` when a failure was recorded and no display has taken it yet.
     */
    [[nodiscard]] bool stream_start_failed() const;

    /**
     * @brief Consume a pending stream start failure.
     *
     * Called when a display is created; a `true` result means that display should use AVFoundation.
     * @return `true` when a failure was pending; it is cleared either way.
     */
    [[nodiscard]] bool take_stream_start_failure();

    /**
     * @brief Record that an HDR-configured SCStream could not be started.
     */
    void note_hdr_capture_failure();

    /**
     * @brief Check, without consuming it, whether an HDR capture failure is pending.
     *
     * @return `true` when an HDR start failure was recorded and no display has taken it yet.
     */
    [[nodiscard]] bool hdr_capture_failed() const;

    /**
     * @brief Consume a pending HDR capture failure.
     *
     * Called when a ScreenCaptureKit display is created; a `true` result forces that rebuild to
     * initialize in SDR while remaining on ScreenCaptureKit.
     * @return `true` when an HDR failure was pending; it is cleared either way.
     */
    [[nodiscard]] bool take_hdr_capture_failure();

    /**
     * @brief Consume a pending HDR capture failure only for a matching HDR VideoToolbox display request.
     *
     * SDR and software display initializations return `false` without clearing a pending HDR failure
     * so they cannot steer an HDR capture group's retry back into HDR.
     *
     * @param hwdevice_type Hardware device type requested for the display.
     * @param dynamic_range Requested client dynamic range (> 0 when HDR is requested).
     * @return `true` when `hwdevice_type` is VideoToolbox HDR and an HDR failure was pending.
     */
    [[nodiscard]] bool take_hdr_capture_failure_for(mem_type_e hwdevice_type, int dynamic_range);

  private:
    std::atomic<bool> _stream_start_failed {false};  ///< Set by a stream start failure until a display takes it.
    std::atomic<bool> _hdr_capture_failed {false};  ///< Set by an HDR stream start failure until a display takes it.
  };

  /**
   * @brief Access the thread-local backend policy for the current capture thread.
   *
   * @return Thread-local policy instance scoped to the caller's capture group or probe thread.
   */
  backend_policy_t &backend_policy();

  /**
   * @brief Minimal view of an SCStream as seen by the capture loop.
   *
   * Tests can drive the loop with a scripted source that supplies frames and records cursor updates.
   */
  class frame_source_t {
  public:
    virtual ~frame_source_t() = default;

    /**
     * @brief Start the stream.
     *
     * @param cursor_visible Whether to include the cursor in the first frame.
     * @return `true` when frames may be expected; `false` when the stream could not be started.
     */
    virtual bool start(bool cursor_visible) = 0;

    /**
     * @brief Apply the current cursor visibility to the active stream.
     *
     * @param cursor_visible Whether to include the cursor in captured frames.
     */
    virtual void update_cursor_visibility(bool cursor_visible) = 0;

    /**
     * @brief Report whether a failed start() was specifically due to HDR configuration.
     *
     * @return `true` when the next ScreenCaptureKit rebuild should retry in SDR instead of falling
     * back to AVFoundation.
     */
    [[nodiscard]] virtual bool hdr_start_failed() const {
      return false;
    }

    /**
     * @brief Wait until a new frame is available or the timeout expires.
     *
     * @param timeout Maximum time to wait.
     */
    virtual void wait_frame(std::chrono::nanoseconds timeout) = 0;

    /**
     * @brief Check whether the stream stopped without being asked to.
     *
     * @return `true` after an unexpected stop or a failed configuration update.
     */
    [[nodiscard]] virtual bool stopped() const = 0;

    /**
     * @brief Take ownership of the most recent frame.
     *
     * @return Retained sample buffer, or `NULL` when no new frame arrived.
     */
    virtual CMSampleBufferRef copy_latest_sample_buffer() = 0;

    /**
     * @brief Stop the stream and release its resources.
     */
    virtual void stop() = 0;
  };

  /**
   * @brief Callback that converts a sample buffer into a Sunshine image.
   *
   * Returns `false` when the sample buffer carried no usable pixel buffer.
   */
  using process_frame_fn_t = std::function<bool(CMSampleBufferRef sample_buffer, img_t *img)>;

  /**
   * @brief Run the ScreenCaptureKit capture loop until the pipeline interrupts it or the stream fails.
   *
   * Frames are pushed as they arrive; a poll interval without a frame is reported as a timeout so
   * the pipeline can repeat the previous frame. A stream that fails to start, stops on its own,
   * or rejects a cursor update yields `capture_e::reinit`, which makes the capture thread rebuild the display; a start failure
   * also records a failure in the backend policy, so that rebuild falls back to AVFoundation.
   * @param source Stream to capture from; started here and stopped before returning unless the start failed.
   * @param policy Backend policy updated when the stream cannot be started.
   * @param push_captured_image_cb Pipeline callback receiving captured or repeated images.
   * @param pull_free_image_cb Pipeline callback providing free images.
   * @param process_frame Converts a sample buffer into the pulled image.
   * @param poll_interval Longest time to wait for a frame before reporting a timeout.
   * @param cursor Shared cursor visibility flag sampled at startup and on each poll.
   * @return `capture_e::ok` when the pipeline interrupted capture; `capture_e::reinit` when the stream failed.
   */
  capture_e run_capture_loop(
    frame_source_t &source,
    backend_policy_t &policy,
    const display_t::push_captured_image_cb_t &push_captured_image_cb,
    const display_t::pull_free_image_cb_t &pull_free_image_cb,
    const process_frame_fn_t &process_frame,
    std::chrono::nanoseconds poll_interval,
    const std::atomic<bool> &cursor
  );
}  // namespace platf::sckit
