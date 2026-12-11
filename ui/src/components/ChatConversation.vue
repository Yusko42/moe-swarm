<script setup lang="ts">
import { ref, watch } from 'vue';
import type { ChatMessage as Message } from '../chat';
import ChatMessage from './ChatMessage.vue';

const props = defineProps<{ messages: Message[]; view: string; username: string }>();
const viewport = ref<HTMLElement>();
const followTail = ref(true);

function rememberPosition(event: Event) {
  const panel = event.currentTarget as HTMLElement;
  followTail.value = panel.scrollHeight - panel.clientHeight - panel.scrollTop < 48;
}

watch(
  () => props.view,
  () => {
    followTail.value = true;
    if (viewport.value) viewport.value.scrollTop = 0;
  },
  { flush: 'post' },
);

watch(
  () => [props.messages.length, props.messages.at(-1)?.text, props.messages.at(-1)?.note],
  () => {
    const panel = viewport.value;
    if (
      panel &&
      followTail.value &&
      (props.view === 'stream' || props.messages.at(-1)?.generating)
    ) {
      panel.scrollTop = panel.scrollHeight;
    }
  },
  { flush: 'post' },
);
</script>

<template>
  <section
    ref="viewport"
    class="conversation"
    aria-label="Область диалога"
    tabindex="0"
    @scroll.passive="rememberPosition"
  >
    <div v-if="messages.length" class="conversation__messages">
      <ChatMessage
        v-for="message in messages"
        :key="message.id"
        :message="message"
        :username="username"
      />
    </div>
    <div v-else class="conversation__empty">
      <h2>Начните диалог</h2>
      <p>Введите запрос, чтобы получить ответ от модели.</p>
    </div>
  </section>
</template>
