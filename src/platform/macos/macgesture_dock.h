/**
 * @file src/platform/macos/macgesture_dock.h
 * @brief HID event that macOS 27 requires on Dock swipes, built locally from numeric gesture values.
 *
 * Native HID objects, senders, and buffers are never accepted from the network.
 */
#pragma once

// standard includes
#include <cmath>
#include <cstdint>

// platform includes
#include <dlfcn.h>
#include <mach/mach_time.h>

// local includes
#include "macgesture_filter.h"

namespace mac_gesture::dock_hid {
  /**
   * @brief Private macOS functions, looked up at run time so Sunshine still starts when one is missing.
   */
  struct bridge {
    void *kit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LOCAL | RTLD_LAZY);  ///< IOKit handle.
    void *sky = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LOCAL | RTLD_LAZY);  ///< SkyLight handle.
    using hid = CFTypeRef;  ///< Opaque HID event.

    /**
     * @brief Look up a function.
     *
     * @tparam T Function pointer type.
     * @param library Library handle, or null if the library could not be opened.
     * @param name Symbol name.
     * @return Function, or null if it is not available.
     */
    template<typename T>
    static T resolve(void *library, const char *name) {
      return library ? reinterpret_cast<T>(dlsym(library, name)) : nullptr;
    }

    static constexpr unsigned swipe = 23u;  ///< HID type of a Dock swipe.
    static constexpr unsigned velocity = 9u;  ///< HID type of a velocity event.
    hid (*create)(CFAllocatorRef, unsigned, uint64_t, unsigned) = resolve<decltype(create)>(kit, "IOHIDEventCreate");  ///< Create a HID event.
    void (*integer)(hid, unsigned, CFIndex) = resolve<decltype(integer)>(kit, "IOHIDEventSetIntegerValue");  ///< Set an integer field.
    void (*real)(hid, unsigned, double) = resolve<decltype(real)>(kit, "IOHIDEventSetDoubleValue");  ///< Set a floating-point field.
    void (*append)(hid, hid, unsigned) = resolve<decltype(append)>(kit, "IOHIDEventAppendEvent");  ///< Attach a child event.
    void (*attach)(CGEventRef, hid) = resolve<decltype(attach)>(sky, "SLEventSetIOHIDEvent");  ///< Attach a HID event to a Quartz event.
    hid (*copy)(CGEventRef) = resolve<decltype(copy)>(sky, "SLEventCopyIOHIDEvent");  ///< Copy the HID event attached to a Quartz event.
    unsigned (*kind)(hid) = resolve<decltype(kind)>(kit, "IOHIDEventGetType");  ///< Get the HID event type.
    uint16_t (*get_phase)(hid) = resolve<decltype(get_phase)>(kit, "IOHIDEventGetPhase");  ///< Get the HID event phase.

    /**
     * @brief Check whether every function was found.
     *
     * @return True if Dock swipes can be built.
     */
    bool available() const {
      return create && integer && real && append && attach && copy && kind && get_phase;
    }
  };

  /**
   * @brief Get the private functions, looking them up on first use.
   *
   * @return Shared function table.
   */
  inline const bridge &api() {
    static const bridge b;
    return b;
  }

  /**
   * @brief Give a Dock swipe a HID event that matches its current phase. Other events are left unchanged.
   *
   * @param event Event to prepare. A remembered copy still has the HID event of its previous phase.
   * @return True if the event can be sent.
   */
  inline bool prepare(CGEventRef event) {
    if (CGEventGetType(event) != dock || CGEventGetIntegerValueField(event, subtype_field) != bridge::swipe) {
      return true;
    }
    const auto &b = api();
    if (!b.available()) {
      return false;
    }
    const auto get = [event](int id) {
      return CGEventGetDoubleValueField(event, static_cast<CGEventField>(id));
    };
    const auto phase = CGEventGetIntegerValueField(event, phase_field);
    const auto motion = CGEventGetIntegerValueField(event, static_cast<CGEventField>(123));
    const auto mask = CGEventGetIntegerValueField(event, static_cast<CGEventField>(115));
    const double progress = get(124), x = get(125), y = get(126);
    const double vx = phase == 8 ? 0 : get(129), vy = phase == 8 ? 0 : get(130);
    // The OS stores these as signed 16.16 values. Never allow an out-of-range conversion.
    if (motion < 0 || motion > 15 || mask < 0 || mask > UINT32_MAX || (phase != 0 && phase != 1 && phase != 2 && phase != 4 && phase != 8 && phase != 128)) {
      return false;
    }
    for (const double v : {progress, x, y, vx, vy}) {
      if (!std::isfinite(v) || std::abs(v) > 32767) {
        return false;
      }
    }
    const auto now = mach_absolute_time();
    auto h = b.create(nullptr, bridge::swipe, now, static_cast<unsigned>(phase) << 24);
    if (!h) {
      return false;
    }
    constexpr auto base = bridge::swipe << 16;
    b.integer(h, base, mask);
    b.integer(h, base | 1, motion);
    b.integer(h, base | 5, 3);  // Primary Dock gesture.
    b.real(h, base | 2, progress);
    b.real(h, base | 3, x);
    b.real(h, base | 4, y);
    if (vx != 0 || vy != 0 || phase == 4) {
      auto speed = b.create(nullptr, bridge::velocity, now, 0);
      if (!speed) {
        CFRelease(h);
        return false;
      }
      b.real(speed, bridge::velocity << 16, vx);
      b.real(speed, (bridge::velocity << 16) | 1, vy);
      b.append(h, speed, 0);
      CFRelease(speed);
    }
    b.attach(event, h);
    CFRelease(h);
    auto check = b.copy(event);
    if (!check) {
      return false;
    }
    const bool ok = b.kind(check) == bridge::swipe && b.get_phase(check) == phase;
    CFRelease(check);
    return ok;
  }
}  // namespace mac_gesture::dock_hid
