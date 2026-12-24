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

describe('copying an application as JSON', () => {
  it('copies only the selected saved application and leaves its shortcut ID intact', async () => {
    const writeText = vi.fn().mockResolvedValue(undefined)
    vi.stubGlobal('navigator', { clipboard: { writeText } })
    const chosen = { name: 'Arcade', 'sunshine-id': 42, 'prep-cmd': [{ do: 'start', elevated: false }] }
    vi.stubGlobal('fetch', vi.fn(async url => ({
      json: async () => url === './api/apps'
        ? { apps: [{ name: 'Other' }, chosen], env: { PRIVATE: 'hidden' } }
        : { platform: 'windows', version: '1.0.0', tag_name: 'v1.0.0' },
    })))
    const wrapper = mount(Apps, {
      global: {
        mocks: { $t: key => key },
        stubs: { 'i18n-t': true },
      },
    })
    await flushPromises()
    await wrapper.get('#app-search').setValue('arc')
    const status = wrapper.get('.app-card output')
    expect(status.text()).toBe('')
    const copy = wrapper.get('button[aria-label="apps.copy_json"]')
    await copy.trigger('click')
    await flushPromises()

    expect(writeText).toHaveBeenCalledOnce()
    expect(JSON.parse(writeText.mock.calls[0][0])).toEqual({ name: 'Arcade', 'prep-cmd': chosen['prep-cmd'] })
    expect(chosen['sunshine-id']).toBe(42)
    expect(status.text()).toBe('apps.copy_success')

    writeText.mockRejectedValueOnce(new Error('denied'))
    await copy.trigger('click')
    await flushPromises()
    expect(status.text()).toBe('apps.copy_failed')
    expect(apiFetch).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it.each([undefined, { writeText: vi.fn().mockRejectedValue(new Error('denied')) }])(
    'reports unavailable or denied clipboard access without claiming success',
    async clipboard => {
      vi.stubGlobal('navigator', { clipboard })
      const ctx = { copyStatus: 'apps.copy_success' }
      const app = { name: 'Desktop' }
      await Apps.methods.copyApp.call(ctx, app)
      expect(ctx.copyTarget).toBe(app)
      expect(ctx.copyStatus).toBe('apps.copy_failed')
    },
  )
})
