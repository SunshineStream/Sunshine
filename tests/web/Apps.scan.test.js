import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))
vi.mock('../../src_assets/common/assets/web/fetch_utils', () => ({
  apiFetch: vi.fn(async () => ({ status: 204 })),
}))
vi.mock('bootstrap/dist/js/bootstrap', () => ({
  Modal: {
    getOrCreateInstance: () => ({ show: vi.fn() }),
    getInstance: () => ({ hide: vi.fn() }),
  },
}))

import Apps from '../../src_assets/common/assets/web/Apps.vue'
import { apiFetch } from '../../src_assets/common/assets/web/fetch_utils'

const steam = 'steam://rungameid/42'
const epic = 'com.epicgames.launcher://apps/ns%3Aid%3Aapp?action=launch&silent=true'
const games = { [steam]: 'Zoo', [epic]: 'Adventure' }

beforeEach(() => vi.clearAllMocks())
afterEach(() => vi.unstubAllGlobals())

describe('host game discovery', () => {
  it('scans the chosen directory and only saves the reviewed draft on request', async () => {
    const path = '/Games & Apps/steamapps'
    vi.stubGlobal('fetch', vi.fn(async url => {
      const data = {
        './api/apps': { apps: [] },
        './api/config': { platform: 'macos', version: '2026.927.1200' },
        'https://api.github.com/repos/SunshineStream/Sunshine/releases/latest': { tag_name: 'v2026.927.1200' },
        './api/browse?type=directory': { path: '/', entries: [] },
        './api/browse?type=games&path=%2FGames+%26+Apps%2Fsteamapps': { games: { [steam]: 'Zoo $(HOME)' } },
      }
      return { ok: url in data, json: async () => data[url] }
    }))
    const wrapper = mount(Apps, { global: { mocks: { $t: key => key }, stubs: { Checkbox: true, 'i18n-t': true } } })
    await flushPromises()
    const button = key => wrapper.findAll('button').find(node => node.text() === key)

    await button('apps.scan_folder').trigger('click')
    await flushPromises()
    await wrapper.get('#file-browser-path').setValue(path)
    await button('file_browser.select').trigger('click')
    await flushPromises()
    expect(wrapper.get('output#scan-heading').text()).toBe('apps.scan_review')
    await wrapper.get('section .list-group-item').trigger('click')
    await flushPromises()
    expect(wrapper.get('#appName').element.value).toBe('Zoo $$(HOME)')
    expect(wrapper.get('#detached-command-0').element.value).toBe(`open ${steam}`)
    expect(apiFetch).not.toHaveBeenCalled()

    await wrapper.get('#appName').setValue('My Zoo')
    await wrapper.get('[aria-labelledby="appEditModalLabel"] .modal-footer .btn-primary').trigger('click')
    expect(apiFetch).toHaveBeenCalledOnce()
    const [url, request] = apiFetch.mock.calls[0]
    expect(url).toBe('./api/apps')
    expect(request.method).toBe('POST')
    expect(JSON.parse(request.body)).toMatchObject({
      index: -1, name: 'My Zoo', cmd: '', detached: [`open ${steam}`], elevated: false,
    })
    await button('apps.add_new').trigger('click')
    expect(wrapper.vm.editForm).toMatchObject({ name: '', detached: [] })
    wrapper.unmount()
  })

  it.each([
    ['macos', 'open ', 'open '],
    ['windows', '', ''],
    ['linux', 'setsid steam ', 'xdg-open '],
    ['freebsd', 'setsid steam ', 'xdg-open '],
  ])('sorts titles and prepares %s host commands', async (platform, steamPrefix, epicPrefix) => {
    vi.stubGlobal('fetch', vi.fn(async () => ({ ok: true, json: async () => ({ games }) })))
    const ctx = { platform, apps: [{ name: 'Desktop' }] }
    await Apps.methods.scanGames.call(ctx, '/games')
    expect(ctx.scannedGames).toEqual([
      { uri: epic, name: 'Adventure', store: 'Epic Games', command: epicPrefix + epic },
      { uri: steam, name: 'Zoo', store: 'Steam', command: steamPrefix + steam },
    ])
    expect(ctx.scanning).toBe(false)
  })

  it('filters already configured commands without modifying existing apps', async () => {
    vi.stubGlobal('fetch', vi.fn(async () => ({ ok: true, json: async () => ({ games }) })))
    const apps = [{ cmd: epic }, { detached: [steam] }]
    const ctx = { platform: 'windows', apps }
    await Apps.methods.scanGames.call(ctx, '/games')
    expect(ctx.scannedGames).toEqual([])
    expect(ctx.scanError).toBe(false)
    expect(apps).toEqual([{ cmd: epic }, { detached: [steam] }])
  })

  it.each([{ ok: false }, { ok: true, json: async () => ({}) }])('clears stale results on a failed scan', async response => {
    vi.stubGlobal('fetch', vi.fn(async () => response))
    const ctx = { apps: [], scannedGames: [steam] }
    await Apps.methods.scanGames.call(ctx, '/missing')
    expect(ctx.scanning).toBe(false)
    expect(ctx.scannedGames).toBeNull()
    expect(ctx.scanError).toBe(true)
  })
})

describe('reviewing a GameDB suggestion', () => {
  async function openScanner() {
    const entries = {
      './api/apps': { apps: [] },
      './api/config': { platform: 'macos', version: '2026.927.1200' },
      'https://api.github.com/repos/SunshineStream/Sunshine/releases/latest': { tag_name: 'v2026.927.1200' },
      './api/browse?type=game-libraries': { games: { [epic]: 'adventure' } },
      'https://raw.githubusercontent.com/LizardByte/GameDB/gh-pages/buckets/ad.json': { 7: { name: 'Adventure' } },
      'https://raw.githubusercontent.com/LizardByte/GameDB/gh-pages/games/7.json': {
        id: 7, name: 'Adventure', cover: { url: '/t_thumb/abc.jpg' },
      },
    }
    vi.stubGlobal('fetch', vi.fn(async url => ({ ok: url in entries, json: async () => entries[url] })))
    const wrapper = mount(Apps, { global: { mocks: { $t: key => key }, stubs: { Checkbox: true, 'i18n-t': true } } })
    await flushPromises()
    await wrapper.findAll('button').find(b => b.text() === 'apps.scan_games').trigger('click')
    await flushPromises()
    expect(fetch).toHaveBeenLastCalledWith('./api/browse?type=game-libraries')
    expect(fetch.mock.calls.some(([url]) => url.includes('GameDB'))).toBe(false)
    return wrapper
  }

  it('previews the match and uploads only the chosen cover on Save', async () => {
    const wrapper = await openScanner()
    await wrapper.get('section .list-group-item').trigger('click')
    await flushPromises()
    expect(wrapper.get('#appName').element.value).toBe('Adventure')
    expect(wrapper.get('#detached-command-0').element.value).toBe('open ' + epic)
    expect(wrapper.get('#use-game-cover').element.checked).toBe(true)
    expect(wrapper.get('img[src$="/abc.jpg"]').exists()).toBe(true)
    expect(apiFetch).not.toHaveBeenCalled()
    apiFetch.mockResolvedValueOnce({ ok: true, json: async () => ({ path: '/covers/7.png' }) })
    await wrapper.vm.save()
    expect(apiFetch).toHaveBeenCalledTimes(2)
    expect(apiFetch.mock.calls[0][0]).toBe('./api/covers/upload')
    expect(JSON.parse(apiFetch.mock.calls[0][1].body)).toEqual({
      key: 'igdb_7', url: 'https://images.igdb.com/igdb/image/upload/t_cover_big_2x/abc.png',
    })
    expect(JSON.parse(apiFetch.mock.calls[1][1].body)).toMatchObject({ name: 'Adventure', 'image-path': '/covers/7.png' })
    wrapper.unmount()
  })

  it('keeps the draft after a download failure and allows saving without a cover', async () => {
    const wrapper = await openScanner()
    await wrapper.vm.reviewGame(wrapper.vm.scannedGames[0])
    apiFetch.mockResolvedValueOnce({ ok: false })
    await wrapper.vm.save()
    expect(wrapper.vm.editFormError).toBe('apps.scan_cover_error')
    expect(apiFetch).toHaveBeenCalledTimes(1)
    await wrapper.get('#use-game-cover').setValue(false)
    await wrapper.vm.save()
    expect(apiFetch.mock.calls[1][0]).toBe('./api/apps')
    expect(JSON.parse(apiFetch.mock.calls[1][1].body)).not.toHaveProperty('image-path')
    wrapper.unmount()
  })

  it('keeps user edits, custom images and a newer draft intact', async () => {
    const wrapper = await openScanner()
    const selected = wrapper.vm.scannedGames[0]
    const pending = wrapper.vm.reviewGame(selected)
    wrapper.vm.editForm.name = 'My title'
    wrapper.vm.editForm['image-path'] = '/local.png'
    await pending
    await wrapper.vm.save()
    expect(apiFetch).toHaveBeenCalledTimes(1)
    expect(JSON.parse(apiFetch.mock.calls[0][1].body)).toMatchObject({ name: 'My title', 'image-path': '/local.png' })
    const stale = wrapper.vm.reviewGame(selected)
    wrapper.vm.newApp()
    await stale
    expect(wrapper.vm.editForm.name).toBe('')
    expect(wrapper.vm.suggestedCover).toBeNull()
    wrapper.unmount()
  })

  it('does not save a cancelled draft when the cover download completes', async () => {
    const wrapper = await openScanner()
    await wrapper.vm.reviewGame(wrapper.vm.scannedGames[0])
    apiFetch.mockResolvedValueOnce({ ok: true, json: async () => ({ path: '/covers/7.png' }) })
    const pending = wrapper.vm.save()
    wrapper.vm.closeEditModal()
    await pending
    expect(apiFetch).toHaveBeenCalledTimes(1)
    expect(apiFetch.mock.calls[0][0]).toBe('./api/covers/upload')
    wrapper.unmount()
  })

  it('leaves the manifest title and launcher command available offline', async () => {
    const wrapper = await openScanner()
    fetch.mockRejectedValueOnce(new Error('offline'))
    await wrapper.vm.reviewGame(wrapper.vm.scannedGames[0])
    expect(wrapper.vm.editForm).toMatchObject({ name: 'adventure', detached: ['open ' + epic] })
    expect(wrapper.vm.matchingGame).toBe(false)
    expect(wrapper.vm.suggestedCover).toBeNull()
    wrapper.unmount()
  })
})
