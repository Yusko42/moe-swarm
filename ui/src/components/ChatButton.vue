<script setup lang="ts">
withDefaults(
  defineProps<{
    kind?: 'primary' | 'secondary' | 'danger';
    type?: 'button' | 'submit';
    disabled?: boolean;
  }>(),
  { kind: 'primary', type: 'button', disabled: false },
);
</script>

<template>
  <button class="chat-button" :class="'chat-button--' + kind" :type="type" :disabled="disabled">
    <slot />
  </button>
</template>
