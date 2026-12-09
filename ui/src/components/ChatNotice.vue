<script setup lang="ts">
import type { ViewModel } from '../states';

defineProps<{ text: string; tone: ViewModel['tone'] }>();
</script>

<template>
  <p
    v-if="text"
    id="notice"
    class="notice"
    :class="`notice--${tone}`"
    :role="tone === 'error' ? 'alert' : 'status'"
  >
    <span class="notice-icon" aria-hidden="true"></span>{{ text }}
  </p>
</template>
