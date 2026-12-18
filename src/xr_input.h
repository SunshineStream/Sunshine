/**
 * @file src/xr_input.h
 * @brief Decoder and state store for XR client input events.
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

/**
 * @brief Input events carried on the XR client's AXR1 channel (type 11).
 *
 * The client emits timestamped key, motion and controller-pose events when its
 * sensor channel is running. This module validates and decodes those payloads
 * and keeps the latest event of each kind for host consumers; it does not
 * inject them into Sunshine's normal input path, which already receives the
 * same controller/keyboard/mouse events over the Moonlight protocol.
 */
namespace xr_input {
  constexpr std::uint8_t k_key = 0;  ///< Key event kind.
  constexpr std::uint8_t k_motion = 1;  ///< Motion (pointer/axes/buttons) event kind.
  constexpr std::uint8_t k_controller_pose = 2;  ///< 6DoF controller pose/state kind.

  /**
   * @brief One pointer from a motion event.
   */
  struct pointer_t {
    std::int32_t id = 0;  ///< Android pointer id.
    std::uint8_t tool_type = 0;  ///< Android MotionEvent tool type.
    float x = 0.0F;  ///< Horizontal position normalized by the view width.
    float y = 0.0F;  ///< Vertical position normalized by the view height.
    float pressure = 0.0F;  ///< Pointer pressure.
  };

  /**
   * @brief One axis value from a motion event.
   */
  struct axis_t {
    std::uint16_t axis = 0;  ///< Android MotionEvent axis code.
    float value = 0.0F;  ///< Axis value.
  };

  /**
   * @brief Latest key event.
   */
  struct key_event_t {
    std::uint64_t time_ns = 0;  ///< Device monotonic timestamp.
    std::uint8_t flags = 0;  ///< Wire flags (bit 0 = joystick source class).
    std::uint32_t source = 0;  ///< Android InputDevice source bits.
    std::int32_t device_id = 0;  ///< Android input device id.
    std::uint8_t action = 0;  ///< KeyEvent action (0 down, 1 up, 2 multiple).
    std::uint16_t repeat = 0;  ///< Key repeat count.
    std::int32_t key_code = 0;  ///< Android key code.
    std::uint32_t meta_state = 0;  ///< Android meta state bits.
    std::int32_t scan_code = 0;  ///< Hardware scan code.
  };

  /**
   * @brief Latest motion event.
   */
  struct motion_event_t {
    std::uint64_t time_ns = 0;  ///< Device monotonic timestamp.
    std::uint8_t flags = 0;  ///< Wire flags (bit 0 = joystick source class).
    std::uint32_t source = 0;  ///< Android InputDevice source bits.
    std::int32_t device_id = 0;  ///< Android input device id.
    std::int32_t action = 0;  ///< Android MotionEvent action.
    std::uint32_t meta_state = 0;  ///< Android meta state bits.
    std::uint32_t button_state = 0;  ///< Android button state bits.
    std::vector<pointer_t> pointers;  ///< Pointer records in the packet's order.
    std::vector<axis_t> axes;  ///< Axis records in the packet's order.
  };

  /**
   * @brief Latest 6DoF controller pose/state sample.
   */
  /**
   * @brief Position in metres.
   */
  struct pose_position_t {
    float px = 0.0F;  ///< Position x in metres.
    float py = 0.0F;  ///< Position y in metres.
    float pz = 0.0F;  ///< Position z in metres.
  };
  /**
   * @brief Orientation quaternion.
   */
  struct pose_orientation_t {
    float qx = 0.0F;  ///< Orientation quaternion x.
    float qy = 0.0F;  ///< Orientation quaternion y.
    float qz = 0.0F;  ///< Orientation quaternion z.
    float qw = 0.0F;  ///< Orientation quaternion w.
  };
  /**
   * @brief Angular (avx/avy/avz) and linear (lvx/lvy/lvz) velocity in radians
   * per second / metres per second.
   */
  struct pose_velocity_t {
    float avx = 0.0F;  ///< Angular velocity x in radians per second.
    float avy = 0.0F;  ///< Angular velocity y in radians per second.
    float avz = 0.0F;  ///< Angular velocity z in radians per second.
    float lvx = 0.0F;  ///< Linear velocity x in metres per second.
    float lvy = 0.0F;  ///< Linear velocity y in metres per second.
    float lvz = 0.0F;  ///< Linear velocity z in metres per second.
  };
  /**
   * @brief Touchpad state.
   */
  struct pose_touchpad_t {
    float x = 0.0F;  ///< Touchpad x position.
    float y = 0.0F;  ///< Touchpad y position.
    bool pressed = false;  ///< Touchpad click state.
  };
  /**
   * @brief Latest 6DoF controller pose/state sample.
   */
  struct controller_pose_t {
    std::uint64_t time_ns = 0;  ///< Device monotonic timestamp.
    std::uint8_t flags = 0;  ///< Wire flags.
    std::uint32_t source = 0;  ///< Android InputDevice source bits.
    std::int32_t device_id = 0;  ///< Android input device id.
    std::uint8_t controller_id = 0;  ///< Sender-selected controller index.
    std::uint8_t validity = 0;  ///< Bitmask of fields present (see xr_input pose flags).
    pose_position_t position {};  ///< Position in metres.
    pose_orientation_t orientation {};  ///< Orientation quaternion.
    pose_velocity_t velocity {};  ///< Angular + linear velocity.
    float grip = 0.0F;  ///< Grip value.
    float trigger = 0.0F;  ///< Trigger value.
    std::uint32_t buttons = 0;  ///< Button bitmask.
    pose_touchpad_t touchpad {};  ///< Touchpad state.
  };

  /**
   * @brief Decoded input telemetry snapshot.
   */
  struct state_t {
    std::uint64_t packets = 0;  ///< Valid type-11 payloads applied.
    std::uint64_t key_events = 0;  ///< Key events applied.
    std::uint64_t motion_events = 0;  ///< Motion events applied.
    std::uint64_t controller_events = 0;  ///< Controller pose events applied.
    std::optional<key_event_t> key;  ///< Latest key event.
    std::optional<motion_event_t> motion;  ///< Latest motion event.
    std::optional<controller_pose_t> controller;  ///< Latest controller pose event.
  };

  /**
   * @brief Decode and apply one type-11 payload.
   *
   * @param state Input state to update.
   * @param payload Payload bytes after the AXR1 header.
   * @return True when the payload was valid and applied; false leaves state unchanged.
   */
  bool apply(state_t &state, std::span<const std::uint8_t> payload);

  /**
   * @brief Serialize the input telemetry snapshot.
   *
   * @param state Input state snapshot.
   * @return JSON object with counters and the latest event of each kind.
   */
  nlohmann::json to_json(const state_t &state);
}  // namespace xr_input
