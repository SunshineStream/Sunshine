/**
 * @file src/platform/windows/nvprefs/profile_lifetime.h
 * @brief Scope global NVIDIA presentation changes to Sunshine or to active streams.
 */
#pragma once

// local includes
#include "src/config.h"

namespace nvprefs {
  /**
   * @brief Points at which Sunshine manages the NVIDIA driver profiles.
   */
  enum class profile_event_e {
    startup,  ///< Sunshine starts, possibly after an unclean exit.
    stream_start,  ///< The first client connects.
    stream_stop,  ///< The last client disconnects.
    shutdown,  ///< Sunshine exits.
  };

  /**
   * @brief Apply or undo NVIDIA profile changes without keeping the driver loaded between events.
   *
   * @param prefs NVIDIA preferences interface that owns the undo file.
   * @param mode Configured lifetime of the global DXGI override.
   * @param event Current application or streaming transition.
   */
  void update_profiles(auto &prefs, config::nv::dxgi_mode_e mode, profile_event_e event) {
    using enum profile_event_e;
    using enum config::nv::dxgi_mode_e;

    if (event == stream_stop && mode != streaming) {
      return;
    }
    if (event == shutdown || event == stream_stop) {
      // Retain the undo file if restoration fails so shutdown or the next startup can retry.
      if (prefs.owning_undo_file() && prefs.load()) {
        prefs.restore_global_profile();
        prefs.unload();
      }
      return;
    }

    if (!prefs.load()) {
      return;
    }
    if (!prefs.owning_undo_file()) {
      prefs.restore_from_and_delete_undo_file_if_exists();
    }
    prefs.modify_application_profile();
    if (mode == enabled || (mode == streaming && event == stream_start)) {
      prefs.modify_global_profile();
    }
    prefs.unload();
  }
}  // namespace nvprefs
