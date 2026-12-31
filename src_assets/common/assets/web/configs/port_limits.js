/**
 * @file port_limits.js
 * @brief Port limits shared by the Network preview and configuration saves.
 */

/** @brief Maximum number of video ports supported by Sunshine. */
export const maxVideoStreams = 8

/**
 * @brief Check the configured video port count before saving or allocating preview rows.
 * @param {number} count Requested number of ports.
 * @returns {boolean} Whether the value is a supported stream count.
 */
export function validMonitorCount(count) {
  return Number.isInteger(count) && count >= 1 && count <= maxVideoStreams
}

/**
 * @brief Keep every service port within 1024–65535 for the selected layout.
 * @param {string} profile Port profile selected for the HTTP listener.
 * @param {number} monitorCount Total number of video ports including the first stream.
 * @return {{min: number, max: number}} Inclusive bounds for the Port setting.
 */
export function portLimits(profile, monitorCount = 1) {
  return profile === 'compact'
    ? { min: 1028 + monitorCount, max: 65534 }
    : { min: 1029, max: 65514 }
}
