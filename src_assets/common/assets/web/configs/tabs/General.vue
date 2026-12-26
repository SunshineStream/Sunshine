<script setup>
import Checkbox from '../../Checkbox.vue'
import { ref } from 'vue'
import { parseBooleanSetting } from '../boolean.js'
import {
  Play,
  Plus,
  Shield,
  Trash2,
  Undo,
} from '@lucide/vue'

const props = defineProps({
  platform: String,
  config: Object,
  updateDefaults: { type: Object, default: () => ({}) },
})
const config = ref(props.config)

/** @brief Require a fresh opt-in when the selected package source changes. */
function disableUpdateCommand() {
  const setting = parseBooleanSetting(config.value.update_command_enabled)
  config.value.update_command_enabled = setting?.values[1] ?? 'disabled'
}

function addCmd() {
  let template = {
    do: "",
    undo: "",
  };

  if (props.platform === 'windows') {
    template = { ...template, elevated: false };
  }
  config.value.global_prep_cmd.push(template);
}

function removeCmd(index) {
  config.value.global_prep_cmd.splice(index,1)
}
</script>

<template>
  <div id="general" class="config-page">
    <!-- Locale -->
    <div class="mb-3">
      <label for="locale" class="form-label">{{ $t('config.locale') }}</label>
      <select id="locale" class="form-select" v-model="config.locale">
        <option value="bg">Български (Bulgarian)</option>
        <option value="cs">Čeština (Czech)</option>
        <option value="de">Deutsch (German)</option>
        <option value="en">English</option>
        <option value="en_GB">English, United Kingdom</option>
        <option value="en_US">English, United States</option>
        <option value="es">Español (Spanish)</option>
        <option value="fr">Français (French)</option>
        <option value="hu">Magyar (Hungarian)</option>
        <option value="it">Italiano (Italian)</option>
        <option value="ja">日本語 (Japanese)</option>
        <option value="ko">한국어 (Korean)</option>
        <option value="pl">Polski (Polish)</option>
        <option value="pt">Português (Portuguese)</option>
        <option value="pt_BR">Português, Brasileiro (Portuguese, Brazilian)</option>
        <option value="ru">Русский (Russian)</option>
        <option value="sv">svenska (Swedish)</option>
        <option value="tr">Türkçe (Turkish)</option>
        <option value="uk">Українська (Ukrainian)</option>
        <option value="vi">Tiếng Việt (Vietnamese)</option>
        <option value="zh">简体中文 (Chinese Simplified)</option>
        <option value="zh_TW">繁體中文 (Chinese Traditional)</option>
      </select>
      <div class="form-text">{{ $t('config.locale_desc') }}</div>
    </div>

    <!-- Sunshine Name -->
    <div class="mb-3">
      <label for="sunshine_name" class="form-label">{{ $t('config.sunshine_name') }}</label>
      <input type="text" class="form-control" id="sunshine_name" placeholder="Sunshine"
             v-model="config.sunshine_name" />
      <div class="form-text">{{ $t('config.sunshine_name_desc') }}</div>
    </div>

    <!-- Log Level -->
    <div class="mb-3">
      <label for="min_log_level" class="form-label">{{ $t('config.min_log_level') }}</label>
      <select id="min_log_level" class="form-select" v-model="config.min_log_level">
        <option value="0">{{ $t('config.min_log_level_0') }}</option>
        <option value="1">{{ $t('config.min_log_level_1') }}</option>
        <option value="2">{{ $t('config.min_log_level_2') }}</option>
        <option value="3">{{ $t('config.min_log_level_3') }}</option>
        <option value="4">{{ $t('config.min_log_level_4') }}</option>
        <option value="5">{{ $t('config.min_log_level_5') }}</option>
        <option value="6">{{ $t('config.min_log_level_6') }}</option>
      </select>
      <div class="form-text">{{ $t('config.min_log_level_desc') }}</div>
    </div>

    <!-- Global Prep Commands -->
    <div id="global_prep_cmd" class="mb-3 d-flex flex-column">
      <div class="form-label">{{ $t('config.global_prep_cmd') }}</div>
      <div class="form-text">{{ $t('config.global_prep_cmd_desc') }}</div>
      <table class="table" v-if="config.global_prep_cmd.length > 0">
        <thead>
        <tr>
          <th scope="col"><Play :size="16" /> {{ $t('_common.do_cmd') }}</th>
          <th scope="col"><Undo :size="16" /> {{ $t('_common.undo_cmd') }}</th>
          <th scope="col" v-if="platform === 'windows'">
            <Shield :size="16" /> {{ $t('_common.run_as') }}
          </th>
          <th scope="col"></th>
        </tr>
        </thead>
        <tbody>
        <tr v-for="(c, i) in config.global_prep_cmd" :key="i">
          <td>
            <label :for="`prep-cmd-do-${i}`" class="visually-hidden">{{ $t('_common.do_cmd') }}</label>
            <input :id="`prep-cmd-do-${i}`" type="text" class="form-control monospace" v-model="c.do" />
          </td>
          <td>
            <label :for="`prep-cmd-undo-${i}`" class="visually-hidden">{{ $t('_common.undo_cmd') }}</label>
            <input :id="`prep-cmd-undo-${i}`" type="text" class="form-control monospace" v-model="c.undo" />
          </td>
          <td v-if="platform === 'windows'" class="align-middle">
            <Checkbox :id="'prep-cmd-admin-' + i"
                      label="_common.elevated"
                      desc=""
                      v-model="c.elevated"
            ></Checkbox>
          </td>
          <td>
            <button class="btn btn-danger" @click="removeCmd(i)">
              <Trash2 :size="16" />
            </button>
            <button class="btn btn-success" @click="addCmd">
              <Plus :size="16" />
            </button>
          </td>
        </tr>
        </tbody>
      </table>
      <button class="ms-0 mt-2 btn btn-success" style="margin: 0 auto" @click="addCmd">
        &plus; {{ $t('config.add') }}
      </button>
    </div>

    <div class="mb-3">
      <label for="update_source" class="form-label">{{ $t('config.update_source') }}</label>
      <select id="update_source" class="form-select" v-model="config.update_source"
              @change="disableUpdateCommand" aria-describedby="update_source_desc">
        <option value="github">GitHub Releases</option>
        <option v-if="platform === 'windows'" value="winget">WinGet (LizardByte.Sunshine)</option>
        <option v-if="platform === 'macos' || platform === 'linux'" value="homebrew">Homebrew (LizardByte/homebrew)</option>
        <template v-if="platform === 'linux'">
          <option v-if="updateDefaults.source === 'cloudsmith'" value="cloudsmith">Cloudsmith (LizardByte)</option>
          <option value="pacman">LizardByte/pacman-repo</option>
          <option value="aur">AUR (sunshine)</option>
          <option value="flathub">Flathub</option>
          <option value="copr">Copr (lizardbyte)</option>
        </template>
        <option value="custom">{{ $t('config.update_source_custom') }}</option>
      </select>
      <div id="update_source_desc" class="form-text">{{ $t('config.update_source_desc') }}</div>
    </div>

    <div v-if="config.update_source === 'custom'" class="mb-3">
      <label for="update_check_command" class="form-label">{{ $t('config.update_check_command') }}</label>
      <input id="update_check_command" class="form-control monospace" type="text" v-model="config.update_check_command"
             aria-describedby="update_check_command_desc" required />
      <div id="update_check_command_desc" class="form-text">{{ $t('config.update_check_command_desc') }}</div>
    </div>

    <!-- Notify Pre-Releases -->
    <Checkbox class="mb-3"
              id="notify_pre_releases"
              locale-prefix="config"
              v-model="config.notify_pre_releases"
              default="false"
    ></Checkbox>

    <div class="mb-3">
      <label for="update_check_interval" class="form-label">{{ $t('config.update_check_interval') }}</label>
      <input id="update_check_interval" class="form-control" type="number" min="0" max="8760" step="1"
             v-model.number="config.update_check_interval" aria-describedby="update_check_interval_desc" />
      <div id="update_check_interval_desc" class="form-text">{{ $t('config.update_check_interval_desc') }}</div>
    </div>

    <Checkbox class="mb-3"
              id="update_command_enabled"
              locale-prefix="config"
              v-model="config.update_command_enabled"
              default="false"
    ></Checkbox>

    <div class="mb-3">
      <label for="update_command" class="form-label">{{ $t('config.update_command') }}</label>
      <input id="update_command" class="form-control monospace" type="text" v-model="config.update_command"
             aria-describedby="update_command_desc" />
      <div id="update_command_desc" class="form-text">
        {{ $t('config.update_command_desc') }}
        <code v-if="config.update_source === updateDefaults.source && updateDefaults.command"
              class="d-block text-break">{{ updateDefaults.command }}</code>
      </div>
    </div>

    <div v-if="platform === 'windows' && config.update_source === 'github' && !config.update_command && updateDefaults.command"
         class="alert alert-warning" role="note">
      {{ $t('config.update_command_portable_warning') }}
    </div>

    <!-- Enable system tray -->
    <Checkbox class="mb-3"
              id="system_tray"
              locale-prefix="config"
              v-model="config.system_tray"
              default="true"
    ></Checkbox>

    <div v-if="platform === 'windows'" id="windows_autostart" class="mb-3">
      <div class="form-label">{{ $t('config.windows_startup') }}</div>
      <div class="form-text">{{ $t('config.windows_startup_desc') }}</div>
    </div>
  </div>
</template>
