import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'

import Config from '../../src_assets/common/assets/web/Config.vue'
import configTabs from '../../src_assets/common/assets/web/configs/config_tabs.json'
import DisplayDeviceOptions from '../../src_assets/common/assets/web/configs/tabs/audiovideo/DisplayDeviceOptions.vue'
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

describe('configuration defaults', () => {
  afterEach(() => vi.unstubAllGlobals())

  async function mountConfig(settings = {}, attachTo) {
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
      attachTo,
      global: {
        mocks: globalOptions.mocks,
        provide: { i18n: { t: key => key } },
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

  it.each(['"50000"', '"0xc350"', '0xc350'])('allows unrelated edits with port %s', async port => {
    const { wrapper } = await mountConfig({ port })
    await wrapper.get('#sunshine_name').setValue('Office')
    expect(wrapper.find('#port').exists()).toBe(false)
    expect(await wrapper.vm.save()).toBe(true)
    expect(JSON.parse(fetch.mock.lastCall[1].body)).toEqual({ port: 50000, sunshine_name: 'Office' })

    await wrapper.setData({ currentTab: 'network' })
    expect(wrapper.get('#port').element.value).toBe('50000')
    expect(wrapper.get('tbody tr:nth-child(2) td:nth-child(2)').text()).toBe('50000')
    wrapper.unmount()
  })

  it('shows a quoted port outside the selected profile when validation fails', async () => {
    const { wrapper } = await mountConfig({ port: '"65529"' })
    fetch.mockClear()
    expect(await wrapper.vm.save()).toBe(false)
    expect(fetch).not.toHaveBeenCalled()
    const port = wrapper.get('#port').element
    expect(port.value).toBe('65529')
    expect(port.validity.rangeOverflow).toBe(true)
    wrapper.unmount()
  })

  it.each(['65515', '65534', '0xfffe'])('blocks saving Compact port %s after switching to Standard and leaving Network', async port => {
    const { wrapper, save } = await mountConfig({ port, port_profile: 'compact' })
    await wrapper.setData({ currentTab: 'network' })
    expect(wrapper.get('#port').element.checkValidity()).toBe(true)
    await wrapper.get('#port_profile').setValue('standard')
    expect(wrapper.get('#port').element.checkValidity()).toBe(false)
    await wrapper.setData({ currentTab: 'general' })
    fetch.mockClear()

    expect(await wrapper.vm.save()).toBe(false)
    expect(fetch).not.toHaveBeenCalled()
    expect(wrapper.vm.currentTab).toBe('network')
    expect(wrapper.get('#port').element.valueAsNumber).toBe(Number(port))
    expect(wrapper.get('#port').element.validity.rangeOverflow).toBe(true)
    await wrapper.get('#port').setValue(50000)
    expect(await save()).toEqual({ port: 50000 })
    wrapper.unmount()
  })

  it.each(['65534', '0xfffe'])('rechecks port %s on Apply and reveals a field hidden by search', async portValue => {
    const { wrapper, save } = await mountConfig({ port: portValue, port_profile: 'compact' }, document.body)
    try {
      await wrapper.setData({ currentTab: 'network' })
      await save()
      await wrapper.get('#port_profile').setValue('standard')
      // jsdom does not implement the search result's scroll behavior.
      wrapper.get('#port_profile').element.closest('.mb-3').scrollIntoView = vi.fn()
      await wrapper.get('#config-search').setValue('port profile')
      const port = wrapper.get('#port')
      expect(port.isVisible()).toBe(false)
      const report = vi.spyOn(port.element, 'reportValidity')
      fetch.mockClear()
      await wrapper.get('.config-actions .btn-success').trigger('click')
      await flushPromises()

      expect(fetch).not.toHaveBeenCalled()
      expect(wrapper.find('.config-actions .btn-success').exists()).toBe(false)
      expect(port.isVisible()).toBe(true)
      expect(port.element.valueAsNumber).toBe(65534)
      expect(port.element.validity.rangeOverflow).toBe(true)
      expect(report).toHaveBeenCalledOnce()
    } finally {
      wrapper.unmount()
    }
  })

  it.each(['0x405', '0xFFEA'])('displays and saves Standard boundary port %s in decimal', async port => {
    const { wrapper, save } = await mountConfig({ port })
    await wrapper.setData({ currentTab: 'network' })
    const input = wrapper.get('#port').element
    expect(input.valueAsNumber).toBe(Number(port))
    expect(input.checkValidity()).toBe(true)
    expect(await save()).toEqual({ port: Number(port) })
    wrapper.unmount()
  })

  it('keeps a cleared port empty instead of converting it to zero', async () => {
    const { wrapper, save } = await mountConfig({ port: '' })
    await wrapper.setData({ currentTab: 'network' })
    expect(wrapper.get('tbody tr:nth-child(2) td:nth-child(2)').text()).toBe('47989')
    expect(await save()).toEqual({ port: '' })
    wrapper.unmount()
  })

  it.each([1028, 50000.5, 65535])('rejects invalid Compact port %s', async port => {
    const { wrapper } = await mountConfig({ port, port_profile: 'compact' })
    fetch.mockClear()
    expect(await wrapper.vm.save()).toBe(false)
    expect(fetch).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it('saves the compact port profile and drops the default on reset', async () => {
    const { wrapper, save } = await mountConfig()
    await wrapper.setData({ currentTab: 'network' })
    const profile = wrapper.get('#port_profile')
    expect(profile.element.value).toBe('standard')
    await profile.setValue('compact')
    expect(await save()).toEqual({ port_profile: 'compact' })
    await profile.setValue('standard')
    expect(await save()).toEqual({})
    wrapper.unmount()
  })

  it('uses the saved Compact port for Moonlight after reopening Network', async () => {
    const { wrapper, save } = await mountConfig()
    await wrapper.setData({ currentTab: 'network' })
    await wrapper.get('#port_profile').setValue('compact')
    await wrapper.get('#port').setValue(50000)
    const saved = await save()
    expect(saved).toEqual({ port_profile: 'compact', port: 50000 })
    wrapper.unmount()

    const { wrapper: reopened } = await mountConfig(saved)
    await reopened.setData({ currentTab: 'network' })
    expect(reopened.get('#port').element.value).toBe('50000')
    const http = reopened.findAll('tbody tr').find(row => row.text().includes('config.port_http_port_note'))
    expect(http.get('td:nth-child(2)').text()).toBe('50000')
    reopened.unmount()
  })

  it('keeps the same service rows and only shows the Moonlight hint for a custom port', async () => {
    const { wrapper } = await mountConfig({ port: '"47989"', port_profile: 'compact' })
    await wrapper.setData({ currentTab: 'network' })
    const rows = () => wrapper.findAll('tbody tr').map(row => row.findAll('td').map(cell => cell.text()))
    const compact = [
      ['config.port_tcp', '47988', 'config.port_https'],
      ['config.port_tcp', '47989', ''],
      ['config.port_tcp', '47990', 'config.port_web_ui'],
      ['config.port_tcp', '47987', 'config.port_rtsp'],
      ['config.port_udp', '47984', 'config.port_video'],
      ['config.port_udp', '47985', 'config.port_control'],
      ['config.port_udp', '47986', 'config.port_audio'],
    ]
    expect(rows()).toEqual(compact)
    const profile = wrapper.get('#port_profile')
    await profile.setValue('standard')
    const standard = ['47984', '47989', '47990', '48010', '47998', '47999', '48000']
    expect(rows()).toEqual(compact.map(([protocol, , note], i) => [protocol, standard[i], note]))
    await wrapper.get('#port').setValue(50005)
    expect(rows()[1]).toEqual(['config.port_tcp', '50005', 'config.port_http_port_note'])
    await profile.setValue('compact')
    expect(rows()[1]).toEqual(['config.port_tcp', '50005', 'config.port_http_port_note'])
    expect(rows().map(row => row[1])).toEqual(['50004', '50005', '50006', '50003', '50000', '50001', '50002'])
    await wrapper.get('#port').setValue(47989)
    expect(rows()).toEqual(compact)
    wrapper.unmount()
  })

  it('adds video ports below stream zero while keeping all other services fixed', async () => {
    const { wrapper, save } = await mountConfig()
    await wrapper.setData({ currentTab: 'network' })
    const count = wrapper.get('#monitor_count')
    expect(count.element.valueAsNumber).toBe(1)
    expect(count.attributes('min')).toBe('1')
    expect(count.attributes('max')).toBe('8')
    const ports = () => wrapper.findAll('tbody tr td:nth-child(2)').map(cell => Number(cell.text()))
    await count.setValue(3)
    expect(ports()).toEqual([47984, 47989, 47990, 48010, 47998, 47997, 47996, 47999, 48000])
    expect(wrapper.get('tbody tr:nth-child(7) td:last-child').text()).toBe('config.port_video 3')
    await wrapper.get('#port_profile').setValue('compact')
    expect(ports()).toEqual([47988, 47989, 47990, 47987, 47984, 47983, 47982, 47985, 47986])
    await count.setValue(8)
    expect(ports()).toEqual([47988, 47989, 47990, 47987, 47984, 47983, 47982, 47981, 47980, 47979, 47978, 47977, 47985, 47986])
    expect(await save()).toEqual({ monitor_count: 8, port_profile: 'compact' })
    wrapper.unmount()
  })

  it.each(['3', '"3"', '"0x3"'])('restores video capacity %s and omits the default on reset', async monitor_count => {
    const { wrapper, save } = await mountConfig({ monitor_count })
    await wrapper.setData({ currentTab: 'network' })
    expect(wrapper.get('#monitor_count').element.valueAsNumber).toBe(3)
    expect(await save()).toEqual({ monitor_count: 3 })
    await wrapper.get('#monitor_count').setValue(1)
    expect(await save()).toEqual({})
    expect(wrapper.findAll('tbody tr')).toHaveLength(7)
    wrapper.unmount()
  })

  it.each(['', 0, -1, 1.5, 9, 1000000000])('bounds the preview and rejects invalid count %s after leaving Network', async count => {
    const { wrapper } = await mountConfig()
    await wrapper.setData({ currentTab: 'network' })
    await wrapper.get('#monitor_count').setValue(count)
    expect(wrapper.findAll('tbody tr')).toHaveLength(7)
    await wrapper.setData({ currentTab: 'general' })
    fetch.mockClear()
    expect(await wrapper.vm.save()).toBe(false)
    expect(fetch).not.toHaveBeenCalled()
    expect(wrapper.vm.currentTab).toBe('network')
    expect(wrapper.get('#monitor_count').element.checkValidity()).toBe(false)
    wrapper.unmount()
  })

  it.each([2, 3, 8])('validates the lowest Compact video port for %i streams after leaving Network', async count => {
    const { wrapper, save } = await mountConfig({ port: 1029, port_profile: 'compact' })
    await wrapper.setData({ currentTab: 'network' })
    await wrapper.get('#monitor_count').setValue(count)
    expect(wrapper.get('#port').element.min).toBe(String(1028 + count))
    expect(wrapper.get('.alert-danger').text()).toContain('config.port_alert_1')
    await wrapper.setData({ currentTab: 'general' })
    fetch.mockClear()
    expect(await wrapper.vm.save()).toBe(false)
    expect(fetch).not.toHaveBeenCalled()
    expect(wrapper.get('#port').element.validity.rangeUnderflow).toBe(true)
    await wrapper.get('#port').setValue(1028 + count)
    expect(wrapper.findAll('tbody tr td:nth-child(2)').at(-3).text()).toBe('1024')
    expect(await save()).toEqual({ port: 1028 + count, port_profile: 'compact', monitor_count: count })
    await wrapper.get('#port_profile').setValue('standard')
    expect(wrapper.get('#port').element.min).toBe('1029')
    wrapper.unmount()
  })

  it('keeps the stored device order across capacity changes and blocks duplicates outside Audio/Video', async () => {
    const { wrapper, save } = await mountConfig({ monitor_count: '3', output_name: 'DP-1', monitor_outputs: '["DP-2","DP-1"]' })
    expect(await wrapper.vm.save()).toBe(false)
    expect(wrapper.vm.currentTab).toBe('av')
    expect(wrapper.get('#monitor_output_2').classes()).toContain('is-invalid')
    await wrapper.get('#monitor_output_2').setValue('DP-3')
    await wrapper.setData({ currentTab: 'network' })
    await wrapper.get('#monitor_count').setValue(2)
    expect(await save()).toEqual({ monitor_count: 2, output_name: 'DP-1', monitor_outputs: ['DP-2', 'DP-3'] })
    await wrapper.get('#monitor_count').setValue(3)
    await wrapper.setData({ currentTab: 'av' })
    expect(wrapper.get('#monitor_output_2').element.value).toBe('DP-3')
    wrapper.unmount()
  })

  it.each(['[oops]', '[1]', '{}', '["1","2","3","4","5","6","7","8"]'])('preserves invalid display settings %s until an explicit reset', async monitor_outputs => {
    const { wrapper, save } = await mountConfig({ monitor_outputs })
    expect(await wrapper.vm.save()).toBe(false)
    expect(wrapper.get('#monitor_outputs pre').text()).toBe(monitor_outputs)
    await wrapper.get('#monitor_output_0').trigger('click')
    expect(await save()).toEqual({})
    wrapper.unmount()
  })

  it('validates both ends of the Compact forwarding block and the private Web UI port', async () => {
    const { wrapper } = await mountConfig({ port: 1029, port_profile: 'compact' })
    await wrapper.setData({ currentTab: 'network' })
    const port = wrapper.get('#port')
    expect(port.attributes('min')).toBe('1029')
    expect(port.attributes('max')).toBe('65534')
    expect(wrapper.find('.alert-danger').exists()).toBe(false)
    expect(wrapper.get('tbody tr:nth-child(5) td:nth-child(2)').text()).toBe('1024')
    await port.setValue(1028)
    expect(wrapper.get('.alert-danger').text()).toContain('config.port_alert_1')
    await port.setValue(65534)
    expect(wrapper.get('tbody tr:nth-child(3) td:nth-child(2)').text()).toBe('65535')
    expect(wrapper.find('.alert-danger').exists()).toBe(false)
    await port.setValue(65535)
    expect(wrapper.get('.alert-danger').text()).toContain('config.port_alert_2')
    await port.setValue(65515)
    await wrapper.get('#port_profile').setValue('standard')
    expect(port.attributes('min')).toBe('1029')
    expect(port.attributes('max')).toBe('65514')
    expect(wrapper.get('.alert-danger').text()).toContain('config.port_alert_2')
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
