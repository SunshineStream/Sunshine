/**
 * @file src/platform/windows/winuhid_input.cpp
 * @brief WinUHid-backed virtual keyboard and relative mouse definitions.
 */

// platform includes
#include <Windows.h>

// standard includes
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

// lib includes
#include <WinUHid/WinUHid.h>

// local includes
#include "src/logging.h"
#include "src/platform/common.h"
#include "winuhid_input.h"

using namespace std::literals;

namespace platf::winuhid {
  namespace {
    constexpr std::uint16_t sunshine_vendor_id = 0xFFFF;  ///< Prototype VID used by the independent virtual devices.
    constexpr std::uint16_t keyboard_product_id = 0x0001;  ///< Sunshine WinUHid keyboard product identifier.
    constexpr std::uint16_t mouse_product_id = 0x0002;  ///< Sunshine WinUHid mouse product identifier.
    constexpr std::uint16_t device_version = 0x0100;  ///< Version 1.0 in USB binary-coded decimal form.
    constexpr std::int64_t scroll_units_per_detent = 120;  ///< Windows high-resolution wheel units per detent.

    /**
     * @brief WinUHid standard boot-compatible 6KRO keyboard descriptor.
     *
     * Windows Raw Input accepts the conventional eight-byte keyboard report
     * reliably across HID stacks. Ordinary usages occupy six array slots; the
     * state builder falls back when all six are full.
     */
    constexpr std::array<std::uint8_t, 45> keyboard_descriptor {
      0x05, 0x01,  // Usage Page (Generic Desktop)
      0x09, 0x06,  // Usage (Keyboard)
      0xA1, 0x01,  // Collection (Application)
      0x05, 0x07,  // Usage Page (Keyboard/Keypad)
      0x19, 0xE0,  // Usage Minimum (Left Control)
      0x29, 0xE7,  // Usage Maximum (Right GUI)
      0x15, 0x00,  // Logical Minimum (0)
      0x25, 0x01,  // Logical Maximum (1)
      0x75, 0x01,  // Report Size (1)
      0x95, 0x08,  // Report Count (8)
      0x81, 0x02,  // Input (Data, Variable, Absolute)
      0x95, 0x01,  // Report Count (1)
      0x75, 0x08,  // Report Size (8)
      0x81, 0x01,  // Input (Constant, Array, Absolute) - reserved byte
      0x05, 0x07,  // Usage Page (Keyboard/Keypad)
      0x19, 0x00,  // Usage Minimum (Undefined)
      0x29, 0x65,  // Usage Maximum (Keyboard Application)
      0x15, 0x00,  // Logical Minimum (0)
      0x25, 0x65,  // Logical Maximum (101)
      0x75, 0x08,  // Report Size (8)
      0x95, 0x06,  // Report Count (6)
      0x81, 0x00,  // Input (Data, Array, Absolute)
      0xC0,  // End Collection
    };

    /**
     * @brief WinUHid five-button relative mouse descriptor.
     *
     * X, Y, vertical wheel, and horizontal AC Pan are signed 16-bit relative
     * values. There is no report ID.
     */
    constexpr std::array<std::uint8_t, 77> mouse_descriptor {
      0x05, 0x01,  // Usage Page (Generic Desktop)
      0x09, 0x02,  // Usage (Mouse)
      0xA1, 0x01,  // Collection (Application)
      0x09, 0x01,  // Usage (Pointer)
      0xA1, 0x00,  // Collection (Physical)
      0x05, 0x09,  // Usage Page (Button)
      0x19, 0x01,  // Usage Minimum (Button 1)
      0x29, 0x05,  // Usage Maximum (Button 5)
      0x15, 0x00,  // Logical Minimum (0)
      0x25, 0x01,  // Logical Maximum (1)
      0x75, 0x01,  // Report Size (1)
      0x95, 0x05,  // Report Count (5)
      0x81, 0x02,  // Input (Data, Variable, Absolute)
      0x75, 0x03,  // Report Size (3)
      0x95, 0x01,  // Report Count (1)
      0x81, 0x03,  // Input (Constant, Variable, Absolute)
      0x05, 0x01,  // Usage Page (Generic Desktop)
      0x09, 0x30,  // Usage (X)
      0x09, 0x31,  // Usage (Y)
      0x16, 0x01, 0x80,  // Logical Minimum (-32767)
      0x26, 0xFF, 0x7F,  // Logical Maximum (32767)
      0x75, 0x10,  // Report Size (16)
      0x95, 0x02,  // Report Count (2)
      0x81, 0x06,  // Input (Data, Variable, Relative)
      0x09, 0x38,  // Usage (Wheel)
      0x75, 0x10,  // Report Size (16)
      0x95, 0x01,  // Report Count (1)
      0x81, 0x06,  // Input (Data, Variable, Relative)
      0x05, 0x0C,  // Usage Page (Consumer)
      0x0A, 0x38, 0x02,  // Usage (AC Pan)
      0x16, 0x01, 0x80,  // Logical Minimum (-32767)
      0x26, 0xFF, 0x7F,  // Logical Maximum (32767)
      0x75, 0x10,  // Report Size (16)
      0x95, 0x01,  // Report Count (1)
      0x81, 0x06,  // Input (Data, Variable, Relative)
      0xC0,  // End Collection
      0xC0,  // End Collection
    };

    /**
     * @brief One virtual-key to HID usage mapping entry.
     */
    struct key_usage_t {
      std::uint16_t key_code;  ///< Windows virtual-key code.
      std::uint8_t usage;  ///< HID keyboard-page usage.
    };

    constexpr std::array special_key_usages {
      key_usage_t {VK_RETURN, 0x28},
      key_usage_t {VK_ESCAPE, 0x29},
      key_usage_t {VK_BACK, 0x2A},
      key_usage_t {VK_TAB, 0x2B},
      key_usage_t {VK_SPACE, 0x2C},
      key_usage_t {VK_OEM_MINUS, 0x2D},
      key_usage_t {VK_OEM_PLUS, 0x2E},
      key_usage_t {VK_OEM_4, 0x2F},
      key_usage_t {VK_OEM_6, 0x30},
      key_usage_t {VK_OEM_5, 0x31},
      key_usage_t {VK_OEM_1, 0x33},
      key_usage_t {VK_OEM_7, 0x34},
      key_usage_t {VK_OEM_3, 0x35},
      key_usage_t {VK_OEM_COMMA, 0x36},
      key_usage_t {VK_OEM_PERIOD, 0x37},
      key_usage_t {VK_OEM_2, 0x38},
      key_usage_t {VK_CAPITAL, 0x39},
      key_usage_t {VK_SNAPSHOT, 0x46},
      key_usage_t {VK_SCROLL, 0x47},
      key_usage_t {VK_PAUSE, 0x48},
      key_usage_t {VK_INSERT, 0x49},
      key_usage_t {VK_HOME, 0x4A},
      key_usage_t {VK_PRIOR, 0x4B},
      key_usage_t {VK_DELETE, 0x4C},
      key_usage_t {VK_END, 0x4D},
      key_usage_t {VK_NEXT, 0x4E},
      key_usage_t {VK_RIGHT, 0x4F},
      key_usage_t {VK_LEFT, 0x50},
      key_usage_t {VK_DOWN, 0x51},
      key_usage_t {VK_UP, 0x52},
      key_usage_t {VK_NUMLOCK, 0x53},
      key_usage_t {VK_DIVIDE, 0x54},
      key_usage_t {VK_MULTIPLY, 0x55},
      key_usage_t {VK_SUBTRACT, 0x56},
      key_usage_t {VK_ADD, 0x57},
      key_usage_t {VK_SEPARATOR, 0x85},
      key_usage_t {VK_NUMPAD0, 0x62},
      key_usage_t {VK_DECIMAL, 0x63},
      key_usage_t {VK_OEM_102, 0x64},
      key_usage_t {VK_APPS, 0x65},
      key_usage_t {VK_EXECUTE, 0x74},
      key_usage_t {VK_HELP, 0x75},
      key_usage_t {VK_SELECT, 0x77},
      key_usage_t {VK_VOLUME_MUTE, 0x7F},
      key_usage_t {VK_VOLUME_UP, 0x80},
      key_usage_t {VK_VOLUME_DOWN, 0x81},
    };

    /**
     * @brief Format one Win32 error code for logs.
     *
     * @param error Win32 error code.
     * @return Human-readable error text with the numeric code.
     */
    std::string win32_error(DWORD error) {
      const std::error_code code {static_cast<int>(error), std::system_category()};
      return code.message() + " (" + std::to_string(error) + ')';
    }

    /**
     * @brief Store a signed 16-bit report field in little-endian byte order.
     *
     * @param report Destination report.
     * @param offset First destination byte.
     * @param value Signed report value.
     */
    void store_i16(mouse_report_t &report, std::size_t offset, std::int16_t value) {
      const auto bits = static_cast<std::uint16_t>(value);
      report[offset] = static_cast<std::uint8_t>(bits & 0xFFU);
      report[offset + 1] = static_cast<std::uint8_t>((bits >> 8U) & 0xFFU);
    }

    /**
     * @brief Clamp one integral value to a signed 16-bit HID field.
     *
     * @tparam Value Integral value type.
     * @param value Value to clamp.
     * @return Signed 16-bit result.
     */
    template<typename Value>
    std::int16_t report_i16(Value value) {
      return static_cast<std::int16_t>(std::clamp<Value>(
        value,
        static_cast<Value>(-std::numeric_limits<std::int16_t>::max()),
        static_cast<Value>(std::numeric_limits<std::int16_t>::max())
      ));
    }
  }  // namespace

  std::optional<std::uint8_t> keyboard_usage(const std::uint16_t raw_key_code, const std::uint8_t flags, const bool extended) {
    const auto key_code = static_cast<std::uint16_t>(raw_key_code & 0x00FFU);

    // Moonlight marks the numeric keypad Enter as an extended Return key.
    if (key_code == VK_RETURN && extended) {
      return 0x58U;  // Keypad Enter.
    }

    if ((flags & SS_KBE_FLAG_NON_NORMALIZED) != 0U) {
      if (key_code == VK_OEM_5) {
        return 0x89U;  // Keyboard International 3.
      }
      if (key_code == VK_OEM_102) {
        return 0x87U;  // Keyboard International 1.
      }
    }

    if (key_code >= 'A' && key_code <= 'Z') {
      return static_cast<std::uint8_t>(0x04U + (key_code - 'A'));
    }
    if (key_code >= '1' && key_code <= '9') {
      return static_cast<std::uint8_t>(0x1EU + (key_code - '1'));
    }
    if (key_code == '0') {
      return 0x27U;
    }
    if (key_code >= VK_F1 && key_code <= VK_F12) {
      return static_cast<std::uint8_t>(0x3AU + (key_code - VK_F1));
    }
    if (key_code >= VK_F13 && key_code <= VK_F24) {
      return static_cast<std::uint8_t>(0x68U + (key_code - VK_F13));
    }
    if (key_code >= VK_NUMPAD1 && key_code <= VK_NUMPAD9) {
      return static_cast<std::uint8_t>(0x59U + (key_code - VK_NUMPAD1));
    }

    const auto match = std::ranges::find(special_key_usages, key_code, &key_usage_t::key_code);
    return match == special_key_usages.end() ? std::nullopt : std::optional {match->usage};
  }

  std::optional<unsigned> keyboard_modifier_bit(const std::uint16_t raw_key_code) {
    switch (raw_key_code & 0x00FFU) {
      case VK_CONTROL:
      case VK_LCONTROL:
        return 0U;
      case VK_SHIFT:
      case VK_LSHIFT:
        return 1U;
      case VK_MENU:
      case VK_LMENU:
        return 2U;
      case VK_LWIN:
        return 3U;
      case VK_RCONTROL:
        return 4U;
      case VK_RSHIFT:
        return 5U;
      case VK_RMENU:
        return 6U;
      case VK_RWIN:
        return 7U;
      default:
        return std::nullopt;
    }
  }

  std::span<const std::uint8_t> keyboard_report_descriptor() {
    return keyboard_descriptor;
  }

  std::span<const std::uint8_t> mouse_report_descriptor() {
    return mouse_descriptor;
  }

  key_update_result_t keyboard_state_t::update(const std::uint16_t key_code, const bool release, const std::uint8_t flags, const bool extended) {
    if (const auto modifier = keyboard_modifier_bit(key_code)) {
      const auto mask = static_cast<std::uint8_t>(1U << *modifier);
      const auto modifier_key = static_cast<std::uint8_t>(key_code & 0x00FFU);
      if (release) {
        if (pressed_modifiers_.test(modifier_key)) {
          pressed_modifiers_.reset(modifier_key);
          if (modifier_counts_[*modifier] > 0U) {
            --modifier_counts_[*modifier];
          }
        }
      } else if (!pressed_modifiers_.test(modifier_key)) {
        pressed_modifiers_.set(modifier_key);
        ++modifier_counts_[*modifier];
      }
      if (modifier_counts_[*modifier] != 0U) {
        report_[0] |= mask;
      } else {
        report_[0] &= static_cast<std::uint8_t>(~mask);
      }
      return key_update_result_t::handled;
    }

    const auto usage = keyboard_usage(key_code, flags, extended);
    if (!usage || *usage >= keyboard_usage_count) {
      return key_update_result_t::unsupported;
    }

    // Keep a key that overflowed the six boot-report slots on the fallback
    // path until its matching release arrives. This prevents a repeated key
    // packet from switching that key from SendInput to HID halfway through
    // its lifetime.
    if (overflow_usages_.test(*usage)) {
      if (release) {
        overflow_usages_.reset(*usage);
      }
      return key_update_result_t::unsupported;
    }

    std::size_t slot = pressed_count_;
    for (std::size_t index = 0; index < pressed_count_; ++index) {
      if (pressed_usages_[index] == *usage) {
        slot = index;
        break;
      }
    }

    if (release) {
      if (slot == pressed_count_) {
        // The key may have overflowed the six HID slots and therefore needs
        // Sunshine's existing fallback release path.
        return key_update_result_t::unsupported;
      }
      for (auto index = slot; index + 1 < pressed_count_; ++index) {
        pressed_usages_[index] = pressed_usages_[index + 1];
        report_[2U + index] = pressed_usages_[index];
      }
      --pressed_count_;
      pressed_usages_[pressed_count_] = 0;
      report_[2U + pressed_count_] = 0;
    } else {
      if (slot != pressed_count_) {
        return key_update_result_t::handled;
      }
      if (pressed_count_ >= pressed_usages_.size()) {
        overflow_usages_.set(*usage);
        return key_update_result_t::unsupported;
      }
      pressed_usages_[pressed_count_] = *usage;
      report_[2U + pressed_count_] = *usage;
      ++pressed_count_;
    }
    return key_update_result_t::handled;
  }

  void keyboard_state_t::clear() {
    report_.fill(0);
    pressed_usages_.fill(0);
    overflow_usages_.reset();
    pressed_modifiers_.reset();
    modifier_counts_.fill(0);
    pressed_count_ = 0;
  }

  const keyboard_report_t &keyboard_state_t::report() const {
    return report_;
  }

  bool mouse_state_t::update_button(const int button, const bool release) {
    unsigned bit;
    switch (button) {
      case BUTTON_LEFT:
        bit = 0U;
        break;
      case BUTTON_RIGHT:
        bit = 1U;
        break;
      case BUTTON_MIDDLE:
        bit = 2U;
        break;
      case BUTTON_X1:
        bit = 3U;
        break;
      case BUTTON_X2:
        bit = 4U;
        break;
      default:
        return false;
    }

    const auto mask = static_cast<std::uint8_t>(1U << bit);
    if (release) {
      buttons_ &= static_cast<std::uint8_t>(~mask);
    } else {
      buttons_ |= mask;
    }
    return true;
  }

  std::int64_t mouse_state_t::take_vertical_detents(const int distance) {
    const auto total = vertical_scroll_remainder_ + distance;
    const auto detents = total / scroll_units_per_detent;
    vertical_scroll_remainder_ = total % scroll_units_per_detent;
    return detents;
  }

  std::int64_t mouse_state_t::take_horizontal_detents(const int distance) {
    const auto total = horizontal_scroll_remainder_ + distance;
    const auto detents = total / scroll_units_per_detent;
    horizontal_scroll_remainder_ = total % scroll_units_per_detent;
    return detents;
  }

  void mouse_state_t::clear() {
    buttons_ = 0;
    vertical_scroll_remainder_ = 0;
    horizontal_scroll_remainder_ = 0;
  }

  mouse_report_t mouse_state_t::report(
    const std::int16_t x,
    const std::int16_t y,
    const std::int16_t wheel,
    const std::int16_t pan
  ) const {
    mouse_report_t report {};
    report[0] = buttons_;
    store_i16(report, 1, x);
    store_i16(report, 3, y);
    store_i16(report, 5, wheel);
    store_i16(report, 7, pan);
    return report;
  }

  std::uint8_t mouse_state_t::buttons() const {
    return buttons_;
  }

  /**
   * @brief Dynamically loaded WinUHid API and active device state.
   */
  struct input_t::impl_t {
    using get_driver_interface_version_t = DWORD (*)();  ///< WinUHid driver probe function.
    using create_device_t = PWINUHID_DEVICE (*)(PCWINUHID_DEVICE_CONFIG);  ///< WinUHid device creation function.
    using submit_input_report_t = BOOL (*)(PWINUHID_DEVICE, LPCVOID, DWORD);  ///< WinUHid input submission function.
    using start_device_t = BOOL (*)(PWINUHID_DEVICE, PWINUHID_EVENT_CALLBACK, PVOID);  ///< WinUHid device start function.
    using destroy_device_t = VOID (*)(PWINUHID_DEVICE);  ///< WinUHid device destruction function.

    HMODULE library = nullptr;  ///< Loaded WinUHid.dll module.
    get_driver_interface_version_t get_driver_interface_version = nullptr;  ///< Driver probe entry point.
    create_device_t create_device = nullptr;  ///< Device creation entry point.
    submit_input_report_t submit_input_report = nullptr;  ///< Input submission entry point.
    start_device_t start_device = nullptr;  ///< Device start entry point.
    destroy_device_t destroy_device = nullptr;  ///< Device destruction entry point.
    PWINUHID_DEVICE keyboard = nullptr;  ///< WinUHid keyboard device.
    PWINUHID_DEVICE mouse = nullptr;  ///< WinUHid mouse device.
    keyboard_state_t keyboard_state;  ///< Complete keyboard state.
    mouse_state_t mouse_state;  ///< Complete mouse button and wheel state.
    bool keyboard_error_logged = false;  ///< Suppress repeated keyboard submission warnings.
    bool mouse_error_logged = false;  ///< Suppress repeated mouse submission warnings.

    /**
     * @brief Resolve a WinUHid entry point.
     *
     * @tparam Function Function pointer type.
     * @param name Export name.
     * @return Resolved function or null.
     */
    template<typename Function>
    Function load_function(const char *name) const {
      const auto address = GetProcAddress(library, name);
      static_assert(sizeof(Function) == sizeof(FARPROC), "Win32 function pointers must have the same size");
      return std::bit_cast<Function>(address);
    }

    /**
     * @brief Load WinUHid.dll from the Sunshine directory or System32.
     *
     * @return True when every required entry point is available.
     */
    bool load_api() {
      std::array<wchar_t, 32768> executable_path {};
      const auto length = GetModuleFileNameW(nullptr, executable_path.data(), static_cast<DWORD>(executable_path.size()));
      if (length > 0 && length < executable_path.size()) {
        auto library_path = std::filesystem::path {std::wstring_view {executable_path.data(), length}}.parent_path() / L"WinUHid.dll";
        library = LoadLibraryExW(
          library_path.c_str(),
          nullptr,
          LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
        );
      }
      if (!library) {
        library = LoadLibraryExW(L"WinUHid.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      }
      if (!library) {
        BOOST_LOG(info) << "WinUHid user-mode library is not available: "sv << win32_error(GetLastError());
        return false;
      }

      get_driver_interface_version = load_function<get_driver_interface_version_t>("WinUHidGetDriverInterfaceVersion");
      create_device = load_function<create_device_t>("WinUHidCreateDevice");
      submit_input_report = load_function<submit_input_report_t>("WinUHidSubmitInputReport");
      start_device = load_function<start_device_t>("WinUHidStartDevice");
      destroy_device = load_function<destroy_device_t>("WinUHidDestroyDevice");
      if (!get_driver_interface_version || !create_device || !submit_input_report || !start_device || !destroy_device) {
        BOOST_LOG(warning) << "WinUHid.dll is missing one or more required API exports"sv;
        close();
        return false;
      }
      return true;
    }

    /**
     * @brief Submit the current complete keyboard report.
     *
     * @return True on success.
     */
    bool emit_keyboard() {
      const auto &report = keyboard_state.report();
      if (submit_input_report(keyboard, report.data(), static_cast<DWORD>(report.size()))) {
        if (std::exchange(keyboard_error_logged, false)) {
          BOOST_LOG(info) << "WinUHid keyboard report submission recovered"sv;
        }
        return true;
      }
      if (!std::exchange(keyboard_error_logged, true)) {
        BOOST_LOG(warning) << "WinUHid keyboard report submission failed: "sv << win32_error(GetLastError());
      }
      return false;
    }

    /**
     * @brief Submit one complete mouse report.
     *
     * @param report Packed mouse report.
     * @return True on success.
     */
    bool emit_mouse(const mouse_report_t &report) {
      if (submit_input_report(mouse, report.data(), static_cast<DWORD>(report.size()))) {
        if (std::exchange(mouse_error_logged, false)) {
          BOOST_LOG(info) << "WinUHid mouse report submission recovered"sv;
        }
        return true;
      }
      if (!std::exchange(mouse_error_logged, true)) {
        BOOST_LOG(warning) << "WinUHid mouse report submission failed: "sv << win32_error(GetLastError());
      }
      return false;
    }

    /**
     * @brief Release devices and unload WinUHid.dll.
     */
    void close() {
      if (destroy_device) {
        if (mouse) {
          destroy_device(std::exchange(mouse, nullptr));
        }
        if (keyboard) {
          destroy_device(std::exchange(keyboard, nullptr));
        }
      }
      if (library) {
        FreeLibrary(std::exchange(library, nullptr));
      }
      get_driver_interface_version = nullptr;
      create_device = nullptr;
      submit_input_report = nullptr;
      start_device = nullptr;
      destroy_device = nullptr;
      keyboard_state.clear();
      mouse_state.clear();
      keyboard_error_logged = false;
      mouse_error_logged = false;
    }
  };

  input_t::input_t():
      impl_ {std::make_unique<impl_t>()} {}

  input_t::~input_t() {
    shutdown();
  }

  input_t::input_t(input_t &&) noexcept = default;

  input_t &input_t::operator=(input_t &&other) noexcept {
    if (this != &other) {
      shutdown();
      impl_ = std::move(other.impl_);
    }
    return *this;
  }

  bool input_t::init() {
    shutdown();
    if (!impl_) {
      impl_ = std::make_unique<impl_t>();
    }
    if (!impl_->load_api()) {
      return false;
    }

    const auto interface_version = impl_->get_driver_interface_version();
    if (interface_version == 0) {
      const auto error = GetLastError();
      BOOST_LOG(warning) << "WinUHid driver is not available: interface version query returned 0"sv;
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "WinUHid driver probe error: "sv << win32_error(error);
      }
      impl_->close();
      return false;
    }
    BOOST_LOG(info) << "WinUHid driver detected (interface version "sv << interface_version << ')';

    const auto keyboard_descriptor_bytes = keyboard_report_descriptor();
    WINUHID_DEVICE_CONFIG keyboard_config {};
    keyboard_config.SupportedEvents = WINUHID_EVENT_NONE;
    keyboard_config.VendorID = sunshine_vendor_id;
    keyboard_config.ProductID = keyboard_product_id;
    keyboard_config.VersionNumber = device_version;
    keyboard_config.ReportDescriptorLength = static_cast<USHORT>(keyboard_descriptor_bytes.size());
    keyboard_config.ReportDescriptor = keyboard_descriptor_bytes.data();
    keyboard_config.InstanceID = L"SunshineWinUHidKeyboard";
    impl_->keyboard = impl_->create_device(&keyboard_config);
    if (!impl_->keyboard || !impl_->start_device(impl_->keyboard, nullptr, nullptr)) {
      BOOST_LOG(warning) << "WinUHid keyboard initialization failed: "sv << win32_error(GetLastError());
      impl_->close();
      return false;
    }
    BOOST_LOG(info) << "WinUHid virtual keyboard created"sv;

    const auto mouse_descriptor_bytes = mouse_report_descriptor();
    WINUHID_DEVICE_CONFIG mouse_config {};
    mouse_config.SupportedEvents = WINUHID_EVENT_NONE;
    mouse_config.VendorID = sunshine_vendor_id;
    mouse_config.ProductID = mouse_product_id;
    mouse_config.VersionNumber = device_version;
    mouse_config.ReportDescriptorLength = static_cast<USHORT>(mouse_descriptor_bytes.size());
    mouse_config.ReportDescriptor = mouse_descriptor_bytes.data();
    mouse_config.InstanceID = L"SunshineWinUHidMouse";
    impl_->mouse = impl_->create_device(&mouse_config);
    if (!impl_->mouse || !impl_->start_device(impl_->mouse, nullptr, nullptr)) {
      BOOST_LOG(warning) << "WinUHid mouse initialization failed: "sv << win32_error(GetLastError());
      impl_->close();
      return false;
    }
    BOOST_LOG(info) << "WinUHid virtual relative mouse created"sv;

    if (!impl_->emit_keyboard() || !impl_->emit_mouse(impl_->mouse_state.report(0, 0, 0, 0))) {
      BOOST_LOG(warning) << "WinUHid initial input report submission failed; disabling the backend"sv;
      impl_->close();
      return false;
    }
    return true;
  }

  void input_t::shutdown() {
    if (!impl_) {
      return;
    }
    release_all();
    impl_->close();
  }

  bool input_t::available() const {
    return impl_ && impl_->keyboard && impl_->mouse;
  }

  bool input_t::keyboard_update(const std::uint16_t key_code, const bool release, const std::uint8_t flags, const bool extended) {
    if (!available()) {
      return false;
    }
    if (impl_->keyboard_state.update(key_code, release, flags, extended) == key_update_result_t::unsupported) {
      return false;
    }
    impl_->emit_keyboard();
    return true;
  }

  void input_t::move_mouse(int delta_x, int delta_y) {
    if (!available()) {
      return;
    }
    while (delta_x != 0 || delta_y != 0) {
      const auto x = report_i16(delta_x);
      const auto y = report_i16(delta_y);
      if (!impl_->emit_mouse(impl_->mouse_state.report(x, y, 0, 0))) {
        return;
      }
      delta_x -= x;
      delta_y -= y;
    }
  }

  void input_t::button_mouse(const int button, const bool release) {
    if (!available() || !impl_->mouse_state.update_button(button, release)) {
      return;
    }
    impl_->emit_mouse(impl_->mouse_state.report(0, 0, 0, 0));
  }

  void input_t::scroll(const int distance) {
    if (!available()) {
      return;
    }
    auto detents = impl_->mouse_state.take_vertical_detents(distance);
    while (detents != 0) {
      const auto wheel = report_i16(detents);
      if (!impl_->emit_mouse(impl_->mouse_state.report(0, 0, wheel, 0))) {
        return;
      }
      detents -= wheel;
    }
  }

  void input_t::hscroll(const int distance) {
    if (!available()) {
      return;
    }
    auto detents = impl_->mouse_state.take_horizontal_detents(distance);
    while (detents != 0) {
      const auto pan = report_i16(detents);
      if (!impl_->emit_mouse(impl_->mouse_state.report(0, 0, 0, pan))) {
        return;
      }
      detents -= pan;
    }
  }

  void input_t::release_all() {
    if (!available()) {
      return;
    }
    impl_->keyboard_state.clear();
    impl_->mouse_state.clear();
    impl_->emit_keyboard();
    impl_->emit_mouse(impl_->mouse_state.report(0, 0, 0, 0));
  }
}  // namespace platf::winuhid
