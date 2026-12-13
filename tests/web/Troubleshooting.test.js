import { mount, flushPromises } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))

import Troubleshooting from '../../src_assets/common/assets/web/Troubleshooting.vue'
import createSunshineI18n from '../../src_assets/common/assets/web/locale.js'
import en from '../../src_assets/common/assets/web/public/assets/locale/en.json'

/**
 * @brief Mount troubleshooting with mocked API responses and an optional Vue I18n instance.
 *
 * @param {string} platform Host platform.
 * @param {string} gamepadDriver Selected gamepad driver.
 * @param {Array} permissions Platform permissions.
 * @param {object|null} i18n Optional Vue I18n plugin.
 * @return {Promise<object>} Mounted troubleshooting wrapper.
 */
async function mountTroubleshooting(platform, gamepadDriver, permissions = [], i18n = null) {
  vi.stubGlobal('fetch', vi.fn(async (url) => {
    if (url === '/api/config') {
      return { json: async () => ({ platform, gamepad_driver: gamepadDriver }) }
    }
    if (url === '/api/virtual-input/status') {
      return {
        json: async () => ({
          vigembus: { installed: false },
        }),
      }
    }
    if (url === './api/permissions') {
      return { ok: true, json: async () => ({ permissions }) }
    }
    if (url === './api/permissions/request') {
      return { ok: true, json: async () => ({ status: true }) }
    }
    if (url === './api/logs') {
      return { text: async () => '' }
    }
    if (url === './api/clients/list') {
      return { json: async () => ({ status: true, named_certs: [] }) }
    }
    return {
      ok: true,
      json: async () => ({ tag_name: 'v2026.914.1218.10', html_url: 'https://example.com/release' }),
    }
  }))

  const wrapper = mount(Troubleshooting, {
    global: {
      mocks: i18n ? {} : { $t: key => key },
      plugins: i18n ? [i18n] : [],
      stubs: { Navbar: true, RouterLink: true },
    },
  })
  await flushPromises()
  return wrapper
}

afterEach(() => {
  vi.unstubAllGlobals()
  vi.restoreAllMocks()
})

describe('virtual input troubleshooting', () => {
  it.each([
    ['valid', false],
    ['malformed', true],
  ])('renders Linux permissions and device management with %s translation messages', async (_description, malformed) => {
    const catalog = structuredClone(en)
    catalog._common.loading = malformed ? 'Loadingchar@@0' : 'Translated loading'
    catalog.troubleshooting.driver_release_checking = malformed ? 'Checkingchar@@0' : 'Translated checking'
    catalog.troubleshooting.permissions_name = malformed ? 'Permissionchar@@0' : 'Translated permission'
    catalog.apps.delete_confirm = 'Delete translated {name}?'
    catalog.troubleshooting.troubleshooting = 'Translated troubleshooting'
    catalog.troubleshooting.unpair_title = 'Translated unpair'
    catalog.troubleshooting.logs = 'Translated logs'

    vi.spyOn(console, 'error').mockImplementation(() => {})
    vi.stubGlobal('fetch', vi.fn(async url => ({
      json: async () => url === './api/configLocale' ? { locale: 'de' } : catalog,
    })))
    const i18n = await createSunshineI18n()
    const wrapper = await mountTroubleshooting('linux', 'none', [
      { id: 'input', status: 'granted', required: true },
    ], i18n)

    try {
      expect(i18n.global.t('_common.loading')).toBe(malformed ? en._common.loading : catalog._common.loading)
      expect(i18n.global.t('troubleshooting.driver_release_checking')).toBe(
        malformed ? en.troubleshooting.driver_release_checking : catalog.troubleshooting.driver_release_checking
      )
      expect(i18n.global.t('apps.delete_confirm', { name: 'Moonlight' })).toBe(
        catalog.apps.delete_confirm.replace('{name}', 'Moonlight')
      )
      expect(wrapper.get('h1').text()).toBe(catalog.troubleshooting.troubleshooting)
      expect(wrapper.get('.permission-table-shell th').text()).toBe(
        malformed ? en.troubleshooting.permissions_name : catalog.troubleshooting.permissions_name
      )
      expect(wrapper.get('#unpair').text()).toBe(catalog.troubleshooting.unpair_title)
      expect(wrapper.get('#logs').text()).toBe(catalog.troubleshooting.logs)
      expect(wrapper.find('.permission-table-shell tbody tr').exists()).toBe(true)
    } finally {
      wrapper.unmount()
      i18n.dispose()
    }
  })

  it('orders permission rows consistently across platforms', async () => {
    const permissions = [
      { id: 'local_network', status: 'on_use', required: true },
      { id: 'config_directory', status: 'granted', required: true },
      { id: 'microphone', status: 'granted', required: false },
      { id: 'system_audio', status: 'on_use', required: true },
      { id: 'notifications', status: 'granted', required: false },
      { id: 'input', status: 'granted', required: true },
      { id: 'screen_recording', status: 'granted', required: true },
    ]
    for (const platform of ['macos', 'windows']) {
      const wrapper = await mountTroubleshooting(platform, 'none', permissions)
      expect(wrapper.findAll('.permission-table-shell tbody tr').map(row => row.get('strong').text())).toEqual([
        'troubleshooting.permission_screen_recording',
        'troubleshooting.permission_input',
        'troubleshooting.permission_notifications',
        'troubleshooting.permission_microphone',
        'troubleshooting.permission_system_audio',
        'troubleshooting.permission_local_network',
        'troubleshooting.permission_config_directory',
      ])
      wrapper.unmount()
    }
  })

  it('shows macOS permission status and requests access from the row button', async () => {
    const wrapper = await mountTroubleshooting('macos', 'all', [
      { id: 'screen_recording', status: 'denied', required: true, requestable: true },
      { id: 'notifications', status: 'granted', required: false },
      { id: 'system_audio', status: 'on_use', required: true, requestable: true },
    ])

    expect(wrapper.get('#permissions').text()).toBe('troubleshooting.permissions_title')
    const card = wrapper.findAll('.card').find(item => item.find('#permissions').exists())
    expect(card.findAll('.permission-table-shell tbody tr')).toHaveLength(3)
    expect(card.get('.permission-table-shell thead').text()).toContain('troubleshooting.permissions_requirement')
    expect(card.findAll('.permission-table-shell tbody button')).toHaveLength(2)
    const screenRow = card.findAll('.permission-table-shell tbody tr').find(row => row.text().includes('permission_screen_recording'))
    expect(screenRow.get('.status-icon').classes()).toContain('status-icon-danger')
    expect(screenRow.get('.status-icon svg').exists()).toBe(true)
    expect(screenRow.get('.status-icon .visually-hidden').text()).toBe('troubleshooting.permissions_status_denied')
    expect(screenRow.get('.status-icon').attributes('title')).toBe('troubleshooting.permissions_status_denied')
    expect(screenRow.get('.status-icon').attributes('role')).toBeUndefined()
    expect(screenRow.get('.status-icon').attributes('tabindex')).toBeUndefined()
    const audioRow = card.findAll('.permission-table-shell tbody tr').find(row => row.text().includes('permission_system_audio'))
    expect(audioRow.get('.status-icon').classes()).toContain('status-icon-primary')
    expect(audioRow.get('.status-icon').attributes('title')).toBe('troubleshooting.permissions_status_on_use')
    await screenRow.get('button').trigger('click')
    await flushPromises()
    expect(fetch).toHaveBeenCalledWith('./api/permissions/request', expect.objectContaining({
      method: 'POST',
      body: JSON.stringify({ id: 'screen_recording' }),
    }))
    expect(screenRow.text()).toContain('troubleshooting.permission_screen_recording_help')
    wrapper.unmount()
  })

  it('shows macOS input access recovery steps when the request button is used', async () => {
    const wrapper = await mountTroubleshooting('macos', 'all', [
      { id: 'input', status: 'denied', required: true, requestable: true },
    ])

    const row = wrapper.get('.permission-table-shell tbody tr')
    await row.get('button').trigger('click')
    await flushPromises()
    expect(fetch).toHaveBeenCalledWith('./api/permissions/request', expect.objectContaining({
      method: 'POST',
      body: JSON.stringify({ id: 'input' }),
    }))
    expect(row.text()).toContain('troubleshooting.permission_input_help')
    wrapper.unmount()
  })

  it('shows Local Network setup steps after opening Privacy & Security', async () => {
    const wrapper = await mountTroubleshooting('macos', 'all', [
      { id: 'local_network', status: 'on_use', required: true, requestable: true },
    ])

    const row = wrapper.get('.permission-table-shell tbody tr')
    expect(row.get('button').text()).toBe('troubleshooting.permissions_privacy_settings')
    await row.get('button').trigger('click')
    await flushPromises()
    expect(fetch).toHaveBeenCalledWith('./api/permissions/request', expect.objectContaining({
      method: 'POST',
      body: JSON.stringify({ id: 'local_network' }),
    }))
    expect(row.text()).toContain('troubleshooting.permission_local_network_help')
    wrapper.unmount()
  })

  it('shows Windows directory access with setup steps', async () => {
    const wrapper = await mountTroubleshooting('windows', 'all', [
      { id: 'config_directory', status: 'denied', required: true, verifiable: true, requestable: false },
    ])
    expect(wrapper.find('#permissions').exists()).toBe(true)
    const row = wrapper.get('.permission-table-shell tbody tr')
    await row.get('button').trigger('click')
    expect(row.find('output').exists()).toBe(true)
    expect(row.text()).toContain('troubleshooting.permission_config_directory_help')
    expect(fetch).not.toHaveBeenCalledWith('./api/permissions/request', expect.anything())
    wrapper.unmount()
  })

  it('shows Linux input setup steps', async () => {
    const wrapper = await mountTroubleshooting('linux', 'none', [
      { id: 'input', status: 'denied', required: true, verifiable: true, requestable: false },
    ])
    await wrapper.get('.permission-table-shell tbody button').trigger('click')
    expect(wrapper.text()).toContain('troubleshooting.permission_input_help_linux')
    wrapper.unmount()
  })

  it.each(['macos', 'linux'])('shows no gamepad driver or license section on %s', async platform => {
    const wrapper = await mountTroubleshooting(platform, '')

    expect(wrapper.find('.virtual-gamepad-card').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('license')
    expect(fetch).not.toHaveBeenCalledWith('/api/virtual-input/status')
    expect(fetch).not.toHaveBeenCalledWith('/api/virtual-input/license')
    wrapper.unmount()
  })

  it('shows only the free ViGEmBus driver on Windows', async () => {
    const wrapper = await mountTroubleshooting('windows', '')

    expect(fetch).toHaveBeenCalledWith('/api/virtual-input/status')
    expect(fetch).not.toHaveBeenCalledWith('/api/virtual-input/license')
    expect(wrapper.get('#virtual-gamepad').exists()).toBe(true)
    expect(wrapper.text()).toContain('troubleshooting.virtual_gamepad_vigembus_desc')
    expect(wrapper.findAll('.driver-table-shell tbody tr')).toHaveLength(1)
    expect(wrapper.find('.virtualhid-license-section').exists()).toBe(false)
    expect(wrapper.find('.virtual-gamepad-feature-grid').exists()).toBe(false)

    const vigembusStatus = wrapper.get('#vigembus .driver-status-icon')
    expect(vigembusStatus.classes()).toContain('status-icon-neutral')
    expect(vigembusStatus.attributes('title')).toBe('troubleshooting.driver_status_not_installed')
    expect(vigembusStatus.get('.visually-hidden').text()).toBe('troubleshooting.driver_status_not_installed')

    wrapper.vm.vigembus = { installed: true, version: '1.16.0.0', version_compatible: false, supported_versions: '>= 1.17.0.0' }
    await wrapper.vm.$nextTick()
    const unsupportedStatus = wrapper.get('#vigembus .driver-status-icon')
    expect(unsupportedStatus.classes()).toContain('status-icon-danger')
    expect(unsupportedStatus.attributes('title')).toBe('troubleshooting.driver_status_unsupported')

    wrapper.vm.vigembus = { ...wrapper.vm.vigembus, version_compatible: true }
    await wrapper.vm.$nextTick()
    const compatibleStatus = wrapper.get('#vigembus .driver-status-icon')
    expect(compatibleStatus.classes()).toContain('status-icon-success')
    expect(compatibleStatus.get('.visually-hidden').text()).toBe('troubleshooting.driver_status_compatible')
    expect(compatibleStatus.attributes('role')).toBeUndefined()
    wrapper.unmount()
  })

  it('hides the driver table when gamepads are disabled on Windows', async () => {
    const wrapper = await mountTroubleshooting('windows', 'none')

    expect(wrapper.get('#virtual-gamepad').exists()).toBe(true)
    expect(wrapper.text()).toContain('troubleshooting.virtual_gamepad_none_desc')
    expect(wrapper.find('.driver-table-shell').exists()).toBe(false)
    wrapper.unmount()
  })

  it('refreshes the driver status on request', async () => {
    const wrapper = await mountTroubleshooting('windows', '')
    const calls = fetch.mock.calls.filter(([url]) => url === '/api/virtual-input/status').length

    await wrapper.get('.driver-refresh-button').trigger('click')
    await flushPromises()

    expect(fetch.mock.calls.filter(([url]) => url === '/api/virtual-input/status')).toHaveLength(calls + 1)
    wrapper.unmount()
  })

  it('shows distinct icons for granted, unrequested, and unknown permissions', async () => {
    const wrapper = await mountTroubleshooting('macos', 'all', [
      { id: 'notifications', status: 'granted', required: false },
      { id: 'microphone', status: 'not_determined', required: false, requestable: true },
      { id: 'input', status: 'unknown', required: true },
    ])

    const icons = wrapper.findAll('.permission-table-shell tbody .status-icon')
    expect(icons.every(icon => icon.find('svg').exists())).toBe(true)
    expect(icons.map(icon => icon.classes().find(name => name.startsWith('status-icon-')))).toEqual([
      'status-icon-warning', 'status-icon-success', 'status-icon-neutral',
    ])
    expect(icons.map(icon => icon.attributes('title'))).toEqual([
      'troubleshooting.permissions_status_unknown',
      'troubleshooting.permissions_status_granted',
      'troubleshooting.permissions_status_not_determined',
    ])
    expect(wrapper.findAll('.permission-table-shell tbody button')).toHaveLength(2)
    wrapper.unmount()
  })
})
