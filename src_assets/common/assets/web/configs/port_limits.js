/**
 * @file port_limits.js
 * @brief Port limits shared by the Network preview and configuration saves.
 */

/**
 * @brief Keep every service port within 1024–65535 for the selected layout.
 * @param {string} profile Port profile selected for the HTTP listener.
 * @return {{min: number, max: number}} Inclusive bounds for the Port setting.
 */
export function portLimits(profile) {
  return { min: 1029, max: profile === 'compact' ? 65534 : 65514 }
}
