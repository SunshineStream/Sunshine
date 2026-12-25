<script setup>
import { computed, ref } from 'vue'

const props = defineProps({
  id: { type: String, required: true },
  devices: Array,
  platform: String,
  placeholder: String,
})

const model = defineModel({ type: String, required: true })

// Keep the manual choice separate from every possible device name, including the empty default.
const manual = Symbol('manual')
const editing = ref(false)
const listed = computed(() => props.devices?.some(device => device.id === model.value))
const selection = computed({
  get() {
    return editing.value || (model.value && !listed.value) ? manual : model.value
  },
  set(value) {
    editing.value = value === manual
    if (!editing.value) model.value = value
  },
})

const showHint = computed(() => {
  if (!props.devices || !model.value || listed.value) return false
  // Windows also accepts a friendly name in place of an endpoint ID.
  return props.platform !== 'windows' || !props.devices.some(device => device.name === model.value)
})
</script>

<template>
  <label :for="id" class="form-label">{{ $t('config.' + id) }}</label>
  <select :id="id" class="form-select" v-model="selection">
    <option value="">{{ $t('_common.auto') }}</option>
    <option v-for="device in devices" :key="device.id" :value="device.id">{{ device.label }}</option>
    <option :value="manual">{{ $t('config.audio_sink_manual') }}</option>
  </select>
  <template v-if="selection === manual">
    <input type="text" class="form-control mt-2" :id="id + '_manual'" :placeholder="placeholder"
           :aria-label="$t('config.' + id)" :aria-describedby="showHint ? id + '_hint' : undefined"
           v-model="model" @input="editing = true" />
    <output v-if="showHint" :id="id + '_hint'" :for="id + '_manual'" class="form-text d-block">
      {{ $t('config.audio_sink_not_detected') }}
    </output>
  </template>
</template>
