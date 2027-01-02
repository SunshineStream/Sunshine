/**
 * @file src/platform/linux/portal_input.cpp
 * @brief Send input through the same RemoteDesktop session that provides video.
 */

// standard includes
#include <algorithm>
#include <array>
#include <mutex>
#include <optional>

// platform includes
#include <linux/input-event-codes.h>

// local includes
#include "portal_input.h"
#include "src/platform/common.h"

namespace portal::input {
  namespace {
    /**
     * @brief Selected capture target. The capture thread detaches it before releasing the proxy.
     */
    struct target_t {
      GDBusProxy *proxy;  ///< Borrowed RemoteDesktop proxy.
      std::string handle;  ///< Session object path.
      std::uint32_t devices;  ///< Actual grants from Start.
      std::uint32_t node;  ///< Selected PipeWire stream.
      std::array<int, 2> remainder {};  ///< Partial wheel steps per axis.

      /**
       * @brief Queue an event without waiting for a reply while the session is locked.
       * @param method RemoteDesktop notification method.
       * @param args Floating reference to the method arguments.
       */
      void notify(const char *method, GVariant *args) const {
        g_dbus_proxy_call(proxy, method, args, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
      }
    };

    /**
     * @brief Keep the active stream and the lock protecting its lifetime together.
     */
    struct routing_t {
      std::mutex mutex;  ///< Serializes event submission with replacement and teardown.
      std::optional<target_t> target;  ///< Empty until capture selects a stream.
    };

    /**
     * @brief Access the input route shared by capture and input workers.
     * @return Routing state for this Sunshine process.
     */
    routing_t &routing() {
      static routing_t state;
      return state;
    }

    /**
     * @brief Populate the contiguous ranges of Moonlight virtual key codes.
     * @param map Linux evdev codes indexed by virtual key.
     */
    constexpr void add_key_ranges(std::array<int, 256> &map) {
      constexpr std::array letters {KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z};
      constexpr std::array digits {KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9};
      constexpr std::array keypad {KEY_KP0, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9};
      constexpr std::array functions {KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12, KEY_F13, KEY_F14, KEY_F15, KEY_F16, KEY_F17, KEY_F18, KEY_F19, KEY_F20, KEY_F21, KEY_F22, KEY_F23, KEY_F24};
      std::ranges::copy(letters, map.begin() + 'A');
      std::ranges::copy(digits, map.begin() + '0');
      std::ranges::copy(keypad, map.begin() + 0x60);
      std::ranges::copy(functions, map.begin() + 0x70);
    }

    /**
     * @brief Build the mapping of Moonlight keys to physical Linux keys.
     * @return Lookup table with KEY_RESERVED for unmapped keys.
     */
    constexpr auto make_key_map() {
      std::array<int, 256> map {};
      add_key_ranges(map);
      map[0x08] = KEY_BACKSPACE;
      map[0x09] = KEY_TAB;
      map[0x0D] = KEY_ENTER;
      map[0x10] = KEY_LEFTSHIFT;
      map[0x11] = KEY_LEFTCTRL;
      map[0x12] = KEY_LEFTALT;
      map[0x13] = KEY_PAUSE;
      map[0x14] = KEY_CAPSLOCK;
      map[0x1B] = KEY_ESC;
      map[0x20] = KEY_SPACE;
      map[0x21] = KEY_PAGEUP;
      map[0x22] = KEY_PAGEDOWN;
      map[0x23] = KEY_END;
      map[0x24] = KEY_HOME;
      map[0x25] = KEY_LEFT;
      map[0x26] = KEY_UP;
      map[0x27] = KEY_RIGHT;
      map[0x28] = KEY_DOWN;
      map[0x2C] = KEY_SYSRQ;
      map[0x2D] = KEY_INSERT;
      map[0x2E] = KEY_DELETE;
      map[0x5B] = KEY_LEFTMETA;
      map[0x5C] = KEY_RIGHTMETA;
      map[0x5D] = KEY_COMPOSE;
      map[0x6A] = KEY_KPASTERISK;
      map[0x6B] = KEY_KPPLUS;
      map[0x6D] = KEY_KPMINUS;
      map[0x6E] = KEY_KPDOT;
      map[0x6F] = KEY_KPSLASH;
      map[0x90] = KEY_NUMLOCK;
      map[0x91] = KEY_SCROLLLOCK;
      map[0xA0] = KEY_LEFTSHIFT;
      map[0xA1] = KEY_RIGHTSHIFT;
      map[0xA2] = KEY_LEFTCTRL;
      map[0xA3] = KEY_RIGHTCTRL;
      map[0xA4] = KEY_LEFTALT;
      map[0xA5] = KEY_RIGHTALT;
      map[0xBA] = KEY_SEMICOLON;
      map[0xBB] = KEY_EQUAL;
      map[0xBC] = KEY_COMMA;
      map[0xBD] = KEY_MINUS;
      map[0xBE] = KEY_DOT;
      map[0xBF] = KEY_SLASH;
      map[0xC0] = KEY_GRAVE;
      map[0xC1] = KEY_RO;
      map[0xDB] = KEY_LEFTBRACE;
      map[0xDC] = KEY_BACKSLASH;
      map[0xDD] = KEY_RIGHTBRACE;
      map[0xDE] = KEY_APOSTROPHE;
      map[0xE2] = KEY_102ND;
      return map;
    }

    /**
     * @brief Translate Moonlight virtual keys into the evdev codes used by RemoteDesktop.
     * @param vk Virtual key code.
     * @param extended Distinguishes keypad Enter and right-hand modifiers.
     * @return Linux key code, or KEY_RESERVED for an unknown key.
     */
    int evdev_key(std::uint16_t vk, bool extended) {
      static constexpr auto keys = make_key_map();
      if (extended) {
        switch (vk) {
          case 0x0D:
            return KEY_KPENTER;
          case 0x11:
            return KEY_RIGHTCTRL;
          case 0x12:
            return KEY_RIGHTALT;
          default:
            break;
        }
      }
      return vk < keys.size() ? keys[vk] : KEY_RESERVED;
    }
  }  // namespace

  void attach(GDBusProxy *proxy, const std::string &handle, std::uint32_t devices, std::uint32_t node) {
    auto &[mutex, target] = routing();
    const std::scoped_lock lock {mutex};
    target.emplace(proxy, handle, devices, node);
  }

  void detach(const GDBusProxy *proxy) {
    auto &[mutex, target] = routing();
    const std::scoped_lock lock {mutex};
    if (target && target->proxy == proxy) {
      target.reset();
    }
  }

  void move(int dx, int dy) {
    auto &[mutex, target] = routing();
    const std::scoped_lock lock {mutex};
    if (target && (target->devices & pointer)) {
      target->notify("NotifyPointerMotion", g_variant_new("(oa{sv}dd)", target->handle.c_str(), nullptr, static_cast<double>(dx), static_cast<double>(dy)));
    }
  }

  void absolute(double x, double y) {
    auto &[mutex, target] = routing();
    const std::scoped_lock lock {mutex};
    if (target && (target->devices & pointer)) {
      target->notify("NotifyPointerMotionAbsolute", g_variant_new("(oa{sv}udd)", target->handle.c_str(), nullptr, target->node, x, y));
    }
  }

  void button(int button, bool release) {
    constexpr std::array buttons {0, BTN_LEFT, BTN_MIDDLE, BTN_RIGHT, BTN_SIDE, BTN_EXTRA};
    auto &[mutex, target] = routing();
    const std::scoped_lock lock {mutex};
    if (target && (target->devices & pointer) && button >= BUTTON_LEFT && button <= BUTTON_X2) {
      target->notify("NotifyPointerButton", g_variant_new("(oa{sv}iu)", target->handle.c_str(), nullptr, buttons[button], release ? 0u : 1u));
    }
  }

  void scroll(bool horizontal, int distance) {
    auto &[mutex, target] = routing();
    const std::scoped_lock lock {mutex};
    if (!target || !(target->devices & pointer)) {
      return;
    }
    const auto axis = horizontal ? 1u : 0u;
    auto &remainder = target->remainder[axis];
    const auto total = static_cast<std::int64_t>(remainder) + distance;
    const auto steps = static_cast<int>(total / 120);
    remainder = static_cast<int>(total % 120);
    if (steps != 0) {
      target->notify("NotifyPointerAxisDiscrete", g_variant_new("(oa{sv}ui)", target->handle.c_str(), nullptr, axis, horizontal ? steps : -steps));
    }
  }

  void key(std::uint16_t code, bool release, bool extended) {
    auto &[mutex, target] = routing();
    const std::scoped_lock lock {mutex};
    if (const auto evdev = evdev_key(code, extended); target && (target->devices & keyboard) && evdev != KEY_RESERVED) {
      target->notify("NotifyKeyboardKeycode", g_variant_new("(oa{sv}iu)", target->handle.c_str(), nullptr, evdev, release ? 0u : 1u));
    }
  }

  void text(const char *utf8, int size) {
    auto &[mutex, target] = routing();
    const std::scoped_lock lock {mutex};
    if (!target || !(target->devices & keyboard) || !utf8 || size <= 0 || !g_utf8_validate(utf8, size, nullptr)) {
      return;
    }
    for (auto *p = utf8; p < utf8 + size; p = g_utf8_next_char(p)) {
      const auto ch = g_utf8_get_char(p);
      // X11 uses Latin-1 directly and a tagged Unicode value for other printable characters.
      const auto sym = static_cast<int>(ch <= 0xff ? ch : (0x01000000u | ch));
      for (const auto state : {1u, 0u}) {
        target->notify("NotifyKeyboardKeysym", g_variant_new("(oa{sv}iu)", target->handle.c_str(), nullptr, sym, state));
      }
    }
  }
}  // namespace portal::input
