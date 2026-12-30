import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))
vi.mock('../../src_assets/common/assets/web/Notification.vue', () => ({
  notifyKey: { error: vi.fn() },
}))

import Pin from '../../src_assets/common/assets/web/Pin.vue'
import { notifyKey } from '../../src_assets/common/assets/web/Notification.vue'

const pairing = { id: '0123456789abcdef0123456789abcdef', name: 'Phone' }
const tablet = { id: 'fedcba9876543210fedcba9876543210', name: 'Tablet' }
const tokenUrl = './api/csrf-token'
const pinUrl = './api/pin'
const token = 'fresh-pairing-token'
const t = key => key
let wrapper

beforeEach(async () => {
  vi.useFakeTimers({ toFake: ['setInterval', 'clearInterval'] })
  vi.stubGlobal('fetch', vi.fn(async (url, options) => {
    if (url === tokenUrl) {
      return Response.json({ csrf_token: token })
    }
    if (url === pinUrl && options.method === 'GET') {
      return Response.json({ pairings: [pairing] })
    }
    if (url === pinUrl && options.headers['X-CSRF-Token'] === token) {
      return Response.json({ status: true })
    }
    return Response.json({ status: false, error: 'Missing CSRF token' }, { status: 400 })
  }))
  wrapper = mount(Pin, { global: { mocks: { $t: t }, provide: { i18n: { t } } } })
  await flushPromises()
  await wrapper.get('#pin-input').setValue('0123')
  await wrapper.get('#name-input').setValue('My phone')
})

afterEach(() => {
  wrapper.unmount()
  vi.useRealTimers()
  vi.unstubAllGlobals()
  vi.clearAllMocks()
})

describe('PIN pairing', () => {
  it('polls without rotating the token and attaches it only to the selected approval', async () => {
    vi.advanceTimersByTime(2000)
    await flushPromises()
    expect(fetch.mock.calls).toEqual([[pinUrl, { method: 'GET' }], [pinUrl, { method: 'GET' }]])

    await wrapper.get('form').trigger('submit')
    await flushPromises()

    expect(wrapper.get('[role="alert"]').text()).toBe('pin.pair_success')
    expect(fetch).toHaveBeenNthCalledWith(3, tokenUrl, expect.objectContaining({
      cache: 'no-store', mode: 'same-origin', redirect: 'error',
    }))
    expect(fetch).toHaveBeenNthCalledWith(4, pinUrl, {
      method: 'POST', mode: 'same-origin', redirect: 'error',
      headers: { 'Content-Type': 'application/json', 'X-CSRF-Token': token },
      body: JSON.stringify({ pairing_id: pairing.id, pin: '0123', name: 'My phone' }),
    })
    expect(fetch).toHaveBeenLastCalledWith(pinUrl, { method: 'GET' })
    expect(wrapper.get('#pin-input').element.value).toBe('')
    expect(wrapper.get('#name-input').element.value).toBe('')
  })

  it('cancels with the token and no PIN or name', async () => {
    await wrapper.get('button[type="button"]').trigger('click')
    await flushPromises()

    expect(fetch).toHaveBeenNthCalledWith(3, pinUrl, {
      method: 'DELETE', mode: 'same-origin', redirect: 'error',
      headers: { 'Content-Type': 'application/json', 'X-CSRF-Token': token },
      body: JSON.stringify({ pairing_id: pairing.id }),
    })
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.cancel_success')
  })

  it('releases the form after cancellation even if the refresh stalls', async () => {
    const refresh = Promise.withResolvers()
    fetch.mockResolvedValueOnce(Response.json({ csrf_token: token }))
      .mockResolvedValueOnce(Response.json({ status: true }))
      .mockReturnValueOnce(refresh.promise)
      .mockResolvedValueOnce(Response.json({ pairings: [tablet] }))

    const cancel = wrapper.get('button[type="button"]')
    await cancel.trigger('click')
    await flushPromises()
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.cancel_success')
    expect(wrapper.get('#pairing-input').element.disabled).toBe(false)
    expect(wrapper.find(`option[value="${pairing.id}"]`).exists()).toBe(false)
    expect(cancel.element.disabled).toBe(true)

    vi.advanceTimersByTime(2000)
    await flushPromises()
    expect(wrapper.get('#pairing-input').element.value).toBe(tablet.id)
    expect(cancel.element.disabled).toBe(false)

    refresh.resolve(Response.json({ pairings: [] }))
    await flushPromises()
    expect(wrapper.get('#pairing-input').element.value).toBe(tablet.id)
  })

  it('preserves a newer selection when the original approval finishes', async () => {
    const pending = Promise.withResolvers()
    const refresh = Promise.withResolvers()
    fetch.mockReturnValueOnce(pending.promise)
      .mockResolvedValueOnce(Response.json({ pairings: [tablet] }))
      .mockResolvedValueOnce(Response.json({ status: true }))
      .mockReturnValueOnce(refresh.promise)

    await wrapper.get('form').trigger('submit')
    vi.advanceTimersByTime(2000)
    await flushPromises()
    pending.resolve(Response.json({ csrf_token: token }))
    await flushPromises()
    expect(wrapper.get('#pairing-input').element.value).toBe(tablet.id)
    expect(wrapper.get('button[type="button"]').element.disabled).toBe(false)
    refresh.resolve(Response.json({ pairings: [tablet] }))
    await flushPromises()
  })

  it('preserves the uncertain pairing result when a pending poll fails', async () => {
    const poll = Promise.withResolvers()
    const log = vi.spyOn(console, 'error').mockImplementation(() => {})
    try {
      fetch.mockReturnValueOnce(poll.promise)
        .mockResolvedValueOnce(Response.json({ csrf_token: token }))
        .mockRejectedValueOnce(new Error('Connection closed before the response'))

      vi.advanceTimersByTime(2000)
      await wrapper.get('form').trigger('submit')
      await flushPromises()
      expect(wrapper.get('[role="alert"]').text()).toBe('pin.request_failure')

      poll.resolve(Response.error())
      await flushPromises()
      expect(wrapper.get('[role="alert"]').text()).toBe('pin.request_failure')
    } finally {
      log.mockRestore()
    }
  })

  it('clears the load error when polling recovers', async () => {
    const log = vi.spyOn(console, 'error').mockImplementation(() => {})
    try {
      fetch.mockResolvedValueOnce(Response.error())
        .mockResolvedValueOnce(Response.json({ pairings: [tablet] }))
      vi.advanceTimersByTime(2000)
      await flushPromises()
      expect(wrapper.get('[role="alert"]').text()).toBe('pin.load_failure')

      vi.advanceTimersByTime(2000)
      await flushPromises()
      expect(wrapper.get('#pairing-input').element.value).toBe(tablet.id)
      expect(wrapper.find('[role="alert"]').exists()).toBe(false)
    } finally {
      log.mockRestore()
    }
  })

  it('keeps the latest load error when an older poll succeeds', async () => {
    const olderPoll = Promise.withResolvers()
    const log = vi.spyOn(console, 'error').mockImplementation(() => {})
    try {
      fetch.mockResolvedValueOnce(Response.error())
        .mockReturnValueOnce(olderPoll.promise)
        .mockResolvedValueOnce(Response.error())
      for (let i = 0; i < 3; i++) {
        vi.advanceTimersByTime(2000)
        await flushPromises()
      }
      expect(wrapper.get('[role="alert"]').text()).toBe('pin.load_failure')

      olderPoll.resolve(Response.json({ pairings: [tablet] }))
      await flushPromises()
      expect(wrapper.get('[role="alert"]').text()).toBe('pin.load_failure')

      vi.advanceTimersByTime(2000)
      await flushPromises()
      expect(wrapper.find('[role="alert"]').exists()).toBe(false)
    } finally {
      log.mockRestore()
    }
  })

  it.each(['success', 'failure'])('ignores a stale poll %s after cancellation', async result => {
    const poll = Promise.withResolvers()
    const refresh = Promise.withResolvers()
    fetch.mockReturnValueOnce(poll.promise)
      .mockResolvedValueOnce(Response.json({ csrf_token: token }))
      .mockResolvedValueOnce(Response.json({ status: true }))
      .mockReturnValueOnce(refresh.promise)
    vi.advanceTimersByTime(2000)
    await wrapper.get('button[type="button"]').trigger('click')
    await flushPromises()

    poll.resolve(result === 'success' ? Response.json({ pairings: [pairing] }) : Response.error())
    await flushPromises()
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.cancel_success')
    expect(wrapper.get('#pairing-input').element.value).toBe('')
    refresh.resolve(Response.json({ pairings: [tablet] }))
    await flushPromises()
    expect(wrapper.get('#pairing-input').element.value).toBe(tablet.id)
  })

  it.each([
    ['an HTTP error', () => Response.json({ csrf_token: token }, { status: 401 })],
    ['a missing token', () => Response.json({})],
    ['a blank token', () => Response.json({ csrf_token: '  ' })],
    ['an invalid token type', () => Response.json({ csrf_token: 42 })],
    ['a malformed response', () => new Response('not JSON')],
    ['a network error', () => Promise.reject(new Error('offline'))],
  ])('does not submit or clear the form after %s fetching the token', async (_, response) => {
    fetch.mockImplementationOnce(response)
    await wrapper.get('form').trigger('submit')
    await flushPromises()

    expect(fetch.mock.calls.map(([url]) => url)).toEqual([pinUrl, tokenUrl])
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.request_failure')
    expect(wrapper.get('#pin-input').element.value).toBe('0123')
    expect(wrapper.get('button[type="submit"]').element.disabled).toBe(false)
  })

  it('keeps the original request while waiting and prevents double submission', async () => {
    const pending = Promise.withResolvers()
    fetch.mockReturnValueOnce(pending.promise)
    await wrapper.get('form').trigger('submit')
    await wrapper.get('form').trigger('submit')
    expect(wrapper.get('button[type="button"]').element.disabled).toBe(true)
    expect(wrapper.get('button[type="submit"]').element.disabled).toBe(true)
    await wrapper.setData({ selectedPairingId: 'another-device' })
    pending.resolve(Response.json({ csrf_token: token }))
    await flushPromises()

    const posts = fetch.mock.calls.filter(([, options]) => options.method === 'POST')
    expect(posts).toHaveLength(1)
    expect(JSON.parse(posts[0][1].body).pairing_id).toBe(pairing.id)
  })

  it('reports CSRF rejection without blaming the PIN or replaying the request', async () => {
    fetch.mockResolvedValueOnce(Response.json({ csrf_token: 'stale' }))
    await wrapper.get('form').trigger('submit')
    await flushPromises()

    expect(notifyKey.error).toHaveBeenCalledOnce()
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.request_failure')
    expect(fetch.mock.calls.filter(([, options]) => options.method === 'POST')).toHaveLength(1)
    expect(wrapper.get('#pin-input').element.value).toBe('0123')
  })

  it('requires a selection before fetching a token', async () => {
    await wrapper.get('#pairing-input').setValue('')
    await wrapper.get('form').trigger('submit')
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.select_pairing_required')
    expect(fetch).toHaveBeenCalledOnce()
  })

  it('rejects a malformed result without clearing the PIN', async () => {
    fetch.mockResolvedValueOnce(Response.json({ csrf_token: token }))
      .mockResolvedValueOnce(Response.json({ status: 'true' }))
    await wrapper.get('form').trigger('submit')
    await flushPromises()
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.request_failure')
    expect(wrapper.get('#pin-input').element.value).toBe('0123')
  })

  it('reports an unsuccessful cancellation', async () => {
    fetch.mockResolvedValueOnce(Response.json({ csrf_token: token }))
      .mockResolvedValueOnce(Response.json({ status: false }))
    await wrapper.get('button[type="button"]').trigger('click')
    await flushPromises()
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.cancel_failure')
  })

  it('keeps the pairing failure message for a negative handshake result', async () => {
    fetch.mockResolvedValueOnce(Response.json({ csrf_token: token }))
      .mockResolvedValueOnce(Response.json({ status: false }))
    await wrapper.get('form').trigger('submit')
    await flushPromises()
    expect(wrapper.get('[role="alert"]').text()).toBe('pin.pair_failure')
  })
})
