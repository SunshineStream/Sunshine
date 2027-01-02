import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))

import Config from '../../src_assets/common/assets/web/Config.vue'

const globalOptions = {
  mocks: { $t: key => key },
  provide: { i18n: { t: key => key } },
  stubs: {
    Navbar: true, General: true, Inputs: true, Network: true, Files: true,
    Advanced: true, ContainerEncoders: true,
    PlatformLayout: { template: '<div><slot /><slot name="windows" /></div>' },
    AdapterNameSelector: true, DisplayOutputSelector: true,
    DisplayDeviceOptions: true, DisplayModesSettings: true,
  },
}

let wrapper
afterEach(() => {
  wrapper?.unmount()
  wrapper = undefined
  vi.unstubAllGlobals()
})

async function mountConfig({ platform, audioFormat, ac3Available = true, eac3Available = true }) {
  vi.stubGlobal('fetch', vi.fn().mockResolvedValue({
    json: () => Promise.resolve({
      status: true,
      platform,
      version: 'test',
      audio_format: audioFormat,
      ac3_available: ac3Available,
      eac3_available: eac3Available,
    }),
  }))
  wrapper = mount(Config, { global: globalOptions })
  await flushPromises()
  wrapper.vm.currentTab = 'av'
  await wrapper.vm.$nextTick()
  return wrapper
}

describe('Dolby audio configuration', () => {
  it.each(['windows', 'linux', 'macos', 'freebsd'])('offers the Dolby selector on %s', async platform => {
    const page = await mountConfig({ platform, audioFormat: 'eac3' })
    const format = page.get('#audio_format')

    expect(format.element.value).toBe('eac3')
    expect(format.element.disabled).toBe(false)
    expect(format.findAll('option').map(option => option.element.value)).toEqual(['opus', 'ac3', 'eac3'])
    expect(format.findAll('option').every(option => !option.element.disabled)).toBe(true)
    expect(page.vm.config.ac3_available).toBe(true)
    expect(page.vm.config.eac3_available).toBe(true)
  })

  it('preserves a saved Dolby selection when its encoder is available', async () => {
    const page = await mountConfig({ platform: 'linux', audioFormat: 'ac3' })
    const format = page.get('#audio_format')

    expect(format.element.value).toBe('ac3')
    expect(format.element.disabled).toBe(false)
    expect(format.get('option[value="ac3"]').element.disabled).toBe(false)
    expect(format.get('option[value="eac3"]').element.disabled).toBe(false)
  })

  it.each([
    [true, false, false, true],
    [false, true, true, false],
    [false, false, true, true],
  ])('disables only unavailable encoders (AC-3=%s, E-AC-3=%s)', async (ac3Available, eac3Available, ac3Disabled, eac3Disabled) => {
    const page = await mountConfig({
      platform: 'linux',
      audioFormat: 'opus',
      ac3Available,
      eac3Available,
    })
    expect(page.get('option[value="ac3"]').element.disabled).toBe(ac3Disabled)
    expect(page.get('option[value="eac3"]').element.disabled).toBe(eac3Disabled)
  })

  it('retains a saved Dolby value when its encoder is unavailable', async () => {
    const page = await mountConfig({ platform: 'linux', audioFormat: 'ac3', ac3Available: false })
    expect(page.get('#audio_format').element.value).toBe('ac3')
    expect(page.get('option[value="ac3"]').element.disabled).toBe(true)
  })

  it('keeps runtime encoder capabilities out of serialized settings', async () => {
    const page = await mountConfig({ platform: 'linux', audioFormat: 'opus' })
    const serialized = page.vm.serialize()

    expect(page.vm.config.ac3_available).toBe(true)
    expect(page.vm.config.eac3_available).toBe(true)
    expect(serialized).not.toHaveProperty('ac3_available')
    expect(serialized).not.toHaveProperty('eac3_available')
  })

  it('does not expose a server-side high quality audio override', async () => {
    const page = await mountConfig({ platform: 'macos', audioFormat: 'opus' })

    expect(page.find('#high_quality_audio').exists()).toBe(false)
    expect(page.vm.config).not.toHaveProperty('high_quality_audio')
  })
})
