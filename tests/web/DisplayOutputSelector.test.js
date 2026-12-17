import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { ref } from 'vue'

import DisplayOutputSelector from '../../src_assets/common/assets/web/configs/tabs/audiovideo/DisplayOutputSelector.vue'

function mountSelector(platform, output = '') {
  const config = { output_name: output }
  const wrapper = mount(DisplayOutputSelector, {
    props: { platform, config },
    global: {
      mocks: { $t: key => key },
      provide: { platform: ref(platform), i18n: { t: key => key } },
    },
  })
  return { wrapper, config }
}

afterEach(() => vi.unstubAllGlobals())

describe('display output suggestions', () => {
  it('shows friendly labels but saves the device ID, including when two displays have the same name', async () => {
    const displays = { '{one}': 'Studio', '{two}': 'Studio' }
    const request = vi.fn().mockResolvedValue({ ok: true, json: async () => ({ displays }) })
    vi.stubGlobal('fetch', request)
    const { wrapper, config } = mountSelector('windows', '{offline}')
    await flushPromises()

    expect(request).toHaveBeenCalledWith('./api/displays')
    const input = wrapper.get('#output_name')
    expect(input.element.value).toBe('{offline}')
    expect(wrapper.get('#display_help').text()).toContain('config.output_name_adapter')
    const options = wrapper.get('#' + input.attributes('list')).findAll('option')
    expect(options.map(option => option.element.value)).toEqual(['{one}', '{two}'])
    expect(options.map(option => option.element.label)).toEqual(['Studio', 'Studio'])
    expect(wrapper.find('output').exists()).toBe(false)
    await input.setValue(options[1].element.value)
    expect(config.output_name).toBe('{two}')
    expect(wrapper.get('output').text()).toBe('Studio')
    await input.setValue('')
    expect(config.output_name).toBe('')
    expect(wrapper.find('output').exists()).toBe(false)
    wrapper.unmount()
  })

  it.each([['linux', 'DP-1'], ['freebsd', 'HDMI-0'], ['macos', '3']])(
    'keeps manual input on %s even if discovery finishes after typing', async (platform, name) => {
      vi.stubGlobal('fetch', async () => ({ ok: true, json: async () => ({ displays: { [name]: name } }) }))
      const { wrapper, config } = mountSelector(platform)
      const input = wrapper.get('#output_name')
      await input.setValue('manual')
      await flushPromises()
      expect(config.output_name).toBe('manual')
      expect(wrapper.get('#display_help').text()).toBe('config.output_name_suggestions')
      expect(wrapper.get('option').element.value).toBe(name)
      await input.setValue(name)
      expect(config.output_name).toBe(name)
      expect(wrapper.find('output').exists()).toBe(false)
      wrapper.unmount()
    },
  )

  it.each([
    async () => ({ ok: true, json: async () => ({ displays: {} }) }),
    async () => ({ ok: true, json: async () => ({ status: false }) }),
    async () => ({ ok: false }),
    async () => { throw new Error('unavailable') },
  ])('keeps the manual field and log example when discovery has no choices', async request => {
    vi.stubGlobal('fetch', request)
    const { wrapper, config } = mountSelector('windows', '{saved}')
    await flushPromises()
    expect(wrapper.find('datalist').exists()).toBe(false)
    expect(wrapper.get('pre').text()).toContain('device_id')
    expect(config.output_name).toBe('{saved}')
    await wrapper.get('#output_name').setValue('{another}')
    expect(config.output_name).toBe('{another}')
    wrapper.unmount()
  })
})
