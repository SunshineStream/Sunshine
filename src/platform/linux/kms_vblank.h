/**
 * @file src/platform/linux/kms_vblank.h
 * @brief Declarations for pacing KMS capture on the vertical blanks of the captured CRTC.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace platf::kms {
  /**
   * @brief State of the captured planes, used to tell whether a new frame or a cursor change was committed.
   */
  struct plane_state_t {
    std::uint32_t fb_id;  ///< Framebuffer scanned out by the captured plane.
    std::uint32_t cursor_fb_id;  ///< Framebuffer scanned out by the cursor plane, or 0.
    std::uint64_t cursor_x;  ///< CRTC_X property of the cursor plane.
    std::uint64_t cursor_y;  ///< CRTC_Y property of the cursor plane.

    /**
     * @brief Compare two plane states.
     *
     * @param other The state to compare with.
     * @return True when both states are identical.
     */
    bool operator==(const plane_state_t &other) const = default;
  };

  /**
   * @brief IDs of the cursor plane properties that show a cursor change.
   */
  struct cursor_prop_ids_t {
    std::uint32_t fb_id;  ///< ID of the FB_ID property.
    std::uint32_t crtc_x;  ///< ID of the CRTC_X property.
    std::uint32_t crtc_y;  ///< ID of the CRTC_Y property.
  };

  /**
   * @brief Copy the cursor framebuffer and position from the properties of the cursor plane.
   *
   * Compositors move a hardware cursor by changing the position of the cursor plane, without a new framebuffer
   * on any plane, so the position has to be compared as well.
   *
   * @param ids IDs of the cursor properties.
   * @param props IDs of the properties of the cursor plane.
   * @param values Values of those properties, in the same order.
   * @param state The state to update.
   */
  inline void read_cursor_state(const cursor_prop_ids_t &ids, std::span<const std::uint32_t> props, std::span<const std::uint64_t> values, plane_state_t &state) {
    for (std::size_t i = 0; i < props.size() && i < values.size(); ++i) {
      if (props[i] == ids.fb_id) {
        state.cursor_fb_id = static_cast<std::uint32_t>(values[i]);
      } else if (props[i] == ids.crtc_x) {
        state.cursor_x = values[i];
      } else if (props[i] == ids.crtc_y) {
        state.cursor_y = values[i];
      }
    }
  }

  /**
   * @brief What to capture at a vblank.
   */
  enum class vblank_capture_e {
    none,  ///< Do not capture at this vblank.
    new_frame,  ///< Capture a frame committed since the last capture.
    repeat,  ///< Capture the previous frame again to keep the stream cadence.
    idle_timeout,  ///< Nothing new was shown for a while: report a capture timeout without capturing.
  };

  /**
   * @brief Convert a DRM vblank timestamp to a steady clock time point.
   *
   * DRM reports vblank timestamps on CLOCK_MONOTONIC, which is the clock behind std::chrono::steady_clock on Linux.
   *
   * @param sec Seconds of the vblank timestamp.
   * @param usec Microseconds of the vblank timestamp.
   * @return The vblank time on the steady clock.
   */
  inline std::chrono::steady_clock::time_point vblank_time(long sec, long usec) {
    return std::chrono::steady_clock::time_point {std::chrono::seconds {sec} + std::chrono::microseconds {usec}};
  }

  /**
   * @brief Convert the timestamp of a DRM CRTC sequence event to a steady clock time point.
   *
   * @param ns Nanoseconds of the vblank timestamp on CLOCK_MONOTONIC.
   * @return The vblank time on the steady clock.
   */
  inline std::chrono::steady_clock::time_point sequence_time(std::uint64_t ns) {
    return std::chrono::steady_clock::time_point {std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds {static_cast<std::int64_t>(ns)})};
  }

  /**
   * @brief Kernel interface used to queue vblank events.
   */
  enum class vblank_event_e {
    undecided,  ///< No request was queued yet.
    sequence,  ///< CRTC sequence events, queued with drmCrtcQueueSequence().
    vblank,  ///< Vblank events, queued with drmWaitVBlank().
  };

  /**
   * @brief Picks the kernel interface for vblank events once, at the first request that is queued.
   *
   * CRTC sequence events are tried first. When they cannot be queued but a drmWaitVBlank() event can, vblank events
   * are used from then on. While neither can be queued, for example while the CRTC is off, nothing is decided and
   * both are tried again at the next request.
   */
  class vblank_event_select_t {
  public:
    /**
     * @brief Whether the next request should try a CRTC sequence event.
     *
     * @return False once vblank events were chosen.
     */
    bool try_sequence() const {
      return chosen_ != vblank_event_e::vblank;
    }

    /**
     * @brief Whether the next request should try a drmWaitVBlank() event after a failed sequence request.
     *
     * @return False once sequence events were chosen.
     */
    bool try_vblank() const {
      return chosen_ != vblank_event_e::sequence;
    }

    /**
     * @brief Record a request that was queued.
     *
     * @param type The interface the request was queued with.
     * @return True when this request decided the interface.
     */
    bool queued(vblank_event_e type) {
      if (chosen_ != vblank_event_e::undecided) {
        return false;
      }
      chosen_ = type;
      return true;
    }

    /**
     * @brief The interface in use.
     *
     * @return The chosen interface, or undecided.
     */
    vblank_event_e chosen() const {
      return chosen_;
    }

  private:
    vblank_event_e chosen_ = vblank_event_e::undecided;  ///< The interface in use.
  };

  /**
   * @brief Counts the vblanks that passed between two received vblanks without being waited for.
   */
  class vblank_sequence_t {
  public:
    /**
     * @brief Record the sequence number of a received vblank.
     *
     * @param sequence Vblank counter of the CRTC.
     * @return The number of vblanks skipped since the previous one, or 0 after a reset or a counter wrap.
     */
    std::uint64_t next(std::uint64_t sequence) {
      const auto previous = std::exchange(last_, sequence);
      return previous && sequence > *previous ? sequence - *previous - 1 : 0;
    }

    /**
     * @brief Forget the previous vblank, after a failed wait or timer-paced captures.
     */
    void reset() {
      last_.reset();
    }

  private:
    std::optional<std::uint64_t> last_;  ///< Sequence number of the previous vblank.
  };

  /**
   * @brief Time from a vblank timestamp to the capture it triggered.
   *
   * Drivers stamp a vblank with the time scanout of the new frame starts, which can be after the vblank event
   * is delivered, so a capture right after the event is negative.
   *
   * @param vblank Timestamp of the vblank.
   * @param grabbed When the framebuffer was read.
   * @return The signed delay in milliseconds.
   */
  inline double capture_delay_ms(std::chrono::steady_clock::time_point vblank, std::chrono::steady_clock::time_point grabbed) {
    return std::chrono::duration<double, std::milli>(grabbed - vblank).count();
  }

  /**
   * @brief Refresh interval of a display mode.
   *
   * @param clock_khz Pixel clock of the mode in kHz.
   * @param htotal Total horizontal pixels of the mode.
   * @param vtotal Total vertical lines of the mode.
   * @return The refresh interval, or zero when the mode is invalid.
   */
  inline std::chrono::nanoseconds mode_refresh_interval(std::uint32_t clock_khz, std::uint32_t htotal, std::uint32_t vtotal) {
    if (clock_khz == 0 || htotal == 0 || vtotal == 0) {
      return std::chrono::nanoseconds::zero();
    }
    return std::chrono::nanoseconds {static_cast<std::int64_t>(htotal) * vtotal * 1'000'000 / clock_khz};
  }

  /**
   * @brief Decides on each vertical blank whether the captured plane should be captured.
   *
   * Capture follows the vblanks of the display instead of a timer that runs on its own clock. Each frame
   * interval of the stream is a slot, with half a refresh of tolerance so vblank jitter does not move a
   * capture into the wrong slot. Every slot gets exactly one capture: at its first vblank that shows a new
   * frame, or else at its last vblank, which repeats the previous frame. The stream keeps the cadence the
   * client asked for, while new frames are captured as soon as they are shown.
   *
   * When only new frames are captured, a slot without a new frame gets no capture, and a new frame is captured
   * only once its slot is open and a full frame interval has passed since the previous capture, so the stream
   * never exceeds the client's framerate. After four refreshes without a new frame the pacer reports an idle timeout.
   */
  class vblank_pacer_t {
  public:
    /**
     * @brief Construct a pacer.
     *
     * @param frame_interval Interval between frames requested by the client.
     * @param refresh_interval Refresh interval of the captured display mode.
     * @param new_frames_only Capture only vblanks that show a new frame instead of repeating frames.
     */
    vblank_pacer_t(std::chrono::nanoseconds frame_interval, std::chrono::nanoseconds refresh_interval, bool new_frames_only = false):
        frame_interval_ {frame_interval},
        refresh_interval_ {refresh_interval},
        slack_ {refresh_interval / 2},
        idle_timeout_ {4 * refresh_interval},
        new_frames_only_ {new_frames_only} {
    }

    /**
     * @brief Whether vblank pacing can serve the requested framerate on this display.
     *
     * A display that refreshes slower than the stream cannot provide a vblank for every frame, so capture
     * keeps the timer there. One percent of tolerance accepts fractional modes such as 119.88 Hz for 120 fps.
     *
     * @param frame_interval Interval between frames requested by the client.
     * @param refresh_interval Refresh interval of the captured display mode.
     * @return True when the display refreshes at least as fast as the stream.
     */
    static bool usable(std::chrono::nanoseconds frame_interval, std::chrono::nanoseconds refresh_interval) {
      return refresh_interval > std::chrono::nanoseconds::zero() && refresh_interval * 100 <= frame_interval * 101;
    }

    /**
     * @brief Record a vblank and decide whether to capture.
     *
     * @param state Plane state read right after the vblank.
     * @param vblank Time of the vblank.
     * @return What to capture at this vblank.
     */
    vblank_capture_e on_vblank(const plane_state_t &state, std::chrono::steady_clock::time_point vblank) {
      if (last_state_ && *last_state_ != state) {
        dirty_ = true;
      }
      last_state_ = state;

      if (!next_slot_) {
        return capture(vblank);
      }

      if (new_frames_only_) {
        return on_vblank_new_frames(vblank);
      }

      if (vblank + slack_ < *next_slot_) {
        return vblank_capture_e::none;
      }

      if (const bool last_in_slot = vblank + refresh_interval_ + slack_ >= *next_slot_ + frame_interval_; dirty_ || last_in_slot) {
        return capture(vblank);
      }

      return vblank_capture_e::none;
    }

    /**
     * @brief Refreshes between the last two captures.
     *
     * @return The gap in refresh intervals, or 0 before the second capture.
     */
    int last_gap() const {
      return last_gap_;
    }

  private:
    /**
     * @brief Decide at a vblank when only new frames are captured.
     *
     * @param vblank Time of the vblank.
     * @return What to do at this vblank.
     */
    vblank_capture_e on_vblank_new_frames(std::chrono::steady_clock::time_point vblank) {
      const bool open = vblank + slack_ >= *next_slot_ && vblank + slack_ >= *last_capture_ + frame_interval_;
      if (dirty_ && open) {
        return capture(vblank);
      }

      if (vblank - std::max(*last_capture_, idle_since_.value_or(*last_capture_)) + slack_ >= idle_timeout_) {
        idle_since_ = vblank;
        return vblank_capture_e::idle_timeout;
      }

      return vblank_capture_e::none;
    }

    /**
     * @brief Consume the open slot for a capture at the given vblank.
     *
     * @param vblank Time of the vblank.
     * @return Whether the capture is a new frame or a repeat.
     */
    vblank_capture_e capture(std::chrono::steady_clock::time_point vblank) {
      if (!next_slot_ || vblank - *next_slot_ > frame_interval_) {
        next_slot_ = vblank + frame_interval_;
      } else {
        *next_slot_ += frame_interval_;
      }
      const auto result = (dirty_ || !last_capture_) ? vblank_capture_e::new_frame : vblank_capture_e::repeat;
      last_gap_ = last_capture_ ? static_cast<int>((vblank - *last_capture_ + slack_) / refresh_interval_) : 0;
      dirty_ = false;
      last_capture_ = vblank;
      return result;
    }

    std::chrono::nanoseconds frame_interval_;  ///< Interval between frames requested by the client.
    std::chrono::nanoseconds refresh_interval_;  ///< Refresh interval of the captured display mode.
    std::chrono::nanoseconds slack_;  ///< Tolerance for vblank jitter around a slot.
    std::chrono::nanoseconds idle_timeout_;  ///< Time without a new frame after which an idle timeout is reported.
    bool new_frames_only_;  ///< Capture only vblanks that show a new frame.
    std::optional<std::chrono::steady_clock::time_point> idle_since_;  ///< Vblank of the last idle timeout.
    int last_gap_ = 0;  ///< Refreshes between the last two captures.
    std::optional<std::chrono::steady_clock::time_point> next_slot_;  ///< When the next capture slot opens.
    std::optional<plane_state_t> last_state_;  ///< Plane state seen at the previous vblank.
    std::optional<std::chrono::steady_clock::time_point> last_capture_;  ///< Vblank of the last capture.
    bool dirty_ = false;  ///< A new frame was committed since the last capture.
  };

  /**
   * @brief Tracks failed vblank waits, falling back to timer pacing for a while before trying again.
   *
   * A CRTC can stop delivering vblanks for a few seconds, for example while a game switches to fullscreen.
   * After consecutive failed waits, capture uses the timer for the retry delay and goes back to vblanks
   * afterwards. A single late vblank only costs one timer-paced capture. Warnings are logged at most once
   * per log interval.
   */
  class vblank_fallback_t {
  public:
    /**
     * @brief Construct a fallback tracker.
     *
     * @param retry_delay How long to use timer pacing after failed vblank waits.
     * @param log_interval Minimum time between two warnings.
     * @param failures_before_fallback Consecutive failed waits that switch capture to the timer.
     */
    vblank_fallback_t(std::chrono::steady_clock::duration retry_delay, std::chrono::steady_clock::duration log_interval, int failures_before_fallback = 2):
        retry_delay_ {retry_delay},
        log_interval_ {log_interval},
        failures_before_fallback_ {failures_before_fallback} {
    }

    /**
     * @brief Whether capture should wait for vblanks now.
     *
     * @param now The current time.
     * @return True unless a recent failure put capture on the timer.
     */
    bool use_vblank(std::chrono::steady_clock::time_point now) const {
      return !retry_at_ || now >= *retry_at_;
    }

    /**
     * @brief Record a successful vblank wait.
     */
    void succeed() {
      consecutive_ = 0;
    }

    /**
     * @brief Record a failed vblank wait.
     *
     * @param now The current time.
     * @return The number of fallbacks to report, or 0 when there is nothing to log yet.
     */
    int fail(std::chrono::steady_clock::time_point now) {
      if (++consecutive_ < failures_before_fallback_) {
        return 0;
      }
      consecutive_ = 0;
      retry_at_ = now + retry_delay_;
      ++unreported_;
      if (logged_at_ && now - *logged_at_ < log_interval_) {
        return 0;
      }
      logged_at_ = now;
      return std::exchange(unreported_, 0);
    }

  private:
    std::chrono::steady_clock::duration retry_delay_;  ///< How long to use timer pacing after a failure.
    std::chrono::steady_clock::duration log_interval_;  ///< Minimum time between two warnings.
    int failures_before_fallback_;  ///< Consecutive failed waits that switch capture to the timer.
    int consecutive_ = 0;  ///< Failed waits since the last successful one.
    std::optional<std::chrono::steady_clock::time_point> retry_at_;  ///< When vblank pacing is tried again.
    std::optional<std::chrono::steady_clock::time_point> logged_at_;  ///< When the last warning was logged.
    int unreported_ = 0;  ///< Fallbacks since the last warning.
  };

  /**
   * @brief Counts how KMS capture was paced, for a periodic debug line.
   */
  struct vblank_stats_t {
    int new_frames = 0;  ///< Captures at a vblank that showed a new frame.
    int repeats = 0;  ///< Captures at a vblank that repeated the previous frame.
    int timer = 0;  ///< Captures paced by the timer.
    int timeouts = 0;  ///< Vblank waits that failed or timed out.
    std::uint64_t missed = 0;  ///< Vblanks that passed between two waits without being waited for.
    int idle_timeouts = 0;  ///< Capture timeouts reported while no new frame was shown.
    std::array<int, 4> gaps {};  ///< Captures by refreshes since the previous one: 1, 2, 3, 4 or more.
    std::optional<std::chrono::steady_clock::time_point> since;  ///< Start of the current interval.

    /**
     * @brief Whether the interval is over, starting one if none is running.
     *
     * @param now The current time.
     * @param interval Length of an interval.
     * @return True when the counts should be logged and reset.
     */
    bool due(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::duration interval) {
      if (!since) {
        since = now;
      }
      return now - *since >= interval;
    }

    /**
     * @brief Count the gap before a capture.
     *
     * @param refreshes Refreshes since the previous capture, or 0 for the first capture.
     */
    void add_gap(int refreshes) {
      if (refreshes > 0) {
        ++gaps[std::min<std::size_t>(refreshes, gaps.size()) - 1];
      }
    }

    /**
     * @brief Reset the counts and start a new interval.
     *
     * @param now The current time.
     */
    void reset(std::chrono::steady_clock::time_point now) {
      *this = {};
      since = now;
    }
  };
}  // namespace platf::kms
