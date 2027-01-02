<template>
  <NavbarSimple />
  <main class="container py-5">
    <div class="row justify-content-center">
      <div class="col-md-7 col-lg-5">
        <form class="card card-body p-4" method="post" @submit.prevent="login">
          <h1 class="h3 mb-4">{{ $t('login.title') }}</h1>
          <label for="username" class="form-label">{{ $t('_common.username') }}</label>
          <input id="username" v-model="username" class="form-control mb-3" name="username"
            autocomplete="username" autocapitalize="none" required />
          <label for="password" class="form-label">{{ $t('_common.password') }}</label>
          <input id="password" v-model="password" class="form-control mb-3" name="password"
            type="password" autocomplete="current-password" required />
          <div v-if="error" class="alert alert-danger" role="alert">{{ $t(error) }}</div>
          <button class="btn btn-primary" type="submit" :disabled="busy">
            {{ $t('logout.login') }}
          </button>
        </form>
      </div>
    </div>
  </main>
</template>

<script>
  import NavbarSimple from './NavbarSimple.vue'

  export default {
    components: { NavbarSimple },
    data() {
      return { username: '', password: '', busy: false, error: '' }
    },
    methods: {
      /**
       * @brief Sign in and reload the original page without a user-supplied redirect URL.
       * @return {Promise<void>} Completion of the login request.
       */
      async login() {
        if (this.busy) return
        this.busy = true
        this.error = ''
        try {
          const response = await fetch('./api/login', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ username: this.username, password: this.password }),
          })
          if (response.ok && (await response.json()).status === true) {
            globalThis.location.reload()
            return
          }
          this.error = response.status === 401 ? 'login.invalid' : 'login.failed'
        } catch {
          this.error = 'login.failed'
        } finally {
          this.password = ''
          this.busy = false
        }
      },
    },
  }
</script>
