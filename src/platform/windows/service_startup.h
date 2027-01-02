/**
 * @file src/platform/windows/service_startup.h
 * @brief Decide which Windows service startup changes are safe after local confirmation.
 */
#pragma once

// standard includes
#include <expected>
#include <string_view>

// platform includes
#include <windows.h>

namespace service_ctrl {
  /**
   * @brief The start type and the independent delayed automatic start preference.
   */
  struct startup_config_t {
    DWORD type;  ///< Windows service start type.
    bool delayed;  ///< Applies only when the start type is automatic.

    /**
     * @brief Compare both settings, including a delayed preference while on manual start.
     * @param other Configuration to compare.
     * @return True when both settings match.
     */
    bool operator==(const startup_config_t &other) const = default;
  };

  /**
   * @brief Map a service query to the Web UI's read-only status.
   * @param config Current configuration or query failure.
   * @return Translation suffix. Never report a query failure as manual startup.
   */
  constexpr std::string_view startup_key(const std::expected<startup_config_t, DWORD> &config) {
    if (!config) {
      return config.error() == ERROR_SERVICE_DOES_NOT_EXIST ? "missing" : "unavailable";
    }
    switch (config->type) {
      case SERVICE_AUTO_START:
        return config->delayed ? "delayed" : "automatic";
      case SERVICE_DEMAND_START:
        return "manual";
      case SERVICE_DISABLED:
        return "disabled";
      default:
        return "unavailable";
    }
  }

  /**
   * @brief Describe the effective setting in the local confirmation dialog.
   * @param config Automatic or manual startup configuration.
   * @return Display name for the setting.
   */
  constexpr const wchar_t *startup_label(startup_config_t config) {
    if (config.type == SERVICE_DEMAND_START) {
      return L"Manual";
    }
    return config.delayed ? L"Automatic (Delayed Start)" : L"Automatic";
  }

  /**
   * @brief Result of a local startup preference request.
   */
  enum class startup_result {
    cancelled,  ///< User declined the proposed change.
    unchanged,  ///< The service is already configured as requested.
    changed  ///< The service reported the requested startup type after the change.
  };

  /**
   * @brief Offer a change between automatic and manual start for SunshineService.
   *
   * A disabled service or unexpected start type requires explicit action in Windows Services.
   * Never stop or restart a running session. Do not infer an off setting from a failed query.
   *
   * @param service Access to the installed service using the interactive user's existing rights.
   * @param confirm Local confirmation callback taking the old and proposed configurations.
   * @return Decision or the Windows error from the operation that failed.
   */
  template<class Service, class Confirm>
  std::expected<startup_result, DWORD> edit_startup(Service &service, Confirm confirm) {
    const auto initial = service.read_startup();
    if (!initial) {
      return std::unexpected(initial.error());
    }
    if (initial->type == SERVICE_DISABLED) {
      return std::unexpected(ERROR_SERVICE_DISABLED);
    }
    if (initial->type != SERVICE_AUTO_START && initial->type != SERVICE_DEMAND_START) {
      return std::unexpected(ERROR_NOT_SUPPORTED);
    }
    const DWORD next_type = initial->type == SERVICE_AUTO_START ? SERVICE_DEMAND_START : SERVICE_AUTO_START;
    const startup_config_t target {next_type, initial->delayed};
    if (!confirm(*initial, target)) {
      return startup_result::cancelled;
    }

    // A Windows Services dialog or an installer may have changed the type while the prompt was open.
    const auto current = service.read_startup();
    if (!current) {
      return std::unexpected(current.error());
    }
    if (*current == target) {
      return startup_result::unchanged;
    }
    if (*current != *initial) {
      return std::unexpected(ERROR_RETRY);
    }

    if (const auto change = service.set_start_type(target.type); !change) {
      return std::unexpected(change.error());
    }
    const auto after = service.read_startup();
    if (!after) {
      return std::unexpected(after.error());
    }
    if (*after != target) {
      return std::unexpected(ERROR_RETRY);
    }
    return startup_result::changed;
  }
}  // namespace service_ctrl
