/**
 * @file tests/unit/platform/macos/test_macgesture_receive.cpp
 * @brief Tests for decoding, replaying, and retiring native macOS gestures without posting events.
 */

#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"
  #include "test_macgesture_utils.h"

  // standard includes
  #include <array>
  #include <cstdlib>
  #include <format>
  #include <limits>
  #include <ranges>
  #include <tuple>

using namespace mac_gesture_test;

namespace {
  int permission_checks = 0;  ///< Number of permission preflights.
  int symbol_checks = 0;  ///< Number of private function lookups.
  mac_gesture::dock_hid::bridge fake_bridge;  ///< Private functions reported to the code under test.

  /**
   * @brief Report that events may be posted.
   *
   * @return Always true.
   */
  bool allow_posting() {
    ++permission_checks;
    return true;
  }

  /**
   * @brief Report that events may not be posted.
   *
   * @return Always false.
   */
  bool deny_posting() {
    ++permission_checks;
    return false;
  }

  /**
   * @brief Access the private functions selected by the test.
   *
   * @return Test-owned function table.
   */
  const mac_gesture::dock_hid::bridge &select_bridge() {
    ++symbol_checks;
    return fake_bridge;
  }

  /**
   * @brief Create a function table whose entries are present but must not be called.
   *
   * @return Function table independent of the macOS version running the tests.
   */
  mac_gesture::dock_hid::bridge complete_bridge() {
    mac_gesture::dock_hid::bridge bridge;
    bridge.create = [](auto...) -> CFTypeRef {
      return nullptr;
    };
    bridge.integer = [](auto...) {
      // Never called.
    };
    bridge.real = [](auto...) {
      // Never called.
    };
    bridge.append = [](auto...) {
      // Never called.
    };
    bridge.attach = [](auto...) {
      // Never called.
    };
    bridge.copy = [](auto...) -> CFTypeRef {
      return nullptr;
    };
    bridge.kind = [](auto...) {
      return 0U;
    };
    bridge.get_phase = [](auto...) {
      return std::uint16_t {};
    };
    return bridge;
  }
}  // namespace

/**
 * @brief Fixture with a receiver that records events instead of posting them.
 */
class MacGestureReceiverTest: public BaseTest {
protected:
  /**
   * @brief Discard events left by an earlier test.
   */
  void SetUp() override {
    BaseTest::SetUp();
    events.clear();
  }

  mac_gesture::receiver receiver {record_event};  ///< Receiver under test.
};

/**
 * @brief Fixture that restores the capability fakes after each test.
 */
class MacGestureCapabilityTest: public BaseTest {
protected:
  /**
   * @brief Start with a complete function table and no recorded checks.
   */
  void SetUp() override {
    BaseTest::SetUp();
    permission_checks = 0;
    symbol_checks = 0;
    fake_bridge = complete_bridge();
  }
};

/**
 * @brief Gestures stay off, and nothing is probed, until the caller opts in.
 */
TEST_F(MacGestureCapabilityTest, ProbesNothingUntilTheUserOptsIn) {
  EXPECT_FALSE(mac_gesture::enabled());
  EXPECT_FALSE(mac_gesture::enabled(false, allow_posting, select_bridge));
  EXPECT_EQ(permission_checks, 0);
  EXPECT_EQ(symbol_checks, 0);

  EXPECT_TRUE(mac_gesture::enabled(true, allow_posting, select_bridge));
  EXPECT_EQ(permission_checks, 1);
  EXPECT_EQ(symbol_checks, 1);
}

/**
 * @brief Without permission to post events, gestures are unavailable.
 */
TEST_F(MacGestureCapabilityTest, RequiresPermissionToPost) {
  EXPECT_FALSE(mac_gesture::enabled(true, deny_posting, select_bridge));
  EXPECT_EQ(permission_checks, 1);
}

/**
 * @brief Every private function is required, so a partial macOS implementation is never advertised.
 */
TEST_F(MacGestureCapabilityTest, RequiresEveryPrivateFunction) {
  const auto missing = [](auto member) {
    fake_bridge = complete_bridge();
    fake_bridge.*member = nullptr;
    return !fake_bridge.available() && !mac_gesture::enabled(true, allow_posting, select_bridge);
  };
  using mac_gesture::dock_hid::bridge;
  EXPECT_TRUE(missing(&bridge::create));
  EXPECT_TRUE(missing(&bridge::integer));
  EXPECT_TRUE(missing(&bridge::real));
  EXPECT_TRUE(missing(&bridge::append));
  EXPECT_TRUE(missing(&bridge::attach));
  EXPECT_TRUE(missing(&bridge::copy));
  EXPECT_TRUE(missing(&bridge::kind));
  EXPECT_TRUE(missing(&bridge::get_phase));
  EXPECT_EQ(bridge::resolve<void *>(nullptr, "IOHIDEventCreate"), nullptr);
}

/**
 * @brief The development environment variable neither enables nor blocks gestures.
 */
TEST_F(MacGestureCapabilityTest, IgnoresTheDevelopmentEnvironmentVariable) {
  ASSERT_EQ(setenv("SUNSHINE_MAC_GESTURE_LAB", "1", 1), 0);
  EXPECT_FALSE(mac_gesture::enabled(false, allow_posting, select_bridge));
  ASSERT_EQ(unsetenv("SUNSHINE_MAC_GESTURE_LAB"), 0);
  EXPECT_TRUE(mac_gesture::enabled(true, allow_posting, select_bridge));
}

/**
 * @brief The field order is part of the wire format shared with Moonlight.
 */
TEST(MacGestureFrameTest, KeepsTheWireLayout) {
  constexpr std::array integer_fields {110, 115, 117, 121, 122, 123, 132, 133, 134, 135, 136, 138};
  constexpr std::array real_fields {113, 114, 116, 118, 119, 120, 124, 125, 126, 129, 130, 131, 139, 140, 142};
  constexpr std::array scroll_fields {11, 12, 93, 94, 96, 97, 99, 123, 88};
  EXPECT_TRUE(std::ranges::equal(mac_gesture::integer_ids, integer_fields));
  EXPECT_TRUE(std::ranges::equal(mac_gesture::real_ids, real_fields));
  EXPECT_TRUE(std::ranges::equal(mac_gesture::scroll_ids, scroll_fields, {}, [](CGEventField field) {
    return static_cast<int>(field);
  }));
  EXPECT_EQ(offsetof(mac_gesture::record, integers), integers_offset - 8);
  EXPECT_EQ(offsetof(mac_gesture::record, reals), reals_offset - 8);
  EXPECT_EQ(offsetof(mac_gesture::record, scroll), scroll_offset - 8);
  EXPECT_EQ(8 + sizeof(mac_gesture::record), gesture_frame_size);
}

/**
 * @brief Only the two complete frame sizes with a matching length and magic are valid.
 */
TEST(MacGestureFrameTest, AcceptsOnlyCompleteFrames) {
  EXPECT_TRUE(mac_gesture::valid_frame(cancel_frame()));
  const auto frame = gesture_frame(29, 8, 1);
  EXPECT_TRUE(mac_gesture::valid_frame(frame));

  for (std::size_t size = 0; size < frame.size(); ++size) {
    EXPECT_FALSE(mac_gesture::valid_frame(std::span {frame}.first(size))) << size;
  }
  for (std::size_t byte = 0; byte < 8; ++byte) {
    for (auto corrupt : {frame, cancel_frame()}) {
      corrupt[byte] ^= 1;
      EXPECT_FALSE(mac_gesture::valid_frame(corrupt)) << byte;
    }
  }
  EXPECT_FALSE(mac_gesture::valid_frame(make_frame(gesture_frame_size - 8 + 1)));
  EXPECT_FALSE(mac_gesture::valid_frame(make_frame(1)));
}

/**
 * @brief Keys, buttons, raw contacts, and out-of-range values never become events.
 */
TEST_F(MacGestureReceiverTest, RejectsEverythingThatIsNotAGesture) {
  const auto rejected = [this](const frame_t &frame) {
    return !receiver.accept(frame) && events.empty();
  };
  for (std::uint32_t type = 0; type < 256; ++type) {
    if (type != 22 && type != 29 && type != 30 && type != 31) {
      EXPECT_TRUE(rejected(gesture_frame(type, 8, 1))) << type;
    }
  }
  for (const auto subtype : {0, 1, 2, 3, 4, 6, 7, 9, 11, 15, 17, 24, 32, 99}) {
    EXPECT_TRUE(rejected(gesture_frame(29, subtype, 1))) << subtype;
  }
  EXPECT_TRUE(rejected(gesture_frame(30, 5, 1)));
  EXPECT_TRUE(rejected(gesture_frame(31, 8, 1)));
  for (const auto phase : {-1, 3, 5, 7, 9, 16, 64, 127, 129, 256}) {
    EXPECT_TRUE(rejected(gesture_frame(29, 8, phase))) << phase;
    EXPECT_TRUE(rejected(scroll_frame(phase, 0, 1, 1))) << phase;
  }

  auto frame = gesture_frame(29, 8, 1);
  frame[12] = 1;  // Reserved bytes must stay zero.
  EXPECT_TRUE(rejected(frame));
  for (const auto value : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -1e10}) {
    for (std::size_t field = 0; field < std::size(mac_gesture::real_ids); ++field) {
      frame = gesture_frame(29, 8, 1);
      put_real(frame, reals_offset + field * 8, value);
      EXPECT_TRUE(rejected(frame)) << field << ' ' << value;
    }
    for (std::size_t field = 0; field < std::size(mac_gesture::scroll_ids); ++field) {
      frame = scroll_frame(1, 0, 1, 1);
      put_real(frame, scroll_offset + field * 8, value);
      EXPECT_TRUE(rejected(frame)) << field << ' ' << value;
    }
  }

  // A mouse wheel has no phase, and a wheel that is not continuous is not a trackpad.
  EXPECT_TRUE(rejected(scroll_frame(0, 0, 1, 1)));
  EXPECT_TRUE(rejected(scroll_frame(0, 4, 1, 1)));
  frame = scroll_frame(1, 0, 1, 1);
  put_real(frame, scroll_offset + 8 * 8, 0);
  EXPECT_TRUE(rejected(frame));

  receiver.cancel();
  EXPECT_TRUE(events.empty());
  EXPECT_TRUE(receiver.accept(gesture_frame(29, 8, 1)));
  EXPECT_EQ(events.size(), 1);
}

/**
 * @brief Each gesture family keeps its type, phases, and real end value, and is marked as a replay.
 */
TEST_F(MacGestureReceiverTest, ReplaysEveryGestureFamily) {
  constexpr std::array<std::pair<int, int>, 10> families {{{29, 5}, {29, 8}, {29, 16}, {29, 22}, {29, 23}, {29, 27}, {30, 8}, {30, 22}, {30, 23}, {31, 27}}};
  const bool dock_available = mac_gesture::dock_hid::api().available();
  for (const auto &[type, subtype] : families) {
    const bool dock_swipe = type == 30 && subtype == 23;
    if (dock_swipe && !dock_available) {
      continue;  // This macOS version cannot replay Dock swipes, so gestures are never enabled on it.
    }
    for (const auto phase : {1, 2, 4}) {
      SCOPED_TRACE(std::format("type {} subtype {} phase {}", type, subtype, phase));
      events.clear();
      ASSERT_TRUE(receiver.accept(gesture_frame(type, subtype, phase, 0.375)));
      ASSERT_EQ(events.size(), 1);
      const auto &event = events.front();
      EXPECT_EQ(event.type, type);
      EXPECT_EQ(event.subtype, subtype);
      EXPECT_EQ(event.phase, phase);
      EXPECT_NEAR(dock_swipe ? event.progress : event.amount, 0.375, 0.0001);
      EXPECT_EQ(event.tag, mac_gesture::replay_tag);
      EXPECT_EQ(event.target, 0);
      EXPECT_EQ(event.attached_phase, dock_swipe ? phase : -1);
    }
    events.clear();
    receiver.cancel();
    EXPECT_TRUE(events.empty()) << "a finished gesture must not be cancelled";
  }
}

/**
 * @brief Scrolling keeps its direction, pixel distance, phase, and momentum.
 */
TEST_F(MacGestureReceiverTest, ReplaysScrollAndMomentum) {
  for (const auto &[phase, momentum] : {std::pair {1, 0}, {2, 0}, {4, 0}, {0, 1}, {0, 2}, {0, 3}}) {
    events.clear();
    ASSERT_TRUE(receiver.accept(scroll_frame(phase, momentum, 13, -14)));
    ASSERT_EQ(events.size(), 1);
    const auto &event = events.front();
    EXPECT_EQ(event.type, kCGEventScrollWheel);
    EXPECT_EQ(event.phase, phase);
    EXPECT_EQ(event.momentum, momentum);
    EXPECT_EQ(event.vertical, 13);
    EXPECT_EQ(event.horizontal, -14);
    EXPECT_EQ(event.tag, mac_gesture::replay_tag);
  }
  events.clear();
  receiver.cancel();
  EXPECT_TRUE(events.empty());
}

/**
 * @brief A synthetic cancel must not repeat the last rotation or magnification delta.
 */
TEST_F(MacGestureReceiverTest, CancelsRotationAndPinchWithoutMovement) {
  for (const auto subtype : {5, 8}) {
    for (const auto phase : {1, 2, 128}) {
      SCOPED_TRACE(std::format("subtype {} phase {}", subtype, phase));
      ASSERT_TRUE(receiver.accept(gesture_frame(29, subtype, phase, 0.5)));
      ASSERT_DOUBLE_EQ(events.back().amount, 0.5);
      events.clear();
      receiver.cancel();
      ASSERT_EQ(events.size(), 1);
      EXPECT_EQ(events.front().subtype, subtype);
      EXPECT_EQ(events.front().phase, 8);
      EXPECT_DOUBLE_EQ(events.front().amount, 0.0);
      EXPECT_EQ(events.front().tag, mac_gesture::replay_tag);
      receiver.cancel();
      EXPECT_EQ(events.size(), 1) << "cancelling twice must not repeat the event";
    }
  }
}

/**
 * @brief Swipe progress is absolute, so a synthetic cancel keeps it and retires the attached HID event too.
 */
TEST_F(MacGestureReceiverTest, CancelsDockSwipeAtItsLastPosition) {
  if (!mac_gesture::dock_hid::api().available()) {
    GTEST_SKIP() << "This macOS version has no Dock swipe support";
  }
  ASSERT_TRUE(receiver.accept(swipe_frame(1, 1, 0.125, 0)));
  ASSERT_TRUE(receiver.accept(swipe_frame(2, 1, 0.375, 2.5)));
  EXPECT_EQ(events.back().attached_phase, 2);
  EXPECT_NEAR(events.back().attached_progress, 0.375, 0.0001);
  EXPECT_NEAR(events.back().attached_velocity, 2.5, 0.0001);
  events.clear();
  receiver.cancel();
  ASSERT_EQ(events.size(), 1);
  EXPECT_EQ(events.front().phase, 8);
  EXPECT_NEAR(events.front().progress, 0.375, 0.0001);
  EXPECT_EQ(events.front().attached_phase, 8);
  EXPECT_NEAR(events.front().attached_progress, 0.375, 0.0001);
  EXPECT_DOUBLE_EQ(events.front().attached_velocity, 0.0);
}

/**
 * @brief Values that do not fit the HID fixed-point format are refused instead of being truncated.
 */
TEST_F(MacGestureReceiverTest, RejectsDockSwipeOutsideTheHidRange) {
  EXPECT_FALSE(receiver.accept(swipe_frame(1, 1, 32768.0, 0)));
  EXPECT_FALSE(receiver.accept(swipe_frame(1, 1, 0.5, -32768.0)));
  EXPECT_FALSE(receiver.accept(swipe_frame(1, 16, 0.5, 0)));
  receiver.cancel();
  EXPECT_TRUE(events.empty());
}

/**
 * @brief Cancelled scrolling stops in place, and cancelled momentum ends instead of restarting the scroll.
 */
TEST_F(MacGestureReceiverTest, CancelsScrollAndMomentumWithoutMovement) {
  for (const auto &[phase, momentum, cancelled_phase, cancelled_momentum] : {std::tuple {1, 0, 8, 0}, {2, 0, 8, 0}, {128, 0, 8, 0}, {0, 1, 0, 3}, {0, 2, 0, 3}}) {
    SCOPED_TRACE(std::format("phase {} momentum {}", phase, momentum));
    ASSERT_TRUE(receiver.accept(scroll_frame(phase, momentum, 13, -14)));
    events.clear();
    receiver.cancel();
    ASSERT_EQ(events.size(), 1);
    EXPECT_EQ(events.front().phase, cancelled_phase);
    EXPECT_EQ(events.front().momentum, cancelled_momentum);
    EXPECT_EQ(events.front().vertical, 0);
    EXPECT_EQ(events.front().horizontal, 0);
  }
}

/**
 * @brief The header-only frame retires every gesture in progress once, whatever its family.
 */
TEST_F(MacGestureReceiverTest, CancelFrameRetiresAllGesturesOnce) {
  ASSERT_TRUE(receiver.accept(scroll_frame(2, 0, 13, -14)));
  ASSERT_TRUE(receiver.accept(gesture_frame(29, 5, 2, 0.5)));
  ASSERT_TRUE(receiver.accept(gesture_frame(29, 8, 2, 0.5)));
  ASSERT_TRUE(receiver.accept(gesture_frame(29, 22, 0)));  // Smart magnify has no phases to retire.
  EXPECT_FALSE(receiver.accept(gesture_frame(29, 8, 3)));  // A rejected frame must not disturb the pinch.
  events.clear();
  EXPECT_TRUE(receiver.accept(cancel_frame()));
  ASSERT_EQ(events.size(), 3);
  for (const auto &event : events) {
    EXPECT_EQ(event.phase, 8);
  }
  EXPECT_TRUE(receiver.accept(cancel_frame()));
  EXPECT_EQ(events.size(), 3);
}
#endif
