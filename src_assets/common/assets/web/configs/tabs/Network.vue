<script setup>
import { computed, ref } from 'vue'
import {
  Info,
  TriangleAlert,
} from '@lucide/vue'
import Checkbox from "../../Checkbox.vue";
import { portLimits } from '../port_limits'

const props = defineProps({
  platform: String,
  config: Object,
})

const defaultMoonlightPort = 47989

const config = ref(props.config)
const httpPort = computed(() => Number(config.value?.port ?? defaultMoonlightPort))
const compact = computed(() => config.value?.port_profile === 'compact')
const limits = computed(() => portLimits(config.value.port_profile))
// Show listeners in port order so the private Web UI stays outside the Compact forwarding range.
const tcpPorts = computed(() => {
  const http = { port: httpPort.value, note: 'config.port_http_port_note' }
  const https = { port: httpPort.value + (compact.value ? 1 : -5), note: 'config.port_https' }
  const rtsp = { port: httpPort.value + (compact.value ? 2 : 21), note: 'config.port_rtsp' }
  const web = { port: httpPort.value + (compact.value ? 3 : 1), note: 'config.port_web_ui' }
  return compact.value ? [http, https, rtsp, web] : [https, http, web, rtsp]
})
</script>

<template>
  <div id="network" class="config-page">
    <!-- UPnP -->
    <Checkbox class="mb-3"
              id="upnp"
              locale-prefix="config"
              v-model="config.upnp"
              default="false"
    ></Checkbox>

    <!-- Address family -->
    <div class="mb-3">
      <label for="address_family" class="form-label">{{ $t('config.address_family') }}</label>
      <select id="address_family" class="form-select" v-model="config.address_family">
        <option value="ipv4">{{ $t('config.address_family_ipv4') }}</option>
        <option value="both">{{ $t('config.address_family_both') }}</option>
      </select>
      <div class="form-text">{{ $t('config.address_family_desc') }}</div>
    </div>

    <!-- Bind address -->
    <div class="mb-3">
      <label for="bind_address" class="form-label">{{ $t('config.bind_address') }}</label>
      <input type="text" class="form-control" id="bind_address" v-model="config.bind_address" />
      <div class="form-text">{{ $t('config.bind_address_desc') }}</div>
    </div>

    <div class="mb-3">
      <label for="port_profile" class="form-label">{{ $t('config.port_profile') }}</label>
      <select id="port_profile" class="form-select" v-model="config.port_profile" aria-describedby="port_profile_desc">
        <option value="standard">{{ $t('config.port_profile_standard') }}</option>
        <option value="compact">{{ $t('config.port_profile_compact') }}</option>
      </select>
      <div id="port_profile_desc" class="form-text">{{ $t('config.port_profile_desc') }}</div>
    </div>

    <!-- Port family -->
    <div class="mb-3">
      <label for="port" class="form-label">{{ $t('config.port') }}</label>
      <input type="number" :min="limits.min" :max="limits.max" class="form-control" id="port" :placeholder="defaultMoonlightPort"
             v-model="config.port" />
      <div class="form-text">{{ $t('config.port_desc') }}</div>
      <!-- Add warning if any port is less than 1024 -->
      <div class="alert alert-danger" v-if="httpPort < limits.min">
        <TriangleAlert :size="20" /> {{ $t('config.port_alert_1') }}
      </div>
      <!-- Add warning if any port is above 65535 -->
      <div class="alert alert-danger" v-if="httpPort > limits.max">
        <TriangleAlert :size="20" /> {{ $t('config.port_alert_2') }}
      </div>
      <!-- Create a port table for the various ports needed by Sunshine -->
      <table class="table">
        <thead>
        <tr>
          <th scope="col">{{ $t('config.port_protocol') }}</th>
          <th scope="col">{{ $t('config.port_port') }}</th>
          <th scope="col">{{ $t('config.port_note') }}</th>
        </tr>
        </thead>
        <tbody>
        <tr v-for="service in tcpPorts" :key="service.note">
          <td>{{ $t('config.port_tcp') }}</td>
          <td>{{ service.port }}</td>
          <td>
            <template v-if="service.note === 'config.port_http_port_note'">
              <div class="alert alert-primary" role="alert" v-if="compact || httpPort !== defaultMoonlightPort">
                <Info :size="20" /> {{ $t(service.note) }}
              </div>
            </template>
            <template v-else>{{ $t(service.note) }}</template>
          </td>
        </tr>
        <tr>
          <!-- Streaming ports -->
          <td>{{ $t('config.port_udp') }}</td>
          <td>{{ httpPort + (compact ? 4 : 9) }} - {{ httpPort + (compact ? 6 : 11) }}</td>
          <td>{{ $t('config.port_streams') }}</td>
        </tr>
        </tbody>
      </table>
      <!-- add warning about exposing web ui to the internet -->
      <div class="alert alert-warning" v-if="config.origin_web_ui_allowed === 'wan'">
        <TriangleAlert :size="20" /> {{ $t('config.port_warning') }}
      </div>
    </div>

    <!-- Origin Web UI Allowed -->
    <div class="mb-3">
      <label for="origin_web_ui_allowed" class="form-label">{{ $t('config.origin_web_ui_allowed') }}</label>
      <select id="origin_web_ui_allowed" class="form-select" v-model="config.origin_web_ui_allowed">
        <option value="pc">{{ $t('config.origin_web_ui_allowed_pc') }}</option>
        <option value="lan">{{ $t('config.origin_web_ui_allowed_lan') }}</option>
        <option value="wan">{{ $t('config.origin_web_ui_allowed_wan') }}</option>
      </select>
      <div class="form-text">{{ $t('config.origin_web_ui_allowed_desc') }}</div>
    </div>

    <!-- CSRF Allowed Origins -->
    <div class="mb-3">
      <label for="csrf_allowed_origins" class="form-label">{{ $t('config.csrf_allowed_origins') }}</label>
      <input type="text"
             class="form-control"
             id="csrf_allowed_origins"
             v-model="config.csrf_allowed_origins" />
      <div class="form-text">{{ $t('config.csrf_allowed_origins_desc') }}</div>
    </div>

    <!-- Web UI Base Path -->
    <div class="mb-3">
      <label for="web_ui_base_path" class="form-label">{{ $t('config.web_ui_base_path') }}</label>
      <input type="text"
             class="form-control"
             id="web_ui_base_path"
             v-model="config.web_ui_base_path" />
      <div class="form-text">{{ $t('config.web_ui_base_path_desc') }}</div>
    </div>

    <!-- External IP -->
    <div class="mb-3">
      <label for="external_ip" class="form-label">{{ $t('config.external_ip') }}</label>
      <input type="text" class="form-control" id="external_ip" placeholder="123.456.789.12" v-model="config.external_ip" />
      <div class="form-text">{{ $t('config.external_ip_desc') }}</div>
    </div>

    <!-- LAN Encryption Mode -->
    <div class="mb-3">
      <label for="lan_encryption_mode" class="form-label">{{ $t('config.lan_encryption_mode') }}</label>
      <select id="lan_encryption_mode" class="form-select" v-model="config.lan_encryption_mode">
        <option value="0">{{ $t('_common.disabled_def') }}</option>
        <option value="1">{{ $t('config.lan_encryption_mode_1') }}</option>
        <option value="2">{{ $t('config.lan_encryption_mode_2') }}</option>
      </select>
      <div class="form-text">{{ $t('config.lan_encryption_mode_desc') }}</div>
    </div>

    <!-- WAN Encryption Mode -->
    <div class="mb-3">
      <label for="wan_encryption_mode" class="form-label">{{ $t('config.wan_encryption_mode') }}</label>
      <select id="wan_encryption_mode" class="form-select" v-model="config.wan_encryption_mode">
        <option value="0">{{ $t('_common.disabled') }}</option>
        <option value="1">{{ $t('config.wan_encryption_mode_1') }}</option>
        <option value="2">{{ $t('config.wan_encryption_mode_2') }}</option>
      </select>
      <div class="form-text">{{ $t('config.wan_encryption_mode_desc') }}</div>
    </div>

    <!-- Ping Timeout -->
    <div class="mb-3">
      <label for="ping_timeout" class="form-label">{{ $t('config.ping_timeout') }}</label>
      <input type="text" class="form-control" id="ping_timeout" placeholder="10000" v-model="config.ping_timeout" />
      <div class="form-text">{{ $t('config.ping_timeout_desc') }}</div>
    </div>

    <!-- Packet Size Limit -->
    <div class="mb-3">
      <label for="packetsize" class="form-label">{{ $t('config.packetsize') }}</label>
      <input type="number" min="0" max="65535" class="form-control" id="packetsize" placeholder="0" v-model="config.packetsize" />
      <div class="form-text">{{ $t('config.packetsize_desc') }}</div>
    </div>

    <!-- DSCP Tagging -->
    <Checkbox class="mb-3"
              id="dscp_tagging"
              locale-prefix="config"
              v-model="config.dscp_tagging"
              default="true"
    ></Checkbox>

  </div>
</template>
