<script setup lang="ts">
import type { Message } from '../states';

defineProps<{ message: Message }>();
</script>

<template>
  <article
    class="message"
    :class="`message--${message.role}`"
    :aria-label="message.role === 'user' ? 'Ваш запрос' : 'Ответ роя'"
  >
    <span
      v-if="message.role === 'user'"
      class="avatar avatar--user"
      aria-hidden="true"
      >В</span
    >
    <img v-else class="avatar" src="/favicon.svg" alt="" />
    <div class="message-content">
      <div class="message-author">
        {{ message.role === 'user' ? 'Вы' : 'Рой' }}
      </div>
      <div class="message-text">
        {{ message.text
        }}<span
          v-if="message.streaming"
          class="stream-caret"
          aria-label="Ответ генерируется"
        ></span>
      </div>
      <p v-if="message.footer" class="message-footer">{{ message.footer }}</p>
    </div>
  </article>
</template>
