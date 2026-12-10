/**
 * @file src/platform/linux/kms_vblank_wait.h
 * @brief Declarations for waiting on vblank events of a DRM CRTC.
 */
#pragma once

// standard includes
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <utility>

// platform includes
#include <poll.h>
#include <unistd.h>
#include <xf86drm.h>

// local includes
#include "kms_vblank.h"

namespace platf::kms {
  /**
   * @brief A vblank delivered by the kernel.
   */
  struct vblank_t {
    std::uint64_t sequence;  ///< Vblank counter of the CRTC.
    std::chrono::steady_clock::time_point time;  ///< Timestamp of the vblank.
  };

  /**
   * @brief Find the latest vblank in DRM events read from a card fd.
   *
   * Both CRTC sequence and drmWaitVBlank() events are accepted. Other events, and a truncated event at the end,
   * are skipped.
   *
   * @param events Bytes read from the card fd.
   * @return The latest vblank, or nothing when the events hold none.
   */
  inline std::optional<vblank_t> parse_vblank_events(std::span<const std::byte> events) {
    std::optional<vblank_t> vblank;
    while (events.size() >= sizeof(drm_event)) {
      drm_event header {};
      std::memcpy(&header, events.data(), sizeof(header));
      if (header.length < sizeof(header) || header.length > events.size()) {
        break;
      }

      if (header.type == DRM_EVENT_CRTC_SEQUENCE && header.length >= sizeof(drm_event_crtc_sequence)) {
        drm_event_crtc_sequence event {};
        std::memcpy(&event, events.data(), sizeof(event));
        vblank = vblank_t {event.sequence, sequence_time(static_cast<std::uint64_t>(event.time_ns))};
      } else if (header.type == DRM_EVENT_VBLANK && header.length >= sizeof(drm_event_vblank)) {
        drm_event_vblank event {};
        std::memcpy(&event, events.data(), sizeof(event));
        vblank = vblank_t {event.sequence, vblank_time(event.tv_sec, event.tv_usec)};
      }
      events = events.subspan(header.length);
    }
    return vblank;
  }

  /**
   * @brief Waits for the vblanks of one CRTC as events on a DRM card fd, which does not need to be the DRM master.
   *
   * Each vblank is requested as an event, so a CRTC that stops delivering vblanks only delays the caller by the
   * timeout. CRTC sequence events are preferred for their nanosecond timestamps and 64-bit counter, with
   * drmWaitVBlank() events as the fallback when they cannot be queued. An event that arrives after its wait timed
   * out is dropped as stale by a later wait.
   */
  class vblank_waiter_t {
  public:
    /**
     * @brief Construct a waiter.
     *
     * @param fd DRM card fd.
     * @param crtc_id ID of the CRTC, for sequence events.
     * @param crtc_index Index of the CRTC in the card resources, for drmWaitVBlank() events.
     */
    vblank_waiter_t(int fd, std::uint32_t crtc_id, int crtc_index):
        fd_ {fd},
        crtc_id_ {crtc_id},
        crtc_index_ {crtc_index} {
    }

    /**
     * @brief Wait for the next vblank.
     *
     * @param timeout Longest time to wait.
     * @return The vblank, or nothing with errno set when no event could be queued or the wait timed out.
     */
    std::optional<vblank_t> wait(std::chrono::nanoseconds timeout) {
      const auto requested = std::chrono::steady_clock::now();
      const auto deadline = requested + timeout;

      bool recovering = requested_;
      while (true) {
        if (!requested_ && !request()) {
          return std::nullopt;
        }

        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (pollfd pfd {fd_, POLLIN, 0}; remaining <= std::chrono::milliseconds::zero() || poll(&pfd, 1, static_cast<int>(remaining.count())) <= 0) {
          errno = ETIMEDOUT;
          return std::nullopt;
        }

        std::array<std::byte, 1024> events {};
        const auto length = read(fd_, events.data(), events.size());
        const auto event = length > 0 ? parse_vblank_events({events.data(), static_cast<std::size_t>(length)}) : std::nullopt;
        if (!event) {
          continue;
        }

        requested_ = false;
        if (!recovering || event->time >= requested) {
          return event;
        }
        recovering = false;
      }
    }

    /**
     * @brief The kernel interface in use.
     *
     * @return The chosen interface, or undecided while no event was queued.
     */
    vblank_event_e events() const {
      return select_.chosen();
    }

    /**
     * @brief Why sequence events could not be queued when vblank events were chosen.
     *
     * @return The errno of the failed drmCrtcQueueSequence() call, or 0.
     */
    int sequence_error() const {
      return sequence_error_;
    }

    /**
     * @brief Report once that the kernel interface was decided.
     *
     * @return True at the first call after the interface was decided.
     */
    bool take_decided() {
      return std::exchange(decided_, false);
    }

  private:
    /**
     * @brief Queue an event for the next vblank.
     *
     * @return True when an event was queued.
     */
    bool request() {
      if (select_.try_sequence()) {
        if (std::uint64_t queued_sequence = 0; !drmCrtcQueueSequence(fd_, crtc_id_, DRM_CRTC_SEQUENCE_RELATIVE, 1, &queued_sequence, crtc_id_)) {
          return queued(vblank_event_e::sequence);
        }
        sequence_error_ = errno;
      }

      if (select_.try_vblank()) {
        drmVBlank vblank {};
        vblank.request.type = static_cast<drmVBlankSeqType>(DRM_VBLANK_RELATIVE | DRM_VBLANK_EVENT | ((crtc_index_ << DRM_VBLANK_HIGH_CRTC_SHIFT) & DRM_VBLANK_HIGH_CRTC_MASK));
        vblank.request.sequence = 1;
        vblank.request.signal = crtc_id_;
        if (!drmWaitVBlank(fd_, &vblank)) {
          return queued(vblank_event_e::vblank);
        }
      }
      return false;
    }

    /**
     * @brief Mark an event as queued.
     *
     * @param type The interface the event was queued with.
     * @return Always true.
     */
    bool queued(vblank_event_e type) {
      requested_ = true;
      if (select_.queued(type)) {
        decided_ = true;
        if (type == vblank_event_e::sequence) {
          sequence_error_ = 0;
        }
      }
      return true;
    }

    int fd_;  ///< DRM card fd.
    std::uint32_t crtc_id_;  ///< ID of the CRTC.
    int crtc_index_;  ///< Index of the CRTC in the card resources.
    vblank_event_select_t select_;  ///< Kernel interface for vblank events.
    int sequence_error_ = 0;  ///< Why sequence events could not be queued.
    bool decided_ = false;  ///< The interface was decided and not reported yet.
    bool requested_ = false;  ///< Whether an event is queued.
  };
}  // namespace platf::kms
