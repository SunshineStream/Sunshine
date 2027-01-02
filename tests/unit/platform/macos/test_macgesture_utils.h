/**
 * @file tests/unit/platform/macos/test_macgesture_utils.h
 * @brief Raw gesture frames and a non-posting event recorder shared by the macOS gesture tests.
 */
#pragma once

#ifdef __APPLE__
  // standard includes
  #include <algorithm>
  #include <bit>
  #include <cstddef>
  #include <cstdint>
  #include <span>
  #include <string_view>
  #include <vector>

  // local includes
  #include "src/platform/macos/macgesture_receive.h"

namespace mac_gesture_test {
  using frame_t = std::vector<std::uint8_t>;  ///< Complete wire frame.

  constexpr std::size_t integers_offset = 16;  ///< Offset of the signed 64-bit event fields.
  constexpr std::size_t reals_offset = 112;  ///< Offset of the floating-point event fields.
  constexpr std::size_t scroll_offset = 232;  ///< Offset of the scroll fields.
  constexpr std::size_t gesture_frame_size = 304;  ///< Header, magic, and 296-byte payload.

  /**
   * @brief Store an unsigned value in little-endian order.
   *
   * Frames are assembled by offset instead of through the production structure so a layout change fails the tests.
   *
   * @tparam Value Unsigned integer type.
   * @param frame Destination frame.
   * @param offset First destination byte.
   * @param value Value to store.
   */
  template<typename Value>
  void put(frame_t &frame, std::size_t offset, Value value) {
    for (std::size_t n = 0; n < sizeof(value); ++n) {
      frame.at(offset + n) = static_cast<std::uint8_t>(value >> (8 * n));
    }
  }

  /**
   * @brief Store a floating-point field in little-endian order.
   *
   * @param frame Destination frame.
   * @param offset First destination byte.
   * @param value Value to store.
   */
  inline void put_real(frame_t &frame, std::size_t offset, double value) {
    put(frame, offset, std::bit_cast<std::uint64_t>(value));
  }

  /**
   * @brief Create a frame with a valid header and a zeroed payload.
   *
   * @param payload_size Payload bytes after the magic.
   * @return Frame ready for its payload.
   */
  inline frame_t make_frame(std::size_t payload_size) {
    frame_t frame(8 + payload_size);
    const auto declared = static_cast<std::uint32_t>(4 + payload_size);
    for (std::size_t n = 0; n < 4; ++n) {
      frame[n] = static_cast<std::uint8_t>(declared >> (8 * (3 - n)));
    }
    std::ranges::copy(std::string_view {"MGT1"}, frame.begin() + 4);
    return frame;
  }

  /**
   * @brief Create the frame that retires every gesture in progress.
   *
   * @return Header-only frame.
   */
  inline frame_t cancel_frame() {
    return make_frame(0);
  }

  /**
   * @brief Create a trackpad gesture frame.
   *
   * Quartz stores several numbered fields in the same place, and the last one written wins. A captured event
   * reports the same value for all of them, so the frame repeats the amount like a real client does.
   *
   * @param type Quartz event type.
   * @param subtype HID gesture type.
   * @param phase Gesture phase.
   * @param amount Rotation or magnification delta, also used as the swipe progress.
   * @return Complete frame.
   */
  inline frame_t gesture_frame(std::uint32_t type, std::int64_t subtype, std::int64_t phase, double amount = 0.0) {
    auto frame = make_frame(gesture_frame_size - 8);
    put(frame, 8, type);
    put(frame, integers_offset, static_cast<std::uint64_t>(subtype));
    put(frame, integers_offset + 6 * 8, static_cast<std::uint64_t>(phase));
    for (const auto shared : {0, 1, 2, 3}) {
      put_real(frame, reals_offset + shared * 8, amount);
    }
    put_real(frame, reals_offset + 6 * 8, amount);
    return frame;
  }

  /**
   * @brief Create a Dock swipe frame.
   *
   * @param phase Gesture phase.
   * @param motion Swipe axis.
   * @param progress Distance from the start of the swipe.
   * @param velocity Horizontal velocity.
   * @return Complete frame.
   */
  inline frame_t swipe_frame(std::int64_t phase, std::uint32_t motion, double progress, double velocity) {
    auto frame = gesture_frame(30, 23, phase, progress);
    put(frame, integers_offset + 5 * 8, std::uint64_t {motion});
    for (const auto shared : {4, 12}) {
      put_real(frame, reals_offset + shared * 8, std::bit_cast<float>(motion));
    }
    put_real(frame, reals_offset + 9 * 8, velocity);
    return frame;
  }

  /**
   * @brief Create a trackpad scroll frame.
   *
   * @param phase Scroll phase.
   * @param momentum Momentum phase.
   * @param vertical Vertical movement in points.
   * @param horizontal Horizontal movement in points.
   * @return Complete frame.
   */
  inline frame_t scroll_frame(int phase, int momentum, int vertical, int horizontal) {
    auto frame = make_frame(gesture_frame_size - 8);
    put(frame, 8, std::uint32_t {kCGEventScrollWheel});
    put_real(frame, scroll_offset + 4 * 8, vertical);
    put_real(frame, scroll_offset + 5 * 8, horizontal);
    put_real(frame, scroll_offset + 6 * 8, phase);
    put_real(frame, scroll_offset + 7 * 8, momentum);
    put_real(frame, scroll_offset + 8 * 8, 1);
    return frame;
  }

  /**
   * @brief Fields observed on one replayed event.
   */
  struct event_t {
    int type;  ///< Quartz event type.
    std::int64_t subtype;  ///< HID gesture type.
    std::int64_t phase;  ///< Gesture phase, or scroll phase for scroll events.
    std::int64_t momentum;  ///< Momentum phase of scroll events.
    std::int64_t vertical;  ///< Vertical scroll movement in points.
    std::int64_t horizontal;  ///< Horizontal scroll movement in points.
    double amount;  ///< Rotation or magnification delta.
    double progress;  ///< Swipe progress.
    std::int64_t tag;  ///< Replay marker.
    std::int64_t target;  ///< Destination process, zero for normal routing.
    int attached_phase;  ///< Phase of the attached HID swipe, or -1 without one.
    double attached_progress;  ///< Progress of the attached HID swipe.
    double attached_velocity;  ///< Horizontal velocity of the attached HID swipe.
  };

  inline std::vector<event_t> events;  ///< Events delivered since the last clear.

  /**
   * @brief Record an event instead of posting it.
   *
   * @param event Event prepared by a receiver.
   */
  inline void record_event(CGEventRef event) {
    const auto integer = [event](auto field) {
      return CGEventGetIntegerValueField(event, static_cast<CGEventField>(field));
    };
    const auto real = [event](int field) {
      return CGEventGetDoubleValueField(event, static_cast<CGEventField>(field));
    };
    const auto type = static_cast<int>(CGEventGetType(event));
    const bool scroll = type == kCGEventScrollWheel;

    int attached_phase = -1;
    double attached_progress = 0;
    double attached_velocity = 0;
    if (const auto &hid = mac_gesture::dock_hid::api(); hid.available()) {
      const auto value = hid.resolve<double (*)(CFTypeRef, unsigned)>(hid.kit, "IOHIDEventGetDoubleValue");
      const auto children = hid.resolve<CFArrayRef (*)(CFTypeRef)>(hid.kit, "IOHIDEventGetChildren");
      if (const auto attached = hid.copy(event)) {
        if (hid.kind(attached) == 23) {
          attached_phase = hid.get_phase(attached);
          attached_progress = value(attached, 23 << 16 | 2);
          if (const auto list = children(attached); list && CFArrayGetCount(list) > 0) {
            attached_velocity = value(CFArrayGetValueAtIndex(list, 0), 9 << 16);
          }
        }
        CFRelease(attached);
      }
    }

    events.push_back({
      type,
      scroll ? 0 : integer(110),
      scroll ? integer(kCGScrollWheelEventScrollPhase) : integer(132),
      scroll ? integer(kCGScrollWheelEventMomentumPhase) : 0,
      scroll ? integer(kCGScrollWheelEventPointDeltaAxis1) : 0,
      scroll ? integer(kCGScrollWheelEventPointDeltaAxis2) : 0,
      scroll ? 0.0 : real(114),
      scroll ? 0.0 : real(124),
      integer(kCGEventSourceUserData),
      integer(kCGEventTargetUnixProcessID),
      attached_phase,
      attached_progress,
      attached_velocity,
    });
  }
}  // namespace mac_gesture_test
#endif
