import { mount, flushPromises } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))
vi.mock('../../src_assets/common/assets/web/ResourceCard.vue', () => ({
  default: { template: '<div />' },
}))

import Home from '../../src_assets/common/assets/web/Home.vue'

async function mountHome(platform, { vigembus = { installed: true, version_compatible: true }, gamepadDriver = '', controller = 'enabled', permissions = [] } = {}) {
  vi.stubGlobal('fetch', vi.fn(async url => {
    if (url === './api/config') {
      return { json: async () => ({ platform, controller, gamepad_driver: gamepadDriver, version: '2026.927.1200' }) }
    }
    if (url === './api/virtual-input/status') {
      return { json: async () => ({ vigembus }) }
    }
    if (url === './api/permissions') {
      return { json: async () => ({ permissions }) }
    }
    if (url === './api/logs') {
      return { text: async () => '' }
    }
    if (url === 'https://api.github.com/repos/SunshineStream/Sunshine/releases/latest') {
      return { json: async () => ({ tag_name: 'v2026.927.1200' }) }
    }
    if (url === 'https://api.github.com/repos/SunshineStream/Sunshine/releases') {
      return { json: async () => [{ tag_name: 'v2026.927.1200', prerelease: true }] }
    }
    throw new Error(`Unexpected fetch: ${url}`)
  }))

  const wrapper = mount(Home, {
    global: {
      mocks: { $t: key => key },
      stubs: { RouterLink: true },
    },
  })
  await flushPromises()
  return wrapper
}

afterEach(() => {
  vi.unstubAllGlobals()
})

describe('home notices', () => {
  it('links to permission controls when macOS is missing required access', async () => {
    const wrapper = await mountHome('macos', { permissions: [
      { id: 'screen_recording', status: 'denied', required: true, verifiable: true },
      { id: 'notifications', status: 'denied', required: false, verifiable: true },
      { id: 'local_network', status: 'on_use', required: true, verifiable: false },
    ] })
    expect(wrapper.text()).toContain('index.permissions_missing_title')
    expect(wrapper.findAll('.alert-warning a, .alert-warning router-link-stub').length).toBeGreaterThan(0)
    wrapper.unmount()
  })

  it('links to permission guidance when Windows cannot access its config directory', async () => {
    const wrapper = await mountHome('windows', { permissions: [
      { id: 'config_directory', status: 'denied', required: true, verifiable: true },
    ] })
    expect(wrapper.text()).toContain('index.permissions_missing_title')
    wrapper.unmount()
  })

  it('shows no gamepad notice when ViGEmBus is ready on Windows', async () => {
    const wrapper = await mountHome('windows')

    expect(fetch).toHaveBeenCalledWith('./api/virtual-input/status')
    expect(wrapper.find('.alert.my-4').exists()).toBe(false)
    wrapper.unmount()
  })

  it.each([
    [{ installed: false, version_compatible: false }, 'index.vigembus_not_installed_desc'],
    [{ installed: true, version_compatible: false, version: '1.16.0.0', supported_versions: '>= 1.17.0.0' }, 'index.vigembus_outdated_desc'],
  ])('warns when ViGEmBus is not usable (%o)', async (vigembus, message) => {
    const wrapper = await mountHome('windows', { vigembus })

    const notice = wrapper.get('.alert.my-4')
    expect(notice.text()).toContain('index.vigembus_required_title')
    expect(notice.text()).toContain(message)
    expect(notice.text()).not.toContain('virtualhid')
    wrapper.unmount()
  })

  it.each([
    ['gamepads are disabled', { gamepadDriver: 'none', vigembus: { installed: false } }],
    ['the controller is turned off', { controller: 'disabled', vigembus: { installed: false } }],
  ])('shows no gamepad notice when %s', async (_name, options) => {
    const wrapper = await mountHome('windows', options)
    expect(wrapper.find('.alert.my-4').exists()).toBe(false)
    wrapper.unmount()
  })

  it.each(['macos', 'linux'])('never asks for a paid driver or license on %s', async platform => {
    const wrapper = await mountHome(platform)

    expect(fetch).not.toHaveBeenCalledWith('./api/virtual-input/status')
    expect(fetch).not.toHaveBeenCalledWith('./api/virtual-input/license')
    expect(wrapper.find('.alert.my-4').exists()).toBe(false)
    wrapper.unmount()
  })
})
