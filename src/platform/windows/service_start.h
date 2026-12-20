/**
 * @file src/platform/windows/service_start.h
 * @brief Timing of the Windows service's first attempt to launch Sunshine.
 */
#pragma once

// platform includes
#include <Windows.h>

namespace service_start {
  constexpr DWORD retry_delay_ms = 3000;  ///< Normal wait for an active console session or a relaunched host.

  /**
   * @brief Allow extra time for the graphics driver to initialize during Windows startup.
   * @param reason Start reason flags reported by the Service Control Manager.
   * @param seconds Requested first launch delay in seconds, or zero for the default.
   * @return Milliseconds to wait before the first launch attempt.
   */
  constexpr DWORD initial_delay_ms(DWORD reason, DWORD seconds) {
    constexpr DWORD automatic = SERVICE_START_REASON_AUTO | SERVICE_START_REASON_DELAYEDAUTO;
    const bool automatic_start = (reason & automatic) != 0 && (reason & ~automatic) == 0;
    if (!automatic_start || seconds <= retry_delay_ms / 1000 || seconds > 300) {
      return retry_delay_ms;
    }

    return seconds * 1000;
  }
}  // namespace service_start
