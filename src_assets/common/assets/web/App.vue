<template>
  <Login v-if="loginRequired && !isLogout" />
  <RouterView v-else />
</template>

<script setup>
  import { computed } from 'vue'
  import { useRoute } from 'vue-router'
  import Login from './Login.vue'
  import { loginRequired } from './fetch_utils'

  const route = useRoute()
  const isLogout = computed(() => route.name === 'logout')
</script>
