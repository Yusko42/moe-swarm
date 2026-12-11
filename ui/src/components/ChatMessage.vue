<script setup lang="ts">
import { computed } from 'vue';
import type { ChatMessage } from '../chat';

const props = defineProps<{ message: ChatMessage; username: string }>();
const sender = computed(() => (props.message.role === 'user' ? props.username : 'swarm'));
const initial = computed(() => Array.from(sender.value)[0]?.toLocaleUpperCase());

const number = new Intl.NumberFormat('ru-RU', { maximumFractionDigits: 1 });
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
    <footer v-if="message.speed || message.note" class="message__footer">
      <p v-if="message.speed">
        {{ number.format(message.speed.actual) }} т/с, прогноз
        {{ number.format(message.speed.predicted) }} т/с
      </p>
      <p v-if="message.note" class="message__note">{{ message.note }}</p>
    </footer>
  </article>
</template>
