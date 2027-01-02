import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))
vi.mock('../../src_assets/common/assets/web/fetch_utils', () => ({
  apiFetch: vi.fn(() => Promise.resolve({ status: 200 })),
}))

import { apiFetch } from '../../src_assets/common/assets/web/fetch_utils'
import Apps from '../../src_assets/common/assets/web/Apps.vue'

beforeEach(() => vi.clearAllMocks())
afterEach(() => vi.unstubAllGlobals())

/**
 * Build a minimal context object that satisfies
 * the `this` contract of fileBrowserConfirm().
 *
 * @param {string} path Selected file path.
 * @param {string[]|null} acceptedExtensions Allowed extensions or null.
 * @param {string} type Browser type (e.g. 'file', 'directory').
 * @returns {object} A stub context for `.call()`.
 */
function browserContext(path, acceptedExtensions, type = 'file') {
  return {
    fileBrowserSelectedPath: path,
    fileBrowserTypedPath: '',
    fileBrowserAcceptedExtensions: acceptedExtensions,
    fileBrowserType: type,
    fileBrowserError: '',
    fileBrowserCallback: vi.fn(),
    fileBrowserClose: vi.fn(),
    $t: (key, _params) => key,
  }
}

/**
 * Build a minimal context object that satisfies
 * the `this` contract of save().
 *
 * @param {string} imagePath The image-path value in the edit form.
 * @returns {object} A stub context for `.call()`.
 */
function saveContext(imagePath) {
  const modalBody = { scrollTop: 100 }
  return {
    editForm: { 'image-path': imagePath },
    editFormError: '',
    $refs: { editModal: { querySelector: () => modalBody } },
    $t: (key, _params) => key,
    _modalBody: modalBody,
  }
}

describe('fileBrowserConfirm – extension validation', () => {
  it('rejects a non-PNG file when acceptedExtensions is [".png"]', () => {
    const ctx = browserContext('/covers/cover.jpg', ['.png'])
    const onSelect = ctx.fileBrowserCallback

    Apps.methods.fileBrowserConfirm.call(ctx)

    expect(ctx.fileBrowserError).toBe('file_browser.error_invalid_extension')
    expect(onSelect).not.toHaveBeenCalled()
    expect(ctx.fileBrowserClose).not.toHaveBeenCalled()
  })

  it('accepts a PNG with mixed-case extension', () => {
    const ctx = browserContext('/covers/cover.PNG', ['.png'])
    const onSelect = ctx.fileBrowserCallback

    Apps.methods.fileBrowserConfirm.call(ctx)

    expect(ctx.fileBrowserError).toBe('')
    expect(onSelect).toHaveBeenCalledWith('/covers/cover.PNG')
    expect(ctx.fileBrowserClose).toHaveBeenCalledOnce()
  })

  it('allows any extension when acceptedExtensions is null', () => {
    const ctx = browserContext('/output/log.txt', null)
    const onSelect = ctx.fileBrowserCallback

    Apps.methods.fileBrowserConfirm.call(ctx)

    expect(ctx.fileBrowserError).toBe('')
    expect(onSelect).toHaveBeenCalledWith('/output/log.txt')
    expect(ctx.fileBrowserClose).toHaveBeenCalledOnce()
  })

  it('skips extension check for directory type even with acceptedExtensions', () => {
    const ctx = browserContext('/some/directory', ['.png'], 'directory')
    const onSelect = ctx.fileBrowserCallback

    Apps.methods.fileBrowserConfirm.call(ctx)

    expect(ctx.fileBrowserError).toBe('')
    expect(onSelect).toHaveBeenCalledWith('/some/directory')
    expect(ctx.fileBrowserClose).toHaveBeenCalledOnce()
  })

  it('does nothing when no path is selected', () => {
    const ctx = browserContext('', ['.png'])
    const onSelect = ctx.fileBrowserCallback

    Apps.methods.fileBrowserConfirm.call(ctx)

    expect(ctx.fileBrowserError).toBe('')
    expect(onSelect).not.toHaveBeenCalled()
    expect(ctx.fileBrowserClose).not.toHaveBeenCalled()
  })

  it('uses fileBrowserTypedPath as fallback when selectedPath is empty', () => {
    const ctx = browserContext('', ['.png'])
    ctx.fileBrowserTypedPath = '/covers/art.png'
    const onSelect = ctx.fileBrowserCallback

    Apps.methods.fileBrowserConfirm.call(ctx)

    expect(onSelect).toHaveBeenCalledWith('/covers/art.png')
    expect(ctx.fileBrowserClose).toHaveBeenCalledOnce()
  })
})

describe('performCoverSearch', () => {
  /**
   * @brief Mount the finder without unrelated requests or Bootstrap transitions.
   * @param {string} name Application name for the automatic lookup.
   * @return {object} Mounted editor with a new application.
   */
  function mountFinder(name = '') {
    const wrapper = mount({ ...Apps, created: undefined }, {
      attachTo: document.body,
      global: { mocks: { $t: key => key }, stubs: { 'i18n-t': true } },
    })
    wrapper.vm.openEditModal = vi.fn()
    wrapper.vm.showStacked = vi.fn()
    wrapper.vm.newApp()
    wrapper.vm.editForm.name = name
    return wrapper
  }

  /**
   * @brief Simulate a successful GameDB fetch.
   * @param {object} data Bucket or game record.
   * @return {object} Response with an asynchronous JSON reader.
   */
  function jsonResponse(data) {
    return { ok: true, json: async () => data }
  }

  /**
   * @brief Build a game record whose artwork identifies the selected game.
   * @param {number} id GameDB ID.
   * @param {string} name Game title.
   * @return {object} Mock response with a cover.
   */
  function gameRecord(id, name) {
    return jsonResponse({ id, name, cover: { url: `//images.igdb.com/igdb/image/upload/t_thumb/${id}.jpg` } })
  }

  it('prioritizes exact titles and loads at most 24 records before See More', async () => {
    const bucket = Object.fromEntries(Array.from({ length: 25 }, (_, i) => [i + 1, { name: `Portal ${i + 1}` }]))
    bucket[71] = { name: 'Portal' }
    bucket[72] = { name: 'Postal' }
    const request = vi.fn(async url => {
      const id = Number(url.split('/').at(-1).split('.')[0])
      return gameRecord(id, bucket[id].name)
    }).mockResolvedValueOnce(jsonResponse(bucket))
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder()
    const query = wrapper.get('#cover-search-query')
    await query.setValue('portal')
    await query.trigger('keyup.enter')
    await flushPromises()

    expect(request).toHaveBeenCalledTimes(25)
    expect(wrapper.findAll('.cover-choice')).toHaveLength(24)
    expect(wrapper.vm.coverCandidates[0]).toMatchObject({ key: 'igdb_71', name: 'Portal' })
    const more = wrapper.get('.cover-results .btn')
    more.element.focus()
    await more.trigger('click')
    await flushPromises()
    expect(document.activeElement).toBe(wrapper.findAll('.cover-choice')[24].element)
    expect(request).toHaveBeenCalledTimes(27)
    expect(wrapper.vm.coverCandidates.map(cover => cover.key))
      .toEqual(['igdb_71', ...Array.from({ length: 25 }, (_, i) => `igdb_${i + 1}`)])
    expect(wrapper.find('.cover-results .btn').exists()).toBe(false)
    wrapper.unmount()
  })

  it('keeps See More available when none of the first 24 games have artwork', async () => {
    const bucket = Object.fromEntries(Array.from({ length: 25 }, (_, i) => [i + 1, { name: 'Portal' }]))
    const request = vi.fn(async url => url.endsWith('/25.json') ? gameRecord(25, 'Portal') : jsonResponse({}))
      .mockResolvedValueOnce(jsonResponse(bucket))
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder('Portal')
    await wrapper.vm.showCoverFinder()
    expect(wrapper.get('#coverFinderModalLabel').text()).toBe('apps.find_cover')
    await wrapper.get('.cover-results .btn').trigger('click')
    await flushPromises()
    expect(wrapper.vm.coverCandidates).toMatchObject([{ key: 'igdb_25' }])
    expect(wrapper.find('.cover-results .btn').exists()).toBe(false)
    wrapper.unmount()
  })

  it('keeps focus on See More for an empty batch and returns to Search when exhausted', async () => {
    const bucket = Object.fromEntries(Array.from({ length: 49 }, (_, i) => [i + 1, { name: 'Portal' }]))
    const request = vi.fn().mockResolvedValueOnce(jsonResponse(bucket)).mockResolvedValue(jsonResponse({}))
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder('Portal')
    await wrapper.vm.showCoverFinder()
    const more = wrapper.get('.cover-results .btn')
    more.element.focus()
    await more.trigger('click')
    await flushPromises()
    expect(document.activeElement).toBe(more.element)
    await more.trigger('click')
    await flushPromises()
    expect(document.activeElement).toBe(wrapper.get('#cover-search-query').element)
    wrapper.unmount()
  })

  it('does not steal focus when the user moves back to Search while loading more covers', async () => {
    const bucket = Object.fromEntries(Array.from({ length: 25 }, (_, i) => [i + 1, { name: 'Portal' }]))
    const pending = Promise.withResolvers()
    const request = vi.fn(url => url.endsWith('/25.json') ? pending.promise : Promise.resolve(jsonResponse({})))
      .mockResolvedValueOnce(jsonResponse(bucket))
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder('Portal')
    await wrapper.vm.showCoverFinder()
    const more = wrapper.get('.cover-results .btn')
    more.element.focus()
    await more.trigger('click')
    const query = wrapper.get('#cover-search-query').element
    query.focus()
    pending.resolve(gameRecord(25, 'Portal'))
    await flushPromises()
    expect(wrapper.findAll('.cover-choice')).toHaveLength(1)
    expect(document.activeElement).toBe(query)
    wrapper.unmount()
  })

  it('skips unavailable records and invalid artwork without losing valid covers', async () => {
    const bucket = Object.fromEntries([1, 2, 3, 4, 5, 72].map(id => [id, { name: 'Portal 2' }]))
    const request = vi.fn()
      .mockResolvedValueOnce(jsonResponse(bucket))
      .mockRejectedValueOnce(new Error('unavailable'))
      .mockResolvedValueOnce({ ok: false })
      .mockResolvedValueOnce(jsonResponse({}))
      .mockResolvedValueOnce(jsonResponse({ cover: { url: 'invalid.jpg' } }))
      .mockResolvedValueOnce(jsonResponse({ cover: { url: '/.jpg' } }))
      .mockResolvedValueOnce(gameRecord(72, 'Portal 2'))
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder('Portal 2')
    await wrapper.vm.showCoverFinder()
    expect(wrapper.vm.coverCandidates).toEqual([{
      name: 'Portal 2',
      key: 'igdb_72',
      url: 'https://images.igdb.com/igdb/image/upload/t_cover_big/72.jpg',
      saveUrl: 'https://images.igdb.com/igdb/image/upload/t_cover_big_2x/72.png',
    }])
    wrapper.unmount()
  })

  it('discards an outstanding detail request when the finder closes and reopens', async () => {
    const detail = Promise.withResolvers()
    const next = Promise.withResolvers()
    const request = vi.fn()
      .mockResolvedValueOnce(jsonResponse({ 71: { name: 'Portal' } }))
      .mockReturnValueOnce(detail.promise)
      .mockReturnValueOnce(next.promise)
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder('Portal')
    const first = wrapper.vm.showCoverFinder()
    await flushPromises()
    wrapper.get('#coverFinderModal').element.dispatchEvent(new Event('hidden.bs.modal'))
    expect(request.mock.calls[1][1].signal.aborted).toBe(true)
    const second = wrapper.vm.showCoverFinder()
    detail.resolve(gameRecord(71, 'Portal'))
    await first
    expect(wrapper.vm.coverCandidates).toEqual([])
    expect(wrapper.find('.cover-results output').exists()).toBe(true)
    next.resolve(jsonResponse({}))
    await second
    expect(wrapper.vm.activeCoverSearch).toBeNull()
    wrapper.unmount()
  })

  it('silently cancels the bucket request on unmount', async () => {
    const pending = Promise.withResolvers()
    const request = vi.fn().mockReturnValueOnce(pending.promise)
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder('Desktop')
    const log = vi.spyOn(console, 'error')
    try {
      const search = wrapper.vm.showCoverFinder()
      wrapper.unmount()
      const { signal } = request.mock.calls[0][1]
      expect(signal.aborted).toBe(true)
      pending.reject(signal.reason)
      await search
      expect(log).not.toHaveBeenCalled()
    } finally {
      log.mockRestore()
    }
  })

  it('makes no request for a new app with no name', async () => {
    const request = vi.fn()
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder()
    await wrapper.vm.showCoverFinder()
    expect(request).not.toHaveBeenCalled()
    expect(wrapper.vm.activeCoverSearch).toBeNull()
    wrapper.unmount()
  })

  it.each(['first', 'last'])('shows the latest GameDB cover when the initial search finishes %s', async order => {
    const initial = Promise.withResolvers()
    const latest = Promise.withResolvers()
    const request = vi.fn()
      .mockReturnValueOnce(initial.promise)
      .mockReturnValueOnce(latest.promise)
      .mockResolvedValueOnce(gameRecord(72, 'Portal 2'))
    vi.stubGlobal('fetch', request)
    const wrapper = mountFinder('Desktop')
    const opening = wrapper.vm.showCoverFinder()
    const query = wrapper.get('#cover-search-query')
    await query.setValue('Portal 2')
    await query.trigger('keyup.enter')

    const stale = jsonResponse({ 8998: { name: 'Desktop Dungeons' } })
    if (order === 'first') {
      initial.resolve(stale)
      await flushPromises()
      expect(wrapper.find('.cover-results output').exists()).toBe(true)
    }
    latest.resolve(jsonResponse({ 72: { name: 'Portal 2' } }))
    await flushPromises()
    if (order === 'last') {
      initial.resolve(stale)
      await flushPromises()
    }

    await opening
    expect(request.mock.calls.map(([url]) => url)).toEqual([
      'https://app.lizardbyte.dev/GameDB/buckets/de.json',
      'https://app.lizardbyte.dev/GameDB/buckets/po.json',
      'https://app.lizardbyte.dev/GameDB/games/72.json',
    ])
    expect(request.mock.calls[0][1].signal.aborted).toBe(true)
    expect(request.mock.calls[1][1].signal.aborted).toBe(false)
    expect(request.mock.calls[2][1].signal).toBe(request.mock.calls[1][1].signal)
    expect(wrapper.find('.cover-results output').exists()).toBe(false)
    expect(wrapper.vm.coverCandidates).toMatchObject([{ name: 'Portal 2', key: 'igdb_72' }])
    expect(wrapper.get('.cover-choice img[alt="Portal 2"]').attributes('src'))
      .toBe('https://images.igdb.com/igdb/image/upload/t_cover_big/72.jpg')
    wrapper.unmount()
  })

  it('clears the loading state when GameDB cannot return a bucket', async () => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({ ok: false }))
    const log = vi.spyOn(console, 'error').mockImplementation(() => {})
    const wrapper = mountFinder('Portal 2')
    try {
      await wrapper.vm.performCoverSearch()
      expect(wrapper.vm.activeCoverSearch).toBeNull()
      expect(wrapper.vm.coverCandidates).toEqual([])
      expect(log).toHaveBeenCalledWith('Failed to search covers', expect.any(Error))
    } finally {
      log.mockRestore()
      wrapper.unmount()
    }
  })
})

describe('save – cover image validation', () => {
  it('blocks a manually typed non-PNG image path', () => {
    const ctx = saveContext('/covers/cover.jpg')

    Apps.methods.save.call(ctx)

    expect(ctx.editFormError).toBe('file_browser.error_invalid_extension')
    expect(ctx._modalBody.scrollTop).toBe(0)
    expect(apiFetch).not.toHaveBeenCalled()
  })

  it('blocks a .bmp image path', () => {
    const ctx = saveContext('/covers/image.bmp')

    Apps.methods.save.call(ctx)

    expect(ctx.editFormError).toBe('file_browser.error_invalid_extension')
    expect(apiFetch).not.toHaveBeenCalled()
  })

  it('accepts a valid .PNG path (mixed case) and submits', () => {
    const ctx = saveContext('/covers/cover.PnG')

    Apps.methods.save.call(ctx)

    expect(ctx.editFormError).toBe('')
    expect(apiFetch).toHaveBeenCalledOnce()
    expect(apiFetch).toHaveBeenCalledWith(
      './api/apps',
      expect.objectContaining({ method: 'POST' })
    )
  })

  it('submits when the image path is empty and leaves the letter cover as the default', () => {
    const ctx = saveContext('')

    Apps.methods.save.call(ctx)

    expect(ctx.editFormError).toBe('')
    expect(ctx.editForm['image-path']).toBeUndefined()
    expect(apiFetch).toHaveBeenCalledOnce()
  })

  it('submits when the image path is missing', () => {
    const ctx = saveContext(null)

    expect(() => Apps.methods.save.call(ctx)).not.toThrow()

    expect(ctx.editFormError).toBe('')
    expect(ctx.editForm['image-path']).toBeUndefined()
    expect(apiFetch).toHaveBeenCalledOnce()
  })

  it('strips double quotes from the image path before validating', () => {
    const ctx = saveContext('""/covers/cover.png""')

    Apps.methods.save.call(ctx)

    expect(ctx.editForm['image-path']).toBe('/covers/cover.png')
    expect(ctx.editFormError).toBe('')
    expect(apiFetch).toHaveBeenCalledOnce()
  })
})

/**
 * @brief Create file-browser state with an existing selection for navigation tests.
 *
 * @param {string} type Browser selection type.
 * @return {object} Context for fileBrowserNavigate().
 */
function navigationContext(type = 'file') {
  return {
    fileBrowserType: type,
    fileBrowserLoading: false,
    fileBrowserError: 'Previous error',
    fileBrowserCurrentPath: '/old',
    fileBrowserParentPath: '/',
    fileBrowserEntries: [{ name: 'old.png', path: '/old/old.png', type: 'file' }],
    fileBrowserTypedPath: '/old/old.png',
    fileBrowserSelectedPath: '/old/old.png',
  }
}

describe('fileBrowserNavigate', () => {
  beforeEach(() => { apiFetch.mockImplementation((...args) => fetch(...args)) })
  it.each(['file', 'directory'])('loads a listing and updates the %s selection', async type => {
    const ctx = navigationContext(type)
    const entries = [{ name: 'cover.png', path: '/covers/cover.png', type: 'file' }]
    const response = Promise.withResolvers()
    vi.stubGlobal('fetch', vi.fn(() => response.promise))

    const navigation = Apps.methods.fileBrowserNavigate.call(ctx, '/covers')
    expect(ctx.fileBrowserLoading).toBe(true)
    expect(ctx.fileBrowserError).toBe('')
    expect(fetch).toHaveBeenCalledExactlyOnceWith(`./api/browse?type=${type}&path=%2Fcovers`)

    response.resolve({ ok: true, json: async () => ({ path: '/covers', parent: '/', entries }) })
    await navigation

    expect(ctx.fileBrowserCurrentPath).toBe('/covers')
    expect(ctx.fileBrowserParentPath).toBe('/')
    expect(ctx.fileBrowserEntries).toEqual(entries)
    expect(ctx.fileBrowserTypedPath).toBe('/covers')
    expect(ctx.fileBrowserSelectedPath).toBe(type === 'directory' ? '/covers' : '')
    expect(ctx.fileBrowserError).toBe('')
    expect(ctx.fileBrowserLoading).toBe(false)
  })

  it.each(['file', 'directory'])('uses defaults for missing fields in a %s listing', async type => {
    const ctx = navigationContext(type)
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({ ok: true, json: async () => ({}) }))

    await Apps.methods.fileBrowserNavigate.call(ctx, '')

    expect(fetch).toHaveBeenCalledExactlyOnceWith(`./api/browse?type=${type}`)
    expect(ctx.fileBrowserCurrentPath).toBe('')
    expect(ctx.fileBrowserParentPath).toBe('')
    expect(ctx.fileBrowserEntries).toEqual([])
    expect(ctx.fileBrowserTypedPath).toBe('')
    expect(ctx.fileBrowserSelectedPath).toBe('')
    expect(ctx.fileBrowserLoading).toBe(false)
  })

  it.each([
    [{ error: 'Permission denied' }, 'Permission denied'],
    [{}, 'Browse failed'],
  ])('displays HTTP errors while retaining the previous listing', async (body, message) => {
    const ctx = navigationContext()
    const previousEntries = ctx.fileBrowserEntries
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({ ok: false, json: async () => body }))

    await Apps.methods.fileBrowserNavigate.call(ctx, '/restricted')

    expect(ctx.fileBrowserError).toBe(message)
    expect(ctx.fileBrowserLoading).toBe(false)
    expect(ctx.fileBrowserCurrentPath).toBe('/old')
    expect(ctx.fileBrowserEntries).toBe(previousEntries)
    expect(ctx.fileBrowserTypedPath).toBe('/old/old.png')
    expect(ctx.fileBrowserSelectedPath).toBe('/old/old.png')
  })

  it('displays network failures and clears the loading state', async () => {
    const ctx = navigationContext()
    vi.stubGlobal('fetch', vi.fn().mockRejectedValue(new Error('Network unavailable')))

    await Apps.methods.fileBrowserNavigate.call(ctx, '/covers')

    expect(ctx.fileBrowserError).toBe('Network unavailable')
    expect(ctx.fileBrowserLoading).toBe(false)
    expect(ctx.fileBrowserCurrentPath).toBe('/old')
  })

  it.each([true, false])('displays invalid JSON errors when response.ok is %s', async ok => {
    const ctx = navigationContext()
    const json = vi.fn().mockRejectedValue(new Error('Invalid JSON'))
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({ ok, json }))

    await Apps.methods.fileBrowserNavigate.call(ctx, '/covers')

    expect(ctx.fileBrowserError).toBe('Invalid JSON')
    expect(ctx.fileBrowserLoading).toBe(false)
    expect(ctx.fileBrowserCurrentPath).toBe('/old')
  })
})
