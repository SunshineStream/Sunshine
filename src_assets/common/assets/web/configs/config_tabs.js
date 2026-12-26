import schema from './config_tabs.json'

/** Project the shared native and Web UI schema into the editor's tab model. */
export const definitions = Object.assign({}, ...schema.map(tab => tab.options))

/** An optional limit accepts zero when disabled and its normal range when active. */
export function numberInput(key, value) {
  const { min, max, allow_zero: allowZero, default: placeholder } = definitions[key]
  return { min: allowZero && Number(value) === 0 ? 0 : min, max, placeholder }
}

export default schema.map(tab => ({
  ...tab,
  options: Object.fromEntries(Object.entries(tab.options).map(([key, definition]) => [key, definition.default])),
}))
