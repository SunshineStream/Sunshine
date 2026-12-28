<script setup>
import { nextTick } from 'vue'
import { ArrowDown, ArrowUp } from '@lucide/vue'

/** @brief Ordered entries in one command list of the application draft. */
const commands = defineModel({ type: Array, required: true })
const props = defineProps({
  group: { type: String, required: true },
  index: { type: Number, required: true },
})

/**
 * @brief Swap adjacent draft entries and keep keyboard focus with the moved command.
 * @param {number} offset Direction of the move, -1 for up or 1 for down.
 */
async function move(offset) {
  const { group, index } = props
  const target = index + offset
  const rows = commands.value.slice()
  const [command] = rows.splice(index, 1)
  rows.splice(target, 0, command)
  commands.value = rows

  // At the end of the list, the reverse direction is the only enabled button.
  const next = target + offset
  const direction = next < 0 || next >= rows.length ? -offset : offset
  await nextTick()
  document.getElementById(`${group}-${target}-${direction < 0 ? 'up' : 'down'}`)?.focus()
}
</script>

<template>
  <fieldset v-if="commands.length > 1" class="btn-group btn-group-sm"
            :aria-label="$t(group === 'prep-cmd' ? 'apps.cmd_prep_name' : 'apps.detached_cmds')">
    <button type="button" class="btn btn-outline-secondary" :id="`${group}-${index}-up`"
            :title="$t('apps.move_up', { position: index + 1 })"
            :aria-label="$t('apps.move_up', { position: index + 1 })"
            :disabled="index === 0" @click="move(-1)">
      <ArrowUp :size="16" aria-hidden="true" />
    </button>
    <button type="button" class="btn btn-outline-secondary" :id="`${group}-${index}-down`"
            :title="$t('apps.move_down', { position: index + 1 })"
            :aria-label="$t('apps.move_down', { position: index + 1 })"
            :disabled="index === commands.length - 1" @click="move(1)">
      <ArrowDown :size="16" aria-hidden="true" />
    </button>
  </fieldset>
</template>
