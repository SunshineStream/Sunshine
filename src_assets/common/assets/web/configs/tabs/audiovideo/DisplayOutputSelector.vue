<script setup>
import { computed, onMounted, ref } from 'vue'
import { apiFetch } from '../../../fetch_utils'
import { $tp } from '../../../platform-i18n'
import PlatformLayout from '../../../PlatformLayout.vue'

const props = defineProps({
  platform: String,
  config: Object,
})

const config = ref(props.config)
const displays = ref({})
const hasDisplays = computed(() => Object.keys(displays.value).length > 0)
const options = computed(() => {
  const counts = new Map()
  for (const label of Object.values(displays.value)) {
    counts.set(label, (counts.get(label) ?? 0) + 1)
  }
  return Object.entries(displays.value).map(([id, label]) => ({
    id,
    label: counts.get(label) > 1 ? `${label} (${id})` : label,
  }))
})

// A saved ID may appear when discovery finishes. Keep an explicit manual edit open.
const manual = Symbol('manual')
const editing = ref(false)
const selection = computed({
  get() {
    const id = config.value.output_name ?? ''
    return editing.value || (id && !Object.hasOwn(displays.value, id)) ? manual : id
  },
  set(value) {
    editing.value = value === manual
    if (!editing.value) config.value.output_name = value
  },
})

onMounted(async () => {
  try {
    const response = await apiFetch('./api/displays')
    if (response.ok) {
      displays.value = (await response.json()).displays ?? {}
    }
  } catch {
    // Manual input and the platform's log example remain available.
  }
})

let _outputNamePlaceholder = '0';
if(props.platform === 'windows') {
  _outputNamePlaceholder = '{de9bb7e2-186e-505b-9e93-f48793333810}';
} else if(props.platform === 'linux' || props.platform === 'freebsd') {
  _outputNamePlaceholder = 'DP-0';
}
const outputNamePlaceholder = _outputNamePlaceholder;  // NOSONAR(javascript:S1481,javascript:S1854): Constant used by vue.js binding for placeholder below
</script>

<template>
  <div class="mb-3">
    <label for="output_name" class="form-label">{{ $t('config.output_name') }}</label>
    <select id="output_name" class="form-select" v-model="selection" aria-describedby="display_help">
      <option value="">{{ $t('_common.auto') }}</option>
      <option v-for="display in options" :key="display.id" :value="display.id">{{ display.label }}</option>
      <option :value="manual">{{ $t('config.output_name_manual') }}</option>
    </select>
    <input v-if="selection === manual" type="text" class="form-control mt-2" id="output_name_manual"
           :placeholder="outputNamePlaceholder" :aria-label="$t('config.output_name')" aria-describedby="display_help"
           v-model="config.output_name" @input="editing = true"/>
    <div id="display_help" class="form-text">
      <template v-if="hasDisplays">
        {{ $t('config.output_name_suggestions') }}
        <span v-if="platform === 'windows'">{{ $t('config.output_name_adapter') }}</span>
      </template>
      <template v-else>{{ $tp('config.output_name_desc') }}<br></template>
      <PlatformLayout v-if="!hasDisplays" :platform="platform">
        <template #windows>
          <pre style="white-space: pre-line;">
            <b>&nbsp;&nbsp;{</b>
            <b>&nbsp;&nbsp;&nbsp;&nbsp;"device_id": "{de9bb7e2-186e-505b-9e93-f48793333810}"</b>
            <b>&nbsp;&nbsp;&nbsp;&nbsp;"display_name": "\\\\.\\DISPLAY1"</b>
            <b>&nbsp;&nbsp;&nbsp;&nbsp;"friendly_name": "ROG PG279Q"</b>
            <b>&nbsp;&nbsp;&nbsp;&nbsp;...</b>
            <b>&nbsp;&nbsp;}</b>
          </pre>
        </template>
        <template #freebsd>
          <pre style="white-space: pre-line;">
            Info: Detecting displays
            Info: Detected display: HDMI-A-1 connected: true
            Info: Detected display: DP-1 connected: true
            Info: Detected display: DP-2 connected: false
            Info: Detected display: DVI-D-3 connected: false
          </pre>
        </template>
        <template #linux>
          <pre style="white-space: pre-line;">
            Info: Detecting displays
            Info: Detected display: HDMI-A-1 connected: true
            Info: Detected display: DP-1 connected: true
            Info: Detected display: DP-2 connected: false
            Info: Detected display: DVI-D-3 connected: false
          </pre>
        </template>
        <template #macos>
          <pre style="white-space: pre-line;">
            Info: Detecting displays
            Info: Detected display: Monitor-0 (id: 3) connected: true
            Info: Detected display: Monitor-1 (id: 2) connected: true
          </pre>
        </template>
      </PlatformLayout>
    </div>
  </div>
</template>
