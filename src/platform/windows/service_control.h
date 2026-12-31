/**
 * @file src/platform/windows/service_control.h
 * @brief Windows service calls used by the Start menu shortcut.
 */
#pragma once

// lib includes
#include <Windows.h>

// local includes
#include "src/entry_handler.h"

namespace service_ctrl {
  /**
   * @brief Bind service operations per launch so tests can simulate failures without changing host services.
   */
  struct service_api_t {
    decltype(&OpenSCManagerA) open_manager = &OpenSCManagerA;  ///< Connect to the service manager.
    decltype(&OpenServiceA) open_service = &OpenServiceA;  ///< Open SunshineService.
    decltype(&CloseServiceHandle) close_handle = &CloseServiceHandle;  ///< Release either service handle.
    decltype(&QueryServiceStatus) query = &QueryServiceStatus;  ///< Read the current service state.
    decltype(&StartServiceA) start = &StartServiceA;  ///< Request service startup.
    decltype(&Sleep) wait = &Sleep;  ///< Delay between startup checks.

    /**
     * @brief Determine the shortcut action using the configured service calls.
     * @return The action for the current Windows service registration and state.
     */
    shortcut_action_e get_shortcut_action() const;

    /**
     * @brief Start SunshineService and poll until startup finishes or a query fails.
     * @return True when the service is running.
     */
    bool start_service() const;
  };
}  // namespace service_ctrl
