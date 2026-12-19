/**
 * @file src/platform/macos/display.mm
 * @brief Definitions for display capture on macOS.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include "src/config.h"
#include "src/display_device.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/macos/av_img_t.h"
#include "src/platform/macos/av_video.h"
#include "src/platform/macos/display_helpers.h"
#include "src/platform/macos/misc.h"
#import "src/platform/macos/sc_capture.h"
#include "src/platform/macos/sc_capture_loop.h"
#include "src/platform/macos/vt_encoder.h"
#include "src/utility.h"

// Avoid conflict between AVFoundation and libavutil both defining AVMediaType
/**
 * @def AVMediaType
 * @brief Macro for AV media type.
 */
#define AVMediaType AVMediaType_FFmpeg
#include "src/video.h"
#undef AVMediaType

namespace platf {
  using namespace std::literals;

  namespace {
    std::optional<CGDirectDisplayID> parse_display_id(std::string_view display_name) {
      if (display_name.empty()) {
        return std::nullopt;
      }

      CGDirectDisplayID display_id {};
      const auto *const begin {display_name.data()};
      const auto *const end {display_name.data() + display_name.size()};
      const auto [ptr, ec] {std::from_chars(begin, end, display_id)};
      if (ec != std::errc {} || ptr != end) {
        return std::nullopt;
      }

      return display_id;
    }

    OSType videotoolbox_pixel_format(const video::config_t &config, bool is_hdr) {
      const auto colorspace {video::colorspace_from_client_config(config, is_hdr)};
      return colorspace.bit_depth == 10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    }

    /**
     * @brief Derive a steady_clock capture timestamp from a sample buffer's presentation timestamp.
     *
     * The PTS is on the mach host clock, so back-dating steady_clock::now() by the frame's age on
     * that clock includes AVFoundation's internal queueing delay in the reported frame latency.
     * @param sample_buffer Sample buffer received from AVFoundation.
     * @return Capture timestamp for the frame.
     */
    std::chrono::steady_clock::time_point frame_timestamp_from_pts(CMSampleBufferRef sample_buffer) {
      auto timestamp = std::chrono::steady_clock::now();
      const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample_buffer);
      if (CMTIME_IS_NUMERIC(pts)) {
        const CMTime frame_age = CMTimeSubtract(CMClockGetTime(CMClockGetHostTimeClock()), pts);
        const double frame_age_s = CMTimeGetSeconds(frame_age);
        if (frame_age_s > 0) {
          timestamp -= std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(frame_age_s));
        }
      }
      return timestamp;
    }

    // Upper bound on how long the ScreenCaptureKit capture loop waits for a frame
    // before reporting a timeout and checking for interrupt requests again.
    constexpr auto SCKIT_FRAME_POLL_INTERVAL = std::chrono::nanoseconds {std::chrono::seconds {1}} / 60;

    /**
     * @brief Wrap a captured sample buffer into a Sunshine image.
     *
     * @param sample_buffer Sample buffer received from the capture backend.
     * @param img Image object to populate.
     * @return `true` when the sample buffer contained a usable pixel buffer.
     */
    bool process_frame(CMSampleBufferRef sample_buffer, img_t *img) {
      auto pixel_buffer = CMSampleBufferGetImageBuffer(sample_buffer);
      if (!pixel_buffer) {
        return false;
      }

      auto new_sample_buffer = std::make_shared<av_sample_buf_t>(sample_buffer);
      auto new_pixel_buffer = std::make_shared<av_pixel_buf_t>(new_sample_buffer->buf);

      auto av_img = (av_img_t *) img;

      auto old_data_retainer = std::make_shared<temp_retain_av_img_t>(
        av_img->sample_buffer,
        av_img->pixel_buffer,
        img->data
      );

      av_img->sample_buffer = new_sample_buffer;
      av_img->pixel_buffer = new_pixel_buffer;
      img->data = new_pixel_buffer->data();

      img->width = (int) CVPixelBufferGetWidth(new_pixel_buffer->buf);
      img->height = (int) CVPixelBufferGetHeight(new_pixel_buffer->buf);
      img->row_pitch = CVPixelBufferIsPlanar(new_pixel_buffer->buf) ?
                         (int) CVPixelBufferGetBytesPerRowOfPlane(new_pixel_buffer->buf, 0) :
                         (int) CVPixelBufferGetBytesPerRow(new_pixel_buffer->buf);
      img->pixel_pitch = img->row_pitch / img->width;
      img->frame_timestamp = frame_timestamp_from_pts(sample_buffer);

      old_data_retainer = nullptr;
      return true;
    }

    /**
     * @brief Synthesize a blank frame for capture backends that only deliver frames on screen changes.
     *
     * @param img Image object to populate.
     * @param width Frame width in pixels.
     * @param height Frame height in pixels.
     * @param pixel_format Pixel format of the synthesized frame.
     * @param backend_name Capture backend name used in log messages.
     * @return 0 on success; nonzero on failure.
     */
    int make_dummy_img(img_t *img, int width, int height, OSType pixel_format, std::string_view backend_name) {
      CVPixelBufferRef pixel_buffer = nullptr;
      NSDictionary *attrs = @{
        (NSString *) kCVPixelBufferIOSurfacePropertiesKey: @ {},
      };

      auto status = CVPixelBufferCreate(
        kCFAllocatorDefault,
        width,
        height,
        pixel_format,
        (__bridge CFDictionaryRef) attrs,
        &pixel_buffer
      );

      if (status != kCVReturnSuccess || !pixel_buffer) {
        BOOST_LOG(error) << backend_name << " dummy_img: failed to create pixel buffer"sv;
        return 1;
      }

      display_helpers::fill_black(pixel_buffer);

      CMVideoFormatDescriptionRef format_desc = nullptr;
      status = CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pixel_buffer, &format_desc);
      if (status != noErr || !format_desc) {
        CVPixelBufferRelease(pixel_buffer);
        BOOST_LOG(error) << backend_name << " dummy_img: failed to create format description"sv;
        return 1;
      }

      CMSampleTimingInfo timing = {kCMTimeInvalid, kCMTimeInvalid, kCMTimeInvalid};
      CMSampleBufferRef sample_buffer = nullptr;
      status = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pixel_buffer, YES, nullptr, nullptr, format_desc, &timing, &sample_buffer);
      CFRelease(format_desc);

      if (status != noErr || !sample_buffer) {
        CVPixelBufferRelease(pixel_buffer);
        BOOST_LOG(error) << backend_name << " dummy_img: failed to create sample buffer"sv;
        return 1;
      }

      auto ret = process_frame(sample_buffer, img) ? 0 : 1;
      CFRelease(sample_buffer);
      CVPixelBufferRelease(pixel_buffer);

      return ret;
    }

    /**
     * @brief Frame source adapter exposing an SCCapture controller to the capture loop.
     */
    class sc_frame_source_t: public sckit::frame_source_t {
    public:
      /**
       * @brief Wrap a capture controller.
       *
       * @param capture Controller owned by the display; it must outlive the adapter.
       * @param display_id CoreGraphics display identifier for HDR transition checks.
       * @param initial_hdr Whether this display initialized in HDR mode.
       * @param watch_hdr_changes Whether to poll for runtime HDR toggles.
       */
      sc_frame_source_t(SCCapture *capture, CGDirectDisplayID display_id, bool initial_hdr, bool watch_hdr_changes):
          capture(capture),
          display_id(display_id),
          initial_hdr(initial_hdr),
          watch_hdr_changes(watch_hdr_changes),
          last_hdr_check(std::chrono::steady_clock::now()) {
      }

      ~sc_frame_source_t() override {
        release_frame_signal();
      }

      bool start(bool cursor_visible) override {
        if (![capture captureVideoWithCursor:cursor_visible]) {
          BOOST_LOG(error) << "SCCapture failed to start the capture stream"sv;
          return false;
        }

        frame_signal = capture.frameSignal;
        if (!frame_signal) {
          BOOST_LOG(error) << "SCCapture failed to create frame signal"sv;
          [capture stopCapture];
          return false;
        }
        dispatch_retain(frame_signal);
        return true;
      }

      [[nodiscard]] bool hdr_start_failed() const override {
        return capture.hdrStartFailed;
      }

      void update_cursor_visibility(bool cursor_visible) override {
        [capture updateCursorVisibility:cursor_visible];
      }

      void wait_frame(std::chrono::nanoseconds timeout) override {
        dispatch_semaphore_wait(frame_signal, dispatch_time(DISPATCH_TIME_NOW, timeout.count()));
      }

      [[nodiscard]] bool stopped() const override {
        if (capture.streamFailed) {
          return true;
        }

        if (watch_hdr_changes) {
          const auto now = std::chrono::steady_clock::now();
          if (now - last_hdr_check >= 1s) {
            last_hdr_check = now;
            if (display_helpers::is_display_hdr(display_id) != initial_hdr) {
              hdr_changed = true;
              return true;
            }
          }
        }

        return false;
      }

      /**
       * @brief Report whether capture detected a runtime SDR/HDR capability transition.
       *
       * @return `true` when the captured display changed between SDR and HDR while streaming.
       */
      [[nodiscard]] bool hdr_state_changed() const {
        return hdr_changed;
      }

      CMSampleBufferRef copy_latest_sample_buffer() override {
        return [capture copyLatestSampleBuffer];
      }

      void stop() override {
        [capture stopCapture];
        release_frame_signal();
      }

    private:
      /**
       * @brief Drop the retained frame semaphore, if any.
       */
      void release_frame_signal() {
        if (frame_signal) {
          dispatch_release(frame_signal);
          frame_signal = nullptr;
        }
      }

      SCCapture *capture;  ///< Borrowed capture controller.
      CGDirectDisplayID display_id;  ///< Captured display ID for HDR change checks.
      bool initial_hdr;  ///< HDR mode active when this display was initialized.
      bool watch_hdr_changes;  ///< Whether runtime HDR toggles should trigger reinit.
      mutable std::chrono::steady_clock::time_point last_hdr_check;  ///< Timestamp of the most recent HDR poll.
      mutable bool hdr_changed {false};  ///< Set when an SDR<->HDR transition was detected.
      dispatch_semaphore_t frame_signal {};  ///< Frame-arrival semaphore, retained while the stream runs.
    };
  }  // namespace

  /**
   * @brief macOS display capture source and image buffers.
   */
  struct av_display_t: public display_t {
    AVVideo *av_capture {};  ///< AV capture.
    CGDirectDisplayID display_id {};  ///< Display ID.
    std::unique_ptr<display_device::DisplayPowerGuardInterface> display_power_guard;  ///< Display power guard.

    ~av_display_t() override {
      [av_capture release];
    }

    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, const std::atomic<bool> *cursor) override {
      FrameCallbackBlock frame_callback = ^(CMSampleBufferRef sampleBuffer) {
        const auto frame_timestamp = frame_timestamp_from_pts(sampleBuffer);
        auto new_sample_buffer = std::make_shared<av_sample_buf_t>(sampleBuffer);
        auto new_pixel_buffer = std::make_shared<av_pixel_buf_t>(new_sample_buffer->buf);

        std::shared_ptr<img_t> img_out;
        if (!pull_free_image_cb(img_out)) {
          // got interrupt signal
          // returning false here stops capture backend
          return false;
        }
        auto av_img = std::static_pointer_cast<av_img_t>(img_out);

        auto old_data_retainer = std::make_shared<temp_retain_av_img_t>(
          av_img->sample_buffer,
          av_img->pixel_buffer,
          img_out->data
        );

        av_img->sample_buffer = new_sample_buffer;
        av_img->pixel_buffer = new_pixel_buffer;
        img_out->data = new_pixel_buffer->data();

        img_out->width = (int) CVPixelBufferGetWidth(new_pixel_buffer->buf);
        img_out->height = (int) CVPixelBufferGetHeight(new_pixel_buffer->buf);
        img_out->row_pitch = (int) CVPixelBufferGetBytesPerRow(new_pixel_buffer->buf);
        img_out->pixel_pitch = img_out->row_pitch / img_out->width;
        img_out->frame_timestamp = frame_timestamp;

        old_data_retainer = nullptr;

        if (!push_captured_image_cb(std::move(img_out), true)) {
          // got interrupt signal
          // returning false here stops capture backend
          return false;
        }

        return true;
      };
      const bool completed = [av_capture capture:frame_callback
                                cursorVisibility:^BOOL {
                                  return cursor->load();
                                }];
      return completed ? capture_e::ok : capture_e::capture_error;
    }

    /**
     * @brief Allocate an image buffer compatible with this display backend.
     *
     * @return Allocated img object, or null when unavailable.
     */
    std::shared_ptr<img_t> alloc_img() override {
      return std::make_shared<av_img_t>();
    }

    /**
     * @brief Create AVCodec encode device.
     *
     * @param pix_fmt Sunshine pixel format to convert or allocate for.
     * @return Constructed AVCodec encode device object.
     */
    std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override {
      if (pix_fmt == pix_fmt_e::yuv420p) {
        av_capture.pixelFormat = kCVPixelFormatType_32BGRA;

        return std::make_unique<avcodec_encode_device_t>();
      } else {
        BOOST_LOG(error) << "Unsupported Pixel Format."sv;
        return nullptr;
      }
    }

    /**
     * @brief Populate a fallback image when real capture data is unavailable.
     *
     * @param img Image or frame object to read from or populate.
     * @return Capture status reported to the streaming pipeline.
     */
    int dummy_img(img_t *img) override {
      if (!platf::is_screen_capture_allowed()) {
        // If we don't have the screen capture permission, this function will hang
        // indefinitely without doing anything useful. Exit instead to avoid this.
        // A non-zero return value indicates failure to the calling function.
        return 1;
      }

      auto signal = [av_capture capture:^(CMSampleBufferRef sampleBuffer) {
        auto new_sample_buffer = std::make_shared<av_sample_buf_t>(sampleBuffer);
        auto new_pixel_buffer = std::make_shared<av_pixel_buf_t>(new_sample_buffer->buf);

        auto av_img = (av_img_t *) img;

        auto old_data_retainer = std::make_shared<temp_retain_av_img_t>(
          av_img->sample_buffer,
          av_img->pixel_buffer,
          img->data
        );

        av_img->sample_buffer = new_sample_buffer;
        av_img->pixel_buffer = new_pixel_buffer;
        img->data = new_pixel_buffer->data();

        img->width = (int) CVPixelBufferGetWidth(new_pixel_buffer->buf);
        img->height = (int) CVPixelBufferGetHeight(new_pixel_buffer->buf);
        img->row_pitch = (int) CVPixelBufferGetBytesPerRow(new_pixel_buffer->buf);
        img->pixel_pitch = img->row_pitch / img->width;

        old_data_retainer = nullptr;

        // returning false here stops capture backend
        return false;
      }];

      dispatch_semaphore_wait(signal, DISPATCH_TIME_FOREVER);

      return 0;
    }

    /**
     * @brief Populate a synthetic black frame without touching screen capture.
     *
     * make_dummy_img() fills black before process_frame() installs the read-only wrapper, and sets
     * the sample/pixel buffers the VideoToolbox encoder needs. No permission check and no frame
     * request from the capture session.
     *
     * @param img Image object to populate.
     * @return 0 on success; nonzero on failure.
     */
    int blank_img(img_t *img) override {
      return make_dummy_img(img, av_capture.frameWidth, av_capture.frameHeight, av_capture.pixelFormat, "AVFoundation"sv);
    }

    /**
     * @brief Create a native VideoToolbox encode device.
     *
     * @param pix_fmt Sunshine pixel format to convert or allocate for.
     * @return Constructed VideoToolbox encode device object.
     */
    std::unique_ptr<vt_encode_device_t> make_vt_encode_device(pix_fmt_e pix_fmt) override {
      auto *capture = av_capture;
      return vt::make_encode_device(
        pix_fmt,
        [capture](int width, int height) {
          [capture setFrameWidth:width frameHeight:height];
        },
        [capture](int pixel_format) {
          capture.pixelFormat = pixel_format;
        }
      );
    }
  };

  /**
   * @brief ScreenCaptureKit-based macOS display capture source.
   */
  struct sc_display_t: public display_t {
    SCCapture *sc_capture {};  ///< ScreenCaptureKit capture controller.
    CGDirectDisplayID display_id {};  ///< Display ID.
    std::optional<SS_HDR_METADATA> hdr_metadata;  ///< Snapshotted HDR metadata when initialized in HDR mode.
    bool watch_hdr_changes {false};  ///< Whether runtime HDR toggles should trigger display reinitialization.
    std::shared_ptr<std::atomic<bool>> capture_started {std::make_shared<std::atomic<bool>>(false)};  ///< Set once shared capture begins.
    std::unique_ptr<display_device::DisplayPowerGuardInterface> display_power_guard;  ///< Display power guard.

    ~sc_display_t() override {
      [sc_capture stopCapture];
      [sc_capture release];
    }

    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, const std::atomic<bool> *cursor) override {
      capture_started->store(true, std::memory_order_release);
      sc_frame_source_t source {sc_capture, display_id, is_hdr(), watch_hdr_changes};
      auto &policy = sckit::backend_policy();

      const auto status = sckit::run_capture_loop(source, policy, push_captured_image_cb, pull_free_image_cb, process_frame, SCKIT_FRAME_POLL_INTERVAL, *cursor);
      if (status == capture_e::reinit) {
        if (policy.hdr_capture_failed()) {
          BOOST_LOG(warning) << "SCCapture HDR stream could not be started; reinitializing capture in SDR"sv;
        } else if (policy.stream_start_failed()) {
          BOOST_LOG(warning) << "SCCapture stream could not be started; reinitializing capture on AVFoundation"sv;
        } else if (source.hdr_state_changed()) {
          BOOST_LOG(info) << "Display HDR state changed; reinitializing capture"sv;
        } else {
          BOOST_LOG(warning) << "SCCapture stream failed; reinitializing capture"sv;
        }
      }
      return status;
    }

    /**
     * @brief Allocate an image buffer compatible with this display backend.
     *
     * @return Allocated img object, or null when unavailable.
     */
    std::shared_ptr<img_t> alloc_img() override {
      return std::make_shared<av_img_t>();
    }

    /**
     * @brief Create AVCodec encode device.
     *
     * @param pix_fmt Sunshine pixel format to convert or allocate for.
     * @return Constructed AVCodec encode device object.
     */
    std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override {
      if (pix_fmt == pix_fmt_e::yuv420p) {
        sc_capture.pixelFormat = kCVPixelFormatType_32BGRA;

        return std::make_unique<avcodec_encode_device_t>();
      } else {
        BOOST_LOG(error) << "Unsupported Pixel Format."sv;
        return nullptr;
      }
    }

    /**
     * @brief Create a native VideoToolbox encode device.
     *
     * @param pix_fmt Sunshine pixel format to convert or allocate for.
     * @return Constructed VideoToolbox encode device object.
     */
    std::unique_ptr<vt_encode_device_t> make_vt_encode_device(pix_fmt_e pix_fmt) override {
      auto *capture = sc_capture;
      const bool hdr_capture = is_hdr();
      std::weak_ptr<std::atomic<bool>> started_wp = capture_started;
      return vt::make_encode_device(
        pix_fmt,
        [capture, started_wp](int width, int height) {
          if (const auto started = started_wp.lock(); !started || !started->load(std::memory_order_acquire)) {
            [capture setFrameWidth:width frameHeight:height];
          }
        },
        [capture, hdr_capture, started_wp](int pixel_format) {
          if (const auto started = started_wp.lock(); started && started->load(std::memory_order_acquire)) {
            return;
          }
          if (hdr_capture && pixel_format != kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
            return;
          }
          capture.pixelFormat = pixel_format;
        }
      );
    }

    /**
     * @brief Report whether this display initialized with HDR capture active.
     *
     * @return `true` when HDR metadata was snapshotted during display initialization.
     */
    bool is_hdr() override {
      return hdr_metadata.has_value();
    }

    /**
     * @brief Read static HDR metadata for the captured macOS display.
     *
     * @param metadata Output structure populated with static HDR metadata.
     * @return `true` when HDR metadata was written to `metadata`.
     */
    bool get_hdr_metadata(SS_HDR_METADATA &metadata) override {
      std::memset(&metadata, 0, sizeof(metadata));
      if (!hdr_metadata) {
        return false;
      }
      metadata = *hdr_metadata;
      return true;
    }

    /**
     * @brief Populate a fallback image when real capture data is unavailable.
     *
     * @param img Image or frame object to read from or populate.
     * @return Capture status reported to the streaming pipeline.
     */
    int dummy_img(img_t *img) override {
      if (!platf::is_screen_capture_allowed()) {
        // A non-zero return value indicates failure to the calling function.
        return 1;
      }

      // ScreenCaptureKit only delivers frames on screen updates, so synthesize a blank frame
      // instead of waiting for one.
      return make_dummy_img(img, sc_capture.frameWidth, sc_capture.frameHeight, sc_capture.pixelFormat, "SCCapture"sv);
    }

    /**
     * @brief Populate a synthetic black frame without a screen capture permission check.
     *
     * The frame is synthesized by make_dummy_img(), so the permission gate in dummy_img() is
     * not needed for a blank seed frame.
     *
     * @param img Image object to populate.
     * @return 0 on success; nonzero on failure.
     */
    int blank_img(img_t *img) override {
      return make_dummy_img(img, sc_capture.frameWidth, sc_capture.frameHeight, sc_capture.pixelFormat, "SCCapture"sv);
    }
  };

  std::shared_ptr<display_t> display(platf::mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config) {
    if (hwdevice_type != platf::mem_type_e::system && hwdevice_type != platf::mem_type_e::videotoolbox) {
      BOOST_LOG(error) << "Could not initialize display with the given hw device type."sv;
      return nullptr;
    }

    BOOST_LOG(debug) << "Waking display for capture selector ["sv << display_name << ']';
    if (!display_device::wake_display(display_name, 1s)) {
      BOOST_LOG(debug) << "Display wake attempt did not expose the requested display ["sv << display_name << ']';
    }

    auto display_power_guard = display_device::keep_display_awake("Sunshine display capture");
    if (display_power_guard) {
      BOOST_LOG(debug) << "Keeping display awake for capture"sv;
    } else {
      BOOST_LOG(debug) << "Unable to create display sleep prevention assertion"sv;
    }

    // Default to main display
    CGDirectDisplayID display_id = CGMainDisplayID();

    if (const auto configured_display_id {parse_display_id(display_name)}) {
      display_id = *configured_display_id;
    } else if (!display_name.empty()) {
      BOOST_LOG(warning) << "Configured display ["sv << display_name
                         << "] is not a valid macOS capture display id. Falling back to main display ["sv
                         << display_id << "]."sv;
    }

    // Print all displays available with their names and ids
    BOOST_LOG(debug) << "Detecting displays"sv;
    for (const auto &device : display_device::enumerate_devices()) {
      if (device.m_display_name.empty()) {
        continue;
      }

      BOOST_LOG(debug) << "Detected display: "sv << device.m_friendly_name
                       << " (id: "sv << device.m_display_name << ") connected: true"sv;
    }

    BOOST_LOG(info) << "Configuring selected display ("sv << display_id << ") to stream"sv;

    // Prefer ScreenCaptureKit: it composites the cursor into frames server-side, which avoids
    // an AVCaptureScreenInput bug where a hidden cursor never reappears in the captured frames.
    if (@available(macOS 14.0, *)) {
      // A stream start failure steers only this rebuild to AVFoundation; the next display tries
      // ScreenCaptureKit again.
      if (sckit::backend_policy().take_stream_start_failure()) {
        BOOST_LOG(info) << "SCCapture stream failed to start; using AVFoundation for this display"sv;
      } else if ([SCCapture isAvailable]) {
        auto display = std::make_shared<sc_display_t>();
        display->display_id = display_id;
        display->display_power_guard = std::move(display_power_guard);
        display->sc_capture = [[SCCapture alloc] initWithDisplay:display_id frameRate:config.framerate];

        if (display->sc_capture) {
          display->width = display->sc_capture.frameWidth;
          display->height = display->sc_capture.frameHeight;
          display_helpers::init_display_geometry(*display, display_id);

          if (hwdevice_type == platf::mem_type_e::videotoolbox) {
            const bool hdr_fallback {sckit::backend_policy().take_hdr_capture_failure_for(hwdevice_type, config.dynamicRange)};
            const bool want_hdr {display_helpers::should_capture_hdr(hdr_fallback, config.dynamicRange)};
            if (want_hdr) {
              SS_HDR_METADATA metadata {};
              if (display_helpers::get_display_hdr_metadata(display_id, metadata)) {
                display->hdr_metadata = metadata;
              }
            }
            const bool hdr_active {want_hdr && display->is_hdr()};
            display->watch_hdr_changes = want_hdr && display_helpers::supports_hdr_capture();
            const auto pixel_format {videotoolbox_pixel_format(config, hdr_active)};
            [display->sc_capture setFrameWidth:config.width frameHeight:config.height];
            display->sc_capture.pixelFormat = pixel_format;
            display->sc_capture.hdrEnabled = hdr_active ? YES : NO;
          }

          return display;
        }

        display_power_guard = std::move(display->display_power_guard);
        BOOST_LOG(error) << "SCCapture setup failed, trying AVFoundation..."sv;
      }
    }

    auto display = std::make_shared<av_display_t>();
    display->display_id = display_id;
    display->display_power_guard = std::move(display_power_guard);

    display_helpers::init_display_geometry(*display, display->display_id);

    display->av_capture = [[AVVideo alloc] initWithDisplay:display->display_id frameRate:config.framerate startImmediately:!config.input_only];

    if (!display->av_capture) {
      BOOST_LOG(error) << "Video setup failed."sv;
      return nullptr;
    }

    display->width = display->av_capture.frameWidth;
    display->height = display->av_capture.frameHeight;

    if (hwdevice_type == platf::mem_type_e::videotoolbox) {
      const auto pixel_format {videotoolbox_pixel_format(config, false)};
      [display->av_capture setFrameWidth:config.width frameHeight:config.height];
      display->av_capture.pixelFormat = pixel_format;
    }

    return display;
  }

  std::vector<std::string> display_names(mem_type_e hwdevice_type) {
    std::vector<std::string> display_names;
    if (hwdevice_type != platf::mem_type_e::system && hwdevice_type != platf::mem_type_e::videotoolbox) {
      return display_names;
    }

    const auto devices {display_device::enumerate_devices()};
    display_names.reserve(devices.size());
    for (const auto &device : devices) {
      if (!device.m_display_name.empty()) {
        display_names.emplace_back(device.m_display_name);
      }
    }

    return display_names;
  }

  /**
   * @brief Report whether encoder backends should be probed again before streaming.
   *
   * @return Always `true` because macOS GPU changes are not tracked by this backend.
   */
  bool needs_encoder_reenumeration() {
    // We don't track GPU state, so we will always reenumerate. Fortunately, it is fast on macOS.
    return true;
  }
}  // namespace platf
