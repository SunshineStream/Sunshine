import { flushPromises, mount } from '@vue/test-utils'
import { createI18n } from 'vue-i18n'
import { afterEach, describe, expect, it, vi } from 'vitest'

import Apps from '../../src_assets/common/assets/web/Apps.vue'
import { apiFetch } from '../../src_assets/common/assets/web/fetch_utils'
import en from '../../src_assets/common/assets/web/public/assets/locale/en.json'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))
vi.mock('../../src_assets/common/assets/web/fetch_utils', () => ({
  apiFetch: vi.fn(async () => ({ status: 204 })),
}))
vi.mock('bootstrap/dist/js/bootstrap', () => ({
  Modal: {
    getOrCreateInstance: () => ({ show: vi.fn() }),
    getInstance: () => ({ hide: vi.fn() }),
  },
}))

let wrapper

afterEach(() => {
  wrapper?.unmount()
  vi.clearAllMocks()
  vi.unstubAllGlobals()
})

/**
 * @brief Open a real application draft with local API responses and no running host.
 * @param {object} app Saved application.
 * @param {string} platform Platform reported by Sunshine.
 */
async function openEditor(app, platform = 'macos') {
  vi.stubGlobal('fetch', vi.fn(async () => ({
    json: async () => ({ apps: [app], platform, version: '1.0.0', tag_name: 'v1.0.0' }),
  })))
  wrapper = mount(Apps, {
    attachTo: document.body,
    global: { plugins: [createI18n({ locale: 'en', messages: { en } })] },
  })
  await flushPromises()
  await wrapper.get('.app-card .btn-primary').trigger('click')
}

describe('application launch order', () => {
  it('groups each pair of move buttons under its command list name', async () => {
    await openEditor({
      name: 'Game',
      'prep-cmd': [{ do: 'setup' }, { do: 'start' }],
      detached: ['helper', 'other'],
    })

    for (const [group, label] of [['prep-cmd', en.apps.cmd_prep_name], ['detached', en.apps.detached_cmds]]) {
      const controls = wrapper.get(`#${group}-0-up`).element.closest('fieldset')
      expect(controls?.getAttribute('aria-label')).toBe(label)
      expect(controls.querySelectorAll('button')).toHaveLength(2)
      expect(controls.contains(wrapper.get(`#${group}-0-down`).element)).toBe(true)
    }
  })

  it('moves a whole preparation pair, keeps focus on it and saves the edited order', async () => {
    const first = { do: 'setup', undo: 'reset', elevated: false }
    const second = { do: '', undo: 'cleanup', elevated: true }
    const third = { do: 'start', undo: '', elevated: false }
    await openEditor({ name: 'Game', 'prep-cmd': [first, second, third], detached: ['helper'] }, 'windows')

    expect(wrapper.get('#prep-cmd-0-down').attributes('aria-label')).toBe('Move command 1 down')
    expect(wrapper.get('#prep-cmd-0-up').element.disabled).toBe(true)
    expect(wrapper.get('#prep-cmd-2-down').element.disabled).toBe(true)
    expect(wrapper.find('#detached-0-up').exists()).toBe(false)
    await wrapper.get('#prep-cmd-0-down').trigger('click')
    expect(document.activeElement).toBe(wrapper.get('#prep-cmd-1-down').element)
    expect(wrapper.get('#prep-cmd-undo-0').element.value).toBe('cleanup')
    expect(wrapper.get('#prep-cmd-admin-0').element.checked).toBe(true)
    await wrapper.get('#prep-cmd-1-down').trigger('click')
    expect(document.activeElement).toBe(wrapper.get('#prep-cmd-2-up').element)
    await wrapper.get('#prep-cmd-do-2').setValue('updated')
    await wrapper.get('#prep-cmd-undo-2').setValue('unwind')
    expect(apiFetch).not.toHaveBeenCalled()
    await wrapper.get('[aria-labelledby="appEditModalLabel"] .modal-footer .btn-primary').trigger('click')
    expect(JSON.parse(apiFetch.mock.calls[0][1].body)).toMatchObject({
      'prep-cmd': [second, third, { ...first, do: 'updated', undo: 'unwind' }],
      detached: ['helper'],
    })
  })

  it('moves detached entries by position and discards the draft on cancel', async () => {
    const detached = ['helper', 'other', 'helper']
    await openEditor({ name: 'Game', detached })
    await wrapper.get('#detached-2-up').trigger('click')
    expect(document.activeElement).toBe(wrapper.get('#detached-1-up').element)
    expect(wrapper.get('#detached-command-2').element.value).toBe('other')
    await wrapper.get('#detached-1-up').trigger('click')
    expect(document.activeElement).toBe(wrapper.get('#detached-0-down').element)
    await wrapper.get('[aria-labelledby="appEditModalLabel"] .modal-footer .btn-secondary').trigger('click')
    await wrapper.get('.app-card .btn-primary').trigger('click')
    expect(wrapper.get('#detached-command-1').element.value).toBe('other')
    expect(apiFetch).not.toHaveBeenCalled()
  })

  it('previews launch and reverse cleanup, skipping blanks without changing the saved fields', async () => {
    const prep = [
      { do: 'resize', undo: 'restore' },
      { do: 'start', undo: 'stop' },
      { do: '', undo: 'cleanup' },
    ]
    await openEditor({ name: 'Game', 'prep-cmd': prep, detached: ['one', 'two'], cmd: 'play' })
    const preview = () => wrapper.findAll('details li code').map(item => item.text())
    expect(preview()).toEqual(['resize', 'start', 'one', 'two', 'play', 'cleanup', 'stop', 'restore'])
    await wrapper.get('#prep-cmd-1-up').trigger('click')
    await wrapper.get('#detached-0-down').trigger('click')
    await wrapper.get('#appCmd').setValue('<game>')
    expect(preview()).toEqual(['start', 'resize', 'two', 'one', '<game>', 'cleanup', 'restore', 'stop'])
    expect(wrapper.find('details game').exists()).toBe(false)
    await wrapper.get('[aria-labelledby="appEditModalLabel"] .modal-footer .btn-primary').trigger('click')
    expect(JSON.parse(apiFetch.mock.calls[0][1].body)).toMatchObject({
      'prep-cmd': [prep[1], prep[0], prep[2]],
      detached: ['two', 'one'],
      cmd: '<game>',
    })
  })

  it('hides the preview until there is a command and updates it while typing', async () => {
    await openEditor({ name: 'Desktop' })
    expect(wrapper.find('details').exists()).toBe(false)
    await wrapper.get('#appCmd').setValue('play')
    expect(wrapper.get('details code').text()).toBe('play')
    await wrapper.get('#appCmd').setValue('')
    expect(wrapper.find('details').exists()).toBe(false)
  })

  it('shows and removes the controls as a new command list grows and shrinks', async () => {
    await openEditor({ name: 'Desktop' })
    await wrapper.get('[aria-labelledby="appEditModalLabel"] .btn-close').trigger('click')
    await wrapper.get('.apps-toolbar .btn-primary').trigger('click')
    const add = () => wrapper.get('[aria-labelledby="appEditModalLabel"] .btn-success').trigger('click')
    await add()
    expect(wrapper.find('#prep-cmd-0-down').exists()).toBe(false)
    await add()
    await wrapper.get('#prep-cmd-do-1').setValue('start')
    await wrapper.get('#prep-cmd-1-up').trigger('click')
    expect(wrapper.get('#prep-cmd-do-0').element.value).toBe('start')
    await wrapper.get('.prep-commands .btn-danger').trigger('click')
    expect(wrapper.find('#prep-cmd-0-down').exists()).toBe(false)
    expect(wrapper.find('details').exists()).toBe(false)
  })

  it('still opens an older draft with empty strings in place of lists', async () => {
    await openEditor({ name: 'Legacy', 'prep-cmd': '', detached: '' })
    expect(wrapper.get('#appName').element.value).toBe('Legacy')
    expect(wrapper.find('details').exists()).toBe(false)
  })
})
