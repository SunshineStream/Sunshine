/**
 * @file src/platform/windows/silence_pacer.h
 * @brief Declarations for pacing generated silence during Windows audio capture.
 */
#pragma once

// standard includes
#include <chrono>

namespace platf::audio {
  /**
   * @brief Decide when continuous audio needs a frame of silence.
   *
   * WASAPI loopback delivers no packets while nothing is playing. Silence starts once the
   * endpoint has been quiet for the grace period, so late packets are not split by silence.
   * It then follows the clock rather than the number of waits, which can overshoot.
   */
  class silence_pacer_t {
  public:
    using clock = std::chrono::steady_clock;  ///< Clock used to pace silence.

    static constexpr std::chrono::milliseconds max_backlog {100};  ///< Longest delay that is made up with extra silence.

    /**
     * @brief Start pacing as if audio had just been captured.
     *
     * @param frame_duration Duration of one frame of silence.
     * @param grace_period Time without audio before silence starts.
     * @param now Current time.
     */
    void start(clock::duration frame_duration, clock::duration grace_period, clock::time_point now) {
      frame = frame_duration;
      grace = grace_period;
      audio_captured(now);
    }

    /**
     * @brief Postpone silence because the endpoint delivered audio.
     *
     * @param now Current time.
     */
    void audio_captured(clock::time_point now) {
      next_silence = now + grace;
    }

    /**
     * @brief Consume one frame of silence if it is due.
     *
     * @param now Current time.
     * @return `true` when the caller must emit one frame of silence.
     */
    bool take_due_frame(clock::time_point now) {
      if (now < next_silence) {
        return false;
      }
      if (now - next_silence > max_backlog) {
        next_silence = now;
      }
      next_silence += frame;
      return true;
    }

    /**
     * @brief Get the time left until the next frame of silence is due.
     *
     * @param now Current time.
     * @return Time to wait rounded up to a millisecond, or zero when a frame is already due.
     */
    std::chrono::milliseconds time_until_due(clock::time_point now) const {
      return now < next_silence ? std::chrono::ceil<std::chrono::milliseconds>(next_silence - now) : std::chrono::milliseconds::zero();
    }

  private:
    clock::duration frame {};  ///< Duration of one frame of silence.
    clock::duration grace {};  ///< Time without audio before silence starts.
    clock::time_point next_silence {};  ///< When the next frame of silence is due.
  };
}  // namespace platf::audio
