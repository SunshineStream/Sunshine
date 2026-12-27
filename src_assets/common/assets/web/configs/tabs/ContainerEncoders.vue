<script setup>
import { ref } from 'vue'
import Checkbox from '../../Checkbox.vue'
import NvidiaNvencEncoder from './encoders/NvidiaNvencEncoder.vue'
import AmdAmfEncoder from './encoders/AmdAmfEncoder.vue'
import VAAPIEncoder from './encoders/VAAPIEncoder.vue'

const props = defineProps({
  platform: String,
  config: Object,
  tab: Object,
})

const config = ref(props.config)
</script>

<template>

  <!-- NVIDIA NVENC Encoder Tab -->
  <NvidiaNvencEncoder
      v-if="tab.id === 'nv'"
      :platform="platform"
      :config="config"
  />

  <!-- AMD AMF Encoder Tab -->
  <AmdAmfEncoder
      v-if="tab.id === 'amd'"
      :platform="platform"
      :config="config"
  />

  <!-- VAAPI Encoder Tab -->
  <VAAPIEncoder
      v-if="tab.id === 'vaapi'"
      :platform="platform"
      :config="config"
  />

  <div v-if="tab.editorId" :id="tab.editorId" class="config-page">
    <template v-for="field in tab.fields" :key="field.key">
      <Checkbox v-if="field.type === 'checkbox'"
                class="mb-3"
                :id="field.key"
                locale-prefix="config"
                :desc="field.description ? null : ''"
                :default="field.default"
                v-model="config[field.key]" />
      <div v-else class="mb-3">
        <label :for="field.key" class="form-label">{{ $t(`config.${field.key}`) }}</label>
        <select :id="field.key" class="form-select" v-model="config[field.key]">
          <option v-for="value in field.values" :key="value" :value="value">
            {{ $t(field.labels?.[value] ?? `config.${field.key}_${value}`) }}
          </option>
        </select>
        <div v-if="field.description" class="form-text">{{ $t(`config.${field.key}_desc`) }}</div>
      </div>
    </template>
  </div>
</template>
