<script setup>
import { computed, onMounted, onUnmounted, ref } from 'vue'
import { apiFetch } from '../../fetch_utils'

const endpoint = './api/windows-service-startup'
const mode = ref('loading')
const notice = ref('')
const busy = ref(false)
const canChange = computed(() => ['automatic', 'delayed', 'manual'].includes(mode.value))

/** @brief Only Windows can confirm a startup change. Keep it out of the configuration file. */
async function refresh() {
  if (busy.value) return
  busy.value = true
  notice.value = ''
  try {
    const response = await apiFetch(endpoint)
    if (response.status === 403) {
      mode.value = 'remote'
    } else if (response.status === 200) {
      const { startup } = await response.json()
      mode.value = ['automatic', 'delayed', 'manual', 'disabled', 'missing'].includes(startup) ? startup : 'unavailable'
    } else {
      mode.value = 'unavailable'
    }
  } catch {
    mode.value = 'unavailable'
  } finally {
    busy.value = false
  }
}

/** @brief Ask the interactive user to confirm locally. Opening a dialog does not change the displayed mode. */
async function changeStartup() {
  if (busy.value || !canChange.value) return
  busy.value = true
  try {
    const response = await apiFetch(endpoint, { method: 'POST' })
    notice.value = response.status === 200 && (await response.json()).status ? 'prompt' : 'error'
  } catch {
    notice.value = 'error'
  } finally {
    busy.value = false
  }
}

function onFocus() {
  if (notice.value === 'prompt') void refresh()
}

onMounted(() => {
  window.addEventListener('focus', onFocus)
  void refresh()
})
onUnmounted(() => window.removeEventListener('focus', onFocus))
</script>

<template>
  <section id="windows_autostart" class="mb-3" aria-labelledby="windows-startup-title">
    <div id="windows-startup-title" class="form-label">{{ $t('config.windows_startup') }}</div>
    <div class="d-flex align-items-center flex-wrap gap-2">
      <strong aria-live="polite">{{ $t('config.windows_startup_' + mode) }}</strong>
      <button v-if="canChange" type="button" class="btn btn-outline-primary change-startup"
              :disabled="busy" @click="changeStartup">
        {{ $t('config.windows_startup_change') }}
      </button>
      <button type="button" class="btn btn-link refresh-startup" :disabled="busy" @click="refresh">
        {{ $t('config.windows_startup_refresh') }}
      </button>
    </div>
    <output v-if="notice" class="d-block" :class="{ 'text-danger': notice === 'error' }">
      {{ $t('config.windows_startup_' + notice) }}
    </output>
    <div class="form-text">{{ $t('config.windows_startup_desc') }}</div>
  </section>
</template>
