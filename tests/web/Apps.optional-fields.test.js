import { shallowMount } from '@vue/test-utils'
import { beforeEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))
vi.mock('../../src_assets/common/assets/web/fetch_utils', () => ({
  apiFetch: vi.fn(() => Promise.resolve({ status: 204 })),
}))

import { apiFetch } from '../../src_assets/common/assets/web/fetch_utils'
import Apps from '../../src_assets/common/assets/web/Apps.vue'

beforeEach(() => vi.clearAllMocks())

/**
 * @brief Construct editing state without invoking Bootstrap or the network.
 * @param {object} app Application JSON to edit.
 * @return {object} Context for editApp() and save().
 */
function editContext(app) {
  return {
    apps: [app],
    platform: 'windows',
    openEditModal: vi.fn(),
    $refs: { editModal: { querySelector: () => ({ scrollTop: 0 }) } },
    $t: key => key,
  }
}

describe('application configuration', () => {
  it('loads supported override choices from the host and handles older hosts', async () => {
    const options = { gamepad: ['auto', 'ds4'], stream_audio: [true, false] }
    const ctx = editContext({})
    vi.stubGlobal('fetch', vi.fn()
      .mockResolvedValueOnce({ json: async () => ({ apps: [], 'config-options': options }) })
      .mockResolvedValueOnce({ json: async () => ({ apps: [] }) }))
    try {
      await Apps.methods.loadApps.call(ctx)
      expect(ctx.configOptions).toEqual(options)
      await Apps.methods.loadApps.call(ctx)
      expect(ctx.configOptions).toEqual({})
    } finally {
      vi.unstubAllGlobals()
    }
  })

  it('renders the supplied profiles and keeps a disabled switch distinct from inheritance', async () => {
    const wrapper = shallowMount({ ...Apps, created: vi.fn() }, {
      global: { mocks: { $t: key => key }, stubs: { 'i18n-t': true } },
      data: () => ({
        configOptions: { gamepad: ['auto', 'x360', 'ds4'], stream_audio: [true, false] },
        editForm: {
          name: 'Game', 'prep-cmd': [], detached: [], config: { stream_audio: false },
          'exclude-global-prep-cmd': false, 'auto-detach': true, 'wait-all': true,
        },
      }),
    })
    const gamepad = wrapper.get('#override-gamepad')
    const audio = wrapper.get('#override-stream_audio')
    expect(gamepad.findAll('option').map(option => option.text())).toEqual([
      'apps.config_inherit', '_common.auto', 'config.gamepad_x360', 'config.gamepad_ds4',
    ])
    expect(audio.element.value).toBe('false')
    await gamepad.setValue('ds4')
    await audio.setValue('')
    expect(wrapper.vm.editForm.config).toEqual({ gamepad: 'ds4' })
    wrapper.unmount()
  })

  it('saves explicit Auto and false without mutating the original settings', () => {
    const app = { name: 'Emulator', config: { gamepad: 'ds4' } }
    const ctx = editContext(app)
    Apps.methods.editApp.call(ctx, 0)
    Apps.methods.setOverride.call(ctx, 'gamepad', 'auto')
    Apps.methods.setOverride.call(ctx, 'stream_audio', 'false')
    Apps.methods.save.call(ctx)
    expect(JSON.parse(apiFetch.mock.calls[0][1].body).config).toEqual({ gamepad: 'auto', stream_audio: false })
    expect(app.config).toEqual({ gamepad: 'ds4' })
  })

  it('removes only the settings reset to use the global value', () => {
    const ctx = editContext({ name: 'Desktop' })
    Apps.methods.editApp.call(ctx, 0)
    Apps.methods.setOverride.call(ctx, 'gamepad', 'ds4')
    Apps.methods.setOverride.call(ctx, 'motion_as_ds4', 'true')
    Apps.methods.setOverride.call(ctx, 'gamepad', '')
    expect(ctx.editForm.config).toEqual({ motion_as_ds4: true })
    Apps.methods.setOverride.call(ctx, 'motion_as_ds4', '')
    expect(ctx.editForm).not.toHaveProperty('config')
  })
})

describe('optional application fields', () => {
  const defaults = {
    'prep-cmd': [],
    detached: [],
    'exclude-global-prep-cmd': false,
    elevated: false,
    'auto-detach': true,
    'wait-all': true,
    'exit-timeout': 5,
    cmd: '',
    output: '',
    'working-dir': '',
    'image-path': '',
  }

  it.each([undefined, null])('defaults optional fields containing %s before editing and saving', value => {
    const app = { name: 'No cover' }
    if (value === null) {
      for (const key of Object.keys(defaults)) {
        app[key] = null
      }
    }
    const ctx = editContext(app)

    Apps.methods.editApp.call(ctx, 0)

    expect(ctx.editForm).toEqual({ name: 'No cover', index: 0, ...defaults })
    expect(() => Apps.methods.addPrepCmd.call(ctx)).not.toThrow()
    expect(() => Apps.methods.addDetached.call(ctx)).not.toThrow()
    expect(() => Apps.methods.save.call(ctx)).not.toThrow()
    expect(apiFetch).toHaveBeenCalledOnce()
    expect(Object.values(JSON.parse(apiFetch.mock.calls[0][1].body))).not.toContain(null)
  })

  it('preserves false, zero, and configured optional values', () => {
    const app = {
      name: 'Configured',
      ...defaults,
      'prep-cmd': [{ do: 'prepare', undo: 'restore', elevated: false }],
      detached: ['background'],
      'auto-detach': false,
      'wait-all': false,
      'exit-timeout': 0,
      cmd: 'launch --argument',
      output: '/logs/app.log',
      'working-dir': '/apps',
      'image-path': '/covers/cover.png',
    }
    const ctx = editContext(app)

    Apps.methods.editApp.call(ctx, 0)
    Apps.methods.save.call(ctx)

    expect(ctx.editForm).toEqual({ ...app, index: 0 })
    expect(JSON.parse(apiFetch.mock.calls[0][1].body)).toEqual({ ...app, index: 0 })
    expect(app).not.toHaveProperty('index')
  })
})
