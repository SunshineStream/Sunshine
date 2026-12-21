/**
 * @file src/platform/linux/rtkit.h
 * @brief Scheduling limits for Linux RealtimeKit requests.
 */
#pragma once

// platform includes
#include <gio/gio.h>

namespace platf::rtkit {
  /**
   * @brief Try a smaller priority boost when RealtimeKit denied the requested nice level.
   *
   * @param requested Original negative nice level.
   * @param failure Error from the original MakeThreadHighPriority call.
   * @param read_minimum Read the MinNiceLevel property as an owned D-Bus (v) reply, or null on failure.
   * @param apply Request the permitted nice level and return whether it succeeded.
   * @return True if RealtimeKit granted a smaller boost.
   */
  inline bool retry_high_priority(gint32 requested, const GError *failure, const auto &read_minimum, const auto &apply) {
    if (requested >= 0 || !g_error_matches(failure, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED)) {
      return false;
    }

    g_autoptr(GVariant) reply = read_minimum();
    if (!reply) {
      return false;
    }

    g_autoptr(GVariant) value = nullptr;
    g_variant_get(reply, "(v)", &value);
    if (!g_variant_is_of_type(value, G_VARIANT_TYPE_INT32)) {
      return false;
    }

    // A more negative nice value means higher priority. Never repeat a denied request or lower priority.
    const auto minimum = g_variant_get_int32(value);
    return minimum > requested && minimum < 0 && apply(minimum);
  }
}  // namespace platf::rtkit
