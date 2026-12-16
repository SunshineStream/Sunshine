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

    await button('apps.scan_games').trigger('click')
    await flushPromises()
    await wrapper.get('#file-browser-path').setValue(path)
    await button('file_browser.select').trigger('click')
    await flushPromises()
    expect(wrapper.get('output#scan-heading').text()).toBe('apps.scan_review')
    await wrapper.get('section .list-group-item').trigger('click')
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
      { name: 'Adventure', store: 'Epic Games', command: epicPrefix + epic },
      { name: 'Zoo', store: 'Steam', command: steamPrefix + steam },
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
