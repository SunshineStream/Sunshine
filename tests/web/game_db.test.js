import { webcrypto } from 'node:crypto'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'

import { matchGame, searchCovers } from '../../src_assets/common/assets/web/game_db'

const base = 'https://raw.githubusercontent.com/LizardByte/GameDB/gh-pages/'
const steam = 'steam://rungameid/400'
const epic = 'com.epicgames.launcher://apps/ns%3Aid%3Aapp?action=launch&silent=true'
const manifest = {
  schema_version: 1,
  partial: false,
  shard_algorithm: 'uid-sha256-first-byte-hex',
  shards_per_store: 256,
  stores: { steam: { external_game_source_id: 1, uid_count: 1 } },
}
const game = {
  id: 71, name: 'Portal',
  external_games: [{ uid: '400', external_game_source: { id: 1 } }],
  cover: { url: '//images.igdb.com/igdb/image/upload/t_thumb/coay61.jpg' },
}
let files
beforeEach(() => {
  files = {
    'store-index/v1/manifest.json': manifest,
    'store-index/v1/steam/26.json': { 400: [71] },
    'games/71.json': game,
    'buckets/po.json': { 71: { name: 'Portal' }, 72: { name: 'Portal 2' } },
  }
  vi.stubGlobal('crypto', webcrypto)
  vi.stubGlobal('fetch', vi.fn(async url => {
    const path = url.slice(base.length)
    return { ok: url.startsWith(base) && path in files, json: async () => files[path] }
  }))
})
afterEach(() => vi.unstubAllGlobals())

describe('GameDB matching for installed games', () => {
  it.each([0, -1, undefined, null, '1', 0.5, true])('ignores an invalid Steam UID count %j', async uid_count => {
    files['store-index/v1/manifest.json'] = {
      ...manifest,
      stores: { steam: { ...manifest.stores.steam, uid_count } },
    }
    expect((await matchGame(steam, 'Portal')).name).toBe('Portal')
    expect(fetch.mock.calls[1][0]).toBe(base + 'buckets/po.json')
  })

  it('resolves Steam app 400 through shard 26 and verifies its external link', async () => {
    const match = await matchGame(steam, 'Local label')
    expect(match).toEqual({
      name: 'Portal',
      cover: {
        name: 'Portal', key: 'igdb_71',
        url: 'https://images.igdb.com/igdb/image/upload/t_cover_big/coay61.jpg',
        saveUrl: 'https://images.igdb.com/igdb/image/upload/t_cover_big_2x/coay61.png',
      },
    })
    expect(fetch.mock.calls.map(([url]) => url.slice(base.length))).toEqual([
      'store-index/v1/manifest.json', 'store-index/v1/steam/26.json', 'games/71.json',
    ])
  })

  it.each([
    { ids: [71, 72] }, { ids: [0] }, { ids: ['../wrong'] }, { ids: 71 },
  ])('rejects an invalid or conflicting list $ids', async ({ ids }) => {
    files['store-index/v1/steam/26.json'] = { 400: ids }
    expect(await matchGame(steam, 'Portal')).toBeNull()
    expect(fetch).toHaveBeenCalledTimes(2)
  })

  it.each([
    { id: 72 }, { name: ' ' }, { name: 'unsafe\ntitle' }, { external_games: [] },
    { external_games: [{ uid: '400', external_game_source: { id: 5 } }] },
    { external_games: [{ uid: '401', external_game_source: { id: 1 } }] },
  ])('rejects a mismatched Steam record %o', async patch => {
    files['games/71.json'] = { ...game, ...patch }
    expect(await matchGame(steam, 'Portal')).toBeNull()
  })

  it.each([{ partial: true }, { schema_version: 2 }, { stores: {} }, { shards_per_store: 128 }])(
    'uses the title bucket when the index is unsupported %o', async patch => {
      files['store-index/v1/manifest.json'] = { ...manifest, ...patch }
      expect((await matchGame(steam, ' PORTAL ')).name).toBe('Portal')
      expect(fetch.mock.calls[1][0]).toBe(base + 'buckets/po.json')
    },
  )

  it('falls back after a missing shard without accepting a different Steam app', async () => {
    delete files['store-index/v1/steam/26.json']
    files['games/71.json'] = { ...game, external_games: [{ uid: '1', external_game_source: { id: 1 } }] }
    expect(await matchGame(steam, 'Portal')).toBeNull()
  })

  it('matches Epic by exact title and never sends its catalog identifiers', async () => {
    expect((await matchGame(epic, 'portal')).name).toBe('Portal')
    expect(fetch.mock.calls.map(([url]) => url)).toEqual([base + 'buckets/po.json', base + 'games/71.json'])
    expect(await matchGame(epic, 'Port')).toBeNull()
    files['buckets/po.json'][72].name = 'Portal'
    expect(await matchGame(epic, 'Portal')).toBeNull()
  })

  it('checks the title again and tolerates an absent or malformed cover', async () => {
    files['games/71.json'] = { ...game, name: 'Portal 2' }
    expect(await matchGame(epic, 'Portal')).toBeNull()
    files['games/71.json'] = { ...game, cover: { url: 'invalid' } }
    expect(await matchGame(epic, 'Portal')).toEqual({ name: 'Portal', cover: null })
  })

  it('accepts dots for spaces only in the manual finder', async () => {
    files['games/72.json'] = { ...game, id: 72, name: 'Portal 2' }
    expect(await searchCovers('Portal.2')).toMatchObject([{ key: 'igdb_72' }])
    expect(await matchGame(epic, 'Portal.2')).toBeNull()
  })

  it('preserves manual prefix search when a record is missing', async () => {
    expect(await searchCovers('')).toEqual([])
    expect(await searchCovers('Port')).toMatchObject([{ key: 'igdb_71' }])
  })
})
