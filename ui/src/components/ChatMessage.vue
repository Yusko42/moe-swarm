<script setup lang="ts">
import { computed } from 'vue';
import type { ChatMessage } from '../chat';

const props = defineProps<{ message: ChatMessage; username: string }>();
const sender = computed(() => (props.message.role === 'user' ? props.username : 'swarm'));
const initial = computed(() => Array.from(sender.value)[0]?.toLocaleUpperCase());

const number = new Intl.NumberFormat('ru-RU', { maximumFractionDigits: 1 });
const speedLabel = computed(() => {
  const speed = props.message.speed;
  if (!speed) return '';
  const actual = `${number.format(speed.actual)} т/с`;
  return speed.predicted > 0 ? `${actual}, прогноз ${number.format(speed.predicted)} т/с` : actual;
});
</script>

<template>
  <article class="message" :class="'message--' + message.role">
    <header class="message__header">
      <span class="avatar" aria-hidden="true">{{ initial }}</span>
      <span class="message__sender">{{ sender }}</span>
    </header>
    <div class="message__bubble">
      <p class="message__text">
        {{ message.text }}<span v-if="message.generating" class="caret" aria-hidden="true"></span>
      </p>
    </div>
    <footer v-if="speedLabel || message.note" class="message__footer">
      <p v-if="speedLabel">{{ speedLabel }}</p>
      <p v-if="message.note" class="message__note">{{ message.note }}</p>
    </footer>
  </article>
</template>
