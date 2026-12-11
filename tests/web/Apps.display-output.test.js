import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))
vi.mock('../../src_assets/common/assets/web/fetch_utils', () => ({
  apiFetch: vi.fn(() => Promise.resolve({ status: 204 })),
}))

import { apiFetch } from '../../src_assets/common/assets/web/fetch_utils'
import Apps from '../../src_assets/common/assets/web/Apps.vue'

beforeEach(() => {
  vi.clearAllMocks()
})
afterEach(() => {
  vi.unstubAllGlobals()
})

/**
 * @brief Build the minimum state required by displayOutputOptions().
 * @param {object} overrides Option overrides.
 * @return {object} Stub context.
 */
function optionsContext(overrides = {}) {
  return {
    displayOutputs: [],
    globalDisplayOutput: '',
    editForm: { 'display-output': '' },
    $t: (key, params) => (params ? `${key}|${JSON.stringify(params)}` : key),
    ...overrides,
  }
}

/**
 * @brief Build the minimum state required by loadDisplayOutputs().
 * @return {object} Stub context.
 */
function loadContext() {
  return {
    displayOutputs: [],
    displayOutputsSupported: false,
    globalDisplayOutput: '',
    displayOutputsError: '',
    displayOutputsLoading: false,
    $t: key => key,
  }
}

/**
 * @brief Build the minimum state required by editApp().
 * @param {object} app Application to edit.
 * @return {object} Stub context.
 */
function editContext(app) {
  return {
    apps: [app],
    editForm: null,
    openEditModal: vi.fn(),
    $refs: { editModal: { querySelector: () => ({ scrollTop: 0 }) } },
    $t: key => key,
  }
}

/**
 * @brief Build the minimum state required by save().
 * @param {object} [form] Edit form values.
 * @return {object} Stub context.
 */
function saveContext(form = {}) {
  return {
    editForm: { name: 'Game', output: '/logs/game.log', 'image-path': '', ...form },
    editFormError: '',
    $refs: { editModal: { querySelector: () => ({ scrollTop: 0 }) } },
    $t: key => key,
  }
}

/**
 * @brief Read the JSON body passed to the mocked apiFetch().
 * @return {object} Parsed application payload.
 */
function savedBody() {
  return JSON.parse(apiFetch.mock.calls[0][1].body)
}

describe('display output options', () => {
  it('offers the configured global output first and every real KWin output after it', () => {
    const options = Apps.computed.displayOutputOptions.call(optionsContext({
      globalDisplayOutput: 'DP-1',
      displayOutputs: ['DP-1', 'HDMI-A-1'],
    }))

    expect(options).toEqual([
      { value: '', label: 'apps.display_output_global|{"output":"DP-1"}' },
      { value: 'DP-1', label: 'DP-1' },
      { value: 'HDMI-A-1', label: 'HDMI-A-1' },
    ])
  })

  it('labels the global option as automatic when no global output is configured', () => {
    const options = Apps.computed.displayOutputOptions.call(optionsContext({
      displayOutputs: ['DP-1'],
    }))

    expect(options[0]).toEqual({ value: '', label: 'apps.display_output_global_auto' })
  })

  it('retains a saved output that is no longer reported by KWin', () => {
    const options = Apps.computed.displayOutputOptions.call(optionsContext({
      globalDisplayOutput: 'DP-1',
      displayOutputs: ['DP-1', 'HDMI-A-1'],
      editForm: { 'display-output': 'DP-9' },
    }))

    expect(options).toEqual([
      { value: '', label: 'apps.display_output_global|{"output":"DP-1"}' },
      { value: 'DP-1', label: 'DP-1' },
      { value: 'HDMI-A-1', label: 'HDMI-A-1' },
      { value: 'DP-9', label: 'apps.display_output_missing|{"output":"DP-9"}' },
    ])
  })

  it('does not duplicate a saved output that is still reported by KWin', () => {
    const options = Apps.computed.displayOutputOptions.call(optionsContext({
      displayOutputs: ['DP-1', 'HDMI-A-1'],
      editForm: { 'display-output': 'HDMI-A-1' },
    }))

    expect(options.map(option => option.value)).toEqual(['', 'DP-1', 'HDMI-A-1'])
  })
})

describe('loadDisplayOutputs', () => {
  it('loads the effective KWin capability, real output names, and global output', async () => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({
      ok: true,
      json: async () => ({ status: true, supported: true, outputs: ['DP-1', 'HDMI-A-1'], global: 'DP-1' }),
    }))
    const ctx = loadContext()

    await Apps.methods.loadDisplayOutputs.call(ctx)

    expect(fetch).toHaveBeenCalledExactlyOnceWith('./api/display-outputs')
    expect(ctx.displayOutputsSupported).toBe(true)
    expect(ctx.displayOutputs).toEqual(['DP-1', 'HDMI-A-1'])
    expect(ctx.globalDisplayOutput).toBe('DP-1')
    expect(ctx.displayOutputsError).toBe('')
    expect(ctx.displayOutputsLoading).toBe(false)
  })

  it('hides outputs when KWin ScreenCast is not the effective capture backend', async () => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({
      ok: true,
      json: async () => ({ status: true, supported: false, outputs: ['DP-1'], global: 'DP-1' }),
    }))
    const ctx = { ...loadContext(), displayOutputs: ['HDMI-A-1'], displayOutputsSupported: true }

    await Apps.methods.loadDisplayOutputs.call(ctx)

    expect(ctx.displayOutputsSupported).toBe(false)
    expect(ctx.displayOutputs).toEqual([])
    expect(ctx.globalDisplayOutput).toBe('DP-1')
  })

  it('ignores malformed output entries without discarding the valid ones', async () => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({
      ok: true,
      json: async () => ({ supported: true, outputs: ['DP-1', 7, '', 'DP-1', null, 'HDMI-A-1'] }),
    }))
    const ctx = loadContext()

    await Apps.methods.loadDisplayOutputs.call(ctx)

    expect(ctx.displayOutputs).toEqual(['DP-1', 'HDMI-A-1'])
  })

  it('reports a failed probe and keeps any previously loaded outputs', async () => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({ ok: false, json: async () => ({}) }))
    const ctx = { ...loadContext(), displayOutputs: ['DP-1'], displayOutputsSupported: true }

    await Apps.methods.loadDisplayOutputs.call(ctx)

    expect(ctx.displayOutputsError).toBe('apps.display_output_load_failed')
    expect(ctx.displayOutputs).toEqual(['DP-1'])
    expect(ctx.displayOutputsSupported).toBe(true)
    expect(ctx.displayOutputsLoading).toBe(false)
  })
})

describe('selected display output accessor', () => {
  it('falls back to the global output when the application has no stored value', () => {
    const ctx = { editForm: { name: 'Legacy' } }

    expect(Apps.computed.selectedDisplayOutput.get.call(ctx)).toBe('')
  })

  it('writes the selected output back to the edit form', () => {
    const ctx = { editForm: { name: 'Game' } }

    Apps.computed.selectedDisplayOutput.set.call(ctx, 'DP-2')

    expect(ctx.editForm['display-output']).toBe('DP-2')
    expect(Apps.computed.selectedDisplayOutput.get.call(ctx)).toBe('DP-2')
  })
})

describe('edit and save display output', () => {
  it('reopens an application with its saved display output selected', () => {
    const ctx = editContext({ name: 'Steam', output: '/logs/steam.log', 'display-output': 'DP-2' })

    Apps.methods.editApp.call(ctx, 0)

    expect(ctx.editForm['display-output']).toBe('DP-2')
    expect(ctx.editForm.output).toBe('/logs/steam.log')
  })

  it('treats a legacy application without display-output as using the global output', () => {
    const ctx = editContext({ name: 'Legacy', output: '/logs/legacy.log' })

    Apps.methods.editApp.call(ctx, 0)

    expect(ctx.editForm).not.toHaveProperty('display-output')
    expect(ctx.editForm.output).toBe('/logs/legacy.log')
  })

  it('saves a selected output without confusing it with the log output', () => {
    const ctx = saveContext()
    ctx.editForm['display-output'] = 'HDMI-A-1'

    Apps.methods.save.call(ctx)

    expect(savedBody()).toMatchObject({
      name: 'Game',
      output: '/logs/game.log',
      'display-output': 'HDMI-A-1',
    })
  })

  it('keeps a saved output that disappeared from the live list when saving again', () => {
    const ctx = saveContext({ 'display-output': 'DP-9' })

    Apps.methods.save.call(ctx)

    expect(savedBody()['display-output']).toBe('DP-9')
  })

  it('omits display-output when the global output is selected', () => {
    const ctx = saveContext({ 'display-output': 'DP-1' })
    ctx.editForm['display-output'] = ''

    Apps.methods.save.call(ctx)

    expect(savedBody()).not.toHaveProperty('display-output')
  })

  it('trims a selected output before saving', () => {
    const ctx = saveContext()
    ctx.editForm['display-output'] = '  DP-2  '

    Apps.methods.save.call(ctx)

    expect(savedBody()['display-output']).toBe('DP-2')
  })

  it('round-trips a legacy application without adding display-output', () => {
    const legacy = { name: 'Legacy', output: '/logs/legacy.log', cmd: 'legacy --run' }
    const edit = editContext(legacy)

    Apps.methods.editApp.call(edit, 0)
    Apps.methods.save.call(edit)

    expect(savedBody()).toMatchObject(legacy)
    expect(savedBody()).not.toHaveProperty('display-output')
  })

  it('round-trips save and reopen with the same destination', () => {
    const edit = editContext({ name: 'Game', output: '' })
    Apps.methods.editApp.call(edit, 0)
    edit.editForm['display-output'] = 'DP-2'
    Apps.methods.save.call(edit)

    const reopened = editContext({ ...savedBody(), index: undefined })
    Apps.methods.editApp.call(reopened, 0)

    expect(reopened.editForm['display-output']).toBe('DP-2')
  })
})
