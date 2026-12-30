<template>
  <Navbar></Navbar>
  <div id="content" class="container">
    <h1 class="my-4 text-center">{{ $t('pin.pin_pairing') }}</h1>
    <form class="form d-flex flex-column align-items-center" id="form" @submit.prevent="submitPairing('POST')">
      <div class="card flex-column d-flex p-4 mb-4">
        <div class="input-group mt-2">
          <label for="pairing-input" class="visually-hidden">{{ $t('pin.select_pairing') }}</label>
          <span class="input-group-text">
            <user-round-search :size="18" class="icon"></user-round-search>
          </span>
          <select v-model="selectedPairingId" class="form-select" id="pairing-input" :disabled="submitting" required>
            <option disabled value="">
              {{ pendingPairings.length ? $t('pin.select_pairing') : $t('pin.no_pending_pairings') }}
            </option>
            <option v-for="pairing in pendingPairings" :key="pairing.id" :value="pairing.id">
              {{ pairing.name || $t('pin.unknown_device') }} — {{ pairing.address || $t('pin.unknown_address') }}
            </option>
          </select>
          <button
            type="button"
            class="btn btn-outline-danger"
            :disabled="submitting || !selectedPairingId"
            :title="$t('pin.cancel_pairing')"
            @click="submitPairing('DELETE')"
          >
            <x :size="18" class="icon"></x>
          </button>
        </div>
        <div class="input-group mt-2">
          <label for="pin-input" class="visually-hidden">{{ $t('navbar.pin') }}</label>
          <span class="input-group-text">
            <hash :size="18" class="icon"></hash>
          </span>
          <input v-model="pin" type="text" pattern="\d{4}" maxlength="4" inputmode="numeric" :placeholder="`${$t('navbar.pin')}`" id="pin-input" class="form-control" :disabled="submitting" required />
        </div>
        <div class="input-group my-4">
          <label for="name-input" class="visually-hidden">{{ $t('pin.device_name') }}</label>
          <span class="input-group-text">
            <monitor :size="18" class="icon"></monitor>
          </span>
          <input v-model="name" type="text" :placeholder="`${$t('pin.device_name')}`" id="name-input" class="form-control" :disabled="submitting" required />
        </div>
        <button type="submit" class="btn btn-primary" :disabled="submitting">
          <forward :size="18" class="icon"></forward>
          {{ $t('pin.send') }}
        </button>
      </div>
      <div class="alert alert-warning">
        <b>{{ $t('_common.warning') }}</b> {{ $t('pin.warning_msg') }}
      </div>
      <div v-if="status" :class="`alert alert-${status.type}`" role="alert">{{ status.message }}</div>
    </form>
  </div>
</template>

<script>
  import Navbar from './Navbar.vue'
  import { apiFetch } from './fetch_utils'
  import {
    Forward,
    Hash,
    Monitor,
    UserRoundSearch,
    X,
  } from '@lucide/vue'

  /**
   * @brief Fetch a token immediately before the mutation. Never replay a PIN submission.
   * @param {'POST'|'DELETE'} method Pairing operation.
   * @param {string} body Serialized request for the selected device.
   * @returns {Promise<boolean>} The pairing result reported by Sunshine.
   */
  async function sendPairingRequest(method, body) {
    const options = {mode: 'same-origin', redirect: 'error'};
    const tokenResponse = await apiFetch('./api/csrf-token', {...options, cache: 'no-store'});
    if (!tokenResponse.ok) {
      throw new Error(`HTTP ${tokenResponse.status}`);
    }
    const {csrf_token: token} = await tokenResponse.json();
    if (typeof token !== 'string' || !token.trim()) {
      throw new Error('Missing pairing token');
    }

    const response = await apiFetch('./api/pin', {
      ...options,
      method,
      headers: {
        'Content-Type': 'application/json',
        'X-CSRF-Token': token,
      },
      body,
    });
    if (!response.ok) {
      throw new Error(`HTTP ${response.status}`);
    }
    const {status} = await response.json();
    if (typeof status !== 'boolean') {
      throw new TypeError('Expected a boolean pairing status');
    }
    return status;
  }

  export default {
    components: {
      Navbar,
      Forward,
      Hash,
      Monitor,
      UserRoundSearch,
      X,
    },
    inject: ['i18n'],
    data() {
      return {
        name: '',
        pendingPairings: [],
        pin: '',
        refreshId: 0,
        appliedRefreshId: 0,
        refreshTimer: null,
        selectedPairingId: '',
        status: null,
        submitting: false,
      };
    },
    mounted() {
      this.loadPendingPairings();
      this.refreshTimer = window.setInterval(() => this.loadPendingPairings(), 2000);
    },
    beforeUnmount() {
      window.clearInterval(this.refreshTimer);
    },
    methods: {
      /**
       * @brief Refresh pending requests and clear recovered load errors without losing pairing action feedback.
       */
      async loadPendingPairings() {
        const refreshId = ++this.refreshId;
        try {
          const response = await apiFetch('./api/pin', {method: 'GET'});
          if (!response.ok) {
            throw new Error(`HTTP ${response.status}`);
          }

          const body = await response.json();
          if (refreshId <= this.appliedRefreshId) {
            return;
          }
          this.pendingPairings = body.pairings || [];
          if (!this.pendingPairings.some((pairing) => pairing.id === this.selectedPairingId)) {
            this.selectedPairingId = this.pendingPairings.length === 1 ? this.pendingPairings[0].id : '';
          }
          this.appliedRefreshId = refreshId;
          if (this.status?.source === 'poll' && refreshId > this.status.refreshId) {
            this.status = null;
          }
        } catch (error) {
          if (refreshId <= this.appliedRefreshId) {
            return;
          }
          console.error('Failed to load pending pairing requests', error);
          if (!this.status || (this.status.source === 'poll' && refreshId > this.status.refreshId)) {
            this.status = {source: 'poll', refreshId, type: 'danger', message: this.i18n.t('pin.load_failure')};
          }
        }
      },

      /**
       * @brief Approve or cancel the selected request with a fresh token from this Web UI.
       * @param {'POST'|'DELETE'} method Pairing operation.
       */
      async submitPairing(method) {
        if (this.submitting) {
          return;
        }
        if (!this.selectedPairingId) {
          this.status = {type: 'danger', message: this.i18n.t('pin.select_pairing_required')};
          return;
        }

        // Polling can change the selection while the token request is in flight.
        const approve = method === 'POST';
        const pairingId = this.selectedPairingId;
        const body = JSON.stringify(approve
          ? {pairing_id: pairingId, pin: this.pin, name: this.name}
          : {pairing_id: pairingId});
        this.status = null;
        this.submitting = true;
        try {
          const success = await sendPairingRequest(method, body);
          // Ignore polls started before the result, even if the next refresh stalls.
          this.appliedRefreshId = this.refreshId;
          if (success) {
            this.pendingPairings = this.pendingPairings.filter((pairing) => pairing.id !== pairingId);
            if (this.selectedPairingId === pairingId) {
              this.selectedPairingId = '';
            }
            this.status = {type: 'success', message: this.i18n.t(approve ? 'pin.pair_success' : 'pin.cancel_success')};
            if (approve) {
              this.pin = '';
              this.name = '';
            }
          } else {
            this.status = {type: 'danger', message: this.i18n.t(approve ? 'pin.pair_failure' : 'pin.cancel_failure')};
          }
          void this.loadPendingPairings();
        } catch {
          this.status = {type: 'danger', message: this.i18n.t('pin.request_failure')};
        } finally {
          this.submitting = false;
        }
      }
    }
  }
</script>
