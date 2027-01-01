/**
 * @file tests/unit/test_input.cpp
 * @brief Tests for input packet batching, retained stream input, and virtual gamepad lifecycle behavior.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Input.h>
}

// local includes
#include "src/config.h"
#include "src/input.h"
#include "src/platform/virtualhid_input.h"
#include "src/utility.h"
#include "src/video.h"
#ifdef SUNSHINE_BUILD_WAYLAND
  #include "src/platform/linux/display_geometry.h"
  #include "src/platform/linux/wayland.h"
#endif

namespace {
  /**
   * @brief Protocol metadata for a fixed-size input packet.
   */
  struct input_packet_spec_t {
    std::uint32_t magic;  ///< Packet type identifier.
    std::size_t size;  ///< Complete fixed packet size.
  };

  /**
   * @brief Create raw input bytes with a caller-selected header and buffer size.
   *
   * @param magic Packet type identifier.
   * @param declared_size Packet size declared after the size field.
   * @param actual_size Number of bytes available in the packet buffer.
   * @return Raw packet bytes.
   */
  std::vector<std::uint8_t> make_input_packet(std::uint32_t magic, std::uint32_t declared_size, std::size_t actual_size) {
    std::vector<std::uint8_t> packet(actual_size);
    const NV_INPUT_HEADER header {
      util::endian::big(declared_size),
      util::endian::little(magic),
    };
    if (!packet.empty()) {
      std::memcpy(packet.data(), &header, std::min(packet.size(), sizeof(header)));
    }
    return packet;
  }

  /**
   * @brief Queue one fixed-size client packet without running the input worker.
   *
   * @tparam Packet Moonlight packet type.
   * @param stream_input Stream receiving the packet.
   * @param packet Packet payload to serialize.
   * @param magic Protocol packet type identifier.
   * @param source Optional mailbox identifying the sending transport.
   */
  template<class Packet>
  void queue_input_packet(const std::shared_ptr<input::input_t> &stream_input, Packet packet, std::uint32_t magic, const safe::mail_t &source = {}) {
    packet.header.size = util::endian::big<std::uint32_t>(sizeof(packet) - sizeof(packet.header.size));
    packet.header.magic = util::endian::little(magic);
    std::vector<std::uint8_t> bytes(sizeof(packet));
    std::memcpy(bytes.data(), &packet, sizeof(packet));
    input::passthrough(stream_input, std::move(bytes), source);
  }

  /**
   * @brief Verify batching a repeated packet around a potentially different packet.
   *
   * @tparam Packet Fixed-size protocol packet type.
   * @param original Packet repeated before and after the different packet.
   * @param different Packet that may introduce a batching boundary.
   * @param magic Protocol identifier shared by the packets.
   * @param expected Expected number of dispatched packets.
   */
  template<class Packet>
  void expect_packet_dispatches(Packet original, Packet different, std::uint32_t magic, std::size_t expected) {
    SCOPED_TRACE(magic);
    auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "packet-batching");
    ASSERT_NE(stream_input, nullptr);
    std::size_t dispatch_count = 0;
    input::testing::set_input_packet_hook([magic, &dispatch_count](std::uint32_t dispatched_magic) {
      EXPECT_EQ(dispatched_magic, magic);
      ++dispatch_count;
    });
    for (auto packet : {original, different, original}) {
      queue_input_packet(stream_input, packet, magic);
    }
    input::testing::process_queued_messages(stream_input);
    input::testing::set_input_packet_hook({});
    EXPECT_EQ(dispatch_count, expected);
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);
  }

  /**
   * @brief Fixture that installs a fake global virtual input backend.
   */
  class InputGamepadSessionTest: public ::testing::Test {
  protected:
    /**
     * @brief Preserve configuration and install observable fake devices.
     */
    void SetUp() override {
      original_input_ = config::input;
      config::input.controller = true;
      config::input.keyboard = true;
      config::input.mouse = true;
      config::input.gamepad = "xseries";

      auto platform_input = platf::input();
      ASSERT_TRUE(platform_input);
      auto &context = platf::virtualhid::get_input_context(platform_input);
      context = platf::virtualhid::input_context_t {lvh::BackendKind::fake};
      context_ = &context;
      runtime_ = context.runtime.get();
      ASSERT_NE(runtime_, nullptr);
      input::testing::set_platform_input(std::move(platform_input));
    }

    /**
     * @brief Destroy retained test sessions and restore configuration.
     */
    void TearDown() override {
      input::testing::set_input_packet_hook({});
      input::testing::set_input_task_sink({});
      input::terminate_gamepads();
      input::testing::set_platform_input({});
      context_ = nullptr;
      runtime_ = nullptr;
      config::input = std::move(original_input_);
    }

    /**
     * @brief Access the fake runtime installed for the current test.
     *
     * @return Fake libvirtualhid runtime.
     */
    lvh::Runtime &runtime() const {
      return *runtime_;
    }

    /**
     * @brief Access the shared libvirtualhid input context installed for the test.
     *
     * @return Fake input context.
     */
    platf::virtualhid::input_context_t &context() const {
      return *context_;
    }

  private:
    platf::virtualhid::input_context_t *context_ = nullptr;  ///< Fake input context installed in the global backend.
    lvh::Runtime *runtime_ = nullptr;  ///< Fake runtime installed in the global input backend.
    config::input_t original_input_;  ///< Input configuration restored after each test.
  };
}  // namespace

TEST(InputPacketValidationTest, RejectsEveryBufferShorterThanTheHeader) {
  for (std::size_t actual_size = 0; actual_size < sizeof(NV_INPUT_HEADER); ++actual_size) {
    const auto packet = make_input_packet(UTF8_TEXT_EVENT_MAGIC, sizeof(std::uint32_t), actual_size);
    EXPECT_FALSE(input::testing::is_valid_input_packet(packet)) << "actual_size=" << actual_size;
  }
}

TEST(InputPacketValidationTest, RejectsDeclaredSizesOutsideTheAvailableBuffer) {
  constexpr std::uint32_t unknown_magic = 0x12345678;
  for (std::uint32_t declared_size = 0; declared_size < sizeof(std::uint32_t); ++declared_size) {
    const auto packet = make_input_packet(unknown_magic, declared_size, sizeof(NV_INPUT_HEADER));
    EXPECT_FALSE(input::testing::is_valid_input_packet(packet)) << "declared_size=" << declared_size;
  }

  const auto truncated_packet = make_input_packet(unknown_magic, sizeof(std::uint32_t) + 1, sizeof(NV_INPUT_HEADER));
  EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_packet));

  const auto overflowing_size = make_input_packet(
    unknown_magic,
    std::numeric_limits<std::uint32_t>::max(),
    sizeof(NV_INPUT_HEADER)
  );
  EXPECT_FALSE(input::testing::is_valid_input_packet(overflowing_size));
}

TEST(InputPacketValidationTest, ValidatesUnicodePacketBoundsWithoutOverflow) {
  const auto empty_packet = make_input_packet(UTF8_TEXT_EVENT_MAGIC, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER));
  EXPECT_TRUE(input::testing::is_valid_input_packet(empty_packet));

  constexpr std::uint32_t maximum_declared_size = sizeof(std::uint32_t) + UTF8_TEXT_EVENT_MAX_COUNT;
  const auto maximum_packet = make_input_packet(
    UTF8_TEXT_EVENT_MAGIC,
    maximum_declared_size,
    sizeof(std::uint32_t) + maximum_declared_size
  );
  EXPECT_TRUE(input::testing::is_valid_input_packet(maximum_packet));

  const auto oversized_text = make_input_packet(
    UTF8_TEXT_EVENT_MAGIC,
    maximum_declared_size + 1,
    sizeof(std::uint32_t) + maximum_declared_size + 1
  );
  EXPECT_FALSE(input::testing::is_valid_input_packet(oversized_text));

  const auto truncated_text = make_input_packet(UTF8_TEXT_EVENT_MAGIC, maximum_declared_size, sizeof(NV_INPUT_HEADER));
  EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_text));
}

TEST(InputPacketValidationTest, EnforcesEveryFixedPacketSize) {
  constexpr std::array packet_specs {
    input_packet_spec_t {MOUSE_MOVE_REL_MAGIC, sizeof(NV_REL_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_MOVE_ABS_MAGIC, sizeof(NV_ABS_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_BUTTON_DOWN_EVENT_MAGIC, sizeof(NV_MOUSE_BUTTON_PACKET)},
    input_packet_spec_t {MOUSE_BUTTON_UP_EVENT_MAGIC, sizeof(NV_MOUSE_BUTTON_PACKET)},
    input_packet_spec_t {SCROLL_MAGIC, sizeof(NV_SCROLL_PACKET)},
    input_packet_spec_t {SS_HSCROLL_MAGIC, sizeof(SS_HSCROLL_PACKET)},
    input_packet_spec_t {KEY_DOWN_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET)},
    input_packet_spec_t {KEY_UP_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET)},
    input_packet_spec_t {MULTI_CONTROLLER_MAGIC, sizeof(NV_MULTI_CONTROLLER_PACKET)},
    input_packet_spec_t {SS_TOUCH_MAGIC, sizeof(SS_TOUCH_PACKET)},
    input_packet_spec_t {SS_PEN_MAGIC, sizeof(SS_PEN_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_ARRIVAL_MAGIC, sizeof(SS_CONTROLLER_ARRIVAL_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_MOTION_MAGIC, sizeof(SS_CONTROLLER_MOTION_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_BATTERY_MAGIC, sizeof(SS_CONTROLLER_BATTERY_PACKET)},
  };

  for (const auto &[magic, size] : packet_specs) {
    const auto declared_size = static_cast<std::uint32_t>(size - sizeof(std::uint32_t));
    const auto valid_packet = make_input_packet(magic, declared_size, size);
    EXPECT_TRUE(input::testing::is_valid_input_packet(valid_packet)) << "magic=" << magic;

    const auto trailing_bytes = make_input_packet(magic, declared_size, size + 8);
    EXPECT_TRUE(input::testing::is_valid_input_packet(trailing_bytes)) << "magic=" << magic;

    const auto wrong_declared_size = make_input_packet(magic, declared_size - 1, size);
    EXPECT_FALSE(input::testing::is_valid_input_packet(wrong_declared_size)) << "magic=" << magic;

    const auto oversized_declared_size = make_input_packet(magic, declared_size + 1, size + 1);
    EXPECT_FALSE(input::testing::is_valid_input_packet(oversized_declared_size)) << "magic=" << magic;

    const auto truncated_packet = make_input_packet(magic, declared_size, size - 1);
    EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_packet)) << "magic=" << magic;
  }
}

/**
 * @brief Check the Gen 5 wire IDs independently of Moonlight's header definitions.
 *
 * Unknown packet types allow an empty payload, but these mouse and controller packets require one.
 */
TEST(InputPacketValidationTest, RejectsHeaderOnlyGen5MouseAndControllerPackets) {
  for (const std::uint32_t magic : {0x07u, 0x08u, 0x09u, 0x0Au, 0x0Cu}) {
    const auto packet = make_input_packet(magic, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER));
    EXPECT_FALSE(input::testing::is_valid_input_packet(packet)) << "magic=" << magic;
  }
}

TEST(InputPacketValidationTest, PreservesUnknownPacketHandlingWithinDeclaredBounds) {
  constexpr std::uint32_t unknown_magic = 0x12345678;
  const auto packet = make_input_packet(unknown_magic, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER));
  EXPECT_TRUE(input::testing::is_valid_input_packet(packet));
}

TEST_F(InputGamepadSessionTest, RejectsMalformedBatchablePacketsAtQueueIngress) {
  ASSERT_FALSE(task_pool.running());
  const std::shared_ptr<input::input_t> empty_input;
  EXPECT_EQ(input::testing::queued_input_packet_count(empty_input), 0);

  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "packet-validation-client");
  ASSERT_NE(stream_input, nullptr);

  auto short_header = make_input_packet(SS_PEN_MAGIC, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER) - 1);
  input::passthrough(stream_input, std::move(short_header));
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);

  constexpr std::array batchable_packet_specs {
    input_packet_spec_t {MOUSE_MOVE_REL_MAGIC, sizeof(NV_REL_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_MOVE_ABS_MAGIC, sizeof(NV_ABS_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {SCROLL_MAGIC, sizeof(NV_SCROLL_PACKET)},
    input_packet_spec_t {SS_HSCROLL_MAGIC, sizeof(SS_HSCROLL_PACKET)},
    input_packet_spec_t {MULTI_CONTROLLER_MAGIC, sizeof(NV_MULTI_CONTROLLER_PACKET)},
    input_packet_spec_t {SS_TOUCH_MAGIC, sizeof(SS_TOUCH_PACKET)},
    input_packet_spec_t {SS_PEN_MAGIC, sizeof(SS_PEN_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_MOTION_MAGIC, sizeof(SS_CONTROLLER_MOTION_PACKET)},
  };

  std::size_t valid_packet_count = 0;
  for (const auto &[magic, size] : batchable_packet_specs) {
    const auto declared_size = static_cast<std::uint32_t>(size - sizeof(std::uint32_t));

    auto truncated_packet = make_input_packet(magic, declared_size, size - 1);
    input::passthrough(stream_input, std::move(truncated_packet));
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;

    auto valid_packet = make_input_packet(magic, declared_size, size);
    input::passthrough(stream_input, std::move(valid_packet));
    ++valid_packet_count;
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;

    auto oversized_declared_size = make_input_packet(magic, declared_size + 1, size + 1);
    input::passthrough(stream_input, std::move(oversized_declared_size));
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;
  }
}

TEST_F(InputGamepadSessionTest, SerializesArrivalAndStatePacketsForOneController) {
  ASSERT_FALSE(task_pool.running());
  config::input.gamepad = "auto";

  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "simultaneous-controller-packets");
  ASSERT_NE(stream_input, nullptr);
  std::vector<std::shared_ptr<input::input_t>> scheduled;
  input::testing::set_input_task_sink([&](std::shared_ptr<input::input_t> input) {
    scheduled.push_back(std::move(input));
  });

  SS_CONTROLLER_ARRIVAL_PACKET arrival {};
  arrival.header.size = util::endian::big<std::uint32_t>(sizeof(arrival) - sizeof(arrival.header.size));
  arrival.header.magic = util::endian::little(SS_CONTROLLER_ARRIVAL_MAGIC);
  arrival.controllerNumber = 0;
  arrival.type = LI_CTYPE_NINTENDO;

  NV_MULTI_CONTROLLER_PACKET state {};
  state.header.size = util::endian::big<std::uint32_t>(sizeof(state) - sizeof(state.header.size));
  state.header.magic = util::endian::little(MULTI_CONTROLLER_MAGIC);
  state.controllerNumber = 0;
  state.activeGamepadMask = 1;

  std::vector<std::uint8_t> arrival_bytes(sizeof(arrival));
  std::memcpy(arrival_bytes.data(), &arrival, sizeof(arrival));
  input::passthrough(stream_input, std::move(arrival_bytes));
  ASSERT_EQ(scheduled.size(), 1);
  EXPECT_EQ(scheduled.front(), stream_input);

  std::promise<void> arrival_started;
  std::promise<void> release_arrival;
  const auto release_signal = release_arrival.get_future().share();
  input::testing::set_input_packet_hook([&](std::uint32_t magic) {
    if (magic == SS_CONTROLLER_ARRIVAL_MAGIC) {
      arrival_started.set_value();
      release_signal.wait();
    }
  });

  std::jthread worker {input::testing::process_queued_messages, stream_input};
  const auto arrival_status = arrival_started.get_future().wait_for(std::chrono::seconds {5});
  if (arrival_status != std::future_status::ready) {
    release_arrival.set_value();
    worker.join();
    FAIL() << "Controller arrival packet did not reach the dispatch hook";
  }

  std::vector<std::uint8_t> state_bytes(sizeof(state));
  std::memcpy(state_bytes.data(), &state, sizeof(state));
  input::passthrough(stream_input, std::move(state_bytes));
  EXPECT_EQ(scheduled.size(), 1);
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 1);

  auto other_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "independent-input-stream");
  if (!other_input) {
    release_arrival.set_value();
    worker.join();
    FAIL() << "Could not create independent input stream";
  }
  input::passthrough(other_input, make_input_packet(0x12345678, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER)));
  EXPECT_EQ(scheduled.size(), 2);
  if (scheduled.size() == 2) {
    EXPECT_EQ(scheduled.back(), other_input);
  }
  const auto active_before_gamepad = runtime().active_device_count();
  release_arrival.set_value();
  worker.join();
  input::testing::set_input_packet_hook({});
  input::testing::process_queued_messages(other_input);

  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);
  EXPECT_EQ(input::testing::queued_input_packet_count(other_input), 0);
  EXPECT_EQ(runtime().active_device_count(), active_before_gamepad + 1);
  const auto gamepad_id = input::testing::gamepad_id(stream_input, 0);
  ASSERT_GE(gamepad_id, 0);
  const auto *adapter = platf::virtualhid::gamepad_adapter_for_testing(context(), gamepad_id);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(adapter->gamepad(), nullptr);
  EXPECT_EQ(adapter->gamepad()->profile().gamepad_kind, lvh::GamepadProfileKind::switch_pro);
}

TEST_F(InputGamepadSessionTest, YieldsAfterBoundedPacketBatch) {
  ASSERT_FALSE(task_pool.running());
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "bounded-input-batch");
  ASSERT_NE(stream_input, nullptr);

  std::vector<std::shared_ptr<input::input_t>> scheduled;
  input::testing::set_input_task_sink([&](std::shared_ptr<input::input_t> input) {
    scheduled.push_back(std::move(input));
  });

  constexpr std::uint32_t unknown_magic = 0x12345678;
  constexpr std::size_t packet_count = 33;
  for (std::size_t n = 0; n < packet_count; ++n) {
    input::passthrough(stream_input, make_input_packet(unknown_magic, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER)));
  }
  ASSERT_EQ(scheduled.size(), 1);

  input::testing::process_queued_messages(scheduled.front());
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 1);
  ASSERT_EQ(scheduled.size(), 2);
  input::testing::process_queued_messages(scheduled.back());
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);
  EXPECT_EQ(scheduled.size(), 2);
}

TEST_F(InputGamepadSessionTest, BatchesContinuousPacketsWithoutCrossingStateChanges) {
  ASSERT_FALSE(task_pool.running());
  config::input.mouse = false;
  config::input.controller = false;
  config::input.native_pen_touch = false;
  input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {
  });

  NV_MULTI_CONTROLLER_PACKET controller {};
  expect_packet_dispatches(controller, controller, MULTI_CONTROLLER_MAGIC, 1);
  auto changed_controller = controller;
  changed_controller.controllerNumber = 1;
  expect_packet_dispatches(controller, changed_controller, MULTI_CONTROLLER_MAGIC, 2);
  changed_controller = controller;
  changed_controller.activeGamepadMask = 1;
  expect_packet_dispatches(controller, changed_controller, MULTI_CONTROLLER_MAGIC, 3);
  changed_controller = controller;
  changed_controller.buttonFlags = 1;
  expect_packet_dispatches(controller, changed_controller, MULTI_CONTROLLER_MAGIC, 3);
  changed_controller = controller;
  changed_controller.buttonFlags2 = 1;
  expect_packet_dispatches(controller, changed_controller, MULTI_CONTROLLER_MAGIC, 3);

  SS_TOUCH_PACKET touch {};
  touch.eventType = LI_TOUCH_EVENT_MOVE;
  expect_packet_dispatches(touch, touch, SS_TOUCH_MAGIC, 1);
  auto changed_touch = touch;
  changed_touch.pointerId = 1;
  expect_packet_dispatches(touch, changed_touch, SS_TOUCH_MAGIC, 2);
  changed_touch = touch;
  changed_touch.eventType = LI_TOUCH_EVENT_DOWN;
  expect_packet_dispatches(touch, changed_touch, SS_TOUCH_MAGIC, 3);
  changed_touch.eventType = LI_TOUCH_EVENT_HOVER;
  expect_packet_dispatches(touch, changed_touch, SS_TOUCH_MAGIC, 3);

  SS_PEN_PACKET pen {};
  pen.eventType = LI_TOUCH_EVENT_MOVE;
  expect_packet_dispatches(pen, pen, SS_PEN_MAGIC, 1);
  auto changed_pen = pen;
  changed_pen.eventType = LI_TOUCH_EVENT_DOWN;
  expect_packet_dispatches(pen, changed_pen, SS_PEN_MAGIC, 3);
  changed_pen.eventType = LI_TOUCH_EVENT_HOVER;
  expect_packet_dispatches(pen, changed_pen, SS_PEN_MAGIC, 3);
  changed_pen = pen;
  changed_pen.penButtons = 1;
  expect_packet_dispatches(pen, changed_pen, SS_PEN_MAGIC, 3);
  changed_pen = pen;
  changed_pen.toolType = 1;
  expect_packet_dispatches(pen, changed_pen, SS_PEN_MAGIC, 3);

  SS_CONTROLLER_TOUCH_PACKET controller_touch {};
  controller_touch.eventType = LI_TOUCH_EVENT_MOVE;
  expect_packet_dispatches(controller_touch, controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 1);
  auto changed_controller_touch = controller_touch;
  changed_controller_touch.controllerNumber = 1;
  expect_packet_dispatches(controller_touch, changed_controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 2);
  changed_controller_touch = controller_touch;
  changed_controller_touch.pointerId = 1;
  expect_packet_dispatches(controller_touch, changed_controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 2);
  changed_controller_touch = controller_touch;
  changed_controller_touch.eventType = LI_TOUCH_EVENT_DOWN;
  expect_packet_dispatches(controller_touch, changed_controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 3);
  changed_controller_touch.eventType = LI_TOUCH_EVENT_HOVER;
  expect_packet_dispatches(controller_touch, changed_controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 3);

  SS_CONTROLLER_MOTION_PACKET motion {};
  expect_packet_dispatches(motion, motion, SS_CONTROLLER_MOTION_MAGIC, 1);
  auto changed_motion = motion;
  changed_motion.controllerNumber = 1;
  expect_packet_dispatches(motion, changed_motion, SS_CONTROLLER_MOTION_MAGIC, 2);
  changed_motion = motion;
  changed_motion.motionType = 1;
  expect_packet_dispatches(motion, changed_motion, SS_CONTROLLER_MOTION_MAGIC, 2);
}

TEST_F(InputGamepadSessionTest, ReusesGamepadsAcrossPauseAndDestroysThemOnTermination) {
  const std::string session_id = "paired-client-certificate";
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto first = input::alloc(first_mail, session_id);
  ASSERT_NE(first, nullptr);
  const auto active_devices_before_gamepad = runtime().active_device_count();

  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto original_id = input::testing::alloc_gamepad(first, 0, metadata);
  ASSERT_GE(original_id, 0);
  EXPECT_EQ(runtime().active_device_count(), active_devices_before_gamepad + 1);

  const std::weak_ptr<input::input_t> paused = first;
  first.reset();
  EXPECT_FALSE(paused.expired());
  EXPECT_EQ(runtime().active_device_count(), active_devices_before_gamepad + 1);

  auto resumed_mail = std::make_shared<safe::mail_raw_t>();
  auto resumed = input::alloc(resumed_mail, session_id);
  ASSERT_NE(resumed, nullptr);
  EXPECT_EQ(paused.lock(), resumed);
  EXPECT_EQ(input::testing::gamepad_id(resumed, 0), original_id);
  EXPECT_EQ(runtime().active_device_count(), active_devices_before_gamepad + 1);

  input::terminate_gamepads(session_id);
  EXPECT_EQ(input::testing::gamepad_id(resumed, 0), -1);
  EXPECT_EQ(runtime().active_device_count(), active_devices_before_gamepad);

  auto replacement = input::alloc(std::make_shared<safe::mail_raw_t>(), session_id);
  EXPECT_NE(replacement, resumed);
}

/**
 * @brief Switching paired clients should preserve the host controller but redirect feedback.
 */
TEST_F(InputGamepadSessionTest, HandsOffTheOnlyPausedGamepadToAnotherClient) {
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, LI_CCAP_RUMBLE, 0};
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  const auto old_feedback = first_mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
  auto first = input::alloc(first_mail, "first");
  const auto id = input::testing::alloc_gamepad(first, 0, metadata);
  ASSERT_GE(id, 0);
  auto *adapter = platf::virtualhid::gamepad_adapter_for_testing(context(), id);
  ASSERT_NE(adapter, nullptr);
  const auto device_count = runtime().active_device_count();
  const auto stale_id = input::testing::alloc_gamepad(first, 1, metadata);
  ASSERT_GE(stale_id, 0);
  const std::weak_ptr<input::input_t> paused = first;
  input::reset(first, first_mail);
  first.reset();

  auto second_mail = std::make_shared<safe::mail_raw_t>();
  auto second = input::alloc(second_mail, "second", true);
  EXPECT_TRUE(paused.expired());
  EXPECT_EQ(input::testing::gamepad_id(second, 0), id);
  ASSERT_EQ(input::testing::alloc_gamepad(second, 0, metadata), id);
  input::testing::set_input_task_sink([](auto) {
  });
  NV_MULTI_CONTROLLER_PACKET state {};
  state.activeGamepadMask = util::endian::little<std::uint16_t>(1);
  queue_input_packet(second, state, MULTI_CONTROLLER_MAGIC, second_mail);
  input::testing::process_queued_messages(second);
  EXPECT_EQ(input::testing::gamepad_id(second, 1), -1);
  EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), stale_id), nullptr);
  EXPECT_EQ(runtime().active_device_count(), device_count);
  input::terminate_gamepads("first");
  ASSERT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), id), adapter);

  lvh::GamepadOutput output;
  output.kind = lvh::GamepadOutputKind::rumble;
  output.low_frequency_rumble = 1234;
  ASSERT_TRUE(adapter->dispatch_output(output).ok());
  EXPECT_FALSE(old_feedback->pop(std::chrono::milliseconds {0}));
  const auto feedback = second_mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
  const auto rumble = feedback->pop(std::chrono::milliseconds {0});
  ASSERT_TRUE(rumble);
  EXPECT_EQ(rumble->type, platf::gamepad_feedback_e::rumble);
  EXPECT_EQ(rumble->data.rumble.lowfreq, 1234);

  input::reset(second, second_mail);
  input::terminate_gamepads("second");
  EXPECT_EQ(input::testing::gamepad_id(second, 0), -1);
  EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), id), nullptr);
}

/**
 * @brief An explicit resume map drops missing controllers even before a state packet arrives.
 */
TEST_F(InputGamepadSessionTest, ReconcilesResumeMapBeforeControllerArrival) {
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, LI_CCAP_RUMBLE, 0};
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto first = input::alloc(first_mail, "first");
  const auto stale = input::testing::alloc_gamepad(first, 0, metadata);
  const auto keep = input::testing::alloc_gamepad(first, 1, metadata);
  ASSERT_GE(stale, 0);
  ASSERT_GE(keep, 0);
  auto *adapter = platf::virtualhid::gamepad_adapter_for_testing(context(), keep);
  ASSERT_NE(adapter, nullptr);
  input::reset(first, first_mail);
  first.reset();

  auto second_mail = std::make_shared<safe::mail_raw_t>();
  auto second = input::alloc(second_mail, "second", true, 2);
  EXPECT_EQ(input::testing::gamepad_id(second, 0), -1);
  EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), stale), nullptr);
  EXPECT_EQ(input::testing::alloc_gamepad(second, 1, {LI_CTYPE_PS, LI_CCAP_TOUCHPAD, 0}), keep);
  EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), keep), adapter);
  input::reset(second, second_mail);
  second.reset();

  auto third = input::alloc(std::make_shared<safe::mail_raw_t>(), "third", true, 0);
  EXPECT_EQ(input::testing::gamepad_id(third, 1), -1);
  EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), keep), nullptr);
}

/**
 * @brief A state packet before arrival preserves matching devices and leaves new slots alone.
 */
TEST_F(InputGamepadSessionTest, MatchesLateArrivalAfterHandoffOnlyOnce) {
  config::input.gamepad = "auto";
  config::input.gamepad_driver = config::GAMEPAD_DRIVER_VIRTUALHID;
  const platf::gamepad_arrival_t metadata {LI_CTYPE_PS, LI_CCAP_GYRO, 0};
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto first = input::alloc(first_mail, "first");
  const auto keep = input::testing::alloc_gamepad(first, 1, metadata);
  ASSERT_GE(keep, 0);
  auto *adapter = platf::virtualhid::gamepad_adapter_for_testing(context(), keep);
  ASSERT_NE(adapter, nullptr);
  input::reset(first, first_mail);
  first.reset();

  auto second_mail = std::make_shared<safe::mail_raw_t>();
  auto second = input::alloc(second_mail, "second", true);
  const auto added = input::testing::alloc_gamepad(second, 2, metadata);
  ASSERT_GE(added, 0);
  input::testing::set_input_task_sink([](auto) {
  });
  NV_MULTI_CONTROLLER_PACKET state {};
  state.controllerNumber = 1;
  state.activeGamepadMask = util::endian::little<std::uint16_t>(2);
  queue_input_packet(second, state, MULTI_CONTROLLER_MAGIC, second_mail);
  input::testing::process_queued_messages(second);
  EXPECT_EQ(input::testing::gamepad_id(second, 2), added);
  EXPECT_EQ(input::testing::alloc_gamepad(second, 1, metadata), keep);
  EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), keep), adapter);

  state.controllerNumber = 2;
  state.activeGamepadMask = util::endian::little<std::uint16_t>(4);
  queue_input_packet(second, state, MULTI_CONTROLLER_MAGIC, second_mail);
  input::testing::process_queued_messages(second);
  EXPECT_EQ(input::testing::gamepad_id(second, 1), keep);
}

/**
 * @brief The first live mask can drop a controller still present in the HTTP resume map.
 */
TEST_F(InputGamepadSessionTest, DropsStaleResumeSlotOnFirstState) {
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto first = input::alloc(first_mail, "first");
  const auto keep = input::testing::alloc_gamepad(first, 0, {});
  const auto stale = input::testing::alloc_gamepad(first, 1, {});
  ASSERT_GE(keep, 0);
  ASSERT_GE(stale, 0);
  input::reset(first, first_mail);
  first.reset();

  auto second_mail = std::make_shared<safe::mail_raw_t>();
  auto second = input::alloc(second_mail, "second", true, 3);
  ASSERT_EQ(input::testing::gamepad_id(second, 1), stale);
  input::testing::set_input_task_sink([](auto) {
  });
  NV_MULTI_CONTROLLER_PACKET state {};
  state.activeGamepadMask = util::endian::little<std::uint16_t>(1);
  queue_input_packet(second, state, MULTI_CONTROLLER_MAGIC, second_mail);
  input::testing::process_queued_messages(second);
  EXPECT_EQ(input::testing::gamepad_id(second, 0), keep);
  EXPECT_EQ(input::testing::gamepad_id(second, 1), -1);
  EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), stale), nullptr);
}

/**
 * @brief Keep a working family fallback when the next client requests the same model.
 */
TEST_F(InputGamepadSessionTest, KeepsFamilyFallbackOnMatchingHandoff) {
  config::input.gamepad = "auto";
  config::input.gamepad_driver = config::GAMEPAD_DRIVER_VIRTUALHID;
  const platf::gamepad_arrival_t model {LI_CTYPE_XBOX, LI_CCAP_RUMBLE, 0, platf::gamepad_model_t::xbox_one};
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto first = input::alloc(first_mail, "first");
  const auto id = input::testing::alloc_gamepad(first, 0, model);
  ASSERT_GE(id, 0);
  auto *adapter = platf::virtualhid::gamepad_adapter_for_testing(context(), id);
  ASSERT_NE(adapter, nullptr);
  // The fake backend accepts every model. Substitute the device a successful family retry returns.
  lvh::CreateGamepadOptions options;
  options.profile = lvh::profiles::xbox_series();
  auto fallback = lvh::GamepadStateAdapter::create(runtime(), options);
  ASSERT_NE(fallback.adapter, nullptr);
  *adapter = std::move(*fallback.adapter);
  const auto device = adapter->gamepad()->device_id();
  EXPECT_TRUE(platf::virtualhid::gamepad_profile_matches(context(), id, {LI_CTYPE_XBOX, 0, 0}));
  EXPECT_FALSE(platf::virtualhid::gamepad_profile_matches(context(), id, {LI_CTYPE_PS, 0, 0}));
  input::reset(first, first_mail);
  first.reset();

  auto second = input::alloc(std::make_shared<safe::mail_raw_t>(), "second", true);
  ASSERT_EQ(input::testing::alloc_gamepad(second, 0, model), id);
  const auto *retained = platf::virtualhid::gamepad_adapter_for_testing(context(), id);
  ASSERT_NE(retained, nullptr);
  ASSERT_NE(retained->gamepad(), nullptr);
  EXPECT_EQ(retained->gamepad()->device_id(), device);
}

/**
 * @brief A late PlayStation arrival replaces the automatic Xbox profile without losing held input.
 */
TEST_F(InputGamepadSessionTest, ChangesAutomaticProfileOnHandoff) {
  config::input.gamepad = "auto";
  config::input.gamepad_driver = config::GAMEPAD_DRIVER_VIRTUALHID;
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto first = input::alloc(first_mail, "first");
  ASSERT_GE(input::testing::alloc_gamepad(first, 0, {LI_CTYPE_XBOX, LI_CCAP_RUMBLE, 0}), 0);
  const auto count = runtime().active_device_count();
  input::reset(first, first_mail);
  first.reset();

  auto second_mail = std::make_shared<safe::mail_raw_t>();
  auto second = input::alloc(second_mail, "second", true);
  input::testing::set_input_task_sink([](auto) {
  });
  NV_MULTI_CONTROLLER_PACKET state {};
  state.activeGamepadMask = util::endian::little<std::uint16_t>(1);
  state.leftTrigger = 255;
  queue_input_packet(second, state, MULTI_CONTROLLER_MAGIC, second_mail);
  input::testing::process_queued_messages(second);
  const auto id = input::testing::alloc_gamepad(second, 0, {LI_CTYPE_PS, LI_CCAP_GYRO | LI_CCAP_TOUCHPAD, 0});
  ASSERT_GE(id, 0);
  const auto *adapter = platf::virtualhid::gamepad_adapter_for_testing(context(), id);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(adapter->gamepad(), nullptr);
  EXPECT_EQ(adapter->gamepad()->profile().gamepad_kind, lvh::GamepadProfileKind::dualsense);
  EXPECT_FLOAT_EQ(adapter->gamepad()->last_submitted_state().left_trigger, 1.0F);
  EXPECT_EQ(runtime().active_device_count(), count);
}

/**
 * @brief A failed profile replacement releases the slot for a later controller.
 */
TEST_F(InputGamepadSessionTest, ReleasesSlotAfterFailedProfileReplacement) {
  config::input.gamepad = "auto";
  config::input.gamepad_driver = config::GAMEPAD_DRIVER_VIRTUALHID;
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto first = input::alloc(first_mail, "first");
  const auto id = input::testing::alloc_gamepad(first, 0, {LI_CTYPE_XBOX, 0, 0});
  ASSERT_GE(id, 0);
  input::reset(first, first_mail);
  first.reset();

  auto second = input::alloc(std::make_shared<safe::mail_raw_t>(), "second", true);
  const platf::gamepad_arrival_t incoming {LI_CTYPE_PS, LI_CCAP_GYRO, 0};
  auto backend = std::move(context().runtime);
  EXPECT_EQ(input::testing::alloc_gamepad(second, 0, incoming), -1);
  context().runtime = std::move(backend);
  EXPECT_EQ(input::testing::gamepad_id(second, 0), -1);
  EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), id), nullptr);
  EXPECT_EQ(input::testing::alloc_gamepad(second, 0, incoming), id);
}

/**
 * @brief A stream starting before the session counter increments still owns its controller.
 */
TEST_F(InputGamepadSessionTest, KeepsGamepadWithAStartingClient) {
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  auto first = input::alloc(std::make_shared<safe::mail_raw_t>(), "first", true);
  const auto id = input::testing::alloc_gamepad(first, 0, metadata);
  ASSERT_GE(id, 0);
  auto second = input::alloc(std::make_shared<safe::mail_raw_t>(), "second", true);
  EXPECT_EQ(input::testing::gamepad_id(first, 0), id);
  EXPECT_EQ(input::testing::gamepad_id(second, 0), -1);
  input::reset(second);
  input::reset(first);
}

/**
 * @brief Concurrent clients keep separate controllers and an ambiguous resume cannot take either.
 */
TEST_F(InputGamepadSessionTest, KeepsConcurrentAndMultipleRetainedClientsSeparate) {
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  auto first = input::alloc(std::make_shared<safe::mail_raw_t>(), "first");
  const auto first_id = input::testing::alloc_gamepad(first, 0, metadata);
  ASSERT_GE(first_id, 0);
  auto second = input::alloc(std::make_shared<safe::mail_raw_t>(), "second");
  const auto second_id = input::testing::alloc_gamepad(second, 0, metadata);
  ASSERT_GE(second_id, 0);
  EXPECT_NE(first_id, second_id);
  EXPECT_EQ(input::testing::gamepad_id(first, 0), first_id);
  input::reset(first);
  input::reset(second);
  first.reset();
  second.reset();

  auto third = input::alloc(std::make_shared<safe::mail_raw_t>(), "third", true);
  EXPECT_EQ(input::testing::gamepad_id(third, 0), -1);
  auto resumed_first = input::alloc(std::make_shared<safe::mail_raw_t>(), "first");
  auto resumed_second = input::alloc(std::make_shared<safe::mail_raw_t>(), "second");
  EXPECT_EQ(input::testing::gamepad_id(resumed_first, 0), first_id);
  EXPECT_EQ(input::testing::gamepad_id(resumed_second, 0), second_id);
  input::reset(resumed_second);
  input::reset(resumed_first);
  input::reset(third);
}

/**
 * @brief One negotiated arrival creates one matching device even when the client clears other slots.
 */
TEST_F(InputGamepadSessionTest, AllocatesOnlyTheNegotiatedController) {
  config::input.gamepad = "auto";
  config::input.gamepad_driver = config::GAMEPAD_DRIVER_VIRTUALHID;
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "negotiated-controller");
  input::testing::set_input_task_sink([](auto) {
  });
  const auto devices_before = runtime().active_device_count();

  SS_CONTROLLER_ARRIVAL_PACKET arrival {};
  arrival.header.size = util::endian::big<std::uint32_t>(sizeof(arrival) - sizeof(arrival.header.size));
  arrival.header.magic = util::endian::little(SS_CONTROLLER_ARRIVAL_MAGIC);
  arrival.type = 0x21;
  std::vector<std::uint8_t> arrival_bytes(sizeof(arrival));
  std::memcpy(arrival_bytes.data(), &arrival, sizeof(arrival));
  input::passthrough(stream_input, std::move(arrival_bytes));
  input::testing::process_queued_messages(stream_input);
  const auto id = input::testing::gamepad_id(stream_input, 0);
  ASSERT_GE(id, 0);
  const auto *adapter = platf::virtualhid::gamepad_adapter_for_testing(context(), id);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(adapter->gamepad(), nullptr);
  EXPECT_EQ(adapter->gamepad()->profile().gamepad_kind, lvh::GamepadProfileKind::xbox_one);

  NV_MULTI_CONTROLLER_PACKET inactive {};
  inactive.header.size = util::endian::big<std::uint32_t>(sizeof(inactive) - sizeof(inactive.header.size));
  inactive.header.magic = util::endian::little(MULTI_CONTROLLER_MAGIC);
  inactive.activeGamepadMask = util::endian::little<std::uint16_t>(1);
  for (int slot = 1; slot < 4; ++slot) {
    inactive.controllerNumber = util::endian::little<std::int16_t>(slot);
    std::vector<std::uint8_t> inactive_bytes(sizeof(inactive));
    std::memcpy(inactive_bytes.data(), &inactive, sizeof(inactive));
    input::passthrough(stream_input, std::move(inactive_bytes));
  }
  input::testing::process_queued_messages(stream_input);
  EXPECT_EQ(input::testing::gamepad_id(stream_input, 0), id);
  EXPECT_EQ(runtime().active_device_count(), devices_before + 1);
}

TEST_F(InputGamepadSessionTest, ReplaysMotionAndRumbleAfterResumedControllerArrival) {
  config::input.gamepad = "ds5";
  const std::string session_id = "late-controller-arrival";
  const auto capabilities = static_cast<std::uint16_t>(LI_CCAP_ACCEL | LI_CCAP_GYRO | LI_CCAP_RUMBLE);
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(first_mail, session_id);
  const auto id = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_PS, capabilities, 0});
  ASSERT_GE(id, 0);
  auto *adapter = platf::virtualhid::gamepad_adapter_for_testing(context(), id);
  ASSERT_NE(adapter, nullptr);
  const auto device_count = runtime().active_device_count();
  auto old_queue = first_mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
  while (old_queue->pop(std::chrono::milliseconds {0})) {
    // Discard initial motion requests before simulating a reconnect.
  }

  for (int reconnect = 0; reconnect < 3; ++reconnect) {
    auto resumed_mail = std::make_shared<safe::mail_raw_t>();
    auto resumed = input::alloc(resumed_mail, session_id);
    ASSERT_EQ(resumed, stream_input);
    auto feedback = resumed_mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
    // Model the client discarding requests received before controller assignment.
    ASSERT_TRUE(feedback->pop(std::chrono::milliseconds {0}));
    ASSERT_TRUE(feedback->pop(std::chrono::milliseconds {0}));
    ASSERT_FALSE(feedback->pop(std::chrono::milliseconds {0}));
    lvh::GamepadOutput output;
    output.kind = lvh::GamepadOutputKind::rumble;
    output.low_frequency_rumble = 1234;
    output.high_frequency_rumble = 5678;
    ASSERT_TRUE(adapter->dispatch_output(output).ok());
    ASSERT_TRUE(feedback->pop(std::chrono::milliseconds {0}));

    SS_CONTROLLER_ARRIVAL_PACKET arrival {};
    arrival.header.size = util::endian::big<std::uint32_t>(sizeof(arrival) - sizeof(arrival.header.size));
    arrival.header.magic = util::endian::little(SS_CONTROLLER_ARRIVAL_MAGIC);
    arrival.controllerNumber = 0;
    arrival.type = LI_CTYPE_PS;
    arrival.capabilities = util::endian::little(capabilities);
    std::vector<std::uint8_t> bytes(sizeof(arrival));
    std::memcpy(bytes.data(), &arrival, sizeof(arrival));
    input::passthrough(resumed, std::move(bytes));
    input::testing::process_queued_messages(resumed);

    for (const auto motion_type : {LI_MOTION_TYPE_ACCEL, LI_MOTION_TYPE_GYRO}) {
      const auto request = feedback->pop(std::chrono::milliseconds {0});
      ASSERT_TRUE(request);
      EXPECT_EQ(request->type, platf::gamepad_feedback_e::set_motion_event_state);
      EXPECT_EQ(request->id, 0);
      EXPECT_EQ(request->data.motion_event_state.motion_type, motion_type);
      EXPECT_EQ(request->data.motion_event_state.report_rate, 100);
    }
    // Identical feedback sent before client readiness must not suppress this rumble.
    ASSERT_TRUE(adapter->dispatch_output(output).ok());
    const auto rumble = feedback->pop(std::chrono::milliseconds {0});
    ASSERT_TRUE(rumble);
    EXPECT_EQ(rumble->type, platf::gamepad_feedback_e::rumble);
    EXPECT_EQ(rumble->data.rumble.lowfreq, 1234);
    EXPECT_EQ(rumble->data.rumble.highfreq, 5678);
    EXPECT_FALSE(old_queue->pop(std::chrono::milliseconds {0}));
    EXPECT_EQ(input::testing::gamepad_id(resumed, 0), id);
    EXPECT_EQ(platf::virtualhid::gamepad_adapter_for_testing(context(), id), adapter);
    EXPECT_EQ(runtime().active_device_count(), device_count);
    old_queue = std::move(feedback);
  }
}

TEST_F(InputGamepadSessionTest, ReportsMissingRetainedBackendOnArrival) {
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "missing-retained-backend");
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto id = input::testing::alloc_gamepad(stream_input, 0, metadata);
  ASSERT_GE(id, 0);
  platf::virtualhid::free_gamepad(context(), id);
  EXPECT_EQ(input::testing::alloc_gamepad(stream_input, 0, metadata), -1);
}

/**
 * @brief The default keeps a client's gamepads for resume after its last connection ends.
 */
TEST_F(InputGamepadSessionTest, KeepsGamepadsOnDisconnectByDefault) {
  EXPECT_FALSE(config::input.gamepad_remove_on_disconnect);
  auto client = input::alloc(std::make_shared<safe::mail_raw_t>(), "client");
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto original_id = input::testing::alloc_gamepad(client, 0, metadata);
  ASSERT_GE(original_id, 0);

  input::reset(client);
  EXPECT_EQ(input::testing::gamepad_id(client, 0), original_id);
}

/**
 * @brief With the option on, a disconnect removes only that client's gamepads and a resume can add new ones.
 */
TEST_F(InputGamepadSessionTest, RemovesOnlyTheDisconnectedClientsGamepads) {
  config::input.gamepad_remove_on_disconnect = true;
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  auto other = input::alloc(std::make_shared<safe::mail_raw_t>(), "other");
  const auto other_id = input::testing::alloc_gamepad(other, 0, metadata);
  ASSERT_GE(other_id, 0);
  const auto devices_with_other = runtime().active_device_count();

  auto client = input::alloc(std::make_shared<safe::mail_raw_t>(), "client");
  const auto devices_before_gamepads = runtime().active_device_count();
  ASSERT_GE(input::testing::alloc_gamepad(client, 0, metadata), 0);
  ASSERT_GE(input::testing::alloc_gamepad(client, 1, metadata), 0);
  EXPECT_EQ(runtime().active_device_count(), devices_before_gamepads + 2);

  input::reset(client);
  EXPECT_EQ(input::testing::gamepad_id(client, 0), -1);
  EXPECT_EQ(input::testing::gamepad_id(client, 1), -1);
  EXPECT_EQ(input::testing::gamepad_id(other, 0), other_id);
  EXPECT_EQ(runtime().active_device_count(), devices_before_gamepads);

  // The ended stream held the last reference, so the client's touch and pen devices go with it.
  client.reset();
  EXPECT_EQ(runtime().active_device_count(), devices_with_other);

  auto resumed = input::alloc(std::make_shared<safe::mail_raw_t>(), "client");
  EXPECT_GE(input::testing::alloc_gamepad(resumed, 0, metadata), 0);
  EXPECT_EQ(runtime().active_device_count(), devices_before_gamepads + 1);
  input::reset(resumed);
  input::reset(other);
}

/**
 * @brief The option does nothing when gamepads are off, so the client keeps its touch and pen devices for resume.
 */
TEST_F(InputGamepadSessionTest, KeepsTouchAndPenOnDisconnectWhenGamepadsAreDisabled) {
  config::input.gamepad_remove_on_disconnect = true;
  const auto disconnect_keeps_devices = [this]() {
    // Another stream keeps the shared keyboard and mouse, so only this client's devices can change the count.
    auto other = input::alloc(std::make_shared<safe::mail_raw_t>(), "other");
    const auto devices_before_client = runtime().active_device_count();
    auto client = input::alloc(std::make_shared<safe::mail_raw_t>(), "client");
    const auto devices_with_client = runtime().active_device_count();
    EXPECT_GT(devices_with_client, devices_before_client);

    input::reset(client);
    client.reset();
    EXPECT_EQ(runtime().active_device_count(), devices_with_client);
    input::reset(other);
    input::terminate_gamepads();
  };

  config::input.controller = false;
  disconnect_keeps_devices();

  config::input.controller = true;
  config::input.gamepad_driver = config::GAMEPAD_DRIVER_NONE;
  disconnect_keeps_devices();
}

/**
 * @brief A late disconnect from a replaced connection must not remove gamepads the new connection uses.
 */
TEST_F(InputGamepadSessionTest, KeepsGamepadsUntilTheClientsLastConnectionEnds) {
  config::input.gamepad_remove_on_disconnect = true;
  auto previous_mail = std::make_shared<safe::mail_raw_t>();
  auto previous = input::alloc(previous_mail, "client");
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto original_id = input::testing::alloc_gamepad(previous, 0, metadata);
  ASSERT_GE(original_id, 0);

  auto current_mail = std::make_shared<safe::mail_raw_t>();
  auto current = input::alloc(current_mail, "client");
  input::reset(previous, previous_mail);
  EXPECT_EQ(input::testing::gamepad_id(current, 0), original_id);

  input::reset(current, current_mail);
  EXPECT_EQ(input::testing::gamepad_id(current, 0), -1);
}

/**
 * @brief Gamepads are removed even when the newest connection ends before the one it replaced.
 */
TEST_F(InputGamepadSessionTest, RemovesGamepadsWhenTheReplacedConnectionEndsLast) {
  config::input.gamepad_remove_on_disconnect = true;
  auto previous_mail = std::make_shared<safe::mail_raw_t>();
  auto previous = input::alloc(previous_mail, "client");
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto original_id = input::testing::alloc_gamepad(previous, 0, metadata);
  ASSERT_GE(original_id, 0);

  auto current_mail = std::make_shared<safe::mail_raw_t>();
  auto current = input::alloc(current_mail, "client");
  input::reset(current, current_mail);
  EXPECT_EQ(input::testing::gamepad_id(previous, 0), original_id);

  input::reset(previous, previous_mail);
  EXPECT_EQ(input::testing::gamepad_id(previous, 0), -1);
}

/**
 * @brief Create enabled devices at stream start even before the first input packet.
 */
TEST_F(InputGamepadSessionTest, CreatesKeyboardAndMouseOnlyWhileStreaming) {
  EXPECT_EQ(context().keyboard, nullptr);
  EXPECT_EQ(context().mouse, nullptr);
  input::refresh_virtual_input();
  EXPECT_EQ(context().keyboard, nullptr);
  EXPECT_EQ(context().mouse, nullptr);

  const auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "no-packets");
  ASSERT_NE(stream_input, nullptr);
  EXPECT_NE(context().keyboard, nullptr);
  EXPECT_NE(context().mouse, nullptr);

  input::reset(stream_input);
  EXPECT_EQ(context().keyboard, nullptr);
  EXPECT_EQ(context().mouse, nullptr);
  input::refresh_virtual_input();
  EXPECT_EQ(context().keyboard, nullptr);
  EXPECT_EQ(context().mouse, nullptr);
}

/**
 * @brief Respect the keyboard and mouse settings independently at startup and on refresh.
 */
TEST_F(InputGamepadSessionTest, CreatesOnlyEnabledDevices) {
  for (const bool keyboard : {false, true}) {
    for (const bool mouse : {false, true}) {
      config::input.keyboard = keyboard;
      config::input.mouse = mouse;
      const auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "input-settings");
      EXPECT_EQ(context().keyboard != nullptr, keyboard);
      EXPECT_EQ(context().mouse != nullptr, mouse);
      input::refresh_virtual_input();
      EXPECT_EQ(context().keyboard != nullptr, keyboard);
      EXPECT_EQ(context().mouse != nullptr, mouse);
      input::reset(stream_input);
    }
  }
}

/**
 * @brief Overlapping streams share devices. Only the gamepad survives the last disconnect.
 */
TEST_F(InputGamepadSessionTest, SharesKeyboardAndMouseUntilLastDisconnectAndRecreatesOnResume) {
  const auto first = input::alloc(std::make_shared<safe::mail_raw_t>(), "first");
  ASSERT_NE(context().keyboard, nullptr);
  ASSERT_NE(context().mouse, nullptr);
  const auto keyboard_id = context().keyboard->device_id();
  const auto mouse_id = context().mouse->device_id();

  auto second = input::alloc(std::make_shared<safe::mail_raw_t>(), "second");
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto id = input::testing::alloc_gamepad(second, 0, metadata);
  ASSERT_GE(id, 0);
  input::reset(first);
  ASSERT_NE(context().keyboard, nullptr);
  ASSERT_NE(context().mouse, nullptr);
  EXPECT_EQ(context().keyboard->device_id(), keyboard_id);
  EXPECT_EQ(context().mouse->device_id(), mouse_id);

  std::shared_ptr<input::input_t> queued;
  input::testing::set_input_task_sink([&queued](auto input) {
    queued = std::move(input);
  });
  NV_SCROLL_PACKET scroll {};
  scroll.scrollAmt1 = util::endian::big<std::int16_t>(120);
  queue_input_packet(second, scroll, SCROLL_MAGIC);
  input::testing::set_input_task_sink({});
  ASSERT_EQ(queued, second);
  ASSERT_EQ(input::testing::queued_input_packet_count(second), 1);
  input::reset(second);
  EXPECT_EQ(input::testing::queued_input_packet_count(second), 0);
  input::testing::process_queued_messages(queued);
  EXPECT_EQ(context().keyboard, nullptr);
  EXPECT_EQ(context().mouse, nullptr);

  const auto resumed = input::alloc(std::make_shared<safe::mail_raw_t>(), "second");
  EXPECT_EQ(input::testing::gamepad_id(resumed, 0), id);
  ASSERT_NE(context().keyboard, nullptr);
  ASSERT_NE(context().mouse, nullptr);
  EXPECT_NE(context().keyboard->device_id(), keyboard_id);
  EXPECT_NE(context().mouse->device_id(), mouse_id);
  input::reset(resumed);
}

/**
 * @brief Dropping queued releases must clear both aggregate and side-specific modifiers on resume.
 */
TEST_F(InputGamepadSessionTest, ClearsModifiersWhenDisconnectDropsKeyReleases) {
  config::input.key_repeat_delay = std::chrono::milliseconds {0};
  config::input.key_rightalt_to_key_win = false;
  input::testing::set_input_task_sink([](auto) {
  });
  auto first = input::alloc(std::make_shared<safe::mail_raw_t>(), "held-modifiers");
  for (const auto key : {0xA0, 0xA2, 0xA4}) {  // Left Shift, Ctrl and Alt.
    input::testing::send_keyboard_packet(first, key, 0, 0, false);
    NV_KEYBOARD_PACKET release {};
    release.keyCode = key;
    queue_input_packet(first, release, KEY_UP_EVENT_MAGIC);
  }
  ASSERT_EQ(input::testing::queued_input_packet_count(first), 3);
  input::reset(first);
  input::testing::process_queued_messages(first);

  auto resumed = input::alloc(std::make_shared<safe::mail_raw_t>(), "held-modifiers");
  ASSERT_EQ(first, resumed);
  ASSERT_NE(context().keyboard, nullptr);
  const auto expect_synthetic_modifiers = [&]() {
    const auto before = context().keyboard->submit_count();
    input::testing::send_keyboard_packet(resumed, 'C', MODIFIER_SHIFT | MODIFIER_CTRL | MODIFIER_ALT, 0, false);
    // Each modifier must be pressed and released around the C press.
    EXPECT_EQ(context().keyboard->submit_count(), before + 7);
    input::testing::send_keyboard_packet(resumed, 'C', 0, 0, true);
  };
  expect_synthetic_modifiers();
  // Stale left-side state would keep the aggregate flags set after releasing the right side.
  for (const auto key : {0xA1, 0xA3, 0xA5}) {
    input::testing::send_keyboard_packet(resumed, key, 0, 0, false);
    input::testing::send_keyboard_packet(resumed, key, 0, 0, true);
  }
  expect_synthetic_modifiers();
  input::reset(resumed);
}

/**
 * @brief Cancel active native contacts, pen buttons and tools when queued releases are discarded.
 */
TEST_F(InputGamepadSessionTest, CancelsNativeTouchAndPenOnDisconnect) {
  input::testing::set_input_task_sink([](auto) {
  });
  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "held-pointers");
  auto &client = platf::virtualhid::get_client_context(input::testing::client_context(stream_input));
  ASSERT_NE(client.touch, nullptr);
  ASSERT_NE(client.pen, nullptr);
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(input::touch_port_t {
    {0, 0, 1920, 1080, 1920, 1080},
    1920,
    1080,
    0.0F,
    0.0F,
    1.0F,
    1.0F,
    1920,
    1080,
  });

  SS_TOUCH_PACKET touch {};
  touch.eventType = LI_TOUCH_EVENT_DOWN;
  touch.pointerId = util::endian::little<std::uint32_t>(42);
  SS_PEN_PACKET pen {};
  pen.eventType = LI_TOUCH_EVENT_DOWN;
  pen.toolType = LI_TOOL_TYPE_PEN;
  pen.penButtons = LI_PEN_BUTTON_PRIMARY;
  queue_input_packet(stream_input, touch, SS_TOUCH_MAGIC);
  queue_input_packet(stream_input, pen, SS_PEN_MAGIC);
  input::testing::process_queued_messages(stream_input);
  ASSERT_TRUE(client.active_touches.contains(42));
  ASSERT_TRUE(client.pressed_pen_buttons.contains(lvh::PenButton::primary));
  ASSERT_EQ(client.pen->last_submitted_tool().transition, lvh::PointerTransition::update);

  touch.eventType = LI_TOUCH_EVENT_UP;
  pen.eventType = LI_TOUCH_EVENT_UP;
  pen.penButtons = 0;
  queue_input_packet(stream_input, touch, SS_TOUCH_MAGIC);
  queue_input_packet(stream_input, pen, SS_PEN_MAGIC);
  ASSERT_EQ(input::testing::queued_input_packet_count(stream_input), 2);
  input::reset(stream_input);
  input::testing::process_queued_messages(stream_input);
  EXPECT_TRUE(client.active_touches.empty());
  EXPECT_TRUE(client.pressed_pen_buttons.empty());
  EXPECT_EQ(client.pen->last_submitted_tool().transition, lvh::PointerTransition::cancel);

  // A hovering pen also needs cancellation, even without a pressed button.
  auto resumed = input::alloc(session_mail, "held-pointers");
  pen.eventType = LI_TOUCH_EVENT_HOVER;
  queue_input_packet(resumed, pen, SS_PEN_MAGIC);
  input::testing::process_queued_messages(resumed);
  ASSERT_EQ(client.pen->last_submitted_tool().transition, lvh::PointerTransition::update);
  input::reset(resumed);
  EXPECT_EQ(client.pen->last_submitted_tool().transition, lvh::PointerTransition::cancel);

  const auto submissions = client.pen->submit_count();
  input::reset(input::alloc(session_mail, "held-pointers"));
  EXPECT_EQ(client.pen->submit_count(), submissions);
}

/**
 * @brief A previous transport timing out must not discard packets from the same client's new transport.
 */
TEST_F(InputGamepadSessionTest, PreservesQueuedInputAcrossOverlappingConnectionsForOneClient) {
  input::testing::set_input_task_sink([](auto) {
  });
  const auto previous_mail = std::make_shared<safe::mail_raw_t>();
  const auto current_mail = std::make_shared<safe::mail_raw_t>();
  auto previous = input::alloc(previous_mail, "same-client");
  NV_KEYBOARD_PACKET packet {};
  packet.keyCode = 'W';
  queue_input_packet(previous, packet, KEY_DOWN_EVENT_MAGIC, previous_mail);
  auto current = input::alloc(current_mail, "same-client");
  ASSERT_EQ(previous, current);
  ASSERT_NE(context().keyboard, nullptr);
  const auto keyboard_id = context().keyboard->device_id();

  // Neither an old queued press nor a late packet should reach the replacement.
  queue_input_packet(previous, packet, KEY_DOWN_EVENT_MAGIC, previous_mail);
  packet.keyCode = 'A';
  queue_input_packet(current, packet, KEY_DOWN_EVENT_MAGIC, current_mail);
  queue_input_packet(current, packet, KEY_UP_EVENT_MAGIC, current_mail);
  input::reset(previous, previous_mail);
  ASSERT_NE(context().keyboard, nullptr);
  EXPECT_EQ(context().keyboard->device_id(), keyboard_id);
  EXPECT_EQ(input::testing::queued_input_packet_count(current), 2);
  input::testing::process_queued_messages(current);
  EXPECT_EQ(context().keyboard->submit_count(), 2);
  EXPECT_EQ(context().keyboard->last_submitted_event().key_code, 'A');
  EXPECT_FALSE(context().keyboard->last_submitted_event().pressed);

  input::reset(current, current_mail);
  EXPECT_EQ(context().keyboard, nullptr);
  EXPECT_EQ(context().mouse, nullptr);
}

/**
 * @brief A resumed connection needs a fresh worker task even if an old packet task hasn't run yet.
 */
TEST_F(InputGamepadSessionTest, SchedulesFreshPacketTaskOnImmediateResume) {
  std::size_t scheduled = 0;
  input::testing::set_input_task_sink([&scheduled](auto) {
    ++scheduled;
  });
  auto first = input::alloc(std::make_shared<safe::mail_raw_t>(), "rapid-resume");
  NV_KEYBOARD_PACKET packet {};
  packet.keyCode = 'X';
  queue_input_packet(first, packet, KEY_DOWN_EVENT_MAGIC);
  ASSERT_EQ(scheduled, 1);
  input::reset(first);

  auto resumed = input::alloc(std::make_shared<safe::mail_raw_t>(), "rapid-resume");
  ASSERT_EQ(first, resumed);
  packet.keyCode = 'A';
  queue_input_packet(resumed, packet, KEY_DOWN_EVENT_MAGIC);
  queue_input_packet(resumed, packet, KEY_UP_EVENT_MAGIC);
  EXPECT_EQ(scheduled, 2);
  input::testing::process_queued_messages(resumed);
  ASSERT_NE(context().keyboard, nullptr);
  EXPECT_EQ(context().keyboard->submit_count(), 2);
  EXPECT_EQ(context().keyboard->last_submitted_event().key_code, 'A');
  input::reset(resumed);
}

TEST_F(InputGamepadSessionTest, RefreshesSharedVirtualInputAfterLicenseStateChanges) {
  const auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "license-refresh");
  ASSERT_NE(context().keyboard, nullptr);
  ASSERT_NE(context().mouse, nullptr);
  const auto original_keyboard_id = context().keyboard->device_id();
  const auto original_mouse_id = context().mouse->device_id();
  const auto active_devices = runtime().active_device_count();

  input::refresh_virtual_input();

  ASSERT_NE(context().keyboard, nullptr);
  ASSERT_NE(context().mouse, nullptr);
  EXPECT_NE(context().keyboard->device_id(), original_keyboard_id);
  EXPECT_NE(context().mouse->device_id(), original_mouse_id);
  EXPECT_EQ(runtime().active_device_count(), active_devices);
  input::reset(stream_input);
}

/**
 * @brief Deliver a delayed left-button release before leaving the shared mouse with another client.
 */
TEST_F(InputGamepadSessionTest, FlushesDeferredLeftReleaseOnDisconnect) {
  ASSERT_FALSE(task_pool.running());
  const auto other = input::alloc(std::make_shared<safe::mail_raw_t>(), "other");
  for (const bool switch_to_relative : {false, true}) {
    SCOPED_TRACE(switch_to_relative);
    auto client = input::alloc(std::make_shared<safe::mail_raw_t>(), "left-button");
    ASSERT_NE(context().mouse, nullptr);
    input::testing::send_mouse_button_packet(client, BUTTON_LEFT, false);
    input::testing::send_mouse_button_packet(client, BUTTON_LEFT, true);
    ASSERT_TRUE(context().mouse->last_submitted_event().pressed);
    if (switch_to_relative) {
      // Switching modes must not overwrite the pending release timer.
      input::testing::send_relative_mouse_packet(client, 4, 1);
    }
    const auto before = context().mouse->submit_count();

    input::reset(client);
    ASSERT_NE(context().mouse, nullptr);
    EXPECT_EQ(context().mouse->submit_count(), before + 1);
    const auto event = context().mouse->last_submitted_event();
    EXPECT_EQ(event.kind, lvh::MouseEventKind::button);
    EXPECT_EQ(event.button, lvh::MouseButton::left);
    EXPECT_FALSE(event.pressed);
  }
  input::reset(other);
}

/**
 * @brief Preserve a right-button hold in relative mode while an absolute left-button release is pending.
 */
TEST_F(InputGamepadSessionTest, KeepsRightButtonHeldAfterSwitchToRelative) {
  ASSERT_FALSE(task_pool.running());
  auto client = input::alloc(std::make_shared<safe::mail_raw_t>(), "mode-switch");
  ASSERT_NE(context().mouse, nullptr);
  input::testing::send_mouse_button_packet(client, BUTTON_LEFT, false);
  input::testing::send_mouse_button_packet(client, BUTTON_LEFT, true);
  ASSERT_TRUE(context().mouse->last_submitted_event().pressed);
  input::testing::send_relative_mouse_packet(client, 4, 1);

  const auto before = context().mouse->submit_count();
  input::testing::send_mouse_button_packet(client, BUTTON_RIGHT, false);
  EXPECT_EQ(context().mouse->submit_count(), before + 1);
  EXPECT_EQ(context().mouse->last_submitted_event().button, lvh::MouseButton::right);
  EXPECT_TRUE(context().mouse->last_submitted_event().pressed);

  input::testing::send_mouse_button_packet(client, BUTTON_RIGHT, true);
  EXPECT_EQ(context().mouse->submit_count(), before + 2);
  EXPECT_EQ(context().mouse->last_submitted_event().button, lvh::MouseButton::right);
  EXPECT_FALSE(context().mouse->last_submitted_event().pressed);
  input::reset(client);
}

/**
 * @brief An immediate right press during an absolute left-button release still produces a click.
 */
TEST_F(InputGamepadSessionTest, ClicksRightButtonDuringDeferredAbsoluteRelease) {
  ASSERT_FALSE(task_pool.running());
  auto client = input::alloc(std::make_shared<safe::mail_raw_t>(), "absolute-click");
  ASSERT_NE(context().mouse, nullptr);
  input::testing::send_mouse_button_packet(client, BUTTON_LEFT, false);
  input::testing::send_mouse_button_packet(client, BUTTON_LEFT, true);

  const auto before = context().mouse->submit_count();
  input::testing::send_mouse_button_packet(client, BUTTON_RIGHT, false);
  EXPECT_EQ(context().mouse->submit_count(), before + 2);
  EXPECT_EQ(context().mouse->last_submitted_event().button, lvh::MouseButton::right);
  EXPECT_FALSE(context().mouse->last_submitted_event().pressed);
  input::testing::send_mouse_button_packet(client, BUTTON_RIGHT, true);
  EXPECT_EQ(context().mouse->submit_count(), before + 2);
  input::reset(client);
}

/**
 * @brief A lost connection's keys must be released before its replacement starts typing.
 */
TEST_F(InputGamepadSessionTest, ReleasesHeldKeysBeforeProcessingReplacementInput) {
  config::input.key_repeat_delay = std::chrono::milliseconds {0};
  config::input.keybindings.clear();
  std::vector<std::uint16_t> releases;
  input::testing::set_keyboard_sink([&releases](const auto &event) {
    if (event.release) {
      releases.push_back(event.key_code);
    }
  });
  auto cleanup = util::fail_guard([]() {
    input::testing::set_keyboard_sink({});
  });

  auto previous = input::alloc(std::make_shared<safe::mail_raw_t>(), "same-client");
  input::testing::send_keyboard_packet(previous, 'W', 0, 0, false);
  auto current = input::alloc(std::make_shared<safe::mail_raw_t>(), "same-client");
  EXPECT_EQ(releases, (std::vector<std::uint16_t> {'W'}));
  input::testing::send_keyboard_packet(current, 'A', 0, 0, false);
  input::reset(previous);
  EXPECT_EQ(releases, (std::vector<std::uint16_t> {'W'}));
  input::reset(current);
  EXPECT_EQ(releases, (std::vector<std::uint16_t> {'W', 'A'}));
}

/**
 * @brief A replacement can disconnect before the old transport times out.
 */
TEST_F(InputGamepadSessionTest, ReleasesReplacementKeysEvenIfPreviousTransportIsStillOpen) {
  const auto previous_mail = std::make_shared<safe::mail_raw_t>();
  const auto current_mail = std::make_shared<safe::mail_raw_t>();
  auto previous = input::alloc(previous_mail, "same-client");
  auto current = input::alloc(current_mail, "same-client");
  input::testing::send_keyboard_packet(current, 'A', 0, 0, false);
  input::reset(current, current_mail);
  ASSERT_NE(context().keyboard, nullptr);
  EXPECT_EQ(context().keyboard->last_submitted_event().key_code, 'A');
  EXPECT_FALSE(context().keyboard->last_submitted_event().pressed);
  input::reset(previous, previous_mail);
  EXPECT_EQ(context().keyboard, nullptr);
}

/**
 * @brief Retiring a connection must leave other clients' keys and mouse buttons held.
 */
TEST_F(InputGamepadSessionTest, PreservesAnotherClientsHeldInputDuringReconnect) {
  auto other = input::alloc(std::make_shared<safe::mail_raw_t>(), "other");
  auto previous = input::alloc(std::make_shared<safe::mail_raw_t>(), "same-client");
  input::testing::send_keyboard_packet(other, 'B', 0, 0, false);
  input::testing::send_mouse_button_packet(other, BUTTON_RIGHT, false);
  const auto current = input::alloc(std::make_shared<safe::mail_raw_t>(), "same-client");

  input::reset(previous);
  input::reset(current);
  ASSERT_NE(context().keyboard, nullptr);
  ASSERT_NE(context().mouse, nullptr);
  EXPECT_TRUE(context().keyboard->last_submitted_event().pressed);
  EXPECT_TRUE(context().mouse->last_submitted_event().pressed);
  input::reset(other);
}

/**
 * @brief Verify the disconnect reset releases every held mouse button, including X2.
 */
TEST_F(InputGamepadSessionTest, ReleasesEveryHeldMouseButtonOnDisconnect) {
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "held-mouse-buttons");
  ASSERT_NE(stream_input, nullptr);
  ASSERT_NE(context().mouse, nullptr);

  const std::array<std::pair<std::uint8_t, lvh::MouseButton>, 5> buttons {{
    {BUTTON_LEFT, lvh::MouseButton::left},
    {BUTTON_MIDDLE, lvh::MouseButton::middle},
    {BUTTON_RIGHT, lvh::MouseButton::right},
    {BUTTON_X1, lvh::MouseButton::side},
    {BUTTON_X2, lvh::MouseButton::extra},
  }};

  for (const auto &[button, expected] : buttons) {
    SCOPED_TRACE(button);
    input::testing::send_mouse_button_packet(stream_input, button, false);
    auto event = context().mouse->last_submitted_event();
    ASSERT_EQ(event.kind, lvh::MouseEventKind::button);
    EXPECT_EQ(event.button, expected);
    EXPECT_TRUE(event.pressed);

    // A disconnect must release the button even though the client never sent the release.
    const auto submitted_before_release = context().mouse->submit_count();
    input::testing::release_held_mouse_buttons();
    EXPECT_EQ(context().mouse->submit_count(), submitted_before_release + 1);
    event = context().mouse->last_submitted_event();
    ASSERT_EQ(event.kind, lvh::MouseEventKind::button);
    EXPECT_EQ(event.button, expected);
    EXPECT_FALSE(event.pressed);
  }
}

TEST_F(InputGamepadSessionTest, RetargetsRelativeMouseFromLatestStreamGeometry) {
  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "relative-mouse-client");
  ASSERT_NE(stream_input, nullptr);

  input::touch_port_t left_viewport {
    {
      .offset_x = -1920,
      .offset_y = 0,
      .width = 1920,
      .height = 1080,
      .logical_width = 1920,
      .logical_height = 1080,
      .env_offset_x = -1920,
      .env_offset_y = 0,
    },
    3840,
    1080,
    0.0F,
    0.0F,
    1.0F,
    1.0F,
    3840,
    1080,
  };

  ASSERT_NE(context().mouse, nullptr);
  const auto initial_mouse_id = context().mouse->device_id();
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(left_viewport);
  input::testing::send_relative_mouse_packet(stream_input, 12, -7);
  const auto left_mouse_id = context().mouse->device_id();
  EXPECT_NE(left_mouse_id, initial_mouse_id);
  auto mouse_event = context().mouse->last_submitted_event();
  EXPECT_EQ(mouse_event.kind, lvh::MouseEventKind::relative_motion);
  EXPECT_EQ(mouse_event.x, 12);
  EXPECT_EQ(mouse_event.y, -7);
  EXPECT_EQ(context().mouse_desktop.offset_x, -1920);
  EXPECT_EQ(context().mouse_desktop.width, 3840);
  EXPECT_EQ(context().mouse_viewport.offset_x, -1920);
  EXPECT_EQ(context().mouse_viewport.width, 1920);

  left_viewport.offset_x = 0;
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(left_viewport);
  input::testing::send_relative_mouse_packet(stream_input, -5, 9);
  EXPECT_NE(context().mouse->device_id(), left_mouse_id);
  mouse_event = context().mouse->last_submitted_event();
  EXPECT_EQ(mouse_event.kind, lvh::MouseEventKind::relative_motion);
  EXPECT_EQ(mouse_event.x, -5);
  EXPECT_EQ(mouse_event.y, 9);
  EXPECT_EQ(context().mouse_viewport.offset_x, 0);
}

namespace {
  /**
   * @brief Display that only carries geometry, for building a touch port.
   */
  class geometry_display_t: public platf::display_t {
  public:
    /**
     * @brief Report no frames; only the geometry is used.
     *
     * @return Always `capture_e::ok`.
     */
    platf::capture_e capture(const push_captured_image_cb_t &, const pull_free_image_cb_t &, const std::atomic<bool> *) override {
      return platf::capture_e::ok;
    }

    /**
     * @brief Allocate no image; only the geometry is used.
     *
     * @return Always `nullptr`.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      return nullptr;
    }

    /**
     * @brief Leave the image untouched; only the geometry is used.
     *
     * @return Always 0.
     */
    int dummy_img(platf::img_t *) override {
      return 0;
    }
  };
}  // namespace

TEST_F(InputGamepadSessionTest, RebuildsTheTouchPortForARotatedDisplay) {
  // The display after turning from 90 to 270 degrees: same 3000x1920 native and 960x1500 logical size.
  geometry_display_t display;
  display.width = 3000;
  display.height = 1920;
  display.logical_width = 960;
  display.logical_height = 1500;
  display.env_width = 3000;
  display.env_height = 1920;
  display.env_logical_width = 960;
  display.env_logical_height = 1500;
  display.transform = 3;

  video::config_t config {};
  config.width = 3000;
  config.height = 1920;

  const auto port = video::make_port(&display, config);
  EXPECT_EQ(port.transform, 3);
  EXPECT_FLOAT_EQ(port.scalar_tpcoords, 2.0F);

  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "rotated-display-client");
  ASSERT_NE(stream_input, nullptr);
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(port);

  input::testing::send_absolute_mouse_packet(stream_input, 300, 200, 3000, 1920);

  const auto mouse_event = context().mouse->last_submitted_event();
  EXPECT_EQ(mouse_event.kind, lvh::MouseEventKind::absolute_motion);
  EXPECT_FLOAT_EQ(mouse_event.absolute_x, 100.0F);
  EXPECT_FLOAT_EQ(mouse_event.absolute_y, 1350.0F);
}

#ifdef SUNSHINE_BUILD_WAYLAND
TEST_F(InputGamepadSessionTest, FollowsAWlrOutputThroughARotationOnlyReinit) {
  // A 3000x1920 output at scale 2 turned by 90 degrees: 960x1500 logical.
  wl::monitor_t monitor {nullptr};
  monitor.name = "TABLET";
  monitor.wl_mode(nullptr, WL_OUTPUT_MODE_CURRENT, 3000, 1920, 120000);
  monitor.xdg_position(nullptr, 0, 0);
  monitor.xdg_size(nullptr, 960, 1500);
  monitor.wl_listener.geometry(&monitor, nullptr, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "", "", WL_OUTPUT_TRANSFORM_90);

  video::config_t config {};
  config.width = 3000;
  config.height = 1920;

  // What wlr capture initialization does with the selected monitor, then the port the video pipeline publishes.
  geometry_display_t display;
  const auto initialize_capture = [&] {
    wl::apply_monitor_geometry(display, monitor);
    platf::desktop_geometry_t desktop;
    desktop.add(monitor.viewport);
    desktop.apply(display);
    return video::make_port(&display, config);
  };

  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "rotated-capture-client");
  ASSERT_NE(stream_input, nullptr);
  const auto tap = [&](const input::touch_port_t &port) {
    session_mail->event<input::touch_port_t>(mail::touch_port)->raise(port);
    input::testing::send_absolute_mouse_packet(stream_input, 300, 200, 3000, 1920);
    return context().mouse->last_submitted_event();
  };

  auto port = initialize_capture();
  EXPECT_EQ(port.transform, WL_OUTPUT_TRANSFORM_90);
  auto mouse_event = tap(port);
  EXPECT_FLOAT_EQ(mouse_event.absolute_x, 860.0F);
  EXPECT_FLOAT_EQ(mouse_event.absolute_y, 150.0F);

  // A same-sized frame keeps capture going while the transform is unchanged.
  EXPECT_FALSE(wl::capture_needs_reinit(3000, 1920, display.width, display.height, monitor.viewport.transform, display.transform));

  // Turning on to 270 degrees changes neither size, so only the geometry event asks for a reinit.
  monitor.wl_listener.geometry(&monitor, nullptr, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "", "", WL_OUTPUT_TRANSFORM_270);
  EXPECT_TRUE(wl::capture_needs_reinit(3000, 1920, display.width, display.height, monitor.viewport.transform, display.transform));

  port = initialize_capture();
  EXPECT_EQ(port.transform, WL_OUTPUT_TRANSFORM_270);
  EXPECT_FLOAT_EQ(port.scalar_tpcoords, 2.0F);
  mouse_event = tap(port);
  EXPECT_FLOAT_EQ(mouse_event.absolute_x, 100.0F);
  EXPECT_FLOAT_EQ(mouse_event.absolute_y, 1350.0F);
}
#endif

TEST_F(InputGamepadSessionTest, MapsAbsoluteMouseOntoRotatedOutputs) {
  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "absolute-mouse-client");
  ASSERT_NE(stream_input, nullptr);

  // A 3000x1920 output at scale 2, streamed at its native size. Rotated outputs are captured in their native
  // orientation, so the stream stays 3000x1920 while the logical size turns to 960x1500.
  struct rotation_case_t {
    int transform;  // wl_output transform: rotated by 0, 90, 180 or 270 degrees
    int logical_width;
    int logical_height;
    float expected_x;
    float expected_y;
  };

  for (const auto &[transform, logical_width, logical_height, expected_x, expected_y] : {
         rotation_case_t {0, 1500, 960, 150.0F, 100.0F},
         rotation_case_t {1, 960, 1500, 860.0F, 150.0F},
         rotation_case_t {2, 1500, 960, 1350.0F, 860.0F},
         rotation_case_t {3, 960, 1500, 100.0F, 1350.0F},
       }) {
    input::touch_port_t viewport {
      {
        .offset_x = 0,
        .offset_y = 0,
        .width = 3000,
        .height = 1920,
        .logical_width = logical_width,
        .logical_height = logical_height,
        .transform = transform,
      },
      3000,
      1920,
      0.0F,
      0.0F,
      1.0F,
      2.0F,
      logical_width,
      logical_height,
    };
    session_mail->event<input::touch_port_t>(mail::touch_port)->raise(viewport);

    input::testing::send_absolute_mouse_packet(stream_input, 300, 200, 3000, 1920);

    const auto mouse_event = context().mouse->last_submitted_event();
    EXPECT_EQ(mouse_event.kind, lvh::MouseEventKind::absolute_motion) << "transform " << transform;
    EXPECT_FLOAT_EQ(mouse_event.absolute_x, expected_x) << "transform " << transform;
    EXPECT_FLOAT_EQ(mouse_event.absolute_y, expected_y) << "transform " << transform;
  }
}

TEST_F(InputGamepadSessionTest, TranslatesEditingKeysToCanonicalKeycodes) {
  config::input.keyboard = true;
  config::input.key_repeat_delay = std::chrono::milliseconds {0};

  auto mail = std::make_shared<safe::mail_raw_t>();
  auto session = input::alloc(mail, "editing-keys-client");
  ASSERT_NE(session, nullptr);
  ASSERT_NE(context().keyboard, nullptr);

  constexpr std::uint8_t non_normalized = 0x01;  // SS_KBE_FLAG_NON_NORMALIZED

  struct editing_key_case {
    std::uint16_t client_key;  ///< Keycode sent by the client.
    std::uint16_t expected_key;  ///< Canonical keycode forwarded to the backend.
  };

  const std::array<editing_key_case, 8> cases {{
    {0x7A, 0x0100},  // SDL scancode Undo
    {0x7B, 0x0101},  // SDL scancode Cut
    {0x7C, 0x0102},  // SDL scancode Copy
    {0x7D, 0x0103},  // SDL scancode Paste
    {0x0100, 0x0100},  // Dedicated Undo
    {0x0101, 0x0101},  // Dedicated Cut
    {0x0102, 0x0102},  // Dedicated Copy
    {0x0103, 0x0103},  // Dedicated Paste
  }};

  for (const auto &editing_key : cases) {
    const auto before = context().keyboard->submit_count();

    input::testing::send_keyboard_packet(session, editing_key.client_key, 0, non_normalized, false);
    EXPECT_EQ(context().keyboard->submit_count(), before + 1);
    const auto press_event = context().keyboard->last_submitted_event();
    EXPECT_EQ(press_event.key_code, editing_key.expected_key);
    EXPECT_TRUE(press_event.pressed);

    input::testing::send_keyboard_packet(session, editing_key.client_key, 0, non_normalized, true);
    EXPECT_EQ(context().keyboard->submit_count(), before + 2);
    const auto release_event = context().keyboard->last_submitted_event();
    EXPECT_EQ(release_event.key_code, editing_key.expected_key);
    EXPECT_FALSE(release_event.pressed);
  }

  // Without the non-normalized flag, 0x7A-0x7D are the F11-F14 virtual keys and
  // must pass through untranslated.
  const auto before_fn = context().keyboard->submit_count();
  input::testing::send_keyboard_packet(session, 0x7A, 0, 0, false);
  EXPECT_EQ(context().keyboard->submit_count(), before_fn + 1);
  const auto fn_event = context().keyboard->last_submitted_event();
  EXPECT_EQ(fn_event.key_code, 0x7A);
  EXPECT_TRUE(fn_event.pressed);
  input::testing::send_keyboard_packet(session, 0x7A, 0, 0, true);

  // A normalized F11-F14 keycode (0x807A-0x807D) that also carries the
  // non-normalized flag must remain a function key and not be aliased to an
  // editing key. Only the low byte reaches the backend after prefix stripping.
  const std::array<std::uint16_t, 4> normalized_function_keys {0x807A, 0x807B, 0x807C, 0x807D};
  for (const auto normalized_key : normalized_function_keys) {
    const auto before = context().keyboard->submit_count();
    input::testing::send_keyboard_packet(session, normalized_key, 0, non_normalized, false);
    EXPECT_EQ(context().keyboard->submit_count(), before + 1);
    const auto event = context().keyboard->last_submitted_event();
    EXPECT_EQ(event.key_code, normalized_key & 0x00FF);
    EXPECT_TRUE(event.pressed);
    input::testing::send_keyboard_packet(session, normalized_key, 0, non_normalized, true);
  }
}

TEST_F(InputGamepadSessionTest, RetargetsNativeTouchAndPenWithoutApplyingTheMonitorOffsetTwice) {
  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "absolute-input-client");
  ASSERT_NE(stream_input, nullptr);
  auto &client = platf::virtualhid::get_client_context(input::testing::client_context(stream_input));
  ASSERT_NE(client.touch, nullptr);
  ASSERT_NE(client.pen, nullptr);
  input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {
  });
  input::touch_port_t viewport {
    {.offset_x = -1920, .offset_y = -1080, .width = 2560, .height = 1080, .logical_width = 1920, .logical_height = 1080, .env_offset_x = -1920, .env_offset_y = -1080, .output_name = "DP-1"},
    7680,
    4320,
    320.0F,
    0.0F,
    2.0F,
    2.0F,
    3840,
    2160,
  };
  const auto write_float = [](netfloat &target, float value) {
    const auto bits = util::endian::little(std::bit_cast<std::uint32_t>(value));
    std::memcpy(target, &bits, sizeof(bits));
  };
  const auto send_packet = [&]<typename Packet>(Packet &packet, std::uint32_t magic) {
    queue_input_packet(stream_input, packet, magic);
    static_cast<void>(input::testing::process_queued_messages(stream_input));
  };
  SS_TOUCH_PACKET touch {};
  touch.eventType = LI_TOUCH_EVENT_DOWN;
  touch.pointerId = util::endian::little<std::uint32_t>(42);
  write_float(touch.x, 0.5F);
  write_float(touch.y, 0.25F);
  write_float(touch.pressureOrDistance, 0.75F);
  SS_PEN_PACKET pen {};
  pen.eventType = LI_TOUCH_EVENT_DOWN;
  pen.toolType = LI_TOOL_TYPE_PEN;
  write_float(pen.x, 0.5F);
  write_float(pen.y, 0.25F);
  write_float(pen.pressureOrDistance, 0.75F);
  for (const auto *name : {"DP-1", "HDMI-A-1"}) {
    viewport.output_name = name;
    session_mail->event<input::touch_port_t>(mail::touch_port)->raise(viewport);
    send_packet(touch, SS_TOUCH_MAGIC);
    const auto contact = client.touch->last_submitted_contact();
    EXPECT_EQ(contact.viewport.output_name, name);
    EXPECT_EQ(contact.viewport.offset_x, viewport.offset_x);
    EXPECT_EQ(contact.viewport.offset_y, viewport.offset_y);
    EXPECT_EQ(contact.viewport.width, 1920);
    EXPECT_EQ(contact.viewport.height, 1080);
    EXPECT_FLOAT_EQ(contact.x, 0.5F);
    EXPECT_FLOAT_EQ(contact.y, 0.25F);
    send_packet(pen, SS_PEN_MAGIC);
    const auto tool = client.pen->last_submitted_tool();
    EXPECT_EQ(tool.viewport.output_name, name);
    EXPECT_EQ(tool.viewport.offset_x, viewport.offset_x);
    EXPECT_EQ(tool.viewport.offset_y, viewport.offset_y);
    EXPECT_FLOAT_EQ(tool.x, 0.5F);
    EXPECT_FLOAT_EQ(tool.y, 0.25F);
    viewport.offset_x = 0;
    viewport.offset_y = 0;
    touch.eventType = LI_TOUCH_EVENT_MOVE;
    pen.eventType = LI_TOUCH_EVENT_MOVE;
  }
  // A capture backend can report monitor scaling before the desktop bounds are available.
  viewport.scalar_tpcoords = 1.0F;
  viewport.env_logical_width = 0;
  viewport.env_logical_height = 0;
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(viewport);
  send_packet(touch, SS_TOUCH_MAGIC);
  send_packet(pen, SS_PEN_MAGIC);
  EXPECT_FLOAT_EQ(client.touch->last_submitted_contact().x, 0.5F);
  EXPECT_FLOAT_EQ(client.touch->last_submitted_contact().y, 0.25F);
  EXPECT_FLOAT_EQ(client.pen->last_submitted_tool().x, 0.5F);
  EXPECT_FLOAT_EQ(client.pen->last_submitted_tool().y, 0.25F);
  viewport.scalar_tpcoords = 2.0F;
  viewport.logical_width = 0;
  viewport.logical_height = 0;
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(viewport);
  send_packet(touch, SS_TOUCH_MAGIC);
  send_packet(pen, SS_PEN_MAGIC);
  EXPECT_EQ(client.touch->last_submitted_contact().viewport.width, 1920);
  EXPECT_EQ(client.pen->last_submitted_tool().viewport.width, 1920);
  EXPECT_FLOAT_EQ(client.touch->last_submitted_contact().x, 0.5F);
  EXPECT_FLOAT_EQ(client.pen->last_submitted_tool().x, 0.5F);
  viewport.logical_width = 1920;
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(viewport);
  send_packet(touch, SS_TOUCH_MAGIC);
  EXPECT_EQ(client.touch->last_submitted_contact().viewport.width, 1920);

  const auto touch_count = client.touch->submit_count();
  const auto pen_count = client.pen->submit_count();
  viewport.logical_width = 0;
  viewport.client_offsetX = viewport.width / 2.0F;
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(viewport);
  send_packet(touch, SS_TOUCH_MAGIC);
  send_packet(pen, SS_PEN_MAGIC);
  EXPECT_EQ(client.touch->submit_count(), touch_count);
  EXPECT_EQ(client.pen->submit_count(), pen_count);
  viewport.client_offsetX = 0;
  viewport.client_offsetY = viewport.height / 2.0F;
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(viewport);
  send_packet(touch, SS_TOUCH_MAGIC);
  send_packet(pen, SS_PEN_MAGIC);
  EXPECT_EQ(client.touch->submit_count(), touch_count);
  EXPECT_EQ(client.pen->submit_count(), pen_count);
}
