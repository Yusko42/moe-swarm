<script setup lang="ts">
import { actionLabels, type ChatAction, type ChatNotice as Notice } from '../chat';
import ChatButton from './ChatButton.vue';
import ChatNotice from './ChatNotice.vue';

const props = defineProps<{
  draft: string;
  action: ChatAction;
  actionPending?: boolean;
  notice?: Notice;
  preview: boolean;
}>();

const emit = defineEmits<{ draft: [value: string]; action: [] }>();

function updateDraft(event: Event) {
  emit('draft', (event.target as HTMLTextAreaElement).value);
}

function sendWithEnter(event: KeyboardEvent) {
  if (event.isComposing || event.shiftKey || props.action !== 'send' || props.preview) return;
  event.preventDefault();
  if (props.draft.trim()) emit('action');
}
</script>

<template>
  <div class="composer">
    <ChatNotice :notice="notice" />
    <form class="composer__form" @submit.prevent="emit('action')">
      <label class="composer__label" for="chat-prompt">Запрос</label>
      <textarea
        id="chat-prompt"
        :value="draft"
        :readonly="preview || action !== 'send'"
        name="prompt"
        placeholder="Введите запрос…"
        rows="2"
        @input="updateDraft"
        @keydown.enter="sendWithEnter"
      ></textarea>
      <div class="composer__actions">
        <p v-if="!preview && action === 'send'" class="composer__hint">
          Shift + Enter для переноса строки
        </p>
        <ChatButton
          type="submit"
          :kind="action === 'send' ? 'primary' : 'danger'"
          :disabled="actionPending || (action === 'send' && !draft.trim())"
        >
          <span v-if="action === 'send'" class="send-icon" aria-hidden="true">↑</span>
          <span v-else-if="action === 'stop'" class="stop-icon" aria-hidden="true"></span>
          {{ actionLabels[action] }}
        </ChatButton>
      </div>
    </form>
  </div>
</template>
