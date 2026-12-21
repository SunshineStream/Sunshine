/**
 * @file src/platform/linux/rtkit.h
 * @brief Scheduling limits for Linux RealtimeKit requests.
 */
#pragma once

// standard includes
#include <functional>

// platform includes
#include <gio/gio.h>

namespace platf::rtkit {
  /**
   * @brief System operations used when applying a thread priority.
   */
  struct priority_ops_t {
    /// Invoke a method on RealtimeKit, consuming its floating arguments. Empty without a system bus.
    std::function<GVariant *(const char *, const char *, GVariant *, const GVariantType *, int, GError **)> call;
    std::function<int(int)> set_nice;  ///< Set this thread's nice level with setpriority semantics.
    std::function<int()> get_nice;  ///< Read this thread's nice level with getpriority semantics.
  };

  /**
   * @brief Request the full boost first and only fall back to a smaller boost after access denial.
   * @param tid Kernel thread ID for RealtimeKit.
   * @param requested Nice level requested by Sunshine.
   * @param ops System bus and scheduler operations for the calling thread.
   * @return Zero on success, otherwise the original setpriority error number.
   */
  int set_priority(guint64 tid, gint32 requested, const priority_ops_t &ops);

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
