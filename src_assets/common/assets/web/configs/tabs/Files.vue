<script setup>
import { ref } from 'vue'

const props = defineProps({
  platform: String,
  config: Object,
})

const config = ref(props.config)
</script>

<template>
  <div id="files" class="config-page">
    <!-- Log Path -->
    <div class="mb-3">
      <label for="log_path" class="form-label">{{ $t('config.log_path') }}</label>
      <input type="text" class="form-control" id="log_path" placeholder="sunshine.log" v-model="config.log_path" />
      <div class="form-text">{{ $t('config.log_path_desc') }}</div>
    </div>

    <!-- Private Key -->
    <div class="mb-3">
      <label for="pkey" class="form-label">{{ $t('config.pkey') }}</label>
      <input type="text" class="form-control" id="pkey" placeholder="/dir/pkey.pem" v-model="config.pkey" />
      <div class="form-text">{{ $t('config.pkey_desc') }}</div>
    </div>

    <!-- Certificate -->
    <div class="mb-3">
      <label for="cert" class="form-label">{{ $t('config.cert') }}</label>
      <input type="text" class="form-control" id="cert" placeholder="/dir/cert.pem" v-model="config.cert" />
      <div class="form-text">{{ $t('config.cert_desc') }}</div>
    </div>

  </div>
</template>
