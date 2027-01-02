/**
 * @file src/platform/windows/service_startup.h
 * @brief Decide which Windows service startup changes are safe after local confirmation.
 */
#pragma once

// standard includes
#include <expected>
#include <format>
#include <functional>
#include <string>
#include <string_view>

// platform includes
#include <Windows.h>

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

  /**
   * @brief Local Windows interactions used by the service startup dialog.
   */
  struct startup_ui_t {
    std::function<int(const wchar_t *, UINT)> message;  ///< Show a message and return the selected button.
    std::function<bool()> can_elevate;  ///< Check the active console and administrator status.
    std::function<bool()> elevate;  ///< Ask Windows to open the helper with administrator rights.
  };

  /**
   * @brief Explain why startup could not be changed or verified.
   * @param code Error from service access or verification.
   * @return Local guidance without suggesting a successful change.
   */
  inline std::wstring startup_error(DWORD code) {
    switch (code) {
      case ERROR_SERVICE_DOES_NOT_EXIST:
        return L"Start with Windows requires an installed copy of Sunshine Service.";
      case ERROR_SERVICE_DISABLED:
        return L"Sunshine Service is disabled. Open services.msc to change its startup type.";
      case ERROR_ELEVATION_REQUIRED:
      case ERROR_ACCESS_DENIED:
        return L"Windows denied access. An administrator can change the startup type of Sunshine Service in services.msc.";
      default:
        return std::format(L"Could not verify the startup setting (Windows error {}). Open Sunshine Service in services.msc to check it.", code);
    }
  }

  /**
   * @brief Offer another confirmation as administrator only when the write handle was denied.
   * @param ui Interactive desktop operations.
   * @return True if the user declined or Windows handled the elevation request.
   */
  inline bool offer_admin_dialog(const startup_ui_t &ui) {
    if (!ui.can_elevate()) {
      return false;
    }
    if (ui.message(L"Windows requires administrator permission to change startup. Open the Sunshine startup dialog as administrator?", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
      return true;
    }
    return ui.elevate();
  }

  /**
   * @brief Confirm the proposed setting and report only a verified change to the signed-in user.
   * @param reader Service access for the current user.
   * @param ui Local message and elevation operations.
   * @return Zero on success or cancellation and one on failure.
   */
  template<class Service>
  int run_startup_dialog(Service &reader, const startup_ui_t &ui) {
    const auto result = edit_startup(reader, [&ui](startup_config_t current, startup_config_t target) {
      const auto prompt = std::format(
        L"Change Sunshine Service from {} to {}?\n\nThis affects all users at the next boot. Your current session will keep running.",
        startup_label(current),
        startup_label(target)
      );
      return ui.message(prompt.c_str(), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
    });
    if (!result) {
      if (result.error() == ERROR_ELEVATION_REQUIRED && offer_admin_dialog(ui)) {
        return 0;
      }
      ui.message(startup_error(result.error()).c_str(), MB_OK | MB_ICONWARNING);
      return 1;
    }
    if (*result != startup_result::cancelled) {
      ui.message(L"The selected startup setting is in effect for the next boot.", MB_OK | MB_ICONINFORMATION);
    }
    return 0;
  }
}  // namespace service_ctrl
