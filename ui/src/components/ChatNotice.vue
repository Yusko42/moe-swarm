<script setup lang="ts">
import type { ChatNotice } from '../chat';

defineProps<{ notice?: ChatNotice }>();
</script>

<template>
  <div class="notice-area" role="status" aria-live="polite">
    <div v-if="notice" class="notice" :data-tone="notice.tone">
      <span class="notice__icon" aria-hidden="true">{{ notice.tone === 'info' ? 'i' : '!' }}</span>
      <div>
        <p>{{ notice.text }}</p>
        <p v-if="notice.reason" class="notice__reason">{{ notice.reason }}</p>
      </div>
    </div>
  </div>
</template>
