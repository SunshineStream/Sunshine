<script setup>
import { computed, onMounted, ref } from 'vue'
import {$tp} from '../../platform-i18n'
import PlatformLayout from '../../PlatformLayout.vue'
import AdapterNameSelector from './audiovideo/AdapterNameSelector.vue'
import AudioSinkSelector from './audiovideo/AudioSinkSelector.vue'
import DisplayOutputSelector from './audiovideo/DisplayOutputSelector.vue'
import DisplayDeviceOptions from "./audiovideo/DisplayDeviceOptions.vue";
import DisplayModesSettings from "./audiovideo/DisplayModesSettings.vue";
import Checkbox from "../../Checkbox.vue";
import { parseBooleanSetting } from '../boolean.js'

const props = defineProps({
  platform: String,
  config: Object,
})

const config = ref(props.config)
const virtualDisplayEnabled = computed(() => parseBooleanSetting(config.value.virtual_display)?.enabled ?? false)
const sinks = ref(null)
const devices = computed(() => {
  if (!sinks.value) return null

  const counts = new Map()
  for (const name of Object.values(sinks.value)) {
    counts.set(name, (counts.get(name) ?? 0) + 1)
  }

  return Object.entries(sinks.value).map(([id, name]) => {
    // Hide long Windows endpoint IDs unless they're needed to distinguish identical names.
    const showId = id !== name && (props.platform !== 'windows' || counts.get(name) > 1)
    return { id, name, label: showId ? `${name} (${id})` : name }
  })
})

onMounted(async () => {
  try {
    const response = await fetch('./api/audio-sinks')
    if (response.ok) {
      sinks.value = (await response.json()).sinks ?? null
    }
  } catch {
    // Automatic selection and manual entry still work without device discovery.
  }
})
</script>

<template>
  <div id="audio-video" class="config-page">
    <!-- Audio Sink -->
    <div class="mb-3">
      <AudioSinkSelector
          id="audio_sink"
          v-model="config.audio_sink"
          :platform="platform"
          :devices="devices"
          :placeholder="$tp('config.audio_sink_placeholder', 'alsa_output.pci-0000_09_00.3.analog-stereo')"
      />
      <div class="form-text">
        {{ $tp('config.audio_sink_desc', $t('config.audio_sink_desc_linux')) }}<br>
        <PlatformLayout :platform="platform">
          <template #windows>
            <pre>tools\audio-info.exe</pre>
          </template>
          <template #freebsd>
            <pre>pacmd list-sinks | grep "name:"</pre>
            <pre>pactl list short sinks</pre>
          </template>
          <template #linux>
            <pre>pacmd list-sinks | grep "name:"</pre>
            <pre>pactl list short sinks</pre>
          </template>
          <template #macos>
            <a href="https://github.com/mattingalls/Soundflower" target="_blank">Soundflower</a><br>
            <a href="https://github.com/ExistentialAudio/BlackHole" target="_blank">BlackHole</a>.
          </template>
        </PlatformLayout>
      </div>
    </div>


    <PlatformLayout :platform="platform">
      <template #windows>
        <!-- Virtual Sink -->
        <div class="mb-3">
          <AudioSinkSelector
              id="virtual_sink"
              v-model="config.virtual_sink"
              :platform="platform"
              :devices="devices"
              :placeholder="$t('config.virtual_sink_placeholder')"
          />
          <div class="form-text">{{ $t('config.virtual_sink_desc') }}</div>
        </div>

        <!-- Install Steam Audio Drivers -->
        <Checkbox class="mb-3"
                  id="install_steam_audio_drivers"
                  locale-prefix="config"
                  v-model="config.install_steam_audio_drivers"
                  default="true"
        ></Checkbox>
      </template>
    </PlatformLayout>

    <!-- Disable Audio -->
    <Checkbox class="mb-3"
              id="stream_audio"
              locale-prefix="config"
              v-model="config.stream_audio"
              default="true"
    ></Checkbox>

    <PlatformLayout :platform="platform">
      <template #windows>
        <!-- Externally Managed Audio -->
        <Checkbox class="mb-3"
                  id="external_audio"
                  locale-prefix="config"
                  v-model="config.external_audio"
                  default="false"
        ></Checkbox>
      </template>
    </PlatformLayout>

    <AdapterNameSelector
        :platform="platform"
        :config="config"
    />

    <!-- Virtual Display -->
    <Checkbox v-if="platform === 'macos' || platform === 'linux'"
              class="mb-3"
              id="virtual_display"
              locale-prefix="config"
              v-model="config.virtual_display"
              default="false"
    ></Checkbox>
    <Checkbox v-if="platform === 'linux' && virtualDisplayEnabled"
              class="mb-3"
              id="virtual_display_pointer"
              locale-prefix="config"
              v-model="config.virtual_display_pointer"
              default="false"
    ></Checkbox>

    <DisplayOutputSelector
      v-if="(platform !== 'macos' && platform !== 'linux') || !virtualDisplayEnabled"
      :platform="platform"
      :config="config"
    />

    <DisplayDeviceOptions
      :platform="platform"
      :config="config"
    />

    <!-- Display Modes -->
    <DisplayModesSettings
        :platform="platform"
        :config="config"
    />

  </div>
</template>
