import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, expect, it, vi } from 'vitest'

import Apps from '../../src_assets/common/assets/web/Apps.vue'

afterEach(() => vi.unstubAllGlobals())

it('uses the Applications heading translation for the navigation link', async () => {
  vi.stubGlobal('fetch', async () => ({
    json: async () => ({ apps: [], version: '2026.927.1200', tag_name: 'v2026.927.1200' }),
  }))

  const wrapper = mount(Apps, {
    global: {
      mocks: { $t: key => key },
      stubs: {
        RouterLink: { template: '<a><slot /></a>' },
        ThemeToggle: true,
        Notification: true,
        'i18n-t': true,
      },
    },
  })
  await flushPromises()

  expect(wrapper.get('nav [to="/apps"]').text()).toBe(wrapper.get('h1').text())
  wrapper.unmount()
})
