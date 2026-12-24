/**
 * @file src/platform/windows/winuhid_input.h
 * @brief WinUHid-backed virtual keyboard and relative mouse declarations.
 */
#pragma once

// standard includes
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace platf::winuhid {
  inline constexpr std::size_t keyboard_usage_count = 0x66;  ///< Keyboard-page usages representable by the standard 6KRO report.
  inline constexpr std::size_t keyboard_report_size = 8;  ///< Boot keyboard report: modifiers, reserved byte, and six usages.
  inline constexpr std::size_t mouse_report_size = 9;  ///< Five buttons and four signed 16-bit relative axes.

  using keyboard_report_t = std::array<std::uint8_t, keyboard_report_size>;  ///< Packed standard 6KRO keyboard report.
  using mouse_report_t = std::array<std::uint8_t, mouse_report_size>;  ///< Packed WinUHid relative mouse report.

  /**
   * @brief Result of translating and applying one keyboard transition.
   */
  enum class key_update_result_t {
    handled,  ///< The key is represented in the HID report.
    unsupported,  ///< The key should use Sunshine's existing input path.
  };

  /**
   * @brief Translate a Windows virtual-key code to a HID keyboard-page usage.
   *
   * @param key_code Windows virtual-key code.
   * @param flags Moonlight/Sunshine keyboard flags.
   * @return HID usage, or no value when the key is not representable.
   */
  std::optional<std::uint8_t> keyboard_usage(std::uint16_t key_code, std::uint8_t flags, bool extended = false);

  /**
   * @brief Translate a Windows modifier virtual-key code to a HID modifier bit.
   *
   * @param key_code Windows virtual-key code.
   * @return Modifier bit index, or no value for a non-modifier key.
   */
  std::optional<unsigned> keyboard_modifier_bit(std::uint16_t key_code);

  /**
   * @brief Return the WinUHid standard 6KRO keyboard report descriptor.
   *
   * @return Immutable descriptor bytes.
   */
  std::span<const std::uint8_t> keyboard_report_descriptor();

  /**
   * @brief Return the WinUHid relative mouse report descriptor.
   *
   * @return Immutable descriptor bytes.
   */
  std::span<const std::uint8_t> mouse_report_descriptor();

  /**
   * @brief Stateful standard 6KRO keyboard report builder.
   *
   * If all six ordinary-key slots are occupied, a new key is reported as
   * unsupported so the caller can use Sunshine's existing fallback path.
   */
  class keyboard_state_t {
  public:
    /**
     * @brief Apply a key transition to the complete keyboard state.
     *
     * @param key_code Windows virtual-key code.
     * @param release Whether the key is being released.
     * @param flags Moonlight/Sunshine keyboard flags.
     * @return Whether the key was handled by the HID mapping.
     */
    key_update_result_t update(std::uint16_t key_code, bool release, std::uint8_t flags, bool extended = false);

    /**
     * @brief Clear all pressed keys and modifiers.
     */
    void clear();

    /**
     * @brief Return the current packed HID input report.
     *
     * @return Keyboard report bytes.
     */
    const keyboard_report_t &report() const;

  private:
    keyboard_report_t report_ {};  ///< Current complete keyboard state.
    std::array<std::uint8_t, 6> pressed_usages_ {};  ///< Ordinary usages in the six report slots.
    std::bitset<keyboard_usage_count> overflow_usages_ {};  ///< Usages kept on the fallback path until release.
    std::bitset<256> pressed_modifiers_ {};  ///< Modifier virtual keys currently held, including generic aliases.
    std::array<std::uint8_t, 8> modifier_counts_ {};  ///< Reference counts for the eight HID modifier bits.
    std::size_t pressed_count_ = 0;  ///< Number of occupied ordinary-key slots.
  };

  /**
   * @brief Stateful relative mouse report builder.
   */
  class mouse_state_t {
  public:
    /**
     * @brief Update one Sunshine mouse button.
     *
     * @param button Sunshine/Moonlight mouse button index.
     * @param release Whether the button is being released.
     * @return True when the button is supported.
     */
    bool update_button(int button, bool release);

    /**
     * @brief Accumulate high-resolution vertical scroll input.
     *
     * @param distance Scroll distance where 120 units are one detent.
     * @return Whole detents ready to submit.
     */
    std::int64_t take_vertical_detents(int distance);

    /**
     * @brief Accumulate high-resolution horizontal scroll input.
     *
     * @param distance Scroll distance where 120 units are one detent.
     * @return Whole detents ready to submit.
     */
    std::int64_t take_horizontal_detents(int distance);

    /**
     * @brief Clear all pressed mouse buttons and scroll remainders.
     */
    void clear();

    /**
     * @brief Build one packed relative mouse report.
     *
     * @param x Signed relative horizontal movement.
     * @param y Signed relative vertical movement.
     * @param wheel Signed vertical wheel detents.
     * @param pan Signed horizontal wheel detents.
     * @return Packed mouse report.
     */
    mouse_report_t report(std::int16_t x, std::int16_t y, std::int16_t wheel, std::int16_t pan) const;

    /**
     * @brief Return the current HID button bitmap.
     *
     * @return Five low-order HID button bits.
     */
    std::uint8_t buttons() const;

  private:
    std::uint8_t buttons_ = 0;  ///< Current five-button HID bitmap.
    std::int64_t vertical_scroll_remainder_ = 0;  ///< Sub-detent vertical scroll remainder.
    std::int64_t horizontal_scroll_remainder_ = 0;  ///< Sub-detent horizontal scroll remainder.
  };

  /**
   * @brief Shared WinUHid keyboard and relative mouse devices.
   *
   * This object is intentionally used only from Sunshine's single input task
   * thread. Device creation and destruction occur outside the hot input path.
   */
  class input_t {
  public:
    input_t();
    ~input_t();

    input_t(const input_t &) = delete;
    input_t &operator=(const input_t &) = delete;
    input_t(input_t &&) noexcept;
    input_t &operator=(input_t &&) noexcept;

    /**
     * @brief Load WinUHid and create the keyboard and mouse devices.
     *
     * @return True when both devices are ready.
     */
    bool init();

    /**
     * @brief Release all state and destroy the WinUHid devices.
     */
    void shutdown();

    /**
     * @brief Return whether both WinUHid devices are active.
     *
     * @return True when input reports can be submitted.
     */
    bool available() const;

    /**
     * @brief Submit one stateful keyboard transition.
     *
     * @param key_code Windows virtual-key code.
     * @param release Whether the key is being released.
     * @param flags Moonlight/Sunshine keyboard flags.
     * @return False when the key is unsupported and should use the fallback path.
     */
    bool keyboard_update(std::uint16_t key_code, bool release, std::uint8_t flags, bool extended = false);

    /**
     * @brief Submit relative mouse movement without clipping large deltas.
     *
     * @param delta_x Horizontal delta.
     * @param delta_y Vertical delta.
     */
    void move_mouse(int delta_x, int delta_y);

    /**
     * @brief Submit one stateful mouse button transition.
     *
     * @param button Sunshine/Moonlight mouse button index.
     * @param release Whether the button is being released.
     */
    void button_mouse(int button, bool release);

    /**
     * @brief Submit vertical high-resolution scroll input.
     *
     * @param distance Scroll distance where 120 units are one detent.
     */
    void scroll(int distance);

    /**
     * @brief Submit horizontal high-resolution scroll input.
     *
     * @param distance Scroll distance where 120 units are one detent.
     */
    void hscroll(int distance);

    /**
     * @brief Release all pressed keyboard keys and mouse buttons.
     */
    void release_all();

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl_;  ///< Windows handles and dynamically loaded API.
  };
}  // namespace platf::winuhid
