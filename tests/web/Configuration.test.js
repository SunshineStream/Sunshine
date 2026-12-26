import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'

import Config from '../../src_assets/common/assets/web/Config.vue'
import configTabs, { definitions } from '../../src_assets/common/assets/web/configs/config_tabs.js'
import DisplayDeviceOptions from '../../src_assets/common/assets/web/configs/tabs/audiovideo/DisplayDeviceOptions.vue'
import IntelQuickSyncEncoder from '../../src_assets/common/assets/web/configs/tabs/encoders/IntelQuickSyncEncoder.vue'
import Advanced from '../../src_assets/common/assets/web/configs/tabs/Advanced.vue'
import General from '../../src_assets/common/assets/web/configs/tabs/General.vue'
import Inputs from '../../src_assets/common/assets/web/configs/tabs/Inputs.vue'
import Network from '../../src_assets/common/assets/web/configs/tabs/Network.vue'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))

const globalOptions = {
  mocks: {
    $t: key => key,
  },
  stubs: {
    Checkbox: true,
    Info: true,
    PlatformLayout: {
      template: '<div><slot name="windows" /></div>',
    },
    Play: true,
    Plus: true,
    Shield: true,
    Trash2: true,
    TriangleAlert: true,
    Undo: true,
  },
}

describe('package update defaults', () => {
  afterEach(() => vi.unstubAllGlobals())

  async function mountConfig(settings = {}) {
    const fetch = vi.fn(async () => ({
      status: 200,
      json: async () => ({
        platform: 'linux',
        update_defaults: { source: 'custom', check_command: 'probe --latest', command: 'upgrade sunshine' },
        ...settings,
      }),
    }))
    vi.stubGlobal('fetch', fetch)
    const wrapper = mount(Config, {
      global: {
        mocks: globalOptions.mocks,
        stubs: { ContainerEncoders: true },
      },
    })
    await flushPromises()
    const save = async () => {
      await wrapper.vm.save()
      return JSON.parse(fetch.mock.lastCall[1].body)
    }
    return { wrapper, save }
  }

  it('builds the editor from unique typed settings', () => {
    const keys = configTabs.flatMap(tab => Object.keys(tab.options))
    expect(keys.length).toBe(Object.keys(definitions).length)
    for (const tab of configTabs) {
      for (const [key, value] of Object.entries(tab.options)) {
        expect(definitions[key].default).toEqual(value)
        expect(typeof definitions[key].overridable).toBe('boolean')
        expect(definitions[key].type).toBeTruthy()
      }
    }
    expect(definitions.port.overridable).toBe(false)
    expect(definitions.max_stream_resolution.overridable).toBe(true)
  })

  it('shows rejected settings and allows a corrected save', async () => {
    const { wrapper } = await mountConfig()
    fetch.mockResolvedValueOnce({ status: 400, json: async () => ({ error: 'Invalid configuration option: port' }) })
    expect(await wrapper.vm.save()).toBe(false)
    expect(wrapper.get('[role="alert"]').text()).toContain('port')
    expect(wrapper.vm.saved).toBe(false)
    expect(await wrapper.vm.save()).toBe(true)
    expect(wrapper.find('[role="alert"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('shows the package defaults without saving or enabling them', async () => {
    const { wrapper, save } = await mountConfig()
    const enabled = wrapper.get('#update_command_enabled')
    expect(wrapper.get('#update_source').element.value).toBe('custom')
    expect(wrapper.get('#update_check_command').element.value).toBe('probe --latest')
    expect(wrapper.get('#update_command_desc code').text()).toBe('upgrade sunshine')
    expect(enabled.element.checked).toBe(false)
    expect(await save()).toEqual({})
    await enabled.setValue(true)
    expect(await save()).toEqual({ update_command_enabled: 'enabled' })
    await wrapper.get('#update_source').setValue('github')
    expect(enabled.element.checked).toBe(false)
    expect(wrapper.find('#update_command_desc code').exists()).toBe(false)
    expect(await save()).toEqual({ update_source: 'github' })
    wrapper.unmount()
  })

  it.each([
    ['windows', ['winget']],
    ['macos', ['homebrew']],
    ['linux', ['homebrew', 'pacman', 'aur', 'flathub', 'copr']],
    ['freebsd', []],
    ['unknown', []],
  ])('offers update sources for the %s host', async (platform, sources) => {
    const { wrapper } = await mountConfig({ platform })
    expect(wrapper.findAll('#update_source option').map(option => option.element.value))
      .toEqual(['github', ...sources, 'custom'])
    wrapper.unmount()
  })

  it('keeps the native Cloudsmith preset available after selecting a different source', async () => {
    const { wrapper, save } = await mountConfig({
      update_defaults: { source: 'cloudsmith', check_command: '', command: 'apk upgrade --update-cache sunshine' },
    })
    const source = wrapper.get('#update_source')
    const enabled = wrapper.get('#update_command_enabled')
    expect(source.element.value).toBe('cloudsmith')
    expect(wrapper.get('#update_command_desc code').text()).toBe('apk upgrade --update-cache sunshine')
    await enabled.setValue(true)
    await source.setValue('copr')
    expect(enabled.element.checked).toBe(false)
    expect(wrapper.find('#update_command_desc code').exists()).toBe(false)
    expect(await save()).toEqual({ update_source: 'copr' })
    await source.setValue('cloudsmith')
    expect(await save()).toEqual({})
    wrapper.unmount()
  })

  it('warns Windows Lite users before running the GitHub installer', async () => {
    const { wrapper, save } = await mountConfig({
      platform: 'windows',
      update_defaults: { source: 'github', check_command: '', command: 'scripts/sunshine-update.ps1 {tag}' },
    })
    expect(wrapper.get('#update_source').element.value).toBe('github')
    expect(wrapper.get('[role="note"]').text()).toBe('config.update_command_portable_warning')
    expect(wrapper.get('#update_command_desc code').text()).toBe('scripts/sunshine-update.ps1 {tag}')
    expect(wrapper.get('#update_command_enabled').element.checked).toBe(false)
    expect(await save()).toEqual({})
    await wrapper.get('#update_command').setValue('notify')
    expect(wrapper.find('[role="note"]').exists()).toBe(false)
    await wrapper.get('#update_command').setValue('')
    await wrapper.get('#update_source').setValue('winget')
    expect(wrapper.find('[role="note"]').exists()).toBe(false)
    expect(await save()).toEqual({ update_source: 'winget' })
    wrapper.unmount()
  })

  it.each([
    ['TRUE', 'true', { update_command_enabled: 'false' }],
    ['Enabled', 'enabled', {}],
    [' ON ', 'on', { update_command_enabled: 'off' }],
  ])('shows the active update command for %s', async (value, normalized, disabled) => {
    const { wrapper, save } = await mountConfig({ update_command_enabled: value })
    const enabled = wrapper.get('#update_command_enabled')
    expect(enabled.element.checked).toBe(true)
    expect(await save()).toEqual({ update_command_enabled: normalized })
    await enabled.setValue(false)
    expect(enabled.element.checked).toBe(false)
    expect(await save()).toEqual(disabled)
    wrapper.unmount()
  })

  it.each([
    ['TRUE', 'true', 'false'],
    ['Enabled', 'enabled', 'disabled'],
    ['ON', 'on', 'off'],
  ])('shows the active pre-release channel when enabling automatic updates with %s', async (value, enabled, disabled) => {
    const { wrapper, save } = await mountConfig({ notify_pre_releases: value })
    const preview = wrapper.get('#notify_pre_releases')
    expect(preview.element.checked).toBe(true)
    await wrapper.get('#update_command_enabled').setValue(true)
    expect((await save()).notify_pre_releases).toBe(enabled)
    await preview.setValue(false)
    expect((await save()).notify_pre_releases ?? 'disabled').toBe(disabled)
    wrapper.unmount()
  })

  it('preserves explicit source and command overrides across unrelated saves', async () => {
    const settings = {
      update_source: 'github',
      update_check_command: 'another-probe',
      update_command: 'notify',
      update_command_enabled: 'true',
    }
    const { wrapper, save } = await mountConfig(settings)
    expect(wrapper.get('#update_source').element.value).toBe('github')
    expect(wrapper.get('#update_command').element.value).toBe('notify')
    expect(wrapper.get('#update_command_enabled').element.checked).toBe(true)
    expect(await save()).toEqual(settings)
    await wrapper.get('#update_source').setValue('custom')
    expect(wrapper.get('#update_check_command').element.value).toBe('another-probe')
    expect(wrapper.get('#update_command_enabled').element.checked).toBe(false)
    wrapper.unmount()
  })
})

describe('configuration accessibility', () => {
  it('keeps background checks opt-in and binds the interval and notification command', async () => {
    const config = { ...configTabs.find(tab => tab.id === 'general').options }
    const wrapper = mount(General, { props: { platform: 'windows', config }, global: globalOptions })
    const interval = wrapper.get('#update_check_interval')
    const command = wrapper.get('#update_command')
    expect(interval.element.value).toBe('0')
    expect(command.element.value).toBe('')
    await interval.setValue('12')
    await command.setValue('notify.cmd')
    expect(config.update_check_interval).toBe(12)
    expect(config.update_command).toBe('notify.cmd')
  })

  it('keeps package checks separate from commands that act on an available update', async () => {
    const config = { ...configTabs.find(tab => tab.id === 'general').options }
    const wrapper = mount(General, { props: { platform: 'windows', config }, global: globalOptions })
    const source = wrapper.get('#update_source')
    expect(source.element.value).toBe('github')
    expect(source.findAll('option').map(option => option.element.value)).toEqual([
      'github', 'winget', 'custom',
    ])
    expect(wrapper.find('#update_check_command').exists()).toBe(false)
    await source.setValue('custom')
    await wrapper.get('#update_check_command').setValue('check-version.cmd')
    expect(config.update_check_command).toBe('check-version.cmd')
    expect(config.update_command).toBe('')
    await source.setValue('winget')
    expect(config.update_source).toBe('winget')
    expect(wrapper.find('#update_check_command').exists()).toBe(false)
    expect(config.notify_pre_releases).toBe('disabled')
  })

  it('gives every global prep command input an accessible label', () => {
    const wrapper = mount(General, {
      props: {
        platform: 'windows',
        config: {
          global_prep_cmd: [{ do: 'start', elevated: false, undo: 'stop' }],
          notify_pre_releases: false,
          update_command_enabled: false,
          system_tray: true,
        },
      },
      global: globalOptions,
    })

    for (const input of wrapper.findAll('#global_prep_cmd tbody input')) {
      expect(wrapper.get(`label[for="${input.attributes('id')}"]`).classes()).toContain('visually-hidden')
    }
  })

  it('associates labels with manual display settings and remapping inputs', () => {
    const manualWrapper = mount(DisplayDeviceOptions, {
      props: {
        platform: 'windows',
        config: {
          dd_configuration_option: 'ensure_active',
          dd_config_revert_on_disconnect: false,
          dd_hdr_option: 'disabled',
          dd_mode_remapping: {
            mixed: [],
            refresh_rate_only: [],
            resolution_only: [],
          },
          dd_refresh_rate_option: 'manual',
          dd_resolution_option: 'manual',
        },
      },
      global: globalOptions,
    })

    expect(manualWrapper.get('label[for="dd_manual_resolution"]')).toBeDefined()
    expect(manualWrapper.get('label[for="dd_manual_refresh_rate"]')).toBeDefined()

    const remappingWrapper = mount(DisplayDeviceOptions, {
      props: {
        platform: 'windows',
        config: {
          dd_configuration_option: 'ensure_active',
          dd_config_revert_on_disconnect: false,
          dd_hdr_option: 'disabled',
          dd_mode_remapping: {
            mixed: [{
              final_refresh_rate: '',
              final_resolution: '',
              requested_fps: '',
              requested_resolution: '',
            }],
            refresh_rate_only: [],
            resolution_only: [],
          },
          dd_refresh_rate_option: 'auto',
          dd_resolution_option: 'auto',
        },
      },
      global: globalOptions,
    })

    for (const input of remappingWrapper.findAll('tbody input')) {
      expect(remappingWrapper.get(`label[for="${input.attributes('id')}"]`).classes()).toContain('visually-hidden')
    }
  })
})

describe('network configuration', () => {
  it('allows a disabled packet limit or a value in the streaming range', async () => {
    const wrapper = mount(Network, {
      props: { platform: 'linux', config: { packetsize: '0' } },
      global: globalOptions,
    })
    const limit = wrapper.get('#packetsize')
    expect(limit.element.checkValidity()).toBe(true)
    for (const size of [1, 199, 200, 65535, 65536, 0]) {
      await limit.setValue(String(size))
      expect(limit.element.checkValidity()).toBe(size === 0 || (size >= 200 && size <= 65535))
    }
  })

  it('uses the default Moonlight port when the configured port is absent', () => {
    const wrapper = mount(Network, {
      props: {
        platform: 'linux',
        config: { upnp: false, dscp_tagging: 'enabled' },
      },
      global: globalOptions,
    })

    const tableText = wrapper.get('table').text()
    expect(tableText).toContain('47984')
    expect(tableText).toContain('47989')
    expect(tableText).toContain('48010')
    expect(tableText).not.toContain('NaN')
  })

  it('toggles DSCP tagging between enabled and disabled', async () => {
    const config = { upnp: false, dscp_tagging: 'enabled' }
    const wrapper = mount(Network, {
      props: { platform: 'linux', config },
      global: { ...globalOptions, stubs: { ...globalOptions.stubs, Checkbox: false } },
    })
    const input = wrapper.get('#dscp_tagging')

    expect(input.element.checked).toBe(true)

    await input.setValue(false)
    expect(config.dscp_tagging).toBe('disabled')

    await input.setValue(true)
    expect(config.dscp_tagging).toBe('enabled')
  })
})

describe('Intel Quick Sync configuration', () => {
  it('displays the imported veryslow preset and saves the native preset names', async () => {
    const config = structuredClone(configTabs.find(tab => tab.id === 'qsv').options)
    config.qsv_preset = 'veryslow'
    const wrapper = mount(IntelQuickSyncEncoder, {
      props: { platform: 'windows', config },
      global: globalOptions,
    })
    const select = wrapper.get('#qsv_preset')
    expect(select.element.value).toBe('veryslow')
    expect(select.findAll('option').map(option => option.element.value)).toEqual(definitions.qsv_preset.choices)
    await select.setValue('medium')
    expect(config.qsv_preset).toBe('medium')
    await select.setValue('veryslow')
    expect(config.qsv_preset).toBe('veryslow')
    wrapper.unmount()
  })
})

describe('legacy codec configuration', () => {
  it.each(['mpeg2_mode', 'h263p_mode'])('loads the default and updates %s for each advertised mode', async key => {
    const config = structuredClone(configTabs.find(tab => tab.id === 'advanced').options)
    const wrapper = mount(Advanced, {
      props: { platform: 'linux', config },
      global: globalOptions,
    })
    const select = wrapper.get(`#${key}`)

    expect(config[key]).toBe(0)
    expect(select.element.value).toBe('0')
    expect(select.findAll('option').map(option => option.attributes('value'))).toEqual(['0', '1', '2'])

    for (const value of ['2', '1', '0']) {
      await select.setValue(value)
      expect(config[key]).toBe(value)
    }
  })
})

describe('FEC configuration', () => {
  it.each([0, 1, 20, 99, 100])('accepts %i percent and updates the configuration', async percentage => {
    const config = { fec_percentage: 20 }
    const wrapper = mount(Advanced, {
      props: { platform: 'macos', config },
      global: globalOptions,
    })
    const input = wrapper.get('#fec_percentage')

    await input.setValue(String(percentage))

    expect(input.element.checkValidity()).toBe(true)
    expect(config.fec_percentage).toBe(percentage)
  })

  it.each([-1, 101, 255, 0.5])('marks %s percent as invalid', async percentage => {
    const wrapper = mount(Advanced, {
      props: { platform: 'macos', config: { fec_percentage: 20 } },
      global: globalOptions,
    })
    const input = wrapper.get('#fec_percentage')

    await input.setValue(String(percentage))

    expect(input.element.checkValidity()).toBe(false)
  })
})

describe('gamepad input configuration', () => {
  function mountInputs(platform, gamepadDriver = '', gamepad = 'auto', controller = 'enabled') {
    return mount(Inputs, {
      props: {
        platform,
        config: {
          controller,
          gamepad,
          gamepad_driver: gamepadDriver,
          keybindings: '[]',
          motion_as_ds4: 'enabled',
          touchpad_as_ds4: 'enabled',
          ds4_back_as_touchpad_click: 'enabled',
          virtualhid_randomize_mac: 'enabled',
          keyboard: 'disabled',
          mouse: 'disabled',
        },
      },
      global: {
        mocks: { $t: key => key },
        stubs: { Checkbox: true, VirtualKeyCodeSelect: true },
      },
    })
  }

  it.each(['freebsd', 'linux', 'macos', 'windows'])('offers all profiles and automatic detection on %s', platform => {
    const wrapper = mountInputs(platform, platform === 'windows' ? 'virtualhid' : '')

    expect(wrapper.find('#gamepad_driver').exists()).toBe(platform === 'windows' || platform === 'macos')
    expect(wrapper.get('#gamepad').findAll('option').map(option => option.attributes('value'))).toEqual([
      'auto', 'generic', 'x360', 'xone', 'xseries', 'ds4', 'ds5', 'switch',
    ])
    expect(wrapper.find('#motion_as_ds4').exists()).toBe(true)
    expect(wrapper.find('#touchpad_as_ds4').exists()).toBe(true)
  })

  it('shows the existing Enable Gamepad Input control on macOS', () => {
    const enabled = mountInputs('macos')
    expect(enabled.find('#controller').exists()).toBe(true)
    expect(enabled.find('#gamepad').exists()).toBe(true)

    const disabled = mountInputs('macos', '', 'auto', 'disabled')
    expect(disabled.find('#controller').exists()).toBe(true)
    expect(disabled.find('#gamepad_driver').exists()).toBe(true)
    expect(disabled.find('#gamepad').exists()).toBe(false)
    expect(disabled.find('#keyboard').exists()).toBe(true)
    expect(disabled.find('#mouse').exists()).toBe(true)
  })

  it.each(['macos', 'windows'])('offers None to disable gamepads on %s', async platform => {
    const wrapper = mountInputs(platform)

    const backend = wrapper.get('#gamepad_driver')
    expect(backend.findAll('option').map(option => option.attributes('value'))).toContain('none')
    if (platform === 'macos') {
      expect(backend.element.value).toBe('virtualhid')
    }

    await backend.setValue('none')
    expect(wrapper.find('#gamepad').exists()).toBe(false)
    expect(wrapper.find('#motion_as_ds4').exists()).toBe(false)
    expect(wrapper.find('#back_button_timeout').exists()).toBe(false)
    expect(wrapper.find('#keyboard').exists()).toBe(true)
    expect(wrapper.find('#mouse').exists()).toBe(true)
  })

  it('limits Windows ViGEmBus to Xbox 360 and DualShock 4', async () => {
    const wrapper = mountInputs('windows', 'virtualhid', 'xone')

    await wrapper.get('#gamepad_driver').setValue('vigembus')

    expect(wrapper.get('#gamepad').findAll('option').map(option => option.attributes('value'))).toEqual([
      'auto', 'x360', 'ds4',
    ])
    expect(wrapper.get('#gamepad').element.value).toBe('auto')
  })
})
