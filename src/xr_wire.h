/**
 * @file xr_wire.h
 * @brief Shared big-endian wire helpers for the AXR1 telemetry/input codecs.
 *
 * Single definition site for the byte-order helpers previously duplicated
 * between xr_telemetry.cpp and xr_input.cpp (Sonar duplication finding).
 */
#pragma once

#include <bit>
#include <cstddef>
#include <vector>
#include <cstdint>

namespace xr_wire {

  /**
   * @brief Read a big-endian 32-bit unsigned integer.
   *
   * @param p Pointer to four bytes.
   * @return Host-order value.
   */
  inline std::uint32_t read_u32_be(const std::uint8_t *p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
  }

  /**
   * @brief Read a big-endian 64-bit unsigned integer.
   *
   * @param p Pointer to eight bytes.
   * @return Host-order value.
   */
  inline std::uint64_t read_u64_be(const std::uint8_t *p) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
      value = (value << 8) | p[i];
    }
    return value;
  }

  /**
   * @brief Read a big-endian IEEE-754 single-precision float.
   *
   * @param p Pointer to four bytes.
   * @return Host-order value.
   */
  inline float read_f32_be(const std::uint8_t *p) {
    return std::bit_cast<float>(read_u32_be(p));
  }

  /**
   * @brief Read a big-endian 64-bit signed integer.
   *
   * @param p Pointer to eight bytes.
   * @return Host-order value.
   */
  inline std::int64_t read_i64_be(const std::uint8_t *p) {
    return static_cast<std::int64_t>(read_u64_be(p));
  }


  /**
   * @brief Append a big-endian 32-bit unsigned integer.
   *
   * @param out Destination byte vector.
   * @param value Value to append.
   */
  inline void put_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24));
    out.push_back(static_cast<std::uint8_t>(value >> 16));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
  }

  /**
   * @brief Append a big-endian IEEE-754 single-precision float.
   *
   * @param out Destination byte vector.
   * @param value Value to append.
   */
  inline void put_f32(std::vector<std::uint8_t> &out, float value) {
    put_u32(out, std::bit_cast<std::uint32_t>(value));
  }

}  // namespace xr_wire
