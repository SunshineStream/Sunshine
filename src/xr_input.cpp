/**
 * @file src/xr_input.cpp
 * @brief Decoder and state store for XR client input events.
 */

// standard includes
#include <cstdint>
#include <bit>
#include <cstring>
#include <span>
#include <utility>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "xr_input.h"
#include "xr_wire.h"

namespace xr_input {
  namespace {
    constexpr std::size_t k_prefix_size = 18;  ///< Time, kind, flags, source, device id.
    constexpr std::size_t k_key_size = k_prefix_size + 15;  ///< Prefix plus a key body.
    constexpr std::size_t k_motion_header_size = k_prefix_size + 14;  ///< Prefix plus fixed motion fields.
    constexpr std::size_t k_pointer_size = 17;  ///< Pointer id, tool type, x, y, pressure.
    constexpr std::size_t k_axis_size = 6;  ///< Axis code plus value.
    constexpr std::size_t k_controller_size = k_prefix_size + 75;  ///< Prefix plus a controller pose body.
    constexpr std::uint8_t k_max_pointers = 10;  ///< Bound on pointer records per event.
    constexpr std::uint8_t k_max_axes = 64;  ///< Bound on axis records per event.

    /**
     * @brief Read a big-endian 16-bit unsigned integer.
     *
     * @param p Source bytes.
     * @return Host-order value.
     */
    std::uint16_t read_u16_be(const std::uint8_t *p) {
      return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
    }

    /**
     * @brief Read a big-endian 32-bit unsigned integer.
     *
     * @param p Source bytes.
     * @return Host-order value.
     */
    std::uint32_t xr_wire::read_u32_be(const std::uint8_t *p) {
      return (static_cast<std::uint32_t>(p[0]) << 24) |
             (static_cast<std::uint32_t>(p[1]) << 16) |
             (static_cast<std::uint32_t>(p[2]) << 8) |
             static_cast<std::uint32_t>(p[3]);
    }

    /**
     * @brief Read a big-endian 64-bit unsigned integer.
     *
     * @param p Source bytes.
     * @return Host-order value.
     */
    std::uint64_t xr_wire::read_u64_be(const std::uint8_t *p) {
      std::uint64_t value = 0;
      for (int i = 0; i < 8; ++i) {
        value = (value << 8) | p[i];
      }
      return value;
    }

    /**
     * @brief Read a big-endian IEEE-754 single-precision float.
     *
     * @param p Source bytes.
     * @return Decoded float.
     */
    float xr_wire::read_f32_be(const std::uint8_t *p) {
      const std::uint32_t bits = xr_wire::read_u32_be(p);
      float value = 0.0F;
      value = std::bit_cast<float>(bits);
      return value;
    }

    /**
     * @brief Convert three coordinates to a JSON array.
     *
     * @param x First coordinate.
     * @param y Second coordinate.
     * @param z Third coordinate.
     * @return JSON array.
     */
    nlohmann::json vec3_json(float x, float y, float z) {
      return nlohmann::json::array({x, y, z});
    }

    /**
     * @brief Convert four quaternion components to a JSON array.
     *
     * @param x Quaternion x.
     * @param y Quaternion y.
     * @param z Quaternion z.
     * @param w Quaternion w.
     * @return JSON array.
     */
    nlohmann::json quat_json(float x, float y, float z, float w) {
      return nlohmann::json::array({x, y, z, w});
    }

    /**
     * @brief Apply a key payload.
     *
     * @param state State to update.
     * @param payload Validated payload.
     * @return Always true on valid payload.
     */
    bool apply_key(state_t &state, std::span<const std::uint8_t> payload) {
      key_event_t event;
      event.time_ns = xr_wire::read_u64_be(payload.data());
      event.flags = payload[9];
      event.source = xr_wire::read_u32_be(payload.data() + 10);
      event.device_id = static_cast<std::int32_t>(xr_wire::read_u32_be(payload.data() + 14));
      event.action = payload[18];
      event.repeat = read_u16_be(payload.data() + 19);
      event.key_code = static_cast<std::int32_t>(xr_wire::read_u32_be(payload.data() + 21));
      event.meta_state = xr_wire::read_u32_be(payload.data() + 25);
      event.scan_code = static_cast<std::int32_t>(xr_wire::read_u32_be(payload.data() + 29));
      state.key = event;
      ++state.key_events;
      return true;
    }

    /**
     * @brief Apply a motion payload.
     *
     * @param state State to update.
     * @param payload Validated payload.
     * @return Always true on valid payload.
     */
    bool apply_motion(state_t &state, std::span<const std::uint8_t> payload) {
      motion_event_t event;
      event.time_ns = xr_wire::read_u64_be(payload.data());
      event.flags = payload[9];
      event.source = xr_wire::read_u32_be(payload.data() + 10);
      event.device_id = static_cast<std::int32_t>(xr_wire::read_u32_be(payload.data() + 14));
      event.action = static_cast<std::int32_t>(xr_wire::read_u32_be(payload.data() + 18));
      event.meta_state = xr_wire::read_u32_be(payload.data() + 22);
      event.button_state = xr_wire::read_u32_be(payload.data() + 26);
      const std::uint8_t pointer_count = payload[30];
      const std::uint8_t axis_count = payload[31];
      std::size_t offset = 32;
      event.pointers.reserve(pointer_count);
      for (std::uint8_t i = 0; i < pointer_count; ++i, offset += k_pointer_size) {
        pointer_t pointer;
        pointer.id = static_cast<std::int32_t>(xr_wire::read_u32_be(payload.data() + offset));
        pointer.tool_type = payload[offset + 4];
        pointer.x = xr_wire::read_f32_be(payload.data() + offset + 5);
        pointer.y = xr_wire::read_f32_be(payload.data() + offset + 9);
        pointer.pressure = xr_wire::read_f32_be(payload.data() + offset + 13);
        event.pointers.push_back(pointer);
      }
      event.axes.reserve(axis_count);
      for (std::uint8_t i = 0; i < axis_count; ++i, offset += k_axis_size) {
        axis_t axis;
        axis.axis = read_u16_be(payload.data() + offset);
        axis.value = xr_wire::read_f32_be(payload.data() + offset + 2);
        event.axes.push_back(axis);
      }
      state.motion = std::move(event);
      ++state.motion_events;
      return true;
    }

    /**
     * @brief Apply a controller pose payload.
     *
     * @param state State to update.
     * @param payload Validated payload.
     * @return Always true on valid payload.
     */
    bool apply_controller(state_t &state, std::span<const std::uint8_t> payload) {
      controller_pose_t event;
      event.time_ns = xr_wire::read_u64_be(payload.data());
      event.flags = payload[9];
      event.source = xr_wire::read_u32_be(payload.data() + 10);
      event.device_id = static_cast<std::int32_t>(xr_wire::read_u32_be(payload.data() + 14));
      event.controller_id = payload[18];
      event.validity = payload[19];
      event.position.px = xr_wire::read_f32_be(payload.data() + 20);
      event.position.py = xr_wire::read_f32_be(payload.data() + 24);
      event.position.pz = xr_wire::read_f32_be(payload.data() + 28);
      event.orientation.qx = xr_wire::read_f32_be(payload.data() + 32);
      event.orientation.qy = xr_wire::read_f32_be(payload.data() + 36);
      event.orientation.qz = xr_wire::read_f32_be(payload.data() + 40);
      event.orientation.qw = xr_wire::read_f32_be(payload.data() + 44);
      event.velocity.avx = xr_wire::read_f32_be(payload.data() + 48);
      event.velocity.avy = xr_wire::read_f32_be(payload.data() + 52);
      event.velocity.avz = xr_wire::read_f32_be(payload.data() + 56);
      event.velocity.lvx = xr_wire::read_f32_be(payload.data() + 60);
      event.velocity.lvy = xr_wire::read_f32_be(payload.data() + 64);
      event.velocity.lvz = xr_wire::read_f32_be(payload.data() + 68);
      event.grip = xr_wire::read_f32_be(payload.data() + 72);
      event.trigger = xr_wire::read_f32_be(payload.data() + 76);
      event.buttons = xr_wire::read_u32_be(payload.data() + 80);
      event.touchpad.x = xr_wire::read_f32_be(payload.data() + 84);
      event.touchpad.y = xr_wire::read_f32_be(payload.data() + 88);
      event.touchpad.pressed = payload[92] != 0;
      state.controller = event;
      ++state.controller_events;
      return true;
    }
  }  // namespace

  bool apply(state_t &state, std::span<const std::uint8_t> payload) {
    if (payload.size() < k_prefix_size) {
      return false;
    }
    const std::uint8_t kind = payload[8];
    switch (kind) {
      case k_key:
        if (payload.size() < k_key_size) {
          return false;
        }
        ++state.packets;
        return apply_key(state, payload);
      case k_motion:
        {
          if (payload.size() < k_motion_header_size) {
            return false;
          }
          const std::uint8_t pointer_count = payload[30];
          const std::uint8_t axis_count = payload[31];
          if (pointer_count > k_max_pointers || axis_count > k_max_axes) {
            return false;
          }
          if (const std::size_t required = k_motion_header_size +
                                       static_cast<std::size_t>(pointer_count) * k_pointer_size +
                                       static_cast<std::size_t>(axis_count) * k_axis_size; payload.size() < required) {
            return false;
          }
          ++state.packets;
          return apply_motion(state, payload);
        }
      case k_controller_pose:
        if (payload.size() < k_controller_size) {
          return false;
        }
        ++state.packets;
        return apply_controller(state, payload);
      default:
        return false;
    }
  }

  nlohmann::json to_json(const state_t &state) {
    nlohmann::json result {
      {"packets", state.packets},
      {"counts", {
                   {"key", state.key_events},
                   {"motion", state.motion_events},
                   {"controller", state.controller_events},
                 }},
      {"key", nullptr},
      {"motion", nullptr},
      {"controller", nullptr},
    };

    if (state.key) {
      result["key"] = {
        {"time_ns", state.key->time_ns},
        {"flags", state.key->flags},
        {"source", state.key->source},
        {"device_id", state.key->device_id},
        {"action", state.key->action},
        {"repeat", state.key->repeat},
        {"key_code", state.key->key_code},
        {"meta_state", state.key->meta_state},
        {"scan_code", state.key->scan_code},
      };
    }

    if (state.motion) {
      nlohmann::json pointers = nlohmann::json::array();
      for (const auto &pointer : state.motion->pointers) {
        pointers.push_back({
          {"pointer_id", pointer.id},
          {"tool_type", pointer.tool_type},
          {"x", pointer.x},
          {"y", pointer.y},
          {"pressure", pointer.pressure},
        });
      }
      nlohmann::json axes = nlohmann::json::array();
      for (const auto &axis : state.motion->axes) {
        axes.push_back({
          {"axis", axis.axis},
          {"value", axis.value},
        });
      }
      result["motion"] = {
        {"time_ns", state.motion->time_ns},
        {"flags", state.motion->flags},
        {"source", state.motion->source},
        {"device_id", state.motion->device_id},
        {"action", state.motion->action},
        {"meta_state", state.motion->meta_state},
        {"button_state", state.motion->button_state},
        {"pointers", std::move(pointers)},
        {"axes", std::move(axes)},
      };
    }

    if (state.controller) {
      result["controller"] = {
        {"time_ns", state.controller->time_ns},
        {"flags", state.controller->flags},
        {"source", state.controller->source},
        {"device_id", state.controller->device_id},
        {"controller_id", state.controller->controller_id},
        {"validity", state.controller->validity},
        {"position", vec3_json(state.controller->position.px, state.controller->position.py, state.controller->position.pz)},
        {"rotation", quat_json(state.controller->orientation.qx, state.controller->orientation.qy, state.controller->orientation.qz, state.controller->orientation.qw)},
        {"angular_velocity", vec3_json(state.controller->velocity.avx, state.controller->velocity.avy, state.controller->velocity.avz)},
        {"linear_velocity", vec3_json(state.controller->velocity.lvx, state.controller->velocity.lvy, state.controller->velocity.lvz)},
        {"grip", state.controller->grip},
        {"trigger", state.controller->trigger},
        {"buttons", state.controller->buttons},
        {"touchpad", nlohmann::json::array({state.controller->touchpad.x, state.controller->touchpad.y})},
        {"touchpad_pressed", state.controller->touchpad.pressed},
      };
    }

    return result;
  }
}  // namespace xr_input
