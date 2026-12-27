/**
 * @file game_db.js
 * @brief Match launcher entries and search for covers using LizardByte's public GameDB.
 */

// Use the raw repository while the GameDB CNAME is being migrated.
const base = 'https://raw.githubusercontent.com/LizardByte/GameDB/gh-pages'

/**
 * @brief Read one public GameDB document without sending host credentials.
 * @param {string} path Relative GameDB path.
 * @param {AbortSignal} [signal] Shared deadline for a lookup.
 * @returns {Promise<object>} Parsed document.
 */
async function read(path, signal) {
  const response = await fetch(`${base}/${path}.json`, { credentials: 'omit', signal })
  if (!response.ok) throw new Error('GameDB unavailable')
  return response.json()
}

/**
 * @brief Build cover URLs only from a validated game ID and IGDB image slug.
 * @param {object} game GameDB game record.
 * @returns {object|null} Cover preview and upload data, if available.
 */
function coverFor(game) {
  const match = /\/([\w-]+)\.[a-z0-9]+$/i.exec(game?.cover?.url ?? '')
  if (!match || !Number.isSafeInteger(game.id) || game.id <= 0) return null
  const images = 'https://images.igdb.com/igdb/image/upload'
  return {
    name: game.name,
    key: `igdb_${game.id}`,
    url: `${images}/t_cover_big/${match[1]}.jpg`,
    saveUrl: `${images}/t_cover_big_2x/${match[1]}.png`,
  }
}

/**
 * @brief Look up candidate IDs in the title bucket. Only the manual finder accepts prefixes.
 * @param {string} name Launcher title or search text.
 * @param {boolean} exact Require a complete title match.
 * @param {AbortSignal} [signal] Shared deadline for a lookup.
 * @returns {Promise<number[]>} Matching game IDs.
 */
async function titleIds(name, exact, signal) {
  const bucket = name.slice(0, 2).toLowerCase().replaceAll(/[^a-z\d]/g, '') || '@'
  const entries = await read(`buckets/${bucket}`, signal)
  // Keep the manual finder's support for dots in place of spaces.
  const compareAs = value => exact ? normalized(value) : normalized(value).replaceAll(' ', '.')
  const query = compareAs(name)
  return Object.entries(entries)
    .filter(([, item]) => {
      const title = compareAs(item?.name)
      return exact ? title === query : title.startsWith(query)
    })
    .map(([id]) => Number(id))
    .filter(id => Number.isSafeInteger(id) && id > 0)
}

/**
 * @brief Compare titles without regard to case or repeated whitespace.
 * @param {string} title Game title.
 * @returns {string} Normalized title.
 */
function normalized(title) {
  return typeof title === 'string' ? title.trim().replaceAll(/\s+/g, ' ').toLowerCase() : ''
}

/**
 * @brief Find artwork for the manual cover picker.
 * @param {string} name Application name or title prefix.
 * @returns {Promise<object[]>} Available covers.
 */
export async function searchCovers(name) {
  if (!name?.trim()) return []
  const ids = await titleIds(name.trim(), false)
  const games = await Promise.all(ids.map(id => read(`games/${id}`).catch(() => null)))
  return games.map(coverFor).filter(Boolean)
}

/**
 * @brief Read the Steam ID shard described by the GameDB v1 manifest.
 * @param {string} appId Decimal Steam application ID.
 * @param {AbortSignal} signal Shared lookup deadline.
 * @returns {Promise<number[]>} Candidate IDs, or an empty list when the index is unavailable.
 */
async function steamIds(appId, signal) {
  if (!globalThis.crypto?.subtle) return []
  const manifest = await read('store-index/v1/manifest', signal)
  const steam = manifest.stores?.steam
  if (manifest.schema_version !== 1 || manifest.partial !== false ||
      manifest.shards_per_store !== 256 || manifest.shard_algorithm !== 'uid-sha256-first-byte-hex' ||
      steam?.external_game_source_id !== 1 ||
      !Number.isSafeInteger(steam.uid_count) || steam.uid_count <= 0) return []

  const hash = await crypto.subtle.digest('SHA-256', new TextEncoder().encode(appId))
  const shard = new Uint8Array(hash)[0].toString(16).padStart(2, '0')
  const index = await read(`store-index/v1/steam/${shard}`, signal)
  return index[appId] ?? []
}

/**
 * @brief A store-index hit needs a matching Steam link. A title hit must not contradict one.
 * @param {object} game GameDB record.
 * @param {string} appId Steam ID from the launcher.
 * @param {boolean} byId Whether the store index selected this record.
 * @returns {boolean} Whether the record is consistent with the launcher.
 */
function matchesSteam(game, appId, byId) {
  const links = game.external_games?.filter(link => link.external_game_source?.id === 1) ?? []
  return (!byId && !links.length) || links.some(link => link.uid === appId)
}

/**
 * @brief Resolve only the selected game, keeping ambiguous or conflicting results out of the draft.
 * @param {string} uri Validated launcher URI. Epic catalog IDs are unrelated to GameDB offer IDs.
 * @param {string} name Title from the local launcher manifest.
 * @returns {Promise<object|null>} Verified title and optional cover, or null for a local-only draft.
 */
export async function matchGame(uri, name) {
  const signal = AbortSignal.timeout(5000)
  const appId = /^steam:\/\/rungameid\/([1-9]\d*)$/.exec(uri)?.[1]
  const candidates = appId ? await steamIds(appId, signal).catch(() => []) : []
  if (!Array.isArray(candidates) || candidates.length > 1) return null
  const byId = candidates.length === 1
  const ids = byId ? candidates : await titleIds(name.trim(), true, signal)
  if (ids.length !== 1 || !Number.isSafeInteger(ids[0]) || ids[0] <= 0) return null

  const game = await read(`games/${ids[0]}`, signal)
  if (game.id !== ids[0] || !normalized(game.name) || game.name.length > 512 ||
      /[\u0000-\u001f\u007f]/.test(game.name)) return null
  if (!byId && normalized(game.name) !== normalized(name)) return null
  if (appId && !matchesSteam(game, appId, byId)) return null
  return { name: game.name, cover: coverFor(game) }
}
