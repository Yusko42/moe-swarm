<script setup lang="ts">
import { computed } from 'vue';
import ChatAction from './ChatAction.vue';

const props = defineProps<{ busy: boolean; queued: boolean; live: boolean }>();
const draft = defineModel<string>({ required: true });
const emit = defineEmits<{ submit: []; stop: [] }>();
const action = computed(() =>
  props.queued ? 'cancel' : props.busy ? 'stop' : 'send',
);

function submit() {
  if (!props.busy && draft.value.trim()) emit('submit');
}

function onEnter(event: KeyboardEvent) {
  if (event.shiftKey || event.isComposing || !props.live) return;
  event.preventDefault();
  submit();
}
</script>

<template>
  <form class="composer" @submit.prevent="submit">
    <label for="prompt">Запрос</label>
    <textarea
      id="prompt"
      v-model="draft"
      name="prompt"
      rows="2"
      placeholder="Напишите сообщение…"
      :readonly="busy"
      :aria-describedby="live ? 'input-hint' : undefined"
      @keydown.enter="onEnter"
    ></textarea>
    <div class="composer-bottom">
      <span id="input-hint" class="input-hint"
        ><template v-if="live"
          ><kbd>Enter</kbd> отправить <span class="shortcut-separator">·</span>
          <kbd>Shift + Enter</kbd> новая строка</template
        ></span
      >
      <ChatAction
        :action="action"
        :disabled="!busy && !draft.trim()"
        @stop="emit('stop')"
      />
    </div>
  </form>
</template>
