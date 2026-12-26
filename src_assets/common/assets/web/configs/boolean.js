/**
 * @file boolean.js
 * @brief Boolean settings shared by the configuration controls and the home page.
 */

/** @brief Accepted enabled and disabled pairs, preserving the type used by the setting. */
const booleanPairs = [
  [true, false],
  [1, 0],
  ['true', 'false'],
  ['1', '0'],
  ['enabled', 'disabled'],
  ['enable', 'disable'],
  ['yes', 'no'],
  ['on', 'off'],
]

/**
 * @brief Read a boolean setting and retain its representation for checkbox updates.
 *
 * @param {boolean|number|string} value Configuration value to interpret.
 * @return {object|null} Enabled state and matching value pair, or null for an unrecognized setting.
 */
export function parseBooleanSetting(value) {
  const normalized = typeof value === 'string' ? value.trim().toLowerCase() : value
  const pair = booleanPairs.find(values => values.includes(normalized))
  return pair ? { enabled: normalized === pair[0], values: pair } : null
}
