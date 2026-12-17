import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { ref } from 'vue'

import AudioVideo from '../../src_assets/common/assets/web/configs/tabs/AudioVideo.vue'
import configTabs from '../../src_assets/common/assets/web/configs/config_tabs.json'
import configDocumentation from '../../docs/configuration.md?raw'
import configurationShortcuts from '../../docs/configuration.js?raw'

function mountAudioVideo(platform) {
  const config = structuredClone(configTabs.find(tab => tab.id === 'av').options)
  const wrapper = mount(AudioVideo, {
    props: { platform, config },
    global: {
      mocks: { $t: key => key },
      provide: {
        platform: ref(platform),
        i18n: { t: key => key },
      },
      stubs: {
        AdapterNameSelector: true,
        DisplayOutputSelector: true,
        DisplayDeviceOptions: true,
        DisplayModesSettings: true,
      },
    },
  })
  return { wrapper, config }
}

afterEach(() => {
  vi.unstubAllGlobals()
  vi.restoreAllMocks()
  document.body.innerHTML = ''
})

describe('audio sink suggestions', () => {
  it('lists friendly names but writes distinct Windows endpoint IDs', async () => {
    const sinks = { '{id-1}': 'Speakers', '{id-2}': 'Speakers' }
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue(Response.json({ sinks })))
    const { wrapper, config } = mountAudioVideo('windows')
    await flushPromises()
    expect(fetch).toHaveBeenCalledWith('./api/audio-sinks')
    const input = wrapper.get('#audio_sink')
    const choices = wrapper.findAll('datalist option')
    expect(input.attributes('list')).toBe(wrapper.get('datalist').attributes('id'))
    expect(choices.map(option => option.element.label)).toEqual(['Speakers', 'Speakers'])
    expect(choices.map(option => option.element.value)).toEqual(Object.keys(sinks))
    expect(config.audio_sink).toBe('')
    await input.setValue(choices[1].element.value)
    expect(config.audio_sink).toBe('{id-2}')
    const hint = wrapper.get('output#audio_sink_hint')
    expect(hint.attributes('for')).toBe(input.attributes('id'))
    expect(input.attributes('aria-describedby')).toBe(hint.attributes('id'))
    expect(hint.text()).toBe('Speakers')
    wrapper.unmount()
  })

  it.each(['linux', 'freebsd', 'macos'])('keeps custom names editable on %s as discovery finishes', async platform => {
    const sink = platform === 'macos' ? 'BlackHole 2ch' : 'alsa_output.usb-1'
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue(Response.json({ sinks: { [sink]: sink } })))
    const { wrapper, config } = mountAudioVideo(platform)
    const input = wrapper.get('#audio_sink')
    await input.setValue('My Offline Sink')
    await flushPromises()
    expect(config.audio_sink).toBe('My Offline Sink')
    expect(input.element.validity.valid).toBe(true)
    expect(wrapper.get('#audio_sink_hint').text()).toBe('config.audio_sink_not_detected')
    await input.setValue(wrapper.get('datalist option').element.value)
    expect(config.audio_sink).toBe(sink)
    expect(wrapper.find('#audio_sink_hint').exists()).toBe(false)
    expect(input.attributes('aria-describedby')).toBeUndefined()
    await input.setValue('')
    expect(wrapper.find('#audio_sink_hint').exists()).toBe(false)
    wrapper.unmount()
  })

  it('recognizes a manually entered Windows friendly name without replacing it with an ID', async () => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue(Response.json({ sinks: { '{id}': 'Speakers' } })))
    const { wrapper, config } = mountAudioVideo('windows')
    await flushPromises()
    await wrapper.get('#audio_sink').setValue('Speakers')
    expect(config.audio_sink).toBe('Speakers')
    expect(wrapper.find('#audio_sink_hint').exists()).toBe(false)
    wrapper.unmount()
  })

  it.each([{}, { status: false }])('skips the missing device hint when the server cannot list sinks', async body => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue(Response.json(body)))
    const { wrapper } = mountAudioVideo('linux')
    await flushPromises()
    await wrapper.get('#audio_sink').setValue('manual')
    expect(wrapper.find('#audio_sink_hint').exists()).toBe(false)
    wrapper.unmount()
  })

  it('keeps manual entry available when discovery fails', async () => {
    vi.stubGlobal('fetch', vi.fn().mockRejectedValue(new Error('offline')))
    const { wrapper, config } = mountAudioVideo('windows')
    await flushPromises()
    await wrapper.get('#audio_sink').setValue('{manual-id}')
    expect(config.audio_sink).toBe('{manual-id}')
    expect(wrapper.find('#audio_sink_hint').exists()).toBe(false)
    wrapper.unmount()
  })
})

describe('externally managed audio configuration', () => {
  it('renders after the existing Windows audio controls and preserves its saved value', async () => {
    const { wrapper, config } = mountAudioVideo('windows')
    expect(wrapper.findAll('input').map(input => input.attributes('id'))).toEqual([
      'audio_sink',
      'virtual_sink',
      'install_steam_audio_drivers',
      'stream_audio',
      'external_audio',
    ])
    expect(config.external_audio).toBe('disabled')
    expect(wrapper.get('#external_audio').element.checked).toBe(false)
    await wrapper.get('#external_audio').setValue(true)
    expect(config.external_audio).toBe('enabled')
    await wrapper.get('#external_audio').setValue(false)
    expect(config.external_audio).toBe('disabled')
    wrapper.unmount()
  })

  it.each(['linux', 'freebsd', 'macos'])('keeps the Windows-only option hidden on %s', platform => {
    const { wrapper } = mountAudioVideo(platform)
    expect(wrapper.find('#external_audio').exists()).toBe(false)
    expect(wrapper.find('#stream_audio').exists()).toBe(true)
    wrapper.unmount()
  })

  it('provides the standard documentation table and a working configuration shortcut', () => {
    const section = configDocumentation.split('### external_audio\n')[1].split('\n### ')[0]
    // Doxygen emits configuration headings as h2 and gives tables this class.
    document.body.innerHTML = '<input id="host-authority" value="localhost:47990">'
      + '<h2>external_audio</h2>' + section.replace('<table>', '<table class="doxtable">')
    const rows = [...document.querySelectorAll('tr')]
    expect(rows.map(row => row.cells[0].textContent.trim())).toEqual(['Description', 'Default', 'Example'])
    expect(rows[0].textContent).toContain('This option is only supported on Windows.')
    expect(rows[1].textContent).toContain('disabled')
    expect(rows[2].textContent).toContain('external_audio = enabled')

    new Function('document', configurationShortcuts)(document)
    document.dispatchEvent(new Event('DOMContentLoaded'))
    const button = document.querySelector('.open-button')
    expect(button.textContent).toBe('Open configuration')
    const open = vi.spyOn(window, 'open').mockImplementation(() => null)
    button.click()
    expect(open).toHaveBeenCalledWith('https://localhost:47990/config/#external_audio', '_blank', 'noopener')
  })
})
