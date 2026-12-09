<script setup lang="ts">
import { useTemplateRef, watch } from 'vue';
import type { Message } from '../states';
import ChatMessage from './ChatMessage.vue';

const props = defineProps<{ messages: Message[]; scenario: string }>();
const emit = defineEmits<{ suggest: [prompt: string] }>();
const dialogue = useTemplateRef('dialogue');

watch(
  () => [props.scenario, props.messages.length, props.messages.at(-1)?.text],
  ([scenario], [previousScenario]) => {
    const element = dialogue.value;
    if (!element) return;
    if (scenario !== previousScenario) {
      element.scrollTop = 0;
    } else if (
      element.scrollHeight - element.scrollTop - element.clientHeight <
      120
    ) {
      element.scrollTop = element.scrollHeight;
    }
  },
  { flush: 'post' },
);

const suggestions = [
  {
    icon: 'network',
    title: 'Как работает рой?',
    prompt: 'Объясни простыми словами, как работает распределённый инференс.',
  },
  {
    icon: 'bolt',
    title: 'Скорость ответа',
    prompt: 'От чего зависит скорость генерации ответа в рое?',
  },
];
</script>

<template>
  <div
    id="dialogue"
    ref="dialogue"
    class="dialogue"
    role="log"
    aria-label="Диалог"
    aria-live="off"
    tabindex="0"
  >
    <div v-if="messages.length" class="message-list">
      <ChatMessage
        v-for="(message, index) in messages"
        :key="index"
        :message="message"
      />
    </div>
    <div v-else class="welcome">
      <div class="swarm-illustration" aria-hidden="true">
        <i class="orbit orbit--outer"></i><i class="orbit orbit--inner"></i>
        <i class="satellite satellite--first"></i
        ><i class="satellite satellite--second"></i
        ><i class="satellite satellite--third"></i>
        <span class="swarm-tile"><img src="/favicon.svg" alt="" /></span>
      </div>
      <h2>Начните диалог</h2>
      <p>Напишите свой вопрос или выберите один из примеров.</p>
      <div class="suggestions">
        <button
          v-for="suggestion in suggestions"
          :key="suggestion.icon"
          class="suggestion"
          type="button"
          @click="emit('suggest', suggestion.prompt)"
        >
          <span
            class="suggestion-icon"
            :class="`suggestion-icon--${suggestion.icon}`"
            aria-hidden="true"
          ></span>
          <span>{{ suggestion.title }}</span>
          <span class="link-arrow" aria-hidden="true"></span>
        </button>
      </div>
    </div>
  </div>
</template>
