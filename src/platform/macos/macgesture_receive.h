/**
 * @file src/platform/macos/macgesture_receive.h
 * @brief Decoding and replay of native macOS gestures sent by a macOS client.
 *
 * This header does not depend on the Sunshine configuration so it can be compiled on its own.
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <span>

// local includes
#include "macgesture_dock.h"
#include "macgesture_filter.h"

namespace mac_gesture {
  /**
   * @brief Check whether gestures can be replayed on this host.
   *
   * Gestures are off unless the caller passes the user's choice. Neither the permission nor the private
   * functions are looked up before that, and the permission is only checked, never requested.
   *
   * @param configured Whether the user enabled gestures.
   * @param can_post Check for permission to post events.
   * @param hid Accessor for the private HID functions.
   * @return True when gestures are enabled, permitted, and supported by this macOS version.
   */
  inline bool enabled(bool configured = false, bool (*can_post)() = CGPreflightPostEventAccess, const dock_hid::bridge &(*hid)() = dock_hid::api) {
    return configured && can_post() && hid().available();
  }

  /**
   * @brief Validate the size, big-endian length, and magic of a complete frame.
   *
   * @param data Frame received from the client.
   * @return True for a cancel frame or a frame holding exactly one record.
   */
  inline bool valid_frame(std::span<const std::uint8_t> data) {
    if ((data.size() != 8 && data.size() != 8 + sizeof(record)) || std::memcmp(data.data() + 4, "MGT1", 4) != 0) {
      return false;
    }
    std::uint32_t length;
    std::memcpy(&length, data.data(), sizeof(length));
    return CFSwapInt32BigToHost(length) == data.size() - 4;
  }

  /**
   * @brief Post an event to the local session using normal pointer routing.
   *
   * @param event Event prepared by a receiver.
   */
  inline void post(CGEventRef event) {
    CGEventPost(CGEventGetType(event) == kCGEventScrollWheel ? kCGHIDEventTap : kCGSessionEventTap, event);
  }

  /**
   * @brief Replays the gestures of one client and remembers which ones are still in progress.
   *
   * Instances are not synchronized. Sunshine uses them only from its input worker.
   */
  class receiver {
  public:
    using sink_t = void (*)(CGEventRef);  ///< Consumer of prepared events.

    /**
     * @brief Create a receiver without gestures in progress.
     *
     * @param sink Consumer of prepared events.
     */
    explicit receiver(sink_t sink = post):
        send(sink) {}

    receiver(const receiver &) = delete;
    receiver &operator=(const receiver &) = delete;

    /**
     * @brief Release remembered events without sending anything.
     */
    ~receiver() {
      for (auto event : pending) {
        if (event) {
          CFRelease(event);
        }
      }
    }

    /**
     * @brief Replay one frame. A cancel frame retires every gesture in progress.
     *
     * @param data Frame received from the client.
     * @return True if the frame was valid and handled.
     */
    bool accept(std::span<const std::uint8_t> data) {
      if (!valid_frame(data)) {
        return false;
      }
      if (data.size() == 8) {
        cancel();
        return true;
      }
      record fields;
      std::memcpy(&fields, data.data() + 8, sizeof(fields));
      if (!supported(fields)) {
        return false;
      }
      auto event = fields.kind == kCGEventScrollWheel ?
                     CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 2, 0, 0) :
                     CGEventCreate(nullptr);
      if (!event) {
        return false;
      }
      if (fields.kind == kCGEventScrollWheel) {
        for (unsigned n = 0; n < std::size(scroll_ids); ++n) {
          if (n == 2 || n == 3) {
            CGEventSetDoubleValueField(event, scroll_ids[n], fields.scroll[n]);
          } else {
            CGEventSetIntegerValueField(event, scroll_ids[n], static_cast<int64_t>(fields.scroll[n]));
          }
        }
      } else {
        CGEventSetType(event, static_cast<CGEventType>(fields.kind));
        for (unsigned n = 0; n < std::size(integer_ids); ++n) {
          CGEventSetIntegerValueField(event, static_cast<CGEventField>(integer_ids[n]), fields.integers[n]);
        }
        for (unsigned n = 0; n < std::size(real_ids); ++n) {
          CGEventSetDoubleValueField(event, static_cast<CGEventField>(real_ids[n]), fields.reals[n]);
        }
      }
      const int index = slot(event);
      if (index < 0 || !retarget(event)) {
        CFRelease(event);
        return false;
      }
      auto &last = pending[static_cast<size_t>(index)];
      if (last) {
        CFRelease(last);
      }
      const auto phase = CGEventGetIntegerValueField(event, index == 0 ? kCGScrollWheelEventScrollPhase : phase_field);
      const auto momentum = index == 0 ? CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) : 0;
      const bool active = momentum ? momentum == 1 || momentum == 2 : phase == 1 || phase == 2 || phase == 128;
      last = active ? CGEventCreateCopy(event) : nullptr;
      send(event);
      CFRelease(event);
      return true;
    }

    /**
     * @brief Retire every gesture in progress. Calling this again has no effect.
     * @param replay Whether posting is still allowed. Always release the remembered events.
     */
    void cancel(bool replay = true) {
      for (auto &event : pending) {
        if (!event) {
          continue;
        }
        if (CGEventGetType(event) == kCGEventScrollWheel) {
          const bool inertia = CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) != 0;
          CGEventSetIntegerValueField(event, kCGScrollWheelEventScrollPhase, inertia ? 0 : kCGScrollPhaseCancelled);
          CGEventSetIntegerValueField(event, kCGScrollWheelEventMomentumPhase, inertia ? 3 : 0);
          for (auto axis : {kCGScrollWheelEventDeltaAxis1, kCGScrollWheelEventDeltaAxis2, kCGScrollWheelEventFixedPtDeltaAxis1, kCGScrollWheelEventFixedPtDeltaAxis2, kCGScrollWheelEventPointDeltaAxis1, kCGScrollWheelEventPointDeltaAxis2}) {
            CGEventSetIntegerValueField(event, axis, 0);
          }
        } else {
          CGEventSetIntegerValueField(event, phase_field, kCGGesturePhaseCancelled);
          // The remembered event is the last update. AppKit reports field 114 as a delta for rotation and
          // magnification even on cancel, so clear it. Dock swipes carry absolute progress and keep it.
          const auto kind = CGEventGetIntegerValueField(event, subtype_field);
          if (CGEventGetType(event) == app && (kind == 5 || kind == 8)) {
            CGEventSetDoubleValueField(event, static_cast<CGEventField>(114), 0.0);
          }
        }
        if (replay && retarget(event)) {
          send(event);
        }
        CFRelease(event);
        event = nullptr;
      }
    }

  private:
    /**
     * @brief Replace client routing with the local time, position, and modifiers, and mark the event as a replay.
     *
     * @param event Event to prepare.
     * @return True if the event can be sent.
     */
    static bool retarget(CGEventRef event) {
      auto here = CGEventCreate(nullptr);
      if (!here) {
        return false;
      }
      CGEventSetTimestamp(event, CGEventGetTimestamp(here));
      CGEventSetLocation(event, CGEventGetLocation(here));
      CFRelease(here);
      CGEventSetIntegerValueField(event, kCGEventTargetUnixProcessID, 0);
      CGEventSetIntegerValueField(event, kCGEventTargetProcessSerialNumber, 0);
      CGEventSetIntegerValueField(event, kCGEventSourceUserData, replay_tag);
      CGEventSetFlags(event, CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState));
      return dock_hid::prepare(event);
    }

    sink_t send;  ///< Consumer of prepared events.
    std::array<CGEventRef, 9> pending {};  ///< Last event of each gesture in progress, indexed by slot.
  };
}  // namespace mac_gesture
