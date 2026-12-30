import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { ref } from 'vue'

import { loginRequired } from '../../src_assets/common/assets/web/fetch_utils'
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

afterEach(() => {
  vi.unstubAllGlobals()
  loginRequired.value = false
})

describe('display output selection', () => {
  it('requests login when the session expires during display discovery', async () => {
    const request = vi.fn().mockResolvedValue(new Response(null, { status: 401 }))
    vi.stubGlobal('fetch', request)
    const { wrapper } = mountSelector('linux')
    await flushPromises()
    expect(loginRequired.value).toBe(true)
    expect(request).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('shows friendly labels but saves the device ID, including when two displays have the same name', async () => {
    const displays = { '{one}': 'Studio', '{two}': 'Studio' }
    const request = vi.fn().mockResolvedValue({ ok: true, json: async () => ({ displays }) })
    vi.stubGlobal('fetch', request)
    const { wrapper, config } = mountSelector('windows', '{offline}')
    await flushPromises()

    expect(request).toHaveBeenCalledWith('./api/displays')
    const menu = wrapper.get('select#output_name')
    expect(wrapper.get('#output_name_manual').element.value).toBe('{offline}')
    expect(wrapper.get('#display_help').text()).toContain('config.output_name_adapter')
    expect(menu.get('option[value="{one}"]').text()).toContain('Studio ({one})')
    expect(menu.get('option[value="{two}"]').text()).toContain('Studio ({two})')
    await menu.setValue('{two}')
    expect(config.output_name).toBe('{two}')
    expect(wrapper.find('#output_name_manual').exists()).toBe(false)
    await menu.get('option:last-child').setSelected()
    const manual = wrapper.get('#output_name_manual')
    expect(manual.element.value).toBe('{two}')
    await manual.setValue('{other}')
    expect(config.output_name).toBe('{other}')
    await menu.setValue('')
    expect(config.output_name).toBe('')
    expect(wrapper.find('#output_name_manual').exists()).toBe(false)
    wrapper.unmount()
  })

  it('selects a saved display after discovery without hiding other displays', async () => {
    const displays = { '3': 'Studio', '4': 'Office' }
    vi.stubGlobal('fetch', async () => ({ ok: true, json: async () => ({ displays }) }))
    const { wrapper, config } = mountSelector('macos', '3')
    await flushPromises()
    const menu = wrapper.get('select#output_name')
    expect(menu.element.value).toBe('3')
    expect(menu.findAll('option').map(option => option.text())).toEqual([
      '_common.auto', 'Studio', 'Office', 'config.output_name_manual',
    ])
    expect(wrapper.find('#output_name_manual').exists()).toBe(false)
    await menu.setValue('4')
    expect(config.output_name).toBe('4')
    wrapper.unmount()
  })

  it.each([['linux', 'DP-1'], ['freebsd', 'HDMI-0'], ['macos', '3']])(
    'keeps the editor open on %s when discovery finds the value being typed', async (platform, name) => {
      let finish
      vi.stubGlobal('fetch', () => new Promise(resolve => { finish = resolve }))
      const { wrapper, config } = mountSelector(platform, 'offline')
      const input = wrapper.get('#output_name_manual')
      await input.setValue(name)
      finish({ ok: true, json: async () => ({ displays: { [name]: name } }) })
      await flushPromises()
      expect(wrapper.get('#output_name_manual').element).toBe(input.element)
      expect(config.output_name).toBe(name)
      expect(wrapper.get('#display_help').text()).toBe('config.output_name_suggestions')
      expect(wrapper.get('select option:nth-child(2)').text()).toBe(name)
      await input.setValue('')
      expect(wrapper.get('#output_name_manual').element.value).toBe('')
      expect(config.output_name).toBe('')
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
    expect(wrapper.findAll('select#output_name option')).toHaveLength(2)
    expect(wrapper.get('pre').text()).toContain('device_id')
    expect(config.output_name).toBe('{saved}')
    await wrapper.get('#output_name_manual').setValue('{another}')
    expect(config.output_name).toBe('{another}')
    wrapper.unmount()
  })
})
