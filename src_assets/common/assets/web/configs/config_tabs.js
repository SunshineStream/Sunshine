import schema from './config_tabs.json'

/** Project the shared native and Web UI schema into the editor's tab model. */
export const definitions = Object.assign({}, ...schema.map(tab => tab.options))

/** Bind the same numeric constraints used when the host validates a save. */
export function numberInput(key) {
  const { min, max, default: placeholder } = definitions[key]
  return { min, max, placeholder }
}

export default schema.map(tab => ({
  ...tab,
  options: Object.fromEntries(Object.entries(tab.options).map(([key, definition]) => [key, definition.default])),
}))
