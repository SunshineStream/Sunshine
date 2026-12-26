import { flushPromises, mount } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { createMemoryHistory, createRouter } from 'vue-router'
import App from '../../src_assets/common/assets/web/App.vue'
import Login from '../../src_assets/common/assets/web/Login.vue'
import Navbar from '../../src_assets/common/assets/web/Navbar.vue'
import { apiFetch, loginRequired } from '../../src_assets/common/assets/web/fetch_utils'
import createSunshineI18n from '../../src_assets/common/assets/web/locale'
import { notifyKey } from '../../src_assets/common/assets/web/Notification.vue'


const global = { stubs: { NavbarSimple: true }, mocks: { $t: key => key } }

afterEach(() => {
  loginRequired.value = false
  vi.unstubAllGlobals()
  vi.restoreAllMocks()
})

describe('Web UI sign-in', () => {
  it('accepts password manager autofill and submits credentials only once', async () => {
    const pending = Promise.withResolvers()
    vi.stubGlobal('fetch', vi.fn(() => pending.promise))
    vi.stubGlobal('location', { reload: vi.fn() })
    const wrapper = mount(Login, { global })
    await wrapper.get('input[name=username][autocomplete=username]').setValue('admin')
    await wrapper.get('input[name=password][type=password][autocomplete=current-password]').setValue('one:two')
    await wrapper.get('form').trigger('submit')
    expect(wrapper.get('button').element.disabled).toBe(true)
    await wrapper.get('form').trigger('submit')
    expect(fetch).toHaveBeenCalledExactlyOnceWith('./api/login', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ username: 'admin', password: 'one:two' }),
    })
    pending.resolve({ ok: true, json: async () => ({ status: true }) })
    await flushPromises()
    expect(location.reload).toHaveBeenCalledOnce()
    wrapper.unmount()
  })

  it.each([
    [async () => ({ status: 401 }), 'login.invalid'],
    [async () => ({ status: 500 }), 'login.failed'],
    [async () => ({ ok: true, json: async () => ({ status: false }) }), 'login.failed'],
    [async () => { throw new Error('offline') }, 'login.failed'],
  ])('clears the password and permits retry after failed sign-in (%#)', async (request, message) => {
    vi.stubGlobal('fetch', vi.fn(request))
    const wrapper = mount(Login, { global })
    await wrapper.get('#password').setValue('secret')
    await wrapper.get('form').trigger('submit')
    await flushPromises()
    expect(wrapper.get('[role=alert]').text()).toBe(message)
    expect(wrapper.get('#password').element.value).toBe('')
    expect(wrapper.get('button').element.disabled).toBe(false)
    wrapper.unmount()
  })

  it('shows sign-in before mounting private routes, retaining the deep link and public logout page', async () => {
    vi.stubGlobal('fetch', vi.fn(async () => ({ json: async () => ({ locale: 'en', login_required: true }) })))
    const i18n = await createSunshineI18n()
    const router = createRouter({
      history: createMemoryHistory('/proxy/'),
      routes: [
        { path: '/apps', component: { template: '<p>Apps page</p>' } },
        { path: '/logout', name: 'logout', component: { template: '<p>Logged out</p>' } },
      ],
    })
    await router.push('/apps?app=1#details')
    const wrapper = mount(App, { global: { plugins: [router, i18n], stubs: global.stubs } })
    expect(wrapper.findComponent(Login).exists()).toBe(true)
    expect(wrapper.text()).not.toContain('Apps page')
    expect(router.currentRoute.value.fullPath).toBe('/apps?app=1#details')
    loginRequired.value = false
    await flushPromises()
    expect(wrapper.text()).toContain('Apps page')
    fetch.mockResolvedValueOnce({ status: 401 })
    const response = await apiFetch('./api/config', { method: 'POST' })
    expect(response.status).toBe(401)
    expect(fetch).toHaveBeenCalledTimes(2)
    expect(wrapper.findComponent(Login).exists()).toBe(true)
    await router.push('/logout')
    expect(wrapper.text()).toBe('Logged out')
    wrapper.unmount()
  })

  it('posts logout and navigates relative to the configured base only after confirmation', async () => {
    vi.stubGlobal('location', { replace: vi.fn() })
    vi.spyOn(document, 'baseURI', 'get').mockReturnValue('https://example.org/proxy/')
    vi.stubGlobal('fetch', vi.fn(async () => ({ ok: true, json: async () => ({ status: true }) })))
    await Navbar.methods.logout()
    expect(fetch).toHaveBeenCalledExactlyOnceWith('./api/logout', { method: 'POST' })
    expect(location.replace).toHaveBeenCalledExactlyOnceWith('https://example.org/proxy/logout')
  })

  it('does not report a successful logout on a network error', async () => {
    vi.stubGlobal('location', { replace: vi.fn() })
    vi.stubGlobal('fetch', vi.fn().mockRejectedValue(new Error('offline')))
    const notify = vi.spyOn(notifyKey, 'error').mockImplementation(() => {})
    await Navbar.methods.logout()
    expect(notify).toHaveBeenCalledWith('logout.failed', '_common.error')
    expect(location.replace).not.toHaveBeenCalled()
  })
})
