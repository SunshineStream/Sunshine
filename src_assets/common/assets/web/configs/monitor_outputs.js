/**
 * @file src_assets/common/assets/web/configs/monitor_outputs.js
 * @brief Read and validate ordered display bindings without dropping offline slots.
 */
import { maxVideoStreams, validMonitorCount } from './port_limits'

/**
 * @brief Decode the config file's JSON array and retain invalid input for explicit correction.
 * @param {string|string[]} raw Additional display IDs as returned by the configuration API.
 * @returns {string[]|string} Array of IDs or the original invalid setting.
 */
export function parseMonitorOutputs(raw) {
  try {
    const ids = typeof raw === 'string' ? JSON.parse(raw) : raw
    if (Array.isArray(ids) && ids.length < maxVideoStreams && ids.every(id => typeof id === 'string')) {
      return ids
    }
  } catch {
    // Leave the original setting visible so a save cannot silently discard it.
  }
  return typeof raw === 'string' ? raw : JSON.stringify(raw)
}

/**
 * @brief Find the first duplicate among enabled display slots, including the default output.
 * @param {object} config Current settings.
 * @returns {number} Zero for a malformed list, the conflicting monitor index, or -1 for valid bindings.
 */
export function invalidMonitorIndex(config) {
  const { monitor_count: count, monitor_outputs: ids = [] } = config
  if (!Array.isArray(ids)) return 0
  if (!validMonitorCount(count)) return -1
  const seen = new Set([config.output_name])
  for (let index = 1; index < count; ++index) {
    const id = ids[index - 1]
    if (!id) continue
    if (seen.has(id)) return index
    seen.add(id)
  }
  return -1
}
