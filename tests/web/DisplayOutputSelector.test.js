import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { ref } from 'vue'

import DisplayOutputSelector from '../../src_assets/common/assets/web/configs/tabs/audiovideo/DisplayOutputSelector.vue'

function mountSelector(platform, output = '', settings = {}) {
  const config = { output_name: output, ...settings }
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

describe('display output selection', () => {
  it('keeps empty and offline positions and detects a second ID for the same capture target', async () => {
    const displays = { panel: 'Primary', left: 'Office', mirror: 'Clone', right: 'Studio' }
    const active = { panel: 'DISPLAY1', mirror: 'DISPLAY1', right: 'DISPLAY3' }
    vi.stubGlobal('fetch', async () => ({ ok: true, json: async () => ({ displays, active, primary: 'panel' }) }))
    const { wrapper, config } = mountSelector('windows', '', { monitor_count: 3, monitor_outputs: [] })
    await flushPromises()
    expect(wrapper.findAll('#monitor_outputs input')).toHaveLength(2)
    expect(wrapper.findAll('#monitor_output_options option')).toHaveLength(4)
    const second = wrapper.get('#monitor_output_1')
    const third = wrapper.get('#monitor_output_2')
    await third.setValue('right')
    expect(config.monitor_outputs).toEqual(['', 'right'])
    expect(wrapper.get('#monitor_outputs').text()).toContain('Studio')
    await second.setValue('left')
    expect(wrapper.get('#monitor_outputs .text-warning').text()).toBe('config.monitor_outputs_unavailable')
    await second.setValue('mirror')
    expect(wrapper.get('#monitor_outputs .text-warning').text()).toBe('config.monitor_outputs_unavailable')
    await second.setValue('right')
    expect(third.classes()).toContain('is-invalid')
    await second.setValue('')
    expect(third.classes()).not.toContain('is-invalid')
    expect(config.monitor_outputs).toEqual(['', 'right'])
    await third.setValue('')
    expect(config.monitor_outputs).toEqual([])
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
