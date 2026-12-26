import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { ref } from 'vue'

import AudioVideo from '../../src_assets/common/assets/web/configs/tabs/AudioVideo.vue'
import configTabs from '../../src_assets/common/assets/web/configs/config_tabs.json'
import configDocumentation from '../../docs/configuration.md?raw'
import configurationShortcuts from '../../docs/configuration.js?raw'

function mountAudioVideo(platform, overrides = {}) {
  const config = structuredClone(configTabs.find(tab => tab.id === 'av').options)
  Object.assign(config, overrides)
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

describe('audio sink menus', () => {
  function discover(sinks) {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue(Response.json({ status: true, sinks })))
  }

  async function enterManually(wrapper, id) {
    await wrapper.get('#' + id + ' option:last-child').setSelected()
    const menu = wrapper.get('#' + id).element
    expect(menu.selectedIndex).toBe(menu.options.length - 1)
    return wrapper.get('#' + id + '_manual')
  }

  it('shares one discovery request and saves the two Windows device IDs independently', async () => {
    discover({ '{speaker}': 'Speakers', '{steam}': 'Steam Streaming Speakers' })
    const { wrapper, config } = mountAudioVideo('windows')
    await flushPromises()
    expect(fetch).toHaveBeenCalledTimes(1)
    expect(fetch).toHaveBeenCalledWith('./api/audio-sinks')
    expect(wrapper.find('datalist').exists()).toBe(false)
    const audio = wrapper.get('select#audio_sink')
    const virtual = wrapper.get('select#virtual_sink')
    for (const menu of [audio, virtual]) {
      expect(menu.element.value).toBe('')
      expect(menu.findAll('option').map(option => option.text())).toEqual([
        '_common.auto', 'Speakers', 'Steam Streaming Speakers', 'config.audio_sink_manual',
      ])
    }
    await audio.setValue('{speaker}')
    await virtual.setValue('{steam}')
    expect(config.audio_sink).toBe('{speaker}')
    expect(config.virtual_sink).toBe('{steam}')
    await audio.setValue('')
    expect(config.audio_sink).toBe('')
    expect(config.virtual_sink).toBe('{steam}')
    await virtual.setValue('')
    expect(config.virtual_sink).toBe('')
    wrapper.unmount()
  })

  it('distinguishes duplicate names and restores a saved endpoint without changing a manual name', async () => {
    discover({ '{id-1}': 'Speakers', '{id-2}': 'Speakers' })
    const { wrapper, config } = mountAudioVideo('windows', { audio_sink: '{id-2}', virtual_sink: 'Speakers' })
    await flushPromises()
    const audio = wrapper.get('#audio_sink')
    expect(audio.element.value).toBe('{id-2}')
    expect(audio.get('option[value="{id-1}"]').text()).toContain('{id-1}')
    expect(audio.get('option[value="{id-2}"]').text()).toContain('{id-2}')
    expect(wrapper.get('#virtual_sink_manual').element.value).toBe('Speakers')
    expect(config.virtual_sink).toBe('Speakers')
    expect(wrapper.find('#virtual_sink_hint').exists()).toBe(false)
    wrapper.unmount()
  })

  it.each(['audio_sink', 'virtual_sink'])('allows a custom %s and keeps its hint associated with the text field', async id => {
    discover({ '{id}': 'Speakers' })
    const { wrapper, config } = mountAudioVideo('windows')
    await flushPromises()
    const input = await enterManually(wrapper, id)
    expect(config[id]).toBe('')
    await input.setValue('My Offline Sink')
    expect(config[id]).toBe('My Offline Sink')
    expect(input.element.validity.valid).toBe(true)
    const hint = wrapper.get('output#' + id + '_hint')
    expect(hint.text()).toBe('config.audio_sink_not_detected')
    expect(hint.attributes('for')).toBe(input.attributes('id'))
    expect(input.attributes('aria-describedby')).toBe(hint.attributes('id'))
    await input.setValue('Speakers')
    expect(config[id]).toBe('Speakers')
    expect(input.attributes('aria-describedby')).toBeUndefined()
    await input.setValue('')
    expect(wrapper.find('#' + id + '_hint').exists()).toBe(false)
    await wrapper.get('#' + id).setValue('{id}')
    expect(config[id]).toBe('{id}')
    expect(wrapper.find('#' + id + '_manual').exists()).toBe(false)
    wrapper.unmount()
  })

  it.each(['linux', 'freebsd', 'macos'])('lists platform values on %s and keeps Virtual Sink Windows-only', async platform => {
    const name = platform === 'macos' ? 'BlackHole 2ch' : 'alsa_output.usb-1'
    discover({ [name]: platform === 'macos' ? name : 'USB Speakers' })
    const { wrapper, config } = mountAudioVideo(platform)
    await flushPromises()
    expect(wrapper.find('#virtual_sink').exists()).toBe(false)
    const audio = wrapper.get('select#audio_sink')
    expect(audio.findAll('option')[1].text()).toContain(name)
    await audio.setValue(name)
    expect(config.audio_sink).toBe(name)
    const input = await enterManually(wrapper, 'audio_sink')
    expect(input.element.value).toBe(name)
    await input.setValue('custom')
    expect(config.audio_sink).toBe('custom')
    wrapper.unmount()
  })

  it('does not interrupt typing when discovery finishes or a partial name matches', async () => {
    let respond
    vi.stubGlobal('fetch', vi.fn(() => new Promise(resolve => { respond = resolve })))
    const { wrapper, config } = mountAudioVideo('linux')
    const input = await enterManually(wrapper, 'audio_sink')
    await input.setValue('usb')
    respond(Response.json({ sinks: { usb: 'USB' } }))
    await flushPromises()
    expect(wrapper.find('#audio_sink_hint').exists()).toBe(false)
    await wrapper.get('#audio_sink_manual').setValue('usb-2')
    expect(config.audio_sink).toBe('usb-2')
    wrapper.unmount()
  })

  it('preserves unlisted saved values even when there are no detected devices', async () => {
    discover({})
    const { wrapper, config } = mountAudioVideo('windows', { virtual_sink: 'Virtual Cable' })
    await flushPromises()
    expect(wrapper.get('#virtual_sink_manual').element.value).toBe('Virtual Cable')
    expect(wrapper.get('#virtual_sink_hint').text()).toBe('config.audio_sink_not_detected')
    await wrapper.get('#virtual_sink').setValue('')
    expect(config.virtual_sink).toBe('')
    wrapper.unmount()
  })

  it.each([{}, { status: false }])('skips the missing device hint when the server cannot list sinks', async body => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue(Response.json(body)))
    const { wrapper } = mountAudioVideo('linux')
    await flushPromises()
    const input = await enterManually(wrapper, 'audio_sink')
    await input.setValue('manual')
    expect(wrapper.find('#audio_sink_hint').exists()).toBe(false)
    wrapper.unmount()
  })

  it('allows a saved manual value to be cleared after a failed HTTP request', async () => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue(new Response(null, { status: 503 })))
    const { wrapper, config } = mountAudioVideo('windows', { virtual_sink: 'Offline' })
    await flushPromises()
    expect(wrapper.get('#virtual_sink_manual').element.value).toBe('Offline')
    expect(wrapper.find('#virtual_sink_hint').exists()).toBe(false)
    await wrapper.get('#virtual_sink').setValue('')
    expect(config.virtual_sink).toBe('')
    expect(wrapper.find('#virtual_sink_manual').exists()).toBe(false)
    wrapper.unmount()
  })

  it('keeps both Windows fields usable after a network error', async () => {
    vi.stubGlobal('fetch', vi.fn().mockRejectedValue(new Error('offline')))
    const { wrapper, config } = mountAudioVideo('windows', { audio_sink: '{saved}' })
    await flushPromises()
    expect(wrapper.get('#audio_sink_manual').element.value).toBe('{saved}')
    const input = await enterManually(wrapper, 'virtual_sink')
    await input.setValue('{manual-id}')
    expect(config.virtual_sink).toBe('{manual-id}')
    expect(wrapper.find('#virtual_sink_hint').exists()).toBe(false)
    wrapper.unmount()
  })
})

describe('virtual display options', () => {
  it.each([
    ['enabled', 'disabled'],
    ['true', 'false'],
    ['yes', 'no'],
    ['on', 'off'],
    ['1', '0'],
  ])('follow the checkbox when the saved value is %s', async (on, off) => {
    const { wrapper, config } = mountAudioVideo('linux', { virtual_display: on })
    const expectEnabled = enabled => {
      expect(wrapper.get('#virtual_display').element.checked).toBe(enabled)
      expect(wrapper.find('#virtual_display_pointer').exists()).toBe(enabled)
      expect(wrapper.find('display-output-selector-stub').exists()).toBe(!enabled)
    }
    expectEnabled(true)
    await wrapper.get('#virtual_display').setValue(false)
    expect(config.virtual_display).toBe(off)
    expectEnabled(false)
    await wrapper.get('#virtual_display').setValue(true)
    expect(config.virtual_display).toBe(on)
    expectEnabled(true)
    wrapper.unmount()
  })

  it('shows the output selector on Windows, which has no virtual display option', () => {
    const { wrapper } = mountAudioVideo('windows', { virtual_display: 'on' })
    expect(wrapper.find('#virtual_display').exists()).toBe(false)
    expect(wrapper.find('#virtual_display_pointer').exists()).toBe(false)
    expect(wrapper.find('display-output-selector-stub').exists()).toBe(true)
    wrapper.unmount()
  })
})

describe('externally managed audio configuration', () => {
  it('renders after the existing Windows audio controls and preserves its saved value', async () => {
    const { wrapper, config } = mountAudioVideo('windows')
    expect(wrapper.findAll('select, input').map(field => field.attributes('id'))).toEqual([
      'audio_sink',
      'virtual_sink',
      'install_steam_audio_drivers',
      'stream_audio',
      'external_audio',
    ])
    await wrapper.get('#install_steam_audio_drivers').setValue(false)
    await wrapper.get('#stream_audio').setValue(false)
    expect(config.install_steam_audio_drivers).toBe('disabled')
    expect(config.stream_audio).toBe('disabled')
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
