<script setup lang="ts">
const props = defineProps<{
  action: 'send' | 'stop' | 'cancel';
  disabled: boolean;
}>();
const emit = defineEmits<{ stop: [] }>();
const labels = { send: 'Отправить', stop: 'Остановить', cancel: 'Отменить' };

function onClick(event: MouseEvent) {
  if (props.action === 'send') return;
  event.preventDefault();
  emit('stop');
}
</script>

<template>
  <button
    id="send"
    class="primary-button"
    :class="`primary-button--${action}`"
    :type="action === 'send' ? 'submit' : 'button'"
    :disabled="disabled"
    @click="onClick"
  >
    <span>{{ labels[action] }}</span><span
      class="action-icon"
      :class="`action-icon--${action}`"
      aria-hidden="true"
    ></span>
  </button>
</template>
