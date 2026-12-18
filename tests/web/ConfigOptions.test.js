import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'

import Config from '../../src_assets/common/assets/web/Config.vue'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<nav />' },
}))

const options = {
  qsv: [
    { key: 'qsv_coder', default: 'auto', values: ['auto', 'cabac'], labels: { auto: 'config.ffmpeg_auto' } },
    { key: 'qsv_slow_hevc', default: 'disabled', type: 'checkbox', description: true },
  ],
  sw: [{ key: 'sw_preset', default: 'superfast', values: ['fast', 'superfast'], description: true }],
  vt: [{ key: 'vt_realtime', default: 'enabled', type: 'checkbox' }],
  vulkan: [{ key: 'vk_rc_mode', default: 2, values: [0, 2, 4] }],
}

let wrapper

async function openConfig(hash, data) {
  window.history.replaceState(null, '', hash)
  const fetch = vi.fn()
    .mockResolvedValueOnce({ json: async () => structuredClone(data) })
    .mockResolvedValue({ status: 200 })
  vi.stubGlobal('fetch', fetch)
  wrapper = mount(Config, {
    global: {
      mocks: { $t: key => key },
      stubs: { General: true },
    },
  })
  await flushPromises()
  expect(fetch).toHaveBeenCalledWith('./api/config?include=options')
  return fetch
}

afterEach(() => {
  wrapper?.unmount()
  window.history.replaceState(null, '', '/')
  vi.unstubAllGlobals()
})

describe('server-provided configuration options', () => {
  it('follows a field link after loading, preserves saved values and posts only settings', async () => {
    const settings = { platform: 'windows', status: true, version: '1', qsv_coder: 'cabac', custom: 'keep' }
    const fetch = await openConfig('#qsv_coder', { settings, options })
    const coder = wrapper.get('#intel-quicksync-encoder #qsv_coder')
    expect(coder.element.value).toBe('cabac')
    expect(coder.findAll('option').map(option => option.text())).toEqual(['config.ffmpeg_auto', 'config.qsv_coder_cabac'])
    expect(wrapper.get('label[for="qsv_coder"]').text()).toBe('config.qsv_coder')
    expect(wrapper.text()).toContain('config.qsv_slow_hevc_desc')
    expect(wrapper.get('#qsv_slow_hevc').element.checked).toBe(false)
    await wrapper.get('#qsv_slow_hevc').setValue(true)
    await coder.setValue('auto')
    await wrapper.get('.config-actions .btn-primary').trigger('click')
    const [url, request] = fetch.mock.calls[1]
    expect(url).toBe('./api/config')
    expect(request.method).toBe('POST')
    expect(JSON.parse(request.body)).toEqual({ custom: 'keep', qsv_slow_hevc: 'enabled' })
  })

  it('adds a new field to the form and search without a matching frontend default', async () => {
    const sw = [...options.sw, { key: 'future_switch', default: 'enabled', type: 'checkbox' }]
    await openConfig('#sw', { settings: { platform: 'macos' }, options: { ...options, sw } })
    expect(wrapper.get('#software-encoder #future_switch').element.checked).toBe(true)
    expect(wrapper.get('#sw_preset').element.value).toBe('superfast')
    expect(wrapper.text()).toContain('config.sw_preset_desc')
    expect(wrapper.text()).not.toContain('config.future_switch_desc')
    const labels = wrapper.findAll('#config-options option').map(option => option.attributes('value'))
    expect(labels).toContain('Future Switch')
    expect(labels).toContain('Vt Realtime')
    expect(labels).not.toContain('Qsv Coder')
    expect(labels).not.toContain('Vk Rc Mode')
  })

  it('omits a numeric default after switching away and back', async () => {
    const fetch = await openConfig('#vulkan', { settings: { platform: 'linux' }, options })
    const mode = wrapper.get('#vulkan-encoder #vk_rc_mode')
    expect(mode.element.value).toBe('2')
    await mode.setValue('4')
    await mode.setValue('2')
    await wrapper.get('.config-actions .btn-primary').trigger('click')
    expect(JSON.parse(fetch.mock.calls[1][1].body)).toEqual({})
  })

  it('keeps the save button unavailable if editor metadata is missing', async () => {
    await openConfig('#sw', { settings: { platform: 'windows' } })
    expect(wrapper.get('[role="alert"]').text()).toBe('config.configuration_load_failed')
    expect(wrapper.find('.config-actions').exists()).toBe(false)
  })
})
